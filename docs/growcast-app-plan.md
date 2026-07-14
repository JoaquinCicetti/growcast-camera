# Growcast Camera — Backend & Webapp Implementation Plan

Hand-off document for the server/app side of the ESP32-CAM product. The device firmware is
being implemented separately in `/Users/joaquincicetti/job/growcast/camera` **against the exact
contract in §2** — everything else in this doc is yours to implement in the webapp monorepo
(`/Users/joaquincicetti/job/growcast/webapp`). Every file path and symbol cited below was
verified against the repo as of 2026-07-11; where the original design diverged from reality the
doc says so explicitly.

---

## 1. Overview

A camera is a first-class `Device` row, an AWS IoT thing with a per-device certificate and
policy, and a heartbeat sender — so it inherits the existing fleet machinery (jobs, connection
status, backoffice) — but it is provisioned via a **claim-token QR flow** instead of the
mainboard `/setup` lot/token path, and it pushes JPEGs to a private S3 bucket via presigned
PUT URLs.

```
┌──────────────┐   1. name + WiFi creds (local only)   ┌──────────────────────┐
│  v2 webapp   │──────────────────────────────────────▶│ AddCameraDrawer      │
│  (owner)     │   2. cameras.createClaimToken (tRPC)  │ wizard               │
└──────┬───────┘◀──────────────────────────────────────└──────────┬───────────┘
       │                {claimId, token GC-XXXX…, expiresAt}      │
       │                                                          ▼
       │                                     3. QR rendered CLIENT-SIDE:
       │                                     {"v":1,"s":ssid,"p":pass,
       │                                      "t":token,"u":serverUrl}
       │                                     (WiFi creds never reach the server)
       │                                                          │
       │                                                          ▼
       │                                                ┌──────────────────┐
       │        4. GET /api-for-devices/claim           │  ESP32-CAM       │
       │           ?token&mac&hardware                  │  scans QR,       │
       │◀───────────────────────────────────────────────│  joins WiFi      │
       │  200 {id, organization, deviceToken,           └────────┬─────────┘
       │       certificate{ca,cert,privateKey},                  │
       │       endpoint, environment, utcOffsetInSeconds}        │
       │  (server: Device row + IoT thing/policy/cert            │
       │   via setIOTDeviceUp; token burned)                     │
       │                                                         ▼
       │   5. polls cameras.getClaimStatus ─▶ "claimed" ┌──────────────────┐
       │                                                │ MQTT (mTLS)      │
       │   6. jobs: setCameraConfig / requestCapture    │ thing            │
       │──────────── sendJobToThing ───────────────────▶│ <pfx>-device_<id>│
       │                                                │ heartbeat 60s →  │
       │                                                │ <pfx>/info/o/d   │
       │                                                └────────┬─────────┘
       │   7. GET /camera/upload-request (id,token,mac,size)     │
       │◀────────────────────────────────────────────────────────│
       │────▶ {url: presigned S3 PUT, key, expiresIn}            │
       │                                                         ▼
       │   8. PUT <presigned url>  (raw JPEG)          ┌──────────────────┐
       │                                               │ S3 bucket        │
       │   9. GET /camera/confirm-upload (…key…)       │ webapp-camera-   │
       │      server HEADs object, writes CameraImage  │ images-<env>-<r> │
       │                                               └────────┬─────────┘
       │  10. camera publishes imageUploaded event               │
       │      to <pfx>/event/<org>/<id>                          │
       ▼                                                         ▼
┌──────────────┐  11. cameras.listImages → presigned GETs ┌──────────────┐
│ Device detail│◀──────────────────────────────────────── │  Gallery     │
│ camera branch│                                          │  (by day)    │
└──────────────┘                                          └──────────────┘
```

Key structural decision: cameras store their MAC in a **new `Device.claimedMac` column**, not
`Device.mac`. `Device.mac` is an FK into `MainboardStockControl.id` (relation
`DeviceMainboardStockControlId`, `onDelete: Restrict` — `schema.prisma:80`), so reusing it would
require fake stock rows and would let `/setup` and `validateAndAttachDevice` resolve cameras.
With a separate column, the entire mainboard surface is **structurally** unable to see cameras
(`device.Main === null` → uniform 404) — zero diffs to mainboard code paths.

---

## 2. The device contract — FROZEN

The firmware is being built against **exactly** this. Do not rename fields, change status
codes, or alter topic shapes without coordinating (§8). Everything here is verbatim what the
device sends/expects.

### 2.1 QR payload

Generated **client-side** in the wizard (the `qrcode` package, already a v2 dependency).
WiFi credentials are embedded in the QR only — they never reach the server.

```json
{"v":1,"s":"<wifi ssid>","p":"<wifi password>","t":"<claimToken>","u":"<server base url>","i":1800}
```

- `v` — payload version, integer `1`.
- `t` — the raw claim token, format `GC-XXXX-XXXX-XXXX-XXXX` (Crockford base32, §3).
- `u` — server base URL **without** path, e.g. `app.growcast.io` (the firmware prepends
  scheme and appends `/api-for-devices/...`; see `configSERVER_URL` in the firmware's
  `include/secrets.h.example`).
- `i` — **optional** initial capture interval in seconds (firmware clamps to 30..86400,
  defaults to 1800 when absent). Applied at provisioning time; later changes go through
  the `setCameraConfig` job. If the wizard exposes an interval picker, send it here AND
  use the same value in the post-claim `createSetCameraConfigJob` defaults (§5 Phase 1)
  so the persisted `Device.cameraConfig` matches what the camera is doing.

### 2.2 Claim redemption

```
GET /api-for-devices/claim?token=<claimToken>&mac=<MAC>&hardware=<HW>
```

- `mac` — colon-separated uppercase MAC matching `MAC_ADDRESS_REGEX`
  (`common/src/validations.ts:4`).
- `hardware` — the camera hardware identifier the firmware was flashed with
  (`HARDWARE_VERSION` in `include/secrets.h`, currently placeholder `8` — **see §8.1, this
  value MUST change**). Server-side this is matched against `Hardware.identifier` (the static
  catalog value), NOT `Hardware.id`.

**200 response** (exact shape, mirrors `/setup`'s `SetupOutputForDevices` where applicable):

```json
{
  "id": 123,
  "organization": 45,
  "deviceToken": "<64 hex chars>",
  "certificate": { "ca": "<PEM>", "cert": "<PEM>", "privateKey": "<PEM>" },
  "endpoint": "<ats mqtt endpoint>",
  "environment": "<env string, same value /setup returns>",
  "utcOffsetInSeconds": -10800
}
```

Semantics:

- Token is **single-use** with a **~15-minute** expiry.
- **Idempotent retry**: the same `token`+`mac` within the TTL returns **200 again with the
  same device `id` but a freshly ROTATED `deviceToken`** (raw secrets are never stored, so the
  original cannot be replayed back — the server re-generates, re-hashes, and returns the new
  one; the previous deviceToken is invalidated). The firmware persists the last response
  atomically, so rotation on retry is safe.
- A used token presented with a **different mac** → 404.
- Unknown/expired/malformed token, MAC already claimed → **uniform 404** ("Not Found", no
  detail). 500 only on genuine server errors. Rate limit responses are 429.

### 2.3 Device HTTP auth (post-claim)

Every subsequent HTTP call authenticates with three query params:
`id=<device id>&token=<deviceToken>&mac=<MAC>`. Any mismatch → uniform 404.

### 2.4 Upload request

```
GET /api-for-devices/camera/upload-request?id&token&mac&size
```

- `size` — declared JPEG size in bytes, `0 < size <= 5242880` (5 MB).
- **200** → `{"url": "<presigned S3 PUT url>", "key": "<object key>", "expiresIn": 600}`
- **429** on quota breach → `{"error": "quota_exceeded", "retryAfterSeconds": <int>}`.
  The firmware reacts by doubling its capture period (capped at 6 h) until a request succeeds.

### 2.5 Image upload

```
PUT <presigned url>
Content-Type: image/jpeg
<raw JPEG body>
```

No other headers required. The presigned URL pins `Content-Type: image/jpeg` and the exact key.

### 2.6 Upload confirmation

```
GET /api-for-devices/camera/confirm-upload?id&token&mac&key&width?&height?&ts?
```

- `key` — the key returned by upload-request. `width`/`height` in pixels, `ts` epoch seconds
  (capture time) — all optional.
- Server HEADs the object in S3 (authoritative size), enforces quota under an org row lock,
  and creates the `CameraImage` row. 200 on success; 404 on auth/key-binding failure; 429 with
  the same quota body if the authoritative check fails (object is deleted).

### 2.7 MQTT

- **Thing name / clientId**: `createDeviceClientId(env, id)` = `<pfx>-device_<id>` where
  `<pfx>` is `getEnvPrefix(env)` — the **first 3 characters** of the environment string
  (`common/src/mqtt.ts:4-19`). E.g. `pro-device_123`. The firmware's
  `PREFIX[] = "device_"` composes the same name. This exact clientId is what gives cameras
  connection tracking for free (§3, `rds-connection-status-updater`).
- **Topic prefix**: all topics below use the same 3-char `<pfx>` (this is what the per-device
  IoT policy authorizes — `createDocumentForDevicePolicy`, `server/src/utils/iot.ts:601`).

**Jobs** (AWS IoT Jobs, standard `$aws/things/<thing>/jobs/*` flow, same as mainboards).
New camera actions, plus the existing `reset`, `updateFirmware`, `deleteWifiCredentials`,
`deleteDevice`:

```jsonc
// setCameraConfig — full desired config, not a delta
{ "organization": 45, "device": 123, "action": "setCameraConfig", "author": "<username>",
  "payload": { "enabled": true, "periodSeconds": 300,
               "resolution": "SVGA", "quality": 12, "flash": false } }
// resolution/quality/flash optional; enum QVGA|VGA|SVGA|XGA|SXGA|UXGA; quality 10..63

// requestCapture — take one photo now
{ "organization": 45, "device": 123, "action": "requestCapture", "author": "<username>",
  "payload": {} }
```

**Heartbeat** — every 60 s to `<pfx>/info/<org>/<id>`. The authoritative shape is what
`validateInfoMessage` in `lambdas/src/functions/rds-info-writer/validations.ts` requires —
verified, these **seven fields, all mandatory**:

```jsonc
{
  "device": 123,          // number — the Device id
  "signal": -61,          // number — WiFi RSSI
  "network": "MyWifi",    // string — SSID
  "ip": "192.168.1.77",   // string
  "millis": 123456,       // number — uptime ms
  "memory": 145000,       // number — free heap bytes
  "timestamp": 1770000000 // number — epoch SECONDS (lambda multiplies by 1000)
}
```

> NOTE (divergence from the draft design): the validator does **not** require or read a
> `firmware` field. The camera may include one (extra keys are ignored), but the seven fields
> above are the contract. See §8.2.

**Post-upload event** — published to `<pfx>/event/<org>/<id>` after a confirmed upload:

```json
{ "type": "camera", "name": "imageUploaded", "organization": 45, "device": 123,
  "payload": { "key": "<objectKey>", "size": 81234, "width": 800, "height": 600,
               "ts": 1770000000 } }
```

**LWT** — the camera registers a Last Will on the same event topic:
`{"type":"camera","name":"connectionLost","organization":<org>,"device":<id>,"payload":{}}`,
and publishes `connectionRestored` (same shape) on reconnect. These are *informational*:
authoritative `Device.isConnected` comes from IoT presence events + heartbeats (§3). The
server side must simply not choke on them (§5, Phase 2).

### 2.8 OTA

The camera checks/downloads firmware via the existing transitional endpoint:

```
GET /api-for-devices/firmware/version?id&token&mac&hardware
GET /api-for-devices/firmware?id&token&mac&hardware[&version]
```

`token` here is the camera's **deviceToken** — NOT a lot token. Today
`server/src/api-for-devices/index.ts:24` mounts `/firmware` behind
`validateAndAttachDevice`, which authenticates `mac → Device.mac → Main.Lot` and requires a
`lot` param — a camera can never pass it. **A small auth change is required** (§5 Phase 2,
§8.3): try camera auth (`id`+`deviceToken`+`mac`) when `lot` is absent, fall back to the
existing mainboard path otherwise. The handlers themselves (`firmware/getFirmware.ts`,
`firmware/getVersion.ts`) only use `req.device.hardware` and work unchanged. The camera also
honors `updateFirmware` jobs whose payload carries a signed `downloadUrl`
(`UpdateFirmwareJobPayload`, `common/src/jobs.ts:114-123`) — that path needs no server change.

---

## 3. Design decisions & rationale

| # | Decision | Rationale |
|---|----------|-----------|
| D1 | New columns/tables, not reuse of `mac`/`MainboardStockControl` | `Device.mac` FKs into `MainboardStockControl.id` (`schema.prisma:80`). A separate `claimedMac` keeps `/setup` + `validateAndAttachDevice` structurally camera-blind (`Main === null` → 404): zero mainboard regressions by construction. |
| D2 | Device-facing endpoints in `server/src/api-for-devices/` (Express); user-facing in a new tRPC `camerasRouter` | Matches existing split. `/api-for-devices` is already mounted behind `deviceLimiter` (20 req/min/IP) in `server/app.ts:105`; tRPC gets session auth, permissions, and typed clients for free. |
| D3 | Frontend in `v2/` only | `v2` is the actively developed app; it already ships `qrcode@^1.5.4` and `html5-qrcode@^2.3.8` (`v2/package.json`), has the drawer-wizard precedent (`v2/src/features/devices/components/add-device/AddDeviceDrawer.tsx`) and the device-detail route (`v2/src/routes/_authenticated/operation/devices/$deviceId/`). `client/` is legacy — do not touch. |
| D4 | New bucket `webapp-camera-images-<env>-<region>`, cloned from `TaskImagesBucket` (`infra/storage.cfn.yml:234`) | Isolation from task images (different lifecycle: IA after 30 d, expiry ~365 d), and a separate quota dimension. Name built via a `common` helper so server and lambdas never drift, same as `buildTaskImagesBucketName` (`common/src/storage.ts:9`). |
| D5 | Quota in **MB** (`Plan.maxMonthlyCameraStorageMb`), not bytes | The existing `Plan.maxMonthlyImageStorageBytes` is a signed `INT` (~2.1 GB ceiling) — fine for casual photos, too small for cameras (one camera at 5-min period × ~250 KB ≈ 2 GB/month). MB units in an INT give ~2 PB of headroom without touching BigInt serialization. `NULL` = unlimited; unsubscribed = 0; free trial lifts the cap — mirroring `isWithinMonthlyImageStorageLimit` (`common/src/subscriptions.ts:374`). |
| D6 | Claim token: 10 random bytes → Crockford base32 → `GC-XXXX-XXXX-XXXX-XXXX` | ~80 bits of entropy, human-typeable fallback if the camera can't scan. Only the SHA-256 hex hash is stored (`ClaimToken.tokenHash`, unique-indexed for O(1) lookup); the raw token is shown exactly once. 15-min TTL, single-use, idempotent retry per §2.2. |
| D7 | deviceToken = `generateSecurityToken()` (`server/src/utils/securityToken.ts:12`, 32 bytes hex → matches `securityTokenSchema`) stored as SHA-256 in `Device.deviceTokenHash`, compared with `crypto.timingSafeEqual` | Same token format the fleet already uses; hash-at-rest means DB leak ≠ device impersonation; constant-time compare kills timing probes. |
| D8 | Presigned **PUT** (not POST) pinning `ContentType` + key, 10-min expiry | The ESP32 HTTP client does a plain PUT; S3 POST policies (which is how `createPresignedPostRequest` enforces `content-length-range`) need multipart forms. A presigned PUT cannot carry a length condition — so size is enforced by the declared-size pre-check *plus* the authoritative S3 HEAD at confirm, with delete-on-violation (the `confirmUpload.ts` orphan-delete pattern). |
| D9 | IoT provisioning reuses `setIOTDeviceUp` (`server/src/utils/iot.ts:830`) verbatim | It already creates billing group, thing (with `mac` attribute), **per-device least-privilege policy** (`createDocumentForDevicePolicy`, `iot.ts:601` — publish/subscribe only to its own `state/event/info` topics and its own jobs), certificate, attach, activate. Nothing camera-specific needed. |
| D10 | Re-provisioning a MAC that's already claimed → v1 answers 404 ("delete the old camera first" is the support answer). Fast-follow: rotate cert via `issueCertificateForExistingThing` (`iot.ts:888`) / `revokeCertificate` (`iot.ts:856`), the hardware-migration primitives. | Keeps v1 claim logic trivially auditable. |
| D11 | Camera Hardware row via existing backoffice CRUD + one reserved entry in the static identifier catalog (`IDENTIFIER_NAME_BY_ID`, `common/src/devices.ts:144`); **no** `HardwareCapability` rows; one Firmware row for the camera hardware | With zero capabilities, the claim transaction creates no module/IOs — same guard `create.ts:126` uses (`HardwareCapability.length > 0`). No subscription recalculation is triggered either (mirrors that same condition). |
| D12 | Connection tracking is free | `rds-connection-status-updater` consumes AWS IoT presence events and resolves the device via `extractDeviceIdFromClientId` (`common/src/mqtt.ts:70` — slices at index 11, i.e. after `<3-char-pfx>-device_`), and `rds-info-writer` flips `isConnected`/`signal`/`memory`… on every heartbeat. A camera with the right clientId + heartbeat shape appears online in the app with **zero** new code. |

---

## 4. Schema migration

Hand-written SQL, following the repo convention `<letter>_<yyyymmdd>_<name>` in
`server/src/database/migrations/` (latest is `n_20260704_soft_delete_unification`; the
`TaskImage` migration `l_20260628_task_images` is the closest stylistic template).

**Create `server/src/database/migrations/o_20260711_camera_nodes/migration.sql`:**

```sql
-- Migration: Camera nodes (ESP32-CAM) — claim-token provisioning, image rows,
-- and the per-plan monthly camera-storage cap.
--
-- Cameras are Device rows but are NOT mainboards: Device.mac is an FK into
-- MainboardStockControl, so cameras carry their MAC in the new `claimedMac`
-- column instead. This keeps /setup and validateAndAttachDevice structurally
-- unable to resolve cameras (device.Main is always NULL for them).

-- ============================================================
-- Device: camera columns. All NULL for existing rows (mainboards).
--   * claimedMac      -- camera MAC, unique; nulled on soft-delete like `mac`.
--   * deviceTokenHash -- SHA-256 hex of the per-device HTTP token.
--   * cameraConfig    -- last config pushed via setCameraConfig (JSON).
-- ============================================================
ALTER TABLE `Device`
  ADD COLUMN `claimedMac` CHAR(17) NULL,
  ADD COLUMN `deviceTokenHash` CHAR(64) NULL,
  ADD COLUMN `cameraConfig` JSON NULL,
  ADD UNIQUE KEY `claimedMac_UNIQUE` (`claimedMac`);

-- ============================================================
-- ClaimToken: one row per QR provisioning attempt.
--   * tokenHash  -- SHA-256 hex of the raw GC-… token (raw never stored).
--   * createdBy  -- owner who generated it (Device.creator is copied from here).
--   * hardware   -- camera Hardware row the token provisions.
--   * expiresAt  -- created + 15 min.
--   * usedAt / claimedMac / device -- stamped on successful claim; device is
--     SET NULL so purging a camera doesn't lose the audit row.
-- ============================================================
CREATE TABLE ClaimToken (
  id           INT AUTO_INCREMENT PRIMARY KEY,
  tokenHash    CHAR(64) NOT NULL,
  organization INT NOT NULL,
  createdBy    VARCHAR(128) NOT NULL,
  hardware     INT NOT NULL,
  name         VARCHAR(50) NOT NULL,
  expiresAt    DATETIME NOT NULL,
  usedAt       DATETIME NULL,
  claimedMac   CHAR(17) NULL,
  device       INT NULL,
  created      DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  UNIQUE KEY ClaimToken_tokenHash (tokenHash),
  CONSTRAINT ClaimToken_ibfk_organization FOREIGN KEY (organization)
    REFERENCES Organization(id) ON DELETE CASCADE ON UPDATE NO ACTION,
  CONSTRAINT ClaimToken_ibfk_createdBy FOREIGN KEY (createdBy)
    REFERENCES User(username) ON UPDATE NO ACTION,
  CONSTRAINT ClaimToken_ibfk_hardware FOREIGN KEY (hardware)
    REFERENCES Hardware(id) ON UPDATE NO ACTION,
  CONSTRAINT ClaimToken_ibfk_device FOREIGN KEY (device)
    REFERENCES Device(id) ON DELETE SET NULL ON UPDATE NO ACTION,
  INDEX ClaimToken_organization (organization),
  INDEX ClaimToken_createdBy (createdBy),
  INDEX ClaimToken_hardware (hardware),
  INDEX ClaimToken_device (device)
);

-- ============================================================
-- CameraImage: one row per confirmed upload. Mirrors TaskImage.
--   * organization  -- denormalized so the monthly quota SUM needs no join.
--   * sizeBytes     -- authoritative (S3 HEAD at confirm), summed by the quota.
--   * takenAt       -- device capture time (`ts` param), when provided.
--   * deletedAt     -- soft delete frees the monthly allowance; S3 object
--                      removed out-of-band (best-effort + Sentry).
-- ============================================================
CREATE TABLE CameraImage (
  id           INT AUTO_INCREMENT PRIMARY KEY,
  device       INT NOT NULL,
  organization INT NOT NULL,
  objectKey    VARCHAR(255) NOT NULL,
  sizeBytes    INT NOT NULL,
  width        INT NULL,
  height       INT NULL,
  takenAt      DATETIME NULL,
  created      DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  deletedAt    DATETIME NULL,
  CONSTRAINT CameraImage_ibfk_device FOREIGN KEY (device)
    REFERENCES Device(id) ON DELETE CASCADE ON UPDATE NO ACTION,
  CONSTRAINT CameraImage_ibfk_organization FOREIGN KEY (organization)
    REFERENCES Organization(id) ON DELETE CASCADE ON UPDATE NO ACTION,
  UNIQUE KEY CameraImage_objectKey (objectKey),
  INDEX CameraImage_device_created (device, created),
  INDEX CameraImage_organization_created (organization, created)
);

-- ============================================================
-- Plan cap: monthly camera storage in MB. NULL = unlimited; unsubscribed orgs
-- are capped at 0 in common/src/subscriptions.ts. MB (not bytes) because a
-- signed INT of bytes tops out at ~2.1 GB — one camera can exceed that.
-- ============================================================
ALTER TABLE `Plan`
  ADD COLUMN `maxMonthlyCameraStorageMb` INT NULL;
```

**Prisma model diffs** (`server/src/database/schema.prisma`) — then run
`pnpm --prefix server run prisma-generate`:

```prisma
model Device {
  // ... existing fields ...
  claimedMac      String?       @unique(map: "claimedMac_UNIQUE") @db.Char(17)
  deviceTokenHash String?       @db.Char(64)
  cameraConfig    Json?
  CameraImage     CameraImage[]
  ClaimToken      ClaimToken[]
}

model Plan {
  // ... existing fields ...
  maxMonthlyCameraStorageMb Int?
}

model ClaimToken {
  id           Int          @id @default(autoincrement())
  tokenHash    String       @unique(map: "ClaimToken_tokenHash") @db.Char(64)
  organization Int
  createdBy    String       @db.VarChar(128)
  hardware     Int
  name         String       @db.VarChar(50)
  expiresAt    DateTime     @db.DateTime(0)
  usedAt       DateTime?    @db.DateTime(0)
  claimedMac   String?      @db.Char(17)
  device       Int?
  created      DateTime     @default(now()) @db.DateTime(0)
  Organization Organization @relation(fields: [organization], references: [id], onDelete: Cascade, onUpdate: NoAction, map: "ClaimToken_ibfk_organization")
  Creator      User         @relation("ClaimToken_createdByToUser", fields: [createdBy], references: [username], onUpdate: NoAction, map: "ClaimToken_ibfk_createdBy")
  Hardware     Hardware     @relation(fields: [hardware], references: [id], onUpdate: NoAction, map: "ClaimToken_ibfk_hardware")
  Device       Device?      @relation(fields: [device], references: [id], onDelete: SetNull, onUpdate: NoAction, map: "ClaimToken_ibfk_device")

  @@index([organization], map: "ClaimToken_organization")
  @@index([createdBy], map: "ClaimToken_createdBy")
  @@index([hardware], map: "ClaimToken_hardware")
  @@index([device], map: "ClaimToken_device")
}

model CameraImage {
  id           Int          @id @default(autoincrement())
  device       Int
  organization Int
  objectKey    String       @unique(map: "CameraImage_objectKey") @db.VarChar(255)
  sizeBytes    Int
  width        Int?
  height       Int?
  takenAt      DateTime?    @db.DateTime(0)
  created      DateTime     @default(now()) @db.DateTime(0)
  deletedAt    DateTime?    @db.DateTime(0)
  Device       Device       @relation(fields: [device], references: [id], onDelete: Cascade, onUpdate: NoAction, map: "CameraImage_ibfk_device")
  Organization Organization @relation(fields: [organization], references: [id], onDelete: Cascade, onUpdate: NoAction, map: "CameraImage_ibfk_organization")

  @@index([device, created], map: "CameraImage_device_created")
  @@index([organization, created], map: "CameraImage_organization_created")
}
```

Add the matching back-relations (`ClaimToken ClaimToken[]`, `CameraImage CameraImage[]`) to
`Organization`, `User` (named relation), and `Hardware`.

**Soft-delete hygiene** (verified — the actual soft-delete SQL is NOT in
`devices/mutations/remove.ts`, which only sends the `deleteDevice` job):

- `lambdas/src/functions/job-execution-status-listener/actions/deleteDevice.ts:70` — extend
  the raw `softDeleteQuery` to also set `claimedMac = NULL, deviceTokenHash = NULL` (frees the
  MAC for re-claiming and revokes HTTP auth; the cert is already deactivated there).
- `server/src/api/devices/mutations/hardRemove.ts:83` — same two columns in the
  `transaction.device.update` soft-delete branch.
- `server/src/api/devices/mutations/restore.ts` — review: it demands a fresh mainboard
  idd/mac; for cameras the equivalent is "re-claim" — v1 can simply reject restore for
  camera-hardware devices (guard on `Hardware.identifier`).
- The retention purge (`lambdas/src/functions/deleted-entities-retention/entities.ts`) hard
  deletes the Device row and tears down IoT — `CameraImage` rows go with the CASCADE; add a
  purge `preStep` that deletes the S3 prefix `camera-images/<org>/<device>/` (fast-follow OK).

**Seeding** (dev + prod, no code): create the camera `Hardware` row via the backoffice CRUD
with the reserved `identifier` (§8.1), **zero** `HardwareCapability` rows, and one `Firmware`
row for that hardware (upload the camera binary; the S3-backed firmware path from ADR 016
applies unchanged).

---

## 5. Implementation phases

### Phase 0 — `common/` + migration (no behavior change)

1. **`common/src/camera.ts`** (new):
   ```ts
   export const CAMERA_HARDWARE_IDENTIFIER = 29;            // §8.1 — pending confirmation
   export const MAX_CAMERA_IMAGE_SIZE = 5 * 1024 * 1024;    // 5 MB
   export const CAMERA_RESOLUTIONS = ['QVGA','VGA','SVGA','XGA','SXGA','UXGA'] as const;
   export const cameraConfigSchema = z.object({
     enabled: z.boolean(),
     periodSeconds: z.number().int().min(30).max(86400),
     resolution: z.enum(CAMERA_RESOLUTIONS).optional(),
     quality: z.number().int().min(10).max(63).optional(),
     flash: z.boolean().optional(),
   });
   export type CameraConfig = z.infer<typeof cameraConfigSchema>;
   // camera-images/<org>/<device>/<yyyy>/<mm>/<epochMs>.jpg
   export const buildCameraImageKey = (org: number, device: number, now?: Date): string => …;
   export const isCameraHardwareIdentifier = (identifier: number | null | undefined): boolean => …;
   // claim-token helpers: generateClaimToken() -> 'GC-…', claimTokenSchema (format),
   // sha256Hex(value) — shared so server + tests agree on the format.
   ```
2. **`common/src/devices.ts`** — add the reserved identifier to `IDENTIFIER_NAME_BY_ID`
   (`:144`) with a new `HardwareModules` enum member (e.g. `DEV_CAMERA`). **Identifier 8 is
   TAKEN** (`IoName.IO_CO2`) — see §8.1.
3. **`common/src/jobs.ts`** — extend the frozen enum/union (pattern at `:6`, `:186`, `:229`,
   `:476`):
   - `JobAction.SET_CAMERA_CONFIG = 'setCameraConfig'`, `JobAction.REQUEST_CAPTURE = 'requestCapture'`.
   - `SetCameraConfigJobPayload` (= `CameraConfig`), `SetCameraConfigJob`,
     `RequestCaptureJob` (payload `{}` — note: not `null`; the contract sends `{}`).
   - `JobDocumentBuilder.createSetCameraConfigJob(organization, device, author, payload)` and
     `createRequestCaptureJob(organization, device, author)` (signature style: `createResetJob`).
   - `validatePayloadByJobAction` entries (validate via `cameraConfigSchema` / accept `{}`),
     add both to the `JobDocument` union, extend `jobs.test.ts` round-trips.
4. **`common/src/events.ts`** — `EventType.CAMERA = 'camera'`;
   `enum CameraEventName { IMAGE_UPLOADED = 'imageUploaded', CONNECTION_LOST = 'connectionLost', CONNECTION_RESTORED = 'connectionRestored' }`;
   `CameraImageUploadedEvent` interface + payload type; builder if the lambda will persist it.
5. **`common/src/subscriptions.ts`** — `maxMonthlyCameraStorageMb?: number | null` on the plan
   type (`:250` area), `UNSUBSCRIBED_MAX_MONTHLY_CAMERA_STORAGE_BYTES = 0`, and
   `isWithinMonthlyCameraStorageLimit(subscription, currentBytes, requestedBytes, now?)`
   mirroring `isWithinMonthlyImageStorageLimit` (`:374`) — free trial lifts the cap, plan cap
   compared in bytes (`cap * 1024 * 1024`), unsubscribed = 0.
6. **`common/src/storage.ts`** — `buildCameraImagesBucketName(env, region)` →
   `webapp-camera-images-<env>-<region>`.
7. Migration + `pnpm --prefix server run prisma-generate` (§4). Seed dev Hardware/Firmware.

### Phase 1 — claim flow

1. **tRPC `camerasRouter`** — new `server/src/api/cameras/index.ts`, registered in the
   `appRouter` map in `server/src/api/index.ts` (`cameras: camerasRouter`).
   - `cameras.createClaimToken` (mutation) — owner-gated with the exact `accessValidator`
     middleware pattern from `devices/mutations/create.ts:20` + `requireDefaultOrganization`.
     Input `{name: string}` (VarChar(50)). Resolves the camera `Hardware` row by
     `identifier: CAMERA_HARDWARE_IDENTIFIER` (404 if unseeded). Generates the raw token,
     stores `{tokenHash, organization, createdBy, hardware, name, expiresAt: now+15min}`.
     Output `{claimId, token, expiresAt}` — **the raw token is returned exactly once**.
   - `cameras.getClaimStatus` (query) — input `{claimId}`, org-scoped lookup; output
     `{status: 'pending'|'claimed'|'expired', deviceId?: number}`.
2. **Express claim endpoint** — `server/src/api-for-devices/claim/index.ts`, mounted in
   `server/src/api-for-devices/index.ts` as
   `apiForDevices.use('/claim', claimLimiter, Claim)` — **NO `validateAndAttachDevice`**
   (there is no device yet). New `claimLimiter` in `server/src/middleware/rateLimiter.ts`
   (copy the `authLimiter` shape at `:99`, `windowMs: 60_000, max: 10`). Handler:
   - Zod-validate `token` format, `mac` against `MAC_ADDRESS_REGEX`, `hardware` integer
     `=== CAMERA_HARDWARE_IDENTIFIER`. Any failure → 404.
   - `sha256Hex(token)` → indexed `claimToken.findUnique({where:{tokenHash}})`. Unknown or
     `expiresAt < now` → 404.
   - **Used token**: if `usedAt !== null` — same `mac` and still within TTL → idempotent
     retry: rotate `deviceToken` (`generateSecurityToken()`), update `Device.deviceTokenHash`,
     re-read the stored `Certificate` row, return 200 with the same `id`; different `mac` →
     404.
   - **Fresh claim** — a `$transaction({timeout: 10000})` mirroring `create.ts:46` minus
     everything `MainboardStockControl`/module/IO (the camera hardware has zero capabilities,
     so the `HardwareCapability.length > 0` branch is structurally skipped):
     `device.create({claimedMac: mac, organization, name: token.name, hardware,
     firmware: latest Firmware for that hardware, creator: token.createdBy, deviceTokenHash})`
     → Event row via `OrganizationEventBuilder.createDeviceAddedEvent`
     (`common/src/events.ts:636`) → `setIOTDeviceUp(org, device.id, mac)` →
     `certificate.create` (id/arn/cert/publicKey/privateKey — `publicKey` is NOT NULL in the
     model, keep it) → `claimToken.update({usedAt, claimedMac, device})`.
     After commit: `sendToStandardQueue(notificationsQueueUrl, …)` exactly like
     `create.ts:245`, and **best-effort** `sendJobToThing(deviceId,
     JobDocumentBuilder.createSetCameraConfigJob(org, id, token.createdBy, defaults))` so the
     camera receives its initial config on first MQTT connect (wrap in try/catch — claim must
     not fail if IoT Jobs hiccups).
   - Response: build `{id, organization, deviceToken, certificate:{ca, cert, privateKey},
     endpoint: mqttEndpoint, environment: env, utcOffsetInSeconds:
     getTimezoneOffsetInSeconds(org.timezone)}` (`getTimezoneOffsetInSeconds` —
     `common/src/date-utils.ts:132`), zod-parse it before sending (the `/setup` habit,
     `setup/index.ts:126`). CA: extract the `getX509CA()` function (currently private at
     `setup/index.ts:138`) into `server/src/api-for-devices/ca.ts` reading the same
     `setup/ca/AmazonRootCA1.pem`; `/setup` behavior unchanged.
3. **Camera auth middleware** — `server/src/api-for-devices/auth/validateAndAttachCameraDevice.ts`,
   the shape of `validateAndAttachDevice.ts`: zod-parse `{id: int, token:
   securityTokenSchema, mac: MAC_ADDRESS_REGEX}`; load device by id; require `deletedAt ===
   null`, `claimedMac === mac`, `deviceTokenHash !== null`, and
   `crypto.timingSafeEqual(sha256(token), deviceTokenHash)`; attach the same
   `req.device = {id, organization, hardware}`. **Uniform 404** on every failure.
4. **Stub QR page** (until Phase 4): a staff-gated route under
   `v2/src/routes/_authenticated/backoffice/` that calls `createClaimToken` and renders the QR
   with `qrcode.toDataURL(JSON.stringify(payload))` — enough to provision real hardware from
   day one.
5. **`server/tools/fake-camera.ts`** — reference client and e2e harness (see §7.3). This is
   the firmware team's test peer; keep it faithful to §2.

### Phase 2 — upload path

1. **`server/src/utils/s3.ts`** — add `getPresignedPutUrl(bucket, key, contentType,
   expiresInSeconds = 600)` using `@aws-sdk/s3-request-presigner`'s `getSignedUrl` +
   `PutObjectCommand`, signing only `ContentType` (bucket default SSE applies — do not sign
   SSE headers, the ESP32 won't send them). Existing helpers you'll reuse: `getObjectSize`
   (HEAD, `:297`), `deleteObject` (`:238`), `getPresignedGetUrl` (`:317`).
2. **CFN** — clone `TaskImagesBucket` (`infra/storage.cfn.yml:234`) into
   `CameraImagesBucket`: same PublicAccessBlock + SSE; CORS **GET-only** (devices don't do
   CORS; only the app's presigned GETs need it — drop the PUT/POST rule); add
   `LifecycleConfiguration`: transition `STANDARD_IA` after 30 days, `ExpirationInDays` via a
   template parameter (default 365). Output `CameraImagesBucketName`.
   Server-side `getCameraImagesBucketName()` helper next to the router (template:
   `getTaskImagesBucketName`, `server/src/api/tasks/images/utils.ts`).
3. **`server/src/api-for-devices/camera/index.ts`** — mounted as
   `apiForDevices.use('/camera', validateAndAttachCameraDevice, Camera)`.
   - `GET /upload-request`: parse `size` (int, `0 < size <= MAX_CAMERA_IMAGE_SIZE`, else 404);
     subscription check via a **non-throwing** helper refactored out of
     `validateSubscription` in `server/src/api/auth/subscriptionMiddleware.ts:19` (it
     currently throws `TRPCError` — split the load+check from the throw so the device surface
     can map "no access" to 429/404 instead of a tRPC error); quota pre-check
     `getMonthlyCameraStorageBytes(org)` + `isWithinMonthlyCameraStorageLimit` → on breach
     **429 `{error:'quota_exceeded', retryAfterSeconds}`** (compute `retryAfterSeconds` as
     seconds until the next UTC month start — `currentMonthStart()` lives in
     `server/src/utils/usage.ts:6`); mint `key = buildCameraImageKey(org, deviceId)`;
     respond `{url, key, expiresIn: 600}`.
   - `GET /confirm-upload`: `key` must start with `camera-images/<org>/<device>/` for the
     *authenticated* device (else 404 — the key-prefix binding is the anti-confused-deputy
     check, same idea as `confirmUpload.ts:33`); `getObjectSize` HEAD is the authoritative
     size (404 if missing, delete+429 if over cap or > MAX); quota re-check inside a
     transaction opened with `SELECT id FROM Organization WHERE id = ? FOR UPDATE` — copy the
     TOCTOU pattern verbatim from `server/src/api/tasks/images/confirmUpload.ts:53-75`,
     including delete-orphan-on-failure with a camera version of
     `reportImageCleanupFailure`; insert `CameraImage` (`takenAt` from `ts`, width/height
     if present).
   - Add `getMonthlyCameraStorageBytes(organizationId, client?)` to
     `server/src/utils/usage.ts` mirroring `getMonthlyImageStorageBytes` (`:41`) — SUM of
     non-deleted `CameraImage.sizeBytes` with `created >= currentMonthStart()`.
4. **`lambdas/src/functions/rds-event-writer`** — verified reality: `validateRawDeviceEvent`
   (`validations.ts:29`) accepts any `type` string and the handler (`handler.ts:22-36`)
   only branches on `ORGANIZATION`/`ALARM`, so camera events are today **silently dropped**
   (not Sentry-errored — the draft design was wrong on this). Add an explicit
   `EventType.CAMERA` branch: persist `imageUploaded` to the `Event` table (payload as-is,
   `device` column set) so the activity stream can show it; `connectionLost`/
   `connectionRestored` may be logged-and-ignored in v1 (presence events already drive
   `isConnected`). Keep the `assertUnreachable` default for unknown camera names.
5. **Firmware endpoint auth for OTA** (§2.8, §8.3): in `server/src/api-for-devices/index.ts`
   replace the `/firmware` middleware with a composite: if the request has a `lot` param →
   `validateAndAttachDevice` (mainboards, unchanged); else →
   `validateAndAttachCameraDevice`. Handlers untouched.
6. Note: heartbeats already work — `rds-info-writer` gives cameras
   `Device.isConnected/signal/network/ip/millis/memory/infoUpdated` for free (§2.7, D12).

### Phase 3 — jobs + user-facing API

All in `server/src/api/cameras/`, following the file-per-procedure layout of
`server/src/api/devices/mutations/`:

- `cameras.setConfig` — input `{deviceId, config: cameraConfigSchema}`; guard with
  `assertDeviceBelongsToOrganization` (`server/src/api/auth/resourceOwnership.ts:28`) **plus**
  a hardware-is-camera check (load device with `Hardware`, require
  `isCameraHardwareIdentifier(device.Hardware.identifier)`); persist to `Device.cameraConfig`;
  `sendJobToThing(deviceId, JobDocumentBuilder.createSetCameraConfigJob(...))`; output
  `jobIdOutput` (`server/src/api/common/validators.ts`) exactly like
  `devices/mutations/reset.ts`.
- `cameras.requestCapture` — same guards, `createRequestCaptureJob`, `jobIdOutput`.
- `cameras.listImages` — input `{deviceId, from?, to?, limit? (default 50, max 200),
  cursor?}`; same guards + `requireActiveSubscription`; query `CameraImage`
  (`deletedAt: null`, `created` desc, keyset cursor on `id`); map each row to a presigned GET
  (`getPresignedGetUrl`, 15-min default) — template: `server/src/api/tasks/images/list.ts`.
- `cameras.deleteImage` — owner/member-gated, org-scoped by joining through the device;
  soft-delete (`deletedAt`) + best-effort `deleteObject().catch(reportCameraImageCleanupFailure(key))`
  (Sentry pattern from `tasks/images/utils.ts`).
- Review `devices.remove` / `devices.restore` for camera columns (§4 soft-delete hygiene);
  `devices.remove` itself works unchanged for cameras — it sends the `deleteDevice` job the
  camera firmware ACKs, and the job-listener lambda does the soft-delete.

### Phase 4 — v2 UI

- **`v2/src/features/devices/components/add-camera/AddCameraDrawer.tsx`** — stepper drawer
  modeled on `add-device/AddDeviceDrawer.tsx`:
  1. Name input.
  2. WiFi SSID/password form, **local state only**, with an explicit "your WiFi credentials
     never leave your phone" note.
  3. Call `createClaimToken` **once**; render QR via `qrcode.toDataURL` of the §2.1 payload;
     show the `GC-…` code as manual fallback + expiry countdown; poll `getClaimStatus` every
     2 s.
  4. On `claimed` → "Camera online" success step → navigate to
     `/operation/devices/$deviceId`. On `expired` → offer regenerate (new token, new QR).
  - Follow v2 conventions: `TranslatedMessage`/`defineMessages` (see any component in
    `v2/src/components/`), no `toast.success`, feature-local `messages.ts`.
- **Entry point** — extend the existing add-device affordance to a two-way choice:
  Controller (existing drawer) vs Camera (new drawer).
- **Device detail camera branch** — in the `$deviceId` route
  (`v2/src/routes/_authenticated/operation/devices/$deviceId/`): if the device's hardware
  identifier is the camera identifier, render camera UI instead of modules/IOs. The devices
  fragments (`server/src/api/devices/fragments.ts` → `hardwareFragment`) already include
  `Hardware` — verify `identifier` is projected; add it to the fragment if absent.
  - `CameraGallery` — `listImages` grouped by day, lightbox, delete.
  - `CameraSettingsDialog` — `cameraConfigSchema` form, 4-phase mutation lifecycle used by the
    existing dialogs (e.g. `UpdateFirmwareDialog.tsx`).
  - Capture-now button → `requestCapture`.
  - Optional realtime: v2 already has a broker layer (`v2/src/broker/RealTimeListenerProvider.tsx`)
    subscribed to org topics — invalidate the `listImages` query on an `imageUploaded` event.

### Phase 5 — hardening & launch

- Document `/claim` and `/camera/*` in `server/src/api-for-devices/Docs.md`.
- Prod: deploy CFN bucket + lifecycle, set plan `maxMonthlyCameraStorageMb` values in the
  backoffice, seed prod Hardware/Firmware rows, write the support runbook (re-claim flow,
  "delete old camera first" for MAC conflicts).
- Fast-follows: same-MAC re-provision via cert rotation (D10); a ClaimToken retention sweep
  (delete expired-unused rows > 30 days — `rds-daily-maintenance` is the natural home);
  CloudWatch dashboards (claim rate, 429 rate, bucket size); S3 prefix cleanup on device purge.

---

## 6. Security checklist

- [ ] WiFi credentials exist only in the QR payload, generated client-side. Never logged,
      never sent to the server. The claim token in the QR is useless after 15 min or first use.
- [ ] Claim token: ~80 bits entropy, SHA-256 at rest, unique-indexed hash lookup, single-use,
      15-min TTL; retry idempotency binds to `(tokenHash, claimedMac)`; different MAC on a used
      token → 404.
- [ ] deviceToken: 32-byte hex (`generateSecurityToken`), SHA-256 at rest
      (`Device.deviceTokenHash`), `crypto.timingSafeEqual` comparison, rotated on claim retry.
      Raw value returned exactly once per (re)claim.
- [ ] **Uniform 404** on every camera-auth failure (malformed, unknown, expired, wrong mac,
      soft-deleted) — indistinguishable to a probe, same doctrine as `/setup` and
      `validateAndAttachDevice`.
- [ ] Rate limits: `/api-for-devices` already behind `deviceLimiter` 20/min/IP
      (`server/app.ts:105`); add `claimLimiter` 10/min/IP on `/claim` specifically.
- [ ] IoT: per-device least-privilege policy via `setIOTDeviceUp` → the camera can only
      publish/subscribe to its own `state/event/info` topics and its own jobs, and connect only
      as its own clientId (`createDocumentForDevicePolicy`, `iot.ts:601`).
- [ ] Presigned PUT pins exact key + `Content-Type: image/jpeg`, 10-min expiry. Size enforced
      twice: declared pre-check (≤5 MB) and authoritative S3 HEAD at confirm with
      delete-on-violation (a presigned PUT cannot carry `content-length-range` — accepted risk
      window is one orphan object ≤ upload duration).
- [ ] Confirm-upload key-prefix binding: only keys under `camera-images/<org>/<device>/` of
      the **authenticated** device are confirmable — no cross-device/org attachment.
- [ ] Quota (TOCTOU-safe): pre-check on request + org-row-locked (`SELECT … FOR UPDATE`)
      re-check at confirm, the `tasks/images/confirmUpload.ts` pattern. Breach on the device
      surface is 429, never a stack trace.
- [ ] Soft-delete cuts everything: cert deactivated (existing `deleteDevice` job action),
      `claimedMac`+`deviceTokenHash` nulled (new), `deletedAt` gate in the camera middleware.
- [ ] Bucket: private, SSE, PublicAccessBlock all-on, GET-only CORS; app reads only via
      short-lived presigned GETs.
- [ ] The mainboard surface cannot resolve cameras (`Device.mac` NULL → `Main` NULL → 404),
      and the camera surface cannot resolve mainboards (`claimedMac`/`deviceTokenHash` NULL).

---

## 7. Verification

### 7.1 Unit tests (Vitest, colocated `*.test.ts` as per repo convention)

- `common/src/camera.test.ts` — token generate/parse round-trip, `buildCameraImageKey`
  shape, `cameraConfigSchema` bounds (29 s fails, 30 s passes, 86401 fails, quality 9/64 fail).
- `common/src/jobs.test.ts` — builder → `validatePayloadByJobAction` round-trips for both new
  actions; union exhaustiveness.
- Camera middleware auth matrix: valid → next; wrong token / wrong mac / unknown id /
  soft-deleted / malformed → all 404, response bodies identical.
- Claim idempotency matrix: fresh → 200; same token+mac → 200 same id, different deviceToken,
  old token 404s on `/camera/*`; different mac → 404; expired → 404; used+expired → 404.
- Quota: 429 at request phase (pre-check) and at confirm phase (row-locked), correct
  `retryAfterSeconds`, orphan deleted on confirm-phase breach.
- Key-prefix binding: device A confirming a key under device B's prefix → 404, no row.
- `isWithinMonthlyCameraStorageLimit`: null cap, 0 unsubscribed, free-trial lift, MB→bytes.

### 7.2 Claim curl transcript (dev, run once and paste into the PR)

```
1. cameras.createClaimToken via the app → token GC-…
2. curl '…/api-for-devices/claim?token=GC-…&mac=AA:BB:CC:DD:EE:01&hardware=<ID>'  → 200 {id: N, …}
3. repeat identical curl                                                          → 200 {id: N, deviceToken != previous}
4. same token, mac=AA:BB:CC:DD:EE:02                                              → 404
5. wait 15 min (or expire in DB), repeat 2                                        → 404
6. 11 rapid requests                                                              → 429 on the 11th
```

### 7.3 `server/tools/fake-camera.ts` end-to-end

A Node script that IS the device per §2 (also the firmware team's test peer):
claim (token from argv) → connect MQTT over mTLS with the returned certs as
`<pfx>-device_<id>` → assert the initial `setCameraConfig` job arrives and ACK it →
heartbeat loop (the seven §2.7 fields) → upload loop (upload-request → PUT a real JPEG →
confirm-upload → publish `imageUploaded`). Run it and verify: device shows **connected** in
the app, config round-trips, gallery shows the image, `requestCapture` from the app triggers
an immediate upload.

### 7.4 Quota e2e

Set a plan with `maxMonthlyCameraStorageMb = 1` on a test org, run fake-camera with ~300 KB
images: expect a handful of 200s then 429 with sane `retryAfterSeconds`; assert the breaching
S3 object was deleted (no orphan) and no `CameraImage` row exists for it.

### 7.5 Mainboard regression

After the migration + middleware changes: `/setup` for an existing mainboard returns an
identical body (diff before/after); `/firmware` with lot credentials still 200s; a camera's
`id/token/mac` on `/alarms/getOne` → 404; `devices.create` (mainboard) unchanged.

### 7.6 Real-camera e2e

Provision a physical ESP32-CAM through the v2 wizard end-to-end on dev: QR scan → claimed
poll flips → device detail shows online → change period via settings → capture-now → image in
gallery → delete device → camera cut off (HTTP 404 + MQTT cert deactivated after job ACK).

---

## 8. Open coordination items

Resolve these WITH the firmware side (Claude, in `/Users/joaquincicetti/job/growcast/camera`)
before freezing Phase 0.

### 8.1 Camera hardware identifier — the placeholder `8` COLLIDES, must change

The firmware currently ships `HARDWARE_VERSION = 8U` (`include/secrets.h.example:15`) as an
explicit placeholder. **Verified: identifier 8 is already `IoName.IO_CO2`** in the static
catalog (`common/src/devices.ts:151`). Free ids today: `3`, `12`, `21`, and anything `>= 29`.
**Recommendation: reserve `29`** (`DEV_CAMERA`), set `CAMERA_HARDWARE_IDENTIFIER = 29` in
`common/src/camera.ts`, add `29: HardwareModules.DEV_CAMERA` to `IDENTIFIER_NAME_BY_ID`, seed
the Hardware row with `identifier = 29`, and have the firmware change `HARDWARE_VERSION` to
match. Whatever value is chosen, it must land on **both sides in the same release** — the
claim endpoint rejects any other value with 404.

Also note the semantic difference: for mainboards the `hardware` query param on `/setup` is
`Hardware.id` (the DB PK, via `Lot.hardware`); for cameras the claim `hardware` param is
`Hardware.identifier` (stable across dev/prod databases). The doc and code comments should
say so explicitly to avoid future confusion.

### 8.2 Heartbeat shape — authoritative fields (verified)

`validateInfoMessage` (`lambdas/src/functions/rds-info-writer/validations.ts:13`) requires
**exactly**: `device`, `signal`, `millis`, `memory`, `timestamp` as numbers and `network`,
`ip` as strings — all seven mandatory, any missing/mistyped field throws (→ Sentry, row not
written). `timestamp` is epoch **seconds**. There is **no `firmware` field** in the validator
(the draft contract listed one — it's harmless as an ignored extra, but the firmware must not
omit any of the seven). This section is the authoritative heartbeat spec; if the firmware's
`sendStatus` differs, fix the firmware, not the lambda.

### 8.3 Firmware endpoint auth change for OTA

The camera calls `GET /api-for-devices/firmware[/version]` with `id + token(deviceToken) +
mac + hardware`. Today the route only accepts mainboard lot credentials
(`validateAndAttachDevice`). The composite-middleware change in Phase 2 step 5 must ship
**before** the first camera OTA is attempted; until then cameras can still be updated via
`updateFirmware` jobs (signed `downloadUrl` in the payload), which works with no server
change. Confirm with the firmware side which path v1 firmware actually uses so the sequencing
is right — if it's jobs-only, 8.3 becomes a fast-follow; if it polls `/firmware/version`,
it's a Phase 2 blocker.

### 8.4 LWT events consumer

`connectionLost`/`connectionRestored` (§2.7) currently have **no consumer** in the webapp —
connection state is already handled by `rds-connection-status-updater` (AWS IoT presence
events keyed on the clientId) and by heartbeats. Decide: persist them as CAMERA events in
`rds-event-writer` (Phase 2 step 4 makes that a two-line case) or drop them silently. Either
is contract-compatible; the firmware publishes them regardless.
