"""Fake Safi-Air device, for testing the server and dashboard without hardware.

Sends exactly the same JSON as the firmware.

  python simulate.py                       # live: normal air -> CO leak -> danger -> ventilation (10 min)
  python simulate.py --fast                # same story, back-dated, no waiting
  python simulate.py --mode mqtt           # live over MQTT only (also: http, mixed = both + offline batch)
  python simulate.py --history 7           # a week of realistic history for the "When is CO highest?" model

The API key is read from server/.env (API_KEY) unless --key is given.
"""
import argparse
import json
import math
import random
import time
from pathlib import Path

import requests


def env_value(name, default):
    p = Path(__file__).resolve().parent / ".env"
    if p.is_file():
        for line in p.read_text(encoding="utf-8").splitlines():
            if line.strip().startswith(name + "="):
                v = line.split("=", 1)[1].strip().strip("\"'")
                if v:
                    return v
    return default


ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--api", default="http://127.0.0.1:8000")
ap.add_argument("--key", default=env_value("API_KEY", "change-me-device-key"))
ap.add_argument("--device", default=None, help="device id (default sim-co-01, or sim-history-01 with --history)")
ap.add_argument("--mode", choices=["http", "mqtt", "mixed"], default="mixed")
ap.add_argument("--minutes", type=float, default=10, help="length of the live story")
ap.add_argument("--fast", action="store_true", help="don't wait; back-date the timestamps")
ap.add_argument("--history", type=int, metavar="DAYS", help="upload DAYS of back-dated history instead")
ap.add_argument("--broker", default=env_value("MQTT_HOST", "broker.hivemq.com"))
ap.add_argument("--base", default=env_value("MQTT_TOPIC_BASE", "meru/cic3350/groupXX"))
a = ap.parse_args()
H = {"X-API-Key": a.key}


def reading(dev, seq, ts, co, temp, hum, level, **extra):
    return {"device_id": dev, "fw": "sim", "seq": seq, "ts": ts, "co_ppm": round(co, 2),
            "co_ppm_min": round(co * .95, 2), "co_ppm_max": round(co * 1.05, 2),
            "co_mv": round(400 + co * 8), "co_adc": min(4095, int(600 + co * 9)), "sensor_fault": "ok",
            "temp_c": round(temp, 1), "humidity": round(hum, 1), "heat_index": round(temp, 1),
            "level": level, "heat_alert": False, "dht_ok": True, "mq7_ready": True,
            "rssi": random.randint(-70, -50), "heap_free": 200000 + random.randint(-3000, 3000), "fs_used": 8192, **extra}


def post(path, body):
    r = requests.post(a.api + path, json=body, headers=H, timeout=30)
    if r.status_code == 401:
        raise SystemExit("401: wrong API key. Use --key or set API_KEY in server/.env")
    r.raise_for_status()
    return r.json()


# ------------------------------------------------------------------ history mode
def bump(t_h, start, end, peak):
    """Smooth rise and fall between start and end (hours), max = peak."""
    if not start <= t_h <= end:
        return 0.0
    return peak * math.sin(math.pi * (t_h - start) / (end - start)) ** 1.5


def history(days):
    """Kenyan household pattern (local time UTC+3): breakfast, sometimes lunch, evening charcoal jiko."""
    random.seed(42)
    dev, tz = a.device or "sim-history-01", 3 * 3600
    now = int(time.time())
    start = now - days * 86400
    plan = {d: {"breakfast": random.random() < .8 and random.uniform(8, 22),
                "lunch": random.random() < .4 and random.uniform(4, 10),
                "evening": random.random() < .9 and random.uniform(18, 60),
                "shift": random.uniform(-.4, .4)} for d in range(days + 2)}
    recs, seq = [], 1_000_000
    for ts in range(start, now, 60):
        day = (ts - start) // 86400
        ev = plan[day]
        h = ((ts + tz) % 86400) / 3600 + ev["shift"]
        co = 1.5 + random.gauss(0, .25)
        co += bump(h, 6.5, 7.75, ev["breakfast"] or 0) + bump(h, 12.5, 13.5, ev["lunch"] or 0) + bump(h, 18.5, 21, ev["evening"] or 0)
        co = max(0.0, co + random.gauss(0, .3))
        level = "danger" if co >= 100 else "warning" if co >= 35 else "normal"
        temp = 22 + 3 * math.sin((h - 9) / 24 * 2 * math.pi) + (2 if co > 15 else 0) + random.gauss(0, .2)
        recs.append(reading(dev, seq, ts, co, temp, 60 + random.gauss(0, 3), level))
        seq += 1
    for i in range(0, len(recs), 500):
        post("/api/readings/batch", {"device_id": dev, "readings": recs[i:i + 500]})
    print(f"uploaded {len(recs)} readings ({days} days) for {dev}")
    s = requests.get(a.api + "/api/patterns", params={"device_id": dev, "days": days}, timeout=30).json()
    print(s.get("summary"))


# ------------------------------------------------------------------ live mode
def live():
    dev = a.device or "sim-co-01"
    mq = None
    if a.mode in ("mqtt", "mixed"):
        import paho.mqtt.client as mqtt
        try:
            mq = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        except AttributeError:
            mq = mqtt.Client()
        mq.connect(a.broker, 1883, 30)
        mq.loop_start()
    steps = int(a.minutes * 6)                       # one reading per 10 s
    t0 = time.time() - (steps * 10 if a.fast else 0)
    level, buffered, seq = "normal", [], int(time.time()) % 100000 * 10

    def co_at(x):                                     # x = 0..1 through the story
        if x < .3:
            return 2 + random.gauss(0, .4)            # clean air
        if x < .6:
            return 2 + 140 * ((x - .3) / .3) ** 2 + random.gauss(0, 2)        # leak builds up
        return max(1.5, 128 * math.exp(-(x - .6) * 12) + random.gauss(0, 1.5))  # ventilation

    def classify(ppm, cur):                           # same rules as the firmware's isAlarm()
        if ppm >= 100 or (cur == "danger" and ppm >= 95):
            return "danger"
        if ppm >= 35 or (cur != "normal" and ppm >= 30):
            return "warning"
        return "normal"

    for i in range(steps):
        x = i / steps
        ts = int(t0 + i * 10)
        co = max(0.0, co_at(x))
        new = classify(co, level)
        rec = reading(dev, seq, ts, co, 24 + random.gauss(0, .2) + (6 if .45 < x < .6 else 0), 55 + random.gauss(0, 1), new)
        if new != level:
            rec.update(event="level_change", prev_level=level)
        level, seq = new, seq + 1
        offline = a.mode == "mixed" and .7 < x < .8      # pretend Wi-Fi dropped
        if offline:
            rec["via"] = "buffer"
            buffered.append(rec)
        elif a.mode == "mqtt" or (a.mode == "mixed" and i % 3):
            rec["via"] = "mqtt"
            mq.publish(f"{a.base}/{dev}/telemetry", json.dumps(rec), qos=1)
            if rec.get("event"):
                mq.publish(f"{a.base}/{dev}/alert", json.dumps(rec), qos=1)
        else:
            rec["via"] = "http"
            post("/api/readings", rec)
        if buffered and not offline:                  # back online: upload the outbox
            print(f"  uploaded {len(buffered)} saved readings -> {post('/api/readings/batch', {'device_id': dev, 'readings': buffered})}")
            buffered = []
        print(f"{time.strftime('%H:%M:%S', time.localtime(ts))}  CO {co:6.1f} ppm  {new:8s} via {rec['via']}")
        if not a.fast:
            time.sleep(10)
    if mq:
        time.sleep(2)
        mq.loop_stop()
    print("done")


if __name__ == "__main__":
    history(a.history) if a.history else live()
