#ifndef CONFIG_STORE_H
#define CONFIG_STORE_H

#include <Arduino.h>

// Persistent device configuration on NVS (Preferences, namespace "gcam").
// Field set mirrors core-main-fw lib/GrowcastMemory (same getter names where
// the concept exists) so code ported from AO_AWSManager reads familiarly.
// Cameras add: claim token, per-device HTTP token, server url, camera config.
namespace ConfigStore {

bool begin();

// --- WiFi ---
bool hasWifiCredentials();
String getWifiSSID();
String getWifiPass();
void setWifiCredentials(const char *ssid, const char *pass);
void wipeWifi();

// --- Provisioning ---
String getClaimToken();
void setClaimToken(const char *token);
void clearClaimToken();
String getServerUrl(); // host[:port], no scheme; defaults to configSERVER_URL
void setServerUrl(const char *url);

bool getGotCerts(); // ~ FLAG_GOT_CERTS: claim completed, identity persisted
void setGotCerts(bool v);
uint32_t getDeviceID();
void setDeviceID(uint32_t id);
uint32_t getOrgID();
void setOrgID(uint32_t id);
String getDeviceToken();
void setDeviceToken(const char *token);
String getEndpoint(); // AWS IoT endpoint
void setEndpoint(const char *endpoint);
String getEnvironment(); // "dev" | "prod"
void setEnvironment(const char *env);
int32_t getGmtCorrection(); // utcOffsetInSeconds
void setGmtCorrection(int32_t seconds);

String getCertCA();
String getCertClient();
String getCertPrivate();
void setCerts(const char *ca, const char *cert, const char *privateKey);

// --- Camera config (setCameraConfig job, persisted across reboots) ---
bool getCamEnabled();
void setCamEnabled(bool v);
uint32_t getCamPeriodS();
void setCamPeriodS(uint32_t seconds);
uint8_t getCamResolution(); // framesize_t value
void setCamResolution(uint8_t framesize);
uint8_t getCamQuality(); // jpeg_quality 10..63 (lower = better)
void setCamQuality(uint8_t q);
bool getCamFlash();
void setCamFlash(bool v);

// --- OTA handoff across the pre-download reboot ---
bool getOtaUpdate(); // ~ FLAG_OTA_UPDATE
uint32_t getOtaVersion();
void setOtaUpdate(bool pending, uint32_t version);

// --- Destructive ---
void wipeAll(); // deleteDevice / factory reset

} // namespace ConfigStore

#endif // CONFIG_STORE_H
