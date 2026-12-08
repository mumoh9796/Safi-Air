# Safi-Air: IoT Carbon Monoxide & Smoke Detection System

An end-to-end embedded IoT system that measures **carbon monoxide (CO)**, **temperature** and **humidity**, gives a **voice alarm** when the air becomes unsafe, and sends every measurement to a **cloud API and live web dashboard**. The dashboard includes analytics that show **at what time of day CO is usually highest**.

> **Course:** CIC 3350 Embedded Systems, Group Assignment (BCS/BIT 4.1)
> **Institution:** Meru University of Science and Technology, School of Computing and Informatics
> **Title:** Design and Implementation of an End-to-End IoT-Based Environmental Monitoring System

---

## Contents

1. [The problem](#1-the-problem)
2. [What the system does](#2-what-the-system-does)
3. [System architecture](#3-system-architecture)
4. [Repository structure](#4-repository-structure)
5. [Hardware](#5-hardware)
6. [Wiring](#6-wiring)
7. [Firmware: build and upload](#7-firmware-build-and-upload)
8. [Wi-Fi setup (hotspot method)](#8-wi-fi-setup-hotspot-method)
9. [Calibrating the MQ-7](#9-calibrating-the-mq-7)
10. [Using the device](#10-using-the-device)
11. [Cloud server: install and run](#11-cloud-server-install-and-run)
12. [Dashboard](#12-dashboard)
13. [REST API reference](#13-rest-api-reference)
14. [Data model](#14-data-model)
15. [How the firmware works](#15-how-the-firmware-works)
16. [Communication: MQTT + HTTP](#16-communication-mqtt--http)
17. [Local storage without an SD card](#17-local-storage-without-an-sd-card)
18. [Cloud processing and analytics](#18-cloud-processing-and-analytics)
19. [Time-of-day peak model](#19-time-of-day-peak-model)
20. [Power management and resource use](#20-power-management-and-resource-use)
21. [Reliability and safety design](#21-reliability-and-safety-design)
22. [Security](#22-security)
23. [Testing without hardware](#23-testing-without-hardware)
24. [Configuration reference](#24-configuration-reference)
25. [Troubleshooting](#25-troubleshooting)
26. [Limitations and future work](#26-limitations-and-future-work)
27. [Assignment task map](#27-assignment-task-map)
28. [Team](#28-team)
29. [Acknowledgements and references](#29-acknowledgements-and-references)

---

## 1. The problem

Carbon monoxide is a colourless, odourless gas produced when charcoal, firewood, paraffin, LPG or petrol burns without enough oxygen. In many Kenyan homes, food kiosks and small businesses, **charcoal jikos and generators are used indoors or in poorly ventilated rooms**, especially in the evening and during cold weather. Every year this causes CO poisoning, which often happens at night while people are asleep. Early signs (headache, dizziness, nausea) are easy to miss.

Cheap smoke alarms don't detect CO, and imported CO alarms only beep locally. Nobody is told if the occupants are asleep or away, and no data is kept to show *when* the danger usually happens.

**Safi-Air** tackles this by:
- measuring CO continuously and **sounding a clear voice alarm** at dangerous levels;
- **sending alerts and data to the cloud**, so someone outside the room can see them;
- **learning when CO peaks** (for example, "every evening 18:00–21:00 when the jiko is lit") so the household can change its habits, such as ventilating or moving the jiko outside at those times.

## 2. What the system does

| Feature | Details |
|---|---|
| CO measurement | MQ-7 sensor, edge processing to ppm, 2 s sampling |
| Temperature & humidity | DHT22, heat index, fast heat-rise detection (possible fire) |
| Local alarm | DFPlayer Mini voice/siren, on-board RGB LED, BOOT button to silence or test |
| Alert levels | **normal** < 35 ppm ≤ **warning** < 100 ppm ≤ **danger**, with hysteresis and spike rejection |
| Two cloud protocols | **MQTT** (live telemetry, alerts, commands) + **HTTP REST** (fallback and bulk upload) |
| Offline storage | LittleFS on the ESP32's own flash (no SD card), about 3,000 records with CRC check |
| Wi-Fi setup | Hotspot captive portal, so no Wi-Fi password is stored in the code |
| Cloud | FastAPI + SQLite, de-duplication, server-side alert rules, hourly aggregates |
| Analytics | 8-hour TWA exposure, trend, anomalies, time in each level, **time-of-day peak model + 24 h forecast** |
| Dashboard | Live tiles, CO/temperature/humidity charts, peak-time chart, alert log, CSV export, remote commands |
| Fault handling | Detects an unplugged MQ-7, ADC over-range (fail-safe to danger) and DHT22 failure |

## 3. System architecture

```mermaid
flowchart LR
  subgraph Sensors
    MQ7["MQ-7 CO sensor<br/>(analog AO)"]
    DHT["DHT22<br/>(1-wire digital)"]
  end
  subgraph Device["ESP32-S3 (edge)"]
    direction TB
    CORE1["Core 1: sensor loop<br/>trimmed mean → Rs/R0 → ppm → EMA<br/>classify + hysteresis + heat fusion"]
    ALARM["DFPlayer voice alarm<br/>RGB LED · BOOT button"]
    Q[["FreeRTOS queue"]]
    CORE0["Core 0: network task"]
    FS[("LittleFS ring buffer<br/>CRC-checked")]
    CORE1 --> ALARM
    CORE1 --> Q --> CORE0
    CORE0 <--> FS
  end
  MQ7 --> CORE1
  DHT --> CORE1
  CORE0 -- "MQTT publish (primary)" --> BROKER["MQTT broker<br/>broker.hivemq.com"]
  CORE0 -- "HTTP POST (fallback + batch)" --> API
  BROKER --> INGEST["mqtt_ingest.py"]
  INGEST --> DB[("SQLite")]
  API["FastAPI REST API<br/>main.py"] --> DB
  DB --> PROC["processing.py<br/>peak_model.py"]
  PROC --> API
  API --> DASH["Web dashboard<br/>Chart.js"]
  DASH -- "commands" --> API -- "MQTT cmd topic" --> BROKER -- "silence / test / calibrate" --> CORE0
```

**Data path for one reading:**

```mermaid
sequenceDiagram
  participant S as MQ-7 / DHT22
  participant L as Sensor loop (core 1)
  participant N as Network task (core 0)
  participant F as LittleFS
  participant B as MQTT broker
  participant A as API + DB
  participant D as Dashboard
  S->>L: sample every 2 s
  L->>L: filter, convert to ppm, classify
  L-->>L: sound alarm if level rises (never waits for network)
  L->>N: every 10 s: aggregated record (avg/min/max)
  alt MQTT connected
    N->>B: publish telemetry (+ alert topic on level change)
    B->>A: mqtt_ingest stores + processes
  else broker down, Wi-Fi up
    N->>A: HTTP POST /api/readings
  else offline
    N->>F: append "crc32 json" line
  end
  N->>A: when back online: POST /api/readings/batch (oldest first)
  D->>A: poll every 5 s / 15 s / 60 s
```

## 4. Repository structure

```
Safi-Air/
├── README.md                          ← this file
├── .gitignore
└── 03_Source_Code/
    ├── README.md                      ← short configuration / deployment / run guide
    ├── requirements.txt               ← Python packages for the cloud side
    ├── Embedded_Firmware/
    │   ├── SmokeDetector/
    │   │   ├── SmokeDetector.ino      ← main firmware (Arduino, ESP32-S3)
    │   │   ├── config.h               ← all settings: pins, thresholds, timing, cloud
    │   │   └── types.h                ← shared Record / Level types
    │   ├── upload.ps1                 ← compile + upload + open the serial monitor (Windows)
    │   └── monitor.ps1                ← serial monitor that doesn't reset the board, auto-reconnects
    ├── API/
    │   ├── main.py                    ← FastAPI app: REST endpoints + serves the dashboard
    │   └── db.py                      ← SQLite schema, migrations, insert logic
    ├── Cloud_Processing/
    │   ├── processing.py              ← per-reading rules, hourly aggregates, statistics
    │   ├── peak_model.py              ← time-of-day CO peak model + 24 h forecast
    │   ├── mqtt_ingest.py             ← MQTT subscriber (runs inside the API process)
    │   ├── simulate_device.py         ← fake ESP32 for testing (MQTT / HTTP / offline batch)
    │   └── generate_history.py        ← a week of realistic data for the peak model
    └── Dashboard/
        ├── index.html
        ├── app.js
        └── style.css
```

The assignment's submission folder also has `01_Technical_Report`, `02_PowerPoint_Presentation`, `04_System_Design` and `05_Demonstration_Evidence`. Those are prepared separately and are not part of this code repository.

## 5. Hardware

| # | Component | Purpose | Notes |
|---|---|---|---|
| 1 | **ESP32-S3 DevKit** (USB, 8 MB PSRAM version used) | Microcontroller, Wi-Fi | Dual core 240 MHz, 12-bit ADC, native USB |
| 2 | **MQ-7 module** (blue board, AO/DO) | Carbon monoxide | Heater needs 5 V, about 150 mA |
| 3 | **DHT22 / AM2302** | Temperature, humidity | 3.3 V, read at most every 2 s |
| 4 | **DFPlayer Mini** + speaker (3 W, 4–8 Ω) | Voice / siren alarm | Needs a **microSD card** (or USB flash drive) with the MP3 files |
| 5 | Resistors: 10 kΩ + 20 kΩ (or 2 × 10 kΩ), 1 kΩ | MQ-7 voltage divider, DFPlayer RX | **Strongly recommended**, see the wiring section |
| 6 | Breadboard, jumper wires, USB-C data cable | | Charge-only cables won't upload |
| 7 | Laptop on the same Wi-Fi | Runs the cloud server and dashboard | Any OS with Python 3.10+ |

**Why these parts (summary of the selection reasoning):**
- **ESP32-S3** rather than Arduino Uno, ESP8266 or STM32: built-in Wi-Fi, two cores (so the alarm and the network run separately), a 12-bit ADC, 8 MB of flash for LittleFS, and a native USB port. The Uno has no Wi-Fi and only 2 KB of RAM. The ESP8266 has one ADC pin limited to 1 V and a single core.
- **MQ-7** is designed specifically for CO. The MQ-2 and MQ-135 react to many gases and can't tell CO apart from smoke or alcohol.
- **DHT22** rather than DHT11: ±0.5 °C and ±2–5 %RH accuracy, and a −40 to 80 °C range. Temperature is used for heat-rise (fire) detection and as context for the CO readings.
- **DFPlayer Mini** plays a spoken message ("Danger, leave the room now"), which is clearer than a beep, especially for children and older people.

## 6. Wiring

**Connect all GNDs together.** Pin numbers are set in [`config.h`](03_Source_Code/Embedded_Firmware/SmokeDetector/config.h).

### MQ-7

| MQ-7 pin | ESP32-S3 | Notes |
|---|---|---|
| VCC | **5V** | heater |
| GND | **GND** | |
| AO | **GPIO4** (ADC1_CH3) through a divider | see below |
| DO | not used | |

> ⚠️ **Use a voltage divider.** The MQ-7 module runs on 5 V, so AO can rise towards 5 V as CO increases. ESP32-S3 pins are rated for **3.6 V at most**. In clean air the prototype's AO was already about 2.6 V.
>
> ```
> MQ-7 AO ──[10 kΩ]──┬── GPIO4
>                 [20 kΩ]      (or 2 × 10 kΩ in series)
>                    │
>                   GND
> ```
> Then set `ADC_DIVIDER_RATIO` to `1.5f` (10k/20k) or `2.0f` (10k/10k) and **recalibrate** (`c`).
> The current prototype is wired **straight** (ratio `1.0f`). That works for the demo, but the pin is at risk at high CO, and the measuring range before the ADC maxes out is small.

### DHT22

| DHT22 pin | ESP32-S3 | Notes |
|---|---|---|
| VCC (+) | **3V3** | |
| DATA | **GPIO5** | 10 kΩ pull-up to 3V3 if it's a bare 4-pin sensor (modules already have one) |
| GND (−) | **GND** | pin 3 of a bare sensor is not connected |

### DFPlayer Mini

| DFPlayer pin | ESP32-S3 | Notes |
|---|---|---|
| VCC | **5V** | |
| GND | **GND** | |
| RX | **GPIO17** through **1 kΩ** | ESP32 TX → DFPlayer RX |
| TX | **GPIO18** | DFPlayer TX → ESP32 RX |
| BUSY | **GPIO7** (optional) | set `PIN_DF_BUSY -1` if not wired |
| SPK_1 / SPK_2 | speaker | 3 W max |

```
        ┌───────────┐
  VCC  1│           │16 BUSY
   RX  2│  DFPlayer │15 USB-
   TX  3│   Mini    │14 USB+
DAC_R  4│           │13 ADKEY2
DAC_L  5│  [SD slot]│12 ADKEY1
SPK_1  6│           │11 IO2
  GND  7│           │10 GND
SPK_2  8│           │ 9 IO1
        └───────────┘
```

**Sound files.** Use a FAT32 microSD card of 32 GB or less, with a folder named `mp3`:

| File           | Played when    | Suggested message                                                |
| -------------- | -------------- | ---------------------------------------------------------------- |
| `mp3/0001.mp3` | boot           | "Carbon monoxide detector ready."                                |
| `mp3/0002.mp3` | warning        | "Warning. Carbon monoxide detected. Open the windows."           |
| `mp3/0003.mp3` | danger / test  | "Danger! High carbon monoxide. Leave the room now." (or a siren) |
| `mp3/0004.mp3` | back to normal | "Air quality is back to normal."                                 |

A free text-to-speech website can generate these. Without a card the DFPlayer stays silent, but the LED, serial and cloud alerts still work. To use a USB flash drive instead, wire it to USB+/USB− and set `DF_SOURCE_USB 1`.

### On-board controls

| Control | Action |
|---|---|
| **BOOT** short press | silence alarm for 2 min (when alarming) / play test sound (when normal) |
| **BOOT** hold 3 s | open the Wi-Fi setup hotspot |
| **RGB LED** | 🟣 setup hotspot · 🔵 blinking = MQ-7 warming up · 🟢 OK · 🟠 warning · 🔴 blinking = danger |

## 7. Firmware: build and upload

### Option A: Arduino IDE 2.x

1. **Board package:** *Boards Manager →* **esp32 by Espressif Systems**, version **3.x** (tested with 3.3.7).
2. **Libraries** (*Library Manager*):

   | Library | Author | Tested version |
   |---|---|---|
   | PubSubClient | Nick O'Leary | 2.8 |
   | ArduinoJson | Benoit Blanchon | 7.4.3 |
   | DFRobotDFPlayerMini | DFRobot | 1.0.6 |
   | DHT sensor library | Adafruit | 1.4.7 |
   | Adafruit Unified Sensor | Adafruit | 1.1.15 |
   | WiFiManager | tzapu | 2.0.17 |

   *If `DHT_kxn` is also installed, the IDE may pick it instead. Remove it if you see DHT errors.*
3. Open `03_Source_Code/Embedded_Firmware/SmokeDetector/SmokeDetector.ino`.
4. **Tools menu:**
   - Board: **ESP32S3 Dev Module**
   - USB CDC On Boot: **Enabled**
   - Partition Scheme: **Huge APP (3MB No OTA/1MB SPIFFS)**. The firmware is about 1.22 MB, which is too big for the default layout, and LittleFS uses the 1 MB SPIFFS area.
   - Port: the board's COM port
5. Check `config.h`: `API_BASE_URL` (your laptop's IP), `API_KEY`, `MQTT_TOPIC_BASE` (replace `groupXX`), and `ADC_DIVIDER_RATIO`.
6. **Upload**, then open the Serial Monitor at **115200** baud.

### Option B: script (Windows, uses the arduino-cli bundled with Arduino IDE 2)

```powershell
cd 03_Source_Code\Embedded_Firmware
powershell -ExecutionPolicy Bypass -File .\upload.ps1 -Port COM17 -Compile
```
The script compiles, uploads with a progress readout, and then opens `monitor.ps1`. If you leave out `-Port`, it waits for you to put the board into download mode (hold **BOOT**, tap **RST**, release **BOOT**) and finds the port automatically.

> **First upload to a new board** usually needs the BOOT/RST sequence above. After that, uploads reset the board automatically.

## 8. Wi-Fi setup (hotspot method)

There is **no Wi-Fi name or password in the code**. The board uses [WiFiManager](https://github.com/tzapu/WiFiManager):

1. On first boot, or when the saved network can't be reached for 15 s, the board opens its own Wi-Fi hotspot **`CO-Detector-XXXX`**, with password **`cic3350setup`**. The LED turns purple.
2. Join that hotspot from a phone. A setup page opens; if it doesn't, browse to **http://192.168.4.1**.
3. Tap **Configure WiFi**, choose your network (2.4 GHz), and enter its password. Optionally change:
   - **Server URL**, e.g. `http://192.168.100.4:8000` (useful when the laptop's IP changes at a new venue)
   - **API key**
   - **MQTT topic base**
4. Tap **Save**. The settings are stored in flash and survive reboots. The hotspot closes and the board connects.

To change the network later, hold **BOOT for 3 s** or send `w` on serial. Send `r` to forget the saved network. The CO alarm keeps working while the portal is open, because the portal runs on the network core.

## 9. Calibrating the MQ-7

The MQ-7 measures CO through the ratio **Rs/R0**: the sensor's resistance now, divided by its resistance in clean air. R0 is measured once, in clean air, and saved in flash (NVS).

- **First boot:** after the 60 s warm-up the board calibrates automatically. **Make sure the sensor is in clean air** (outdoors or next to an open window).
- **Manual:** send `c` on serial, or press **Recalibrate** on the dashboard.
- **A new MQ-7** should be powered for 24–48 h ("burn-in") before its readings are stable.
- **Calibration is refused** (the old value is kept) if the signal is missing (< 200 mV), maxed out (> 3050 mV) or unstable (> 150 mV variation). This stops electrical noise from an unplugged pin becoming the baseline.
- After changing the divider ratio, recalibrate. You can force a fresh calibration on the next boot by changing `R0_NVS_KEY`.

A good clean-air calibration gives **Rs/R0 ≈ 27.5**, which is the datasheet's clean-air value, and a reading below 1 ppm.

## 10. Using the device

### Serial commands (115200 baud)

| Key | Action |
|---|---|
| `s` | full status: CO, raw ADC, voltages, Rs/R0, DHT22, level, Wi-Fi, cloud, counters, memory |
| `c` | calibrate R0 (clean air) |
| `t` | play the test sound |
| `m` | mute the alarm for 2 min |
| `x` | clear the offline flash buffer |
| `w` | open the Wi-Fi setup hotspot |
| `r` | forget the saved Wi-Fi network |

Example `s` output (values illustrative):
```
CO  : 0.6 ppm (unfiltered 0.6) ready=1 fault=ok
ADC : raw 3103/4095 | GPIO4 2583 mV | AO 2583 mV (x1.00 divider) | Rs/R0 27.673 | R0 0.34 kOhm
DHT : 30.6 C  62.7 %RH  HI 34.6  ok=1 heatAlert=0
LVL : normal  muted=0  DFPlayer=1
WIFI: connected  SSID=<your network>  IP=192.168.100.26  setup hotspot=off
CLD : server=http://192.168.100.4:8000  topic=meru/cic3350/groupXX/esp32s3-co-01
NET : WiFi=1 RSSI=-38 MQTT=1  sent mqtt=120 http=0 buffered=9 drained=9
MEM : heap 238200 / min 237864 bytes, flash queue 0 bytes, FS 8192/917504, corrupt=0 dropped=0
```

### Alert levels

```mermaid
stateDiagram-v2
  [*] --> Normal
  Normal --> Warning: CO ≥ 35 ppm x3, or heat rise ≥ 8 °C in 2 min, or ≥ 50 °C
  Warning --> Danger: CO ≥ 100 ppm x3, or ADC over-range (fail-safe)
  Normal --> Danger: CO ≥ 100 ppm x3
  Danger --> Warning: CO < 95 ppm
  Warning --> Normal: CO < 30 ppm and no heat alert
  Danger --> Normal: CO < 30 ppm
```

| Level | Sound | Repeat | Why this threshold |
|---|---|---|---|
| normal | "air is back to normal" when returning | – | – |
| warning | warning message | every 20 s | 35 ppm ≈ NIOSH recommended 8-hour exposure limit |
| danger | danger message / siren | every 6 s | 100 ppm: symptoms within 1–2 hours |

Muting lasts 2 minutes. **Going up to danger always un-mutes.**

> **Testing safely:** never produce CO indoors (no burning, no exhaust). To test the logic, temporarily lower `CO_WARN_PPM` / `CO_DANGER_PPM` (e.g. 5 / 10). For the demo, use **Test sound** and the simulators (section 23).

## 11. Cloud server: install and run

Requirements: **Python 3.10+**.

```powershell
cd 03_Source_Code
pip install -r requirements.txt
copy .env.example .env      # first time only, then put the API key in .env
python -m uvicorn main:app --app-dir API --host 0.0.0.0 --port 8000
```

**Settings and the API key:** the server reads `API_KEY`, the MQTT settings and `DB_PATH` from `03_Source_Code/.env` (template: [`.env.example`](03_Source_Code/.env.example)). `.env` is git-ignored because the repository is public: get the real API key from a teammate privately, never commit it. The board must use the same key: hold BOOT for 3 s, join the `CO-Detector-XXXX` hotspot and enter it in the *API key* field. A variable set in the shell (`$env:API_KEY = "..."`) overrides the file. If no key is set, the public default `change-me-device-key` is used.
(On Linux or macOS use `export API_KEY=...`.)

- **Dashboard:** http://localhost:8000. From a phone on the same Wi-Fi: `http://<laptop-IP>:8000`
- **Interactive API docs (Swagger):** http://localhost:8000/docs
- **Find the laptop IP:** `ipconfig` (Windows) / `ip a` (Linux). Put it in the firmware's server URL.
- **Firewall:** allow Python on port 8000 (Windows asks the first time). If it's blocked, MQTT still works and only the HTTP fallback is affected.
- **Database:** `03_Source_Code/data/co_monitor.db`, created automatically. Columns added in later versions are migrated automatically.

### Environment variables

| Variable | Default | Meaning |
|---|---|---|
| `API_KEY` | `change-me-device-key` | required in `X-API-Key` for writes and commands |
| `DB_PATH` | `03_Source_Code/data/co_monitor.db` | SQLite file |
| `MQTT_ENABLED` | `1` | `0` = HTTP only |
| `MQTT_HOST` / `MQTT_PORT` | `broker.hivemq.com` / `1883` | broker |
| `MQTT_USER` / `MQTT_PASS` | empty | broker credentials |
| `MQTT_TOPIC_BASE` | `meru/cic3350/groupXX` | must match the device |
| `TZ_OFFSET_HOURS` | `3` | local time for the peak model (Kenya = UTC+3) |

## 12. Dashboard

Served by the API at `/`, it refreshes automatically: latest values every 5 s, charts every 15 s, peak model every 60 s.

| Section | Shows |
|---|---|
| Header | device selector, time range (1 h / 6 h / 24 h / 7 days), CSV export |
| Banner | red **DANGER** / amber **WARNING** message with advice |
| Tiles | CO (with level or **"MQ-7 NOT CONNECTED"**), temperature + heat index, humidity, device online/stale/offline, last data age, delivery path, Wi-Fi signal |
| CO chart | CO with the 35 and 100 ppm threshold lines |
| Environment chart | temperature and humidity |
| **When is CO highest?** | peak-model summary, chart of times high per hour (peak window in red) with average CO, top hours table, next-24 h forecast |
| Cloud analytics | averages, max, 8-h TWA, trend, anomalies, time in warning/danger |
| Delivery & device health | % via MQTT / HTTP / flash buffer, gaps, DHT22 failure rate, RSSI, free heap; buttons **Silence alarm**, **Test sound**, **Recalibrate** (sent over MQTT, ask for the API key) |
| Alert log | every level change (device and cloud rules), with **Ack** button |

It works in light and dark mode and on phone screens.

## 13. REST API reference

Base URL `http://<server>:8000`. 🔑 = needs header `X-API-Key: <API_KEY>`. All responses are JSON unless noted.

| Method | Path | Purpose |
|---|---|---|
| POST 🔑 | `/api/readings` | store one reading (device HTTP path) |
| POST 🔑 | `/api/readings/batch` | store up to 500 buffered readings `{device_id, readings:[…]}` |
| GET | `/api/readings?device_id=&hours=24&limit=5000` | history (oldest first) |
| GET | `/api/readings/latest?device_id=` | most recent reading |
| GET | `/api/hourly?device_id=&hours=48` | hourly aggregates |
| GET | `/api/stats?device_id=&hours=24` | analytics (section 18) |
| GET | `/api/patterns?device_id=&days=7[&high_ppm=]` | time-of-day peak model (section 19) |
| GET | `/api/alerts?device_id=&limit=50` | alert log |
| POST 🔑 | `/api/alerts/{id}/ack` | acknowledge an alert |
| POST 🔑 | `/api/devices/{id}/command` | `{"command": "silence" \| "test" \| "calibrate" \| "clear_queue"}`, sent over MQTT |
| GET | `/api/devices` | devices with status online / stale / offline |
| GET | `/api/health` | server status and MQTT ingest counters |
| GET | `/api/export.csv?device_id=&hours=24` | CSV download |

**Example reading (device → cloud):**
```json
{
  "device_id": "esp32s3-co-01", "seq": 2761, "ts": 1796563439, "uptime_s": 312,
  "co_ppm": 0.64, "co_ppm_min": 0.61, "co_ppm_max": 0.66, "co_mv": 2583, "rs_r0": 27.673,
  "co_adc": 3103, "sensor_fault": "ok",
  "temp_c": 30.6, "humidity": 62.7, "heat_index": 34.6,
  "level": "normal", "heat_alert": false, "dht_ok": true, "mq7_ready": true,
  "rssi": -38, "heap_free": 238200, "fs_used": 8192, "via": "mqtt"
}
```
On a level change the record also carries `"event": "level_change", "prev_level": "normal"` and is published on the `alert` topic as well.

**Examples:**
```powershell
curl "http://localhost:8000/api/patterns?device_id=esp32s3-co-01&days=7"
curl -X POST http://localhost:8000/api/devices/esp32s3-co-01/command -H "X-API-Key: change-me-device-key" -H "Content-Type: application/json" -d '{\"command\":\"test\"}'
```

### MQTT topics

| Topic | Direction | Payload |
|---|---|---|
| `<base>/<device>/telemetry` | device → cloud | reading JSON every 10 s |
| `<base>/<device>/alert` | device → cloud | reading JSON on level change |
| `<base>/<device>/status` | device → cloud | `online` (retained) / `offline` (last will) |
| `<base>/<device>/cmd` | cloud → device | `silence`, `test`, `calibrate`, `clear_queue` |

## 14. Data model

```mermaid
erDiagram
  devices ||--o{ readings : sends
  devices ||--o{ alerts : raises
  devices ||--o{ hourly_stats : summarised_in
  devices {
    text device_id PK
    int first_seen
    int last_seen
    text last_level
    text last_via
    text status
  }
  readings {
    int id PK
    text device_id
    int seq
    int ts
    int device_ts
    int received_at
    real co_ppm
    real co_mv
    real rs_r0
    int co_adc
    text sensor_fault
    real temp_c
    real humidity
    real heat_index
    text level
    text via
    text event
  }
  alerts {
    int id PK
    text device_id
    int ts
    text level
    text prev_level
    real co_ppm
    real temp_c
    text reason
    text source
    int acknowledged
  }
  hourly_stats {
    text device_id PK
    int hour_start PK
    int n
    real co_sum
    real co_max
    real temp_sum
    real hum_sum
  }
```

- `UNIQUE(device_id, seq)`: a record delivered twice (for example by MQTT and then again from the flash buffer) is stored **once**.
- `ts` is the device's NTP time, or the server's receive time if the device clock wasn't synced yet. `device_ts` and `received_at` are kept for auditing.
- `via` records which path delivered each reading (`mqtt`, `http`, `buffer`), which is evidence for the multi-protocol design.
- Indexes on `(device_id, ts)` keep history queries fast. SQL is parameterised everywhere.

## 15. How the firmware works

**Two FreeRTOS tasks on two cores**, so a slow network can never delay the alarm:

| Task | Core | Does |
|---|---|---|
| `loop()` | 1 | read sensors, edge processing, classify, drive the DFPlayer/LED/button, push a record into a queue every 10 s |
| `netTask()` | 0 | Wi-Fi portal, MQTT connect/publish/subscribe, HTTP fallback, LittleFS buffer and recovery upload |

**Edge preprocessing pipeline (MQ-7):**
1. **16 ADC samples → sort → drop the 3 lowest and 3 highest → mean** (rejects spikes).
2. Calibrated **millivolts** with `analogReadMilliVolts()`. The ESP32-S3 ADC is 12-bit (raw 0–4095, not 0–1023 like an Uno) and non-linear, so the chip's factory eFuse calibration is more accurate than `raw × 3.3 / 4095`.
3. × `ADC_DIVIDER_RATIO` → AO voltage → **Rs = RL·(Vc − V)/V**.
4. **ppm = 99.042 · (Rs/R0)^−1.518**, a log-log fit of the MQ-7 datasheet CO curve, clamped to 0–2000 ppm.
5. **Exponential moving average** (α = 0.3).
6. **Classification** with 5 ppm hysteresis, **3-sample confirmation** before escalating, and **sensor fusion** with the DHT22 (≥ 8 °C rise in 2 min or ≥ 50 °C → at least warning).
7. **10 s aggregation**: average/min/max per record. That's about 5× fewer messages than sending every 2 s sample.

**DHT22:** values outside −40…80 °C or 0…100 %RH are rejected and the last good value is kept. After 3 failures in a row it retries only every 30 s, because a missing DHT22 blocks for its full timeout. The DHT object is created *after* the CPU frequency change, so its timeout is sized for 80 MHz. This fixed a watchdog reset loop.

**Optional MQ-7 heater cycling:** the datasheet specifies 60 s at 5 V and 90 s at 1.4 V, measuring at the end of the low phase. It's supported through `PIN_MQ7_HEATER` with a logic-level MOSFET; most modules hard-wire the heater to 5 V, so it's off by default.

## 16. Communication: MQTT + HTTP

| | **MQTT** (primary) | **HTTP REST** (secondary) |
|---|---|---|
| Used for | live telemetry, alerts, downlink commands | fallback when the broker is unreachable, **batch upload** of buffered data |
| Overhead | 2-byte fixed header, one persistent TCP connection | new connection + headers per request |
| Direction | publish/subscribe, two-way | request/response |
| Delivery check | broker | HTTP status (2xx = stored in the DB) |
| Library | PubSubClient (`setBufferSize(1024)`, keep-alive 30 s, socket timeout 3 s) | HTTPClient (3 s timeouts) |

**Routing per record:** MQTT if connected → else HTTP POST → else LittleFS. MQTT reconnects every 5 s, with a **last-will "offline"** message so the dashboard knows when the device has disappeared. Wi-Fi uses auto-reconnect.

**Why two protocols:** MQTT is efficient and real-time but depends on a third-party broker. HTTP talks straight to our own server and returns an end-to-end "stored" status, which makes it the right choice for **reliable bulk recovery** of offline data. Together they keep the data flowing if either path fails.

## 17. Local storage without an SD card

The DFPlayer's SD slot isn't accessible to the ESP32, and no separate SD reader was available, so data is buffered in **LittleFS on the ESP32-S3's internal flash**:

- **Wear-levelled, survives power loss.** It uses the 1 MB SPIFFS partition of the Huge APP layout.
- **Ring buffer of two 384 KB files** (`/q.log`, `/q.old`), about 3,000 records, or about 8 hours offline at 10 s per record. When full, the oldest block is dropped.
- **Integrity:** every line is `crc32 json`, and lines with a wrong CRC are skipped (and counted) on upload.
- **Recovery:** when the network returns, records are uploaded **oldest first** in batches of 25 to `/api/readings/batch`. The **upload position is saved in NVS**, so an interrupted upload resumes where it stopped. Duplicates are dropped by the server.
- **Sequence numbers** are reserved in NVS blocks of 50, which avoids a flash write per record.

Other options considered: **NVS/Preferences** (meant for small key-value data, a few hundred records at most), **RTC memory** (8 KB, lost on power loss), and **RAM** (lost on reset).

## 18. Cloud processing and analytics

On **every stored reading** (`processing.py`):
- **Alert log**: device level changes are recorded.
- **Cloud safety net**: the server checks its own thresholds. If they're stricter than the device's level, it raises a `cloud` alert (at most one per level per 5 min). Readings with a sensor fault are skipped.
- **Incremental hourly aggregates** (count, sum, max) keep long-range charts fast.

On request (`/api/stats`):

| Metric | Meaning |
|---|---|
| `co_avg`, `co_min`, `co_max`, `co_std` | basic statistics |
| `co_twa_8h` | **8-hour time-weighted average** exposure, compared with the WHO indoor guideline (~9 ppm) |
| `co_trend_ppm_per_h` | least-squares slope over the latest readings |
| `anomalies` | readings with \|z-score\| > 3 |
| `seconds_in_level` | time spent normal / warning / danger |
| `delivered_via` | count per delivery path (mqtt / http / buffer) |
| `gaps_over_30s`, `dht_failure_rate`, `last_rssi`, `last_heap_free` | data quality and device health |

## 19. Time-of-day peak model

`Cloud_Processing/peak_model.py` answers: **"At what time of day is CO usually highest, and how many times has it happened?"**

1. **Clean:** use only valid readings (sensor ready, no sensor fault).
2. **Adaptive "high" threshold** = `max(90th percentile, median + 3·MAD, median + 2 ppm)`, meaning clearly above *this room's* normal background. Each room is different, so a fixed number wouldn't work. You can override it with `high_ppm`. Readings of 35 ppm or more also count as **alarm** level.
3. **Times high per hour:** for each hour 0–23 (local time), count the **number of days** CO was high during that hour. A 20-minute cooking session counts as **1 time**, not 120 readings, and a long evening session counts for each hour it covers. Episodes (consecutive high readings with gaps of 2 min or less) are also counted by start hour and by weekday.
4. **Profile per hour:** times high, times at alarm level, average / 95th percentile / max CO, and **probability** = times high ÷ days observed.
5. **Ranking:** hours ranked by times high, then by average CO. The busiest **3-hour window** is found the same way, including windows that cross midnight.
6. **Forecast:** for each of the next 24 h, expected CO and the chance of a high period, using the profile smoothed with neighbouring hours (25 % / 50 % / 25 %). It names the **next expected peak**.
7. **Confidence:** with less than 2 days of data the result is marked `low_confidence`. With fewer than 30 readings it's `insufficient_data`.

Example output on a simulated week (`generate_history.py`):

> *CO is most often high between 18:00 and 21:00: high on 7 of 7 days, reaching alarm level (35 ppm) on 3 of them, average 15.98 ppm. Most frequent single hour: 19:00 (high 7 times, avg 27.48 ppm, peak 50.9 ppm). Next expected peak: around 19:00 (in 3 h, 89% chance).*

The model is deliberately **statistical and explainable** rather than a black-box ML model: it works with a few days of data from one device, every number can be traced back to readings, and it runs instantly on a laptop.

## 20. Power management and resource use

| Measure | Effect |
|---|---|
| CPU at **80 MHz** (from 240) | the lowest frequency that still runs Wi-Fi; lowers core power |
| **Wi-Fi modem sleep** | the radio sleeps between access-point beacons |
| **10 s aggregation + event-driven alerts** | about 5× fewer transmissions than streaming every sample |
| `delay(10)` in the loop | lets the idle task run (light sleep between ticks) |
| DHT22 back-off when missing | avoids repeatedly blocking the CPU |
| **No deep sleep (deliberate)** | a life-safety detector must sample continuously, and the MQ-7 heater (~150 mA) needs constant power anyway, so it dominates consumption |

**Resource use (measured on the build):**

| Resource | Use |
|---|---|
| Flash (app) | 1.22 MB of 3 MB (38 %) |
| RAM (globals) | 48 KB of 320 KB (14 %) |
| Free heap at runtime | about 225–238 KB |
| LittleFS | 917 KB partition; offline buffer up to 768 KB |
| Stack | network task 8 KB |

Free heap, flash use and RSSI are sent with every record and plotted on the dashboard. *(Current draw should be measured with a USB power meter for the report. The MQ-7 heater accounts for most of it.)*

## 21. Reliability and safety design

- **The alarm never waits for the network:** separate cores and tasks, short network timeouts.
- **Fail-safe sensing:**
  - MQ-7 signal **< 200 mV** → `no_signal`: the CO alarm pauses, and the dashboard shows **"MQ-7 NOT CONNECTED"**. An unplugged pin floats at about 60–100 mV and would otherwise look like clean air.
  - ADC **> 3050 mV** on a calibrated sensor → `adc_saturated` → treated as **DANGER**. Gas above the measurable range is treated as dangerous, never ignored.
  - Calibration is refused on a bad signal.
- **Spike rejection:** trimmed mean, EMA, and 3 consecutive readings needed before escalating.
- **No data loss:** MQTT → HTTP → flash buffer, CRC checks, resumable upload, server-side de-duplication.
- **Visibility:** MQTT last will marks the device offline, and the dashboard shows "stale" after 60 s without data.
- **Watchdog-safe:** the DHT library timeout is sized for the actual CPU clock (this fixed an interrupt-watchdog reboot loop found during testing).

## 22. Security

| Area | Measure |
|---|---|
| Write/command API | `X-API-Key` header required. Invalid key → 401 |
| Input validation | Pydantic models with ranges and patterns (e.g. `level ∈ {normal, warning, danger}`, `co_adc 0–4095`, humidity 0–100) → 422 on bad input |
| Database | parameterised SQL only |
| Wi-Fi credentials | never in the source code; entered through the hotspot portal and stored in flash |
| Repository | `.gitignore` excludes the database, build output and `.env` |

**Known limitations (to address in production):** the public MQTT broker and plain HTTP are **not encrypted**, so anyone who knows the topic can read the telemetry. For production use: **MQTTS on 8883 / HTTPS**, a private broker with username and password, a unique API key per device, and read authentication on the dashboard. Also change the default `API_KEY` and the portal password.

## 23. Testing without hardware

```powershell
cd 03_Source_Code
# fake device: normal → leak → warning → danger → ventilation, via HTTP
python Cloud_Processing/simulate_device.py --mode http --fast --minutes 30
# MQTT + HTTP + a simulated Wi-Fi outage whose records upload later as a batch (real time)
python Cloud_Processing/simulate_device.py --mode mixed --minutes 5
# a week of household data (breakfast, lunch, evening jiko) for the peak model
python Cloud_Processing/generate_history.py --days 7
```
Then choose `sim-co-01` or `sim-history-01` in the dashboard's device selector.

**Tests done during development:**

| Test | Result |
|---|---|
| HTTP ingest, batch, duplicates | ✅ duplicate `seq` stored once (`{"stored":1,"duplicates":1}`) |
| Security | ✅ missing key → 401, invalid `level` → 422 |
| MQTT message handling | ✅ telemetry stored, duplicate ignored, invalid JSON counted as error, `status` topic sets the device offline |
| Cloud alert rule | ✅ 150 ppm reported as "normal" by a device → cloud **danger** alert; sensor-fault readings ignored |
| Peak model on 7 simulated days | ✅ found 18:00–21:00, top hour 19:00 (7/7 days), breakfast 07:00 third |
| Firmware compile | ✅ no errors, 1.22 MB / 48 KB RAM |
| Real device end to end | ✅ ESP32-S3 → MQTT → API → dashboard every 10 s; hotspot setup; offline buffer → batch recovery (`via=buffer`) |
| Fault handling on the device | ✅ DHT22 missing (no reboot), MQ-7 unplugged → `no_signal`, wrong calibration refused |

## 24. Configuration reference

All firmware settings are in [`config.h`](03_Source_Code/Embedded_Firmware/SmokeDetector/config.h):

| Group | Setting | Default |
|---|---|---|
| Identity | `DEVICE_ID` | `esp32s3-co-01` |
| Wi-Fi portal | `PORTAL_AP_PASS`, `PORTAL_TIMEOUT_MS`, `WIFI_CONNECT_TIMEOUT_S` | `cic3350setup`, 5 min, 15 s |
| Cloud (defaults, editable in the portal) | `API_BASE_URL`, `API_KEY`, `MQTT_TOPIC_BASE` | laptop IP, `change-me-device-key`, `meru/cic3350/groupXX` |
| MQTT | `MQTT_HOST`, `MQTT_PORT`, `MQTT_USER`, `MQTT_PASS` | `broker.hivemq.com`, 1883 |
| Pins | `PIN_MQ7_AO`, `PIN_DHT`, `PIN_DF_TX`, `PIN_DF_RX`, `PIN_DF_BUSY`, `PIN_BUTTON`, `PIN_MQ7_HEATER` | 4, 5, 17, 18, 7, 0, −1 |
| ADC / MQ-7 | `ADC_DIVIDER_RATIO`, `MQ7_MIN_PIN_MV`, `MQ7_MAX_PIN_MV`, `MQ7_RL_KOHM`, `MQ7_CLEAN_AIR_RATIO`, `MQ7_CURVE_A/B`, `MQ7_WARMUP_MS` | 1.0, 200, 3050, 10 kΩ, 27.5, 99.042/−1.518, 60 s |
| Thresholds | `CO_WARN_PPM`, `CO_DANGER_PPM`, `CO_HYST_PPM`, `ESCALATE_SAMPLES`, `HEAT_ALARM_C`, `HEAT_RISE_C` | 35, 100, 5, 3, 50 °C, 8 °C |
| Timing | `SAMPLE_INTERVAL_MS`, `DHT_INTERVAL_MS`, `REPORT_INTERVAL_MS` | 2 s, 2.5 s, 10 s |
| Sound | `DF_VOLUME`, `DF_SOURCE_USB`, `WARN_REPEAT_MS`, `DANGER_REPEAT_MS`, `MUTE_DURATION_MS` | 28, 0, 20 s, 6 s, 2 min |
| Storage | `QUEUE_MAX_BYTES`, `DRAIN_BATCH`, `SEQ_SAVE_STEP` | 384 KB, 25, 50 |
| Power | `CPU_FREQ_MHZ` | 80 |

## 25. Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Upload: *"Failed to connect to ESP32-S3: No serial data received"* | Put the board in download mode: hold **BOOT**, tap **RST**, release **BOOT**. The COM port may change number. Use a **data** USB cable. |
| Serial monitor shows only `ESP-ROM:esp32s3-…` and stops | The monitor's DTR/RTS lines hold the S3 in reset. Use `monitor.ps1` (it doesn't touch them), or press **RST**. |
| Board reboots in a loop with *"Interrupt wdt timeout"* in `DHT::expectPulse` | Old firmware with no DHT22 connected. The current firmware fixes this; update it. |
| CO shows **2000 ppm / danger** in clean air | R0 was calibrated on a bad signal (e.g. sensor unplugged). Put the sensor in clean air and send `c`. The current firmware refuses bad calibrations. |
| CO tile says **"MQ-7 NOT CONNECTED"** | GPIO4 < 200 mV. Check MQ-7 **VCC → 5V**, **GND**, **AO → GPIO4**. The module LED should be on and the sensor warm. |
| `adc_saturated` / **OVER RANGE** in clean air | AO above about 3.1 V: fit the divider and set `ADC_DIVIDER_RATIO`, then recalibrate. |
| Temperature `--`, *"[DHT] no response"* | Check DHT22 VCC → 3V3, DATA → GPIO5, GND, and the pull-up resistor. |
| *"DFPlayer NOT found"* / silent | Check wiring (RX through 1 kΩ to GPIO17, TX → GPIO18), and that there's a FAT32 microSD with `mp3/0001.mp3` … `0004.mp3`. |
| Hotspot `CO-Detector-XXXX` keeps coming back | Wrong Wi-Fi password, or a 5 GHz-only network. The ESP32 needs **2.4 GHz**. Re-enter it on the portal. |
| Dashboard empty, device "stale" | Board offline or a different topic: check `MQTT_TOPIC_BASE` matches on both sides. `GET /api/health` shows the MQTT counters. |
| Data arrives via MQTT but never via HTTP | Firewall blocking port 8000, or the wrong server URL (the laptop's IP changed). Fix it on the portal. |
| Dashboard works on the laptop but not on a phone | Use `http://<laptop-IP>:8000`, not `localhost`, on the same Wi-Fi. |
| Chart looks flat | A few very high (bad) readings stretch the scale. Remove them or pick a shorter time range. |

## 26. Limitations and future work

- **Accuracy:** the MQ-7 is a low-cost metal-oxide sensor. Without heater cycling and a reference instrument, readings are **indicative, not certified**. It is not a replacement for an EN 50291 / UL 2034 certified CO alarm.
- **Temperature/humidity compensation** of the MQ-7 isn't applied (DHT22 data is used for fire detection and context only).
- **Security:** unencrypted MQTT/HTTP and a shared API key (section 22).
- **Hosting:** the server runs on a laptop. Next steps: deploy to a cloud VM or PaaS (e.g. Render or Railway) with PostgreSQL, and use a private MQTT broker.
- **Notifications:** add SMS / WhatsApp / push alerts (for example Africa's Talking) when the device reports danger or goes offline.
- **Model:** with weeks of data, add day-of-week profiles and a seasonal model, and learn the household's routine to give advice earlier.
- **Hardware:** custom PCB, enclosure with airflow, battery backup for power cuts, and MOSFET heater cycling.

## 27. Assignment task map

| Task | Marks | Where it's implemented |
|---|---|---|
| 1. Problem & sensor selection | 10 | §1, §5 (MQ-7 + DHT22 reasoning) |
| 2. Acquisition & aggregation | 15 | analog ADC (MQ-7) + 1-wire digital (DHT22), trimmed mean, 10 s aggregation: §15, `SmokeDetector.ino` |
| 3. Microcontroller selection | 10 | ESP32-S3 vs Uno / ESP8266 / STM32: §5 |
| 4. Edge preprocessing & local storage | 15 | §15, §17 (LittleFS, CRC, resumable recovery), §20 (power) |
| 5. Multi-protocol edge-to-cloud | 15 | **MQTT + HTTP**, §16, `netTask()` |
| 6. Cloud storage & data management | 10 | SQLite schema, de-duplication, migrations, API-key security: §14, §22, `db.py` |
| 7. Cloud processing, API, dashboard | 15 | `processing.py`, `peak_model.py`, 13 endpoints, dashboard: §12, §13, §18, §19 |
| 8. Integration, testing, evaluation | 10 | §23 test results, live device → dashboard, troubleshooting §25 |

## 28. Team

| Name | Registration no. | Role |
|---|---|---|
| *(add)* | | Firmware & hardware |
| *(add)* | | Communication & cloud API |
| *(add)* | | Dashboard & analytics |
| *(add)* | | Testing & documentation |
| *(add)* | | Report & presentation |

**Group number:** XX · Every member should be able to explain the whole system, as the panel requires.

## 29. Acknowledgements and references

**Libraries and services:** Espressif Arduino-ESP32 core, tzapu WiFiManager, Nick O'Leary PubSubClient, Benoit Blanchon ArduinoJson, DFRobot DFRobotDFPlayerMini, Adafruit DHT sensor library, FastAPI, Uvicorn, Pydantic, Eclipse Paho MQTT, Chart.js, HiveMQ public broker.

**References:**
- Hanwei Electronics, *MQ-7 Semiconductor Sensor for Carbon Monoxide*, datasheet.
- Aosong, *AM2302 / DHT22 Digital Temperature and Humidity Sensor*, datasheet.
- Espressif Systems, *ESP32-S3 Technical Reference Manual* and *ESP32-S3 Datasheet* (ADC, power modes).
- DFRobot, *DFPlayer Mini* wiki and serial command reference.
- OASIS, *MQTT Version 3.1.1*, 2014.
- World Health Organization, *WHO Guidelines for Indoor Air Quality: Selected Pollutants*, 2010 (CO guideline values).
- NIOSH, *Pocket Guide to Chemical Hazards: Carbon Monoxide* (35 ppm REL).

> ⚠️ **Disclaimer:** this is a student prototype for educational purposes. It is **not** a certified life-safety device. Always use a certified CO alarm where people sleep.
