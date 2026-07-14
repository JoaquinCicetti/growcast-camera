#ifndef CAMERA_CTL_H
#define CAMERA_CTL_H

#include <Arduino.h>
#include <esp_camera.h>

// A captured JPEG, copied out of the driver framebuffer into PSRAM so the
// framebuffer can be returned before any network I/O starts. Caller frees buf.
struct JpegImage {
    uint8_t *buf;
    size_t len;
    uint16_t width;
    uint16_t height;
};

// Single owner of the esp_camera driver. Two profiles:
//   - JPEG (RUN): configurable framesize/quality, fb_count=1, PSRAM fb
//   - GRAYSCALE QVGA (SCAN_QR): raw frames fed to quirc, fb_count=2
namespace CameraCtl {

bool initJpeg(uint8_t framesize, uint8_t quality);
bool initGray();
void deinit();
bool isInitialized();

// Runtime-adjust the JPEG profile; falls back to reinit when needed.
bool applyConfig(uint8_t framesize, uint8_t quality);

// Warm up (discard stale frames), optionally fire the flash LED around the
// exposure, copy the JPEG into a PSRAM buffer and return the framebuffer.
bool capture(JpegImage &out, bool useFlash);

// Raw grayscale frame for QR scanning. Caller must fbReturn() promptly.
camera_fb_t *captureGray();
void fbReturn(camera_fb_t *fb);

} // namespace CameraCtl

#endif // CAMERA_CTL_H
