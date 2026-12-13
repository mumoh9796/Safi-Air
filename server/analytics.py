"""Cloud processing for Safi-Air: summary statistics and the time-of-day peak model.

compute_stats()   on demand for the dashboard
  * average / min / max / spread of CO, 8-hour time-weighted average (TWA)
  * trend (ppm per hour, least-squares slope), anomaly count (z-score > 3)
  * time spent in each alert level, delivery path, data quality

analyse_peaks()   scans the stored readings and answers: "at what time of day is
                  CO usually highest, and how often does it happen?"

Peak-model method (all explainable, no black box, suitable for small data sets):
  1. Clean      keep valid readings only (sensor ready, no sensor fault, not simulated).
  2. Threshold  a reading is "elevated" when CO >= an adaptive threshold:
                  max(90th percentile, median + 3*MAD, median + 2 ppm)
                i.e. clearly above this room's own normal background.
                Readings >= the warning limit (35 ppm default) are counted separately as alarms.
  3. Times high for each hour 0-23, count the DAYS on which CO was elevated during
                that hour ("times high") and the days it reached alarm level. One
                20-minute cooking session counts as 1 time, not 120 readings, and a
                long evening session counts for every hour it covers.
                Episodes (consecutive elevated readings, gaps <= 2 min) are also
                counted, by the hour they started, and by weekday.
  4. Profile    per hour: times high, times alarm, average / 95th percentile / max CO,
                and probability = times high / days observed (chance per day).
  5. Ranking    hours are ranked by times high, ties broken by average CO. The best
                3-hour window is found the same way (wrapping around midnight).
  6. Forecast   for the next 24 h, expected CO and episode probability per hour
                from the profile (lightly smoothed with neighbouring hours), and
                the next expected peak time.
"""
import math
import os
import statistics
import time
from collections import defaultdict

TWA_LIMIT_PPM = 9.0    # WHO 8-h indoor guideline (~10 mg/m3)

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


def compute_stats(conn, device_id: str, hours: float = 24, limits: dict = None) -> dict:
    """Summary numbers for the dashboard's analytics card (simulated test readings are left out)."""
    now = int(time.time())
    since = now - int(hours * 3600)
    rows = conn.execute(
        "SELECT ts, co_ppm, temp_c, humidity, level, via, dht_ok, rssi, heap_free FROM readings "
        "WHERE device_id=? AND ts>=? AND co_ppm IS NOT NULL AND COALESCE(simulated,0)=0 ORDER BY ts",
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


# ---------------------------------------------------------------- time-of-day peak model
TZ_OFFSET_H = float(os.getenv("TZ_OFFSET_HOURS", "3"))   # Kenya (EAT) = UTC+3
EPISODE_GAP_S = 120
WINDOW_H = 3


def _local(ts: int):
    t = ts + int(TZ_OFFSET_H * 3600)
    return (t // 3600) % 24, t // 86400, (t // 86400 + 3) % 7   # hour, day number, weekday (0=Mon)


def _pct(sorted_vals, p):
    if not sorted_vals:
        return None
    k = (len(sorted_vals) - 1) * p
    f = int(k)
    c = min(f + 1, len(sorted_vals) - 1)
    return sorted_vals[f] + (sorted_vals[c] - sorted_vals[f]) * (k - f)


def _fmt_h(h: int) -> str:
    return f"{h % 24:02d}:00"


def analyse_peaks(conn, device_id: str, days: float = 7, high_ppm: float = None, alarm_ppm: float = 35.0) -> dict:
    now = int(time.time())
    rows = conn.execute(
        "SELECT ts, co_ppm FROM readings WHERE device_id=? AND ts>=? AND co_ppm IS NOT NULL "
        "AND COALESCE(mq7_ready,1)=1 AND COALESCE(sensor_fault,'ok')='ok' AND COALESCE(simulated,0)=0 ORDER BY ts",
        (device_id, now - int(days * 86400)),
    ).fetchall()
    out = {"device_id": device_id, "days_requested": days, "tz_offset_hours": TZ_OFFSET_H, "readings": len(rows)}
    if len(rows) < 30:
        out.update(status="insufficient_data", summary="Not enough data yet. Collect at least a few hours (ideally several days).")
        return out

    co_all = sorted(r["co_ppm"] for r in rows)
    median = statistics.median(co_all)
    mad = statistics.median(abs(c - median) for c in co_all)
    adaptive = max(_pct(co_all, 0.90), median + 3 * mad, median + 2.0)
    thr = high_ppm if high_ppm is not None else adaptive

    # ---- per-hour accumulators ----
    h_vals = defaultdict(list)
    h_days = defaultdict(set)              # days on which this hour was observed
    h_high_days = defaultdict(set)         # days on which CO was elevated during this hour  -> "times high"
    h_alarm_days = defaultdict(set)        # days on which CO reached alarm level during this hour
    for r in rows:
        h, d, _ = _local(r["ts"])
        h_vals[h].append(r["co_ppm"])
        h_days[h].add(d)
        if r["co_ppm"] >= thr:
            h_high_days[h].add(d)
        if r["co_ppm"] >= alarm_ppm:
            h_alarm_days[h].add(d)

    # ---- episodes ----
    episodes = []
    cur = None
    for r in rows:
        ts, co = r["ts"], r["co_ppm"]
        if co >= thr:
            if cur and ts - cur["end"] <= EPISODE_GAP_S:
                cur["end"] = ts
                cur["peak"] = max(cur["peak"], co)
            else:
                if cur:
                    episodes.append(cur)
                cur = {"start": ts, "end": ts, "peak": co}
        elif cur and ts - cur["end"] > EPISODE_GAP_S:
            episodes.append(cur)
            cur = None
    if cur:
        episodes.append(cur)

    h_ep = defaultdict(int)                # episodes that STARTED in this hour
    wd_ep = [0] * 7
    for e in episodes:
        h, d, wd = _local(e["start"])
        h_ep[h] += 1
        wd_ep[wd] += 1

    profile = []
    for h in range(24):
        v = sorted(h_vals.get(h, []))
        nd = len(h_days.get(h, ()))
        profile.append({
            "hour": h, "label": _fmt_h(h),
            "readings": len(v),
            "days_observed": nd,
            "times_high": len(h_high_days[h]),      # days CO was elevated in this hour
            "times_alarm": len(h_alarm_days[h]),    # days CO reached >= 35 ppm in this hour
            "episodes_started": h_ep[h],
            "probability": round(len(h_high_days[h]) / nd, 2) if nd else None,
            "co_avg": round(sum(v) / len(v), 2) if v else None,
            "co_p95": round(_pct(v, 0.95), 2) if v else None,
            "co_max": round(v[-1], 2) if v else None,
        })

    def score(p):
        return (p["times_high"], p["co_avg"] or 0)

    observed = [p for p in profile if p["readings"]]
    ranked = sorted(observed, key=score, reverse=True)
    top = ranked[:3]

    # best WINDOW_H-hour window (circular)
    best = None
    for s in range(24):
        hrs = [profile[(s + i) % 24] for i in range(WINDOW_H)]
        if not any(p["readings"] for p in hrs):
            continue
        vals = [x for p in hrs for x in h_vals.get(p["hour"], [])]
        avg = sum(vals) / len(vals) if vals else 0
        days_hit = set().union(*(h_high_days[p["hour"]] for p in hrs))
        days_alarm = set().union(*(h_alarm_days[p["hour"]] for p in hrs))
        days_obs = set().union(*(h_days.get(p["hour"], set()) for p in hrs))
        cand = {"start": _fmt_h(s), "end": _fmt_h(s + WINDOW_H), "start_hour": s,
                "times_high": len(days_hit), "times_alarm": len(days_alarm),
                "co_avg": round(avg, 2), "days_observed": len(days_obs)}
        if best is None or (len(days_hit), avg) > (best["times_high"], best["co_avg"]):
            best = cand

    # ---- forecast next 24 h (profile smoothed 25/50/25 with neighbouring hours) ----
    def smooth(key, h):
        vals = [(profile[(h + d) % 24][key], w) for d, w in ((-1, .25), (0, .5), (1, .25))]
        vals = [(v, w) for v, w in vals if v is not None]
        tw = sum(w for _, w in vals)
        return round(sum(v * w for v, w in vals) / tw, 2) if tw else None

    cur_h, _, _ = _local(now)
    forecast = []
    for i in range(1, 25):
        h = (cur_h + i) % 24
        forecast.append({"hour": h, "label": _fmt_h(h), "in_hours": i,
                         "expected_co": smooth("co_avg", h), "episode_probability": smooth("probability", h)})
    nxt = max(forecast, key=lambda f: ((f["episode_probability"] or 0), (f["expected_co"] or 0)))

    days_cov = len({_local(r["ts"])[1] for r in rows})
    total_ep = len(episodes)
    if total_ep == 0:
        summary = (f"No elevated-CO episodes in the last {days_cov} day(s) (threshold {thr:.1f} ppm). "
                   f"Highest average is at {top[0]['label']} ({top[0]['co_avg']} ppm).")
    else:
        alarm_txt = f", reaching the warning limit ({alarm_ppm:.0f} ppm) on {best['times_alarm']} of them" if best["times_alarm"] else ""
        summary = (f"CO is most often high between {best['start']} and {best['end']}: high on "
                   f"{best['times_high']} of {best['days_observed']} days{alarm_txt}, average {best['co_avg']} ppm. "
                   f"Most frequent single hour: {top[0]['label']} (high {top[0]['times_high']} times, "
                   f"avg {top[0]['co_avg']} ppm, peak {top[0]['co_max']} ppm). "
                   f"Next expected peak: around {nxt['label']} (in {nxt['in_hours']} h, "
                   f"{round((nxt['episode_probability'] or 0) * 100)}% chance).")
    weekdays = ["Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"]
    out.update({
        "status": "ok" if days_cov >= 2 else "low_confidence",
        "days_covered": days_cov,
        "baseline_median_ppm": round(median, 2),
        "threshold_ppm": round(thr, 2),
        "threshold_method": "manual" if high_ppm is not None else "adaptive: max(P90, median+3*MAD, median+2)",
        "episodes_total": total_ep,
        "alarm_episodes_total": sum(1 for e in episodes if e["peak"] >= alarm_ppm),
        "peak_window": best,
        "top_hours": [{k: p[k] for k in ("label", "times_high", "times_alarm", "episodes_started", "co_avg", "co_max", "probability")} for p in top],
        "next_peak": nxt,
        "episodes_by_weekday": dict(zip(weekdays, wd_ep)),
        "hourly_profile": profile,
        "forecast_24h": forecast,
        "summary": summary,
    })
    return out
