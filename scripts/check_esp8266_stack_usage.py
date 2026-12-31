#!/usr/bin/env python3
"""Fail when critical constrained-target stack frames regress."""

import argparse
import re
from pathlib import Path


LINK_LIMITS = (
    ("ArduinoDeviceLink::loop", re.compile(r"ArduinoDeviceLink::loop\("), 224),
)

ESP32_OTA_LIMITS = (
    ("FlovaEsp32Platform::transferOta", re.compile(r"FlovaEsp32Platform::transferOta\("), 512),
)

ESP8266_LIMITS = LINK_LIMITS + (
    ("setup", re.compile(r"\bvoid setup\(\)$"), 128),
    ("ManagedClaim::accept", re.compile(r"ManagedClaim::accept\("), 384),
    ("startManagedClaim", re.compile(r"FlovaClient::startManagedClaim\("), 128),
    ("completeBootstrap", re.compile(r"completeBootstrap\("), 384),
    ("FlovaClient::recoverManaged", re.compile(r"FlovaClient::recoverManaged\("), 96),
    ("ArduinoDeviceLink::receiveFrames", re.compile(r"ArduinoDeviceLink::receiveFrames\("), 96),
    ("ArduinoDeviceLink::handleFrame", re.compile(r"ArduinoDeviceLink::handleFrame\("), 384),
    ("FlovaSettingsStore::stage", re.compile(r"FlovaSettingsStore::stage\("), 288),
    ("FlovaSettingsStore::installSettings", re.compile(r"FlovaSettingsStore::installSettings\("), 64),
    ("FlovaSettingsStore::receive", re.compile(r"FlovaSettingsStore::receive\("), 96),
    ("processOta", re.compile(r"FlovaClient::processOta\(\)"), 512),
    ("OtaInstallation::stage", re.compile(r"OtaInstallation::stage\("), 128),
    ("OtaInstallation::writeVerified", re.compile(r"OtaInstallation::writeVerified\("), 128),
    ("dispatchPendingFrame", re.compile(r"dispatchPendingFrame\(\)"), 256),
    ("Device::receive", re.compile(r"Device::receive\(const flova::Message&\)$"), 128),
    ("Device::apply", re.compile(r"Device::apply\("), 128),
    ("ArduinoFlovaLink::accept", re.compile(r"ArduinoFlovaLink::accept\("), 64),
    ("Device::applyCommand", re.compile(r"Device::applyCommand\("), 128),
    # acknowledge is inlined into CommandResults::receive on the stock toolchain.
    ("CommandResults::receive", re.compile(r"CommandResults::receive\("), 128),
    ("CommandResults::replyQueueFull", re.compile(r"CommandResults::replyQueueFull\("), 320),
    ("CommandResults::fillReply", re.compile(r"CommandResults::fillReply\("), 128),
    ("CommandResults::flush", re.compile(r"CommandResults::flush\("), 64),
    ("Device::publish", re.compile(r"Device::publish\("), 384),
    ("ArduinoFlovaLink::send", re.compile(r"ArduinoFlovaLink::send\("), 512),
    ("ArduinoDeviceLink::publishState", re.compile(r"ArduinoDeviceLink::publishState\("), 384),
)

PROFILES = {
    'firmware-esp32': LINK_LIMITS,
    'firmware-esp8266': ESP8266_LIMITS,
    'esp32-touch-test-ble': ESP32_OTA_LIMITS,
    'esp8266-touch-test-ota': (
        ('FlovaEsp8266Platform::installOta', re.compile(r'FlovaEsp8266Platform::installOta\('), 768),
    ),
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "profiles", nargs="*", default=["firmware-esp8266"],
        choices=PROFILES,
    )
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    failed = False
    for target in args.profiles:
        directory = root / ".pio" / "build" / target
        if not directory.is_dir():
            print(f"missing {target} build directory: {directory}")
            failed = True
            continue
        limits = PROFILES[target]
        usages = {name: -1 for name, _, _ in limits}
        for path in directory.rglob("*.su"):
            # PlatformIO also emits stack reports for Arduino and vendor libraries.
            location = path.relative_to(directory).parts
            if location[0].startswith("FrameworkArduino") or (
                re.fullmatch(r"lib[0-9a-f]+", location[0]) and not location[1].lower().startswith("flova")
            ):
                continue
            for line in path.read_text(errors="replace").splitlines():
                parts = line.split("\t")
                if len(parts) < 3 or not parts[1].isdigit():
                    continue
                # Arduino templates can also be instantiated in project objects.
                if "/framework-arduinoespressif" in parts[0]:
                    continue
                if parts[2] != "static":
                    print(f"{target} non-static stack usage ({parts[2]}): {parts[0]}")
                    failed = True
                    continue
                signature, size = parts[0], int(parts[1])
                for name, pattern, _ in limits:
                    if pattern.search(signature):
                        usages[name] = max(usages[name], size)

        for name, _, limit in limits:
            actual = usages[name]
            if actual < 0:
                print(f"missing {target} stack-usage record: {name}")
                failed = True
            elif actual > limit:
                print(f"{target} stack frame too large: {name} uses {actual} bytes (limit {limit})")
                failed = True
            else:
                print(f"{target} {name}: {actual} / {limit} bytes")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
