FlovaSDK 0.8.0 introduces Flova Link v2. Upgrade Engine and device firmware
together. Drain queued commands and local history before upgrading because
the wire and local record formats have changed.

- Devices send datastream keys directly in CBOR over MQTT/TLS. Ordinary
  telemetry and commands can start immediately after authentication.
- Replace calls to `bound()` with `valid()` for local handles and
  `device.ready()` for connection readiness.
- Remote settings, offline guardrails and BLE controls use a separate policy
  transfer. For ESP settings, define `FLOVA_PARAMETER_CAPACITY` across the
  build with one slot per setting. The default is zero.

FlovaSDK 0.7.1 improves connection recovery and reduces memory use.

- Managed ESP8266 devices retry Wi-Fi association and restart the station
  after prolonged disconnection without rebooting the device.
- Device Link times out stalled asynchronous opens and runtime authentication,
  handles lost heartbeat acknowledgements and reports connection failures.
- Live configuration retries staging when memory is unavailable while the
  previous configuration remains active.
- MQTT reuses connection buffers, ESP32 shares transmit storage with OTA,
  and Linux reuses its DNS resolver slot.

FlovaSDK 0.7.0 adds managed ESP32 Bluetooth provisioning and offline controls.
Use `FlovaEsp32Ble device;` and prepare each board over USB with Flova Console
or the PlatformIO hook. Existing manual-code BLE firmware must be updated and
prepared before activation with the new Engine and Android app.

FlovaSDK 0.6.4 fixes completion of asynchronous firmware installs on ESP32.

FlovaSDK 0.6.3 centralizes retries for configuration acknowledgements and
activation reports while preserving verification and rollback ordering. Device
Link releases the handshake pause when maintenance closes an in-progress TLS
connection. On ESP8266, writes through resolved datastream handles check
active numeric safety limits in RAM, even after descriptor cache eviction.

FlovaSDK 0.6.2 retains configuration acknowledgements while MQTT is busy
and verifies durable record read-back even when the installer reuses its
input buffer. With a compatible Engine and a confirmed base, a single
setting edit can send only the changed record. Full-generation verification
and A/B rollback still apply.

FlovaSDK 0.6.1 reports maintenance events only for explicit maintenance
operations. TLS handshakes still pause application work when necessary.
Device Link discards pending heartbeat acknowledgements when a session
ends and reports transport failure stages on the serial log.

FlovaSDK 0.6.0 removes the automatic GPIO firmware compositions. Build
firmware with `FlovaEsp32`, `FlovaEsp8266`, or the SDK's board services.
The firmware owns its pins and datastream handlers. Wi-Fi setup, Device Link,
OTA, per-stream scheduling, and offline guardrails remain supported.

FlovaSDK 0.5.4 consolidates offline guardrail admission, durable command
tracking, managed provisioning recovery, and Device Link buffer management.
Public interfaces, wire formats, and stored records are unchanged.

FlovaSDK 0.5.3 adds opt-in automatic recovery for offline datastream
guardrails. The device applies its configured safe value when a guardrail
trips. Once conditions recover, it requires a fresh start.

Automatic recovery and incident reporting require a compatible Engine
release. Existing manual guardrail configurations keep their behavior.

FlovaSDK 0.5.2 returns to local setup after the MQTT broker rejects
bootstrap credentials, so an expired setup session can be replaced.
Temporary connection failures continue to retry with backoff.

This release also includes cooperative firmware timers and custom device
log events. Custom log events require a compatible Engine release.

FlovaSDK 0.5.1 is the first published 0.5.x release. The ESP8266 universal
PlatformIO build omits unused libc floating-point formatting and scanning to
fit the existing flash budget. Datastream values and TLS settings are unchanged.

FlovaSDK 0.5.0 makes the standard ESP board classes manage connectivity.

Breaking changes:

- `FlovaEsp32` and `FlovaEsp8266` now start SoftAP setup when unconfigured,
  restore saved Wi-Fi credentials, reconnect, and handle managed restarts.
- Applications that own Wi-Fi, HTTP servers, or restart policy must explicitly
  compose `FlovaClient` with board services. See `custom-arduino-provisioning`.
- `attachProvisioning()` is removed from the board facade; advanced examples
  register their own handoff routes. Universal firmware still owns mappings.
- Wi-Fi-only recovery preserves device identity and configuration, with verified
  promotion and rollback. Stored layouts and the Link wire protocol are unchanged.

Existing firmware can be retained for rollback: no storage migration or erasure
is introduced. Explicit external compositions continue to call `begin(false)`.

FlovaSDK 0.4.0 updates the transport and runtime contracts.

Breaking changes:

- Device transport moves from WebSockets to bounded MQTT while keeping the
  Flova datastream API.
- Downloaded schedule manifests are removed. Cloud schedules use the existing
  device connection and require explicit datastream permission.
- Configuration and runtime state follow the new bounded, RAM-first defaults.

FlovaSDK 0.3.12 delivers bounded MQTT configuration transfer and keeps the
desktop Linux compatibility surface isolated from embedded Arduino builds.

- MQTT configuration frames use the existing bounded Flova Link codec and
  report accepted or rejected configuration phases through the MQTT adapter.
- ESP32 builds retain the external MQTT configuration path without increasing
  the reviewed ESP8266 image ceiling.
- PlatformIO and host CMake builds no longer confuse Linux compatibility APIs
  with the board Arduino framework.

FlovaSDK 0.3.11 keeps MQTT device presence fresh from the shared SDK adapter.

- Custom MQTT applications now publish a bounded `online:true` presence
  heartbeat every 15 seconds while connected.
- Telemetry reporting remains application-owned and compatible with existing
  Flova Link and MQTT datastream helpers.

FlovaSDK 0.3.10 adds transport-neutral datastream helpers for custom firmware.

- `FLOVA_DATASTREAM`, `FLOVA_REPORT`, and `FLOVA_ON_WRITE` work with Flova Link
  and injected Arduino `PubSubClient` MQTT transports.
- MQTT command values are decoded according to the declared datastream type and
  acknowledgements are emitted automatically.
- Existing direct Link datastream APIs remain compatible; local cache helpers
  remain Link-only.

FlovaSDK 0.3.9 adds direct Ethernet device support for custom ESP32 firmware.

- Added the `FlovaEsp32Ethernet` facade for LAN8720 devices.
- Added compile-time template, device name, factory token, and Link URL
  metadata for direct-provisioned custom firmware.
- Added a short Ethernet example using the `FLOVA_*` datastream helpers.
- Added bounded Ethernet and Linux socket seams for application-owned network
  implementations.

FlovaSDK 0.3.8 adds safe Link preparation for board-owned power management.

- Added `prepareForPowerDown()` with bounded drain, runtime safety checks, and
  explicit `Busy`, `Draining`, `Ready`, and `Failed` states.
- Exposed the helper through the Arduino, ESP32, ESP32 BLE, ESP8266, and
  universal board facades.
- Deep sleep, Wi-Fi shutdown, and wake-source configuration remain owned by
  each board application.

FlovaSDK 0.3.7 adds beginner-friendly custom datastream helpers while preserving the existing typed API.

- Added `FLOVA_DATASTREAM`, `FLOVA_WRITE`, `FLOVA_READ`, `FLOVA_REPORT`, `FLOVA_ON_WRITE`, and `FLOVA_HAS_VALUE`.
- Custom ESP32 and ESP8266 board headers load the helpers automatically.
- Converted custom Arduino, provisioning, datastream, touch, BLE, OTA, and portable board examples to the helper syntax.
- Added host coverage for boolean and text helper usage.

FlovaSDK 0.3.6 supports ESP32 and ESP8266 projects in Arduino IDE and PlatformIO.

- Added bounded status snapshots and edge-triggered status listeners for
  lifecycle, local network/TLS, Flova Link, runtime readiness, configuration
  generation, and sanitized error transitions.
- Exposed the same status helpers through all ESP32 and ESP8266 SDK facades.
- Added host coverage and a custom Arduino example for status observation.

- Universal ESP32 and ESP8266 firmware now accepts symbolic pin references.
  Examples include ESP8266 `A0`/`ADC0`/`TOUT` and ESP32 `ADC1_CH4`.
- Pin capability and electrical validation stays inside the universal firmware;
  custom SDK applications continue to own their hardware configuration.
- Configurations with symbolic references are sent only after a device advertises
  support, preserving compatibility with existing firmware.

- Canonical Device Link encoding is consistent across build tools.
- ESP32 uses one task for the complete Link socket lifetime.
- WebSocket control and application traffic share an ordered writer.
- ESP8266 uses stock BearSSL; the framework patch is removed.
- ESP8266 PlatformIO and Arduino examples use the stock MMU and DRAM heap
  with record-bounded TLS endpoints.
- Temporary bootstrap failures retain pending provisioning and retry with backoff.
- OTA waits for Link output and closure before starting its download.
- A FLOVA startup banner identifies the SDK version and target.
- The local setup portal is Persian, RTL, and follows the Flova lime-green design.

ESP8266 TLS connection operations can pause the application loop. Link and OTA
require sufficient contiguous DRAM and the documented bounded TLS edge. OTA
also requires an appropriate flash layout. Hardware acceptance is recorded
separately from package compilation; consult the validation report for the
release.
