#ifndef APP_STATE_H
#define APP_STATE_H

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

enum class AppState : uint8_t {
  BOOT,
  SCAN_QR,     // unprovisioned: decode the app-generated QR off the live feed
  JOIN_WIFI,   // STA connect with stored credentials
  CLAIM,       // redeem claim token -> deviceToken + certs
  RUN,         // normal operation: MQTT + periodic capture/upload
  AP_FALLBACK, // recovery captive portal (SoftAP)
};

// Commands flow mqttTask -> main task via commandQueue. Job execution happens
// on the main task; jobId/version travel along so the outcome can be reported
// back on $aws/things/<thing>/jobs/<jobId>/update.
enum class CommandType : uint8_t {
  CAPTURE_NOW,   // requestCapture job
  SET_CONFIG,    // setCameraConfig job
  RESET,         // reset job
  OTA_UPDATE,    // updateFirmware job
  DELETE_WIFI,   // deleteWifiCredentials job
  DELETE_DEVICE, // deleteDevice job (factory reset)
};

// Sparse patch: only fields present in the job payload are applied.
struct CameraConfigPatch {
  bool hasEnabled;
  bool enabled;
  bool hasPeriod;
  uint32_t periodSeconds;
  bool hasResolution;
  uint8_t resolution; // framesize_t value
  bool hasQuality;
  uint8_t quality;
  bool hasFlash;
  bool flash;
};

struct Command {
  CommandType type;
  char jobId[66]; // AWS IoT job ids are up to 64 chars
  int32_t jobVersion;       // expectedVersion for the job update publish
  uint32_t otaVersion;      // updateFirmware target FIRMWARE_VERSION_ID
  CameraConfigPatch config; // setCameraConfig payload
};

// mqttTask exclusively owns the PubSubClient; every other producer publishes
// through this queue. Payloads are truncated to fit — sized for the largest
// message we send (heartbeat / imageUploaded event).
struct PublishMsg {
  char topic[128];
  char payload[768];
};

extern QueueHandle_t commandQueue; // Command, mqttTask -> main
extern QueueHandle_t publishQueue; // PublishMsg, any -> mqttTask

// --- Timeouts / retry policy -------------------------------------------------
// SCAN_QR has no timeout: the device scans until a valid provisioning QR is
// read. The AP portal is reachable via the 3x power-cycle gesture instead.
static const uint32_t WIFI_ATTEMPT_TIMEOUT_MS = 20UL * 1000UL;
static const uint8_t WIFI_ATTEMPTS_BEFORE_GIVEUP = 5;
static const uint32_t WIFI_RETRY_BACKOFF_START_MS = 30UL * 1000UL;
static const uint32_t WIFI_RETRY_BACKOFF_CAP_MS = 5UL * 60UL * 1000UL;
static const uint8_t CLAIM_FAST_RETRIES = 5;
static const uint32_t CLAIM_BACKOFF_START_MS = 10UL * 1000UL;
static const uint32_t CLAIM_BACKOFF_CAP_MS = 2UL * 60UL * 1000UL;
static const uint32_t CLAIM_SLOW_RETRY_MS = 5UL * 60UL * 1000UL;
static const uint32_t AP_IDLE_TIMEOUT_MS = 15UL * 60UL * 1000UL;
static const uint32_t HEARTBEAT_PERIOD_MS = 60UL * 1000UL;

// TLS handshakes need ~35KB contiguous heap (see core-main-fw
// docs/SSL_MEMORY_RECOVERY_GUIDE.md); gate every handshake on this.
static const uint32_t MIN_LARGEST_HEAP_BLOCK_FOR_TLS = 45000;

static const uint32_t DEFAULT_CAPTURE_PERIOD_S = 1800;
static const uint32_t QUOTA_BACKOFF_CAP_S = 6UL * 60UL * 60UL;

#endif // APP_STATE_H
