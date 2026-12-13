/*
 * Buzzer test (stand-alone). Finds out which kind of buzzer you have and plays
 * the same patterns as the main sketch.
 *
 *   ESP32-S3: buzzer + (or module I/O) -> GPIO15, buzzer - -> GND, module VCC -> 3V3
 *   classic ESP32: GPIO25
 *
 * Serial keys:
 *   a  active test: pin HIGH for 1 s   (an ACTIVE buzzer sounds; a passive one only clicks)
 *   p  passive test: 2.7 kHz tone 1 s  (a PASSIVE buzzer sounds)
 *   w  warning pattern 6 s   d  danger pattern 4 s   c  two chirps
 * If your module sounds when the pin is LOW, set BUZZER_ACTIVE_LOW 1 in the main sketch.
 */
#if CONFIG_IDF_TARGET_ESP32S3
  #define PIN_BUZZER 15
#else
  #define PIN_BUZZER 25
#endif

bool passive = false;

void tone_(bool on) {
  if (passive) ledcWriteTone(PIN_BUZZER, on ? 2700 : 0);
  else digitalWrite(PIN_BUZZER, on ? HIGH : LOW);
}

void usePassive(bool p) {
  if (p == passive) return;
  if (p) ledcAttach(PIN_BUZZER, 2700, 8);
  else { ledcDetach(PIN_BUZZER); pinMode(PIN_BUZZER, OUTPUT); }
  passive = p;
}

void pattern(uint32_t onMs, uint32_t periodMs, uint32_t totalMs) {
  uint32_t t0 = millis();
  while (millis() - t0 < totalMs) {
    tone_((millis() - t0) % periodMs < onMs);
    delay(5);
  }
  tone_(false);
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  Serial.printf("\nBuzzer test on GPIO%d. Keys: a=active test  p=passive test  w=warning  d=danger  c=chirps\n", PIN_BUZZER);
}

void loop() {
  if (!Serial.available()) return;
  char c = Serial.read();
  if (c == 'a') { usePassive(false); Serial.println("active: pin HIGH 1 s"); tone_(true); delay(1000); tone_(false); }
  else if (c == 'p') { usePassive(true); Serial.println("passive: 2.7 kHz 1 s"); tone_(true); delay(1000); tone_(false); }
  else if (c == 'w') { Serial.println("warning pattern"); pattern(200, 2000, 6000); }
  else if (c == 'd') { Serial.println("danger pattern"); pattern(250, 500, 4000); }
  else if (c == 'c') { Serial.println("chirps"); pattern(80, 200, 400); }
}
