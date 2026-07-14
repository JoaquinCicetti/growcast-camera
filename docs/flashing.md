# Flashing & troubleshooting — node-32-camera (AI-Thinker ESP32-CAM)

Everything in this guide was validated on real hardware (ESP32-D0WDQ6 rev 1.0,
4 MB flash, adapter without auto-reset wiring). Commands run from the repo root.

## 1. Wiring (USB-serial adapter, no ESP32-CAM-MB base board)

| Adapter | ESP32-CAM |
|---|---|
| 5V | 5V |
| GND | GND |
| TX | U0R |
| RX | U0T |
| — | **GPIO0 → GND** (jumper, ONLY while flashing) |

- **Power matters**: WiFi bursts draw ~400 mA spikes. If the board resets randomly
  or serial output is garbled, power it from a separate 5 V supply (common GND
  with the adapter). A `flash read err, 1000` right after pressing RST is button
  contact bounce — it self-recovers, ignore it.
- Most cheap adapters have **no DTR/RTS auto-reset**: every esptool/PlatformIO
  connect needs a manual entry into download mode.

## 2. Entering download mode (needed before EVERY flash command)

1. Connect the **GPIO0 → GND** jumper.
2. Press **RST** (button on the back).
3. Run the flash command. If it hangs at `Connecting......`, press RST again
   while it retries.
4. When done: **remove the jumper**, press RST → firmware runs.

Serial monitor and esptool cannot share the port. If you get
`Could not open ... port is busy`: close the monitor (`Ctrl+C`), or find and
kill the holder: `lsof /dev/cu.usbserial-*` → `kill <PID>`.

## 3. Normal day-to-day flow

```bash
cp include/secrets.h.example include/secrets.h   # first time; edit values
pio run -e esp32cam-dev                          # build (envs: -dev / -mock / -prod)
pio run -e esp32cam-dev -t upload                # flash firmware   [download mode!]
pio run -e esp32cam-dev -t uploadfs              # flash portal page (only when data/ changed)
pio device monitor                               # 115200 baud      [jumper OFF]
```

- `upload` writes bootloader + partition table + app. `uploadfs` writes ONLY the
  LittleFS partition (portal page) — it does not touch the firmware, and firmware
  uploads do not touch it. You almost never need `uploadfs` twice.
- After editing `include/secrets.h` you must rebuild — it's compiled in.
- The mock env needs your computer's LAN IP in `secrets.h`
  (`configSERVER_URL = "192.168.x.x:4000"`); check it with `ipconfig getifaddr en0`.

## 4. Full recovery — board boot-loops / flash state unknown

**Known-good signature of an empty/broken app**: the monitor shows only the ROM
lines (`ets Jun 8 2016 ... load:... entry 0x400805e4`) repeating with
`rst:0x3 (SW_RESET)` and **nothing after `entry`**. The Arduino bootloader logs
nothing, so "no valid app found" loops silently. Fix: write everything, one shot:

```bash
PY=$(head -1 $(which pio) | cut -c3-)   # the python that pio uses
ESPT=~/.platformio/packages/tool-esptoolpy/esptool.py

$PY $ESPT --chip esp32 --port /dev/cu.usbserial-0001 --baud 460800 write_flash --erase-all \
  0x1000   .pio/build/esp32cam-dev/bootloader.bin \
  0x8000   .pio/build/esp32cam-dev/partitions.bin \
  0xe000   ~/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin \
  0x10000  .pio/build/esp32cam-dev/firmware.bin \
  0x390000 .pio/build/esp32cam-dev/littlefs.bin
```

(Offsets match `partitions_esp32cam_4mb.csv`: otadata/boot_app0 at `0xe000`,
app0 at `0x10000`, storage at `0x390000`. `littlefs.bin` comes from
`pio run -e esp32cam-dev -t buildfs`.)
Drop `--baud 460800` to `115200` if writes fail. Every image is hash-verified
by esptool — if it says `Hash of data verified`, the flash IS correct.

To inspect instead of guessing (all `0xFF` = empty):
```bash
$PY $ESPT --chip esp32 --port /dev/cu.usbserial-0001 read_flash 0x20000 16 /tmp/app16.bin && xxd /tmp/app16.bin
```

## 5. Factory reset / re-provision (wipe config, keep firmware)

Easiest first — no jumper, no esptool:

1. **Serial command**: with the monitor open, type `wipe` + Enter → full config
   wipe + reboot into QR scan. `wifi` + Enter drops only the WiFi credentials.
2. **RST gesture**: press RST **6 times rapidly** (each press within 30 s of
   the previous boot). The device wipes all config, confirms with **5 flash
   blips**, and goes straight to QR scan. (3–5 rapid presses = AP portal, see
   §6 — keep pressing to escalate to the wipe.)

Low-level fallback (flash state unknown): device config (WiFi, claim identity,
certs, camera settings) lives in the NVS partition at `0x9000`, size `0x5000`.
Overwrite it with 0xFF **in the same command** as a firmware write (chaining
two esptool invocations often fails on adapters without auto-reset — the chip
stops responding between them):

```bash
python3 -c "open('/tmp/blank_nvs.bin','wb').write(b'\xff'*0x5000)"
$PY $ESPT --chip esp32 --port /dev/cu.usbserial-0001 --baud 460800 write_flash \
  0x9000  /tmp/blank_nvs.bin \
  0x10000 .pio/build/esp32cam-mock/firmware.bin
```

Remote alternatives once provisioned: the `deleteWifiCredentials` /
`deleteDevice` MQTT jobs, or the portal's re-provision flow.

## 6. Reading the LEDs

| Red LED (GPIO33) | State |
|---|---|
| fast blink (5/s) | **scanning for QR** — scans forever until a valid QR is read |
| 1/s blink | joining WiFi |
| double-blink + pause | claiming |
| solid | running, MQTT connected |
| slow blink (0.5 Hz) | running, MQTT down (normal in mock mode — mock can't fake AWS IoT) |
| **triple-blink + pause** | **portal (AP) mode — NOT scanning.** Wait 30 s, then RST once to rescan |
| rapid flicker | OTA in progress |
| long-long-long + pause | camera hardware fault |

White flash LED: **2 blips = QR decoded** · **3 blips = claim OK** ·
**1 long flash = QR seen but invalid** · **5 blips = wipe gesture accepted**.

Gotchas that bit us:
- RST-press gestures (each within 30 s of the previous boot): **3–5 presses =
  portal**, **6+ presses = wipe all credentials** (§5). A single accidental
  extra press keeps you in the portal; only a deliberate mash wipes.
- If the QR won't decode: bigger QR (laptop screen > phone), try **30–40 cm**
  (stock lenses focus far), avoid glare, hold steady for a few seconds.

## 7. Mock-mode end-to-end test

```bash
cd mock-server && npm install && npm start     # http://<your-LAN-IP>:4000
```

1. Build + flash the `esp32cam-mock` env (secrets.h → your LAN IP, §3/§5).
2. Open `http://<LAN-IP>:4000/provision` → enter WiFi + interval → **Generar QR**.
3. RST the camera, wait for fast blink, show the QR.
4. Photos appear at `http://<LAN-IP>:4000/gallery` (double-L).
   Uploaded files land in `mock-server/uploads/`.
5. Server flags for failure testing: `QUOTA=1` (429 backoff), `EXPIRED=1`
   (claim reject), `FAIL=claim|upload-request|confirm-upload` (500s),
   `CLAIM_TOKEN=GC-...` (pin token), `FIRMWARE_FILE=fw.bin` (OTA).
6. `http://<LAN-IP>:4000/` is the camera's **AP-fallback portal page** hosted for
   browser development only — its network list is fake there. Not part of the
   normal flow.
7. Expected serial errors in mock mode: `DNS Failed for mock.invalid` +
   `MQTT:CONNECT_FAIL` — the mock returns a fake IoT endpoint; MQTT/jobs need
   the real backend.

## 8. Monitor problems

- `addr2line ... firmware.elf: No such file` spam → the exception decoder can't
  find the elf for the env you flashed. Rebuild that env (`pio run -e <env>`)
  or start the monitor with the right `-e`, or remove `monitor_filters` from
  `platformio.ini`.
- `cam_hal: EV-VSYNC-OVF` spam while scanning → harmless; the sensor outputs
  frames faster than the QR decoder consumes them.
- `E esp_core_dump_flash: No core dump partition found!` at boot → harmless
  (we don't allocate a coredump partition).

## 9. One-time host setup problems we hit

- `ModuleNotFoundError: No module named 'intelhex'` during build → PlatformIO's
  python env is missing it: `$PY -m pip install intelhex` (with `$PY` from §4 —
  note Homebrew's platformio uses its own python, not `~/.platformio/penv`).
- Two PIO cores installed (Homebrew + penv) prints an "Obsolete PIO Core"
  warning — cosmetic, but keep using one consistently.
