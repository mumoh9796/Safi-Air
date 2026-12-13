"""Safi-Air server: web server + database + API + MQTT ingest + server discovery.

Run:   python app.py          (or start_server.bat / start_server.sh from the repo root)
Open:  http://localhost:8000            live dashboard
       http://localhost:8000/simulator  3D simulator

Settings come from environment variables, or from server/.env (copy .env.example).
Write endpoints need the header  X-API-Key: <API_KEY>  (same value as in the firmware).
"""
import csv
import io
import json
import logging
import os
import re
import socket
import sqlite3
import threading
import time
from pathlib import Path

from flask import Flask, Response, jsonify, request, send_from_directory

import analytics

HERE = Path(__file__).resolve().parent


def load_env_file(path: Path) -> None:
    """Load KEY=VALUE lines from a .env file. Variables already set in the shell win; empty values are ignored."""
    if not path.is_file():
        return
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = (x.strip() for x in line.split("=", 1))
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
            value = value[1:-1]
        if key and value:
            os.environ.setdefault(key, value)


load_env_file(HERE / ".env")

# =====================================================================
#  1. CONFIG
# =====================================================================
PORT = int(os.getenv("PORT", "8000"))
DISCOVERY_PORT = int(os.getenv("DISCOVERY_PORT", "4210"))
DB_PATH = Path(os.getenv("DB_PATH") or "data/safiair.db")
if not DB_PATH.is_absolute():
    DB_PATH = HERE / DB_PATH
API_KEY = os.getenv("API_KEY") or "change-me-device-key"     # never allow an empty key
MQTT_ENABLED = os.getenv("MQTT_ENABLED", "1") == "1"
MQTT_HOST = os.getenv("MQTT_HOST", "broker.hivemq.com")
MQTT_PORT = int(os.getenv("MQTT_PORT", "1883"))
MQTT_USER = os.getenv("MQTT_USER", "")
MQTT_PASS = os.getenv("MQTT_PASS", "")
MQTT_TOPIC_BASE = os.getenv("MQTT_TOPIC_BASE", "meru/cic3350/groupXX")
DEFAULT_LIMITS = {"warn_ppm": 35.0, "danger_ppm": 100.0, "heat_c": 50.0}
ONLINE_WINDOW_S = 60          # a device is "online" if it sent data in the last minute
COMMANDS = ("silence", "test", "calibrate", "clear_queue")

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s", datefmt="%H:%M:%S")
logging.getLogger("werkzeug").setLevel(logging.WARNING)       # no line per HTTP request
log = logging.getLogger("safiair")

# =====================================================================
#  2. DATABASE HELPERS (SQLite)
# =====================================================================
SCHEMA = """
CREATE TABLE IF NOT EXISTS readings (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id TEXT NOT NULL, seq INTEGER NOT NULL,
    ts INTEGER NOT NULL,              -- effective unix time (device clock, or receive time if unsynced)
    device_ts INTEGER, received_at INTEGER NOT NULL, uptime_s INTEGER,
    co_ppm REAL, co_ppm_min REAL, co_ppm_max REAL, co_mv REAL, rs_r0 REAL,
    co_adc INTEGER,                   -- raw 12-bit ADC count (0..4095)
    sensor_fault TEXT,                -- ok | no_signal | adc_saturated
    temp_c REAL, humidity REAL, heat_index REAL,
    level TEXT,                       -- decided by the device: normal | warning | danger
    heat_alert INTEGER, dht_ok INTEGER, mq7_ready INTEGER,
    rssi INTEGER, heap_free INTEGER, fs_used INTEGER,
    via TEXT,                         -- mqtt | http | buffer (which path delivered it)
    event TEXT, fw TEXT,
    simulated INTEGER,                -- 1 = values injected by the 3D simulator ("Drive real device")
    UNIQUE(device_id, seq)            -- the same reading via MQTT and HTTP is stored once
);
CREATE INDEX IF NOT EXISTS idx_readings_dev_ts ON readings(device_id, ts);
CREATE TABLE IF NOT EXISTS alerts (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id TEXT NOT NULL, ts INTEGER NOT NULL,
    level TEXT NOT NULL, prev_level TEXT, co_ppm REAL, temp_c REAL,
    reason TEXT, source TEXT, acknowledged INTEGER DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_alerts_dev_ts ON alerts(device_id, ts);
CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);
"""
MIGRATIONS = [  # columns added after the first release, added once to older databases
    ("readings", "co_adc", "INTEGER"), ("readings", "sensor_fault", "TEXT"), ("readings", "fw", "TEXT"),
    ("readings", "simulated", "INTEGER"),
]
READING_FIELDS = [
    "uptime_s", "co_ppm", "co_ppm_min", "co_ppm_max", "co_mv", "rs_r0", "co_adc", "sensor_fault",
    "temp_c", "humidity", "heat_index", "level", "heat_alert", "dht_ok", "mq7_ready",
    "rssi", "heap_free", "fs_used", "via", "event", "fw", "simulated",
]
write_lock = threading.Lock()


def db() -> sqlite3.Connection:
    conn = sqlite3.connect(DB_PATH, timeout=10)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA journal_mode=WAL")
    return conn


def init_db() -> None:
    DB_PATH.parent.mkdir(parents=True, exist_ok=True)
    with db() as conn:
        conn.executescript(SCHEMA)
        for table, col, typ in MIGRATIONS:
            if col not in {r["name"] for r in conn.execute(f"PRAGMA table_info({table})")}:
                conn.execute(f"ALTER TABLE {table} ADD COLUMN {col} {typ}")


# =====================================================================
#  3. LOGIC HELPERS
# =====================================================================
def get_limits(conn) -> dict:
    row = conn.execute("SELECT value FROM settings WHERE key='limits'").fetchone()
    return {**DEFAULT_LIMITS, **(json.loads(row["value"]) if row else {})}


def check_limits(d: dict) -> dict:
    try:
        lim = {k: float(d[k]) for k in DEFAULT_LIMITS}
    except (KeyError, TypeError, ValueError):
        raise ValueError("send warn_ppm, danger_ppm and heat_c as numbers")
    if not (5 <= lim["warn_ppm"] <= 500 and lim["warn_ppm"] < lim["danger_ppm"] <= 2000 and 30 <= lim["heat_c"] <= 90):
        raise ValueError("need 5 <= warn_ppm < danger_ppm <= 2000 and 30 <= heat_c <= 90")
    return lim


def warnings_for(r: dict, limits: dict) -> list:
    """Worked out when data is READ, so changing a limit re-labels old data automatically."""
    out = []
    fault = r.get("sensor_fault")
    if fault == "no_signal":
        out.append("MQ-7 not connected (no signal)")
    elif fault == "adc_saturated":
        out.append("MQ-7 over range (ADC at full scale)")
    co, t = r.get("co_ppm"), r.get("temp_c")
    if co is not None and fault in (None, "ok"):
        if co >= limits["danger_ppm"]:
            out.append(f"CO {co:.0f} ppm ≥ danger limit {limits['danger_ppm']:.0f}")
        elif co >= limits["warn_ppm"]:
            out.append(f"CO {co:.0f} ppm ≥ warning limit {limits['warn_ppm']:.0f}")
    if t is not None and t >= limits["heat_c"]:
        out.append(f"temperature {t:.1f} °C ≥ heat limit {limits['heat_c']:.0f}")
    elif r.get("heat_alert"):
        out.append("fast temperature rise")
    if r.get("dht_ok") == 0:
        out.append("DHT22 read error")
    return out


def to_dict(row, limits: dict) -> dict:
    d = dict(row)
    d["warnings"] = warnings_for(d, limits)
    return d


ID_RE = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")
RANGES = {"co_ppm": (0, 10000), "co_adc": (0, 4095), "temp_c": (-40, 125), "humidity": (0, 100)}


def clean_reading(d: dict) -> dict:
    """Validate one reading from a device. Raises ValueError with a readable message."""
    if not isinstance(d, dict):
        raise ValueError("reading must be a JSON object")
    dev = str(d.get("device_id", ""))
    if not ID_RE.match(dev):
        raise ValueError("device_id missing or invalid")
    try:
        seq = int(d["seq"])
        assert seq >= 0
    except Exception:
        raise ValueError("seq missing or invalid")
    r = {"device_id": dev, "seq": seq, "ts": int(d.get("ts") or 0)}
    for k in READING_FIELDS:
        v = d.get(k)
        if k in ("level", "sensor_fault", "via", "event", "fw"):
            r[k] = None if v is None else str(v)[:32]
        elif k in ("heat_alert", "dht_ok", "mq7_ready", "simulated"):
            r[k] = None if v is None else int(bool(v))
        else:
            r[k] = None if v is None else float(v)
            lo_hi = RANGES.get(k)
            if r[k] is not None and lo_hi and not lo_hi[0] <= r[k] <= lo_hi[1]:
                raise ValueError(f"{k}={v} out of range {lo_hi}")
    if r["level"] not in (None, "normal", "warning", "danger"):
        raise ValueError("level must be normal, warning or danger")
    r["level"] = r["level"] or "normal"
    r["prev_level"] = d.get("prev_level")
    return r


# in-memory device info: last seen, signal, flash use, MQTT online/offline
devices: dict = {}

# "Drive real device": test values the 3D simulator is injecting into each device
injections: dict = {}        # device_id -> {"co_ppm", "temp_c", "humidity", "connected", "until"}
inject_stops: set = set()    # devices that still have to be told "stop" in an HTTP reply


def injection_reply(dev: str) -> dict:
    """Added to HTTP replies so the device also gets the simulator's values when MQTT is down."""
    inj = injections.get(dev)
    if inj and inj["until"] > time.time():
        return {"inject": {**{k: inj[k] for k in ("co_ppm", "temp_c", "humidity", "connected")},
                           "seconds": int(inj["until"] - time.time())}}
    if dev in inject_stops:
        inject_stops.discard(dev)
        return {"inject_stop": True}
    return {}


def touch_device(dev: str, **info) -> None:
    d = devices.setdefault(dev, {"device_id": dev})
    d.update({k: v for k, v in info.items() if v is not None})


def insert_reading(conn, r: dict) -> bool:
    """Store one cleaned reading. Returns False if it was already stored (duplicate)."""
    now = int(time.time())
    device_ts = r["ts"]
    ts = device_ts if 1_600_000_000 < device_ts <= now + 300 else now   # unsynced clock -> receive time
    cols = ["device_id", "seq", "ts", "device_ts", "received_at"] + READING_FIELDS
    vals = [r["device_id"], r["seq"], ts, device_ts, now] + [r[k] for k in READING_FIELDS]
    cur = conn.execute(f"INSERT OR IGNORE INTO readings ({','.join(cols)}) VALUES ({','.join('?' * len(cols))})", vals)
    if cur.rowcount == 0:
        return False
    if r.get("event") == "level_change":       # the device changed level -> alert log
        conn.execute("INSERT INTO alerts(device_id, ts, level, prev_level, co_ppm, temp_c, reason, source) "
                     "VALUES (?,?,?,?,?,?,?, 'device')",
                     (r["device_id"], ts, r["level"], r.get("prev_level"), r.get("co_ppm"), r.get("temp_c"),
                      ("[simulated] " if r.get("simulated") else "") + ("; ".join(warnings_for(r, get_limits(conn))) or "back to normal")))
    if r.get("via") != "buffer" or ts >= devices.get(r["device_id"], {}).get("last_seen", 0):
        touch_device(r["device_id"], last_seen=ts, rssi=r.get("rssi"), fs_used=r.get("fs_used"),
                     via=r.get("via"), fw=r.get("fw"))
    return True


def store(records: list) -> dict:
    stored = dup = 0
    with write_lock, db() as conn:
        for r in records:
            if insert_reading(conn, r):
                stored += 1
            else:
                dup += 1
        limits = get_limits(conn)
    for dev in {r["device_id"] for r in records}:
        mqtt_send_limits(dev, limits, only_if_new=True)
    return {"stored": stored, "duplicates": dup, "limits": limits}


def known_devices(conn) -> list:
    rows = conn.execute("SELECT device_id, MAX(ts) AS last_ts, COUNT(*) AS n FROM readings GROUP BY device_id").fetchall()
    now = int(time.time())
    out = []
    for row in rows:
        info = {**devices.get(row["device_id"], {})}
        last = max(info.get("last_seen", 0), row["last_ts"] or 0)
        status = info.get("status")
        online = now - last <= ONLINE_WINDOW_S and status != "offline"
        out.append({**info, "device_id": row["device_id"], "last_seen": last, "readings": row["n"],
                    "online": online, "status": "online" if online else (status if status == "offline" else "stale")})
    return sorted(out, key=lambda d: -d["last_seen"])


def lan_address() -> str:
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("8.8.8.8", 80))
            return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"


def need_key():
    if request.headers.get("X-API-Key", "") != API_KEY:
        return jsonify(error="invalid or missing X-API-Key"), 401
    return None


def bad(msg, code=400):
    return jsonify(error=str(msg)), code


def device_arg(conn):
    dev = request.args.get("device_id")
    if dev:
        return dev
    devs = known_devices(conn)
    return devs[0]["device_id"] if devs else None


# =====================================================================
#  4. API ROUTES
# =====================================================================
app = Flask(__name__)


@app.after_request
def cors(resp):
    resp.headers["Access-Control-Allow-Origin"] = "*"
    resp.headers["Access-Control-Allow-Headers"] = "Content-Type, X-API-Key"
    return resp


@app.post("/api/readings")
def post_reading():
    """Device sends one reading (HTTP path). Reply carries the current limits."""
    if (e := need_key()):
        return e
    try:
        r = clean_reading(request.get_json(force=True, silent=True))
    except ValueError as ex:
        return bad(ex)
    r["via"] = r["via"] or "http"
    return jsonify({**store([r]), **injection_reply(r["device_id"])})


@app.post("/api/readings/batch")
def post_batch():
    """Readings the device saved in its flash outbox while it was offline."""
    if (e := need_key()):
        return e
    body = request.get_json(force=True, silent=True) or {}
    items = body.get("readings")
    if not isinstance(items, list) or len(items) > 500:
        return bad("readings must be a list of at most 500")
    try:
        recs = [clean_reading({**x, "device_id": body.get("device_id", x.get("device_id"))}) for x in items]
    except ValueError as ex:
        return bad(ex)
    for r in recs:
        r["via"] = "buffer"
    return jsonify({**store(recs), **(injection_reply(recs[0]["device_id"]) if recs else {})})


@app.get("/api/latest")
def latest():
    """Newest reading (with warnings), limits, device status and server address."""
    with db() as conn:
        dev = device_arg(conn)
        limits = get_limits(conn)
        row = conn.execute("SELECT * FROM readings WHERE device_id=? ORDER BY ts DESC, seq DESC LIMIT 1",
                           (dev,)).fetchone() if dev else None
        info = next((d for d in known_devices(conn) if d["device_id"] == dev), None)
    inj = injections.get(dev)
    sim = {**inj, "seconds_left": int(inj["until"] - time.time())} if inj and inj["until"] > time.time() else None
    return jsonify(device_id=dev, reading=to_dict(row, limits) if row else None, limits=limits, device=info, simulation=sim,
                   server={"address": f"http://{lan_address()}:{PORT}", "time": int(time.time()),
                           "mqtt": mqtt_stats if MQTT_ENABLED else None, "topic_base": MQTT_TOPIC_BASE})


@app.get("/api/history")
def history():
    """Readings for the charts: ?device_id=&hours=24 (oldest first).
    Long ranges are averaged into at most ~2000 points; each point keeps its bucket's peak CO and max temperature."""
    try:
        hours = min(max(float(request.args.get("hours", 24)), 0.01), 24 * 90)
    except ValueError:
        return bad("hours must be a number")
    since = int(time.time() - hours * 3600)
    bucket = int(hours * 3600 / 2000)
    with db() as conn:
        dev = device_arg(conn)
        limits = get_limits(conn)
        if bucket <= 10:               # short range: every reading
            rows = [dict(r) for r in conn.execute(
                "SELECT ts, seq, co_ppm, co_ppm_max, temp_c, humidity, heat_index, level, via, rssi, sensor_fault, "
                "heat_alert, dht_ok FROM readings WHERE device_id=? AND ts>=? ORDER BY ts", (dev, since))]
        else:
            rows = [dict(r) for r in conn.execute(
                "SELECT MIN(ts) AS ts, ROUND(AVG(co_ppm), 2) AS co_ppm, MAX(COALESCE(co_ppm_max, co_ppm)) AS co_ppm_max, "
                "ROUND(AVG(temp_c), 1) AS temp_c, MAX(temp_c) AS temp_max, ROUND(AVG(humidity), 1) AS humidity, "
                "ROUND(AVG(heat_index), 1) AS heat_index, MAX(heat_alert) AS heat_alert, MIN(dht_ok) AS dht_ok, "
                "CASE MAX(CASE level WHEN 'danger' THEN 2 WHEN 'warning' THEN 1 ELSE 0 END) "
                "  WHEN 2 THEN 'danger' WHEN 1 THEN 'warning' ELSE 'normal' END AS level, "
                "MAX(CASE WHEN sensor_fault IN ('no_signal', 'adc_saturated') THEN sensor_fault END) AS sensor_fault, "
                "COUNT(*) AS n FROM readings WHERE device_id=? AND ts>=? GROUP BY ts / ? ORDER BY ts",
                (dev, since, bucket))]
    for r in rows:                     # warnings from the bucket's worst values
        worst = {**r, "co_ppm": r.get("co_ppm_max") if r.get("co_ppm_max") is not None else r.get("co_ppm"),
                 "temp_c": r.get("temp_max", r.get("temp_c"))}
        r["warnings"] = warnings_for(worst, limits)
    return jsonify(rows)


@app.get("/api/devices")
def list_devices():
    with db() as conn:
        return jsonify(known_devices(conn))


@app.get("/api/limits")
def read_limits():
    with db() as conn:
        return jsonify(get_limits(conn))


@app.post("/api/limits")
def save_limits():
    """Dashboard saves new limits. Devices get them in the next HTTP reply and at once over MQTT (retained)."""
    if (e := need_key()):
        return e
    try:
        lim = check_limits(request.get_json(force=True, silent=True) or {})
    except ValueError as ex:
        return bad(ex)
    with write_lock, db() as conn:
        conn.execute("INSERT INTO settings(key, value) VALUES('limits', ?) "
                     "ON CONFLICT(key) DO UPDATE SET value=excluded.value", (json.dumps(lim),))
        devs = [d["device_id"] for d in known_devices(conn)]
    for dev in devs:
        mqtt_send_limits(dev, lim)
    log.info("limits changed: %s", lim)
    return jsonify(lim)


@app.get("/api/stats")
def stats():
    hours = float(request.args.get("hours", 24))
    with db() as conn:
        dev = device_arg(conn)
        return jsonify(analytics.compute_stats(conn, dev, hours, get_limits(conn)) if dev else {"count": 0})


@app.get("/api/patterns")
def patterns():
    """Time-of-day model: when CO is usually highest, how many times, and the next expected peak."""
    days = min(max(float(request.args.get("days", 7)), 1), 90)
    high = request.args.get("high_ppm", type=float)
    with db() as conn:
        dev = device_arg(conn)
        if not dev:
            return jsonify(status="insufficient_data", summary="No data yet.")
        return jsonify(analytics.analyse_peaks(conn, dev, days, high, get_limits(conn)["warn_ppm"]))


@app.get("/api/alerts")
def alerts():
    limit = min(int(request.args.get("limit", 50)), 500)
    with db() as conn:
        dev = device_arg(conn)
        rows = conn.execute("SELECT * FROM alerts WHERE device_id=? ORDER BY ts DESC LIMIT ?", (dev, limit)).fetchall()
    return jsonify([dict(r) for r in rows])


@app.post("/api/alerts/<int:alert_id>/ack")
def ack_alert(alert_id):
    if (e := need_key()):
        return e
    with write_lock, db() as conn:
        n = conn.execute("UPDATE alerts SET acknowledged=1 WHERE id=?", (alert_id,)).rowcount
    return jsonify(ok=True) if n else bad("alert not found", 404)


@app.post("/api/command")
def command():
    """Send silence | test | calibrate | clear_queue to a device over MQTT."""
    if (e := need_key()):
        return e
    body = request.get_json(force=True, silent=True) or {}
    dev, cmd = str(body.get("device_id", "")), body.get("command")
    if not ID_RE.match(dev) or cmd not in COMMANDS:
        return bad(f"need device_id and command in {COMMANDS}")
    if not mqtt_publish(f"{MQTT_TOPIC_BASE}/{dev}/cmd", cmd):
        return bad("MQTT broker not connected", 503)
    return jsonify(sent=cmd, device_id=dev)


@app.post("/api/simulate")
def simulate():
    """3D simulator "Drive real device": the device uses these values instead of its sensors
    (real alarm logic, real buzzer, readings marked simulated) until `seconds` run out (max 300)."""
    if (e := need_key()):
        return e
    b = request.get_json(force=True, silent=True) or {}
    dev = str(b.get("device_id", ""))
    if not ID_RE.match(dev):
        return bad("device_id missing or invalid")
    try:
        inj = {"co_ppm": min(max(float(b.get("co_ppm", 0)), 0), 2000),
               "temp_c": None if b.get("temp_c") is None else min(max(float(b["temp_c"]), -40), 80),
               "humidity": None if b.get("humidity") is None else min(max(float(b["humidity"]), 0), 100),
               "connected": bool(b.get("connected", True))}
        seconds = min(max(int(b.get("seconds", 60)), 5), 300)
    except (TypeError, ValueError):
        return bad("co_ppm, temp_c, humidity and seconds must be numbers")
    injections[dev] = {**inj, "until": time.time() + seconds}
    inject_stops.discard(dev)
    sent = mqtt_publish(f"{MQTT_TOPIC_BASE}/{dev}/cmd", json.dumps({"cmd": "inject", **inj, "seconds": seconds}))
    return jsonify(device_id=dev, seconds=seconds, via="mqtt" if sent else "next HTTP reply", **inj)


@app.post("/api/simulate/stop")
def simulate_stop():
    if (e := need_key()):
        return e
    dev = str((request.get_json(force=True, silent=True) or {}).get("device_id", ""))
    if not ID_RE.match(dev):
        return bad("device_id missing or invalid")
    injections.pop(dev, None)
    inject_stops.add(dev)
    mqtt_publish(f"{MQTT_TOPIC_BASE}/{dev}/cmd", json.dumps({"cmd": "inject_off"}))
    return jsonify(device_id=dev, stopped=True)


@app.get("/api/export.csv")
def export_csv():
    """Download readings as CSV: ?device_id=&hours= (no hours = everything)."""
    with db() as conn:
        dev = device_arg(conn)
        q, p = "SELECT * FROM readings WHERE device_id=?", [dev]
        if request.args.get("hours"):
            q += " AND ts>=?"
            p.append(int(time.time() - float(request.args["hours"]) * 3600))
        cur = conn.execute(q + " ORDER BY ts", p)
        buf = io.StringIO()
        w = csv.writer(buf)
        w.writerow([c[0] for c in cur.description])
        w.writerows(cur.fetchall())
    return Response(buf.getvalue(), mimetype="text/csv",
                    headers={"Content-Disposition": f"attachment; filename={dev}_readings.csv"})


@app.get("/api/health")
def health():
    return jsonify(status="ok", time=int(time.time()), mqtt=mqtt_stats if MQTT_ENABLED else None)


@app.get("/")
def dashboard():
    return send_from_directory(HERE, "dashboard.html")


@app.get("/simulator")
def simulator():
    return send_from_directory(HERE, "simulator.html")


# =====================================================================
#  5. BACKGROUND THREADS: MQTT ingest + UDP discovery responder
# =====================================================================
mqtt_client = None
mqtt_stats = {"connected": False, "broker": MQTT_HOST, "messages": 0, "stored": 0, "duplicates": 0, "errors": 0}
limits_sent: set = set()


def mqtt_publish(topic: str, payload: str, retain: bool = False) -> bool:
    if mqtt_client is None or not mqtt_stats["connected"]:
        return False
    return mqtt_client.publish(topic, payload, qos=1, retain=retain).rc == 0


def mqtt_send_limits(dev: str, limits: dict, only_if_new: bool = False) -> None:
    """Retained message, so the device gets the limits every time it (re)connects."""
    if only_if_new and dev in limits_sent:
        return
    if mqtt_publish(f"{MQTT_TOPIC_BASE}/{dev}/limits", json.dumps(limits), retain=True):
        limits_sent.add(dev)


def handle_mqtt(topic: str, payload: bytes) -> None:
    parts = topic.split("/")
    if len(parts) < 2:
        return
    dev, kind = parts[-2], parts[-1]
    mqtt_stats["messages"] += 1
    if kind == "status":
        touch_device(dev, status=payload.decode(errors="replace").strip() or "unknown")
        return
    if kind not in ("telemetry", "alert"):
        return
    try:
        rec = json.loads(payload)
        rec.setdefault("device_id", dev)
        rec.setdefault("via", "mqtt")
        res = store([clean_reading(rec)])
        mqtt_stats["stored"] += res["stored"]
        mqtt_stats["duplicates"] += res["duplicates"]
        touch_device(dev, status="online")
    except Exception as ex:                   # a bad message must never kill the subscriber
        mqtt_stats["errors"] += 1
        log.warning("bad MQTT message on %s: %s", topic, ex)


def start_mqtt() -> None:
    global mqtt_client
    import paho.mqtt.client as mqtt
    try:
        c = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    except AttributeError:                    # paho-mqtt 1.x
        c = mqtt.Client()
    if MQTT_USER:
        c.username_pw_set(MQTT_USER, MQTT_PASS)

    def on_connect(client, userdata, flags, rc, props=None):
        mqtt_stats["connected"] = True
        for kind in ("telemetry", "alert", "status"):
            client.subscribe(f"{MQTT_TOPIC_BASE}/+/{kind}", qos=1)
        limits_sent.clear()
        log.info("MQTT connected to %s, listening on %s/+/...", MQTT_HOST, MQTT_TOPIC_BASE)

    def on_disconnect(client, userdata, *args):
        mqtt_stats["connected"] = False
        log.warning("MQTT disconnected - reconnecting")

    c.on_connect = on_connect
    c.on_disconnect = on_disconnect
    c.on_message = lambda client, userdata, msg: handle_mqtt(msg.topic, msg.payload)
    c.reconnect_delay_set(1, 30)
    c.connect_async(MQTT_HOST, MQTT_PORT, keepalive=30)
    c.loop_start()
    mqtt_client = c


def discovery_responder() -> None:
    """Answers the device's UDP broadcast 'SAFIAIR_DISCOVER' with 'SAFIAIR_SERVER <port>'."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        s.bind(("", DISCOVERY_PORT))
    except OSError as ex:
        log.warning("discovery disabled (UDP %d busy: %s)", DISCOVERY_PORT, ex)
        return
    while True:
        try:
            data, addr = s.recvfrom(64)
            if data.startswith(b"SAFIAIR_DISCOVER"):
                s.sendto(f"SAFIAIR_SERVER {PORT}".encode(), addr)
                log.info("discovery: answered %s", addr[0])
        except OSError:
            time.sleep(1)


# =====================================================================
#  6. MAIN
# =====================================================================
if __name__ == "__main__":
    init_db()
    threading.Thread(target=discovery_responder, daemon=True, name="discovery").start()
    if MQTT_ENABLED:
        start_mqtt()
    addr = lan_address()
    print(f"\n  Safi-Air server\n  Dashboard : http://localhost:{PORT}   (phone on the same Wi-Fi: http://{addr}:{PORT})"
          f"\n  Simulator : http://localhost:{PORT}/simulator\n  Database  : {DB_PATH}"
          f"\n  MQTT      : {MQTT_HOST if MQTT_ENABLED else 'off'}  topics {MQTT_TOPIC_BASE}/+/..."
          f"\n  Discovery : UDP {DISCOVERY_PORT}\n"
          + ("  WARNING: API_KEY is the public default - set your own in server/.env\n" if API_KEY == "change-me-device-key" else ""))
    app.run(host="0.0.0.0", port=PORT, threaded=True, load_dotenv=False)   # .env is read by load_env_file()
