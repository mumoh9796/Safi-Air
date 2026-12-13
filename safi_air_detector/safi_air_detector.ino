/*
 * =====================================================================
 *  Safi-Air - kitchen carbon monoxide & smoke detector
 *  CIC 3350 Embedded Systems, Meru University
 *
 *  Board   : ESP32-S3 (also builds for a classic ESP32 DevKit, see pins)
 *  Sensors : MQ-7 (carbon monoxide, analog)  +  DHT22 (temperature/humidity)
 *  Alert   : buzzer (beep patterns), on-board RGB LED
 *  Storage : LittleFS on the internal flash (no SD card needed)
 *              /logs/YYYY-MM-DD.csv  one file per day, oldest deleted
 *              /outbox.log           readings that could not be sent yet
 *  Cloud   : MQTT  (protocol 1: live telemetry, alerts, commands, limits)
 *            HTTP  (protocol 2: fallback + upload of the outbox)
 *
 *  Made for a kitchen with a charcoal jiko, gas or kerosene cooker. Mount it on a wall
 *  1.5-3 m from the cooker, at head height or above, not directly over the steam/smoke.
 *
 *  "Drive real device" mode: the 3D simulator can inject test values (CO, temperature,
 *  humidity) over MQTT / the HTTP reply. The real alarm logic and buzzer then run on them,
 *  readings are marked "simulated", and it times out back to the real sensors (max 5 min).
 *
 *  The alarm decision is made HERE, on the device. It works with no Wi-Fi;
 *  the server only stores and displays. loop() never blocks on delay():
 *  every job runs on its own millis() timer gate.
 *
 *  Libraries : WiFiManager (tzapu), PubSubClient, ArduinoJson 7,
 *              DHT sensor library (Adafruit)
 *  Arduino IDE: Tools > USB CDC On Boot: Enabled
 *               Tools > Partition Scheme: Huge APP (3MB No OTA/1MB SPIFFS)
 * =====================================================================
 */
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <WiFiManager.h>
#include <HTTPClient.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <DHT.h>
#include <time.h>
#include <vector>
#include <algorithm>

// =====================================================================
//  1. SETTINGS  (every pin and number lives here)
// =====================================================================
#define DEVICE_ID             "esp32s3-co-01"
#define FW_VERSION            "2.0"

// ---- Wi-Fi setup hotspot (no Wi-Fi password in the code) ----
#define PORTAL_AP_PASS        "cic3350setup"   // hotspot "Safi-Air-XXXX", min. 8 characters
#define PORTAL_TIMEOUT_MS     300000UL         // close the hotspot after 5 min if a network is saved
#define WIFI_CONNECT_TIMEOUT_S 15

// ---- Server (HTTP). Found automatically by UDP broadcast; this is only the starting value ----
#define DEFAULT_SERVER_URL    "http://192.168.100.4:8000"
#define API_KEY               "change-me-device-key"   // must match API_KEY in server/.env
#define DISCOVERY_PORT        4210
#define HTTP_TIMEOUT_MS       2500
#define MAX_SEND_FAILS        5                // after 5 failed uploads, search for the server again

// ---- MQTT ----
#define MQTT_HOST             "broker.hivemq.com"   // free public broker (or your own Mosquitto)
#define MQTT_PORT             1883
#define MQTT_USER             ""
#define MQTT_PASS             ""
#define MQTT_TOPIC_BASE       "meru/cic3350/groupXX" // topics: <base>/<device>/telemetry|alert|status|cmd|limits

// ---- Pins: one block per board type ----
#if CONFIG_IDF_TARGET_ESP32S3
  #define PIN_MQ7_AO          4    // ADC1_CH3 - through a 10k/20k divider (5 V module -> 3.3 V pin)
  #define PIN_DHT             5    // DHT22 data (10k pull-up to 3.3 V on a bare sensor)
  #define PIN_BUZZER          15   // buzzer + (module I/O pin), buzzer - to GND
  #define PIN_BUTTON          0    // BOOT button
#else                              // classic ESP32 DevKit (WROOM-32)
  #define PIN_MQ7_AO          34   // ADC1_CH6 (input only)
  #define PIN_DHT             4
  #define PIN_BUZZER          25
  #define PIN_BUTTON          0
#endif
#define PIN_MQ7_HEATER        -1   // GPIO driving a MOSFET for MQ-7 heater cycling, -1 = heater always on

// ---- MQ-7 conversion ----
// ESP32 ADC is 12-bit (0..4095), read as calibrated millivolts, ~3100 mV max at the pin.
#define ADC_DIVIDER_RATIO     1.0f     // 10k+20k divider -> 1.5 | 10k+10k -> 2.0 | AO wired straight -> 1.0
#define MQ7_MIN_PIN_MV        200.0f   // below this = sensor not connected (floating pin reads ~20-100 mV)
#define MQ7_MAX_PIN_MV        3050.0f  // above this = ADC clipping (fit the divider)
#define R0_NVS_KEY            "r0v3"   // change to force a fresh clean-air calibration
#define MQ7_VC                5.0f     // module supply voltage
#define MQ7_RL_KOHM           10.0f    // load resistor on the module
#define MQ7_CLEAN_AIR_RATIO   27.5f    // Rs/R0 in clean air (datasheet curve)
#define MQ7_CURVE_A           99.042f  // ppm = A * (Rs/R0)^B
#define MQ7_CURVE_B           -1.518f
#define MQ7_SAMPLES           16       // ADC samples per reading (trimmed mean)
#define MQ7_WARMUP_MS         60000UL  // ignore the sensor for 60 s after power-up

// ---- Default limits (the server can change them; they are saved in flash) ----
#define DEF_WARN_PPM          35.0f    // NIOSH 8-h exposure limit
#define DEF_DANGER_PPM        100.0f   // dangerous within 1-2 h
#define DEF_HEAT_C            50.0f    // absolute temperature that raises a heat warning
#define HEAT_RISE_C           8.0f     // temperature rise within 2 min that raises a heat warning
#define HYST_PPM              5.0f     // hysteresis so the alarm doesn't flicker at a limit
#define ESCALATE_SAMPLES      3        // readings in a row needed before the level goes UP

// ---- Timer gates ----
#define READ_EVERY            2000UL   // MQ-7 read + alarm decision
#define DHT_EVERY             2500UL   // DHT22 can't be read faster than every 2 s
#define SEND_EVERY            10000UL  // one reading to the cloud
#define LOG_EVERY             60000UL  // one line in the daily CSV file
#define DRAIN_EVERY           4000UL   // upload part of the outbox
#define MUTE_MS               120000UL // BOOT short press silences for 2 min (escalation un-mutes)

// ---- Buzzer ----
#define BUZZER_PASSIVE        0        // 0 = active buzzer (beeps by itself), 1 = passive (needs a tone)
#define BUZZER_ACTIVE_LOW     0        // 1 for modules that sound when the pin is LOW
#define BUZZER_FREQ_HZ        2700     // passive buzzer tone
#define DANGER_BEEP_MS        250      // danger: 250 ms on / 250 ms off (fast)
#define WARN_PERIOD_MS        2000     // warning: one beep every 2 s ...
#define WARN_BEEP_MS          200      // ... 200 ms long
#define TEST_MS               3000     // test sound = 3 s of the danger pattern

// ---- Local storage (LittleFS) ----
#define LOG_DIR               "/logs"
#define LOG_KEEP_DAYS         7        // daily files kept
#define OUTBOX_PATH           "/outbox.log"
#define OUTBOX_TMP            "/outbox.tmp"
#define OUTBOX_MAX_BYTES      (192UL * 1024UL)  // ~900 readings (~2.5 h offline)
#define MIN_FREE_BYTES        (48UL * 1024UL)   // delete old day files below this
#define DRAIN_BATCH           20

// ---- Time / power ----
#define TZ_OFFSET_S           (3 * 3600)        // Kenya, UTC+3 (file names and status line)
#define CPU_FREQ_MHZ          80                // lowest speed that still runs Wi-Fi

// =====================================================================
//  2. GLOBAL STATE
// =====================================================================
enum Level : uint8_t { LVL_NORMAL, LVL_WARNING, LVL_DANGER };
struct Limits { float warnPpm, dangerPpm, heatC; };

DHT* dht = nullptr;                 // created in setup() after the CPU clock change
WiFiClient mqttNet;
PubSubClient mqtt(mqttNet);
WiFiManager wm;
WiFiUDP udp;
Preferences prefs;                  // namespace "safiair": server, key, topic, limits, R0, seq

// settings that survive a restart
String serverUrl, apiKey, topicBase, apName;
String tTele, tAlert, tStatus, tCmd, tLimits;
Limits lim = { DEF_WARN_PPM, DEF_DANGER_PPM, DEF_HEAT_C };

// flags
bool fsOk = false, dhtOk = false, mq7Ready = false, heatAlert = false, portalActive = false;
bool outboxHasData = false;

// sensor values
float r0 = 0;                                   // MQ-7 resistance in clean air (kOhm)
float coPpm = NAN, coRaw = 0, coPinMv = 0, coMv = 0, rsR0 = 0;
float coMin = NAN, coMax = NAN;                 // over the current send window
uint16_t coAdc = 0;                             // raw 12-bit ADC count
uint8_t mq7Fault = 0;                           // 0 ok, 1 no signal, 2 ADC saturated
float tempC = NAN, hum = NAN, heatIdx = NAN;
float tempHistory[12]; uint8_t tempHistN = 0, tempHistI = 0;   // 12 x 10 s = 2 min

// alarm
Level level = LVL_NORMAL;
uint8_t upCount = 0;
uint32_t muteUntil = 0, testUntil = 0, chirpStart = 0;
uint8_t chirpsLeft = 0;
bool buzzerIsOn = false;

// test values injected by the 3D simulator ("Drive real device" mode)
bool simActive = false, simConnected = true;
float simCo = 0, simTemp = NAN, simHum = NAN;
uint32_t simUntil = 0;

// timers and counters
uint32_t bootMs = 0, lastRead = 0, lastDht = 0, lastSend = 0, lastLog = 0, lastDrain = 0, portalStart = 0;
uint32_t seq = 0, seqCeiling = 0;
uint32_t sentMqtt = 0, sentHttp = 0, savedLocal = 0, drained = 0, sendFails = 0, badLines = 0;

// =====================================================================
//  3. SMALL HELPERS
// =====================================================================
const char* levelName(Level l) { return l == LVL_DANGER ? "danger" : (l == LVL_WARNING ? "warning" : "normal"); }
const char* faultName(uint8_t f) { return f == 1 ? "no_signal" : (f == 2 ? "adc_saturated" : "ok"); }

void setLed(uint8_t r, uint8_t g, uint8_t b) {
#ifdef RGB_BUILTIN
  rgbLedWrite(RGB_BUILTIN, r, g, b);
#endif
}

uint32_t crc32(const String& s) {
  uint32_t c = 0xFFFFFFFF;
  for (size_t i = 0; i < s.length(); i++) {
    c ^= (uint8_t)s[i];
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ ((c & 1) ? 0xEDB88320UL : 0);
  }
  return ~c;
}

// ---------------------------------------------------------------------
//  Time (NTP)
// ---------------------------------------------------------------------
uint32_t timestamp() {                          // unix time, 0 = clock not synced yet
  time_t t = time(nullptr);
  return t > 1700000000 ? (uint32_t)t : 0;
}

String localTime(const char* fmt) {             // e.g. "%Y-%m-%d" or "%H:%M:%S"
  uint32_t t = timestamp();
  if (!t) return "";
  time_t lt = (time_t)t + TZ_OFFSET_S;
  struct tm tmv; gmtime_r(&lt, &tmv);
  char buf[24]; strftime(buf, sizeof(buf), fmt, &tmv);
  return buf;
}

// ---------------------------------------------------------------------
//  Limits (the server is the source of truth; we keep a copy in flash)
// ---------------------------------------------------------------------
void loadLimits() {
  lim.warnPpm   = prefs.getFloat("warn", DEF_WARN_PPM);
  lim.dangerPpm = prefs.getFloat("danger", DEF_DANGER_PPM);
  lim.heatC     = prefs.getFloat("heat", DEF_HEAT_C);
}

// Reads {"warn_ppm":..,"danger_ppm":..,"heat_c":..} from a server reply / MQTT message.
void updateLimitsFrom(JsonVariantConst j) {
  if (j.isNull()) return;
  float w = j["warn_ppm"] | lim.warnPpm, d = j["danger_ppm"] | lim.dangerPpm, h = j["heat_c"] | lim.heatC;
  if (w < 5 || w > 500 || d <= w || d > 2000 || h < 30 || h > 90) {
    Serial.println(F("[LIMITS] rejected: values out of range"));
    return;
  }
  if (fabsf(w - lim.warnPpm) < 0.01f && fabsf(d - lim.dangerPpm) < 0.01f && fabsf(h - lim.heatC) < 0.01f) return;
  lim = { w, d, h };
  prefs.putFloat("warn", w); prefs.putFloat("danger", d); prefs.putFloat("heat", h);
  Serial.printf("[LIMITS] warning %.0f ppm, danger %.0f ppm, heat %.0f C (from server, saved)\n", w, d, h);
}

// ---------------------------------------------------------------------
//  Simulator injection: the 3D simulator drives the sensors for a while
// ---------------------------------------------------------------------
// {"cmd":"inject","co_ppm":180,"temp_c":31,"humidity":55,"connected":true,"seconds":60}
void startInjection(JsonVariantConst j) {
  uint32_t secs = constrain((int)(j["seconds"] | 60), 5, 300);   // always times out (max 5 min)
  simCo = constrain((float)(j["co_ppm"] | 0.0f), 0.0f, 2000.0f);
  simTemp = j["temp_c"].isNull() ? NAN : constrain(j["temp_c"].as<float>(), -40.0f, 80.0f);
  simHum = j["humidity"].isNull() ? NAN : constrain(j["humidity"].as<float>(), 0.0f, 100.0f);
  simConnected = j["connected"] | true;
  if (!simActive) Serial.println(F("[SIM] the 3D simulator is driving the sensors (readings marked simulated)"));
  simActive = true;
  simUntil = millis() + secs * 1000UL;
}

void stopInjection(const char* why) {
  if (!simActive) return;
  simActive = false;
  coPpm = NAN; upCount = 0;                     // start clean from the real sensor
  Serial.printf("[SIM] stopped (%s) - back to the real sensors\n", why);
}

void checkInjection() {
  if (simActive && (int32_t)(millis() - simUntil) >= 0) stopInjection("timed out");
}

// =====================================================================
//  4. READING THE SENSORS
// =====================================================================
// Average of MQ7_SAMPLES readings with the 3 lowest and 3 highest dropped (spike rejection).
// Returns millivolts at the GPIO pin; analogReadMilliVolts() uses the chip's eFuse calibration.
float readAnalog() {
  uint32_t v[MQ7_SAMPLES];
  for (int i = 0; i < MQ7_SAMPLES; i++) { v[i] = analogReadMilliVolts(PIN_MQ7_AO); delayMicroseconds(500); }
  coAdc = analogRead(PIN_MQ7_AO);              // raw 0..4095, for display only
  std::sort(v, v + MQ7_SAMPLES);
  uint32_t sum = 0;
  for (int i = 3; i < MQ7_SAMPLES - 3; i++) sum += v[i];
  return (float)sum / (MQ7_SAMPLES - 6);
}

uint8_t faultFromPin(float pinMv) {
  if (pinMv < MQ7_MIN_PIN_MV) return 1;
  if (pinMv > MQ7_MAX_PIN_MV) return 2;
  return 0;
}

float mvToRs(float mv) {                        // sensor resistance in kOhm
  float v = constrain(mv / 1000.0f, 0.01f, MQ7_VC - 0.01f);
  return MQ7_RL_KOHM * (MQ7_VC - v) / v;
}

float ratioToPpm(float ratio) {
  if (ratio <= 0) return 0;
  return constrain(MQ7_CURVE_A * powf(ratio, MQ7_CURVE_B), 0.0f, 2000.0f);
}

// Clean-air calibration. Refuses if the signal is missing, clipped or unstable,
// so noise on an unplugged pin can never become the baseline.
bool calibrateR0() {
  Serial.println(F("[MQ7] calibrating R0 - keep the sensor in CLEAN air..."));
  setLed(0, 0, 40);
  float sumRs = 0, minMv = 1e9, maxMv = 0;
  for (int i = 0; i < 40; i++) {
    float pin = readAnalog();
    sumRs += mvToRs(pin * ADC_DIVIDER_RATIO);
    minMv = min(minMv, pin); maxMv = max(maxMv, pin);
    delay(100);                                 // one-off 4 s job, only on request or first boot
  }
  uint8_t f = faultFromPin((minMv + maxMv) / 2);
  if (f) { Serial.printf("[MQ7] calibration REFUSED: %s (%.0f-%.0f mV). Check wiring.\n", faultName(f), minMv, maxMv); return false; }
  if (maxMv - minMv > 150) { Serial.printf("[MQ7] calibration REFUSED: unstable (%.0f-%.0f mV). Wait and press 'c'.\n", minMv, maxMv); return false; }
  r0 = (sumRs / 40.0f) / MQ7_CLEAN_AIR_RATIO;
  prefs.putFloat(R0_NVS_KEY, r0);
  coPpm = NAN;
  Serial.printf("[MQ7] R0 = %.3f kOhm at %.0f mV, saved\n", r0, (minMv + maxMv) / 2);
  return true;
}

// Optional heater cycling (only with a MOSFET): 60 s at 5 V, 90 s at 1.4 V, read at the end of the low phase.
bool heaterReadWindow = true;
void updateHeater(uint32_t now) {
  if (PIN_MQ7_HEATER < 0) return;
  static uint32_t phaseStart = 0; static bool high = true, init = false;
  if (!init) { ledcAttach(PIN_MQ7_HEATER, 1000, 8); ledcWrite(PIN_MQ7_HEATER, 255); phaseStart = now; init = true; }
  if (high && now - phaseStart >= 60000UL)       { high = false; phaseStart = now; ledcWrite(PIN_MQ7_HEATER, 71); }
  else if (!high && now - phaseStart >= 90000UL) { high = true;  phaseStart = now; ledcWrite(PIN_MQ7_HEATER, 255); }
  heaterReadWindow = !high && (now - phaseStart >= 80000UL);
}

void sampleDht() {
  // back-off: a missing DHT22 blocks for its full timeout, so after 3 failures retry every 30 s
  static uint8_t fails = 0; static uint32_t lastTry = 0;
  if (fails >= 3 && millis() - lastTry < 30000UL) return;
  if (simActive && !isnan(simTemp)) {           // simulator drives the DHT22 values
    tempC = simTemp; hum = isnan(simHum) ? hum : simHum; dhtOk = true;
    heatIdx = dht->computeHeatIndex(tempC, isnan(hum) ? 50 : hum, false);
    return;
  }
  lastTry = millis();
  float t = dht->readTemperature(), h = dht->readHumidity();
  if (isnan(t) || isnan(h) || t < -40 || t > 80 || h < 0 || h > 100) {   // reject impossible values
    dhtOk = false;
    if (fails < 255 && ++fails == 3) Serial.printf("[DHT] no response - check DHT22 on GPIO%d (retry every 30 s)\n", PIN_DHT);
    return;
  }
  fails = 0; dhtOk = true;
  tempC = t; hum = h; heatIdx = dht->computeHeatIndex(t, h, false);
}

void updateHeatTrend() {                        // called every SEND_EVERY (10 s)
  if (!dhtOk) return;
  tempHistory[tempHistI] = tempC;
  tempHistI = (tempHistI + 1) % 12;
  if (tempHistN < 12) tempHistN++;
  float rise = tempC - tempHistory[tempHistN < 12 ? 0 : tempHistI];
  if (tempC >= lim.heatC || rise >= HEAT_RISE_C) heatAlert = true;
  else if (tempC < lim.heatC - 3 && rise < HEAT_RISE_C / 2) heatAlert = false;
}

// =====================================================================
//  5. ALARM  (decided on the device)
// =====================================================================
// Same rules are copied into server/simulator.html (evaluate()).
Level isAlarm(float ppm, Level cur, bool heat) {
  Level l = LVL_NORMAL;
  if (ppm >= lim.dangerPpm || (cur == LVL_DANGER && ppm >= lim.dangerPpm - HYST_PPM)) l = LVL_DANGER;
  else if (ppm >= lim.warnPpm || (cur >= LVL_WARNING && ppm >= lim.warnPpm - HYST_PPM)) l = LVL_WARNING;
  if (heat && l < LVL_WARNING) l = LVL_WARNING;  // sensor fusion: fast heat rise = possible fire
  return l;
}

bool muted() { return muteUntil && (int32_t)(millis() - muteUntil) < 0; }
void buzzerOn() {
  if (buzzerIsOn) return;
  buzzerIsOn = true;
  if (BUZZER_PASSIVE) ledcWriteTone(PIN_BUZZER, BUZZER_FREQ_HZ);
  else digitalWrite(PIN_BUZZER, BUZZER_ACTIVE_LOW ? LOW : HIGH);
}

void buzzerOff() {
  if (!buzzerIsOn) return;
  buzzerIsOn = false;
  if (BUZZER_PASSIVE) ledcWriteTone(PIN_BUZZER, 0);
  else digitalWrite(PIN_BUZZER, BUZZER_ACTIVE_LOW ? HIGH : LOW);
}

void chirp(uint8_t n) { chirpsLeft = n; chirpStart = millis(); }   // n short beeps (start-up, all clear)

void sendToServer(bool event, Level prev);      // defined in section 7

void setLevel(Level next) {
  if (next == level) return;
  Level prev = level;
  level = next;
  Serial.printf("[ALERT] %s -> %s  (CO %.1f ppm, %.1f C)\n", levelName(prev), levelName(next), coPpm, tempC);
  if (next == LVL_DANGER) muteUntil = 0;        // escalation always un-mutes
  if (next == LVL_NORMAL) { muteUntil = 0; chirp(2); }   // two short beeps = all clear
  sendToServer(true, prev);                     // level changes go out at once
}

// Beep pattern on a millis() timer - never blocks.
//   danger : 250 ms on / 250 ms off      warning : 200 ms beep every 2 s
//   chirps : short 80 ms beeps            test    : danger pattern for 3 s
void updateBuzzer(uint32_t now) {
  bool on = false;
  if (chirpsLeft) {
    if (now - chirpStart >= 200) { chirpStart = now; chirpsLeft--; }
    on = chirpsLeft && now - chirpStart < 80;
  } else if ((int32_t)(testUntil - now) > 0) {
    on = (now / DANGER_BEEP_MS) % 2 == 0;
  } else if (!muted()) {
    if (level == LVL_DANGER)       on = (now / DANGER_BEEP_MS) % 2 == 0;
    else if (level == LVL_WARNING) on = now % WARN_PERIOD_MS < WARN_BEEP_MS;
  }
  if (on) buzzerOn(); else buzzerOff();
}

void updateLed(uint32_t now) {
  if (level == LVL_DANGER)        setLed((now / 250) % 2 ? 80 : 0, 0, 0);   // red flash
  else if (portalActive)          setLed(40, 0, 40);                        // purple: setup hotspot on
  else if (!mq7Ready)             setLed(0, 0, (now / 500) % 2 ? 30 : 0);  // blue blink: warming up / no sensor
  else if (level == LVL_WARNING)  setLed(60, 30, 0);                        // amber
  else                            setLed(0, WiFi.isConnected() ? 15 : 0, WiFi.isConnected() ? 0 : 15);
}

// One MQ-7 reading -> ppm -> filtered -> alarm decision.
void sampleMq7(uint32_t now) {
  uint8_t f;
  if (simActive) {                              // value from the simulator, same path from here on
    f = simConnected ? 0 : 1;
  } else {
    if (now - bootMs < MQ7_WARMUP_MS) { mq7Ready = false; return; }
    if (!heaterReadWindow) return;
    coPinMv = readAnalog();
    coMv = coPinMv * ADC_DIVIDER_RATIO;
    f = faultFromPin(coPinMv);
  }
  if (f != mq7Fault) {
    mq7Fault = f;
    if (f == 1)      Serial.printf("[MQ7] FAULT: no signal (%.0f mV) - CO alarm paused, check AO/VCC wiring\n", coPinMv);
    else if (f == 2) Serial.printf("[MQ7] OVER RANGE: ADC at full scale (%.0f mV) - treated as DANGER\n", coPinMv);
    else             Serial.println(F("[MQ7] signal OK"));
  }
  if (f == 1) {                                 // never alarm on an unplugged sensor (heat still counts)
    mq7Ready = false; coPpm = NAN; upCount = 0;
    setLevel(heatAlert ? LVL_WARNING : LVL_NORMAL);
    return;
  }
  if (f == 2) {
    if (r0 <= 0) { mq7Ready = false; return; }                 // clipped before calibration = wiring problem
    coRaw = coPpm = lim.dangerPpm; mq7Ready = true;            // FAIL-SAFE: off the scale = danger
    setLevel(LVL_DANGER);
    return;
  }
  if (simActive) {
    coRaw = simCo * (1.0f + random(-20, 21) / 1000.0f);        // +-2 % noise, like a real sensor
  } else {
    if (r0 <= 0 && !calibrateR0()) { mq7Ready = false; return; } // first boot: auto-calibrate in clean air
    rsR0 = mvToRs(coMv) / r0;
    coRaw = ratioToPpm(rsR0);
  }
  coPpm = isnan(coPpm) ? coRaw : 0.3f * coRaw + 0.7f * coPpm;  // exponential moving average
  mq7Ready = true;
  coMin = isnan(coMin) ? coPpm : min(coMin, coPpm);
  coMax = isnan(coMax) ? coPpm : max(coMax, coPpm);

  // going UP needs ESCALATE_SAMPLES readings in a row (rejects one-off spikes); going down is immediate
  Level next = isAlarm(coPpm, level, heatAlert);
  if (next > level && ++upCount < ESCALATE_SAMPLES) return;
  upCount = 0;
  setLevel(next);
}

// =====================================================================
//  6. LOCAL STORAGE (LittleFS)
// =====================================================================
void setupStorage() {
  fsOk = LittleFS.begin(true);                  // formats on first use
  if (fsOk && !LittleFS.exists(LOG_DIR)) LittleFS.mkdir(LOG_DIR);
  outboxHasData = fsOk && LittleFS.exists(OUTBOX_PATH);
  Serial.printf("[FS] LittleFS %s, %u/%u bytes used\n", fsOk ? "OK" : "FAILED",
                fsOk ? (unsigned)LittleFS.usedBytes() : 0, fsOk ? (unsigned)LittleFS.totalBytes() : 0);
}

String today() {                                // daily file name part
  String d = localTime("%Y-%m-%d");
  return d.length() ? d : String("unsynced");
}

// Keep at most LOG_KEEP_DAYS daily files, and delete the oldest when flash runs low.
void deleteOldDays() {
  std::vector<String> names;
  File dir = LittleFS.open(LOG_DIR);
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) names.push_back(String(f.name()));
  dir.close();
  std::sort(names.begin(), names.end());       // YYYY-MM-DD sorts by date ("unsynced" sorts last)
  size_t i = 0;
  while (i < names.size() &&
         (names.size() - i > LOG_KEEP_DAYS || LittleFS.totalBytes() - LittleFS.usedBytes() < MIN_FREE_BYTES)) {
    String p = String(LOG_DIR) + "/" + names[i];
    if (names[i] != "unsynced.csv") { LittleFS.remove(p); Serial.printf("[FS] deleted old log %s\n", p.c_str()); }
    i++;
  }
}

// One CSV line per minute: local time, CO, temperature, humidity, level, sensor state.
void logToFlash() {
  if (!fsOk) return;
  String path = String(LOG_DIR) + "/" + today() + ".csv";
  bool isNew = !LittleFS.exists(path);
  if (isNew) deleteOldDays();
  File f = LittleFS.open(path, "a");
  if (!f) return;
  if (isNew) f.println(F("time,co_ppm,temp_c,humidity,level,sensor"));
  f.printf("%s,%.1f,%.1f,%.1f,%s,%s\n", localTime("%H:%M:%S").c_str(), mq7Ready ? coPpm : -1.0f,
           tempC, hum, levelName(level), faultName(mq7Fault));
  f.close();
}

// Readings that could not be sent: one line each, "<crc32> <json>".
void outboxAdd(const String& json) {
  if (!fsOk) return;
  File chk = LittleFS.open(OUTBOX_PATH, "r");
  size_t size = chk ? chk.size() : 0;
  if (chk) chk.close();
  if (size + json.length() > OUTBOX_MAX_BYTES) { Serial.println(F("[FS] outbox full - reading kept only in the daily log")); return; }
  File f = LittleFS.open(OUTBOX_PATH, "a");
  if (!f) return;
  f.printf("%08lx ", (unsigned long)crc32(json));
  f.print(json); f.print('\n');
  f.close();
  outboxHasData = true;
  savedLocal++;
}

bool httpPost(const char* path, const String& body, String* reply = nullptr);   // section 7

// Uploads the oldest DRAIN_BATCH lines as one batch, then removes them from the file.
void drainOutbox() {
  File f = LittleFS.open(OUTBOX_PATH, "r");
  if (!f) { outboxHasData = false; return; }
  String body = String("{\"device_id\":\"") + DEVICE_ID + "\",\"readings\":[";
  int n = 0;
  while (f.available() && n < DRAIN_BATCH) {
    String line = f.readStringUntil('\n');
    if (line.length() < 10) continue;
    String js = line.substring(9);
    if (strtoul(line.substring(0, 8).c_str(), nullptr, 16) != crc32(js)) { badLines++; continue; }   // damaged line
    body += (n ? "," : ""); body += js; n++;
  }
  if (n > 0) {
    body += "]}";
    String reply;
    if (!httpPost("/api/readings/batch", body, &reply)) { f.close(); return; }   // keep it for later
    drained += n;
  }
  // copy what is left to a new file
  File rest = LittleFS.open(OUTBOX_TMP, "w");
  uint8_t buf[256];
  while (f.available()) { size_t k = f.read(buf, sizeof(buf)); rest.write(buf, k); }
  size_t left = rest.size();
  rest.close(); f.close();
  LittleFS.remove(OUTBOX_PATH);
  if (left) LittleFS.rename(OUTBOX_TMP, OUTBOX_PATH); else LittleFS.remove(OUTBOX_TMP);
  outboxHasData = left > 0;
  if (!outboxHasData) Serial.printf("[FS] outbox uploaded (%lu readings so far)\n", (unsigned long)drained);
}

// =====================================================================
//  7. NETWORK  (server discovery, HTTP, MQTT)
// =====================================================================
void saveServerUrl(String url) {
  url.trim();
  while (url.endsWith("/")) url.remove(url.length() - 1);
  if (!url.startsWith("http")) return;
  serverUrl = url;
  prefs.putString("server", url);
}

// UDP broadcast "SAFIAIR_DISCOVER" -> the server answers "SAFIAIR_SERVER <port>".
bool discoverServer() {
  if (!WiFi.isConnected()) return false;
  udp.begin(0);
  udp.beginPacket(IPAddress(255, 255, 255, 255), DISCOVERY_PORT);
  udp.print("SAFIAIR_DISCOVER");
  udp.endPacket();
  uint32_t t0 = millis();
  bool found = false;
  while (millis() - t0 < 1500 && !found) {
    if (udp.parsePacket()) {
      char buf[48] = {0};
      udp.read(buf, sizeof(buf) - 1);
      int port = 0;
      if (sscanf(buf, "SAFIAIR_SERVER %d", &port) == 1 && port > 0) {
        saveServerUrl("http://" + udp.remoteIP().toString() + ":" + String(port));
        found = true;
      }
    }
    delay(10);
  }
  udp.stop();
  Serial.printf("[NET] server discovery: %s\n", found ? serverUrl.c_str() : "no answer, keeping saved address");
  return found;
}

bool httpPost(const char* path, const String& body, String* reply) {
  if (!WiFi.isConnected()) return false;
  HTTPClient http;
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(serverUrl + path)) return false;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", apiKey);
  int code = http.POST(body);
  bool ok = code >= 200 && code < 300;
  if (ok) {
    String r = http.getString();
    if (reply) *reply = r;
    JsonDocument d;                             // every reply carries the current limits
    if (!deserializeJson(d, r)) {
      updateLimitsFrom(d["limits"]);
      if (d["inject"].is<JsonObjectConst>()) startInjection(d["inject"]);   // simulator, when MQTT is down
      else if (d["inject_stop"] | false) stopInjection("simulator");
    }
  }
  http.end();
  if (ok) sendFails = 0;
  else if (++sendFails >= MAX_SEND_FAILS) { sendFails = 0; discoverServer(); }   // self-healing
  return ok;
}

void buildTopics() {
  String base = topicBase + "/" + DEVICE_ID;
  tTele = base + "/telemetry"; tAlert = base + "/alert"; tStatus = base + "/status";
  tCmd = base + "/cmd"; tLimits = base + "/limits";
}

void runCommand(String cmd) {
  cmd.trim(); cmd.toLowerCase();
  Serial.printf("[CMD] %s\n", cmd.c_str());
  if (cmd == "silence")        { muteUntil = millis() + MUTE_MS; testUntil = 0; Serial.println(F("[ALARM] silenced for 2 min")); }
  else if (cmd == "test")      { testUntil = millis() + TEST_MS; Serial.println(F("[ALARM] test sound (3 s)")); }
  else if (cmd == "calibrate") calibrateR0();
  else if (cmd == "clear_queue" && fsOk) { LittleFS.remove(OUTBOX_PATH); outboxHasData = false; Serial.println(F("[FS] outbox cleared")); }
}

void mqttCallback(char* topic, byte* payload, unsigned int len) {
  String msg; msg.reserve(len);
  for (unsigned i = 0; i < len; i++) msg += (char)payload[i];
  if (String(topic) == tLimits) {               // retained by the server -> arrives on every connect
    JsonDocument d;
    if (!deserializeJson(d, msg)) updateLimitsFrom(d.as<JsonVariantConst>());
  } else if (msg.startsWith("{")) {             // JSON command from the simulator
    JsonDocument d;
    if (deserializeJson(d, msg)) return;
    String cmd = d["cmd"] | "";
    if (cmd == "inject") startInjection(d.as<JsonVariantConst>());
    else if (cmd == "inject_off") stopInjection("simulator");
    else runCommand(cmd);
  } else {
    runCommand(msg);
  }
}

bool mqttEnsure() {
  static uint32_t lastTry = 0;
  if (!WiFi.isConnected()) return false;
  if (mqtt.connected()) return true;
  if (lastTry && millis() - lastTry < 10000UL) return false;   // retry gate
  lastTry = millis();
  String cid = String(DEVICE_ID) + "-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  bool ok = mqtt.connect(cid.c_str(), MQTT_USER[0] ? MQTT_USER : nullptr, MQTT_PASS[0] ? MQTT_PASS : nullptr,
                         tStatus.c_str(), 0, true, "offline");  // last will: "offline"
  if (ok) {
    mqtt.publish(tStatus.c_str(), "online", true);
    mqtt.subscribe(tCmd.c_str());
    mqtt.subscribe(tLimits.c_str());
    Serial.println(F("[MQTT] connected"));
  }
  return ok;
}

void addNum(JsonDocument& d, const char* k, float v, int dec = 2) {
  if (isnan(v)) d[k] = nullptr; else d[k] = serialized(String(v, dec));
}

uint32_t nextSeq() {                            // unique per device, survives restarts
  uint32_t s = seq++;
  if (seq >= seqCeiling) { seqCeiling = seq + 50; prefs.putUInt("seq", seqCeiling); }   // 1 flash write per 50
  return s;
}

String buildJson(uint32_t s, bool event, Level prev, const char* via) {
  JsonDocument d;
  d["device_id"] = DEVICE_ID; d["fw"] = FW_VERSION;
  d["seq"] = s; d["ts"] = timestamp(); d["uptime_s"] = (millis() - bootMs) / 1000;
  addNum(d, "co_ppm", mq7Ready ? coPpm : NAN);
  addNum(d, "co_ppm_min", mq7Ready ? coMin : NAN); addNum(d, "co_ppm_max", mq7Ready ? coMax : NAN);
  addNum(d, "co_mv", coMv, 0); addNum(d, "rs_r0", rsR0, 3);
  d["co_adc"] = coAdc; d["sensor_fault"] = faultName(mq7Fault);
  addNum(d, "temp_c", tempC, 1); addNum(d, "humidity", hum, 1); addNum(d, "heat_index", heatIdx, 1);
  d["level"] = levelName(level);
  if (event) { d["event"] = "level_change"; d["prev_level"] = levelName(prev); }
  d["heat_alert"] = heatAlert; d["dht_ok"] = dhtOk; d["mq7_ready"] = mq7Ready;
  d["simulated"] = simActive;
  d["rssi"] = WiFi.isConnected() ? WiFi.RSSI() : 0;
  d["heap_free"] = ESP.getFreeHeap();
  d["fs_used"] = fsOk ? (uint32_t)LittleFS.usedBytes() : 0;
  d["via"] = via;
  String out; serializeJson(d, out);
  return out;
}

// MQTT first, HTTP if the broker is down, the flash outbox if both fail.
void sendToServer(bool event, Level prev) {
  uint32_t s = nextSeq();
  bool sent = false;
  if (mqttEnsure()) {
    String js = buildJson(s, event, prev, "mqtt");
    sent = mqtt.publish(tTele.c_str(), js.c_str());
    if (event) mqtt.publish(tAlert.c_str(), js.c_str());
    if (sent) sentMqtt++;
  }
  if (!sent && httpPost("/api/readings", buildJson(s, event, prev, "http"))) { sentHttp++; sent = true; }
  if (!sent) outboxAdd(buildJson(s, event, prev, "buffer"));
  if (!event) { coMin = coMax = NAN; }          // start a new min/max window
}

// =====================================================================
//  8. WI-FI SETUP HOTSPOT + BUTTON + SERIAL
// =====================================================================
WiFiManagerParameter* pServer = nullptr;
WiFiManagerParameter* pKey = nullptr;
WiFiManagerParameter* pTopic = nullptr;

void onPortalSave() {                           // "Save" pressed on the setup page
  String key = pKey->getValue(), topic = pTopic->getValue();
  saveServerUrl(pServer->getValue());
  key.trim(); topic.trim();
  if (key.length()) { apiKey = key; prefs.putString("key", key); }
  if (topic.length() && topic != topicBase) {
    topicBase = topic; prefs.putString("topic", topic);
    buildTopics(); mqtt.disconnect();          // reconnect with the new topics
  }
  Serial.printf("[SETUP] saved: server=%s topic=%s\n", serverUrl.c_str(), topicBase.c_str());
}

void startPortal() {
  if (wm.getConfigPortalActive()) return;
  wm.startConfigPortal(apName.c_str(), PORTAL_AP_PASS);
  portalActive = true; portalStart = millis();
  Serial.printf("[SETUP] hotspot ON: join \"%s\" (password %s), then open 192.168.4.1\n", apName.c_str(), PORTAL_AP_PASS);
}

void setupWifi() {
  char suffix[5]; snprintf(suffix, sizeof(suffix), "%04X", (unsigned)((ESP.getEfuseMac() >> 32) & 0xFFFF));
  apName = String("Safi-Air-") + suffix;
  static char bServer[96], bKey[64], bTopic[64];
  strlcpy(bServer, serverUrl.c_str(), sizeof(bServer));
  strlcpy(bKey, apiKey.c_str(), sizeof(bKey));
  strlcpy(bTopic, topicBase.c_str(), sizeof(bTopic));
  pServer = new WiFiManagerParameter("server", "Server URL (found automatically; only change if needed)", bServer, 95);
  pKey    = new WiFiManagerParameter("apikey", "API key", bKey, 63);
  pTopic  = new WiFiManagerParameter("topic", "MQTT topic base", bTopic, 63);
  wm.addParameter(pServer); wm.addParameter(pKey); wm.addParameter(pTopic);
  std::vector<const char*> menu = {"wifi", "info", "restart"};
  wm.setMenu(menu);
  wm.setTitle("Safi-Air Setup");
  wm.setHostname("safi-air");
  wm.setSaveParamsCallback(onPortalSave);
  wm.setConfigPortalBlocking(false);            // the alarm keeps running while the hotspot is open
  wm.setConnectTimeout(WIFI_CONNECT_TIMEOUT_S);
  wm.setWiFiAutoReconnect(true);
  WiFi.mode(WIFI_STA);
  Serial.println(F("[WIFI] trying the saved network..."));
  if (wm.autoConnect(apName.c_str(), PORTAL_AP_PASS)) {
    Serial.printf("[WIFI] connected to %s, IP %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  } else {
    portalActive = true; portalStart = millis();
    Serial.printf("[SETUP] hotspot ON: join \"%s\" (password %s), then open 192.168.4.1\n", apName.c_str(), PORTAL_AP_PASS);
  }
}

// Keeps the setup page alive and closes it after a timeout if a network is saved.
void serviceWifi() {
  static bool wasConnected = false;
  if (wm.getConfigPortalActive()) {
    wm.process();
    if (millis() - portalStart > PORTAL_TIMEOUT_MS && wm.getWiFiIsSaved()) {
      wm.stopConfigPortal();
      WiFi.mode(WIFI_STA); WiFi.begin();
      Serial.println(F("[SETUP] hotspot closed (timeout), retrying the saved network"));
    }
  }
  portalActive = wm.getConfigPortalActive();
  bool conn = WiFi.isConnected();
  if (conn && !wasConnected) {                  // just (re)connected: find the server
    Serial.printf("[WIFI] connected to %s, IP %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    if (!portalActive) WiFi.setSleep(true);     // power: modem sleep
    discoverServer();
  }
  wasConnected = conn;
}

void printStatus() {
  Serial.println(F("---------------- STATUS ----------------"));
  Serial.printf("CO  : %.1f ppm (raw %.1f) ready=%d sensor=%s\n", coPpm, coRaw, mq7Ready, faultName(mq7Fault));
  Serial.printf("ADC : raw %u/4095 | pin %.0f mV | AO %.0f mV (x%.2f) | Rs/R0 %.3f | R0 %.2f kOhm\n",
                coAdc, coPinMv, coMv, ADC_DIVIDER_RATIO, rsR0, r0);
  if (simActive) Serial.printf("SIM : simulator driving the sensors for %lu s more\n", (unsigned long)((simUntil - millis()) / 1000));
  Serial.printf("DHT : %.1f C  %.1f %%RH  heat index %.1f  ok=%d heatAlert=%d\n", tempC, hum, heatIdx, dhtOk, heatAlert);
  Serial.printf("ALRM: %s  muted=%d  buzzer=%s GPIO%d  limits %.0f/%.0f ppm, %.0f C\n", levelName(level), muted(),
                BUZZER_PASSIVE ? "passive" : "active", PIN_BUZZER,
                lim.warnPpm, lim.dangerPpm, lim.heatC);
  Serial.printf("WIFI: %s  SSID=%s  IP=%s  RSSI=%d  hotspot=%s\n", WiFi.isConnected() ? "connected" : "offline",
                WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI(), portalActive ? apName.c_str() : "off");
  Serial.printf("NET : server=%s  MQTT=%d topic=%s/%s\n", serverUrl.c_str(), mqtt.connected(), topicBase.c_str(), DEVICE_ID);
  Serial.printf("SENT: mqtt=%lu http=%lu outbox=%lu uploaded=%lu bad=%lu\n", (unsigned long)sentMqtt,
                (unsigned long)sentHttp, (unsigned long)savedLocal, (unsigned long)drained, (unsigned long)badLines);
  Serial.printf("MEM : heap %lu (min %lu), FS %u/%u bytes, time %s\n", (unsigned long)ESP.getFreeHeap(),
                (unsigned long)ESP.getMinFreeHeap(), fsOk ? (unsigned)LittleFS.usedBytes() : 0,
                fsOk ? (unsigned)LittleFS.totalBytes() : 0, timestamp() ? localTime("%Y-%m-%d %H:%M:%S").c_str() : "not synced");
  Serial.println(F("Keys: s=status c=calibrate t=test sound m=mute x=clear outbox d=find server w=setup hotspot r=forget Wi-Fi"));
}

// One line per send cycle, so problems are easy to spot.
void statusLine() {
  char co[12];
  if (mq7Ready) snprintf(co, sizeof(co), "%.1f", coPpm); else strlcpy(co, faultName(mq7Fault), sizeof(co));
  Serial.printf("%s CO %s ppm | %.1f C | %.0f %%RH | %s | WiFi %d MQTT %d | outbox %d%s\n",
                localTime("%H:%M:%S").c_str(), co, tempC, hum, levelName(level),
                WiFi.isConnected(), mqtt.connected(), outboxHasData, simActive ? " | SIMULATED" : "");
}

// BOOT button: short press = silence (alarming) / test sound (quiet), hold 3 s = setup hotspot.
void checkBootButton() {
  static bool last = HIGH, longDone = false; static uint32_t changed = 0, pressedAt = 0;
  bool b = digitalRead(PIN_BUTTON);
  if (b != last && millis() - changed > 50) {
    changed = millis(); last = b;
    if (b == LOW) { pressedAt = millis(); longDone = false; }
    else if (!longDone && millis() - pressedAt < 1000) runCommand(level > LVL_NORMAL ? "silence" : "test");
  }
  if (last == LOW && !longDone && millis() - pressedAt >= 3000) { longDone = true; startPortal(); }
}

void handleSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 's') printStatus();
    else if (c == 'c') runCommand("calibrate");
    else if (c == 't') runCommand("test");
    else if (c == 'm') runCommand("silence");
    else if (c == 'x') runCommand("clear_queue");
    else if (c == 'd') discoverServer();
    else if (c == 'w') startPortal();
    else if (c == 'r') { Serial.println(F("[WIFI] saved network erased")); wm.resetSettings(); startPortal(); }
  }
}

// =====================================================================
//  9. SETUP - runs once
// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(1500);                                  // time to open the serial monitor
  Serial.println(F("\n=== Safi-Air kitchen CO & smoke detector v" FW_VERSION " ==="));
  setCpuFrequencyMhz(CPU_FREQ_MHZ);             // power: 240 -> 80 MHz
  bootMs = millis();

  pinMode(PIN_BUTTON, INPUT_PULLUP);
  if (BUZZER_PASSIVE) ledcAttach(PIN_BUZZER, BUZZER_FREQ_HZ, 8);
  else { pinMode(PIN_BUZZER, OUTPUT); digitalWrite(PIN_BUZZER, BUZZER_ACTIVE_LOW ? HIGH : LOW); }
  buzzerOn(); delay(100); buzzerOff();          // start-up chirp
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_MQ7_AO, ADC_11db);   // 0 .. ~3.1 V
  dht = new DHT(PIN_DHT, DHT22);                // after the clock change (its timeout depends on it)
  dht->begin();

  // saved settings
  prefs.begin("safiair", false);
  serverUrl = prefs.getString("server", DEFAULT_SERVER_URL);
  apiKey    = prefs.getString("key", API_KEY);
  topicBase = prefs.getString("topic", MQTT_TOPIC_BASE);
  r0        = prefs.getFloat(R0_NVS_KEY, 0);
  seq       = prefs.getUInt("seq", 0);
  seqCeiling = seq + 50; prefs.putUInt("seq", seqCeiling);
  loadLimits();
  buildTopics();
  Serial.printf("[NVS] R0=%.3f next seq=%lu limits %.0f/%.0f ppm\n", r0, (unsigned long)seq, lim.warnPpm, lim.dangerPpm);

  setupStorage();

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(mqttCallback);
  mqtt.setBufferSize(1024);
  mqtt.setSocketTimeout(3);
  mqtt.setKeepAlive(30);

  setupWifi();                                  // saved network, or the setup hotspot
  configTime(0, 0, "pool.ntp.org", "time.google.com");   // UTC; TZ_OFFSET_S is added for display

  Serial.printf("[MQ7] warming up for %lu s...\n", MQ7_WARMUP_MS / 1000);
  printStatus();
}

// =====================================================================
//  10. LOOP - never blocks; every job has its own timer gate
// =====================================================================
void loop() {
  uint32_t now = millis();
  serviceWifi();                                // keep the setup page / reconnects alive
  mqtt.loop();                                  // receive commands and limits
  checkBootButton();
  handleSerial();
  updateHeater(now);
  checkInjection();                             // simulator values time out by themselves
  updateBuzzer(now);                            // beeping runs on a millis() timer
  updateLed(now);

  if (now - lastDht >= DHT_EVERY) { lastDht = now; sampleDht(); }

  if (fsOk && outboxHasData && WiFi.isConnected() && now - lastDrain >= DRAIN_EVERY) {
    lastDrain = now;
    drainOutbox();                              // upload readings saved while offline
  }

  if (now - lastRead < READ_EVERY) { vTaskDelay(1); return; }   // timer gate (1 tick lets the CPU idle)
  lastRead = now;

  // 1 read  ->  2 decide alarm
  sampleMq7(now);

  // 3 send (every 10 s)
  if (now - lastSend >= SEND_EVERY) {
    lastSend = now;
    updateHeatTrend();
    sendToServer(false, level);
    statusLine();                               // 5 one status line per cycle
  }

  // 4 log locally (every minute)
  if (now - lastLog >= LOG_EVERY) { lastLog = now; logToFlash(); }
}
