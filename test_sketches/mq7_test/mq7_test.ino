/*
 * MQ-7 wiring test (stand-alone). Upload this BEFORE the main sketch to check
 * that the sensor's AO pin reaches the ESP32 ADC with a sensible voltage.
 *
 *   ESP32-S3: AO -> GPIO4 (through a 10k/20k divider)   VCC -> 5V   GND -> GND
 *   classic ESP32: AO -> GPIO34
 *
 * Every 500 ms it prints the raw 12-bit value (0..4095), the millivolts at the pin,
 * and a verdict. Clean air on a warmed-up module: roughly 300-1500 mV at AO.
 */
#if CONFIG_IDF_TARGET_ESP32S3
  #define PIN_MQ7_AO 4
#else
  #define PIN_MQ7_AO 34
#endif
#define DIVIDER_RATIO 1.0f   // 1.5 with the 10k/20k divider, 1.0 when AO is wired straight

void setup() {
  Serial.begin(115200);
  delay(1500);
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_MQ7_AO, ADC_11db);
  Serial.println("\nMQ-7 test: raw ADC | pin mV | AO mV | verdict   (heater needs ~60 s to warm up)");
}

void loop() {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) { sum += analogReadMilliVolts(PIN_MQ7_AO); delayMicroseconds(500); }
  float pinMv = sum / 16.0f;
  int raw = analogRead(PIN_MQ7_AO);
  const char* verdict = pinMv < 200  ? "NO SIGNAL - AO not connected or module unpowered"
                      : pinMv > 3050 ? "CLIPPING - fit the voltage divider"
                      : "OK";
  Serial.printf("%4d/4095 | %6.0f mV | %6.0f mV | %s  (%lus)\n", raw, pinMv, pinMv * DIVIDER_RATIO, verdict, millis() / 1000);
  delay(500);
}
