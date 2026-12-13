# Safi-Air · kitchen CO & smoke detector

**An end-to-end IoT system that watches a kitchen for carbon monoxide, smoke and heat, sounds a buzzer on the spot, and sends everything to a cloud dashboard that learns when CO is usually highest.**

*CIC 3350 Embedded Systems · Meru University of Science and Technology · Group assignment*

ESP32-S3 · MQ-7 · DHT22 · buzzer · LittleFS · MQTT + HTTP · Python Flask · SQLite · Chart.js · Three.js

![Architecture](docs/diagrams/architecture.png)

---

## Contents

1. [The problem](#1-the-problem)
2. [What it does](#2-what-it-does)
3. [Project structure](#3-project-structure)
4. [Quick start](#4-quick-start)
5. [Hardware](#5-hardware)
6. [Wiring](#6-wiring)
7. [Firmware: build and upload](#7-firmware-build-and-upload)
8. [Wi-Fi setup (hotspot)](#8-wi-fi-setup-hotspot)
9. [Calibrating the MQ-7](#9-calibrating-the-mq-7)
10. [Using the device](#10-using-the-device)
11. [Server](#11-server)
12. [Dashboard](#12-dashboard)
13. [3D simulator and "Drive real device"](#13-3d-simulator-and-drive-real-device)
14. [API and MQTT reference](#14-api-and-mqtt-reference)
15. [How it works](#15-how-it-works)
16. [Testing](#16-testing)
17. [Security](#17-security)
18. [Troubleshooting](#18-troubleshooting)
19. [Limitations and future work](#19-limitations-and-future-work)
20. [Assignment task map](#20-assignment-task-map)
21. [Team](#21-team)
22. [References](#22-references)

---

## 1. The problem

Carbon monoxide is a colourless, odourless gas produced when charcoal, firewood, paraffin or LPG burns without enough oxygen. In many Kenyan homes the **kitchen** is where it happens: a charcoal jiko or a gas cooker in a small room, with the door and window closed in the evening or in cold weather. Early signs (headache, dizziness, nausea) are easy to miss, and smoke alarms don't detect CO.

**Safi-Air** is a small detector for the kitchen wall that:
- measures **CO, temperature and humidity** continuously and **sounds a buzzer** at dangerous levels, even with no internet;
- sends readings and alerts to a **cloud dashboard**, so someone outside the kitchen can see them;
- **learns when CO peaks** (for example "18:00–21:00, when the evening jiko is lit, on 7 of 7 days"), so the household can ventilate or move the jiko outside at those times.

## 2. What it does

| Feature | Details |
|---|---|
| CO measurement | MQ-7, 16-sample trimmed mean every 2 s → Rs/R0 → ppm → EMA filter |
| Temperature & humidity | DHT22, heat index, fast heat-rise detection (possible fire) |
| Local alarm | **Buzzer**: warning = a beep every 2 s, danger = fast 250 ms beeps; on-board RGB LED; BOOT button to silence or test |
| Alert levels | **normal** < 35 ppm ≤ **warning** < 100 ppm ≤ **danger**, 5 ppm hysteresis, 3 readings in a row to escalate; limits editable from the dashboard |
| Two cloud protocols | **MQTT** (live telemetry, alerts, commands, limits) + **HTTP REST** (fallback, batch upload) |
| Local storage (no SD card) | LittleFS on the ESP32's flash: daily CSV logs (7 days) + an offline outbox with CRC checks |
| Easy setup | Wi-Fi via a hotspot setup page (no password in the code); the server is **found automatically** on the network |
| Server | One Flask file + SQLite: validation, de-duplication, alert log, analytics |
| Analytics | 8-hour TWA exposure, trend, anomalies, time in each level, **"When is CO highest in the kitchen?" model + 24 h forecast** |
| Dashboard | Live cards, charts with limit lines, warnings grouped by episode, alert log, limits form, remote commands, CSV export |
| 3D simulator | The kitchen and the real cardboard prototype in 3D; **Drive mode controls the real device**: simulate smoke and the real buzzer rings |
| Fault handling | Unplugged MQ-7 (never a false alarm), ADC over-range (fail-safe danger), DHT22 failure, refused bad calibrations |

## 3. Project structure

```
Safi-Air/
├── safi_air_detector/safi_air_detector.ino  ← device firmware (one sketch)
├── test_sketches/
│   ├── mq7_test/mq7_test.ino                ← checks the MQ-7 wiring and voltage
│   └── buzzer_test/buzzer_test.ino          ← active or passive buzzer? plays the patterns
├── server/
│   ├── app.py            ← web server + database + API + MQTT ingest + discovery (Flask)
│   ├── analytics.py      ← statistics and the peak-time model
│   ├── dashboard.html    ← live dashboard (one HTML file, no build step)
│   ├── simulator.html    ← 3D kitchen simulator (one HTML file, no build step)
│   ├── simulate.py       ← fake device / fake history for testing without hardware
│   ├── requirements.txt
│   └── .env.example      ← settings template; your real .env is git-ignored
├── tools/
│   ├── upload.ps1        ← compile + upload + serial monitor (Windows)
│   └── monitor.ps1       ← serial monitor that never resets the ESP32-S3
├── docs/
│   ├── SYSTEM_DESIGN.md  ← how everything is organised and why
│   └── diagrams/         ← architecture, wiring, alarm logic, drive mode (HTML → PNG)
├── start_server.bat / start_server.sh   ← one-click: venv → install → .env → run
└── README.md
```

Each file does one job; nothing needs a build tool. The design is explained in [docs/SYSTEM_DESIGN.md](docs/SYSTEM_DESIGN.md).

## 4. Quick start

**Server and dashboard** (any laptop with Python 3.10+):

```powershell
git clone https://github.com/mumoh9796/Safi-Air.git
```
```powershell
cd Safi-Air
```
```powershell
.\start_server.bat
```

(`./start_server.sh` on Linux/macOS.) The first run creates `server/.env` from the template: **put the API key in it** (ask a teammate for it privately, never commit it). Then open:

- Dashboard: **http://localhost:8000** (from a phone on the same Wi-Fi: `http://<laptop-IP>:8000`, printed when the server starts)
- 3D simulator: **http://localhost:8000/simulator**

No hardware yet? Fill the dashboard with fake data:

```powershell
cd server; .\.venv\Scripts\python simulate.py --fast; .\.venv\Scripts\python simulate.py --history 7
```

**Device:** wire it ([§6](#6-wiring)), upload the sketch ([§7](#7-firmware-build-and-upload)), join its setup hotspot and pick your Wi-Fi ([§8](#8-wi-fi-setup-hotspot)). It finds the server by itself.

## 5. Hardware

| # | Part | Purpose | Notes |
|---|---|---|---|
| 1 | **ESP32-S3 DevKit** | Microcontroller, Wi-Fi | 12-bit ADC, native USB, 8 MB flash |
| 2 | **MQ-7 module** (AO/DO) | Carbon monoxide | Heater needs 5 V, about 150 mA |
| 3 | **DHT22 / AM2302** | Temperature, humidity | 3.3 V, read at most every 2 s |
| 4 | **Buzzer** (active module, or passive) | Local alarm | Active: sounds when the pin is HIGH. Passive: set `BUZZER_PASSIVE 1` |
| 5 | Resistors 10 kΩ + 20 kΩ | MQ-7 voltage divider (5 V → 3.3 V) | Strongly recommended |
| 6 | 10 kΩ | DHT22 pull-up | Only for a bare 4-pin DHT22 |
| 7 | Enclosure | **Cardboard box** in the prototype, with holes for the MQ-7, DHT22 and the buzzer | Leave air gaps; keep the MQ-7 heater away from the cardboard |
| 8 | USB-C **data** cable, 5 V supply | Power and upload | Charge-only cables won't upload |

**Why these parts:**
- **ESP32-S3** rather than an Arduino Uno, ESP8266 or STM32: built-in Wi-Fi, a 12-bit ADC, flash for LittleFS, native USB, and enough RAM for MQTT + HTTP + JSON. The Uno has no Wi-Fi and 2 KB of RAM; the ESP8266 has one ADC pin limited to 1 V.
- **MQ-7** is made for CO. The MQ-2 and MQ-135 react to many gases and can't tell CO apart from cooking smoke or alcohol, which matters in a kitchen.
- **DHT22** rather than DHT11: ±0.5 °C, −40 to 80 °C. Temperature adds fire detection (fast heat rise) and context.
- **Buzzer:** loud, cheap, no SD card or audio files, and works the instant the device decides.

**Mounting in the kitchen:** on a wall **1.5–3 m from the jiko or cooker**, at head height or higher, not directly above the pot (steam and grease) and not next to an open window. Too close and normal cooking will trip the heat alarm; too far and CO is detected late.

## 6. Wiring

![Wiring](docs/diagrams/wiring.png)

| Part | Pin | ESP32-S3 | Classic ESP32 |
|---|---|---|---|
| MQ-7 | VCC | **5V** (VBUS) | 5V / VIN |
| | GND | GND | GND |
| | AO | **GPIO4** through 10 kΩ (AO→pin) + 20 kΩ (pin→GND) | GPIO34 |
| DHT22 | VCC (+) | **3V3** | 3V3 |
| | DATA | **GPIO5** (10 kΩ pull-up to 3V3 on a bare sensor) | GPIO4 |
| | GND (−) | GND | GND |
| Buzzer | + / I/O | **GPIO15** | GPIO25 |
| | − / GND | GND | GND |
| BOOT button | | GPIO0 (on the board) | GPIO0 |

All grounds are common. With the divider fitted set `ADC_DIVIDER_RATIO 1.5`; if AO is wired straight (prototype), leave it at `1.0`, but the MQ-7's AO can exceed the ESP32-S3's 3.6 V limit at high CO, so fit the divider in the final build. The pins are in the **SETTINGS** block at the top of the sketch.

## 7. Firmware: build and upload

**Arduino IDE 2.x:**

1. *Boards Manager* → **esp32 by Espressif Systems 3.x** (tested 3.3.7).
2. *Library Manager*:

   | Library | Author | Tested |
   |---|---|---|
   | WiFiManager | tzapu | 2.0.17 |
   | PubSubClient | Nick O'Leary | 2.8 |
   | ArduinoJson | Benoit Blanchon | 7.x |
   | DHT sensor library | Adafruit | 1.4.x |
   | Adafruit Unified Sensor | Adafruit | 1.1.x |

   *If `DHT_kxn` is also installed, the IDE may pick it instead; remove it if you get DHT errors.*
3. Open `safi_air_detector/safi_air_detector.ino`. Check the SETTINGS block: `MQTT_TOPIC_BASE` (replace `groupXX` with your group number), `ADC_DIVIDER_RATIO`, the buzzer type, and `API_KEY` (or enter the key later on the setup page).
4. *Tools*: Board **ESP32S3 Dev Module** · USB CDC On Boot **Enabled** · Partition Scheme **Huge APP (3MB No OTA/1MB SPIFFS)** · the board's port.
5. **Upload**, then Serial Monitor at **115200** baud.

**Or the script** (Windows, uses the arduino-cli bundled with Arduino IDE 2):

```powershell
powershell -ExecutionPolicy Bypass -File tools\upload.ps1 -Compile
```

Without `-Port` it waits for download mode (hold **BOOT**, tap **RST**, release **BOOT**) and finds the port itself, uploads, then opens `tools\monitor.ps1`, which never toggles DTR/RTS and so never holds the ESP32-S3 in reset.

**Test sketches first** (optional but recommended): `test_sketches/mq7_test` prints the MQ-7 voltage with a verdict (no signal / OK / clipping); `test_sketches/buzzer_test` tells you whether your buzzer is active or passive and plays the alarm patterns.

## 8. Wi-Fi setup (hotspot)

There is **no Wi-Fi name or password in the code**.

1. On first boot (or when the saved network can't be reached for 15 s) the board opens a hotspot **`Safi-Air-XXXX`**, password **`cic3350setup`**. The LED turns purple.
2. Join it from a phone; the setup page opens (or browse to **192.168.4.1**).
3. **Configure WiFi** → choose a **2.4 GHz** network → password. Optional fields: server URL (normally found automatically), API key, MQTT topic base.
4. **Save.** Everything is stored in flash. The board connects and **finds the server by UDP broadcast** (`SAFIAIR_DISCOVER` → `SAFIAIR_SERVER 8000`), so a new laptop IP needs no change.

Hold **BOOT for 3 s** (or send `w`) to open the setup page again; send `r` to forget the network. The alarm keeps working while the page is open.

## 9. Calibrating the MQ-7

The MQ-7 measures CO as **Rs/R0**: its resistance now divided by its resistance in clean air (R0, saved in flash).

- **First boot:** after the 60 s warm-up the board calibrates by itself. **Do it in clean air** (outdoors or by an open window), **not** in the kitchen while cooking.
- **Manually:** send `c` on serial, or **Recalibrate** on the dashboard.
- A new MQ-7 should run for 24–48 h ("burn-in") before its readings settle.
- Calibration is **refused** (the old value is kept) if the signal is missing (< 200 mV), clipped (> 3050 mV) or unstable (> 150 mV spread).
- After changing the divider, recalibrate; changing `R0_NVS_KEY` forces a fresh calibration at the next boot.

## 10. Using the device

**BOOT button:** short press = silence for 2 min (while alarming) or a 3 s test beep (when quiet); hold 3 s = Wi-Fi setup hotspot.

**Serial keys (115200 baud):** `s` status · `c` calibrate · `t` test buzzer · `m` mute · `x` clear outbox · `d` find the server · `w` setup hotspot · `r` forget Wi-Fi.

**One status line every 10 s:**
```
18:20:10 CO 3.2 ppm | 27.1 C | 60 %RH | normal | WiFi 1 MQTT 1 | outbox 0
```

**Alert levels** (limits can be changed from the dashboard; the device saves them):

| Level | When | Buzzer | LED |
|---|---|---|---|
| normal | CO < 35 ppm and no heat alert | silent; 2 chirps when it clears | green (blue if offline) |
| warning | CO ≥ 35 ppm, or temperature ≥ 50 °C / rising ≥ 8 °C in 2 min | 200 ms beep every 2 s | amber |
| danger | CO ≥ 100 ppm, or the ADC clipped on a calibrated sensor | 250 ms on / 250 ms off | flashing red |
| sensor fault | MQ-7 below 200 mV (unplugged) | CO alarm paused, heat alarm still works | blinking blue |

Going up needs 3 readings in a row (6 s); going down uses 5 ppm hysteresis. Danger always un-mutes.

![Alarm logic](docs/diagrams/alarm_logic.png)

## 11. Server

`start_server.bat` / `start_server.sh` do everything. By hand:

```powershell
cd server
```
```powershell
python -m venv .venv; .\.venv\Scripts\activate; pip install -r requirements.txt
```
```powershell
copy .env.example .env; python app.py
```

**Settings** (`server/.env`, see [`.env.example`](server/.env.example)):

| Variable | Default | Meaning |
|---|---|---|
| `API_KEY` | *(public default if empty)* | Shared secret for writes and commands; same value as on the device |
| `PORT` / `DISCOVERY_PORT` | 8000 / 4210 | Web server / UDP discovery |
| `MQTT_HOST`, `MQTT_PORT`, `MQTT_USER`, `MQTT_PASS` | broker.hivemq.com, 1883 | Broker |
| `MQTT_TOPIC_BASE` | meru/cic3350/groupXX | Must match the firmware |
| `MQTT_ENABLED` | 1 | 0 = HTTP only |
| `DB_PATH` | data/safiair.db | SQLite file (git-ignored) |
| `TZ_OFFSET_HOURS` | 3 | Local time for the peak model (Kenya = UTC+3) |

**Windows Firewall:** allow Python on private networks the first time, otherwise the device can't reach port 8000 or the discovery port.

## 12. Dashboard

**http://localhost:8000**

- **Cards:** CO (level, SIMULATED / sensor-fault pills), temperature + heat index, humidity, device status.
- **Charts:** CO with the warning/danger limits as dashed lines; temperature (with the heat limit) and humidity. Ranges up to 7 days; long ranges are averaged server-side, keeping each bucket's peak.
- **When is CO highest in the kitchen?** Bars = on how many days CO was high in each hour; line = average CO; the peak 3-hour window in red; top hours, next expected peak and its chance.
- **Cloud analytics:** averages, 8-hour TWA vs the WHO guideline, trend, anomalies, time in warning/danger, delivery path (MQTT / HTTP / outbox), data gaps.
- **Device & delivery:** firmware, signal, flash use, raw ADC, server address, MQTT, whether the simulator is driving it. Buttons: **Silence alarm**, **Test buzzer**, **Recalibrate**.
- **Alarm limits** form: saved on the server, sent to the device at once (retained MQTT) and in every HTTP reply. Old readings are re-labelled because warnings are worked out when data is read.
- **Warnings** grouped into episodes (one cooking session = one row) and the **alert log** (level changes decided by the device, with Ack).

The first write action asks for the API key and keeps it for the browser session.

## 13. 3D simulator and "Drive real device"

**http://localhost:8000/simulator**: a kitchen with a charcoal jiko and the Safi-Air box on the wall, modelled on the real **cardboard prototype** (MQ-7 ring and mesh, DHT22 grille with its cut-out flap, buzzer hole, tape seam). Fire, smoke, room haze, heat glow and buzzer rings follow the readings. Views: **Room** and **Detector close-up**.

| Mode | What happens |
|---|---|
| **Manual** | Sliders (CO, temperature, humidity, MQ-7 connected) and scenarios (clean air, breakfast cooking, jiko in a closed room, dangerous build-up, house fire, sensor unplugged). An exact copy of the firmware logic decides the alarm in the browser. |
| **Watch device** | Follows the real device's readings every 2 s. |
| **Drive real device** | **Your sliders and scenarios are sent to the real ESP32.** It runs its own alarm logic on them: **the real buzzer rings and the dashboard reacts.** |

**How Drive works** (needs the API key):

1. The simulator posts the values to `POST /api/simulate` (on every change, and every 20 s as a keep-alive).
2. The server sends `{"cmd":"inject", …}` on the device's MQTT `…/cmd` topic, and also puts it in the reply to the device's next HTTP post in case MQTT is down.
3. The device swaps its sensor readings for those values, then filters, confirms (3 readings) and decides. The buzzer rings within about 6–8 s for danger.
4. Its readings are sent with `"simulated": true`. The dashboard shows a **SIMULATION TEST** banner, the alert log marks them `[simulated]`, and the analytics and peak model **leave them out**.
5. **Stopping:** press Manual or Watch, or close the page, and the device goes back to its real sensors at once. If the browser or server disappears, the device gives up by itself **60 s** after the last update (never more than 5 min).

![Drive mode](docs/diagrams/drive_mode.png)

## 14. API and MQTT reference

Base URL `http://<server>:8000`. 🔑 = needs the header `X-API-Key: <API_KEY>`. JSON unless noted.

| Method | Path | Purpose |
|---|---|---|
| POST 🔑 | `/api/readings` | One reading from the device. Reply: `stored`, `duplicates`, `limits` (+ `inject` / `inject_stop`) |
| POST 🔑 | `/api/readings/batch` | `{"device_id", "readings": [...]}` (≤ 500) from the outbox |
| GET | `/api/latest?device_id=` | Newest reading with `warnings`, `limits`, `device`, `server`, `simulation` |
| GET | `/api/history?device_id=&hours=24` | Chart data, oldest first |
| GET | `/api/devices` | Devices with online / stale / offline |
| GET / POST 🔑 | `/api/limits` | `{"warn_ppm", "danger_ppm", "heat_c"}` |
| GET | `/api/stats?device_id=&hours=` | Analytics (simulated readings excluded) |
| GET | `/api/patterns?device_id=&days=7` | Peak-time model (`high_ppm=` overrides the adaptive threshold) |
| GET | `/api/alerts?device_id=&limit=` | Alert log |
| POST 🔑 | `/api/alerts/<id>/ack` | Acknowledge an alert |
| POST 🔑 | `/api/command` | `{"device_id", "command": silence \| test \| calibrate \| clear_queue}` |
| POST 🔑 | `/api/simulate` | `{"device_id", "co_ppm", "temp_c", "humidity", "connected", "seconds"}` (5–300 s) |
| POST 🔑 | `/api/simulate/stop` | `{"device_id"}` |
| GET | `/api/export.csv?device_id=&hours=` | CSV download (no `hours` = everything) |
| GET | `/api/health` | Server and MQTT counters |

Errors: 400 bad input (with a message), 401 wrong key, 503 MQTT not connected (commands).

**MQTT topics** (`<base>/<device_id>/…`, base `meru/cic3350/groupXX`):

| Topic | Direction | Content |
|---|---|---|
| `telemetry` | device → server | a reading every 10 s |
| `alert` | device → server | the same reading, sent at once when the level changes |
| `status` | device → server | `online` (retained) / `offline` (last will) |
| `cmd` | server → device | `silence`, `test`, `calibrate`, `clear_queue`, or JSON `{"cmd":"inject", …}` / `{"cmd":"inject_off"}` |
| `limits` | server → device | `{"warn_ppm", "danger_ppm", "heat_c"}`, retained |

**Reading JSON** (same over MQTT and HTTP):
```json
{"device_id":"esp32s3-co-01","fw":"2.0","seq":2731,"ts":1797170000,"uptime_s":3605,
 "co_ppm":3.21,"co_ppm_min":2.9,"co_ppm_max":3.6,"co_mv":1180,"rs_r0":24.8,"co_adc":1402,"sensor_fault":"ok",
 "temp_c":27.1,"humidity":60.2,"heat_index":28.4,"level":"normal","heat_alert":false,"dht_ok":true,
 "mq7_ready":true,"simulated":false,"rssi":-58,"heap_free":201344,"fs_used":40960,"via":"mqtt"}
```
A level change adds `"event":"level_change","prev_level":"normal"`.

## 15. How it works

The full design (file by file) is in **[docs/SYSTEM_DESIGN.md](docs/SYSTEM_DESIGN.md)**. In short:

- **Edge processing:** 16 ADC samples per reading, drop the 3 highest and 3 lowest, calibrated millivolts (`analogReadMilliVolts`), Rs = RL·(Vc − V)/V, ppm = 99.04·(Rs/R0)^−1.518, EMA α = 0.3, fault checks, 10 s windows with min/max.
- **Non-blocking loop:** every job (read, DHT, send, log, outbox, buzzer, Wi-Fi page) has its own `millis()` timer gate. Network calls have short timeouts (2.5 s HTTP, 3 s MQTT) and retries are spaced out (MQTT every 10 s).
- **Two protocols:** MQTT for live data, alerts, commands and limits (low overhead, last will); HTTP when the broker is unreachable and for batch uploads. The server de-duplicates by `(device_id, seq)`, so a reading that arrives both ways is stored once.
- **Local storage without an SD card:** LittleFS on the 1 MB flash partition: `/logs/YYYY-MM-DD.csv` (one line a minute, oldest deleted after 7 days or when space runs low) and `/outbox.log` (≤ 192 KB, about 900 readings, CRC per line, uploaded 20 at a time).
- **Self-healing:** UDP server discovery on every Wi-Fi connect and after 5 failed uploads; MQTT reconnects; the DHT22 backs off when missing; the hotspot reopens when the saved network is gone.
- **Power:** CPU at 80 MHz, Wi-Fi modem sleep, 10 s aggregation + event-driven alerts (about 5× fewer transmissions than streaming every sample). No deep sleep on purpose: a safety detector must sample continuously, and the MQ-7 heater (~150 mA) dominates the power draw anyway. *(Measure the board's current with a USB power meter for the report.)*
- **Peak-time model:** valid, non-simulated readings → adaptive "high" threshold `max(P90, median + 3·MAD, median + 2 ppm)` → for each hour of the day, on how many days CO was high ("times high") and how many days it reached the warning limit → best 3-hour window → smoothed 24 h forecast and next expected peak.

## 16. Testing

**Without hardware:**

```powershell
cd server
```
```powershell
python simulate.py --fast                 # normal → leak → warning → danger → ventilation, back-dated
```
```powershell
python simulate.py --mode mixed           # live, MQTT + HTTP + a fake Wi-Fi outage uploaded as a batch
```
```powershell
python simulate.py --history 7            # a week of kitchen data for the peak model
```

Then pick `sim-co-01` or `sim-history-01` in the dashboard.

**Tests done:**

| Test | Result |
|---|---|
| HTTP ingest, batch, duplicates | ✅ duplicate `seq` stored once (`{"stored":0,"duplicates":1}`) |
| Validation and security | ✅ wrong key → 401; bad `device_id`, negative CO, `warn ≥ danger` → 400 with a message |
| All three delivery paths | ✅ simulated device: 8 via MQTT, 3 via HTTP, 1 recovered from the outbox batch |
| Warnings computed on read | ✅ changing the warning limit to 30 ppm re-labelled a stored 40 ppm reading |
| Alert log | ✅ normal → warning → danger → warning → normal with reasons |
| UDP discovery | ✅ `SAFIAIR_DISCOVER` answered with `SAFIAIR_SERVER 8000` |
| Peak model, 7 simulated days | ✅ 18:00–21:00 on 7 of 7 days, top hour 19:00, 3 episodes over the limit |
| 7-day charts | ✅ 10 080 readings averaged to about 2000 points, warnings grouped into 3 episodes |
| Drive mode, server side | ✅ `/api/simulate` → MQTT `{"cmd":"inject",…}`; HTTP reply carries `inject`; stop → `inject_off` + `inject_stop`; simulated readings marked in the alert log and excluded from analytics |
| Simulator | ✅ Manual: "Dangerous build-up" → DANGER after 3 readings, fire, smoke, buzzer rings; Drive mode start/stop against a device |
| Firmware compile | compiled in Arduino IDE (ESP32S3 Dev Module, Huge APP partition) |

**Still to test on the hardware with this firmware version:** the buzzer patterns, Drive mode end to end (buzzer ringing from the simulator), the outbox after a real Wi-Fi outage, and the daily log files.

## 17. Security

| Area | Measure |
|---|---|
| Writes, commands, simulator control | `X-API-Key` required (401 otherwise); the key lives in the git-ignored `server/.env` and in the device's flash |
| Input validation | device ID pattern, `seq ≥ 0`, ranges (CO 0–10 000, ADC 0–4095, humidity 0–100, temperature −40–125), level names, limits sanity, batch ≤ 500 |
| Database | parameterised SQL only |
| Wi-Fi credentials | never in the code; entered on the setup page, stored in flash |
| Simulator injection | needs the key, is marked `simulated` everywhere, and always times out on the device (≤ 5 min) |
| Repository | `.gitignore` excludes `.env`, the database and build output |

**Known limitations:** the public MQTT broker and plain HTTP are **not encrypted**, so anyone who knows the topic can read the readings. For real use: MQTTS (8883) / HTTPS, a private broker with a login, one key per device, and a login on the dashboard. Change the default API key and the hotspot password.

## 18. Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Upload: *"Failed to connect… No serial data received"* | Download mode: hold **BOOT**, tap **RST**, release **BOOT**. The COM port number may change. Use a data cable. |
| Serial shows only `ESP-ROM:esp32s3-…` | The monitor holds the S3 in reset through DTR/RTS. Use `tools\monitor.ps1` or press **RST**. |
| CO card says **MQ-7 NOT CONNECTED** | GPIO4 below 200 mV: check MQ-7 **VCC → 5V**, **GND**, **AO → GPIO4**. Try `test_sketches/mq7_test`. |
| **OVER RANGE** in clean air | AO above ~3.1 V: fit the divider, set `ADC_DIVIDER_RATIO 1.5`, recalibrate. |
| CO very high in clean air | R0 was calibrated in dirty air or on a bad signal. Take it outside and send `c`. |
| Buzzer silent | Run `test_sketches/buzzer_test`: a passive buzzer needs `BUZZER_PASSIVE 1`; a low-trigger module needs `BUZZER_ACTIVE_LOW 1`. Check GPIO15 and GND. |
| Buzzer always on | Low-trigger module: set `BUZZER_ACTIVE_LOW 1`. |
| Heat warning while cooking | Too close to the cooker: move it 1.5–3 m away, or raise the heat limit on the dashboard. |
| Temperature `--`, *"[DHT] no response"* | Check DHT22 VCC → 3V3, DATA → GPIO5, GND, the pull-up. |
| Hotspot `Safi-Air-XXXX` keeps coming back | Wrong password or a 5 GHz-only network; the ESP32 needs 2.4 GHz. |
| *"server discovery: no answer"* | Firewall blocks Python, or the device and laptop are on different networks / a guest network that isolates clients. Allow Python on private networks, or type the server URL on the setup page. |
| Dashboard empty / device "stale" | Device offline or a different `MQTT_TOPIC_BASE` on the two sides. `/api/health` shows MQTT counters. |
| Drive mode: "waiting for the device to pick up the values" | The device runs older firmware (upload this version), is offline, or MQTT is down and its next HTTP post hasn't happened yet (≤ 10 s). |
| Commands fail with 503 | The server isn't connected to the MQTT broker. Check the internet connection. |
| Works on the laptop but not on a phone | Use `http://<laptop-IP>:8000`, not `localhost`. |

## 19. Limitations and future work

- **Accuracy:** the MQ-7 is a low-cost sensor; without heater cycling and a reference instrument readings are **indicative, not certified**. It does not replace an EN 50291 / UL 2034 CO alarm. The MQ-7 also reacts slightly to hydrogen and some cooking fumes; the 3-reading confirmation reduces nuisance alarms.
- **No temperature/humidity compensation** of the MQ-7 yet.
- **Enclosure:** cardboard is a prototype; a vented plastic case is safer near cooking heat.
- **Security:** unencrypted MQTT/HTTP and one shared key (§17).
- **Hosting:** the server runs on a laptop. Next: a cloud VM with PostgreSQL and a private broker.
- **Notifications:** SMS / WhatsApp (e.g. Africa's Talking) when the device reports danger or goes offline.
- **Model:** with weeks of data, weekday and seasonal profiles, and earlier advice ("open the window before 18:00").

## 20. Assignment task map

| Task | Marks | Where |
|---|---|---|
| 1. Problem & sensor selection | 10 | §1, §5 |
| 2. Acquisition & aggregation | 15 | analog (MQ-7) + digital 1-wire (DHT22), trimmed mean, EMA, 10 s windows: `readAnalog()`, `sampleMq7()`, `sampleDht()` |
| 3. Microcontroller selection | 10 | §5 |
| 4. Edge preprocessing & local storage | 15 | §15, LittleFS daily logs + CRC outbox: `logToFlash()`, `outboxAdd()`, `drainOutbox()`; power measures |
| 5. Multi-protocol edge-to-cloud | 15 | **MQTT + HTTP**: `sendToServer()`, `httpPost()`, `mqttEnsure()`; UDP discovery |
| 6. Cloud storage & data management | 10 | SQLite schema, de-duplication, migrations, validation, API key: `server/app.py` |
| 7. Cloud processing, API, dashboard | 15 | `analytics.py`, 16 API routes, `dashboard.html`, `simulator.html` |
| 8. Integration, testing, evaluation | 10 | §16, Drive mode (simulator → server → device → buzzer → dashboard), §18 |

## 21. Team

| Name | Registration no. | Role |
|---|---|---|
| *(add)* | | Firmware & hardware |
| *(add)* | | Communication & server |
| *(add)* | | Dashboard & analytics |
| *(add)* | | 3D simulator |
| *(add)* | | Testing & documentation |

**Group number:** XX. Every member should be able to explain the whole system.

## 22. References

**Libraries and services:** Espressif Arduino-ESP32, tzapu WiFiManager, PubSubClient, ArduinoJson, Adafruit DHT sensor library, Flask, Eclipse Paho MQTT, Chart.js, Three.js, HiveMQ public broker.

- Hanwei Electronics, *MQ-7 Semiconductor Sensor for Carbon Monoxide*, datasheet.
- Aosong, *AM2302 / DHT22*, datasheet.
- Espressif Systems, *ESP32-S3 Technical Reference Manual* (ADC, power modes).
- OASIS, *MQTT Version 3.1.1*, 2014.
- World Health Organization, *WHO Guidelines for Indoor Air Quality: Selected Pollutants*, 2010.
- NIOSH, *Pocket Guide to Chemical Hazards: Carbon Monoxide* (35 ppm REL).

> ⚠️ **Disclaimer:** a student prototype for learning. It is **not** a certified life-safety device. Always use a certified CO alarm where people cook and sleep.
