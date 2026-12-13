"""Prepare a managed ESP32 after upload without writing secrets to the project."""
import argparse
import getpass
import json
import os
from pathlib import Path
import re
import time
from urllib.request import Request, build_opener, HTTPRedirectHandler
from uuid import UUID

API = "https://api.flova.ir/api/v1"
PROJECT = Path(".flova-project.json")


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, *args):
        return None


def request(path, payload=None, key=None):
    import keyring
    token = key or os.getenv("FLOVA_API_KEY") or keyring.get_password(API, "organization")
    if not token:
        raise ValueError("Run flova login first.")
    data = None if payload is None else json.dumps(payload).encode()
    req = Request(API + path, data=data, headers={
        "Authorization": "Bearer " + token, "Content-Type": "application/json"})
    with build_opener(NoRedirect).open(req, timeout=20) as response:
        return json.load(response)


def exchange(port, message, pattern):
    port.write((message + "\n").encode("ascii"))
    until = time.monotonic() + 12
    while time.monotonic() < until:
        line = port.readline(256).decode("ascii", errors="ignore").strip()
        match = re.fullmatch(pattern, line)
        if match:
            return match.groups()
    raise TimeoutError("No reply from managed ESP32 firmware. Check USB and retry.")


def info(port):
    time.sleep(1.8)
    return exchange(port, "FLV1 INFO", r"FLV1 INFO (esp32-[0-9a-f]{12}) (-|[a-f0-9]{12})")


def prepare(port, template, device=None, rotate=False):
    hardware, tag = info(port)
    data = {"template_id": str(UUID(template)), "hardware_id": hardware, "tag": tag}
    if rotate and not device:
        raise ValueError("Rotation requires an explicit device ID.")
    path = "/devices/ble/enroll"
    if device:
        path = f"/devices/{UUID(device)}/ble/" + ("rotate" if rotate else "prepare")
    result = request(path, data)
    device = str(UUID(device or result["device_id"]))
    if "install" in result:
        if tag != "-" or not re.fullmatch("[a-f0-9]{64}", result["install"]):
            raise ValueError("Unexpected installation response.")
        exchange(port, "FLV1 PUT " + result["install"], "FLV1 SAVED")
        if info(port) != (hardware, result["tag"]):
            raise ValueError("USB identity verification failed.")
    if not re.fullmatch("[a-f0-9]{32}", result["challenge"]):
        raise ValueError("Invalid board challenge.")
    proof, = exchange(port, "FLV1 CHECK " + result["challenge"], "FLV1 PROOF ([a-f0-9]{64})")
    confirmed = request(f"/devices/{device}/ble/confirm", {"proof": proof})
    print("Prepared device", device)
    activation = confirmed["activation"]
    if activation["status"] == "unused":
        import qrcode
        qr = qrcode.QRCode(border=2)
        qr.add_data(activation["qr_payload"])
        qr.print_ascii(tty=False)


def main():
    parser = argparse.ArgumentParser(prog="flova")
    commands = parser.add_subparsers(required=True, dest="command")
    commands.add_parser("login")
    sub = commands.add_parser("project").add_subparsers(required=True, dest="action")
    link = sub.add_parser("link")
    link.add_argument("template", nargs="?")
    link.add_argument("--device")
    usb = commands.add_parser("prepare")
    usb.add_argument("--port", required=True)
    usb.add_argument("--rotate-erased-board", action="store_true")
    args = parser.parse_args()
    if args.command == "login":
        import keyring
        token = getpass.getpass("Organization API key: ").strip()
        if not token:
            parser.error("An organization API key is required.")
        request("/templates", key=token)
        keyring.set_password(API, "organization", token)
    elif args.command == "project":
        template = args.template
        if not template:
            choices = [t for t in request("/templates")["data"]
                       if t["provisioning_transport"] == "ble" and t["published_version_id"]]
            if not choices:
                parser.error("Publish a Bluetooth template first.")
            for n, item in enumerate(choices, 1):
                print(n, item["name"])
            number = int(input("Template number: "))
            if not 1 <= number <= len(choices):
                parser.error("Invalid selection.")
            template = choices[number - 1]["id"]
        template = str(UUID(template))
        detail = request("/templates/" + template)
        if detail["provisioning_transport"] != "ble" or not detail["published_version_id"]:
            parser.error("Select a published Bluetooth template.")
        PROJECT.write_text(json.dumps({"template": template,
                           "device": str(UUID(args.device)) if args.device else None}) + "\n")
    else:
        from serial import Serial
        target = json.loads(PROJECT.read_text())
        with Serial(args.port, 115200, timeout=0.3) as port:
            prepare(port, target["template"], target.get("device"), args.rotate_erased_board)


if __name__ == "__main__":
    main()
