// Growcast node-32-camera — QR-provisioned ESP32-CAM.
//
// State machine (plan: BOOT -> SCAN_QR -> JOIN_WIFI -> CLAIM -> RUN, plus
// AP_FALLBACK). No MEF/ActiveObject scaffolding: the Arduino loop task owns
// every state; a single mqttTask (lib/aws_iot) owns the broker socket.

#include <Arduino.h>
#include <LittleFS.h>
#include <WiFi.h>

#include "app_state.h"
#include "aws_iot.h"
#include "board_pins.h"
#include "boot_counter.h"
#include "camera_ctl.h"
#include "config_store.h"
#include "growcast_api.h"
#include "ota.h"
#include "qr_provisioning.h"
#include "secrets.h"
#include "status_led.h"
#include "uploader.h"
#include "wifi_portal.h"

QueueHandle_t commandQueue = nullptr;
QueueHandle_t publishQueue = nullptr;

static AppState state = AppState::BOOT;
static uint32_t stateEnteredMs = 0;

// JOIN_WIFI bookkeeping
static uint8_t wifiAttempts = 0;
static uint32_t wifiAttemptStartedMs = 0;
static uint32_t wifiRetryBackoffMs = WIFI_RETRY_BACKOFF_START_MS;
static uint32_t wifiNextAttemptMs = 0;
static bool wifiWaitingBackoff = false;

// CLAIM bookkeeping
static uint8_t claimAttempts = 0;
static uint32_t claimNextAttemptMs = 0;

// RUN bookkeeping
static uint32_t nextCaptureDueMs = 0;
static bool cameraFault = false;
static uint32_t nextCameraRetryMs = 0;
static uint32_t lowHeapSinceMs = 0;

static const char *stateName(AppState s) {
    switch (s) {
        case AppState::BOOT: return "BOOT";
        case AppState::SCAN_QR: return "SCAN_QR";
        case AppState::JOIN_WIFI: return "JOIN_WIFI";
        case AppState::CLAIM: return "CLAIM";
        case AppState::RUN: return "RUN";
        default: return "AP_FALLBACK";
    }
}

static void enterState(AppState s) {
    state = s;
    stateEnteredMs = millis();
    log_i("[STATE] -> %s (heap=%u largest=%u)", stateName(s), esp_get_free_heap_size(),
          heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    switch (s) {
        case AppState::SCAN_QR: StatusLed::set(StatusLed::Pattern::BLINK_5HZ); break;
        case AppState::JOIN_WIFI: StatusLed::set(StatusLed::Pattern::BLINK_1HZ); break;
        case AppState::CLAIM: StatusLed::set(StatusLed::Pattern::DOUBLE_BLINK); break;
        case AppState::RUN: StatusLed::set(StatusLed::Pattern::BLINK_SLOW); break;
        case AppState::AP_FALLBACK: StatusLed::set(StatusLed::Pattern::TRIPLE_BLINK); break;
        default: break;
    }
}

static void startPortal() {
    QrProvisioning::end();
    CameraCtl::deinit();
    AwsIot::stop();
    WifiPortal::start();
    enterState(AppState::AP_FALLBACK);
}

static void startScan() {
    if (CameraCtl::initGray() && QrProvisioning::begin()) {
        enterState(AppState::SCAN_QR);
        return;
    }
    // Without a working camera the QR path is impossible; the portal is the
    // only way in. CAMERA_FAULT pattern tells the user something is broken.
    log_e("[SCAN:CAMERA_FAULT] falling back to portal");
    StatusLed::set(StatusLed::Pattern::CAMERA_FAULT);
    delay(3000);
    startPortal();
}

static void beginWifiAttempt() {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.begin(ConfigStore::getWifiSSID().c_str(), ConfigStore::getWifiPass().c_str());
    wifiAttemptStartedMs = millis();
    wifiWaitingBackoff = false;
}

static void startJoinWifi() {
    wifiAttempts = 0;
    wifiRetryBackoffMs = WIFI_RETRY_BACKOFF_START_MS;
    enterState(AppState::JOIN_WIFI);
    beginWifiAttempt();
}

static void startRun() {
    cameraFault = !CameraCtl::initJpeg(ConfigStore::getCamResolution(), ConfigStore::getCamQuality());
    if (cameraFault) {
        // Run camera-less: heartbeat keeps the device manageable (deleteDevice,
        // OTA), the camera is retried hourly.
        log_e("[RUN:CAMERA_FAULT] continuing without camera");
        nextCameraRetryMs = millis() + 3600UL * 1000UL;
    }
    if (!AwsIot::start()) {
        log_e("[RUN:MQTT_START_FAIL]");
    }
    enterState(AppState::RUN);
    // First capture shortly after boot so a fresh install shows an image fast.
    nextCaptureDueMs = millis() + 30UL * 1000UL;
}

static void onWifiConnected() {
    log_i("[WIFI:GOT_IP] ip=%s rssi=%d", WiFi.localIP().toString().c_str(), WiFi.RSSI());

    // X.509 (API + IoT) is impossible without wall-clock time. Wait a minute
    // before the reboot so a flaky NTP path doesn't turn into a tight loop.
    bool timeOk = false;
    for (int i = 0; i < 5 && !timeOk; i++) timeOk = GrowcastApi::ntpSync();
    if (!timeOk) {
        log_e("[NTP:GIVING_UP] rebooting in 60s");
        delay(60000);
        ESP.restart();
    }

    // A pending claim token wins over an existing identity: a re-scanned QR
    // means the user is re-provisioning this camera.
    if (ConfigStore::getClaimToken().length() > 0 || !ConfigStore::getGotCerts()) {
        claimAttempts = 0;
        claimNextAttemptMs = millis();
        enterState(AppState::CLAIM);
        return;
    }

    // OTA scheduled before the reboot (updateFirmware job)?
    if (ConfigStore::getOtaUpdate()) {
        uint32_t version = ConfigStore::getOtaVersion();
        ConfigStore::setOtaUpdate(false, 0); // clear first: no boot loops
        StatusLed::set(StatusLed::Pattern::FLICKER_10HZ);
        if (Ota::performUpdate(version)) {
            ESP.restart();
        }
        log_e("[OTA:FAILED] staying on fw %u", FIRMWARE_VERSION_ID);
    }

    startRun();
}

static void handleJoinWifi() {
    if (WiFi.status() == WL_CONNECTED) {
        // onWifiConnected re-checks claim/OTA and (re)starts RUN; a paused
        // MQTT task is resumed inside AwsIot::start().
        onWifiConnected();
        return;
    }

    if (wifiWaitingBackoff) {
        if (millis() >= wifiNextAttemptMs) beginWifiAttempt();
        return;
    }

    if (millis() - wifiAttemptStartedMs < WIFI_ATTEMPT_TIMEOUT_MS) return;

    wifiAttempts++;
    log_w("[WIFI:ATTEMPT_TIMEOUT] %u/%u", wifiAttempts, WIFI_ATTEMPTS_BEFORE_GIVEUP);
    if (wifiAttempts < WIFI_ATTEMPTS_BEFORE_GIVEUP) {
        beginWifiAttempt();
        return;
    }

    // 5 consecutive failures.
    if (!ConfigStore::getGotCerts()) {
        // Never claimed: most likely a bad QR password — rescan.
        log_w("[WIFI:GIVEUP] never claimed, back to QR scan");
        WiFi.disconnect(true);
        startScan();
        return;
    }
    // Claimed device: keep retrying forever with capped backoff (mainboard
    // behavior — the portal stays reachable via the power-cycle gesture).
    wifiWaitingBackoff = true;
    wifiNextAttemptMs = millis() + wifiRetryBackoffMs;
    log_w("[WIFI:BACKOFF] next attempt in %us", wifiRetryBackoffMs / 1000);
    wifiRetryBackoffMs = min(wifiRetryBackoffMs * 2, WIFI_RETRY_BACKOFF_CAP_MS);
    wifiAttempts = 0;
}

static void handleClaim() {
    if (WiFi.status() != WL_CONNECTED) {
        startJoinWifi();
        return;
    }
    if (millis() < claimNextAttemptMs) return;

    ApiResult r = GrowcastApi::claim();
    if (r == ApiResult::OK) {
        StatusLed::flashBlip(3);
        startRun();
        return;
    }
    if (r == ApiResult::REJECTED) {
        // Expired/used/invalid token. Single-use: wipe it.
        ConfigStore::clearClaimToken();
        if (ConfigStore::getGotCerts()) {
            // Re-provision attempt failed; the old identity still works.
            log_w("[CLAIM:REJECTED] keeping existing identity");
            startRun();
        } else {
            log_w("[CLAIM:REJECTED] token invalid, back to QR scan");
            startScan();
        }
        return;
    }
    // RETRY: 10s -> 2min exponential, then every 5 minutes.
    claimAttempts++;

    // An already-claimed device re-provisioning must not be held hostage by a
    // flaky backend: after the fast retries, fall back to the working
    // identity. The token is kept — the next reboot retries the claim.
    if (ConfigStore::getGotCerts() && claimAttempts > CLAIM_FAST_RETRIES) {
        log_w("[CLAIM:DEFERRED] server unreachable, running with existing identity");
        startRun();
        return;
    }

    uint32_t delayMs;
    if (claimAttempts <= CLAIM_FAST_RETRIES) {
        delayMs = CLAIM_BACKOFF_START_MS << (claimAttempts - 1);
        if (delayMs > CLAIM_BACKOFF_CAP_MS) delayMs = CLAIM_BACKOFF_CAP_MS;
    } else {
        delayMs = CLAIM_SLOW_RETRY_MS;
    }
    claimNextAttemptMs = millis() + delayMs;
    log_w("[CLAIM:RETRY] attempt=%u next in %us", claimAttempts, delayMs / 1000);
}

static void reportAndRestart(const Command &cmd, void (*preRestart)()) {
    AwsIot::reportJobResult(cmd.jobId, cmd.jobVersion, AwsIot::JobOutcome::SUCCEEDED);
    delay(2000); // let mqttTask drain the publish queue
    AwsIot::stop();
    if (preRestart != nullptr) preRestart();
    ESP.restart();
}

static void executeCommand(const Command &cmd) {
    switch (cmd.type) {
        case CommandType::SET_CONFIG: {
            const CameraConfigPatch &p = cmd.config;
            if (p.hasEnabled) ConfigStore::setCamEnabled(p.enabled);
            if (p.hasPeriod) {
                // Clamp to the contract range (30s .. 24h).
                ConfigStore::setCamPeriodS(constrain(p.periodSeconds, 30U, 86400U));
            }
            if (p.hasResolution) {
                // OV2640 tops out at UXGA (framesize_t 13).
                ConfigStore::setCamResolution(min<uint8_t>(p.resolution, FRAMESIZE_UXGA));
            }
            if (p.hasQuality) ConfigStore::setCamQuality(constrain(p.quality, 10, 63));
            if (p.hasFlash) ConfigStore::setCamFlash(p.flash);
            bool ok = true;
            if (!cameraFault && (p.hasResolution || p.hasQuality)) {
                ok = CameraCtl::applyConfig(ConfigStore::getCamResolution(),
                                            ConfigStore::getCamQuality());
                if (!ok) {
                    // Reinit failed: enter the faulted path so the hourly
                    // retry (and its recovery) applies instead of silently
                    // never capturing again.
                    cameraFault = true;
                    nextCameraRetryMs = millis() + 3600UL * 1000UL;
                }
            }
            if (p.hasPeriod || (p.hasEnabled && p.enabled)) {
                nextCaptureDueMs = millis() + 5000; // apply the new cadence soon
            }
            AwsIot::reportJobResult(cmd.jobId, cmd.jobVersion,
                                    ok ? AwsIot::JobOutcome::SUCCEEDED
                                       : AwsIot::JobOutcome::FAILED);
            break;
        }
        case CommandType::CAPTURE_NOW: {
            UploadOutcome out = Uploader::runCycle(true);
            AwsIot::reportJobResult(cmd.jobId, cmd.jobVersion,
                                    out == UploadOutcome::OK ? AwsIot::JobOutcome::SUCCEEDED
                                                             : AwsIot::JobOutcome::FAILED);
            break;
        }
        case CommandType::OTA_UPDATE: {
            if (cmd.otaVersion == FIRMWARE_VERSION_ID) {
                AwsIot::reportJobResult(cmd.jobId, cmd.jobVersion, AwsIot::JobOutcome::SUCCEEDED);
                break;
            }
            // IN_PROGRESS now; the post-reboot jobs flush turns it into
            // SUCCEEDED (new fw) or FAILED (came back on the old one) —
            // mainboard pattern, AO_AWSManager :316-343.
            AwsIot::reportJobResult(cmd.jobId, cmd.jobVersion, AwsIot::JobOutcome::IN_PROGRESS);
            ConfigStore::setOtaUpdate(true, cmd.otaVersion);
            delay(2000);
            AwsIot::stop();
            ESP.restart();
            break;
        }
        case CommandType::RESET:
            reportAndRestart(cmd, nullptr);
            break;
        case CommandType::DELETE_WIFI:
            reportAndRestart(cmd, []() { ConfigStore::wipeWifi(); });
            break;
        case CommandType::DELETE_DEVICE:
            reportAndRestart(cmd, []() { ConfigStore::wipeAll(); });
            break;
    }
}

static void handleRun() {
    // WiFi supervision.
    if (WiFi.status() != WL_CONNECTED) {
        log_w("[RUN:WIFI_LOST]");
        AwsIot::pauseForUpload(); // generic pause; resumed via onWifiConnected -> startRun path
        startJoinWifi();
        return;
    }

    StatusLed::set(AwsIot::isConnected() ? StatusLed::Pattern::SOLID
                                         : StatusLed::Pattern::BLINK_SLOW);

    // Jobs.
    Command cmd;
    if (xQueueReceive(commandQueue, &cmd, 0) == pdPASS) {
        log_i("[JOB:EXEC] type=%u job=%s", static_cast<unsigned>(cmd.type), cmd.jobId);
        executeCommand(cmd);
        return; // re-evaluate state next tick (commands can change everything)
    }

    // Hourly camera retry when faulted.
    if (cameraFault && millis() >= nextCameraRetryMs) {
        cameraFault =
            !CameraCtl::initJpeg(ConfigStore::getCamResolution(), ConfigStore::getCamQuality());
        nextCameraRetryMs = millis() + 3600UL * 1000UL;
        if (!cameraFault) log_i("[RUN:CAMERA_RECOVERED]");
    }

    // Periodic capture.
    if (!cameraFault && ConfigStore::getCamEnabled() &&
        static_cast<int32_t>(millis() - nextCaptureDueMs) >= 0) {
        UploadOutcome out = Uploader::runCycle(false);
        log_i("[CAPTURE:CYCLE] outcome=%u next in %us", static_cast<unsigned>(out),
              Uploader::effectivePeriodS());
        nextCaptureDueMs = millis() + Uploader::effectivePeriodS() * 1000UL;
    }

    // Defensive reboot on sustained heap exhaustion (failure matrix).
    if (esp_get_free_heap_size() < 40000) {
        if (lowHeapSinceMs == 0) lowHeapSinceMs = millis();
        if (millis() - lowHeapSinceMs > 10UL * 60UL * 1000UL) {
            log_e("[RUN:HEAP_DECAY] rebooting");
            ESP.restart();
        }
    } else {
        lowHeapSinceMs = 0;
    }
}

void setup() {
    // First thing: drive the flash LED pin low. GPIO4 floats through reset, so
    // the white LED can glitch on at every power-on/RST — nothing in front of
    // the camera, just the pin settling. Shrink that window as much as fw can.
    StatusLed::begin();

    Serial.begin(115200);
    log_i("growcast node-32-camera fw=%u hw=%u", FIRMWARE_VERSION_ID, HARDWARE_VERSION);

    if (!ConfigStore::begin()) log_e("[NVS:BEGIN_FAIL]");
    BootCounter::begin();
    // Partition label is "storage" (partitions_esp32cam_4mb.csv); the default
    // begin() looks for a partition labeled "spiffs" and would never mount.
    if (!LittleFS.begin(true, "/littlefs", 10, "storage")) log_e("[FS:MOUNT_FAIL]");

    commandQueue = xQueueCreate(6, sizeof(Command));
    publishQueue = xQueueCreate(8, sizeof(PublishMsg));

    if (BootCounter::wipeRequested()) {
        // 6+ rapid RST presses / power cycles: forget everything, back to QR
        // scan. 5 flash blips confirm the wipe happened.
        log_w("[BOOT:WIPE_GESTURE] clearing all config");
        ConfigStore::wipeAll();
        StatusLed::flashBlip(5);
        startScan();
        return;
    }
    if (BootCounter::portalRequested()) {
        log_w("[BOOT:PORTAL_GESTURE]");
        startPortal();
        return;
    }
    if (!ConfigStore::hasWifiCredentials()) {
        startScan();
        return;
    }
    startJoinWifi();
}

// Dev/test convenience: one-word commands typed into the serial monitor.
//   wipe  -> factory reset (all NVS config) + reboot into QR scan
//   wifi  -> drop only WiFi credentials + reboot into QR scan
static void handleSerialCommand() {
    if (Serial.available() == 0) return;
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd == "wipe") {
        log_w("[SERIAL:WIPE] clearing all config");
        ConfigStore::wipeAll();
        ESP.restart();
    } else if (cmd == "wifi") {
        log_w("[SERIAL:WIPE_WIFI] clearing wifi credentials");
        ConfigStore::wipeWifi();
        ESP.restart();
    } else if (cmd.length() > 0) {
        log_i("[SERIAL] unknown command '%s' (available: wipe, wifi)", cmd.c_str());
    }
}

void loop() {
    handleSerialCommand();
    switch (state) {
        case AppState::SCAN_QR: {
            // Scan until a VALID provisioning QR shows up — no timeout. The
            // portal stays reachable via the 3x power-cycle gesture.
            QrProvisioning::ScanResult r = QrProvisioning::scanOnce();
            if (r == QrProvisioning::ScanResult::VALID) {
                StatusLed::flashBlip(2);
                QrProvisioning::end();
                CameraCtl::deinit();
                startJoinWifi();
            } else if (r == QrProvisioning::ScanResult::INVALID) {
                // A QR decoded but rejected (wrong payload/JSON). One long
                // flash; rate-limited — the same code decodes every frame
                // while it stays in view.
                static uint32_t lastInvalidSignalMs = 0;
                if (millis() - lastInvalidSignalMs > 3000) {
                    log_w("[SCAN:INVALID_QR]");
                    StatusLed::flashError();
                    lastInvalidSignalMs = millis();
                }
            }
            delay(150);
            break;
        }

        case AppState::JOIN_WIFI:
            handleJoinWifi();
            delay(100);
            break;

        case AppState::CLAIM:
            handleClaim();
            delay(100);
            break;

        case AppState::RUN:
            handleRun();
            delay(50);
            break;

        case AppState::AP_FALLBACK:
            WifiPortal::loop();
            if (millis() - stateEnteredMs > AP_IDLE_TIMEOUT_MS) {
                log_w("[AP:IDLE_TIMEOUT] rebooting");
                ESP.restart();
            }
            delay(100);
            break;

        default:
            delay(100);
            break;
    }
}
