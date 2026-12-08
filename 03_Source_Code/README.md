# CO / Smoke Detection System: Source Code

End-to-end IoT system: **MQ-7 (CO) + DHT22 → ESP32-S3 (edge processing, LittleFS buffer) → MQTT + HTTP → cloud API (FastAPI + SQLite) → processing → web dashboard**, with a **DFPlayer Mini** voice/siren alarm.

```
03_Source_Code/
├── Embedded_Firmware/SmokeDetector/   ESP32-S3 Arduino sketch (SmokeDetector.ino, config.h, types.h)
├── Cloud_Processing/                  processing.py (alerts, aggregates, TWA, trend, anomalies)
│                                      mqtt_ingest.py (MQTT subscriber), simulate_device.py (test device)
├── API/                               main.py (REST API), db.py (database schema + storage)
├── Dashboard/                         index.html, app.js, style.css (served by the API at "/")
├── requirements.txt
└── README.md
```

## 1. Architecture

```
 MQ-7 ──(analog, via divider)──┐
                               ├─► ESP32-S3 ─ loop() core 1: sample → trimmed mean → Rs/R0 → ppm → EMA
 DHT22 ──(1-wire digital)──────┘              → classify (hysteresis + heat-rise fusion) → DFPlayer / LED
                                              → every 10 s: aggregated record → FreeRTOS queue
                                            netTask() core 0:
                                              1. MQTT publish   (primary: live, low overhead)
                                              2. HTTP POST      (fallback: broker unreachable)
                                              3. LittleFS       (offline: CRC-checked ring buffer)
                                              → back online: batch upload /api/readings/batch
                         MQTT broker ◄──────────┘   │ HTTP
                              │                      ▼
             mqtt_ingest.py ──┴──► SQLite ◄── FastAPI (main.py) ──► Dashboard (Chart.js)
                                   processing.py: cloud alert rules, hourly stats, 8-h TWA, trend, anomalies
             Dashboard buttons ──► API ──► MQTT  <base>/<device>/cmd  ──► device (silence / test / calibrate)
```

**Why two protocols**
| | MQTT | HTTP REST |
|---|---|---|
| Role | live telemetry, alerts, commands to the device | fallback + bulk upload of buffered data |
| Overhead | 2-byte header, persistent connection | new TCP connection + headers per request |
| Direction | two-way (publish/subscribe) | request/response |
| Delivery check | broker-level | HTTP status code (2xx = stored) |

Records carry a `seq` number, and the database has `UNIQUE(device_id, seq)`. A record that arrives by both MQTT and HTTP is therefore stored only once.

## 2. Hardware and wiring (ESP32-S3 DevKit)

| Part | Pin | ESP32-S3 | Notes |
|---|---|---|---|
| MQ-7 module | VCC | 5V | heater needs 5 V (~150 mA) |
| | GND | GND | |
| | AO | **GPIO4** via divider | **AO goes up to 5 V. Use 10 kΩ from AO to GPIO4, then 20 kΩ from GPIO4 to GND** |
| | DO | not used | |
| DHT22 | VCC | 3V3 | |
| | DATA | **GPIO5** | 10 kΩ pull-up to 3V3 if it is a bare 4-pin sensor |
| | GND | GND | |
| DFPlayer Mini | VCC | 5V | |
| | GND | GND | both GND pins |
| | RX | **GPIO17** through **1 kΩ** | ESP32 TX → DFPlayer RX |
| | TX | **GPIO18** | |
| | BUSY | GPIO7 (optional) | set `PIN_DF_BUSY -1` if not wired |
| | SPK_1 / SPK_2 | small speaker (3 W, 4–8 Ω) | |
| BOOT button | | GPIO0 (on-board) | silence alarm / test sound |
| RGB LED | | on-board | blue blink = warming up, green = OK, amber = warning, red blink = danger |

### ⚠️ The DFPlayer needs its own storage for sound files
The DFPlayer Mini plays MP3 files from a **microSD card in its own slot** (or a **USB flash drive** wired to its USB+/USB− pins). The ESP32 cannot send audio to it. Without one of these the module stays silent. The system still works without sound: LED, serial and cloud alerts all run, and the boot log prints `DFPlayer NOT found`.
- **microSD (simplest):** any card of 32 GB or less, formatted FAT32.
- **USB flash drive:** wire DFPlayer pin USB− to D−, USB+ to D+, plus 5 V and GND to the drive. Then set `DF_SOURCE_USB 1` in `config.h`.

Copy these files into a folder named `mp3` on the card or drive:
```
mp3/0001.mp3   "Carbon monoxide detector ready"
mp3/0002.mp3   "Warning. Carbon monoxide detected. Open windows."
mp3/0003.mp3   "Danger! High carbon monoxide. Leave the room now." (or a siren)
mp3/0004.mp3   "Air quality is back to normal."
```
You can make the voice clips with any free text-to-speech website and save them as MP3.

## 3. Firmware

1. Arduino IDE 2.x, with **esp32 by Espressif** board package **3.x** installed.
2. Libraries (Library Manager): **PubSubClient** (Nick O'Leary), **ArduinoJson** 7.x, **DFRobotDFPlayerMini**, **DHT sensor library** (Adafruit) + **Adafruit Unified Sensor**.
   *If you also have `DHT_kxn` installed, the IDE may pick it. It has the same API, but remove it if you see DHT errors.*
3. Board: **ESP32S3 Dev Module**. Set *USB CDC On Boot: Enabled* and *Partition Scheme: Huge APP (3MB No OTA/1MB SPIFFS)*. The firmware with WiFiManager is 1.22 MB, too big for the default layout, and LittleFS uses the 1 MB SPIFFS area.
   Also install the **WiFiManager** library (tzapu, 2.0.x).
4. Edit `config.h` if needed: default `API_BASE_URL` (your laptop's IP, from `ipconfig`), `API_KEY`, and `MQTT_TOPIC_BASE` (replace `groupXX` with your group number). These defaults can also be changed later on the setup page.
5. Upload, then open a serial monitor at 115200 baud. Or run `upload.ps1`, which uploads and then starts `monitor.ps1`. `monitor.ps1` doesn't reset the board and reconnects automatically.

**Wi-Fi setup (hotspot method, no Wi-Fi details in the code):**
1. On first boot, or when the saved network can't be reached, the board opens the hotspot **CO-Detector-XXXX** (password `cic3350setup`). The LED turns purple.
2. Join it from a phone. The setup page opens, or browse to **192.168.4.1**.
3. Tap *Configure WiFi*, pick your network, enter its password, check the server URL, and tap *Save*.
4. The board saves everything in flash and connects. To open the hotspot again, hold **BOOT for 3 s** or send `w` on serial. Send `r` to forget the saved network.

**Calibration:** the first boot auto-calibrates R0 after a 60 s warm-up and **assumes clean air**, so power it up outdoors or near an open window. Send `c` in Serial Monitor (or press *Recalibrate* on the dashboard) to redo it. A new MQ-7 should run for 24–48 h before its readings are stable.

**Serial commands:** `s` status · `c` calibrate · `t` test sound · `m` mute · `x` clear flash buffer · `w` Wi-Fi setup hotspot · `r` forget Wi-Fi

**ADC and sensor checks:** the ESP32-S3 ADC is 12-bit (raw 0–4095, not 0–1023 like an Arduino Uno). The firmware reads it with `analogReadMilliVolts()`, which applies the chip's factory calibration and gives millivolts at GPIO4 (0 to about 3100 mV). The `s` status line shows all three: raw count, GPIO4 mV, and AO mV after `ADC_DIVIDER_RATIO`. Set that ratio to match your wiring: 1.5 for 10k/20k, 2.0 for 10k/10k, 1.0 for a direct connection.
- If GPIO4 is below 200 mV the sensor is reported as `no_signal` (a floating, unplugged pin reads about 60–100 mV) and the CO alarm pauses (an unplugged sensor never gives a false alarm). Above 3050 mV it is `adc_saturated`: on a calibrated sensor this means gas above the measurable range, so it is treated as **danger** (fail-safe).
- Calibration (`c`) is refused if the signal is missing, saturated or unstable, so noise on an unplugged pin can't become the clean-air baseline.
- A level only goes up after 3 readings in a row (6 s) agree, which rejects single spikes.

**Testing the alarm safely:** never generate CO indoors (no burning, no car exhaust). To check the threshold logic, temporarily lower `CO_WARN_PPM` / `CO_DANGER_PPM` in `config.h` (e.g. to 5 / 10 ppm) so normal sensor drift or breathing on it triggers the levels. For the demo, use the *Test sound* button and `simulate_device.py`.

## 4. Cloud (API + MQTT ingest + processing + dashboard)

```powershell
cd "03_Source_Code"
pip install -r requirements.txt
copy .env.example .env      # first time only, then put the API key in .env
python -m uvicorn main:app --app-dir API --host 0.0.0.0 --port 8000
```

**Settings and the API key:** the server reads `API_KEY`, the MQTT settings and `DB_PATH` from `03_Source_Code/.env` (template: [`.env.example`](.env.example)). `.env` is git-ignored because the repository is public: get the real API key from a teammate privately, never commit it. The board must use the same key: hold BOOT for 3 s, join the `CO-Detector-XXXX` hotspot and enter it in the *API key* field. A variable set in the shell (`$env:API_KEY = "..."`) overrides the file. If no key is set, the public default `change-me-device-key` is used.
- Dashboard: `http://localhost:8000/`. API docs (Swagger): `http://localhost:8000/docs`
- Windows Firewall must allow Python on port 8000 so the ESP32 can reach it. Put the laptop and ESP32 on the same Wi-Fi or phone hotspot.
- Optional settings: `DB_PATH`, `MQTT_HOST`, `MQTT_PORT`, `MQTT_USER`, `MQTT_PASS`, `MQTT_ENABLED=0` (HTTP only).

**Test without hardware:**
```powershell
python Cloud_Processing/simulate_device.py --mode http --fast --minutes 30
python Cloud_Processing/simulate_device.py --mode mixed --minutes 5     # MQTT + HTTP + offline batch, real time
python Cloud_Processing/generate_history.py --days 7                    # a week of daily cooking/jiko pattern for the peak model
```

### Time-of-day peak model (`Cloud_Processing/peak_model.py`)
This model answers *"at what time of day is CO usually highest, and how often?"* It is shown in the dashboard panel *When is CO highest?* and served at `GET /api/patterns`.
1. **Clean:** only valid readings are used (sensor ready, no sensor fault).
2. **Adaptive "high" threshold:** `max(90th percentile, median + 3·MAD, median + 2 ppm)`, meaning clearly above this room's own background. Readings of 35 ppm or more also count as *alarm* level.
3. **Times high:** for each hour 0–23 (local time, UTC+3), the number of **days** on which CO was high during that hour. One cooking session counts as one time, not hundreds of readings. Episodes (consecutive high readings) are also counted by start hour and weekday.
4. **Ranking:** hours are ranked by times high, then by average CO. The busiest 3-hour window (including windows that cross midnight) is found the same way.
5. **Forecast:** expected CO and the chance of a high period for each of the next 24 hours, using the hourly profile smoothed with its neighbouring hours. It names the next expected peak.

Example result on a simulated week: *"CO is most often high between 18:00 and 21:00: high on 7 of 7 days, reaching alarm level on 3 of them … Most frequent single hour: 19:00 … Next expected peak: around 19:00 (89% chance)."* With less than 2 days of data the result is marked low confidence.

### API
| Method | Endpoint | Purpose |
|---|---|---|
| POST | `/api/readings` 🔑 | one reading (HTTP path) |
| POST | `/api/readings/batch` 🔑 | buffered readings from LittleFS |
| GET | `/api/readings?device_id=&hours=` | history |
| GET | `/api/readings/latest?device_id=` | latest reading |
| GET | `/api/stats?device_id=&hours=` | analytics: avg/max, 8-h TWA, trend, anomalies, time per level, delivery path stats |
| GET | `/api/hourly?device_id=` | hourly aggregates |
| GET | `/api/patterns?device_id=&days=7[&high_ppm=]` | time-of-day peak model: peak window, top hours, times high, 24 h forecast |
| GET | `/api/alerts` · POST `/api/alerts/{id}/ack` 🔑 | alert log / acknowledge |
| POST | `/api/devices/{id}/command` 🔑 | `silence`, `test`, `calibrate`, `clear_queue` sent over MQTT |
| GET | `/api/devices`, `/api/health`, `/api/export.csv` | device status, server health, CSV export |

🔑 = needs header `X-API-Key`.

## 5. Design points for the report and panel

- **Edge preprocessing:** 16-sample trimmed mean (spike rejection), Rs/R0 → ppm with the datasheet log-log curve, EMA smoothing, threshold hysteresis, DHT22 range validation, heat-rise fusion (≥ 8 °C in 2 min or ≥ 50 °C raises a warning), 10 s aggregation (avg/min/max). Aggregating means about 5× fewer messages than sending raw 2 s samples.
- **Local storage and recovery (no SD card):** LittleFS on the ESP32's internal flash. Wear-levelled and survives power loss. Two 384 KB files rotate as a ring buffer, giving about 3,000 records (about 8 h offline). Each line is `crc32 json`, and corrupt lines are skipped on upload. The upload position is saved in NVS, so an interrupted upload resumes where it stopped. Sequence numbers are reserved in NVS blocks of 50 to limit flash wear.
- **Power:** CPU at 80 MHz (the lowest that still runs Wi-Fi), Wi-Fi modem sleep, event-driven alerts plus 10 s reports instead of continuous streaming, idle delay in the loop. Deep sleep is *deliberately not used*: a life-safety detector must sample continuously, and the MQ-7 heater needs constant power anyway. It draws about 150 mA. Optional heater cycling (`PIN_MQ7_HEATER`, 5 V / 1.4 V per the datasheet) needs a MOSFET.
- **Reliability:** the alarm runs on its own core and never waits for the network. Wi-Fi auto-reconnects, MQTT reconnects every 5 s with a last-will "offline" message, there is an HTTP fallback, and duplicates are dropped by `(device_id, seq)`.
- **Security:** API key on every write and command, input validation (Pydantic ranges and patterns), parameterised SQL. *Limitations to mention:* the public MQTT broker and HTTP are unencrypted. For production, use TLS (MQTT 8883 / HTTPS) and a private broker with user/password.
- **Resource use:** firmware is about 1.22 MB (38% of the 3 MB app partition), and globals use 47 KB of RAM (14%). Free heap, flash use and RSSI are sent with every record and shown on the dashboard.
