#include "wifi_portal.h"

#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPAsyncWebServer.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <esp_timer.h>

#include "config_store.h"
#include "secrets.h"

static const char *apSSID = "GROWCAST CAM";
static const char *apPASS = "growcast";
static const uint16_t DNS_PORT = 53;
static const uint8_t MAX_NETWORKS = 18;

static AsyncWebServer server(80);
static DNSServer dnsServer;
static bool running = false;
static esp_timer_handle_t restartTimer = nullptr;

struct NetworkEntry {
    char ssid[33];
    int32_t rssi;
};
static NetworkEntry networks[MAX_NETWORKS];
static uint8_t netCount = 0;

static void scheduleRestart() {
    if (restartTimer == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = [](void *) { ESP.restart(); };
        args.name = "portalRestart";
        esp_timer_create(&args, &restartTimer);
    }
    esp_timer_start_once(restartTimer, 800 * 1000);
}

// Scan before bringing the AP up (STA mode scan, then switch).
static void scanNetworks() {
    WiFi.mode(WIFI_MODE_STA);
    int16_t found = WiFi.scanNetworks();
    netCount = 0;
    for (int16_t i = 0; i < found && netCount < MAX_NETWORKS; i++) {
        String ssid = WiFi.SSID(i);
        if (ssid.length() == 0) continue;
        strncpy(networks[netCount].ssid, ssid.c_str(), sizeof(networks[netCount].ssid) - 1);
        networks[netCount].ssid[sizeof(networks[netCount].ssid) - 1] = '\0';
        networks[netCount].rssi = WiFi.RSSI(i);
        netCount++;
    }
    WiFi.scanDelete();
    log_i("[AP:SCAN_DONE] count=%u", netCount);
}

static void handlePutCredentialsBody(AsyncWebServerRequest *req, uint8_t *data, size_t len,
                                     size_t index, size_t total) {
    // Bodies here are tiny; accumulate defensively in case of chunking.
    static char body[512];
    if (total == 0) {
        req->send(400, "text/plain", "Empty body");
        return;
    }
    if (total >= sizeof(body)) {
        req->send(413, "text/plain", "Body too large");
        return;
    }
    memcpy(body + index, data, len);
    if (index + len < total) return; // wait for the last chunk
    body[total] = '\0';

    StaticJsonDocument<512> doc;
    if (deserializeJson(doc, body, total) != DeserializationError::Ok) {
        req->send(400, "text/plain", "Invalid JSON");
        return;
    }
    if (!doc.containsKey("ssid") || !doc.containsKey("password")) {
        req->send(400, "text/plain", "JSON missing required 'ssid' or 'password'");
        return;
    }

    ConfigStore::setWifiCredentials(doc["ssid"], doc["password"]);
    const char *claim = doc["claim"];
    if (claim != nullptr && strlen(claim) > 0) {
        ConfigStore::setClaimToken(claim);
    }

    log_i("[AP:PUT_credentials] saved, restarting");
    req->send(200, "text/plain", "OK");
    scheduleRestart();
}

static void handleGetNetworks(AsyncWebServerRequest *req) {
    if (!req->hasParam("startPointer")) {
        req->send(400, "text/plain", "Bad param (startPointer)");
        return;
    }
    StaticJsonDocument<1536> doc;
    JsonArray array = doc.to<JsonArray>();
    for (uint8_t i = 0; i < netCount; i++) {
        JsonObject obj = array.createNestedObject();
        obj["ssid"] = networks[i].ssid;
        obj["rssi"] = networks[i].rssi;
    }
    char response[1536];
    serializeJson(doc, response, sizeof(response));
    req->send(200, "application/json", response);
}

static void handleGetMac(AsyncWebServerRequest *req) {
    uint8_t mac[6];
    WiFi.macAddress(mac);
    char jsonBuffer[64];
    snprintf(jsonBuffer, sizeof(jsonBuffer), "{\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\"}", mac[0],
             mac[1], mac[2], mac[3], mac[4], mac[5]);
    req->send(200, "application/json", jsonBuffer);
}

static void handleGetConfig(AsyncWebServerRequest *req) {
    char jsonBuffer[96];
    snprintf(jsonBuffer, sizeof(jsonBuffer), "{\"appDomain\":\"https://%s\"}",
             ConfigStore::getServerUrl().c_str());
    req->send(200, "application/json", jsonBuffer);
}

static void setupWebServer() {
    server.serveStatic("/", LittleFS, "/").setDefaultFile("index.html").setCacheControl("max-age=3600");
    server.onNotFound([](AsyncWebServerRequest *request) {
        request->send(LittleFS, "/index.html", "text/html");
    });
    server.on("/credentials", HTTP_PUT, [](AsyncWebServerRequest *req) {}, NULL,
              handlePutCredentialsBody);
    server.on("/networks", HTTP_GET, handleGetNetworks);
    server.on("/mac", HTTP_GET, handleGetMac);
    server.on("/config", HTTP_GET, handleGetConfig);
}

void WifiPortal::start() {
    if (running) return;

    scanNetworks();

    // vStartAP port: SSID = "GROWCAST CAM - <last 5 of MAC>", ch 11, 1 client.
    WiFi.mode(WIFI_MODE_AP);
    delay(1000);
    String macStr = WiFi.macAddress();
    char sapSsid[64];
    const char *lastFive = macStr.length() >= 5 ? macStr.c_str() + macStr.length() - 5 : macStr.c_str();
    snprintf(sapSsid, sizeof(sapSsid), "%s - %s", apSSID, lastFive);
    while (!WiFi.softAP(sapSsid, apPASS, 11, 0, 1)) {
        log_w("[AP:RETRY]");
        delay(100);
    }

    dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
    setupWebServer();
    server.begin();
    running = true;
    log_i("[AP:READY] ssid=%s ip=%s", sapSsid, WiFi.softAPIP().toString().c_str());
}

void WifiPortal::loop() {
    if (running) dnsServer.processNextRequest();
}

void WifiPortal::stop() {
    if (!running) return;
    dnsServer.stop();
    server.end();
    WiFi.scanDelete();
    WiFi.softAPdisconnect(true);
    running = false;
}
