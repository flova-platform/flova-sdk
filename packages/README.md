# Flova packages

These directories are reusable libraries, not application entry points.

| Package | Owns | Must not own |
| --- | --- | --- |
| `flova-embedded-sdk` | Portable `flova::Device`, datastream semantics, bounded configuration and scheduling | Arduino, ESP, GPIO, Wi-Fi, WebSocket, TLS, or filesystem APIs |
| `flova-arduino` | Generic Arduino clocks, storage, logging, bounded Device Link framing, and the board-platform seam | ESP/TLS/updater APIs, product-specific GPIO mappings, or a second domain runtime |
| `flova-linux` | POSIX clock, file storage, logging, and supervisor-owned OTA staging for Linux devices | Arduino, ESP board policy, or a Linux service manager's process lifecycle |
| `flova-esp32` | ESP32 socket/TLS/OTA, setup provisioning, runtime network, boot/storage policy, identity, pin policy, and board composition | Portable SDK semantics or provisioning-owned runtime connectivity |
| `flova-esp8266` | ESP8266 BearSSL/socket/OTA, resource policy, setup provisioning, runtime network, boot/storage, identity, pin policy, and board composition | Portable SDK semantics or provisioning-owned runtime connectivity |

Arduino users who want to keep their own application code should install the
matching board package and include `<FlovaEsp32.h>` or `<FlovaEsp8266.h>`.
Both concrete classes expose the same typed application API; the application
retains ownership of GPIO, sensors, and application work. `begin()` restores
saved networking or starts SoftAP provisioning on a fresh device. These standard
classes own Wi-Fi and managed restart policy starting with 0.5.0.
`FlovaEsp32Ble` provides ESP32 with BLE setup. The device always uses its
network connection for runtime Link traffic. See [nearby control](#nearby-control)
for the separate optional fallback.
Configuration commit acknowledges durable storage. ESP32 and ESP8266 Arduino
apps with declared settings can activate a verified settings-only generation
without rebooting or reconnecting. `FLOVA_PARAMETER_CAPACITY` sizes both the
setting registry and live-update staging area. Defaults are 8 for ESP32 and 4
for ESP8266. Override it across the whole firmware build (for example,
`-DFLOVA_PARAMETER_CAPACITY=12`) and verify available RAM, configuration bank
space and record count before rollout. Read `Setting::value()` when used; an app
that copies the value at startup will not see later changes. Datastream, safety,
and other configuration changes still apply at boot. A failed boot candidate
with a retained predecessor is rejected durably and the board restarts into
the predecessor. Submit a newer generation to retry the change.
The public protocol package is named `flova-link`; generated zcbor headers
remain an internal implementation detail of that package.

`FlovaDevice.h` is the portable runtime. New board ports implement the four
`flova::` service interfaces and compose an explicit board class as shown in
`examples/board-port-basic`.

Linux applications install `Flova::Linux` with CMake and include
`FlovaLinux.h`. `FlovaLinux` owns the POSIX services and MQTT/TLS transport
while applications retain their event loop and hardware ownership.
Raspberry Pi service startup and executable activation remain supervisor
responsibilities.

## Nearby control

ESP32 only. Include `FlovaEsp32LocalControl.h` and call `nearby.run(board)`
after `board.run()` as in [the lamp example](../test/esp32-local-control/main.cpp).
The `esp32-local-control` environment requires `FLOVA_LED_RUNTIME_ID` (the LED's
published numeric stream ID) and `FLOVA_LOCAL_CONTROL_CODE` (a quoted, unique,
random 32-character lowercase hexadecimal string). Supply them in a private
per-device build. Give the owner the code separately from the setup proof.
Never reuse an Engine secret or deploy a shared code. Possession of this code
authorizes local writes until it is rotated in firmware; rotate on transfer.
Cloud revocation cannot reach a disconnected device.

Use a static allowlist of one to four Boolean or double state streams. Enable
BLE on the matching Console card controls and use an offline policy such as
`KeepLatest` for reporting after reconnect. Without the helper the service
is absent. It requires an activated runtime with an applied configuration and
15 seconds of Link loss. It stops on reconnect, setup or maintenance. It never
configures Wi-Fi or issues cloud commands. Use a BLE-sized partition and RAM
profile and verify concurrent TLS reconnect and Bluetooth on the actual board.

`Flova-C-` plus the first eight UUID hex digits is a discovery hint only.
The Security 1 `flova-control` endpoint accepts byte `01` for a fresh 16-byte
challenge. Within 10 seconds send challenge, 16-byte device UUID, big-endian
uint16 stream ID, type (1 Boolean, 2 double), little-endian binary64 value
(0/1 for Boolean), then HMAC-SHA256 over those 43 bytes using the ASCII code.
Byte `02` polls a pending request. The board loop verifies the single-use
request and uses `Device::write`. The final response is one status byte
(1 accepted, 0 rejected) followed by HMAC over the same 43 bytes plus status.
Responses are volatile. Lost confirmation is not a reason to replay a write.
