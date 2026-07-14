#ifndef QR_PROVISIONING_H
#define QR_PROVISIONING_H

#include <stdint.h>

// Decodes the provisioning QR the Growcast app shows on the user's phone:
//   {"v":1,"s":"<ssid>","p":"<pass>","t":"<claimToken>","u":"<server url>"}
// On a valid payload the fields are persisted via ConfigStore and scanOnce()
// returns VALID. Camera must already be in grayscale mode (CameraCtl::initGray).
namespace QrProvisioning {

enum class ScanResult : uint8_t {
  NONE,    // no QR decoded in this frame
  INVALID, // a QR was decoded but its payload is not a provisioning payload
  VALID,   // provisioning payload accepted and persisted
};

bool begin(); // allocates the quirc context (~77KB image buffer -> PSRAM)
void end();

// Grab one frame and try to decode. ~150-400ms per call at QVGA.
ScanResult scanOnce();

} // namespace QrProvisioning

#endif // QR_PROVISIONING_H
