#!/usr/bin/env python3
"""Fail when critical constrained-target stack frames regress."""

import argparse
import re
from pathlib import Path


LINK_LIMITS = (
    ("FlovaMqtt::connect", re.compile(r"FlovaMqtt::connect\("), 192),
    ("ArduinoDeviceLink::startMqttSession", re.compile(r"ArduinoDeviceLink::startMqttSession\("), 384),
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
    ("drainConfiguration", re.compile(r"drainConfiguration\("), 384),
    ("startConfigurationRestore", re.compile(r"startConfigurationRestore\("), 256),
    ("stepConfigurationWork", re.compile(r"stepConfigurationWork\(\)"), 256),
    ("stepConfigurationCandidate", re.compile(r"stepConfigurationCandidate\(\)"), 256),
    ("stepConfigurationDigest", re.compile(r"stepConfigurationDigest\(\)"), 256),
    ("stepConfigurationSemantic", re.compile(r"stepConfigurationSemantic\(\)"), 256),
    ("stepConfigurationReferences", re.compile(r"stepConfigurationReferences\(\)"), 256),
    ("stepConfigurationApply", re.compile(r"stepConfigurationApply\(\)"), 256),
    ("validateConfigurationUnit", re.compile(r"validateConfigurationUnit\("), 256),
    ("finishConfigurationApply", re.compile(r"finishConfigurationApply\(\)"), 256),
    ("finishConfigurationVerification", re.compile(r"finishConfigurationVerification\(\)"), 256),
    ("processOta", re.compile(r"FlovaClient::processOta\(\)"), 512),
    ("sendSchedulingDeclarations", re.compile(r"sendSchedulingDeclarations\(\)"), 512),
    ("handleCommand", re.compile(r"handleCommand\("), 512),
    ("dispatchPendingFrame", re.compile(r"dispatchPendingFrame\(\)"), 256),
    ("Device::receive", re.compile(r"Device::receive\(const flova::Message&\)"), 128),
    ("ArduinoFlovaLink::accept", re.compile(r"ArduinoFlovaLink::accept\("), 64),
    ("Device::reserveCommand", re.compile(r"Device::reserveCommand\("), 384),
    ("Device::replyStorageUnavailable", re.compile(r"Device::replyStorageUnavailable\("), 384),
    ("CommandOutcomes::store", re.compile(r"CommandOutcomes::store\("), 128),
    ("Device::publishBatch", re.compile(r"Device::publishBatch\("), 128),
    ("ArduinoFlovaLink::sendStateBatch", re.compile(r"ArduinoFlovaLink::sendStateBatch\("), 512),
    ("ArduinoDeviceLink::publishState", re.compile(r"ArduinoDeviceLink::publishState\("), 384),
)

OPTIONAL_LIMITS = {
    "sendSchedulingDeclarations",
    "handleCommand",
    # With schedule restoration removed, these are inlined into the checked
    # stepConfigurationWork frame (confirmed by the linked symbol table).
    "stepConfigurationSemantic",
    "finishConfigurationApply",
}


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
        limits = PROFILES[target]
        usages = {name: -1 for name, _, _ in limits}
        for path in directory.rglob("*.su"):
            for line in path.read_text(errors="replace").splitlines():
                parts = line.split("\t")
                if len(parts) < 3 or not parts[1].isdigit():
                    continue
                signature, size = parts[0], int(parts[1])
                for name, pattern, _ in limits:
                    if pattern.search(signature):
                        usages[name] = max(usages[name], size)

        for name, _, limit in limits:
            actual = usages[name]
            if actual < 0:
                if name in OPTIONAL_LIMITS:
                    print(f"{target} {name}: inlined (caller frame checked)")
                else:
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
