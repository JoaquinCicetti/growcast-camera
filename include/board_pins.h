#ifndef BOARD_PINS_H
#define BOARD_PINS_H

#if defined(BOARD_AITHINKER_CAM)

// AI-Thinker ESP32-CAM (module label "ESP32-S"), OV2640.
#define CAM_PIN_PWDN 32
#define CAM_PIN_RESET -1 // not wired; use PWDN power cycling
#define CAM_PIN_XCLK 0   // shared with the boot strap pin — no runtime button available
#define CAM_PIN_SIOD 26
#define CAM_PIN_SIOC 27
#define CAM_PIN_D7 35
#define CAM_PIN_D6 34
#define CAM_PIN_D5 39
#define CAM_PIN_D4 36
#define CAM_PIN_D3 21
#define CAM_PIN_D2 19
#define CAM_PIN_D1 18
#define CAM_PIN_D0 5
#define CAM_PIN_VSYNC 25
#define CAM_PIN_HREF 23
#define CAM_PIN_PCLK 22

#define PIN_LED_STATUS 33 // small red LED, active LOW
#define PIN_LED_FLASH 4   // white high-power flash LED, active HIGH (shares SD HS2_DATA1 — SD unusable)

#else
#error "No board pin map: define BOARD_AITHINKER_CAM (see platformio.ini)"
#endif

#endif // BOARD_PINS_H
