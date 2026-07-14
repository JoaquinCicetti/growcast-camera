#ifndef WIFI_PORTAL_H
#define WIFI_PORTAL_H

// Recovery captive portal (AP_FALLBACK state), ported from core-main-fw
// lib/AO_LinkManager (vStartAP/vStopAP/vSetupWebServer + handlers), minus the
// mainboard-only IO/LED routes. Serves data/index.html from LittleFS.
//
// Routes:
//   PUT  /credentials  {"ssid","password","claim"?} -> save + reboot
//   GET  /networks?startPointer=N -> [{"ssid","rssi"}]
//   GET  /mac    -> {"mac":"AA:BB:.."}
//   GET  /config -> {"appDomain":"https://<server>"}
//
// Deviations from the mainboard (deliberate):
//   - DNS wildcard "*" instead of "growcast.portal" so phone OSes auto-open
//     the portal (captive-portal probes resolve to us).
//   - The restart after PUT /credentials is scheduled on an esp_timer instead
//     of delaying inside the async handler.
//
// Precondition: camera deinitialized and MQTT stopped (heap for AsyncWebServer).
namespace WifiPortal {

void start();
void loop(); // pump DNS; call from the main loop every ~100ms
void stop();

} // namespace WifiPortal

#endif // WIFI_PORTAL_H
