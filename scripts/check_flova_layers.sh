#!/usr/bin/env sh
set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo_dir"
failed=0

if rg -n '#include[[:space:]]*[<"](Arduino|ESP|WiFi|FS|LittleFS)' \
    packages/flova-embedded-sdk/include; then
  echo "error: portable SDK includes a platform header" >&2
  failed=1
fi

# A deleted special member (= delete;) does not free memory.
if rg -n '\bString\b|std::(string|vector|map)|\bnew\b|\bdelete\b[[:space:]]*[^;[:space:]]' \
    packages/flova-embedded-sdk/include; then
  echo "error: portable SDK uses an allocating or Arduino value type" >&2
  failed=1
fi

# FlovaSoftApPortal.h contains only HTML/JavaScript literals, including JS throw.
if rg -n -g '!FlovaSoftApPortal.h' '\b(dynamic_cast|typeid|throw)[[:space:]<(]' packages examples test; then
  echo "error: firmware code uses RTTI or exceptions" >&2
  failed=1
fi

if find packages/flova-embedded-sdk -type f \
    \( -name 'FlovaTransport.h' \
       -o -name 'FlovaTypes.h' -o -name 'FlovaDevice.cpp' \) | grep -q .; then
  echo "error: legacy device runtime returned" >&2
  failed=1
fi

if rg -n '#if.*defined\((ESP32|ESP8266)\)' \
    packages/flova-embedded-sdk packages/flova-arduino/include/FlovaArduino.h; then
  echo "error: board selection leaked into shared runtime code" >&2
  failed=1
fi

if rg -n 'class[[:space:]]+FlovaEsp(32|8266)[[:space:]]*:' \
    packages/flova-esp32 packages/flova-esp8266; then
  echo "error: board facade must use composition, not inheritance" >&2
  failed=1
fi

[ "$failed" -eq 0 ] || exit 1
echo "Flova layer checks passed"
