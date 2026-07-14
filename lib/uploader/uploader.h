#ifndef UPLOADER_H
#define UPLOADER_H

#include <stdint.h>

enum class UploadOutcome : uint8_t {
    OK,
    SKIPPED_DISABLED, // capturing disabled via setCameraConfig
    SKIPPED_HEAP,     // TLS heap gate failed even after pausing MQTT
    CAPTURE_FAIL,
    QUOTA,    // upload-request said 429/403 — effective period doubled
    API_FAIL, // request/PUT/confirm failed after retries
};

// One capture -> upload-request -> presigned PUT -> confirm cycle, run on the
// main task. Sequencing (plan "memory choreography"): the framebuffer is
// copied to PSRAM and returned BEFORE any network I/O; if the TLS heap gate
// fails, MQTT is paused for the cycle and resumed after.
namespace Uploader {

UploadOutcome runCycle(bool force); // force = requestCapture job (ignores enabled flag)

// Capture period including quota backoff (doubles on QUOTA, capped, resets on success).
uint32_t effectivePeriodS();

} // namespace Uploader

#endif // UPLOADER_H
