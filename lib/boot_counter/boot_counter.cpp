#include "boot_counter.h"

#include <Preferences.h>
#include <esp_system.h>
#include <esp_timer.h>

// Same namespace/key scheme as core-main-fw lib/BootGuard (Preferences "bgd").
static Preferences bootPrefs;
static uint8_t cyclesAtBoot = 0;
static esp_timer_handle_t clearTimer = nullptr;

static void clearCounter(void *) {
    bootPrefs.putUChar("cycle_n", 0);
}

void BootCounter::begin() {
    bootPrefs.begin("bgd", false);
    // Only a real power cycle (or the EN/RST button) counts as the gesture.
    // ESP.restart() (reset jobs, OTA, NTP recovery) must not accumulate, or a
    // queued chain of firmware restarts would drop a healthy deployed camera
    // into portal mode.
    if (esp_reset_reason() == ESP_RST_POWERON) {
        cyclesAtBoot = bootPrefs.getUChar("cycle_n", 0) + 1;
    } else {
        cyclesAtBoot = 0;
    }
    bootPrefs.putUChar("cycle_n", cyclesAtBoot);

    esp_timer_create_args_t args = {};
    args.callback = &clearCounter;
    args.name = "bootCounter";
    esp_timer_create(&args, &clearTimer);
    esp_timer_start_once(clearTimer, 30ULL * 1000 * 1000); // 30s
}

bool BootCounter::portalRequested() {
    // Counter intentionally NOT cleared: RST presses 4 and 5 land back in the
    // portal, the 6th escalates to wipeRequested(). The 30s timer clears it.
    return cyclesAtBoot >= PORTAL_THRESHOLD && cyclesAtBoot < WIPE_THRESHOLD;
}

bool BootCounter::wipeRequested() {
    if (cyclesAtBoot >= WIPE_THRESHOLD) {
        bootPrefs.putUChar("cycle_n", 0);
        cyclesAtBoot = 0;
        return true;
    }
    return false;
}
