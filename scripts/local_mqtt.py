"""Temporary TLS broker for local MQTT checks."""

import contextlib
import os
import socket
import ssl
import subprocess
import tempfile
import time
from pathlib import Path

HOST = "127.0.0.1"


@contextlib.contextmanager
def local_broker():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        key, crt = root / "key.pem", root / "cert.pem"
        subprocess.run(
            [
                "openssl",
                "req",
                "-newkey",
                "rsa:2048",
                "-nodes",
                "-x509",
                "-days",
                "1",
                "-subj",
                "/CN=localhost",
                "-addext",
                "subjectAltName=IP:127.0.0.1",
                "-keyout",
                key,
                "-out",
                crt,
            ],
            check=True,
            stderr=subprocess.DEVNULL,
        )
        ctx = ssl.create_default_context(cafile=str(crt))
        server = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.maximum_version = server.maximum_version = ssl.TLSVersion.TLSv1_2
        server.load_cert_chain(crt, key)
        # Temporary test-only credentials in a private directory.
        (root / "mosquitto.conf").write_text(
            "listener 8883\nallow_anonymous true\ncertfile /bench/cert.pem\nkeyfile /bench/key.pem\nset_tcp_nodelay true\n"
        )
        container = subprocess.check_output(
            [
                "docker",
                "run",
                "-d",
                "--rm",
                "--user",
                f"{os.getuid()}:{os.getgid()}",
                "-p",
                "127.0.0.1::8883",
                "-v",
                f"{root}:/bench:ro,Z",
                "eclipse-mosquitto:2",
                "mosquitto",
                "-c",
                "/bench/mosquitto.conf",
            ],
            text=True,
        ).strip()
        try:
            port = int(
                subprocess.check_output(
                    ["docker", "port", container, "8883/tcp"], text=True
                )
                .strip()
                .split(":")[-1]
            )
            for _ in range(50):
                try:
                    with ctx.wrap_socket(
                        socket.create_connection((HOST, port), 2), server_hostname=HOST
                    ):
                        break
                except OSError:
                    time.sleep(0.1)
                    if _ == 49:
                        subprocess.run(["docker", "logs", container], check=False)
                        raise
            yield ctx, server, port, crt, container
        finally:
            subprocess.run(
                ["docker", "rm", "-f", container], stdout=subprocess.DEVNULL, check=True
            )
