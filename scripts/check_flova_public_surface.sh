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

if find packages -type f \( -name 'Flova.h' -o -name 'FlovaCore.h' -o -name 'FlovaResources.h' \) | grep -q .; then
  echo "error: removed compatibility headers are still present" >&2
  failed=1
fi

if find packages -type f -name 'ArduinoFlovaApplicationHardware.h' | grep -q .; then
  echo "error: custom-application pin-mapping adapter is still present" >&2
  failed=1
fi

forbid "custom SDK facades must not register application pins" \
  -n 'digitalOutput\(' \
  packages/flova-arduino/include/FlovaManagedWifi.h \
  packages/flova-esp32/include/FlovaEsp32.h \
  packages/flova-esp32/include/FlovaEsp32Ble.h \
  packages/flova-esp8266/include/FlovaEsp8266.h

forbid "removed public names remain in repository guidance or consumers" \
  -n 'FlovaCore\.h|Flova\.h|FlovaResources\.h|Flova Device SDK|flova-device-sdk|\b(StorageCapabilities|storageCapabilities|FLOVA_LOG|FLOVA_SERIAL_PRINTF|FLOVA_SERIAL_PRINTLN)\b' \
  packages examples test CMakeLists.txt platformio.ini

forbid "internal Flova adapter headers leaked into a normal example" \
  -n '#include[[:space:]]*[<"](FlovaConfiguration|FlovaClientLink|FlovaProvisioningAdapter|FlovaWifiProvisioning|FlovaEsp(32|8266)(Provisioning|Services)|adapters/)' \
  examples/firmware examples/firmware-provisioning examples/datastream-api-esp32 examples/datastream-api-esp8266 examples/board-port-basic

forbid "examples must use explicit targets instead of conditional compilation" \
  -n '^[[:space:]]*#[[:space:]]*(if|ifdef|ifndef|elif)\b' examples -g '*.cpp' -g '*.h'

forbid "board-specific ESP transport or OTA code leaked into Flova Arduino" \
  -n 'ESP32|ESP8266|ESP\.|BearSSL|WiFiClientSecure|ESP8266HTTPClient|HTTPClient\.h|Update\.h|Updater\.h|esp_system\.h|user_interface\.h|HeapSelect|FlovaTlsProfile|ArduinoOtaInstaller' \
  packages/flova-arduino/include -g '*.h'

forbid "provisioning adapters own runtime network, TLS clock, or identity behavior" \
  -n 'beginRuntime|runtimeConnected|clockReady|defaultHardwareId|defaultFirmwareTarget|ArduinoFlovaUtcBootstrap|WiFi\.begin' \
  packages/flova-arduino/include/FlovaProvisioningAdapter.h \
  packages/flova-arduino/include/FlovaSoftApProvisioning.h \
  packages/flova-esp32/include/FlovaEsp32Provisioning.h \
  packages/flova-esp32/include/FlovaEsp32BleProvisioning.h \
  packages/flova-esp8266/include/FlovaEsp8266Provisioning.h

portal="packages/flova-arduino/include/FlovaSoftApPortal.h"
for needle in 'lang="en" dir="ltr"' '#BFFF32' 'Set up your Flova device' 'Return to Flova'; do
  if ! grep -F -q "$needle" "$portal"; then
    echo "error: setup portal is missing required English LTR design marker: $needle" >&2
    failed=1
  fi
done

forbid "runtime services own setup-channel behavior" \
  -n 'startProvisioning|stopProvisioning|requiresRestartBeforeProvisioning' \
  packages/flova-arduino/include/FlovaRuntimeServices.h \
  packages/flova-esp32/include/FlovaEsp32Services.h \
  packages/flova-esp8266/include/FlovaEsp8266Services.h

[ "$failed" -eq 0 ] || exit 1
echo "Flova public-surface checks passed"
