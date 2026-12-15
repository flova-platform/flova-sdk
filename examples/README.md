# Optional Arduino features

All four features default to off. Define only the flags you need before the first Flova include. For multi-file projects, use project-wide PlatformIO `build_flags` so every file sees the same settings.

| Define to `1` | Board | Effect |
| --- | --- | --- |
| `FLOVA_ENABLE_SOFTAP` | `FlovaEsp32`, `FlovaEsp8266` | Allow Wi-Fi setup and recovery over a temporary access point. |
| `FLOVA_ENABLE_BLE_PROVISIONING` | `FlovaEsp32Ble` | Allow first-time pairing and setup over Bluetooth. |
| `FLOVA_ENABLE_BLE_CONTROL` | `FlovaEsp32Ble` | Allow nearby control with an enrolled identity. |
| `FLOVA_ENABLE_OTA` | ESP32, ESP8266 | Include the update installer and enable OTA. Use a compatible partition layout. |

For simultaneous Bluetooth and hotspot setup, use `FlovaEsp32Ble` and enable both `FLOVA_ENABLE_BLE_PROVISIONING` and `FLOVA_ENABLE_SOFTAP`. Build `pio run -e esp32-dual-setup` for an LED example with nearby control. On an unclaimed board the first accepted handoff closes both channels. An existing Bluetooth owner cannot be bypassed through the hotspot. Hotspot setup alone does not pair a phone for nearby control. Keep the dual profile for reboots and updates so either credential store is available. The hotspot is open unless you set `FLOVA_SETUP_PASSWORD` (8–63 characters).

For example, to set up a new ESP32 over Bluetooth without nearby control or OTA:

```cpp
#define FLOVA_ENABLE_BLE_PROVISIONING 1
#include <FlovaEsp32Ble.h>

FlovaEsp32Ble device;
```

Without a setup method, the board needs saved credentials. A control-only build also needs a previously paired identity. For simultaneous Wi-Fi and nearby control, use the NimBLE dependency and build flags in the `esp32-local-control` environment. `enableOta(true)` alone cannot add an installer to a build compiled without OTA.
