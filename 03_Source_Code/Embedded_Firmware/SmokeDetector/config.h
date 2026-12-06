// =====================================================================
//  CO / Smoke Detection System - configuration
//  Board: ESP32-S3 (Arduino core 3.x)   Sensors: MQ-7 (CO), DHT22
//  Alert: DFPlayer Mini + speaker       Local store: LittleFS (flash)
//  Edit the values in this file only; the main sketch reads them.
// =====================================================================
#pragma once

// ---------------- Wi-Fi: hotspot setup (WiFiManager captive portal) ----------------
// No Wi-Fi name/password in the code. On first boot (or when the saved network
// can't be reached) the board opens its own hotspot:
//     network  "CO-Detector-XXXX"   password PORTAL_AP_PASS
// Join it from a phone/laptop, the setup page opens (or browse to 192.168.4.1),
// choose your Wi-Fi, type its password, optionally change the server settings, Save.
// Hold BOOT for 3 s (or send 'w' on serial) to open the setup hotspot again.
#define PORTAL_AP_PASS        "cic3350setup"   // min. 8 characters
#define PORTAL_TIMEOUT_MS     300000UL         // close the hotspot after 5 min if Wi-Fi is already saved
#define WIFI_CONNECT_TIMEOUT_S 15              // time to try the saved network at boot

// ---------------- Device identity ----------------
#define DEVICE_ID        "esp32s3-co-01"

// ---------------- Protocol 1: HTTP REST (FastAPI server) ----------------
// IP of the laptop/server running API/main.py (same network as the ESP32).
// These are DEFAULTS: server URL, API key and MQTT topic base can also be
// changed on the hotspot setup page (saved in flash, survive reboots).
#define API_BASE_URL     "http://192.168.100.4:8000"
#define API_KEY          "change-me-device-key"   // must match API_KEY on the server
#define HTTP_TIMEOUT_MS  3000

// ---------------- Protocol 2: MQTT ----------------
#define MQTT_HOST        "broker.hivemq.com"      // free public broker (or your own Mosquitto)
#define MQTT_PORT        1883
#define MQTT_USER        ""                       // leave empty for the public broker
#define MQTT_PASS        ""
// Topics become: <BASE>/<DEVICE_ID>/telemetry | alert | status | cmd
// Change GroupXX so your topics don't clash with other groups on the public broker.
#define MQTT_TOPIC_BASE  "meru/cic3350/groupXX"

// ---------------- Pins (ESP32-S3 DevKit) ----------------
#define PIN_MQ7_AO       4    // ADC1_CH3. MQ-7 AO through a 10k/20k voltage divider (5V -> 3.3V)!
#define PIN_DHT          5    // DHT22 data (10k pull-up to 3.3V if your DHT22 is a bare sensor)
#define PIN_DF_TX        17   // ESP32 TX -> DFPlayer RX (put a 1k resistor in series)
#define PIN_DF_RX        18   // ESP32 RX <- DFPlayer TX
#define PIN_DF_BUSY      7    // DFPlayer BUSY pin (LOW while playing). Set -1 if not wired.
#define PIN_BUTTON       0    // On-board BOOT button: silence alarm / test sound
#define PIN_MQ7_HEATER   -1   // GPIO driving a MOSFET for MQ-7 heater cycling. -1 = heater always on (normal module)

// ---------------- MQ-7 calibration ----------------
// ESP32-S3 ADC: 12-bit (0..4095), read as calibrated millivolts, max ~3100 mV at the pin.
// ADC_DIVIDER_RATIO converts GPIO4 millivolts back to the MQ-7 AO voltage:
//   10k (AO->GPIO4) + 20k (GPIO4->GND)  -> 1.5
//   10k + 10k                           -> 2.0
//   AO wired straight to GPIO4          -> 1.0  (anything above ~3.1 V then clips = "adc_saturated")
// !! Current prototype: AO wired STRAIGHT to GPIO4 -> 1.0. The MQ-7 module runs on 5 V, so AO
// !! can exceed the ESP32-S3's 3.6 V pin limit at high CO. Fit the 10k/20k divider and set 1.5.
#define ADC_DIVIDER_RATIO     1.0f
#define MQ7_MIN_PIN_MV        200.0f  // below this at GPIO4 = sensor not connected (a floating pin reads ~60-100 mV)
#define MQ7_MAX_PIN_MV        3050.0f // above this = ADC clipping, add/adjust the divider
#define R0_NVS_KEY            "r0v3"  // change the key to force a fresh calibration (v3: divider 1.5 -> 1.0)
#define MQ7_VC                5.0f    // MQ-7 circuit supply voltage
#define MQ7_RL_KOHM           10.0f   // load resistor on the module (most blue modules: 10k, some: 1k)
#define MQ7_CLEAN_AIR_RATIO   27.5f   // Rs/R0 in clean air (datasheet curve)
#define MQ7_CURVE_A           99.042f // ppm = A * (Rs/R0)^B   (log-log fit of datasheet CO curve)
#define MQ7_CURVE_B           -1.518f
#define MQ7_SAMPLES           16      // ADC samples per reading (trimmed mean)
#define MQ7_WARMUP_MS         60000UL // ignore readings for the first 60 s after power-up

// ---------------- Alert thresholds (CO in ppm) ----------------
// 35 ppm ~ NIOSH 8-h exposure limit, 100 ppm = dangerous within ~1-2 h.
#define CO_WARN_PPM           35.0f
#define CO_DANGER_PPM         100.0f
#define CO_HYST_PPM           5.0f    // hysteresis so the alarm doesn't flicker at the threshold
#define ESCALATE_SAMPLES      3       // consecutive readings (x 2 s) needed before raising the level
#define HEAT_ALARM_C          50.0f   // DHT22: absolute temperature that raises a heat warning
#define HEAT_RISE_C           8.0f    // DHT22: rise within 2 minutes that raises a heat warning

// ---------------- Timing ----------------
#define SAMPLE_INTERVAL_MS    2000UL   // MQ-7 sampling
#define DHT_INTERVAL_MS       2500UL   // DHT22 can't be read faster than every 2 s
#define REPORT_INTERVAL_MS    10000UL  // aggregated record sent to the cloud
#define WARN_REPEAT_MS        20000UL  // replay warning sound
#define DANGER_REPEAT_MS      6000UL   // replay danger sound
#define MUTE_DURATION_MS      120000UL // BOOT button silences sound for 2 min (escalation un-mutes)

// ---------------- DFPlayer sounds ----------------
// Files on the DFPlayer's card in a folder named "mp3": mp3/0001.mp3, mp3/0002.mp3 ...
#define DF_VOLUME             28      // 0..30
#define DF_SOURCE_USB         0       // 0 = microSD in the DFPlayer slot, 1 = USB flash drive on DFPlayer USB+/USB- pins
#define TRACK_READY           1       // "system ready"
#define TRACK_WARNING         2       // "warning, carbon monoxide detected"
#define TRACK_DANGER          3       // "danger, evacuate now" / siren
#define TRACK_CLEAR           4       // "air is safe again"

// ---------------- Local storage (LittleFS on internal flash) ----------------
#define QUEUE_MAX_BYTES       (384UL * 1024UL) // per file; 2 files => 768 KB => ~3000 records (~8 h offline)
#define DRAIN_BATCH           25               // records per HTTP batch upload
#define DRAIN_INTERVAL_MS     4000UL
#define SEQ_SAVE_STEP         50               // NVS write every 50 records (flash wear)

// ---------------- Power ----------------
#define CPU_FREQ_MHZ          80      // 80 MHz is the lowest that still runs Wi-Fi
