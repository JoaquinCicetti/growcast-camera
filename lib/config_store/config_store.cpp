#include "config_store.h"

#include <Preferences.h>

#include "secrets.h"

// NVS keys are <=15 chars. One shared handle; Preferences commits per put.
static Preferences prefs;

static const char *NS = "gcam";

bool ConfigStore::begin() { return prefs.begin(NS, false); }

// --- WiFi ---
bool ConfigStore::hasWifiCredentials() { return prefs.isKey("ssid") && getWifiSSID().length() > 0; }
String ConfigStore::getWifiSSID() { return prefs.getString("ssid", ""); }
String ConfigStore::getWifiPass() { return prefs.getString("pass", ""); }
void ConfigStore::setWifiCredentials(const char *ssid, const char *pass) {
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
}
void ConfigStore::wipeWifi() {
    prefs.remove("ssid");
    prefs.remove("pass");
}

// --- Provisioning ---
String ConfigStore::getClaimToken() { return prefs.getString("claimTok", ""); }
void ConfigStore::setClaimToken(const char *token) { prefs.putString("claimTok", token); }
void ConfigStore::clearClaimToken() { prefs.remove("claimTok"); }

String ConfigStore::getServerUrl() {
    String url = prefs.getString("srvUrl", "");
    return url.length() > 0 ? url : String(configSERVER_URL);
}
void ConfigStore::setServerUrl(const char *url) { prefs.putString("srvUrl", url); }

bool ConfigStore::getGotCerts() { return prefs.getBool("gotCerts", false); }
void ConfigStore::setGotCerts(bool v) { prefs.putBool("gotCerts", v); }
uint32_t ConfigStore::getDeviceID() { return prefs.getUInt("devId", 0); }
void ConfigStore::setDeviceID(uint32_t id) { prefs.putUInt("devId", id); }
uint32_t ConfigStore::getOrgID() { return prefs.getUInt("orgId", 0); }
void ConfigStore::setOrgID(uint32_t id) { prefs.putUInt("orgId", id); }
String ConfigStore::getDeviceToken() { return prefs.getString("devTok", ""); }
void ConfigStore::setDeviceToken(const char *token) { prefs.putString("devTok", token); }
String ConfigStore::getEndpoint() { return prefs.getString("endpoint", ""); }
void ConfigStore::setEndpoint(const char *endpoint) { prefs.putString("endpoint", endpoint); }
String ConfigStore::getEnvironment() { return prefs.getString("env", "dev"); }
void ConfigStore::setEnvironment(const char *env) { prefs.putString("env", env); }
int32_t ConfigStore::getGmtCorrection() { return prefs.getInt("utcOff", 0); }
void ConfigStore::setGmtCorrection(int32_t seconds) { prefs.putInt("utcOff", seconds); }

String ConfigStore::getCertCA() { return prefs.getString("certCa", ""); }
String ConfigStore::getCertClient() { return prefs.getString("certCl", ""); }
String ConfigStore::getCertPrivate() { return prefs.getString("certPk", ""); }
void ConfigStore::setCerts(const char *ca, const char *cert, const char *privateKey) {
    prefs.putString("certCa", ca);
    prefs.putString("certCl", cert);
    prefs.putString("certPk", privateKey);
}

// --- Camera config ---
bool ConfigStore::getCamEnabled() { return prefs.getBool("camEn", true); }
void ConfigStore::setCamEnabled(bool v) { prefs.putBool("camEn", v); }
uint32_t ConfigStore::getCamPeriodS() { return prefs.getUInt("camPer", 1800); }
void ConfigStore::setCamPeriodS(uint32_t seconds) { prefs.putUInt("camPer", seconds); }
uint8_t ConfigStore::getCamResolution() {
    // FRAMESIZE_SVGA == 9 in esp_camera's framesize_t; kept numeric so this
    // module does not depend on the camera driver headers.
    return prefs.getUChar("camRes", 9);
}
void ConfigStore::setCamResolution(uint8_t framesize) { prefs.putUChar("camRes", framesize); }
uint8_t ConfigStore::getCamQuality() { return prefs.getUChar("camQ", 12); }
void ConfigStore::setCamQuality(uint8_t q) { prefs.putUChar("camQ", q); }
bool ConfigStore::getCamFlash() { return prefs.getBool("camFlash", false); }
void ConfigStore::setCamFlash(bool v) { prefs.putBool("camFlash", v); }

// --- OTA ---
bool ConfigStore::getOtaUpdate() { return prefs.getBool("otaPend", false); }
uint32_t ConfigStore::getOtaVersion() { return prefs.getUInt("otaVer", 0); }
void ConfigStore::setOtaUpdate(bool pending, uint32_t version) {
    prefs.putBool("otaPend", pending);
    prefs.putUInt("otaVer", version);
}

// --- Destructive ---
void ConfigStore::wipeAll() { prefs.clear(); }
