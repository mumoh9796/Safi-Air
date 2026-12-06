"""MQTT ingestion: subscribes to the device topics and stores every message.

Topics (BASE = MQTT_TOPIC_BASE):
  BASE/<device>/telemetry  -> readings table (+ processing)
  BASE/<device>/alert      -> same record, flagged as an event (deduplicated by seq)
  BASE/<device>/status     -> "online" / "offline" (device last-will)
  BASE/<device>/cmd        <- commands published by the API (silence, test, calibrate)

Started automatically by API/main.py, or standalone:  python mqtt_ingest.py
"""
import json
import logging
import os
import sys
import threading
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "API"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import paho.mqtt.client as mqtt  # noqa: E402

import db  # noqa: E402
from processing import process_reading  # noqa: E402

log = logging.getLogger("mqtt_ingest")

MQTT_HOST = os.getenv("MQTT_HOST", "broker.hivemq.com")
MQTT_PORT = int(os.getenv("MQTT_PORT", "1883"))
MQTT_USER = os.getenv("MQTT_USER", "")
MQTT_PASS = os.getenv("MQTT_PASS", "")
MQTT_TOPIC_BASE = os.getenv("MQTT_TOPIC_BASE", "meru/cic3350/groupXX")

_client = None
stats = {"connected": False, "messages": 0, "stored": 0, "duplicates": 0, "errors": 0}


def handle_message(topic: str, payload: bytes) -> None:
    """Parse one MQTT message and store it. Separate from paho so it can be unit-tested."""
    parts = topic.split("/")
    if len(parts) < 2:
        return
    device_id, kind = parts[-2], parts[-1]
    stats["messages"] += 1
    if kind == "status":
        db.set_device_status(device_id, payload.decode(errors="replace").strip() or "unknown")
        return
    if kind not in ("telemetry", "alert"):
        return
    try:
        rec = json.loads(payload)
        rec.setdefault("device_id", device_id)
        rec.setdefault("via", "mqtt")
        if "seq" not in rec:
            raise ValueError("missing seq")
        with db.write_lock(), db.connect() as conn:
            if db.insert_reading(conn, rec):
                process_reading(conn, rec)
                stats["stored"] += 1
            else:
                stats["duplicates"] += 1
    except Exception as e:  # bad payloads must never kill the subscriber
        stats["errors"] += 1
        log.warning("bad message on %s: %s", topic, e)


def _on_connect(client, userdata, flags, reason_code, properties=None):
    stats["connected"] = True
    client.subscribe(f"{MQTT_TOPIC_BASE}/+/telemetry", qos=1)
    client.subscribe(f"{MQTT_TOPIC_BASE}/+/alert", qos=1)
    client.subscribe(f"{MQTT_TOPIC_BASE}/+/status", qos=1)
    log.info("MQTT connected to %s, listening on %s/+/...", MQTT_HOST, MQTT_TOPIC_BASE)


def _on_disconnect(client, userdata, *args):
    stats["connected"] = False
    log.warning("MQTT disconnected - paho will reconnect")


def _on_message(client, userdata, msg):
    handle_message(msg.topic, msg.payload)


def start(background: bool = True):
    global _client
    db.init_db()
    try:
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="")
    except AttributeError:  # paho-mqtt 1.x
        client = mqtt.Client()
    if MQTT_USER:
        client.username_pw_set(MQTT_USER, MQTT_PASS)
    client.on_connect = _on_connect
    client.on_disconnect = _on_disconnect
    client.on_message = _on_message
    client.reconnect_delay_set(1, 30)
    client.connect_async(MQTT_HOST, MQTT_PORT, keepalive=30)
    _client = client
    if background:
        client.loop_start()
    else:
        client.loop_forever()
    return client


def publish_command(device_id: str, command: str) -> bool:
    if _client is None or not stats["connected"]:
        return False
    info = _client.publish(f"{MQTT_TOPIC_BASE}/{device_id}/cmd", command, qos=1)
    return info.rc == mqtt.MQTT_ERR_SUCCESS


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO)
    start(background=False)
