#include "growcast_api.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>

#include "app_state.h"
#include "certs/amazon_root_ca1.h"
#include "config_store.h"
#include "secrets.h"

static const uint32_t HTTP_CONNECT_TIMEOUT_MS = 10000;
static const uint32_t HTTP_RESPONSE_TIMEOUT_MS = 20000;

static WiFiClientSecure tlsClient;
static WiFiClient plainClient;

static String baseUrl() {
#if defined(MOCK_SERVER)
    return String("http://") + ConfigStore::getServerUrl();
#else
    return String("https://") + ConfigStore::getServerUrl();
#endif
}

static bool tlsHeapGate() {
    uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest < MIN_LARGEST_HEAP_BLOCK_FOR_TLS) {
        log_w("[API:HEAP_GATE] largest8=%u < %u, refusing TLS handshake", largest,
              MIN_LARGEST_HEAP_BLOCK_FOR_TLS);
        return false;
    }
    return true;
}

// Picks the transport by scheme. Returns false without touching http on gate fail.
static bool beginRequest(HTTPClient &http, const String &url) {
    http.setConnectTimeout(HTTP_CONNECT_TIMEOUT_MS);
    http.setTimeout(HTTP_RESPONSE_TIMEOUT_MS);
    if (url.startsWith("https://")) {
        if (!tlsHeapGate()) return false;
        tlsClient.setCACert(AMAZON_ROOT_CA1);
        return http.begin(tlsClient, url);
    }
    return http.begin(plainClient, url);
}

static String urlEncode(const String &value) {
    static const char *hex = "0123456789ABCDEF";
    String out;
    out.reserve(value.length() * 3);
    for (size_t i = 0; i < value.length(); i++) {
        char c = value[i];
        if (isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += c;
        } else {
            out += '%';
            out += hex[(c >> 4) & 0xF];
            out += hex[c & 0xF];
        }
    }
    return out;
}

static ApiResult mapHttpCode(int code) {
    if (code == 200) return ApiResult::OK;
    if (code == 429 || code == 403) return ApiResult::QUOTA;
    if (code >= 400 && code < 500) return ApiResult::REJECTED;
    return ApiResult::RETRY;
}

bool GrowcastApi::ntpSync() {
#if defined(MOCK_SERVER)
    // Plain HTTP against the mock needs no wall clock for X.509.
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    return true;
#endif
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    // Anything past 2020-09-13 means NTP answered.
    for (int i = 0; i < 30; i++) {
        if (time(nullptr) > 1600000000) {
            log_i("[API:NTP_OK] epoch=%ld", static_cast<long>(time(nullptr)));
            return true;
        }
        delay(500);
    }
    log_e("[API:NTP_FAIL]");
    return false;
}

ApiResult GrowcastApi::claim() {
    String token = ConfigStore::getClaimToken();
    if (token.length() == 0) return ApiResult::REJECTED;

    String url = baseUrl() + "/api-for-devices/claim?token=" + urlEncode(token) +
                 "&mac=" + urlEncode(WiFi.macAddress()) + "&hardware=" + String(HARDWARE_VERSION);

    HTTPClient http;
    if (!beginRequest(http, url)) return ApiResult::RETRY;
    int code = http.GET();
    log_i("[API:CLAIM] http=%d", code);
    if (code != 200) {
        http.end();
        // 429 = rate limited: the token is still valid, back off and retry.
        // 403/404 are real rejections (claim has no quota semantics).
        if (code == 429) return ApiResult::RETRY;
        ApiResult r = mapHttpCode(code);
        return r == ApiResult::QUOTA ? ApiResult::REJECTED : r;
    }

    // ~5KB body (3 PEMs). Modeled on retrieveDeviceSetup (AO_AWSManager.cpp:1051).
    DynamicJsonDocument doc(12288);
    DeserializationError err = deserializeJson(doc, http.getStream());
    http.end();
    if (err != DeserializationError::Ok) {
        log_e("[API:CLAIM] JSON parse failed: %s", err.c_str());
        return ApiResult::RETRY;
    }

    JsonObject cert = doc["certificate"];
    const char *deviceToken = doc["deviceToken"];
    const char *endpoint = doc["endpoint"];
    const char *environment = doc["environment"];
    if (!doc.containsKey("id") || !doc.containsKey("organization") || deviceToken == nullptr ||
        cert.isNull() || cert["ca"].isNull() || cert["cert"].isNull() ||
        cert["privateKey"].isNull() || endpoint == nullptr || environment == nullptr) {
        log_e("[API:CLAIM] response missing required fields");
        return ApiResult::RETRY;
    }

    ConfigStore::setDeviceID(doc["id"].as<uint32_t>());
    ConfigStore::setOrgID(doc["organization"].as<uint32_t>());
    ConfigStore::setDeviceToken(deviceToken);
    ConfigStore::setCerts(cert["ca"], cert["cert"], cert["privateKey"]);
    ConfigStore::setEndpoint(endpoint);
    ConfigStore::setEnvironment(environment);
    ConfigStore::setGmtCorrection(doc["utcOffsetInSeconds"].as<int32_t>());
    ConfigStore::setGotCerts(true);
    ConfigStore::clearClaimToken(); // single-use
    log_i("[API:CLAIM_OK] device=%u org=%u", ConfigStore::getDeviceID(), ConfigStore::getOrgID());
    return ApiResult::OK;
}

static String deviceAuthQuery() {
    return "id=" + String(ConfigStore::getDeviceID()) +
           "&token=" + urlEncode(ConfigStore::getDeviceToken()) +
           "&mac=" + urlEncode(WiFi.macAddress());
}

ApiResult GrowcastApi::requestUpload(size_t size, String &urlOut, String &keyOut) {
    String url = baseUrl() + "/api-for-devices/camera/upload-request?" + deviceAuthQuery() +
                 "&size=" + String(size);

    HTTPClient http;
    if (!beginRequest(http, url)) return ApiResult::RETRY;
    int code = http.GET();
    log_i("[API:UPLOAD_REQ] http=%d size=%u", code, size);
    if (code != 200) {
        http.end();
        return mapHttpCode(code);
    }

    // Presigned URLs run 500-1500 chars.
    DynamicJsonDocument doc(4096);
    DeserializationError err = deserializeJson(doc, http.getStream());
    http.end();
    if (err != DeserializationError::Ok || doc["url"].isNull() || doc["key"].isNull()) {
        return ApiResult::RETRY;
    }
    urlOut = doc["url"].as<String>();
    keyOut = doc["key"].as<String>();
    return ApiResult::OK;
}

ApiResult GrowcastApi::putImage(const String &url, const uint8_t *buf, size_t len) {
    HTTPClient http;
    if (!beginRequest(http, url)) return ApiResult::RETRY;
    http.addHeader("Content-Type", "image/jpeg");
    // sendRequest wants a mutable pointer but only reads from it.
    int code = http.sendRequest("PUT", const_cast<uint8_t *>(buf), len);
    http.end();
    log_i("[API:PUT] http=%d len=%u", code, len);
    return code == 200 ? ApiResult::OK : mapHttpCode(code);
}

ApiResult GrowcastApi::confirmUpload(const String &key, uint16_t width, uint16_t height,
                                     time_t takenAt) {
    String url = baseUrl() + "/api-for-devices/camera/confirm-upload?" + deviceAuthQuery() +
                 "&key=" + urlEncode(key) + "&width=" + String(width) +
                 "&height=" + String(height) + "&ts=" + String(static_cast<long>(takenAt));

    HTTPClient http;
    if (!beginRequest(http, url)) return ApiResult::RETRY;
    int code = http.GET();
    http.end();
    log_i("[API:CONFIRM] http=%d", code);
    return mapHttpCode(code);
}

String GrowcastApi::firmwareUrl(uint32_t version) {
    // "version", not the mainboard's "id": deviceAuthQuery() already uses
    // id= for the device id (docs/growcast-app-plan.md §2.8).
    return baseUrl() + "/api-for-devices/firmware?" + deviceAuthQuery() +
           "&hardware=" + String(HARDWARE_VERSION) + "&version=" + String(version);
}
