#!/usr/bin/env sh
set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo_dir"
failed=0

forbid() {
  label=$1
  shift
  rc=0
  rg "$@" || rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "error: $label" >&2
    failed=1
  elif [ "$rc" -ne 1 ]; then
    echo "error: ripgrep failed (exit $rc) while checking: $label" >&2
    exit 2
  fi
}

forbid "portable SDK includes a platform header" \
  -n '#include[[:space:]]*[<"](Arduino|ESP|WiFi|FS|LittleFS)' \
  packages/flova-embedded-sdk/include

# A deleted special member (= delete;) does not free memory.
forbid "portable SDK uses an allocating or Arduino value type" \
  -n '\bString\b|std::(string|vector|map)|\bnew\b|\bdelete\b[[:space:]]*[^;[:space:]]' \
  packages/flova-embedded-sdk/include

# FlovaSoftApPortal.h contains only HTML/JavaScript literals, including JS throw.
forbid "firmware code uses RTTI or exceptions" \
  -n -g '!FlovaSoftApPortal.h' '\b(dynamic_cast|typeid|throw)[[:space:]<(]' packages examples test

if find packages/flova-embedded-sdk -type f \
    \( -name 'FlovaTransport.h' \
       -o -name 'FlovaTypes.h' -o -name 'FlovaDevice.cpp' \) | grep -q .; then
  echo "error: legacy device runtime returned" >&2
  failed=1
fi

forbid "board selection leaked into shared runtime code" \
  -n '#if.*defined\((ESP32|ESP8266)\)' \
  packages/flova-embedded-sdk packages/flova-arduino/include/FlovaArduino.h

forbid "board facade must use composition, not inheritance" \
  -n 'class[[:space:]]+FlovaEsp(32|8266)[[:space:]]*:' \
  packages/flova-esp32 packages/flova-esp8266

[ "$failed" -eq 0 ] || exit 1
echo "Flova layer checks passed"
