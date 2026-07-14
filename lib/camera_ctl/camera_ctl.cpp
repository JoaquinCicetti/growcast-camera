#include "camera_ctl.h"

#include <esp_heap_caps.h>

#include "board_pins.h"
#include "status_led.h"

static bool initialized = false;
static bool jpegMode = false;
static uint8_t curFramesize = FRAMESIZE_SVGA;
static uint8_t curQuality = 12;

static camera_config_t baseConfig() {
    camera_config_t cfg = {};
    cfg.pin_pwdn = CAM_PIN_PWDN;
    cfg.pin_reset = CAM_PIN_RESET;
    cfg.pin_xclk = CAM_PIN_XCLK;
    cfg.pin_sccb_sda = CAM_PIN_SIOD;
    cfg.pin_sccb_scl = CAM_PIN_SIOC;
    cfg.pin_d7 = CAM_PIN_D7;
    cfg.pin_d6 = CAM_PIN_D6;
    cfg.pin_d5 = CAM_PIN_D5;
    cfg.pin_d4 = CAM_PIN_D4;
    cfg.pin_d3 = CAM_PIN_D3;
    cfg.pin_d2 = CAM_PIN_D2;
    cfg.pin_d1 = CAM_PIN_D1;
    cfg.pin_d0 = CAM_PIN_D0;
    cfg.pin_vsync = CAM_PIN_VSYNC;
    cfg.pin_href = CAM_PIN_HREF;
    cfg.pin_pclk = CAM_PIN_PCLK;
    cfg.xclk_freq_hz = 20000000;
    cfg.ledc_timer = LEDC_TIMER_0;
    cfg.ledc_channel = LEDC_CHANNEL_0;
    cfg.fb_location = CAMERA_FB_IN_PSRAM;
    cfg.grab_mode = CAMERA_GRAB_LATEST;
    return cfg;
}

// PWDN power-cycle between attempts: some OV2640 modules need it after a
// failed SCCB probe (mainboard-equivalent of AO retryInit).
static bool initWithRetry(const camera_config_t &cfg) {
    for (int attempt = 0; attempt < 3; attempt++) {
        esp_err_t err = esp_camera_init(&cfg);
        if (err == ESP_OK) return true;
        log_e("esp_camera_init failed (0x%x), attempt %d", err, attempt + 1);
        esp_camera_deinit();
        pinMode(CAM_PIN_PWDN, OUTPUT);
        digitalWrite(CAM_PIN_PWDN, HIGH); // power down
        delay(200);
        digitalWrite(CAM_PIN_PWDN, LOW);
        delay(200);
    }
    return false;
}

bool CameraCtl::initJpeg(uint8_t framesize, uint8_t quality) {
    if (initialized) deinit();
    camera_config_t cfg = baseConfig();
    cfg.pixel_format = PIXFORMAT_JPEG;
    cfg.frame_size = static_cast<framesize_t>(framesize);
    cfg.jpeg_quality = quality;
    cfg.fb_count = 1;
    if (!initWithRetry(cfg)) return false;
    initialized = true;
    jpegMode = true;
    curFramesize = framesize;
    curQuality = quality;
    return true;
}

bool CameraCtl::initGray() {
    if (initialized) deinit();
    camera_config_t cfg = baseConfig();
    cfg.pixel_format = PIXFORMAT_GRAYSCALE;
#if defined(QR_SCAN_VGA)
    cfg.frame_size = FRAMESIZE_VGA;
#else
    cfg.frame_size = FRAMESIZE_QVGA;
#endif
    cfg.fb_count = 2;
    if (!initWithRetry(cfg)) return false;
    // QR scans mostly target a bright phone screen in a darker scene: default
    // AE meters the whole frame and blows the screen out, bleeding white over
    // the black modules until they are undecodable. Bias exposure down and
    // cap gain so the screen stays in range.
    sensor_t *s = esp_camera_sensor_get();
    if (s != nullptr) {
        s->set_ae_level(s, -2);
        s->set_gainceiling(s, GAINCEILING_2X);
    }
    initialized = true;
    jpegMode = false;
    return true;
}

void CameraCtl::deinit() {
    if (!initialized) return;
    esp_camera_deinit();
    initialized = false;
}

bool CameraCtl::isInitialized() { return initialized; }

bool CameraCtl::applyConfig(uint8_t framesize, uint8_t quality) {
    if (!initialized || !jpegMode) return initJpeg(framesize, quality);
    if (framesize == curFramesize && quality == curQuality) return true;

    // A framesize change needs a full reinit: the driver's framebuffers were
    // sized at init, and set_framesize on a larger frame overflows them.
    if (framesize != curFramesize) return initJpeg(framesize, quality);

    sensor_t *s = esp_camera_sensor_get();
    if (s != nullptr && s->set_quality(s, quality) == 0) {
        curQuality = quality;
        return true;
    }
    log_w("runtime quality change failed, reinitializing");
    return initJpeg(framesize, quality);
}

bool CameraCtl::capture(JpegImage &out, bool useFlash) {
    out = {};
    if (!initialized || !jpegMode) return false;

    if (useFlash) {
        StatusLed::flashOn();
        delay(120); // let auto-exposure adapt to the flash
    }

    // Discard stale frames so the JPEG reflects the current scene/flash.
    for (int i = 0; i < 2; i++) {
        camera_fb_t *warm = esp_camera_fb_get();
        if (warm != nullptr) esp_camera_fb_return(warm);
    }

    camera_fb_t *fb = esp_camera_fb_get();
    if (useFlash) StatusLed::flashOff();
    if (fb == nullptr) {
        log_e("fb_get returned NULL");
        return false;
    }

    uint8_t *copy = static_cast<uint8_t *>(heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM));
    if (copy == nullptr) {
        esp_camera_fb_return(fb);
        log_e("PSRAM alloc of %u bytes failed", fb->len);
        return false;
    }
    memcpy(copy, fb->buf, fb->len);
    out.buf = copy;
    out.len = fb->len;
    out.width = fb->width;
    out.height = fb->height;
    esp_camera_fb_return(fb);
    return true;
}

camera_fb_t *CameraCtl::captureGray() {
    if (!initialized || jpegMode) return nullptr;
    return esp_camera_fb_get();
}

void CameraCtl::fbReturn(camera_fb_t *fb) {
    if (fb != nullptr) esp_camera_fb_return(fb);
}
