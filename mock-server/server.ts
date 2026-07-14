/**
 * node-32-camera mock server.
 *
 * One origin serves BOTH:
 *   1. the captive-portal page (../data) with its device API, so data/index.html
 *      can be developed in a browser (same pattern as core-main-fw/mock-server);
 *   2. a mock of the growcast backend the camera firmware calls when built with
 *      -D MOCK_SERVER (env esp32cam-mock, plain HTTP):
 *
 *      GET /api-for-devices/claim?token&mac&hardware
 *      GET /api-for-devices/camera/upload-request?id&token&mac&size
 *      PUT /mock-s3/<key>                  (stands in for the presigned S3 PUT)
 *      GET /api-for-devices/camera/confirm-upload?id&token&mac&key
 *      GET /api-for-devices/firmware?id&token&mac&hardware  (serve FIRMWARE_FILE)
 *      GET /gallery                        (view uploaded JPEGs in a browser)
 *
 * Contract frozen in docs/growcast-app-plan.md — keep this file in sync with it.
 *
 * Run:  npm install && npm start          (from mock-server/)
 * Point the firmware at it via configSERVER_URL in include/secrets.h
 * (e.g. "192.168.1.50:4000") and build the esp32cam-mock env.
 *
 * Flags (env vars):
 *   PORT=4000            port (default 4000)
 *   LATENCY=350          ms artificial delay on API calls
 *   FAIL=claim           force 500 on an endpoint (claim | upload-request | confirm-upload)
 *   EXPIRED=1            claim always answers 404 (expired/unknown token)
 *   QUOTA=1              upload-request always answers 429 (test device backoff)
 *   CLAIM_TOKEN=GC-...   only accept this exact token (default: any "GC-" token
 *                        and any 1-64 char token, single-use per run)
 *   FIRMWARE_FILE=path   .bin served by /api-for-devices/firmware (with
 *                        Content-Version: 2 header) for OTA testing
 */
import express, { Request, Response } from 'express'
import fs from 'fs'
import path from 'path'
import crypto from 'crypto'

const app = express()
app.use(express.json())

const PORT = Number(process.env.PORT) || 4000
const LATENCY = process.env.LATENCY !== undefined ? Number(process.env.LATENCY) : 350
const FAIL = process.env.FAIL || ''
const EXPIRED = process.env.EXPIRED === '1'
const QUOTA = process.env.QUOTA === '1'
const CLAIM_TOKEN = process.env.CLAIM_TOKEN || ''
const FIRMWARE_FILE = process.env.FIRMWARE_FILE || ''

const DATA_DIR = path.resolve(__dirname, '..', 'data')
const UPLOADS_DIR = path.resolve(__dirname, 'uploads')
fs.mkdirSync(UPLOADS_DIR, { recursive: true })

const delay = () => new Promise((r) => setTimeout(r, LATENCY))
const h =
  (fn: (req: Request, res: Response) => void) => async (req: Request, res: Response) => {
    console.log(`  ${req.method.padEnd(6)} ${req.originalUrl}`)
    await delay()
    fn(req, res)
  }

// ---- in-memory backend state ------------------------------------------------
interface DeviceRow {
  id: number
  mac: string
  deviceToken: string
  organization: number
}
const devices: DeviceRow[] = []
const usedClaimTokens = new Set<string>()
const confirmedKeys = new Set<string>()
let nextDeviceId = 100

const findDevice = (req: Request): DeviceRow | undefined => {
  const { id, token, mac } = req.query as Record<string, string>
  return devices.find(
    (d) => d.id === Number(id) && d.deviceToken === token && d.mac === (mac || '').toUpperCase()
  )
}

// Dummy PEMs: the mock cannot mint real AWS IoT certs. MQTT will fail against
// mock.invalid — expected; mock mode exercises QR -> claim -> upload only.
const DUMMY_PEM = (label: string) =>
  `-----BEGIN ${label}-----\nTU9DSy1OT1QtQS1SRUFMLUNFUlQ=\n-----END ${label}-----\n`

// ---- device API: claim --------------------------------------------------------
app.get(
  '/api-for-devices/claim',
  h((req, res) => {
    if (FAIL === 'claim') return res.status(500).send('Internal Server Error')
    const { token, mac, hardware } = req.query as Record<string, string>
    if (!token || !mac || !hardware) return res.status(404).send('Not Found')
    if (EXPIRED) return res.status(404).send('Not Found')
    if (CLAIM_TOKEN && token !== CLAIM_TOKEN) return res.status(404).send('Not Found')

    const normMac = mac.toUpperCase()
    // Idempotent retry: same token+mac gets the same device (rotated secret).
    const existing = devices.find((d) => d.mac === normMac)
    if (usedClaimTokens.has(token) && !existing) return res.status(404).send('Not Found')

    const device: DeviceRow =
      existing ??
      ({ id: nextDeviceId++, mac: normMac, deviceToken: '', organization: 3 } as DeviceRow)
    device.deviceToken = crypto.randomBytes(32).toString('hex')
    if (!existing) devices.push(device)
    usedClaimTokens.add(token)

    console.log(`    -> claimed device id=${device.id} mac=${normMac}`)
    res.status(200).json({
      id: device.id,
      organization: device.organization,
      deviceToken: device.deviceToken,
      certificate: {
        ca: DUMMY_PEM('CERTIFICATE'),
        cert: DUMMY_PEM('CERTIFICATE'),
        privateKey: DUMMY_PEM('RSA PRIVATE KEY')
      },
      endpoint: 'mock.invalid',
      environment: 'dev',
      utcOffsetInSeconds: -10800
    })
  })
)

// ---- device API: two-phase upload --------------------------------------------
app.get(
  '/api-for-devices/camera/upload-request',
  h((req, res) => {
    if (FAIL === 'upload-request') return res.status(500).send('Internal Server Error')
    const device = findDevice(req)
    if (!device) return res.status(404).send('Not Found')
    if (QUOTA) return res.status(429).json({ error: 'quota_exceeded', retryAfterSeconds: 3600 })

    const size = Number((req.query as Record<string, string>).size)
    if (!Number.isFinite(size) || size <= 0 || size > 5 * 1024 * 1024)
      return res.status(400).json({ error: 'invalid_size' })

    const now = new Date()
    const key = `camera-images/${device.organization}/${device.id}/${now.getUTCFullYear()}/${String(
      now.getUTCMonth() + 1
    ).padStart(2, '0')}/${Date.now()}.jpg`
    res.status(200).json({
      url: `http://${req.headers.host}/mock-s3/${key}`,
      key,
      expiresIn: 600
    })
  })
)

// Stand-in for S3: accept the raw JPEG PUT.
app.put(
  '/mock-s3/*',
  express.raw({ type: () => true, limit: '6mb' }),
  h((req, res) => {
    const key = decodeURIComponent(req.path.replace('/mock-s3/', ''))
    const file = path.join(UPLOADS_DIR, key.replace(/\//g, '_'))
    fs.writeFileSync(file, req.body as Buffer)
    console.log(`    -> stored ${key} (${(req.body as Buffer).length} bytes)`)
    res.status(200).end()
  })
)

app.get('/mock-s3/*', (req, res) => {
  const key = decodeURIComponent(req.path.replace('/mock-s3/', ''))
  const file = path.join(UPLOADS_DIR, key.replace(/\//g, '_'))
  if (!fs.existsSync(file)) return res.status(404).end()
  res.type('image/jpeg').send(fs.readFileSync(file))
})

app.get(
  '/api-for-devices/camera/confirm-upload',
  h((req, res) => {
    if (FAIL === 'confirm-upload') return res.status(500).send('Internal Server Error')
    const device = findDevice(req)
    if (!device) return res.status(404).send('Not Found')
    const key = (req.query as Record<string, string>).key || ''
    if (!key.startsWith(`camera-images/${device.organization}/${device.id}/`))
      return res.status(400).json({ error: 'invalid_object_key' })
    const file = path.join(UPLOADS_DIR, key.replace(/\//g, '_'))
    if (!fs.existsSync(file)) return res.status(400).json({ error: 'object_not_found' })
    confirmedKeys.add(key)
    res.status(200).json({ id: confirmedKeys.size, key, sizeBytes: fs.statSync(file).size })
  })
)

// ---- device API: OTA ----------------------------------------------------------
app.get(
  '/api-for-devices/firmware',
  h((req, res) => {
    const device = findDevice(req)
    if (!device) return res.status(404).send('Not Found')
    if (!FIRMWARE_FILE || !fs.existsSync(FIRMWARE_FILE)) return res.status(404).send('Not Found')
    res.setHeader('Content-Version', (req.query as Record<string, string>).id || '0')
    res.type('application/octet-stream').send(fs.readFileSync(FIRMWARE_FILE))
  })
)

// ---- provisioning QR page (stand-in for the Growcast app's Add Camera) --------
app.get('/provision', (_req, res) => res.sendFile(path.join(__dirname, 'provision.html')))
app.get('/qrcode.js', (_req, res) => {
  // Main library (defines the `qrcode` global) + the optional UTF-8 extension,
  // which patches qrcode.stringToBytes so SSIDs with accents encode correctly.
  const dist = path.join(__dirname, 'node_modules', 'qrcode-generator', 'dist')
  const lib = fs.readFileSync(path.join(dist, 'qrcode.js'), 'utf8')
  const utf8 = fs.readFileSync(path.join(dist, 'qrcode_UTF8.js'), 'utf8')
  res.type('application/javascript').send(lib + '\n' + utf8)
})

// ---- gallery: eyeball uploaded frames -----------------------------------------
app.get('/gallery', (_req, res) => {
  const files = fs.readdirSync(UPLOADS_DIR).filter((f) => f.endsWith('.jpg'))
  const items = files
    .map(
      (f) =>
        `<figure><img src="/uploads/${f}" style="max-width:320px"><figcaption>${f}</figcaption></figure>`
    )
    .join('\n')
  res.send(`<!doctype html><meta charset="utf-8"><title>mock uploads</title>
    <body style="font-family:sans-serif;display:flex;flex-wrap:wrap;gap:16px">${
      items || 'No uploads yet.'
    }</body>`)
})
app.use('/uploads', express.static(UPLOADS_DIR))

// ---- captive-portal page + its API (browser dev of data/index.html) -----------
const NETWORKS = [
  { ssid: 'MiCasa_5G', rssi: -46 },
  { ssid: 'Invernadero-2.4', rssi: -58 },
  { ssid: 'Galpón Norte', rssi: -67 },
  { ssid: 'Vecino_Movistar', rssi: -83 }
]

app.get(
  '/networks',
  h((req, res) => {
    if (req.query.startPointer === undefined)
      return res.status(400).send('Bad param (startPointer)')
    res.status(200).json(NETWORKS)
  })
)

app.put(
  '/credentials',
  h((req, res) => {
    const { ssid, password, claim } = req.body || {}
    if (ssid === undefined || password === undefined)
      return res.status(400).send("JSON missing required 'ssid' or 'password'")
    console.log(`    -> credentials ssid=${ssid} claim=${claim ?? '(none)'} (device would reboot)`)
    res.status(200).send('OK')
  })
)

app.get(
  '/mac',
  h((_req, res) => res.status(200).json({ mac: 'AA:BB:CC:DD:EE:FF' }))
)

app.get(
  '/config',
  h((_req, res) => res.status(200).json({ appDomain: 'https://dev.growcast.io' }))
)

app.use(express.static(DATA_DIR))
app.use((_req, res) => res.sendFile(path.join(DATA_DIR, 'index.html'))) // SPA fallback

app.listen(PORT, () => {
  console.log(`camera mock server on http://localhost:${PORT}`)
  console.log(`  provision QR: http://localhost:${PORT}/provision   <-- start here`)
  console.log(`  gallery:      http://localhost:${PORT}/gallery`)
  console.log(`  portal page:  http://localhost:${PORT}/  (the camera's AP-fallback page, dev only)`)
  console.log(
    `  flags: LATENCY=${LATENCY} FAIL=${FAIL || '-'} EXPIRED=${EXPIRED} QUOTA=${QUOTA} CLAIM_TOKEN=${
      CLAIM_TOKEN || '(any)'
    }`
  )
})
