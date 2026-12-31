#!/usr/bin/env sh
set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo_dir"

paths="
packages/flova-embedded-sdk/include/FlovaDevice.h
packages/flova-embedded-sdk/include/FlovaCommandResults.h
packages/flova-embedded-sdk/include/FlovaDevicePorts.h
packages/flova-embedded-sdk/include/FlovaValue.h
packages/flova-embedded-sdk/include/FlovaLinkMessages.h
packages/flova-arduino/include/FlovaArduino.h
packages/flova-arduino/include/FlovaOtaInstallation.h
packages/flova-arduino/include/adapters/ArduinoDeviceLink.h
packages/flova-embedded-sdk/include/FlovaLinkPayload.h
"

failed=0
check() {
  label=$1
  pattern=$2
  rc=0
  rg -n -e "$pattern" $paths || rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "error: Link hot path forbids $label" >&2
    failed=1
  elif [ "$rc" -ne 1 ]; then
    echo "error: ripgrep failed (exit $rc) while checking $label" >&2
    exit 2
  fi
}

check dynamic_json 'DynamicJsonDocument|JsonDocument|ArduinoJson|deserializeJson|serializeJson'
# Deleted special member declarations are part of the ownership contract.
check heap_allocation '\b(malloc|calloc|realloc|free)[[:space:]]*\(|\bnew\b|\bdelete\b[[:space:]]*[^;[:space:]]'
check dynamic_container 'std::(vector|map|string)|\b(vector|map)<'
check generic_json_tree 'nlohmann'
check unconditional_yield '(^|[^_[:alnum:]])yield[[:space:]]*\('

rc=0
rg -n 'websocket_[.]handshake[[:space:]]*\(|[.]openLink[[:space:]]*\(' \
  packages/flova-arduino/include/adapters/ArduinoDeviceLink.h \
  packages/flova-esp32/include/FlovaEsp32Platform.h \
  packages/flova-esp8266/include/FlovaEsp8266Platform.h || rc=$?
if [ "$rc" -eq 0 ]; then
  echo "error: normal Device Link connection must use cooperative start/poll states" >&2
  failed=1
elif [ "$rc" -ne 1 ]; then
  echo "error: ripgrep failed (exit $rc) while checking cooperative connect" >&2
  exit 2
fi

[ "$failed" -eq 0 ] || exit 1
echo "Flova Link hot-path checks passed"
