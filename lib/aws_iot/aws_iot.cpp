#include "aws_iot.h"

#include <ArduinoJson.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>

#include "app_state.h"
#include "config_store.h"
#include "secrets.h"

static const uint32_t LOOP_PERIOD_MS = 200;
static const uint8_t CONNECTION_TRIES = 3; // linear backoff, mirrors AO_AWSManager
static const uint32_t RECONNECT_REST_MS = 60000;
static const uint16_t MQTT_BUFFER_SIZE = 4096;

static WiFiClientSecure net;
static PubSubClient client(net);
static TaskHandle_t taskHandle = nullptr;

static volatile bool stopRequested = false;
static volatile bool pauseRequested = false;
static volatile bool pausedAck = false;
static volatile bool connectedFlag = false;
static volatile bool flushing = false;

// Identity cache — loaded once in start(); the TLS context keeps pointers
// into these, so they must outlive the connection.
static String certCa, certClient, certKey;
static String environment, endpoint;
static uint32_t deviceId = 0;
static uint32_t orgId = 0;

static char thingName[32];
static char topicNotifyNext[96];
static char topicGetAccepted[96];
static char topicGetNext[88];
static char topicInfo[64];
static char topicEvent[64];
static char lwtPayload[160];

static void buildTopics() {
    snprintf(thingName, sizeof(thingName), "%s-%s%u", environment.c_str(), PREFIX, deviceId);
    snprintf(topicNotifyNext, sizeof(topicNotifyNext), "$aws/things/%s/jobs/notify-next", thingName);
    snprintf(topicGetAccepted, sizeof(topicGetAccepted), "$aws/things/%s/jobs/$next/get/accepted",
             thingName);
    snprintf(topicGetNext, sizeof(topicGetNext), "$aws/things/%s/jobs/$next/get", thingName);
    snprintf(topicInfo, sizeof(topicInfo), "%s/info/%u/%u", environment.c_str(), orgId, deviceId);
    snprintf(topicEvent, sizeof(topicEvent), "%s/event/%u/%u", environment.c_str(), orgId, deviceId);
    snprintf(lwtPayload, sizeof(lwtPayload),
             "{\"type\":\"camera\",\"name\":\"connectionLost\",\"organization\":%u,\"device\":%u}",
             orgId, deviceId);
}

static void enqueuePublish(const char *topic, const char *payload) {
    PublishMsg msg;
    strncpy(msg.topic, topic, sizeof(msg.topic) - 1);
    msg.topic[sizeof(msg.topic) - 1] = '\0';
    strncpy(msg.payload, payload, sizeof(msg.payload) - 1);
    msg.payload[sizeof(msg.payload) - 1] = '\0';
    if (xQueueSend(publishQueue, &msg, 0) != pdPASS) {
        log_e("[MQTT:QUEUE_FULL] dropped publish to %s", topic);
    }
}

static const char *outcomeToString(AwsIot::JobOutcome o) {
    switch (o) {
        case AwsIot::JobOutcome::SUCCEEDED: return "SUCCEEDED";
        case AwsIot::JobOutcome::FAILED: return "FAILED";
        case AwsIot::JobOutcome::IN_PROGRESS: return "IN_PROGRESS";
        default: return "REJECTED";
    }
}

void AwsIot::reportJobResult(const char *jobId, int32_t expectedVersion, JobOutcome outcome) {
    char topic[160];
    snprintf(topic, sizeof(topic), "$aws/things/%s/jobs/%s/update", thingName, jobId);
    char payload[192];
    // Same shape as AO_AWSManager sendJobUpdate (:182-230).
    snprintf(payload, sizeof(payload), "{\"jobId\":\"%s\",\"status\":\"%s\",\"expectedVersion\":%d}",
             jobId, outcomeToString(outcome), expectedVersion);
    enqueuePublish(topic, payload);
    // IN_PROGRESS is only reported right before the OTA reboot — pulling the
    // next job would hand the same execution back and race the reboot.
    if (flushing && outcome != JobOutcome::IN_PROGRESS) {
        // Pull the next queued job; FIFO ordering puts this after the update.
        enqueuePublish(topicGetNext, "{\"jobId\":\"$next\"}");
    }
}

void AwsIot::publishImageUploaded(const char *key, size_t size, uint16_t width, uint16_t height,
                                  time_t takenAt) {
    char payload[512];
    snprintf(payload, sizeof(payload),
             "{\"type\":\"camera\",\"name\":\"imageUploaded\",\"organization\":%u,\"device\":%u,"
             "\"payload\":{\"key\":\"%s\",\"size\":%u,\"width\":%u,\"height\":%u,\"ts\":%ld}}",
             orgId, deviceId, key, static_cast<unsigned>(size), width, height,
             static_cast<long>(takenAt));
    enqueuePublish(topicEvent, payload);
}

// ---- job document -> Command --------------------------------------------

static void handleExecution(JsonObject execution) {
    const char *jobId = execution["jobId"];
    if (jobId == nullptr) return;
    int32_t version = execution["versionNumber"] | 1;
    const char *statusStr = execution["status"] | "QUEUED";
    bool inProgress = strcmp(statusStr, "IN_PROGRESS") == 0;
    JsonObject jobDoc = execution["jobDocument"];
    const char *action = jobDoc["action"] | "";

    // Post-reboot bookkeeping, mirroring the mainboard flush (:304-343):
    // a reset job found IN_PROGRESS means the reboot already happened.
    if (strcmp(action, "reset") == 0 && inProgress) {
        AwsIot::reportJobResult(jobId, version, AwsIot::JobOutcome::SUCCEEDED);
        return;
    }
    if (strcmp(action, "updateFirmware") == 0) {
        uint32_t expected = jobDoc["payload"]["expectedVersion"] | 0U;
        if (expected == FIRMWARE_VERSION_ID) {
            AwsIot::reportJobResult(jobId, version, AwsIot::JobOutcome::SUCCEEDED);
            return;
        }
        if (inProgress) {
            // We rebooted back on the old firmware: the OTA attempt failed.
            AwsIot::reportJobResult(jobId, version, AwsIot::JobOutcome::FAILED);
            return;
        }
        Command cmd = {};
        cmd.type = CommandType::OTA_UPDATE;
        cmd.otaVersion = expected;
        strncpy(cmd.jobId, jobId, sizeof(cmd.jobId) - 1);
        cmd.jobVersion = version;
        if (xQueueSend(commandQueue, &cmd, 0) != pdPASS) {
            AwsIot::reportJobResult(jobId, version, AwsIot::JobOutcome::FAILED);
        }
        return;
    }

    Command cmd = {};
    strncpy(cmd.jobId, jobId, sizeof(cmd.jobId) - 1);
    cmd.jobVersion = version;

    if (strcmp(action, "setCameraConfig") == 0) {
        cmd.type = CommandType::SET_CONFIG;
        JsonObject p = jobDoc["payload"];
        if (p.containsKey("enabled")) {
            cmd.config.hasEnabled = true;
            cmd.config.enabled = p["enabled"].as<bool>();
        }
        if (p.containsKey("periodSeconds")) {
            cmd.config.hasPeriod = true;
            cmd.config.periodSeconds = p["periodSeconds"].as<uint32_t>();
        }
        if (p.containsKey("resolution")) {
            cmd.config.hasResolution = true;
            cmd.config.resolution = p["resolution"].as<uint8_t>();
        }
        if (p.containsKey("quality")) {
            cmd.config.hasQuality = true;
            cmd.config.quality = p["quality"].as<uint8_t>();
        }
        if (p.containsKey("flash")) {
            cmd.config.hasFlash = true;
            cmd.config.flash = p["flash"].as<bool>();
        }
    } else if (strcmp(action, "requestCapture") == 0) {
        cmd.type = CommandType::CAPTURE_NOW;
    } else if (strcmp(action, "reset") == 0) {
        cmd.type = CommandType::RESET;
    } else if (strcmp(action, "deleteWifiCredentials") == 0) {
        cmd.type = CommandType::DELETE_WIFI;
    } else if (strcmp(action, "deleteDevice") == 0) {
        cmd.type = CommandType::DELETE_DEVICE;
    } else {
        log_w("[JOB:UNKNOWN_ACTION] %s", action);
        AwsIot::reportJobResult(jobId, version, AwsIot::JobOutcome::REJECTED);
        return;
    }

    if (xQueueSend(commandQueue, &cmd, 0) != pdPASS) {
        log_e("[JOB:CMD_QUEUE_FULL] %s", jobId);
        AwsIot::reportJobResult(jobId, version, AwsIot::JobOutcome::FAILED);
    }
}

static void mqttCallback(char *topic, uint8_t *payload, unsigned int length) {
    log_i("[MQTT:RX] topic=%s len=%u", topic, length);
    bool isNotify = strcmp(topic, topicNotifyNext) == 0;
    bool isGetAccepted = strcmp(topic, topicGetAccepted) == 0;
    if (!isNotify && !isGetAccepted) return;
    // While flushing, jobs arrive via the $next/get pull; notify-next carries
    // the same executions and would double-execute them (reference guard:
    // AO_AWSManager :288-377 processes only get/accepted during flush).
    if (flushing && isNotify) return;

    DynamicJsonDocument doc(4096);
    DeserializationError err =
        deserializeJson(doc, payload, length, DeserializationOption::NestingLimit(20));
    if (err != DeserializationError::Ok) {
        log_e("[MQTT:JSON_FAIL] %s", err.c_str());
        return;
    }

    JsonObject execution = doc["execution"];
    if (execution.isNull()) {
        if (flushing && isGetAccepted) {
            flushing = false;
            log_i("[JOB:FLUSH_DONE]");
        }
        return;
    }
    handleExecution(execution);
}

// ---- connection ----------------------------------------------------------

static bool tlsHeapGate() {
    uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest < MIN_LARGEST_HEAP_BLOCK_FOR_TLS) {
        log_w("[MQTT:HEAP_GATE] largest8=%u", largest);
        return false;
    }
    return true;
}

static void sendHeartbeat() {
    // Same doc as AO_AWSManager sendStatus (:757-822). ArduinoJson so an SSID
    // containing '"' or '\' cannot break the JSON.
    StaticJsonDocument<384> doc;
    doc["device"] = deviceId;
    doc["signal"] = WiFi.RSSI();
    doc["millis"] = millis();
    doc["memory"] = esp_get_free_heap_size();
    doc["timestamp"] = static_cast<long>(time(nullptr));
    doc["ip"] = WiFi.localIP().toString();
    doc["network"] = WiFi.SSID();
    doc["firmware"] = FIRMWARE_VERSION_ID;
    char payload[384];
    serializeJson(doc, payload, sizeof(payload));
    client.publish(topicInfo, payload);
}

static bool connectOnce() {
    if (!tlsHeapGate()) return false;
    net.setCACert(certCa.c_str());
    net.setCertificate(certClient.c_str());
    net.setPrivateKey(certKey.c_str());
    net.setHandshakeTimeout(30);
    client.setServer(endpoint.c_str(), BROKER_PORT);
    client.setCallback(mqttCallback);
    client.setKeepAlive(60);
    client.setSocketTimeout(30);
    client.setBufferSize(MQTT_BUFFER_SIZE);
    // LWT on the event topic (AWS IoT forbids retained wills).
    bool ok = client.connect(thingName, nullptr, nullptr, topicEvent, 0, false, lwtPayload, true);
    if (!ok) {
        log_e("[MQTT:CONNECT_FAIL] state=%d ssl=?", client.state());
        net.stop();
    }
    return ok;
}

static void onConnected() {
    log_i("[MQTT:CONNECTED] thing=%s", thingName);
    client.subscribe(topicNotifyNext);
    client.subscribe(topicGetAccepted);

    char restored[160];
    snprintf(restored, sizeof(restored),
             "{\"type\":\"camera\",\"name\":\"connectionRestored\",\"organization\":%u,\"device\":%u}",
             orgId, deviceId);
    client.publish(topicEvent, restored);
    sendHeartbeat();

    // Connect-time jobs flush (AO_AWSManager :288-377).
    flushing = true;
    client.publish(topicGetNext, "{\"jobId\":\"$next\"}");
}

static void mqttTask(void *) {
    uint32_t lastHeartbeatMs = 0;
    uint32_t restUntilMs = 0;

    for (;;) {
        if (stopRequested) break;

        if (pauseRequested) {
            if (!pausedAck) {
                if (client.connected()) client.disconnect();
                net.stop();
                connectedFlag = false;
                pausedAck = true;
                log_i("[MQTT:PAUSED]");
            }
            vTaskDelay(pdMS_TO_TICKS(LOOP_PERIOD_MS));
            continue;
        }
        pausedAck = false;

        if (!client.connected()) {
            connectedFlag = false;
            if (millis() < restUntilMs) {
                vTaskDelay(pdMS_TO_TICKS(LOOP_PERIOD_MS));
                continue;
            }
            bool connected = false;
            for (uint8_t attempt = 1; attempt <= CONNECTION_TRIES && !connected; attempt++) {
                if (stopRequested || pauseRequested) break;
                connected = connectOnce();
                if (!connected) vTaskDelay(pdMS_TO_TICKS(2000UL * attempt)); // linear backoff
            }
            if (!connected) {
                // Only charge the rest period for real failures; a pause/stop
                // interrupt must not delay recovery after resume.
                if (!stopRequested && !pauseRequested) {
                    restUntilMs = millis() + RECONNECT_REST_MS;
                }
                continue;
            }
            connectedFlag = true;
            onConnected();
            lastHeartbeatMs = millis();
        }

        client.loop();

        PublishMsg msg;
        for (int i = 0; i < 4 && xQueueReceive(publishQueue, &msg, 0) == pdPASS; i++) {
            if (!client.publish(msg.topic, msg.payload)) {
                log_e("[MQTT:PUB_FAIL] %s", msg.topic);
            }
        }

        if (millis() - lastHeartbeatMs >= HEARTBEAT_PERIOD_MS) {
            sendHeartbeat();
            lastHeartbeatMs = millis();
        }

        vTaskDelay(pdMS_TO_TICKS(LOOP_PERIOD_MS));
    }

    if (client.connected()) client.disconnect();
    net.stop();
    connectedFlag = false;
    taskHandle = nullptr;
    vTaskDelete(nullptr);
}

// ---- public API -----------------------------------------------------------

bool AwsIot::start() {
    if (taskHandle != nullptr) {
        // Already running (e.g. paused across a WiFi drop) — just resume.
        pauseRequested = false;
        return true;
    }

    certCa = ConfigStore::getCertCA();
    certClient = ConfigStore::getCertClient();
    certKey = ConfigStore::getCertPrivate();
    environment = ConfigStore::getEnvironment();
    endpoint = ConfigStore::getEndpoint();
    deviceId = ConfigStore::getDeviceID();
    orgId = ConfigStore::getOrgID();

    if (certCa.length() == 0 || certClient.length() == 0 || certKey.length() == 0 ||
        endpoint.length() == 0 || deviceId == 0) {
        log_e("[MQTT:NO_IDENTITY] claim first");
        return false;
    }
    buildTopics();

    stopRequested = false;
    pauseRequested = false;
    pausedAck = false;
    flushing = false;

    BaseType_t ok = xTaskCreate(mqttTask, "mqttTask", 6144, nullptr, 1, &taskHandle);
    return ok == pdPASS;
}

void AwsIot::stop() {
    if (taskHandle == nullptr) return;
    stopRequested = true;
    for (int i = 0; i < 50 && taskHandle != nullptr; i++) vTaskDelay(pdMS_TO_TICKS(100));
}

bool AwsIot::isConnected() { return connectedFlag; }

void AwsIot::pauseForUpload() {
    if (taskHandle == nullptr) return;
    pauseRequested = true;
    for (int i = 0; i < 30 && !pausedAck; i++) vTaskDelay(pdMS_TO_TICKS(100));
}

void AwsIot::resume() { pauseRequested = false; }
