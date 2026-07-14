# node-32-camera

Growcast standalone camera node: an AI-Thinker ESP32-CAM ("ESP32-S" module) that
provisions itself by **scanning a QR code** shown in the Growcast web app, then
periodically captures JPEGs and uploads them to S3, configured over AWS IoT MQTT
jobs. It skips the mainboard entirely — the camera is its own trusted device.

The backend/webapp counterpart is specified in **`docs/growcast-app-plan.md`**
(implementation plan for the `webapp` repo — claim endpoint, presigned uploads,
jobs, Add Camera wizard). The device contract below is frozen; both sides build
against it.

## How provisioning works

```
Growcast app                        ESP32-CAM
┌─────────────────────┐
│ "Add camera"        │             power on, no config
│ WiFi ssid/pass form │             → SCAN_QR (LED blinks fast)
│ + claim token       │
│ ┌─────────────────┐ │
│ │      QR         │ │  ──scan──▶  decode {v,s,p,t,u}
│ └─────────────────┘ │             → join WiFi
└─────────────────────┘             → GET /api-for-devices/claim?token&mac&hardware
                                    ← id, org, deviceToken, IoT certs, endpoint
                                    → MQTT (thing <env>-device_<id>), jobs, heartbeat
                                    → capture → presigned PUT to S3 → confirm
```

- **QR payload** (built client-side; WiFi creds never reach the server):
  `{"v":1,"s":"<ssid>","p":"<pass>","t":"<claimToken>","u":"<server url>","i":<initial capture interval s, optional>}`
- **Fallback**: rapid power-cycle 3× (each within 30 s of boot) → captive portal
  AP `GROWCAST CAM - <MAC>` (password `growcast`), page served from `data/`.
  The portal form accepts WiFi credentials + an optional claim code.
- **MQTT jobs**: `setCameraConfig {enabled, periodSeconds, resolution?, quality?, flash?}`,
  `requestCapture`, `reset`, `updateFirmware {expectedVersion}`,
  `deleteWifiCredentials`, `deleteDevice`.
- **Telemetry**: heartbeat every 60 s on `<env>/info/<org>/<id>`; `imageUploaded`
  / `connectionLost` (LWT) / `connectionRestored` events on `<env>/event/<org>/<id>`.

## Build & flash

```bash
cp include/secrets.h.example include/secrets.h   # adjust HARDWARE_VERSION etc.
pio run -e esp32cam-dev                          # or esp32cam-prod / esp32cam-mock
pio run -e esp32cam-dev -t uploadfs              # portal page → LittleFS (once)
pio run -e esp32cam-dev -t upload
pio device monitor
```

Envs (`platformio.ini`): `esp32cam-dev` (dev.growcast.io), `esp32cam-prod`
(app.growcast.io), `esp32cam-mock` (plain HTTP against `mock-server/`, host set
via `configSERVER_URL` in `secrets.h`).

## Develop without the backend: mock-server

```bash
cd mock-server && npm install && npm start      # http://localhost:4000
```

Serves the captive-portal page for browser development AND fakes the device
API (`/claim`, `/camera/upload-request`, `PUT /mock-s3/*`, `/camera/confirm-upload`,
`/firmware`). Uploaded frames land in `mock-server/uploads/` and are browsable
at `/gallery`. Flags: `QUOTA=1` (429 backoff path), `EXPIRED=1` (claim 404),
`FAIL=<endpoint>` (500s), `CLAIM_TOKEN=GC-...` (pin the accepted token),
`FIRMWARE_FILE=fw.bin` (OTA). MQTT is not mocked — mock mode exercises
QR → claim → upload; jobs/OTA-over-jobs need the real dev backend.

## Architecture (src/ + lib/)

| Module | Responsibility |
|---|---|
| `src/main.cpp` | Owns the state machine: `BOOT → SCAN_QR → JOIN_WIFI → CLAIM → RUN`, plus `AP_FALLBACK`; executes job commands |
| `lib/config_store` | NVS (Preferences `gcam`): WiFi, claim/device tokens, certs, camera config, OTA flag |
| `lib/camera_ctl` | esp_camera profiles (JPEG for capture, grayscale QVGA for QR), capture-to-PSRAM |
| `lib/qr_provisioning` | quirc decode loop + payload validation/persistence |
| `lib/wifi_portal` | SoftAP + wildcard-DNS captive portal + `data/index.html` |
| `lib/growcast_api` | HTTPS: claim, upload-request, presigned PUT, confirm, firmware URL; NTP |
| `lib/uploader` | Capture→upload cycle: heap gating, retries, quota backoff |
| `lib/aws_iot` | mqttTask owning PubSubClient: mTLS connect + LWT, jobs engine (flush + notify-next), heartbeat |
| `lib/ota` | `Update.writeStream` OTA (dual app partitions) |
| `lib/boot_counter` | Rapid power-cycle portal gesture (no button on this board) |
| `lib/status_led` | GPIO33 pattern driver + GPIO4 flash |
| `lib/quirc` | Vendored QR decoder (dlbeer/quirc, ISC) |

Reference implementation this mirrors: `../core-main-fw` (`AO_AWSManager` jobs
protocol, `AO_LinkManager` portal, `BootGuard`). Deliberate differences: modern
espressif32@6.x platform, NVS instead of the AES-EEPROM blob, an MQTT LWT, the
jobs flush **executes** queued jobs instead of rejecting them, and wildcard
captive-portal DNS.

## LED codes (red LED, GPIO33)

| Pattern | Meaning |
|---|---|
| fast blink (5 Hz) | scanning for QR |
| 1 Hz blink | joining WiFi |
| double-blink + pause | claiming |
| solid | running, MQTT connected |
| slow blink | running, MQTT down |
| triple-blink + pause | portal (AP) mode |
| rapid flicker | OTA in progress |
| long-long-long + pause | camera fault |

Flash LED blips: 2× = QR accepted, 3× = claim OK.

## Memory ground rules (original ESP32, 4 MB flash)

- Framebuffers and JPEG copies live in **PSRAM**; the framebuffer is returned
  **before any network I/O**.
- Every TLS handshake is gated on `largest_free_block ≥ 45 KB`
  (see `core-main-fw/docs/SSL_MEMORY_RECOVERY_GUIDE.md`). If an upload can't
  pass the gate, MQTT is paused for that cycle and resumed after.
- AsyncWebServer (portal) never runs concurrently with TLS or the camera.

## Coordination items (backend must match — see docs/growcast-app-plan.md §8)

- `HARDWARE_VERSION = 29` placeholder — reserve the real camera hardware id in
  `common/src/devices.ts` (8 is taken by CO2).
- `/api-for-devices/firmware` must accept camera auth (`id+deviceToken+mac`).
- `environment` returned by claim must be the 3-char topic prefix the IoT
  policy expects (`getEnvPrefix`), same as `/setup` returns today.
