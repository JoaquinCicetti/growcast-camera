#ifndef STATUS_LED_H
#define STATUS_LED_H

#include <Arduino.h>

// Pattern driver for the on-board red status LED (GPIO33, active LOW) and the
// white flash LED (GPIO4). Patterns run from a 50ms esp_timer tick; no task.
namespace StatusLed {

enum class Pattern : uint8_t {
  OFF,
  SOLID,        // RUN, MQTT connected
  BLINK_5HZ,    // SCAN_QR
  BLINK_1HZ,    // JOIN_WIFI
  BLINK_SLOW,   // RUN degraded (MQTT down), 0.5 Hz
  DOUBLE_BLINK, // CLAIM
  TRIPLE_BLINK, // AP_FALLBACK
  FLICKER_10HZ, // OTA in progress
  CAMERA_FAULT, // long-long-long + pause
};

void begin();
void set(Pattern p);

// Flash LED (GPIO4). blip() blocks ~150ms per blip — call from main task only
// (QR decode feedback). errorFlash() is one long ~600ms flash (invalid QR).
// on()/off() bracket an exposure when flash is enabled.
void flashBlip(uint8_t times);
void flashError();
void flashOn();
void flashOff();

} // namespace StatusLed

#endif // STATUS_LED_H
