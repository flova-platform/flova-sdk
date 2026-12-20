#!/usr/bin/env sh
set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo_dir"

forbid() {
  label=$1
  shift
  rc=0
  rg "$@" || rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "error: $label" >&2
    exit 1
  elif [ "$rc" -ne 1 ]; then
    echo "error: ripgrep failed (exit $rc) while checking: $label" >&2
    exit 2
  fi
}

paths="packages/flova-esp32/include/FlovaEsp32.h packages/flova-esp8266/include/FlovaEsp8266.h"
pattern='WiFi\.(begin|mode|disconnect|softAP)|server\.(begin|stop)|ESP\.(restart|reboot)|\b(configTime|pinMode|digitalWrite|analogWrite)[[:space:]]*\('

forbid "board facades must delegate network, server, GPIO, clock, and restart work to their services" \
  -n -e "$pattern" $paths

# FlovaClient is the single owner of private storage startup. Keeping startup
# out of board facades prevents direct SDK compositions from silently using an
# unmounted filesystem, while also preventing board wrappers from mounting it
# twice.
rc=0
storage_matches=$(rg -o 'storage_\.begin\(\)' packages/flova-arduino/include/FlovaArduino.h) || rc=$?
if [ "$rc" -ne 0 ] && [ "$rc" -ne 1 ]; then
  echo "error: ripgrep failed (exit $rc) while counting storage_.begin()" >&2
  exit 2
fi
if [ -z "$storage_matches" ]; then
  storage_starts=0
else
  storage_starts=$(printf '%s\n' "$storage_matches" | wc -l | tr -d ' ')
fi
if [ "$storage_starts" -ne 1 ]; then
  echo "error: FlovaClient must initialize storage exactly once" >&2
  exit 1
fi

storage_wrappers="packages/flova-esp32/include/FlovaEsp32.h packages/flova-esp8266/include/FlovaEsp8266.h"
forbid "board facades must delegate private storage startup to FlovaClient" \
  -n -e 'storage_\.begin\(\)|beginStorage\(' $storage_wrappers

echo "ESP service-ownership checks passed"
