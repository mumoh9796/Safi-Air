# Safi-Air: system design

How the project is put together, for the report, the panel and anyone who wants to change it.
For installing and running it, see the [README](../README.md).

![Architecture](diagrams/architecture.png)

## Guiding rules

- **One file per job.** The firmware is one sketch, the server is one Flask file (plus `analytics.py`), and the dashboard and simulator are one HTML file each.
- **No build tools.** The pages are plain HTML; Chart.js and Three.js load from a CDN. The server is `python app.py`.
- **One script to run it.** `start_server.bat` / `start_server.sh` create the Python environment, install, create `.env` and start the server.
- **The alarm is decided on the device.** The buzzer works with no Wi-Fi; the server stores, analyses and displays.
- **Two protocols, nothing lost.** MQTT first, HTTP if the broker is down, the flash outbox if both fail. The server stores each reading once (`UNIQUE(device_id, seq)`).

## Project structure

```
Safi-Air/
├── safi_air_detector/safi_air_detector.ino  ← device firmware (one sketch)
├── test_sketches/
│   ├── mq7_test/mq7_test.ino                ← checks the MQ-7 wiring and voltage
│   └── buzzer_test/buzzer_test.ino          ← finds out active / passive buzzer, plays the patterns
├── server/
│   ├── app.py            ← web server + database + API + MQTT ingest + discovery (Flask)
│   ├── analytics.py      ← statistics and the "When is CO highest?" model
│   ├── dashboard.html    ← live dashboard (one file)
│   ├── simulator.html    ← 3D kitchen simulator, can drive the real device (one file)
│   ├── simulate.py       ← fake device / a week of fake history, for testing without hardware
│   ├── requirements.txt
│   └── .env.example      ← settings template (the real .env is git-ignored)
├── tools/upload.ps1, monitor.ps1   ← compile + upload + serial monitor (Windows)
├── docs/                 ← this file + diagrams (HTML → PNG)
├── start_server.bat / .sh
├── .gitignore / .gitattributes
└── README.md
```

---

## 1. Device firmware: how the sketch is organised

`safi_air_detector.ino`, top to bottom:

1. **Settings block.** Every pin and number is a `#define` at the top: limits, timer intervals, file paths, MQTT topics. `#if CONFIG_IDF_TARGET_ESP32S3 … #else … #endif` picks the pins for an ESP32-S3 or a classic ESP32.
2. **Global state.** Library objects (WiFiManager, PubSubClient, Preferences, DHT) and flags (`fsOk`, `dhtOk`, `mq7Ready`, `buzzerIsOn`, `simActive`, `outboxHasData`) and timers (`lastRead`, `lastSend`, `lastLog`…).
3. **Small helpers, one job each, in sections:**
   | Section | Functions |
   |---|---|
   | Time (NTP) | `timestamp()`, `localTime()` |
   | Limits (from the server) | `loadLimits()`, `updateLimitsFrom()` |
   | Simulator injection | `startInjection()`, `stopInjection()`, `checkInjection()` |
   | Reading the sensors | `readAnalog()` (trimmed mean of 16), `faultFromPin()`, `mvToRs()`, `ratioToPpm()`, `calibrateR0()`, `sampleDht()`, `updateHeatTrend()` |
   | Alarm | `isAlarm()`, `setLevel()`, `updateBuzzer()`, `buzzerOn()` / `buzzerOff()`, `chirp()`, `updateLed()`, `sampleMq7()` |
   | Local storage | `setupStorage()`, `today()`, `deleteOldDays()`, `logToFlash()`, `outboxAdd()`, `drainOutbox()` |
   | Network | `discoverServer()` (UDP broadcast), `httpPost()`, `mqttEnsure()`, `mqttCallback()`, `buildJson()`, `sendToServer()` |
   | Setup hotspot, button, serial | `setupWifi()`, `serviceWifi()`, `onPortalSave()`, `checkBootButton()`, `handleSerial()`, `statusLine()`, `printStatus()` |
4. **`setup()`** runs once: clock to 80 MHz, start-up chirp, load saved settings, start LittleFS, MQTT client, Wi-Fi (saved network or setup hotspot), NTP.
5. **`loop()`** never blocks on `delay()`; every job has a timer gate:
   ```cpp
   void loop() {
     serviceWifi(); mqtt.loop(); checkBootButton(); handleSerial();
     checkInjection();          // simulator values time out by themselves
     updateBuzzer(now);         // beeping runs on a millis() timer
     if (now - lastDht >= DHT_EVERY) sampleDht();
     if (outbox && online && now - lastDrain >= DRAIN_EVERY) drainOutbox();
     if (now - lastRead < READ_EVERY) return;        // timer gate
     sampleMq7(now);                                 // 1 read → 2 decide alarm
     if (now - lastSend >= SEND_EVERY) { sendToServer(); statusLine(); }   // 3 send, 5 status line
     if (now - lastLog >= LOG_EVERY) logToFlash();   // 4 log locally
   }
   ```

**Patterns used**
- **Timer gates** (`millis() - last >= interval`) instead of `delay()`, so the buzzer, button and setup page keep working.
- **The decision is made on the device.** `isAlarm()` uses the limits saved in flash; the server only sends new limits.
- **Settings survive a restart** (Preferences/NVS): server URL, API key, topic, limits, R0 calibration, sequence number (written once per 50 readings to save flash wear).
- **Self-healing.** After 5 failed HTTP uploads the device searches for the server again (UDP broadcast). It also searches on every Wi-Fi (re)connect, so the laptop's IP can change between venues.
- **Rolling daily logs.** One CSV per day in `/logs/YYYY-MM-DD.csv` (one line a minute); the oldest is deleted when there are more than 7, or when flash runs low.
- **Outbox.** A reading that can't go out by MQTT or HTTP is saved as `<crc32> <json>`; it is uploaded later in batches of 20 and damaged lines are skipped.
- **Fault-safe sensing.** Below 200 mV the MQ-7 is "not connected" and never raises a CO alarm; ADC clipping on a calibrated sensor is treated as danger; calibration is refused on a bad signal.
- **One status line per cycle** on Serial, e.g. `18:20:10 CO 3.2 ppm | 27.1 C | 60 %RH | normal | WiFi 1 MQTT 1 | outbox 0`.

![Alarm logic](diagrams/alarm_logic.png)

---

## 2. Server: `app.py`

One Flask file in this order:

1. **Config:** `.env` loader, `PORT`, `DISCOVERY_PORT`, `DB_PATH`, `API_KEY`, MQTT settings, `DEFAULT_LIMITS`.
2. **Database helpers:** `db()` opens SQLite (WAL); `init_db()` creates the tables if missing and adds new columns (a tiny migration). Tables: `readings` (one row per reading, `UNIQUE(device_id, seq)`), `alerts` (level changes reported by the device), `settings` (key/value: the limits).
3. **Logic helpers:** `get_limits()`, `check_limits()`, `warnings_for(reading, limits)`, `to_dict(row)` (row → JSON with warnings attached), `clean_reading()` (validation), `insert_reading()`, `store()`, `known_devices()`, `injection_reply()`.
4. **API routes:**

   | Route | Purpose |
   |---|---|
   | `POST /api/readings` 🔑 | Device sends a reading; it's stored, and the reply carries the current limits (and simulator values, if any) |
   | `POST /api/readings/batch` 🔑 | Outbox upload after an outage |
   | `GET /api/latest` | Newest reading with warnings, limits, device status, server address, simulation state |
   | `GET /api/history?hours=` | Readings for the charts (long ranges averaged to ≤ 2000 points, keeping each bucket's peak) |
   | `GET /api/devices` | Devices seen, online / stale / offline |
   | `GET /api/limits`, `POST /api/limits` 🔑 | Read / change the alarm limits (sent to devices by MQTT, retained) |
   | `GET /api/stats`, `GET /api/patterns` | Analytics and the peak-time model (`analytics.py`) |
   | `GET /api/alerts`, `POST /api/alerts/<id>/ack` 🔑 | Alert log |
   | `POST /api/command` 🔑 | silence · test · calibrate · clear_queue (over MQTT) |
   | `POST /api/simulate`, `POST /api/simulate/stop` 🔑 | 3D simulator drives the real device |
   | `GET /api/export.csv` | Download readings |
   | `GET /`, `GET /simulator` | The two pages |

5. **Background threads:** the MQTT subscriber (paho, `…/+/telemetry|alert|status`) and the UDP responder that answers `SAFIAIR_DISCOVER` with `SAFIAIR_SERVER 8000`.
6. **`__main__`:** `init_db()`, start the threads, print the addresses, `app.run(host="0.0.0.0")`.

**Patterns used**
- **The server is the single source of truth for limits.** They come back in every HTTP reply and as a retained MQTT message, so the device and the dashboard always agree.
- **Warnings are worked out when data is read**, not stored. Changing a limit re-labels old data automatically.
- **Small in-memory `devices` dict** for last seen, RSSI, flash use, firmware version and the MQTT last-will status.
- **Simulated readings are flagged** (`simulated = 1`), marked in the alert log, and left out of the analytics and the peak model.

## 3. Dashboard: `dashboard.html`

One file: `<style>`, the page, one `<script>`.

1. **Layout:** header (device, time range, CSV, link to the simulator) → banner → four cards (CO, temperature, humidity, device) → CO chart (limits as dashed lines) → temperature/humidity chart → "When is CO highest in the kitchen?" → analytics + device panel with commands → limits form → warnings (grouped into episodes) + alert log.
2. **Script:** `api()` fetch helper (asks for the API key once, keeps it for the session); `refresh()` every 3 s (`/api/latest`: banner, cards, device panel); `loadHistory()` every 15 s (charts, warnings, alerts, stats); `loadPatterns()` every 60 s.
3. **Styling:** CSS variables (`--ok`, `--warn`, `--bad`, light and dark). State is shown by adding or removing a class, never by inline colours. A simulated reading shows a purple **SIMULATED** pill and a "SIMULATION TEST" banner.

## 4. 3D simulator: `simulator.html`

One file using **Three.js from a CDN through an import map** (no npm, no build).

**Page layout:** `#view` (3D canvas, floating labels, Room / Detector close-up buttons) and `#panel` (mode, alarm, sliders, scenarios, serial monitor).

**The script, in order:**
1. **Config and state:** `limits` (replaced by the server's), `PRESETS` (clean air, breakfast cooking, jiko in a closed room, dangerous build-up, house fire, sensor unplugged), and `state = { co, temp, hum, connected }`, the only data the scene reads.
2. **Scene setup:** renderer with shadows and tone mapping, fog, `PerspectiveCamera` + `OrbitControls` (damping, zoom limits, never under the floor), hemisphere light + "sun" through the window.
3. **Textures drawn in code** with `canvasTex(w, h, draw)`: floor tiles, plaster, cardboard grain with corrugation, packing-tape seam, torn holes, MQ-7 mesh, DHT22 grille, smoke and flame sprites. No image files.
4. **Model from primitives:** the kitchen (walls, window, counter, shelf, jars), a charcoal jiko with coals and a sufuria, and **the Safi-Air prototype as built: a cardboard box** with the MQ-7 (grey ring and mesh), the DHT22 grille with its cut-out flap, and the buzzer hole. All parts and the torn holes in the face texture are placed from **one table** `P = { buzzer, mq7, dht, esp }`, so they always line up.
5. **Effect objects** created once and changed every frame: fire (additive sprites + flickering light), a **pool of 140 smoke sprites** switched on and off, buzzer rings + red light, a heat glow around the box, a room haze (fog colour and distance).
6. **Labels:** HTML `div`s placed every frame with `vector.project(camera)`; from far away only one "Safi-Air detector" label shows.
7. **Logic:** `isAlarm()` and `evaluate()` are exact copies of the firmware (EMA, hysteresis, 3-reading confirmation, heat rise, unplugged sensor).
8. **Modes:**
   - **Manual:** everything runs in the page.
   - **Watch device:** polls `/api/latest` every 2 s and shows the real room.
   - **Drive real device:** sliders and scenarios go to `POST /api/simulate`; the real ESP32 runs its own alarm logic on them, **the real buzzer rings**, and the dashboard reacts. Keep-alive every 20 s; leaving the mode (or closing the page) sends a stop, and the device times out by itself 60 s after the last update.
9. **Sound and serial:** one Web Audio square-wave oscillator switched on and off with the firmware's beep pattern; a serial monitor in the firmware's format.
10. **Animation loop:** readings → 0–1 targets → eased (`amt += (target - amt) * (1 - exp(-dt * k))`) → fire, smoke, haze, glow → buzzer pattern → render → labels.

![Drive mode](diagrams/drive_mode.png)

## 5. Data flow

```
Device ──(every 2 s) read → filter → decide alarm → buzzer
   │                          ├─► /logs/YYYY-MM-DD.csv  (1 line a minute, 7 days)
   ├─ MQTT …/telemetry, …/alert (every 10 s + at once on a level change) ─► broker ─► app.py ─► SQLite
   ├─ HTTP POST /api/readings (if MQTT is down) ─► app.py ─► SQLite
   │        ◄── reply: limits (+ simulator values)
   └─ outbox (if both fail) ─► POST /api/readings/batch later
Dashboard  ── polls /api/latest (3 s) + /api/history, /api/stats (15 s) + /api/patterns (60 s)
Simulator  ── Watch: polls /api/latest (2 s) · Drive: POST /api/simulate (on change + every 20 s)
Server     ── MQTT …/cmd (commands, inject) and …/limits (retained) ─► device
Discovery  ── device UDP broadcast "SAFIAIR_DISCOVER" ─► server replies "SAFIAIR_SERVER 8000"
```

## 6. Wiring

![Wiring](diagrams/wiring.png)

## 7. Build order (how it was built)

1. A sketch that reads the MQ-7 and DHT22 and prints them; small test sketches for the risky parts (`mq7_test`, `buzzer_test`).
2. MQ-7 maths: clean-air calibration, Rs/R0 → ppm, filter, fault checks.
3. One non-blocking `loop()` with timer gates; alarm logic and buzzer patterns.
4. Server: SQLite + `POST /api/readings`, tested with `simulate.py`.
5. Dashboard polling `/api/latest`, then charts, limits form, warnings.
6. Networking: MQTT (protocol 1) + HTTP fallback (protocol 2), setup hotspot, auto-discovery, limits sent back to the device.
7. Local storage: outbox with CRC + rolling daily logs.
8. Analytics and the time-of-day peak model.
9. 3D simulator: scene → model of the real cardboard box → effects → `state` → Watch mode → Drive mode (simulator → server → device).
10. Packaging: start scripts, `.gitignore`, README, this document, diagrams.

## 8. Design decisions

| Decision | Why |
|---|---|
| Alarm decided on the device | A life-safety alarm must work during Wi-Fi or server outages |
| MQTT first, HTTP second | MQTT is light and real-time and gives commands and last-will; HTTP works through networks that block port 1883 and suits batch uploads |
| UDP discovery | The laptop's IP changes between home, campus and demo venues; no reflashing needed |
| LittleFS instead of an SD card | No extra hardware; CRC lines survive power cuts; daily files are easy to read for the report |
| Warnings worked out on read | Limits can be tuned for a kitchen without rewriting stored data |
| Drive mode through the server (not straight to the device) | The simulator page can't reach the ESP32 directly from a phone or another network; the server already has the API key check, MQTT link and HTTP-reply fallback, and simulated readings are marked and excluded from analytics |
| Injection times out on the device | If the browser or server dies mid-test, the device still returns to its real sensors within 60 s (max 5 min) |
| Flask + SQLite | One process, one file database, runs on any laptop; the SQL ports to PostgreSQL |
