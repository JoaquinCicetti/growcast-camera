#include "qr_provisioning.h"

#include <Arduino.h>
#include <ArduinoJson.h>

#include "camera_ctl.h"
#include "config_store.h"
#include "quirc.h"

static struct quirc *qr = nullptr;

bool QrProvisioning::begin() {
    if (qr != nullptr) return true;
    qr = quirc_new();
    if (qr == nullptr) return false;
#if defined(QR_SCAN_VGA)
    if (quirc_resize(qr, 640, 480) < 0) {
#else
    if (quirc_resize(qr, 320, 240) < 0) {
#endif
        quirc_destroy(qr);
        qr = nullptr;
        return false;
    }
    return true;
}

void QrProvisioning::end() {
    if (qr != nullptr) {
        quirc_destroy(qr);
        qr = nullptr;
    }
}

// Strip scheme/trailing slash: the QR may carry "https://dev.growcast.io/".
static String normalizeServerUrl(const char *raw) {
    String url(raw);
    if (url.startsWith("https://")) url = url.substring(8);
    if (url.startsWith("http://")) url = url.substring(7);
    while (url.endsWith("/")) url = url.substring(0, url.length() - 1);
    return url;
}

static bool handlePayload(const uint8_t *payload, size_t len) {
    StaticJsonDocument<512> doc;
    if (deserializeJson(doc, payload, len) != DeserializationError::Ok) {
        log_w("[QR:REJECT] not JSON (len=%u)", static_cast<unsigned>(len));
        return false;
    }

    if (doc["v"] != 1) {
        log_w("[QR:REJECT] bad version");
        return false;
    }
    const char *ssid = doc["s"];
    const char *pass = doc["p"];
    const char *token = doc["t"];
    const char *url = doc["u"];
    if (ssid == nullptr || pass == nullptr || token == nullptr || url == nullptr) {
        log_w("[QR:REJECT] missing field (s=%d p=%d t=%d u=%d)", ssid != nullptr,
              pass != nullptr, token != nullptr, url != nullptr);
        return false;
    }
    if (strlen(ssid) == 0 || strlen(ssid) > 32) return false;
    if (strlen(pass) > 63) return false;
    if (strlen(token) == 0 || strlen(token) > 64) return false;
    if (strlen(url) == 0 || strlen(url) > 64) return false;

    ConfigStore::setWifiCredentials(ssid, pass);
    ConfigStore::setClaimToken(token);
    ConfigStore::setServerUrl(normalizeServerUrl(url).c_str());

    // Optional "i": initial capture interval in seconds, applied at
    // provisioning time (later changes arrive via the setCameraConfig job).
    if (doc.containsKey("i")) {
        uint32_t interval = doc["i"].as<uint32_t>();
        interval = constrain(interval, 30U, 86400U);
        ConfigStore::setCamPeriodS(interval);
        log_i("QR initial capture interval: %us", interval);
    }

    log_i("QR provisioning payload accepted (ssid=%s)", ssid);
    return true;
}

QrProvisioning::ScanResult QrProvisioning::scanOnce() {
    if (qr == nullptr) return ScanResult::NONE;

    static uint32_t frames = 0;

    camera_fb_t *fb = CameraCtl::captureGray();
    if (fb == nullptr) {
        log_w("[QR:NO_FRAME] captureGray returned null");
        return ScanResult::NONE;
    }

    int w = 0, h = 0;
    uint8_t *img = quirc_begin(qr, &w, &h);
    if (img == nullptr || static_cast<int>(fb->width) != w || static_cast<int>(fb->height) != h) {
        log_e("[QR:SIZE_MISMATCH] fb=%ux%u quirc=%dx%d", fb->width, fb->height, w, h);
        CameraCtl::fbReturn(fb);
        return ScanResult::NONE;
    }
    memcpy(img, fb->buf, static_cast<size_t>(w) * h);
    CameraCtl::fbReturn(fb);

    quirc_end(qr);

    int count = quirc_count(qr);
    frames++;
    if (count > 0 || frames % 25 == 0) {
        log_i("[QR:SCAN] frame=%u detected=%d", frames, count);
    }
    bool decodedInvalid = false;
    for (int i = 0; i < count; i++) {
        // Static: ~13KB combined — far too big for the loop task stack, and
        // scanOnce() only ever runs on the main task (single-owner rule).
        static struct quirc_code code;
        static struct quirc_data data;
        quirc_extract(qr, i, &code);
        quirc_decode_error_t err = quirc_decode(&code, &data);
        if (err == QUIRC_ERROR_DATA_ECC) {
            // Phone-screen scans often need the mirrored/flipped retry.
            quirc_flip(&code);
            err = quirc_decode(&code, &data);
        }
        if (err != QUIRC_SUCCESS) {
            log_w("[QR:DECODE_FAIL] %s", quirc_strerror(err));
            continue;
        }
        log_i("[QR:DECODED] len=%d", data.payload_len);
        if (handlePayload(data.payload, data.payload_len)) return ScanResult::VALID;
        // Cleanly decoded but rejected: a real QR is in view, just not ours
        // (or a malformed provisioning payload) — worth signalling.
        decodedInvalid = true;
    }
    return decodedInvalid ? ScanResult::INVALID : ScanResult::NONE;
}
