#ifndef OTA_H
#define OTA_H

#include <stdint.h>

// OTA download+flash, ported from AO_AWSManager::updateFirmware (:640-734):
// GET /api-for-devices/firmware, stream straight into the inactive app
// partition with Update.writeStream(), restart on success.
// Caller must stop MQTT first (frees ~30KB + the radio) and must persist the
// pending-OTA flag handling around the reboot (see main.cpp).
namespace Ota {

// Returns true when the new image is flashed and verified; the caller
// restarts. False leaves the current firmware running.
bool performUpdate(uint32_t version);

} // namespace Ota

#endif // OTA_H
