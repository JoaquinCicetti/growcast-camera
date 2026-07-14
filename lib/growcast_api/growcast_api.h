#ifndef GROWCAST_API_H
#define GROWCAST_API_H

#include <Arduino.h>
#include <time.h>

enum class ApiResult : uint8_t {
    OK,
    REJECTED, // 4xx: bad/expired token, revoked device — caller decides how hard to fail
    QUOTA,    // 429/403 on upload endpoints — back off, retry later
    RETRY,    // 5xx / network error / timeout
};

// HTTPS client for the growcast API (dev/app.growcast.io) and the S3 presigned
// PUT. TLS is validated against Amazon Root CA 1 (API is behind ACM; S3 and
// IoT chain to the same root). Under -D MOCK_SERVER everything is plain HTTP
// against mock-server/. All calls run on the main task.
namespace GrowcastApi {

// X.509 validation needs wall-clock time. Call after WiFi, before any TLS.
bool ntpSync();

// GET /api-for-devices/claim?token&mac&hardware
// On 200: persists id/org/deviceToken/certs/endpoint/environment/utcOffset via
// ConfigStore, sets gotCerts, clears the (single-use) claim token.
ApiResult claim();

// GET /api-for-devices/camera/upload-request?id&token&mac&size
ApiResult requestUpload(size_t size, String &urlOut, String &keyOut);

// Raw PUT of the JPEG to the presigned URL.
ApiResult putImage(const String &url, const uint8_t *buf, size_t len);

// GET /api-for-devices/camera/confirm-upload?id&token&mac&key&width&height&ts
ApiResult confirmUpload(const String &key, uint16_t width, uint16_t height, time_t takenAt);

// OTA download URL (deviceToken auth — see docs/growcast-app-plan.md).
String firmwareUrl(uint32_t version);

} // namespace GrowcastApi

#endif // GROWCAST_API_H
