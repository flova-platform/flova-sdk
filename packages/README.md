# Flova packages

These directories are reusable libraries, not application entry points.

| Package | Owns | Must not own |
| --- | --- | --- |
| `flova-embedded-sdk` | Portable `flova::Device`, datastream semantics, bounded configuration and scheduling | Arduino, ESP, GPIO, Wi-Fi, WebSocket, TLS, or filesystem APIs |
| `flova-arduino` | Generic Arduino clocks, storage, logging, bounded Device Link framing, and the board-platform seam | ESP/TLS/updater APIs, product-specific GPIO mappings, or a second domain runtime |
| `flova-linux` | POSIX clock, file storage, logging, and supervisor-owned OTA staging for Linux devices | Arduino, ESP board policy, or a Linux service manager's process lifecycle |
| `flova-esp32` | ESP32 socket/TLS/OTA, setup provisioning, runtime network, boot/storage policy, identity, pin policy, and board composition | Portable SDK semantics or provisioning-owned runtime connectivity |
| `flova-esp8266` | ESP8266 BearSSL/socket/OTA, resource policy, setup provisioning, runtime network, boot/storage, identity, pin policy, and board composition | Portable SDK semantics or provisioning-owned runtime connectivity |

Read the [Link v2 upgrade guide](../protocol/README.md#upgrading-to-link-v2) before changing firmware or Engine.

Arduino users who want to keep their own application code should install the
matching board package and include `<FlovaEsp32.h>` or `<FlovaEsp8266.h>`.
Both concrete classes expose the same typed application API; the application
retains ownership of GPIO, sensors, and application work. `begin()` restores
saved networking or starts SoftAP provisioning on a fresh device. These standard
classes own Wi-Fi and managed restart policy starting with 0.5.0.
During normal ESP8266 runtime, keep calling `run()` while offline. After 30 s
without Wi-Fi the board requests a reconnect, after 90 s it rejoins using
credentials retained in RAM, and after 180 s it restarts the station every
90 s until connected. These retries do not reboot the MCU or rewrite saved
credentials. Setup and maintenance suspend recovery. A Flova outage with Wi-Fi
still connected only retries Link.

Arduino Link allows 15 s for a runtime authentication response after sending
the request. Check `FlovaStatusSnapshot::errorCode` while offline for the
last failure (for example `link_auth_timeout` or `insufficient_tls_heap`).
`tlsReady` indicates clock readiness, not a successful TLS handshake. Build
with `-DFLOVA_LOG_LEVEL=FLOVA_LOG_LEVEL_DEBUG` for retry delays and ESP8266
heap samples; sampled minima do not capture every allocation peak.

`FlovaEsp32Ble` provides ESP32 with BLE setup. The device always uses its
network connection for runtime Link traffic. See [nearby control](#nearby-control)
for the separate optional fallback.
Configuration commit acknowledges durable storage. ESP32 and ESP8266 Arduino
apps with declared settings can activate a verified settings-only generation
without rebooting or reconnecting. `FLOVA_PARAMETER_CAPACITY` sizes both the
setting registry and live-update staging area. Managed ESP builds default to zero
settings. Override it across the whole firmware build (for example,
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

Use `FlovaEsp32Ble device;` and call `device.run()` continuously, even while
waiting for USB preparation. See [the LED example](../examples/esp32-local-control/src/main.cpp).
Publish up to four Bluetooth-enabled Boolean or numeric state controls on the
device card. The SDK restores the authorized IDs from the applied configuration,
starts nearby control after 15 seconds of Link loss, and stops on reconnect,
maintenance or setup.

Prepare each board once through Console or install the CLI with
`pipx install ./tools/flova`. For PlatformIO add
`extra_scripts = post:<sdk-path>/scripts/prepare_ble.py` to your environment.
Run `flova login` with an organization key scoped to `templates:read`,
`devices:write` and `provisioning:write`. Run `flova project link` in the project.
Use `--device UUID` to bind an existing device. Otherwise upload matches by board
or allocates a device. Retry interrupted preparation with `flova prepare --port PORT`.
Keep activation QR output private. Transfer requires an erased, reflashed board
and explicit rotation using Console or `--rotate-erased-board` with an explicit device.
A disconnected board cannot learn about cloud revocation.

`Flova-C-` plus the first eight UUID hex digits is a discovery hint only.
The Security 1 `flova-control` endpoint accepts byte `01` for a fresh 16-byte
challenge. Within 10 seconds send challenge, 16-byte device UUID, big-endian
uint16 stream ID, type (1 Boolean, 2 double), little-endian binary64 value
(0/1 for Boolean), then HMAC-SHA256 over those 43 bytes using the ASCII code.
Byte `02` polls a pending request. The board loop verifies the single-use
request and uses `Device::write`. The final response is one status byte
(1 accepted, 0 rejected) followed by HMAC over the same 43 bytes plus status.
Responses are volatile. Lost confirmation is not a reason to replay a write.
