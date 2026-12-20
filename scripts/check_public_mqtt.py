#!/usr/bin/env python3
"""Exercise the examples against an isolated TLS broker. No Flova credentials required."""

import argparse
import json
import os
import queue
import re
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from pathlib import Path

import paho.mqtt.client as mqtt
from local_mqtt import HOST, local_broker

EXAMPLES = Path(__file__).resolve().parents[1] / "examples/public-mqtt"


def exercise(node_red=None):
    device = str(uuid.uuid4())
    messages = queue.Queue()
    with (
        local_broker() as (ctx, _, port, crt, container),
        tempfile.TemporaryDirectory() as work,
    ):
        env = dict(
            os.environ,
            FLOVA_HOST=HOST,
            FLOVA_PORT=str(port),
            FLOVA_DEVICE_ID=device,
            FLOVA_PASSWORD="test",
            FLOVA_CA=str(crt),
            NODE_EXTRA_CA_CERTS=str(crt),
        )
        command = [sys.executable, str(EXAMPLES / "device.py")]
        if node_red:
            # Use an isolated, headless runtime with mqtt installed alongside Node-RED.
            (Path(work) / "settings.js").write_text(
                "module.exports={uiPort:false,httpRoot:false,functionExternalModules:true};"
            )
            (Path(work) / "flows.json").write_bytes(
                (EXAMPLES / "node-red.json").read_bytes()
            )
            command = [node_red, "-u", work, "flows.json"]
        peer = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        peer.tls_set_context(ctx)
        subscribed = threading.Event()
        peer.on_subscribe = lambda c, u, mid, reasons, props: subscribed.set()
        peer.on_message = lambda c, u, msg: messages.put((msg.topic, msg.payload))
        peer.connect(HOST, port)
        peer.loop_start()
        peer.subscribe(f"flova/1/{device}/+/#", 1)
        if not subscribed.wait(10):
            peer.disconnect()
            peer.loop_stop()
            raise TimeoutError("MQTT subscribe ACK not received within 10 seconds")
        process = subprocess.Popen(command, env=env, cwd=work)
        try:

            def receive(route):
                deadline = time.monotonic() + 15
                while (remaining := deadline - time.monotonic()) > 0:
                    try:
                        topic, payload = messages.get(timeout=remaining)
                    except queue.Empty:
                        break
                    if topic.endswith("/" + route):
                        return topic, payload
                raise TimeoutError(f"No MQTT message for {route} within 15 seconds")

            topic, data = receive("heartbeat")
            prefix = topic.removesuffix("heartbeat")
            assert (
                re.fullmatch(f"flova/1/{device}/[a-f0-9]{{16}}/", prefix)
                and data == b""
            )
            assert receive("ds/temperature") == (prefix + "ds/temperature", b"21.5")
            cmd = {
                "command_id": str(uuid.uuid4()),
                "key": "relay",
                "value": False,
                "desired_version": 1,
            }
            for _ in range(2):
                peer.publish(prefix + "command/relay", json.dumps(cmd), 1)
                assert json.loads(receive("result")[1]) == dict(cmd, status="ok")
            cmd.update(command_id=str(uuid.uuid4()), expires_at_utc_ms=1, value=True)
            peer.publish(prefix + "command/relay", json.dumps(cmd), 1)
            assert json.loads(receive("result")[1])["error_code"] == "expired"
            if not node_red:
                peer.publish(
                    prefix + "settings", '{"revision":42,"values":{"x":false}}', 1
                )
                assert json.loads(receive("settings/ack")[1]) == {
                    "revision": 42,
                    "applied": True,
                }
            process.kill()
            assert receive("offline") == (prefix + "offline", b"")
            if not node_red:
                epoch = uuid.uuid4().hex[:16]
                sample = f"flova/1/{device}/{epoch}/ds/temperature"
                subprocess.run(
                    [
                        "docker",
                        "exec",
                        container,
                        "mosquitto_pub",
                        "-h",
                        HOST,
                        "-p",
                        "8883",
                        "--cafile",
                        "/bench/cert.pem",
                        "-i",
                        f"p-{device}:{epoch}",
                        "-u",
                        f"p-{device}",
                        "-P",
                        "test",
                        "-q",
                        "1",
                        "-k",
                        "45",
                        "-t",
                        sample,
                        "-m",
                        "21.5",
                    ],
                    check=True,
                    timeout=10,
                )
                assert receive("ds/temperature") == (sample, b"21.5")
                print("Passed Mosquitto CLI")
            print("Passed", "Node-RED" if node_red else "Python")
        finally:
            if process.poll() is None:
                process.kill()
            process.wait()
            peer.disconnect()
            peer.loop_stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--node-red", help="path to the optional Node-RED executable")
    args = parser.parse_args()
    exercise()
    if args.node_red:
        exercise(args.node_red)
