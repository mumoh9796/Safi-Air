// Shared types. Kept in a header so the Arduino IDE's auto-generated
// function prototypes can see them.
#pragma once
#include <stdint.h>

enum Level : uint8_t { LVL_NORMAL = 0, LVL_WARNING = 1, LVL_DANGER = 2 };

// One aggregated measurement, passed from the sensor loop to the network task.
struct Record {
  uint32_t seq;
  uint32_t ts;          // unix time (0 if NTP not synced yet)
  uint32_t uptimeS;
  float coPpm, coMin, coMax, coMv, rsR0;
  uint16_t coAdc;       // raw 12-bit ADC count 0..4095
  uint8_t mq7Fault;     // 0 ok, 1 no signal, 2 ADC saturated
  float tempC, hum, heatIndex;
  uint8_t level, prevLevel;
  bool event;           // true = sent because the alert level changed
  bool heatAlert, dhtOk, mq7Ready;
};
