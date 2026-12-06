"""Generate several days of realistic back-dated CO readings for testing the
time-of-day peak model (peak_model.py) and for demo screenshots.

Daily pattern (Kenyan household, local time UTC+3):
  * background ~1-2 ppm
  * breakfast cooking   06:30-07:45   moderate rise (most days)
  * lunch               12:30-13:30   small rise (some days)
  * evening charcoal jiko 18:30-21:00 largest rise, sometimes above 35 ppm (most days)

  python generate_history.py --days 7                     # -> device "sim-history-01"
  then open the dashboard and pick that device.
"""
import argparse
import math
import random
import time

import requests

p = argparse.ArgumentParser()
p.add_argument("--api", default="http://127.0.0.1:8000")
p.add_argument("--key", default="change-me-device-key")
p.add_argument("--device", default="sim-history-01")
p.add_argument("--days", type=int, default=7)
p.add_argument("--interval", type=int, default=60, help="seconds between readings")
p.add_argument("--tz", type=float, default=3.0, help="local UTC offset in hours")
p.add_argument("--seed", type=int, default=42)
a = p.parse_args()
random.seed(a.seed)


def bump(t_h, start, end, peak):
    """Smooth rise and fall between start and end (hours), max = peak."""
    if not start <= t_h <= end:
        return 0.0
    x = (t_h - start) / (end - start)
    return peak * math.sin(math.pi * x) ** 1.5


now = int(time.time())
start = now - a.days * 86400
# pre-draw each day's events so a whole session is consistent
days = {}
for d in range(a.days + 2):
    days[d] = {
        "breakfast": random.random() < .8 and random.uniform(8, 22),
        "lunch": random.random() < .4 and random.uniform(4, 10),
        "evening": random.random() < .9 and random.uniform(18, 60),
        "shift": random.uniform(-.4, .4),
    }

recs, seq = [], 1_000_000
for ts in range(start, now, a.interval):
    local = ts + int(a.tz * 3600)
    day = (local - (start + int(a.tz * 3600))) // 86400
    ev = days[day]
    h = (local % 86400) / 3600 + ev["shift"]
    co = 1.5 + random.gauss(0, .25)
    if ev["breakfast"]:
        co += bump(h, 6.5, 7.75, ev["breakfast"])
    if ev["lunch"]:
        co += bump(h, 12.5, 13.5, ev["lunch"])
    if ev["evening"]:
        co += bump(h, 18.5, 21.0, ev["evening"])
    co = max(0.0, co + random.gauss(0, .3))
    level = "danger" if co >= 100 else "warning" if co >= 35 else "normal"
    temp = 22 + 3 * math.sin((h - 9) / 24 * 2 * math.pi) + (2 if co > 15 else 0) + random.gauss(0, .2)
    recs.append({"device_id": a.device, "seq": seq, "ts": ts, "co_ppm": round(co, 2),
                 "temp_c": round(temp, 1), "humidity": round(60 + random.gauss(0, 3), 1),
                 "level": level, "dht_ok": True, "mq7_ready": True, "sensor_fault": "ok",
                 "co_adc": int(800 + co * 6), "rssi": random.randint(-65, -45)})
    seq += 1

H = {"X-API-Key": a.key}
for i in range(0, len(recs), 500):
    r = requests.post(f"{a.api}/api/readings/batch", json={"device_id": a.device, "readings": recs[i:i + 500]}, headers=H, timeout=30)
    r.raise_for_status()
print(f"uploaded {len(recs)} readings ({a.days} days) for {a.device}")
print(requests.get(f"{a.api}/api/patterns", params={"device_id": a.device, "days": a.days}).json()["summary"])
