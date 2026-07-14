#include "status_led.h"

#include <esp_timer.h>

#include "board_pins.h"

// Each pattern is a cycle of 50ms slots, LSB first: bit set = LED on.
struct PatternDef {
    uint64_t mask;
    uint8_t len; // slots in the cycle, <= 64
};

// clang-format off
static const PatternDef DEFS[] = {
    /* OFF          */ {0x0, 1},
    /* SOLID        */ {0x1, 1},
    /* BLINK_5HZ    */ {0x3, 4},                    // 100ms on / 100ms off
    /* BLINK_1HZ    */ {0x3FF, 20},                 // 500ms on / 500ms off
    /* BLINK_SLOW   */ {0xFFFFF, 40},               // 1s on / 1s off
    /* DOUBLE_BLINK */ {0xF0F, 24},                 // 2 blips + pause
    /* TRIPLE_BLINK */ {0xF0F0F, 32},               // 3 blips + pause
    /* FLICKER_10HZ */ {0x1, 2},                    // 50ms on / 50ms off
    /* CAMERA_FAULT */ {0xFFC3FF0FFCULL, 60},       // long-long-long + pause
};
// clang-format on

static volatile uint8_t currentPattern = 0;
static volatile uint8_t slot = 0;
static esp_timer_handle_t tickTimer = nullptr;

static void tick(void *) {
    const PatternDef &def = DEFS[currentPattern];
    uint8_t s = slot;
    if (s >= def.len) s = 0;
    bool on = (def.mask >> s) & 1;
    // Active LOW
    digitalWrite(PIN_LED_STATUS, on ? LOW : HIGH);
    slot = (s + 1) % def.len;
}

void StatusLed::begin() {
    pinMode(PIN_LED_STATUS, OUTPUT);
    digitalWrite(PIN_LED_STATUS, HIGH);
    pinMode(PIN_LED_FLASH, OUTPUT);
    digitalWrite(PIN_LED_FLASH, LOW);

    esp_timer_create_args_t args = {};
    args.callback = &tick;
    args.name = "statusLed";
    esp_timer_create(&args, &tickTimer);
    esp_timer_start_periodic(tickTimer, 50 * 1000); // 50ms
}

void StatusLed::set(Pattern p) {
    // Idempotent: callers may re-assert the pattern every tick (RUN does);
    // resetting the phase would freeze multi-slot patterns at slot 0.
    if (currentPattern == static_cast<uint8_t>(p)) return;
    currentPattern = static_cast<uint8_t>(p);
    slot = 0;
}

void StatusLed::flashBlip(uint8_t times) {
    for (uint8_t i = 0; i < times; i++) {
        digitalWrite(PIN_LED_FLASH, HIGH);
        delay(60);
        digitalWrite(PIN_LED_FLASH, LOW);
        if (i + 1 < times) delay(90);
    }
}

void StatusLed::flashError() {
    digitalWrite(PIN_LED_FLASH, HIGH);
    delay(600);
    digitalWrite(PIN_LED_FLASH, LOW);
}

void StatusLed::flashOn() { digitalWrite(PIN_LED_FLASH, HIGH); }
void StatusLed::flashOff() { digitalWrite(PIN_LED_FLASH, LOW); }
