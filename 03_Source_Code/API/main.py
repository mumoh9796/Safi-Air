"""REST API + dashboard host for the CO monitoring system.

Run (from 03_Source_Code):
    pip install -r requirements.txt
    python -m uvicorn main:app --app-dir API --host 0.0.0.0 --port 8000

Settings come from environment variables. To keep them in a file instead, copy
03_Source_Code/.env.example to 03_Source_Code/.env and fill it in (never commit .env).

Write endpoints need header  X-API-Key: <API_KEY>  (same value as in the firmware config.h).
Interactive API docs: http://<server>:8000/docs
"""
import csv
import io
import logging
import os
import sys
import time
from contextlib import asynccontextmanager
from pathlib import Path
from typing import List, Optional

from fastapi import Depends, FastAPI, Header, HTTPException, Query
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import StreamingResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel, ConfigDict, Field

ROOT = Path(__file__).resolve().parent.parent


def load_env_file(path: Path) -> None:
    """Load KEY=VALUE lines from a .env file. Variables already set in the shell win."""
    if not path.is_file():
        return
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        key, value = key.strip(), value.strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
            value = value[1:-1]
        if key and value:          # empty values = "not set", keep the code defaults
            os.environ.setdefault(key, value)


load_env_file(ROOT / ".env")   # must run before db / mqtt_ingest read their settings
sys.path.insert(0, str(ROOT / "Cloud_Processing"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import db  # noqa: E402
from processing import compute_stats, process_reading  # noqa: E402
from peak_model import analyse_peaks  # noqa: E402

API_KEY = os.getenv("API_KEY") or "change-me-device-key"   # never allow an empty key
MQTT_ENABLED = os.getenv("MQTT_ENABLED", "1") == "1"
log = logging.getLogger("api")
logging.basicConfig(level=logging.INFO)


@asynccontextmanager
async def lifespan(app: FastAPI):
    db.init_db()
    if MQTT_ENABLED:
        import mqtt_ingest
        mqtt_ingest.start(background=True)
    yield


app = FastAPI(title="CO Monitoring API", version="1.0", lifespan=lifespan)
app.add_middleware(CORSMiddleware, allow_origins=["*"], allow_methods=["*"], allow_headers=["*"])


# ---------------------------------------------------------------- models
class Reading(BaseModel):
    model_config = ConfigDict(extra="ignore")
    device_id: str = Field(min_length=1, max_length=64)
    seq: int = Field(ge=0)
    ts: Optional[int] = 0
    uptime_s: Optional[int] = None
    co_ppm: Optional[float] = Field(None, ge=0, le=10000)
    co_ppm_min: Optional[float] = None
    co_ppm_max: Optional[float] = None
    co_mv: Optional[float] = None
    rs_r0: Optional[float] = None
    co_adc: Optional[int] = Field(None, ge=0, le=4095)
    sensor_fault: Optional[str] = None
    temp_c: Optional[float] = Field(None, ge=-40, le=125)
    humidity: Optional[float] = Field(None, ge=0, le=100)
    heat_index: Optional[float] = None
    level: Optional[str] = Field("normal", pattern="^(normal|warning|danger)$")
    prev_level: Optional[str] = None
    event: Optional[str] = None
    heat_alert: Optional[bool] = None
    dht_ok: Optional[bool] = None
    mq7_ready: Optional[bool] = True
    rssi: Optional[int] = None
    heap_free: Optional[int] = None
    fs_used: Optional[int] = None
    via: Optional[str] = "http"


class Batch(BaseModel):
    device_id: str
    readings: List[Reading] = Field(max_length=500)


class Command(BaseModel):
    command: str = Field(pattern="^(silence|test|calibrate|clear_queue)$")


def require_key(x_api_key: str = Header(default="")):
    if x_api_key != API_KEY:
        raise HTTPException(status_code=401, detail="invalid or missing X-API-Key")


def _store(records: List[dict]) -> dict:
    stored = dup = 0
    with db.write_lock(), db.connect() as conn:
        for r in records:
            if db.insert_reading(conn, r):
                process_reading(conn, r)
                stored += 1
            else:
                dup += 1
    return {"stored": stored, "duplicates": dup}


def _rows(cur):
    return [dict(r) for r in cur.fetchall()]


# ---------------------------------------------------------------- ingest
@app.post("/api/readings", dependencies=[Depends(require_key)], tags=["ingest"])
def post_reading(r: Reading):
    """Single reading (device HTTP fallback path)."""
    return _store([r.model_dump()])


@app.post("/api/readings/batch", dependencies=[Depends(require_key)], tags=["ingest"])
def post_batch(b: Batch):
    """Readings buffered in the device's LittleFS while it was offline."""
    recs = []
    for r in b.readings:
        d = r.model_dump()
        d["device_id"] = b.device_id
        d["via"] = "buffer"
        recs.append(d)
    return _store(recs)


# ---------------------------------------------------------------- read
@app.get("/api/health", tags=["system"])
def health():
    info = {"status": "ok", "time": int(time.time()), "mqtt": None}
    if MQTT_ENABLED:
        import mqtt_ingest
        info["mqtt"] = mqtt_ingest.stats
    return info


@app.get("/api/devices", tags=["read"])
def devices():
    with db.connect() as conn:
        rows = _rows(conn.execute("SELECT * FROM devices ORDER BY last_seen DESC"))
    now = int(time.time())
    for d in rows:
        if d["last_seen"] and now - d["last_seen"] > 60 and d["status"] == "online":
            d["status"] = "stale"
    return rows


@app.get("/api/readings/latest", tags=["read"])
def latest(device_id: str):
    with db.connect() as conn:
        row = conn.execute(
            "SELECT * FROM readings WHERE device_id=? ORDER BY ts DESC, seq DESC LIMIT 1", (device_id,)
        ).fetchone()
    if not row:
        raise HTTPException(404, "no data for this device")
    return dict(row)


@app.get("/api/readings", tags=["read"])
def readings(device_id: str, hours: float = Query(24, gt=0, le=24 * 31), limit: int = Query(5000, le=20000)):
    since = int(time.time() - hours * 3600)
    with db.connect() as conn:
        rows = _rows(conn.execute(
            "SELECT ts, seq, co_ppm, co_ppm_max, temp_c, humidity, heat_index, level, via, rssi "
            "FROM readings WHERE device_id=? AND ts>=? ORDER BY ts DESC LIMIT ?",
            (device_id, since, limit)))
    rows.reverse()
    return rows


@app.get("/api/hourly", tags=["read"])
def hourly(device_id: str, hours: int = Query(48, gt=0, le=24 * 90)):
    since = int(time.time()) - hours * 3600
    with db.connect() as conn:
        rows = _rows(conn.execute(
            "SELECT hour_start, n, ROUND(co_sum/n, 2) AS co_avg, co_max, "
            "ROUND(CASE WHEN temp_n>0 THEN temp_sum/temp_n END, 1) AS temp_avg, "
            "ROUND(hum_sum/n, 1) AS hum_avg FROM hourly_stats "
            "WHERE device_id=? AND hour_start>=? ORDER BY hour_start", (device_id, since)))
    return rows


@app.get("/api/stats", tags=["processing"])
def stats(device_id: str, hours: float = Query(24, gt=0, le=24 * 31)):
    with db.connect() as conn:
        return compute_stats(conn, device_id, hours)


@app.get("/api/patterns", tags=["processing"])
def patterns(device_id: str, days: float = Query(7, gt=0, le=90),
             high_ppm: Optional[float] = Query(None, gt=0, description="override the adaptive 'elevated' threshold")):
    """Time-of-day model: when CO is usually highest, how many times, and the next expected peak."""
    with db.connect() as conn:
        return analyse_peaks(conn, device_id, days, high_ppm)


@app.get("/api/alerts", tags=["read"])
def alerts(device_id: Optional[str] = None, limit: int = Query(50, le=500)):
    q, p = "SELECT * FROM alerts", []
    if device_id:
        q += " WHERE device_id=?"
        p.append(device_id)
    q += " ORDER BY ts DESC LIMIT ?"
    p.append(limit)
    with db.connect() as conn:
        return _rows(conn.execute(q, p))


@app.post("/api/alerts/{alert_id}/ack", dependencies=[Depends(require_key)], tags=["control"])
def ack(alert_id: int):
    with db.write_lock(), db.connect() as conn:
        cur = conn.execute("UPDATE alerts SET acknowledged=1 WHERE id=?", (alert_id,))
    if cur.rowcount == 0:
        raise HTTPException(404, "alert not found")
    return {"ok": True}


@app.post("/api/devices/{device_id}/command", dependencies=[Depends(require_key)], tags=["control"])
def command(device_id: str, c: Command):
    """Downlink over MQTT: silence | test | calibrate | clear_queue."""
    if not MQTT_ENABLED:
        raise HTTPException(503, "MQTT disabled on the server")
    import mqtt_ingest
    if not mqtt_ingest.publish_command(device_id, c.command):
        raise HTTPException(503, "MQTT broker not connected")
    return {"sent": c.command, "device_id": device_id}


@app.get("/api/export.csv", tags=["read"])
def export_csv(device_id: str, hours: float = Query(24, gt=0, le=24 * 31)):
    since = int(time.time() - hours * 3600)
    with db.connect() as conn:
        cur = conn.execute("SELECT * FROM readings WHERE device_id=? AND ts>=? ORDER BY ts", (device_id, since))
        cols = [c[0] for c in cur.description]
        rows = cur.fetchall()
    buf = io.StringIO()
    w = csv.writer(buf)
    w.writerow(cols)
    w.writerows(rows)
    buf.seek(0)
    return StreamingResponse(iter([buf.getvalue()]), media_type="text/csv",
                             headers={"Content-Disposition": f"attachment; filename={device_id}_readings.csv"})


# ---------------------------------------------------------------- dashboard
app.mount("/", StaticFiles(directory=str(ROOT / "Dashboard"), html=True), name="dashboard")
