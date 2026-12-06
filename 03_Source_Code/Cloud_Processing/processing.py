"""Cloud-side processing for the CO monitoring system.

Runs on every stored reading (from MQTT or HTTP):
  * server-side alert rules  - double-checks the device's own classification
  * alert/event log          - one row per level change
  * hourly aggregation       - incremental, so dashboards stay fast
and on demand (API /api/stats):
  * 8-hour time-weighted average CO exposure (TWA)
  * trend (ppm per hour, least-squares slope)
  * anomaly count (z-score > 3)
  * time spent in each alert level, data-quality metrics
"""
import math
import sqlite3
import time

CO_WARN_PPM = 35.0     # NIOSH recommended 8-h exposure limit
CO_DANGER_PPM = 100.0  # dangerous within 1-2 h
TWA_LIMIT_PPM = 9.0    # WHO 8-h indoor guideline (~10 mg/m3)
HEAT_ALARM_C = 50.0
LEVEL_RANK = {"normal": 0, "warning": 1, "danger": 2}


def classify(co_ppm, temp_c=None) -> str:
    if co_ppm is not None and co_ppm >= CO_DANGER_PPM:
        return "danger"
    if (co_ppm is not None and co_ppm >= CO_WARN_PPM) or (temp_c is not None and temp_c >= HEAT_ALARM_C):
        return "warning"
    return "normal"


def _reason(r: dict) -> str:
    parts = []
    if r.get("co_ppm") is not None and r["co_ppm"] >= CO_WARN_PPM:
        parts.append(f"CO {r['co_ppm']:.0f} ppm")
    if r.get("heat_alert") or (r.get("temp_c") is not None and r["temp_c"] >= HEAT_ALARM_C):
        parts.append(f"heat {r.get('temp_c')} C")
    return ", ".join(parts) or "back to normal"


def process_reading(conn: sqlite3.Connection, r: dict) -> None:
    """Call right after a NEW reading was inserted (same transaction)."""
    ts = r.get("_ts") or int(time.time())
    dev = r["device_id"]
    device_level = r.get("level") or "normal"

    # 1) device-reported level change
    if r.get("event") == "level_change":
        conn.execute(
            "INSERT INTO alerts(device_id, ts, level, prev_level, co_ppm, temp_c, reason, source) VALUES (?,?,?,?,?,?,?, 'device')",
            (dev, ts, device_level, r.get("prev_level"), r.get("co_ppm"), r.get("temp_c"), _reason(r)),
        )

    # 2) server-side safety net: cloud thresholds stricter than what the device reported
    sensor_ok = r.get("mq7_ready", True) and (r.get("sensor_fault") in (None, "ok"))
    cloud_level = classify(r.get("co_ppm"), r.get("temp_c")) if sensor_ok else "normal"
    if LEVEL_RANK[cloud_level] > LEVEL_RANK.get(device_level, 0):
        recent = conn.execute(
            "SELECT 1 FROM alerts WHERE device_id=? AND source='cloud' AND level=? AND ts > ?",
            (dev, cloud_level, ts - 300),
        ).fetchone()
        if not recent:  # at most one cloud alert per level per 5 min
            conn.execute(
                "INSERT INTO alerts(device_id, ts, level, prev_level, co_ppm, temp_c, reason, source) VALUES (?,?,?,?,?,?,?, 'cloud')",
                (dev, ts, cloud_level, device_level, r.get("co_ppm"), r.get("temp_c"),
                 "cloud rule: " + _reason(r)),
            )

    # 3) incremental hourly aggregate
    co, temp, hum = r.get("co_ppm"), r.get("temp_c"), r.get("humidity")
    if co is not None:
        hour = ts - ts % 3600
        conn.execute(
            """INSERT INTO hourly_stats(device_id, hour_start, n, co_sum, co_max, temp_sum, temp_n, hum_sum)
               VALUES (?,?,1,?,?,?,?,?)
               ON CONFLICT(device_id, hour_start) DO UPDATE SET
                 n=n+1, co_sum=co_sum+excluded.co_sum, co_max=MAX(co_max, excluded.co_max),
                 temp_sum=temp_sum+excluded.temp_sum, temp_n=temp_n+excluded.temp_n,
                 hum_sum=hum_sum+excluded.hum_sum""",
            (dev, hour, co, r.get("co_ppm_max") or co,
             temp or 0.0, 1 if temp is not None else 0, hum or 0.0),
        )


def _slope_per_hour(points):
    """Least-squares slope of (ts, value) in units per hour."""
    n = len(points)
    if n < 3:
        return 0.0
    mx = sum(p[0] for p in points) / n
    my = sum(p[1] for p in points) / n
    den = sum((p[0] - mx) ** 2 for p in points)
    if den == 0:
        return 0.0
    return sum((p[0] - mx) * (p[1] - my) for p in points) / den * 3600


def compute_stats(conn: sqlite3.Connection, device_id: str, hours: float = 24) -> dict:
    now = int(time.time())
    since = now - int(hours * 3600)
    rows = conn.execute(
        "SELECT ts, co_ppm, temp_c, humidity, level, via, dht_ok, rssi, heap_free FROM readings "
        "WHERE device_id=? AND ts>=? AND co_ppm IS NOT NULL ORDER BY ts",
        (device_id, since),
    ).fetchall()
    out = {"device_id": device_id, "hours": hours, "count": len(rows)}
    if not rows:
        return out

    co = [r["co_ppm"] for r in rows]
    temps = [r["temp_c"] for r in rows if r["temp_c"] is not None]
    hums = [r["humidity"] for r in rows if r["humidity"] is not None]
    mean = sum(co) / len(co)
    std = math.sqrt(sum((c - mean) ** 2 for c in co) / len(co))

    # 8-hour TWA: integrate CO over time (each reading holds until the next, max 60 s)
    t8 = now - 8 * 3600
    win = [r for r in rows if r["ts"] >= t8]
    area = dur = 0.0
    for a, b in zip(win, win[1:] + [None]):
        dt = min((b["ts"] if b else now) - a["ts"], 60)
        area += a["co_ppm"] * dt
        dur += dt
    twa = area / (8 * 3600)  # unmeasured time counts as 0 ppm (standard TWA definition)

    # time in each level and delivery path statistics
    level_s = {"normal": 0, "warning": 0, "danger": 0}
    for a, b in zip(rows, rows[1:]):
        level_s[a["level"] or "normal"] = level_s.get(a["level"] or "normal", 0) + min(b["ts"] - a["ts"], 60)
    via = {}
    for r in rows:
        via[r["via"] or "?"] = via.get(r["via"] or "?", 0) + 1

    # data quality: gaps longer than 30 s (expected interval 10 s)
    gaps = sum(1 for a, b in zip(rows, rows[1:]) if b["ts"] - a["ts"] > 30)
    dht_fail = sum(1 for r in rows if not r["dht_ok"])

    out.update({
        "co_avg": round(mean, 2), "co_min": round(min(co), 2), "co_max": round(max(co), 2),
        "co_std": round(std, 2),
        "co_twa_8h": round(twa, 2), "twa_limit": TWA_LIMIT_PPM,
        "twa_status": "above WHO guideline" if twa > TWA_LIMIT_PPM else "within WHO guideline",
        "co_trend_ppm_per_h": round(_slope_per_hour([(r["ts"], r["co_ppm"]) for r in rows[-180:]]), 2),
        "anomalies": sum(1 for c in co if std > 0 and abs(c - mean) / std > 3),
        "temp_avg": round(sum(temps) / len(temps), 1) if temps else None,
        "temp_max": max(temps) if temps else None,
        "humidity_avg": round(sum(hums) / len(hums), 1) if hums else None,
        "seconds_in_level": level_s,
        "delivered_via": via,
        "gaps_over_30s": gaps,
        "dht_failure_rate": round(dht_fail / len(rows), 3),
        "last_rssi": rows[-1]["rssi"],
        "last_heap_free": rows[-1]["heap_free"],
    })
    return out
