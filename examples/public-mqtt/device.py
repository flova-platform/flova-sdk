"""Simulated relay using paho-mqtt 2. Set FLOVA_HOST, FLOVA_DEVICE_ID and FLOVA_PASSWORD."""

import json
import os
import secrets
import sqlite3
import time

import paho.mqtt.client as mqtt


def apply(db, route, body):
    """Save simulated state and the reply atomically before acknowledging."""
    with db:
        if route == "settings":
            revision = body["revision"]
            db.execute(
                "INSERT OR REPLACE INTO state VALUES ('settings', ?)",
                (json.dumps(body),),
            )
            return "settings/ack", {"revision": revision, "applied": True}

        command_id = body["command_id"]
        saved = db.execute(
            "SELECT value FROM state WHERE key=?", (command_id,)
        ).fetchone()
        if saved:
            return "result", json.loads(saved[0])
        expiry = body.get("expires_at_utc_ms") or 0
        if expiry and expiry <= time.time_ns() // 1_000_000:
            answer = dict(body, status="rejected", error_code="expired")
        elif body["key"] != "relay" or type(body["value"]) is not bool:
            answer = dict(body, status="rejected", error_code="invalid_value")
        else:
            db.execute(
                "INSERT OR REPLACE INTO state VALUES ('relay', ?)",
                (json.dumps(body["value"]),),
            )
            answer = dict(body, status="ok")
        db.execute("INSERT INTO state VALUES (?, ?)", (command_id, json.dumps(answer)))
        db.execute(
            "DELETE FROM state WHERE key NOT IN ('settings', 'relay') "
            "AND rowid NOT IN (SELECT rowid FROM state WHERE key NOT IN ('settings', 'relay') "
            "ORDER BY rowid DESC LIMIT 1000)"
        )
        return "result", answer


def session(db, device, host, port, password):
    epoch = secrets.token_hex(8)
    user = "p-" + device
    prefix = f"flova/1/{device}/{epoch}/"
    client = mqtt.Client(
        mqtt.CallbackAPIVersion.VERSION2,
        client_id=f"{user}:{epoch}",
        clean_session=True,
        reconnect_on_failure=False,
    )
    client.tls_set(ca_certs=os.getenv("FLOVA_CA"))
    client.username_pw_set(user, password)
    client.will_set(prefix + "offline", b"", qos=1)
    next_report = float("inf")

    def connected(c, _, flags, reason, properties):
        if reason.is_failure:
            raise ConnectionError(str(reason))
        c.subscribe(
            [(prefix + key, 1) for key in ("command/relay", "settings", "status")]
        )

    def subscribed(c, _, mid, reasons, properties):
        nonlocal next_report
        if any(reason.is_failure for reason in reasons):
            raise ConnectionError("Subscription rejected")
        next_report = 0

    def received(c, _, msg):
        route = msg.topic[len(prefix) :]
        if msg.retain or len(msg.payload) > 512:
            return
        try:
            body = json.loads(msg.payload)
            if not isinstance(body, dict):
                return
            if route == "status":
                print("Server", body, flush=True)
                return
            topic, answer = apply(db, route, body)
        except (ValueError, KeyError, TypeError) as error:
            print("Ignoring malformed payload:", error, flush=True)
            return
        c.publish(
            prefix + topic,
            json.dumps(answer, separators=(",", ":"), ensure_ascii=False),
            1,
        )
        print(topic, answer, flush=True)

    client.on_connect = connected
    client.on_subscribe = subscribed
    client.on_message = received
    client.connect(host, port, 45)
    try:
        while client.loop(timeout=1) == mqtt.MQTT_ERR_SUCCESS:
            if time.monotonic() >= next_report:
                client.publish(prefix + "heartbeat", b"", 1)
                client.publish(prefix + "ds/temperature", "21.5", 1)
                next_report = time.monotonic() + 30
    finally:
        if client.is_connected():
            client.publish(prefix + "offline", b"", 1)
            client.disconnect()


if __name__ == "__main__":
    device = os.environ["FLOVA_DEVICE_ID"]
    db = sqlite3.connect(f"relay-{device}.sqlite")
    db.execute("CREATE TABLE IF NOT EXISTS state (key TEXT PRIMARY KEY, value TEXT)")
    while True:
        try:
            session(
                db,
                device,
                os.environ["FLOVA_HOST"],
                int(os.getenv("FLOVA_PORT", "8883")),
                os.environ["FLOVA_PASSWORD"],
            )
        except OSError as error:
            print(error, flush=True)
        time.sleep(5)
