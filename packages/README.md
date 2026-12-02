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
`FlovaEsp32Ble` provides ESP32 with BLE setup. BLE handles provisioning, and
the device uses its network connection for runtime Link traffic.
Configuration commit acknowledges durable storage. ESP32 and ESP8266 Arduino
apps with declared settings can activate a verified settings-only generation
without rebooting or reconnecting. Read `Setting::value()` when used; an app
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
