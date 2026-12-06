/*
 * =====================================================================
 *  CIC 3350 - End-to-End IoT CO / Smoke Detection System
 *  Board   : ESP32-S3 (Arduino-ESP32 core 3.x)
 *  Sensors : MQ-7 (carbon monoxide, analog)  +  DHT22 (temperature/humidity)
 *  Alert   : DFPlayer Mini voice/siren, on-board RGB LED, cloud alert
 *  Storage : LittleFS ring buffer on internal flash (no SD card needed)
 *  Cloud   : MQTT (live telemetry + alerts + commands)
 *            HTTP REST (fallback + batch upload of buffered data)
 *
 *  Architecture (two FreeRTOS tasks so the alarm never waits on the network):
 *    loop()      core 1 : sample sensors -> filter -> classify -> sound alarm
 *                         every 10 s pushes an aggregated Record into a queue
 *    netTask()   core 0 : Record -> MQTT  (if broker connected)
 *                                -> HTTP  (if MQTT down but Wi-Fi up)
 *                                -> LittleFS (if offline; CRC-checked lines)
 *                         drains LittleFS to /api/readings/batch when back online
 *
 *  Libraries: DFRobotDFPlayerMini, DHT sensor library (Adafruit),
 *             PubSubClient (Nick O'Leary), ArduinoJson 7.x
 *  Settings : Tools > USB CDC On Boot: Enabled
 *             Tools > Partition Scheme: one that includes SPIFFS (used by LittleFS)
 * =====================================================================
 */
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>      // tzapu WiFiManager: hotspot + captive setup page
#include <HTTPClient.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <DHT.h>
#include <DFRobotDFPlayerMini.h>
#include <time.h>
#include "config.h"

#include "types.h"

static const char* levelName(uint8_t l) {
  return l == LVL_DANGER ? "danger" : (l == LVL_WARNING ? "warning" : "normal");
}

// ---------------------------------------------------------------------
//  Globals
// ---------------------------------------------------------------------
// Created in setup() AFTER the CPU clock change: the library sizes its timeout
// (with interrupts disabled) from the clock speed at construction time.
DHT* dht = nullptr;
HardwareSerial dfSerial(1);
DFRobotDFPlayerMini df;
WiFiClient mqttNet;
PubSubClient mqtt(mqttNet);
Preferences prefsCore;   // used only by loop()  (namespace "core")
Preferences prefsNet;    // used only by netTask (namespace "queue")

QueueHandle_t recordQueue;

bool dfOk = false, fsOk = false;
float r0 = 0;                       // MQ-7 sensor resistance in clean air (kOhm)
float coEma = NAN, coRaw = 0, coMv = 0, coPinMv = 0, rsR0 = 0;
uint16_t coAdc = 0;                 // raw 12-bit ADC count (0..4095)
uint8_t mq7Fault = 0;               // 0 ok, 1 no signal, 2 ADC saturated
float tempC = NAN, hum = NAN, heatIdx = NAN;
bool dhtOk = false, mq7Ready = false, heatAlert = false;
float tempHistory[12];              // one value per 10 s -> 2 minutes
uint8_t tempHistN = 0, tempHistI = 0;

float winSum = 0, winMin = 1e9, winMax = -1e9;
uint16_t winN = 0;

Level level = LVL_NORMAL;
uint32_t seq = 0, seqCeiling = 0;
uint32_t bootMs, lastSample = 0, lastDht = 0, lastReport = 0, lastAlarmPlay = 0, muteUntil = 0;
uint32_t droppedRecords = 0;

// commands raised by MQTT / serial, executed in loop()
volatile bool cmdSilence = false, cmdTest = false, cmdCalibrate = false, cmdClearQueue = false;

// ---- Wi-Fi hotspot setup (WiFiManager) ----
WiFiManager wm;
Preferences prefsCfg;                 // namespace "cfg": server URL, API key, topic base
String cfgApiBase, cfgApiKey, cfgTopicBase, apName;
WiFiManagerParameter* pServer = nullptr;
WiFiManagerParameter* pKey = nullptr;
WiFiManagerParameter* pTopic = nullptr;
volatile bool cmdPortal = false, cmdWifiReset = false, portalActive = false;
uint32_t portalStart = 0;

// network-task statistics (shown on serial + sent to cloud)
volatile uint32_t sentMqtt = 0, sentHttp = 0, savedLocal = 0, drainedRecords = 0, corruptLines = 0;
String topicTele, topicAlert, topicStatus, topicCmd;
const char* Q_CUR = "/q.log";
const char* Q_OLD = "/q.old";

// ---------------------------------------------------------------------
//  Small helpers
// ---------------------------------------------------------------------
static uint32_t crc32(const uint8_t* d, size_t n) {
  uint32_t c = 0xFFFFFFFF;
  while (n--) {
    c ^= *d++;
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ ((c & 1) ? 0xEDB88320UL : 0);
  }
  return ~c;
}
static uint32_t crc32(const String& s) { return crc32((const uint8_t*)s.c_str(), s.length()); }

static uint32_t nowEpoch() {
  time_t t = time(nullptr);
  return t > 1700000000 ? (uint32_t)t : 0;   // 0 = clock not synced yet
}

static void setLed(uint8_t r, uint8_t g, uint8_t b) {
#ifdef RGB_BUILTIN
  rgbLedWrite(RGB_BUILTIN, r, g, b);
#endif
}

// =====================================================================
//  MQ-7  (edge preprocessing: trimmed mean -> Rs -> ppm -> EMA)
// =====================================================================
// The ESP32-S3 ADC is 12-bit: analogRead() gives 0..4095 (not 0..1023 like an Uno).
// analogReadMilliVolts() converts that to calibrated millivolts at the pin
// (0..~3100 mV at 11 dB attenuation) using the chip's factory eFuse calibration,
// which is more accurate than raw*3300/4095 because the ESP32 ADC is non-linear.
static float readMq7Millivolts() {
  uint32_t v[MQ7_SAMPLES];
  for (int i = 0; i < MQ7_SAMPLES; i++) { v[i] = analogReadMilliVolts(PIN_MQ7_AO); delayMicroseconds(500); }
  coAdc = analogRead(PIN_MQ7_AO);                // raw 0..4095, for display/diagnostics
  // insertion sort, then drop the 3 lowest and 3 highest (spike rejection)
  for (int i = 1; i < MQ7_SAMPLES; i++) {
    uint32_t k = v[i]; int j = i - 1;
    while (j >= 0 && v[j] > k) { v[j + 1] = v[j]; j--; }
    v[j + 1] = k;
  }
  uint32_t sum = 0; int n = 0;
  for (int i = 3; i < MQ7_SAMPLES - 3; i++) { sum += v[i]; n++; }
  coPinMv = (float)sum / n;                      // millivolts at GPIO4
  return coPinMv * ADC_DIVIDER_RATIO;            // millivolts at the module's AO pin
}

// 0 = ok, 1 = no signal (sensor unplugged / AO not wired), 2 = ADC saturated (AO > ~3.1 V: add the divider)
static uint8_t mq7FaultFromPin(float pinMv) {
  if (pinMv < MQ7_MIN_PIN_MV) return 1;
  if (pinMv > MQ7_MAX_PIN_MV) return 2;
  return 0;
}
static const char* faultName(uint8_t f) { return f == 1 ? "no_signal" : (f == 2 ? "adc_saturated" : "ok"); }

static float mvToRs(float mv) {               // kOhm
  float v = mv / 1000.0f;
  v = constrain(v, 0.01f, MQ7_VC - 0.01f);
  return MQ7_RL_KOHM * (MQ7_VC - v) / v;
}

static float ratioToPpm(float ratio) {
  if (ratio <= 0) return 0;
  float ppm = MQ7_CURVE_A * powf(ratio, MQ7_CURVE_B);
  return constrain(ppm, 0.0f, 2000.0f);
}

// Calibrate in clean air. Refuses (keeps the old R0) if the signal is missing,
// saturated or unstable, so noise on an unplugged pin can never become the baseline.
static bool calibrateR0() {
  Serial.println(F("[MQ7] Calibrating R0 - keep the sensor in CLEAN air..."));
  setLed(0, 0, 40);
  float sumRs = 0, minMv = 1e9, maxMv = 0;
  for (int i = 0; i < 40; i++) {
    float mv = readMq7Millivolts();
    sumRs += mvToRs(mv);
    minMv = min(minMv, coPinMv); maxMv = max(maxMv, coPinMv);
    delay(100);
  }
  uint8_t fault = mq7FaultFromPin((minMv + maxMv) / 2);
  if (fault) {
    Serial.printf("[MQ7] Calibration REFUSED: %s (GPIO4 %.0f-%.0f mV, raw ADC %u/4095). Check wiring.\n",
                  faultName(fault), minMv, maxMv, coAdc);
    return false;
  }
  if (maxMv - minMv > 150) {
    Serial.printf("[MQ7] Calibration REFUSED: signal unstable (%.0f-%.0f mV). Let the heater warm up and retry ('c').\n", minMv, maxMv);
    return false;
  }
  r0 = (sumRs / 40.0f) / MQ7_CLEAN_AIR_RATIO;
  prefsCore.putFloat(R0_NVS_KEY, r0);
  coEma = NAN;
  Serial.printf("[MQ7] R0 = %.3f kOhm at %.0f mV on GPIO4 (raw %u/4095), saved\n", r0, (minMv + maxMv) / 2, coAdc);
  return true;
}

// ---- optional heater cycling (only if a MOSFET drives the heater) ----
// MQ-7 datasheet: 60 s at 5.0 V (clean), 90 s at 1.4 V (measure at the end).
static bool heaterReadWindow = true;
static void updateHeater(uint32_t now) {
  if (PIN_MQ7_HEATER < 0) { heaterReadWindow = true; return; }
  static uint32_t phaseStart = 0; static bool high = true; static bool init = false;
  if (!init) { ledcAttach(PIN_MQ7_HEATER, 1000, 8); ledcWrite(PIN_MQ7_HEATER, 255); phaseStart = now; init = true; }
  if (high && now - phaseStart >= 60000UL) { high = false; phaseStart = now; ledcWrite(PIN_MQ7_HEATER, 71); }   // 1.4/5*255
  else if (!high && now - phaseStart >= 90000UL) { high = true; phaseStart = now; ledcWrite(PIN_MQ7_HEATER, 255); }
  heaterReadWindow = !high && (now - phaseStart >= 80000UL);   // last 10 s of the low phase
}

// =====================================================================
//  Alarm logic
// =====================================================================
static Level classify(float ppm, Level cur, bool heat) {
  Level l = LVL_NORMAL;
  if (ppm >= CO_DANGER_PPM || (cur == LVL_DANGER && ppm >= CO_DANGER_PPM - CO_HYST_PPM)) l = LVL_DANGER;
  else if (ppm >= CO_WARN_PPM || (cur >= LVL_WARNING && ppm >= CO_WARN_PPM - CO_HYST_PPM)) l = LVL_WARNING;
  if (heat && l < LVL_WARNING) l = LVL_WARNING;   // sensor fusion: fast heat rise = possible fire
  return l;
}

static bool dfBusy() { return PIN_DF_BUSY >= 0 && digitalRead(PIN_DF_BUSY) == LOW; }

static void playTrack(uint8_t track) {
  if (!dfOk) return;
  df.playMp3Folder(track);
  lastAlarmPlay = millis();
}

static bool muted() { return muteUntil && (int32_t)(millis() - muteUntil) < 0; }

static void enqueueRecord(bool event, uint8_t prevLevel);

static void onLevelChange(Level prev, Level now) {
  Serial.printf("[ALERT] %s -> %s  (CO %.1f ppm, T %.1f C)\n", levelName(prev), levelName(now), coEma, tempC);
  if (now > prev) {
    if (now == LVL_DANGER) muteUntil = 0;          // escalation always un-mutes
    if (!muted()) playTrack(now == LVL_DANGER ? TRACK_DANGER : TRACK_WARNING);
  } else if (now == LVL_NORMAL) {
    muteUntil = 0;
    playTrack(TRACK_CLEAR);
  }
  enqueueRecord(true, prev);                      // event record goes out immediately
}

static void updateAlarm(uint32_t now) {
  if (level == LVL_NORMAL || muted() || !dfOk) return;
  uint32_t every = level == LVL_DANGER ? DANGER_REPEAT_MS : WARN_REPEAT_MS;
  if (now - lastAlarmPlay >= every && !dfBusy()) playTrack(level == LVL_DANGER ? TRACK_DANGER : TRACK_WARNING);
}

static void updateLed(uint32_t now) {
  if (level == LVL_DANGER)      setLed((now / 250) % 2 ? 80 : 0, 0, 0);        // danger always wins
  else if (portalActive)        setLed(40, 0, 40);                             // purple: Wi-Fi setup hotspot on
  else if (!mq7Ready)           setLed(0, 0, (now / 500) % 2 ? 30 : 0);       // blue blink: warming up
  else if (level == LVL_WARNING) setLed(60, 30, 0);                            // amber
  else                          setLed(0, WiFi.isConnected() ? 15 : 0, WiFi.isConnected() ? 0 : 15);
}

// =====================================================================
//  Sampling
// =====================================================================
static void sampleMq7(uint32_t now) {
  if (now - bootMs < MQ7_WARMUP_MS) { mq7Ready = false; return; }
  if (!heaterReadWindow) return;                  // hold last value outside the read window

  coMv = readMq7Millivolts();
  uint8_t fault = mq7FaultFromPin(coPinMv);
  if (fault != mq7Fault) {
    mq7Fault = fault;
    if (fault == 1) Serial.printf("[MQ7] SENSOR FAULT: no signal (GPIO4 %.0f mV, raw %u/4095) - CO alarm paused, check wiring\n", coPinMv, coAdc);
    else if (fault == 2) Serial.printf("[MQ7] OVER RANGE: ADC at full scale (GPIO4 %.0f mV, raw %u/4095) - treated as DANGER (fail-safe)\n", coPinMv, coAdc);
    else       Serial.println(F("[MQ7] signal OK"));
  }
  if (fault == 1) { mq7Ready = false; coEma = NAN; return; }   // no signal: never alarm on an unplugged sensor
  if (fault == 2 && r0 > 0) {
    // FAIL-SAFE: a calibrated sensor driving the ADC to full scale means gas far above
    // the measurable range, so treat it as danger instead of ignoring it.
    coRaw = coEma = CO_DANGER_PPM; mq7Ready = true;
    if (level != LVL_DANGER) { Level prev = level; level = LVL_DANGER; onLevelChange(prev, LVL_DANGER); }
    return;
  }
  if (fault == 2) { mq7Ready = false; return; }             // saturated before any calibration: wiring problem

  if (r0 <= 0 && !calibrateR0()) { mq7Ready = false; return; }  // first boot: auto-calibrate (clean air)

  rsR0  = mvToRs(coMv) / r0;
  coRaw = ratioToPpm(rsR0);
  coEma = isnan(coEma) ? coRaw : 0.3f * coRaw + 0.7f * coEma;    // exponential moving average
  mq7Ready = true;

  winSum += coEma; winN++;
  winMin = min(winMin, coEma); winMax = max(winMax, coEma);

  // escalate only after ESCALATE_SAMPLES consecutive readings agree (rejects single spikes);
  // de-escalation follows the hysteresis immediately
  static uint8_t upCount = 0;
  Level next = classify(coEma, level, heatAlert);
  if (next > level) {
    if (++upCount < ESCALATE_SAMPLES) return;
  }
  upCount = 0;
  if (next != level) { Level prev = level; level = next; onLevelChange(prev, next); }
}

static void sampleDht() {
  // back-off: a missing/loose DHT22 blocks for the full timeout each try,
  // so after 3 failures in a row only retry every 30 s
  static uint8_t fails = 0; static uint32_t lastTry = 0;
  if (fails >= 3 && millis() - lastTry < 30000UL) return;
  lastTry = millis();
  float t = dht->readTemperature();
  float h = dht->readHumidity();
  // validation: reject NaN and physically impossible values, keep last good value
  if (isnan(t) || isnan(h) || t < -40 || t > 80 || h < 0 || h > 100) {
    dhtOk = false;
    if (fails < 255 && ++fails == 3) Serial.println(F("[DHT] no response - check DHT22 wiring on GPIO5 (retrying every 30 s)"));
    return;
  }
  fails = 0;
  tempC = t; hum = h; dhtOk = true;
  heatIdx = dht->computeHeatIndex(t, h, false);
}

static void updateHeatTrend() {           // called every REPORT_INTERVAL (10 s)
  if (!dhtOk) return;
  tempHistory[tempHistI] = tempC;
  tempHistI = (tempHistI + 1) % 12;
  if (tempHistN < 12) tempHistN++;
  float oldest = tempHistory[tempHistN < 12 ? 0 : tempHistI];
  float rise = tempC - oldest;
  if (tempC >= HEAT_ALARM_C || rise >= HEAT_RISE_C) heatAlert = true;
  else if (tempC < HEAT_ALARM_C - 3 && rise < HEAT_RISE_C / 2) heatAlert = false;
}

static uint32_t nextSeq() {
  uint32_t s = seq++;
  if (seq >= seqCeiling) { seqCeiling = seq + SEQ_SAVE_STEP; prefsCore.putUInt("seq", seqCeiling); }
  return s;
}

static void enqueueRecord(bool event, uint8_t prevLevel) {
  Record r{};
  r.seq = nextSeq();
  r.ts = nowEpoch();
  r.uptimeS = (millis() - bootMs) / 1000;
  r.coPpm = mq7Ready ? coEma : NAN;
  r.coMin = winN ? winMin : r.coPpm;
  r.coMax = winN ? winMax : r.coPpm;
  r.coMv = coMv; r.rsR0 = rsR0; r.coAdc = coAdc; r.mq7Fault = mq7Fault;
  r.tempC = tempC; r.hum = hum; r.heatIndex = heatIdx;
  r.level = level; r.prevLevel = prevLevel; r.event = event;
  r.heatAlert = heatAlert; r.dhtOk = dhtOk; r.mq7Ready = mq7Ready;
  if (xQueueSend(recordQueue, &r, 0) != pdTRUE) droppedRecords++;
  if (!event) { winSum = 0; winN = 0; winMin = 1e9; winMax = -1e9; }
}

// =====================================================================
//  Network task: MQTT, HTTP, LittleFS buffer
// =====================================================================
static void addNum(JsonDocument& d, const char* k, float v, int dec = 2) {
  if (isnan(v)) d[k] = nullptr; else d[k] = serialized(String(v, dec));
}

static String recordToJson(const Record& r, const char* via) {
  JsonDocument d;
  d["device_id"] = DEVICE_ID;
  d["seq"] = r.seq;
  d["ts"] = r.ts;
  d["uptime_s"] = r.uptimeS;
  addNum(d, "co_ppm", r.coPpm); addNum(d, "co_ppm_min", r.coMin); addNum(d, "co_ppm_max", r.coMax);
  addNum(d, "co_mv", r.coMv, 0); addNum(d, "rs_r0", r.rsR0, 3);
  d["co_adc"] = r.coAdc;
  d["sensor_fault"] = faultName(r.mq7Fault);
  addNum(d, "temp_c", r.tempC, 1); addNum(d, "humidity", r.hum, 1); addNum(d, "heat_index", r.heatIndex, 1);
  d["level"] = levelName(r.level);
  if (r.event) { d["event"] = "level_change"; d["prev_level"] = levelName(r.prevLevel); }
  d["heat_alert"] = r.heatAlert;
  d["dht_ok"] = r.dhtOk;
  d["mq7_ready"] = r.mq7Ready;
  d["rssi"] = WiFi.isConnected() ? WiFi.RSSI() : 0;
  d["heap_free"] = ESP.getFreeHeap();
  d["fs_used"] = fsOk ? (uint32_t)LittleFS.usedBytes() : 0;
  d["via"] = via;
  String out; serializeJson(d, out);
  return out;
}

static bool httpPost(const char* path, const String& body) {
  if (!WiFi.isConnected()) return false;
  HTTPClient http;
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(cfgApiBase + path)) return false;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", cfgApiKey);
  int code = http.POST(body);
  http.end();
  return code >= 200 && code < 300;
}

static void mqttCallback(char* topic, byte* payload, unsigned int len) {
  String cmd; for (unsigned i = 0; i < len; i++) cmd += (char)payload[i];
  cmd.trim(); cmd.toLowerCase();
  Serial.printf("[MQTT] command: %s\n", cmd.c_str());
  if (cmd == "silence") cmdSilence = true;
  else if (cmd == "test") cmdTest = true;
  else if (cmd == "calibrate") cmdCalibrate = true;
  else if (cmd == "clear_queue") cmdClearQueue = true;
}

static bool mqttEnsure() {
  static uint32_t lastTry = 0;
  if (!WiFi.isConnected()) return false;
  if (mqtt.connected()) return true;
  if (lastTry && millis() - lastTry < 5000) return false;
  lastTry = millis();
  String cid = String(DEVICE_ID) + "-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  bool ok = mqtt.connect(cid.c_str(),
                         MQTT_USER[0] ? MQTT_USER : nullptr, MQTT_PASS[0] ? MQTT_PASS : nullptr,
                         topicStatus.c_str(), 0, true, "offline");   // last-will = offline
  if (ok) {
    mqtt.publish(topicStatus.c_str(), "online", true);
    mqtt.subscribe(topicCmd.c_str());
    Serial.println(F("[MQTT] connected"));
  }
  return ok;
}

// ---- LittleFS ring buffer: each line = "<crc32 hex> <json>\n" ----
static size_t fileSize(const char* p) {
  if (!LittleFS.exists(p)) return 0;
  File f = LittleFS.open(p, "r"); size_t s = f.size(); f.close(); return s;
}
static uint32_t queuedBytes() { return fsOk ? fileSize(Q_CUR) + fileSize(Q_OLD) : 0; }

static void rotateQueue() {
  if (LittleFS.exists(Q_OLD)) { LittleFS.remove(Q_OLD); Serial.println(F("[FS] buffer full - oldest block dropped")); }
  LittleFS.rename(Q_CUR, Q_OLD);
  prefsNet.putUInt("off_old", prefsNet.getUInt("off_cur", 0));
  prefsNet.putUInt("off_cur", 0);
}

static void bufferLocally(const String& json) {
  if (!fsOk) return;
  size_t freeB = LittleFS.totalBytes() - LittleFS.usedBytes();
  if (fileSize(Q_CUR) + json.length() + 12 > QUEUE_MAX_BYTES || freeB < 16 * 1024) rotateQueue();
  File f = LittleFS.open(Q_CUR, "a");
  if (!f) return;
  char crc[10]; snprintf(crc, sizeof(crc), "%08lx ", (unsigned long)crc32(json));
  f.print(crc); f.print(json); f.print('\n');
  f.close();
  savedLocal++;
}

// Send up to DRAIN_BATCH lines from one file. Returns false on network failure.
static bool drainFile(const char* path, const char* offKey) {
  if (!LittleFS.exists(path)) return true;
  File f = LittleFS.open(path, "r");
  uint32_t off = prefsNet.getUInt(offKey, 0);
  if (off > f.size()) off = 0;
  f.seek(off);
  String body = String("{\"device_id\":\"") + DEVICE_ID + "\",\"readings\":[";
  int n = 0;
  while (f.available() && n < DRAIN_BATCH) {
    String line = f.readStringUntil('\n');
    if (line.length() < 10) continue;
    String js = line.substring(9);
    if (strtoul(line.substring(0, 8).c_str(), nullptr, 16) != crc32(js)) { corruptLines++; continue; }  // integrity check
    if (n) body += ',';
    body += js; n++;
  }
  uint32_t newOff = f.position();
  bool eof = !f.available();
  f.close();
  if (n > 0) {
    body += "]}";
    if (!httpPost("/api/readings/batch", body)) return false;
    drainedRecords += n;
  }
  if (eof) { LittleFS.remove(path); prefsNet.putUInt(offKey, 0); }
  else prefsNet.putUInt(offKey, newOff);
  return true;
}

static void deliver(const Record& r) {
  // Protocol 1: MQTT (lowest overhead, real-time)
  if (mqttEnsure()) {
    String js = recordToJson(r, "mqtt");
    bool ok = mqtt.publish(topicTele.c_str(), js.c_str());
    if (r.event) mqtt.publish(topicAlert.c_str(), js.c_str());
    if (ok) { sentMqtt++; return; }
  }
  // Protocol 2: HTTP REST (fallback when the broker is unreachable)
  String js = recordToJson(r, "http");
  if (httpPost("/api/readings", js)) { sentHttp++; return; }
  // Offline: store-and-forward in flash
  bufferLocally(recordToJson(r, "buffer"));
}

// =====================================================================
//  Wi-Fi hotspot setup (WiFiManager, non-blocking so the alarm keeps running)
// =====================================================================
static void buildTopics() {
  String base = cfgTopicBase + "/" + DEVICE_ID;
  topicTele = base + "/telemetry"; topicAlert = base + "/alert";
  topicStatus = base + "/status";  topicCmd = base + "/cmd";
}

static void loadCloudConfig() {
  prefsCfg.begin("cfg", false);
  cfgApiBase   = prefsCfg.getString("api", API_BASE_URL);
  cfgApiKey    = prefsCfg.getString("key", API_KEY);
  cfgTopicBase = prefsCfg.getString("topic", MQTT_TOPIC_BASE);
  while (cfgApiBase.endsWith("/")) cfgApiBase.remove(cfgApiBase.length() - 1);
  buildTopics();
}

// called by WiFiManager when the setup page is saved
static void onPortalSave() {
  String api = pServer->getValue(), key = pKey->getValue(), topic = pTopic->getValue();
  api.trim(); key.trim(); topic.trim();
  while (api.endsWith("/")) api.remove(api.length() - 1);
  if (api.startsWith("http")) { cfgApiBase = api; prefsCfg.putString("api", api); }
  if (key.length())           { cfgApiKey = key;  prefsCfg.putString("key", key); }
  if (topic.length() && topic != cfgTopicBase) {
    cfgTopicBase = topic; prefsCfg.putString("topic", topic);
    buildTopics();
    mqtt.disconnect();                          // reconnect with the new topics
  }
  Serial.printf("[SETUP] saved: server=%s topic=%s\n", cfgApiBase.c_str(), cfgTopicBase.c_str());
}

static void startPortal() {
  if (wm.getConfigPortalActive()) return;
  wm.startConfigPortal(apName.c_str(), PORTAL_AP_PASS);
  portalActive = true; portalStart = millis();
  Serial.printf("[SETUP] hotspot ON: join \"%s\" (password %s), page opens or browse to 192.168.4.1\n",
                apName.c_str(), PORTAL_AP_PASS);
}

static void setupWifi() {
  uint64_t mac = ESP.getEfuseMac();
  char suffix[5]; snprintf(suffix, sizeof(suffix), "%04X", (unsigned)((mac >> 32) & 0xFFFF));
  apName = String("CO-Detector-") + suffix;

  static char bufServer[96], bufKey[64], bufTopic[64];
  strlcpy(bufServer, cfgApiBase.c_str(), sizeof(bufServer));
  strlcpy(bufKey, cfgApiKey.c_str(), sizeof(bufKey));
  strlcpy(bufTopic, cfgTopicBase.c_str(), sizeof(bufTopic));
  pServer = new WiFiManagerParameter("server", "Server URL (laptop IP, e.g. http://192.168.100.4:8000)", bufServer, 95);
  pKey    = new WiFiManagerParameter("apikey", "API key", bufKey, 63);
  pTopic  = new WiFiManagerParameter("topic", "MQTT topic base", bufTopic, 63);
  wm.addParameter(pServer);
  wm.addParameter(pKey);
  wm.addParameter(pTopic);

  std::vector<const char*> menu = {"wifi", "info", "restart"};
  wm.setMenu(menu);
  wm.setTitle("CO Detector Setup");
  wm.setHostname("co-detector");
  wm.setSaveParamsCallback(onPortalSave);
  wm.setConfigPortalBlocking(false);
  wm.setConnectTimeout(WIFI_CONNECT_TIMEOUT_S);
  wm.setWiFiAutoReconnect(true);

  WiFi.mode(WIFI_STA);
  Serial.println(F("[WIFI] trying saved network..."));
  if (wm.autoConnect(apName.c_str(), PORTAL_AP_PASS)) {
    Serial.printf("[WIFI] connected to %s, IP %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  } else {                                       // no saved network, or it is unreachable
    portalActive = true; portalStart = millis();
    Serial.printf("[SETUP] hotspot ON: join \"%s\" (password %s), page opens or browse to 192.168.4.1\n",
                  apName.c_str(), PORTAL_AP_PASS);
  }
}

static void serviceWifi() {
  if (cmdWifiReset) {
    cmdWifiReset = false;
    Serial.println(F("[WIFI] saved network erased"));
    wm.resetSettings();
    cmdPortal = true;
  }
  if (cmdPortal) { cmdPortal = false; startPortal(); }

  if (wm.getConfigPortalActive()) {
    if (wm.process()) Serial.printf("[WIFI] connected to %s, IP %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    // close the hotspot after a while if a network is already saved (it keeps retrying it)
    if (millis() - portalStart > PORTAL_TIMEOUT_MS && wm.getWiFiIsSaved()) {
      wm.stopConfigPortal();
      WiFi.mode(WIFI_STA);
      WiFi.begin();
      Serial.println(F("[SETUP] hotspot closed (timeout), retrying saved network"));
    }
  } else if (portalActive) {
    WiFi.setSleep(true);                         // power: back to modem sleep
  }
  portalActive = wm.getConfigPortalActive();
}

static void netTask(void*) {
  uint32_t lastDrain = 0;
  for (;;) {
    serviceWifi();
    mqttEnsure();
    mqtt.loop();

    Record r;
    if (xQueueReceive(recordQueue, &r, pdMS_TO_TICKS(100)) == pdTRUE) deliver(r);

    if (cmdClearQueue && fsOk) {
      LittleFS.remove(Q_CUR); LittleFS.remove(Q_OLD);
      prefsNet.putUInt("off_cur", 0); prefsNet.putUInt("off_old", 0);
      cmdClearQueue = false;
      Serial.println(F("[FS] buffer cleared"));
    }

    // recovery: upload buffered data (oldest first) once the server is reachable
    if (fsOk && WiFi.isConnected() && millis() - lastDrain >= DRAIN_INTERVAL_MS &&
        uxQueueMessagesWaiting(recordQueue) == 0) {
      lastDrain = millis();
      if (drainFile(Q_OLD, "off_old") && !LittleFS.exists(Q_OLD)) drainFile(Q_CUR, "off_cur");
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// =====================================================================
//  User input: BOOT button + serial commands
// =====================================================================
static void printStatus() {
  Serial.println(F("---------------- STATUS ----------------"));
  Serial.printf("CO  : %.1f ppm (unfiltered %.1f) ready=%d fault=%s\n", coEma, coRaw, mq7Ready, faultName(mq7Fault));
  Serial.printf("ADC : raw %u/4095 | GPIO4 %.0f mV | AO %.0f mV (x%.2f divider) | Rs/R0 %.3f | R0 %.2f kOhm\n",
                coAdc, coPinMv, coMv, ADC_DIVIDER_RATIO, rsR0, r0);
  Serial.printf("DHT : %.1f C  %.1f %%RH  HI %.1f  ok=%d heatAlert=%d\n", tempC, hum, heatIdx, dhtOk, heatAlert);
  Serial.printf("LVL : %s  muted=%d  DFPlayer=%d\n", levelName(level), muted(), dfOk);
  Serial.printf("WIFI: %s  SSID=%s  IP=%s  setup hotspot=%s\n", WiFi.isConnected() ? "connected" : "not connected",
                WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), portalActive ? apName.c_str() : "off");
  Serial.printf("CLD : server=%s  topic=%s/%s\n", cfgApiBase.c_str(), cfgTopicBase.c_str(), DEVICE_ID);
  Serial.printf("NET : WiFi=%d RSSI=%d MQTT=%d  sent mqtt=%lu http=%lu buffered=%lu drained=%lu\n",
                WiFi.isConnected(), WiFi.RSSI(), mqtt.connected(), (unsigned long)sentMqtt,
                (unsigned long)sentHttp, (unsigned long)savedLocal, (unsigned long)drainedRecords);
  Serial.printf("MEM : heap %lu / min %lu bytes, flash queue %lu bytes, FS %u/%u, corrupt=%lu dropped=%lu\n",
                (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap(), (unsigned long)queuedBytes(),
                fsOk ? (unsigned)LittleFS.usedBytes() : 0, fsOk ? (unsigned)LittleFS.totalBytes() : 0,
                (unsigned long)corruptLines, (unsigned long)droppedRecords);
  Serial.println(F("Commands: s=status c=calibrate t=test sound m=mute x=clear buffer w=Wi-Fi setup hotspot r=forget Wi-Fi"));
}

static void handleInput() {
  // BOOT button (active LOW):
  //   short press -> silence while alarming, test sound otherwise
  //   hold 3 s    -> open the Wi-Fi setup hotspot
  static bool lastBtn = HIGH, longDone = false; static uint32_t lastChange = 0, pressedAt = 0;
  bool b = digitalRead(PIN_BUTTON);
  if (b != lastBtn && millis() - lastChange > 50) {
    lastChange = millis(); lastBtn = b;
    if (b == LOW) { pressedAt = millis(); longDone = false; }
    else if (!longDone && millis() - pressedAt < 1000) { if (level > LVL_NORMAL) cmdSilence = true; else cmdTest = true; }
  }
  if (lastBtn == LOW && !longDone && millis() - pressedAt >= 3000) { longDone = true; cmdPortal = true; }
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 's') printStatus();
    else if (c == 'c') cmdCalibrate = true;
    else if (c == 't') cmdTest = true;
    else if (c == 'm') cmdSilence = true;
    else if (c == 'x') cmdClearQueue = true;
    else if (c == 'w') cmdPortal = true;
    else if (c == 'r') cmdWifiReset = true;
  }
  if (cmdSilence)   { cmdSilence = false; muteUntil = millis() + MUTE_DURATION_MS; if (dfOk) df.stop(); Serial.println(F("[ALARM] silenced for 2 min")); }
  if (cmdTest)      { cmdTest = false; playTrack(TRACK_DANGER); Serial.println(F("[ALARM] test sound")); }
  if (cmdCalibrate) { cmdCalibrate = false; calibrateR0(); }
}

// =====================================================================
//  Setup / loop
// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println(F("\n=== CO / Smoke Detection System (ESP32-S3) ==="));
  setCpuFrequencyMhz(CPU_FREQ_MHZ);                // power: 240 -> 80 MHz
  bootMs = millis();

  pinMode(PIN_BUTTON, INPUT_PULLUP);
  if (PIN_DF_BUSY >= 0) pinMode(PIN_DF_BUSY, INPUT_PULLUP);
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_MQ7_AO, ADC_11db);   // 0 .. ~3.1 V input range
  dht = new DHT(PIN_DHT, DHT22);
  dht->begin();

  prefsCore.begin("core", false);
  prefsNet.begin("queue", false);
  r0 = prefsCore.getFloat(R0_NVS_KEY, 0);         // new key: old R0 values (calibrated on noise) are ignored
  seq = prefsCore.getUInt("seq", 0);               // resume after the last reserved block
  seqCeiling = seq + SEQ_SAVE_STEP;
  prefsCore.putUInt("seq", seqCeiling);
  Serial.printf("[NVS] R0=%.3f  next seq=%lu\n", r0, (unsigned long)seq);

  fsOk = LittleFS.begin(true);                     // format on first use
  Serial.printf("[FS] LittleFS %s, %u/%u bytes used\n", fsOk ? "OK" : "FAILED",
                fsOk ? (unsigned)LittleFS.usedBytes() : 0, fsOk ? (unsigned)LittleFS.totalBytes() : 0);

  dfSerial.begin(9600, SERIAL_8N1, PIN_DF_RX, PIN_DF_TX);
  dfOk = df.begin(dfSerial, true, true);
  if (dfOk) {
    if (DF_SOURCE_USB) { df.outputDevice(DFPLAYER_DEVICE_U_DISK); delay(300); }
    df.volume(DF_VOLUME); playTrack(TRACK_READY); Serial.println(F("[DF] DFPlayer ready")); }
  else Serial.println(F("[DF] DFPlayer NOT found (check wiring / microSD with mp3 folder). LED + cloud alerts still work."));

  loadCloudConfig();                               // server URL / key / topics (defaults from config.h)
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(mqttCallback);
  mqtt.setBufferSize(1024);
  mqtt.setSocketTimeout(3);
  mqtt.setKeepAlive(30);

  setupWifi();                                     // saved network, or hotspot setup page
  WiFi.setSleep(true);                             // power: modem sleep between beacons
  configTime(0, 0, "pool.ntp.org", "time.google.com");   // UTC; dashboard shows local time

  recordQueue = xQueueCreate(20, sizeof(Record));
  xTaskCreatePinnedToCore(netTask, "net", 8192, nullptr, 1, nullptr, 0);

  Serial.printf("[MQ7] warming up for %lu s...\n", MQ7_WARMUP_MS / 1000);
  printStatus();
}

void loop() {
  uint32_t now = millis();
  handleInput();
  updateHeater(now);
  if (now - lastSample >= SAMPLE_INTERVAL_MS) { lastSample = now; sampleMq7(now); }
  if (now - lastDht >= DHT_INTERVAL_MS)       { lastDht = now; sampleDht(); }
  if (now - lastReport >= REPORT_INTERVAL_MS) {
    lastReport = now;
    updateHeatTrend();
    enqueueRecord(false, level);
    Serial.printf("CO %.1f ppm | %.1f C | %.1f %%RH | %s | WiFi %d MQTT %d\n",
                  coEma, tempC, hum, levelName(level), WiFi.isConnected(), mqtt.connected());
  }
  updateAlarm(now);
  updateLed(now);
  delay(10);                                       // lets the idle task run (lower power)
}
