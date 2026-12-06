"""Simulated ESP32 device, for testing the cloud side without hardware.

Sends the same JSON as the firmware. Scenario: normal air -> CO leak rises to
warning then danger -> ventilation brings it back down. Also simulates an
offline period whose records are uploaded later as a batch (like LittleFS).

  python simulate_device.py --mode http   --minutes 10      # HTTP only
  python simulate_device.py --mode mqtt                     # MQTT only
  python simulate_device.py --mode mixed  --fast            # both + offline batch, no waiting
"""
import argparse
import json
import math
import random
import time

import requests

p = argparse.ArgumentParser()
p.add_argument("--api", default="http://127.0.0.1:8000")
p.add_argument("--key", default="change-me-device-key")
p.add_argument("--device", default="sim-co-01")
p.add_argument("--mode", choices=["http", "mqtt", "mixed"], default="mixed")
p.add_argument("--minutes", type=float, default=10, help="simulated duration")
p.add_argument("--fast", action="store_true", help="don't sleep; back-date timestamps instead")
p.add_argument("--broker", default="broker.hivemq.com")
p.add_argument("--base", default="meru/cic3350/groupXX")
a = p.parse_args()

mqttc = None
if a.mode in ("mqtt", "mixed"):
    import paho.mqtt.client as mqtt
    try:
        mqttc = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    except AttributeError:
        mqttc = mqtt.Client()
    mqttc.connect(a.broker, 1883, 30)
    mqttc.loop_start()

H = {"X-API-Key": a.key}
steps = int(a.minutes * 6)                          # one record per 10 s
start = time.time() - (steps * 10 if a.fast else 0)
level, buffered, seq = "normal", [], int(time.time()) % 100000 * 10


def co_profile(i):
    x = i / steps
    if x < .3:
        return 2 + random.gauss(0, .4)
    if x < .6:                                       # leak builds up
        return 2 + 140 * ((x - .3) / .3) ** 2 + random.gauss(0, 2)
    return max(1.5, 128 * math.exp(-(x - .6) * 12) + random.gauss(0, 1.5))  # ventilation


def classify(ppm, cur):
    if ppm >= 100 or (cur == "danger" and ppm >= 95):
        return "danger"
    if ppm >= 35 or (cur != "normal" and ppm >= 30):
        return "warning"
    return "normal"


for i in range(steps):
    ts = int(start + i * 10)
    co = max(0.0, co_profile(i))
    temp = 24 + random.gauss(0, .2) + (6 if .45 < i / steps < .6 else 0)
    hum = 55 + random.gauss(0, 1)
    new = classify(co, level)
    rec = {
        "device_id": a.device, "seq": seq, "ts": ts, "uptime_s": i * 10,
        "co_ppm": round(co, 2), "co_ppm_min": round(co * .95, 2), "co_ppm_max": round(co * 1.05, 2),
        "co_mv": round(400 + co * 8), "rs_r0": round((co / 99.042) ** (1 / -1.518), 3) if co > 0 else None,
        "temp_c": round(temp, 1), "humidity": round(hum, 1), "heat_index": round(temp, 1),
        "level": new, "heat_alert": False, "dht_ok": random.random() > .01, "mq7_ready": True,
        "rssi": random.randint(-70, -50), "heap_free": 210000 + random.randint(-3000, 3000), "fs_used": 8192,
    }
    if new != level:
        rec.update(event="level_change", prev_level=level)
    level = new
    seq += 1

    offline = a.mode == "mixed" and .7 < i / steps < .8     # simulated Wi-Fi outage
    if offline:
        rec["via"] = "buffer"
        buffered.append(rec)
    elif a.mode == "mqtt" or (a.mode == "mixed" and i % 3):
        rec["via"] = "mqtt"
        topic = f"{a.base}/{a.device}/telemetry"
        mqttc.publish(topic, json.dumps(rec), qos=1)
        if rec.get("event"):
            mqttc.publish(f"{a.base}/{a.device}/alert", json.dumps(rec), qos=1)
    else:
        rec["via"] = "http"
        requests.post(f"{a.api}/api/readings", json=rec, headers=H, timeout=5).raise_for_status()

    if buffered and not offline:                             # back online -> batch upload
        r = requests.post(f"{a.api}/api/readings/batch", json={"device_id": a.device, "readings": buffered}, headers=H, timeout=10)
        print(f"  uploaded {len(buffered)} buffered records -> {r.json()}")
        buffered = []

    print(f"{time.strftime('%H:%M:%S', time.localtime(ts))}  CO {co:6.1f} ppm  {new:8s} via {rec['via']}")
    if not a.fast:
        time.sleep(10)

if mqttc:
    time.sleep(2)
    mqttc.loop_stop()
print("done")
