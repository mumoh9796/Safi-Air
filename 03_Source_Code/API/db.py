"""SQLite storage layer for the CO monitoring system.

SQLite keeps the demo self-contained (one file, no server). The schema and the
SQL used here are portable to PostgreSQL if the system is moved to a hosted DB.
"""
import os
import sqlite3
import threading
import time
from pathlib import Path

DB_PATH = os.getenv("DB_PATH", str(Path(__file__).resolve().parent.parent / "data" / "co_monitor.db"))
_write_lock = threading.Lock()

SCHEMA = """
CREATE TABLE IF NOT EXISTS readings (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id    TEXT    NOT NULL,
    seq          INTEGER NOT NULL,
    ts           INTEGER NOT NULL,          -- effective unix time (device clock, or server receive time)
    device_ts    INTEGER,                   -- raw device timestamp (0 if NTP not synced)
    received_at  INTEGER NOT NULL,
    uptime_s     INTEGER,
    co_ppm       REAL, co_ppm_min REAL, co_ppm_max REAL,
    co_mv        REAL, rs_r0 REAL,
    co_adc       INTEGER,                   -- raw 12-bit ADC count (0..4095)
    sensor_fault TEXT,                      -- ok | no_signal | adc_saturated
    temp_c       REAL, humidity REAL, heat_index REAL,
    level        TEXT,
    heat_alert   INTEGER, dht_ok INTEGER, mq7_ready INTEGER,
    rssi         INTEGER, heap_free INTEGER, fs_used INTEGER,
    via          TEXT,                      -- mqtt | http | buffer  (which path delivered it)
    event        TEXT,
    UNIQUE(device_id, seq)                  -- de-duplication: same record via MQTT and HTTP is stored once
);
CREATE INDEX IF NOT EXISTS idx_readings_dev_ts ON readings(device_id, ts);

CREATE TABLE IF NOT EXISTS alerts (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id    TEXT NOT NULL,
    ts           INTEGER NOT NULL,
    level        TEXT NOT NULL,
    prev_level   TEXT,
    co_ppm       REAL,
    temp_c       REAL,
    reason       TEXT,
    source       TEXT,                      -- device | cloud
    acknowledged INTEGER DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_alerts_dev_ts ON alerts(device_id, ts);

CREATE TABLE IF NOT EXISTS devices (
    device_id    TEXT PRIMARY KEY,
    first_seen   INTEGER,
    last_seen    INTEGER,
    last_level   TEXT,
    last_via     TEXT,
    status       TEXT                       -- online | offline (from MQTT last-will)
);

CREATE TABLE IF NOT EXISTS hourly_stats (
    device_id    TEXT NOT NULL,
    hour_start   INTEGER NOT NULL,
    n            INTEGER NOT NULL,
    co_sum       REAL, co_max REAL,
    temp_sum     REAL, temp_n INTEGER,
    hum_sum      REAL,
    PRIMARY KEY (device_id, hour_start)
);
"""

READING_FIELDS = [
    "co_ppm", "co_ppm_min", "co_ppm_max", "co_mv", "rs_r0", "co_adc", "sensor_fault", "temp_c", "humidity",
    "heat_index", "level", "heat_alert", "dht_ok", "mq7_ready", "rssi", "heap_free",
    "fs_used", "via", "event", "uptime_s",
]


def connect() -> sqlite3.Connection:
    Path(DB_PATH).parent.mkdir(parents=True, exist_ok=True)
    conn = sqlite3.connect(DB_PATH, timeout=10, check_same_thread=False)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA journal_mode=WAL")
    conn.execute("PRAGMA foreign_keys=ON")
    return conn


MIGRATIONS = [  # columns added after the first release; applied once to older databases
    ("readings", "co_adc", "INTEGER"),
    ("readings", "sensor_fault", "TEXT"),
]


def init_db() -> None:
    with connect() as conn:
        conn.executescript(SCHEMA)
        for table, col, typ in MIGRATIONS:
            cols = {r["name"] for r in conn.execute(f"PRAGMA table_info({table})")}
            if col not in cols:
                conn.execute(f"ALTER TABLE {table} ADD COLUMN {col} {typ}")


def write_lock() -> threading.Lock:
    return _write_lock


def insert_reading(conn: sqlite3.Connection, r: dict) -> bool:
    """Insert one reading. Returns False if it was a duplicate (already stored)."""
    now = int(time.time())
    device_ts = int(r.get("ts") or 0)
    # buffered records keep their device timestamp; unsynced clocks fall back to receive time
    ts = device_ts if 1_600_000_000 < device_ts <= now + 300 else now
    values = {k: r.get(k) for k in READING_FIELDS}
    for b in ("heat_alert", "dht_ok", "mq7_ready"):
        if values[b] is not None:
            values[b] = int(bool(values[b]))
    cols = ["device_id", "seq", "ts", "device_ts", "received_at"] + READING_FIELDS
    params = [r["device_id"], int(r["seq"]), ts, device_ts, now] + [values[k] for k in READING_FIELDS]
    cur = conn.execute(
        f"INSERT OR IGNORE INTO readings ({','.join(cols)}) VALUES ({','.join('?' * len(cols))})",
        params,
    )
    if cur.rowcount == 0:
        return False
    r["_ts"] = ts
    conn.execute(
        """INSERT INTO devices(device_id, first_seen, last_seen, last_level, last_via, status)
           VALUES (?,?,?,?,?, 'online')
           ON CONFLICT(device_id) DO UPDATE SET
             last_seen=MAX(last_seen, excluded.last_seen),
             last_level=CASE WHEN excluded.last_seen >= last_seen THEN excluded.last_level ELSE last_level END,
             last_via=excluded.last_via, status='online'""",
        (r["device_id"], ts, ts, r.get("level"), r.get("via")),
    )
    return True


def set_device_status(device_id: str, status: str) -> None:
    with _write_lock, connect() as conn:
        conn.execute(
            """INSERT INTO devices(device_id, first_seen, last_seen, status) VALUES (?,?,?,?)
               ON CONFLICT(device_id) DO UPDATE SET status=excluded.status""",
            (device_id, int(time.time()), int(time.time()), status),
        )
