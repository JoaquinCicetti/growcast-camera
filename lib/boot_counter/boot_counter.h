#ifndef BOOT_COUNTER_H
#define BOOT_COUNTER_H

#include <stdint.h>

// Rapid power-cycle detector, adapted from core-main-fw lib/BootGuard.
// The AI-Thinker board has no free user button (GPIO0 drives the camera
// clock), so rapid RST presses / power cycles (each within 30s of boot) are
// the gestures: begin() increments an NVS counter and arms a 30s one-shot
// that clears it; a boot that survives 30s counts as normal.
//   3-5 rapid cycles -> AP portal
//   6+  rapid cycles -> wipe credentials (back to QR scan)
namespace BootCounter {

static const uint8_t PORTAL_THRESHOLD = 3;
static const uint8_t WIPE_THRESHOLD = 6;

void begin();
// True on the 3rd..5th rapid cycle. Does NOT clear the counter: further
// rapid cycles escalate to the wipe gesture (the 30s timer clears it).
bool portalRequested();
// True on the 6th+ rapid cycle. Reading it clears the counter so the next
// boot (post-wipe) starts fresh.
bool wipeRequested();

} // namespace BootCounter

#endif // BOOT_COUNTER_H
