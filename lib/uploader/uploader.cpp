#include "uploader.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <time.h>

#include "app_state.h"
#include "aws_iot.h"
#include "camera_ctl.h"
#include "config_store.h"
#include "growcast_api.h"

static uint32_t quotaMultiplier = 1;

uint32_t Uploader::effectivePeriodS() {
    uint32_t base = ConfigStore::getCamPeriodS();
    uint64_t effective = static_cast<uint64_t>(base) * quotaMultiplier;
    if (effective > QUOTA_BACKOFF_CAP_S) effective = QUOTA_BACKOFF_CAP_S;
    return static_cast<uint32_t>(effective);
}

static void noteQuota() {
    if (quotaMultiplier < 64) quotaMultiplier *= 2;
    log_w("[UPLOAD:QUOTA] effective period now %us", Uploader::effectivePeriodS());
}

UploadOutcome Uploader::runCycle(bool force) {
    if (!force && !ConfigStore::getCamEnabled()) return UploadOutcome::SKIPPED_DISABLED;

    // The upload handshake needs a second TLS context next to MQTT's. If the
    // gate fails, degrade gracefully: pause MQTT for this cycle (jobs are
    // re-fetched via $next/get on reconnect, nothing is lost).
    bool pausedMqtt = false;
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < MIN_LARGEST_HEAP_BLOCK_FOR_TLS) {
        log_w("[UPLOAD:HEAP] pausing MQTT for this cycle");
        AwsIot::pauseForUpload();
        pausedMqtt = true;
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < MIN_LARGEST_HEAP_BLOCK_FOR_TLS) {
            AwsIot::resume();
            return UploadOutcome::SKIPPED_HEAP;
        }
    }

    UploadOutcome outcome = UploadOutcome::API_FAIL;
    JpegImage img = {};

    do {
        if (!CameraCtl::capture(img, ConfigStore::getCamFlash())) {
            outcome = UploadOutcome::CAPTURE_FAIL;
            break;
        }
        time_t takenAt = time(nullptr);

        String url, key;
        ApiResult res = GrowcastApi::requestUpload(img.len, url, key);
        if (res == ApiResult::QUOTA) {
            noteQuota();
            outcome = UploadOutcome::QUOTA;
            break;
        }
        if (res != ApiResult::OK) break;

        // One immediate retry on a failed PUT, then drop the frame (never
        // confirm an object that isn't there; orphaned keys are server GC'd).
        res = GrowcastApi::putImage(url, img.buf, img.len);
        if (res != ApiResult::OK) res = GrowcastApi::putImage(url, img.buf, img.len);
        if (res != ApiResult::OK) break;

        ApiResult confirmed = ApiResult::RETRY;
        for (int attempt = 0; attempt < 3 && confirmed != ApiResult::OK; attempt++) {
            if (attempt > 0) delay(5000);
            confirmed = GrowcastApi::confirmUpload(key, img.width, img.height, takenAt);
            if (confirmed == ApiResult::REJECTED || confirmed == ApiResult::QUOTA) break;
        }
        if (confirmed == ApiResult::QUOTA) {
            noteQuota();
            outcome = UploadOutcome::QUOTA;
            break;
        }
        if (confirmed != ApiResult::OK) break;

        quotaMultiplier = 1;
        AwsIot::publishImageUploaded(key.c_str(), img.len, img.width, img.height, takenAt);
        log_i("[UPLOAD:OK] key=%s size=%u", key.c_str(), img.len);
        outcome = UploadOutcome::OK;
    } while (false);

    if (img.buf != nullptr) free(img.buf);
    if (pausedMqtt) AwsIot::resume();
    return outcome;
}
