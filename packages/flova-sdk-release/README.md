# Flova SDK

The Flova SDK connects ESP32 and ESP8266 applications to Flova through the
bounded local-first device runtime. Build and upload from your own project;
the board toolchain creates the complete flash image for the selected board.

Install `FlovaSDK` from the PlatformIO Registry for ESP32 and ESP8266. Arduino
IDE users can install it from Library Manager for either target.

## Build firmware

Use `FlovaEsp32` or `FlovaEsp8266` from `<FlovaSDK.h>`.
The packaged `Basic` Arduino sketch selects the matching class for your board;
the PlatformIO starters also demonstrate a writable Boolean `led` stream.
The sketch owns GPIO and callbacks, while the SDK manages SoftAP setup,
durable credentials, connection, and reconnection. Keep calling `run()`.

After uploading, start provisioning in Flova, connect to `Flova-Setup-*` when
prompted, and use the provided setup link. Return to the internet and verify
the device is online. Subsequent boots reconnect without recompiling.

To change networks while retaining Flova identity, call `startWifiSetup()` and
continue `run()`. Join the setup network and open `http://192.168.4.1/setup`.
`wifiSetupActive()` and `wifiSetupError()` expose recovery state;
`cancelWifiSetup()` restores the previous network. Busy lifecycle operations
reject recovery requests. Failed candidates remain in RAM; successful network
replacement is persisted and verified before setup closes.

Starting with 0.5.0, applications that own networking explicitly compose
`FlovaClient` with board services; the standard board classes manage Wi-Fi. Link uses CBOR over MQTT/TLS internally;
passing a PubSubClient to the facade is no longer supported.

The canonical source is maintained in
[`flova-platform/flova-sdk`](https://github.com/flova-platform/flova-sdk).

`FLOVA_SETUP_PASSWORD` is optional and defaults to `nullptr` (an open setup AP).
For protected setup, define it before including the SDK, or pass an 8–63
character WPA password to the board class constructor. A supplied password must
meet that length limit. Production should use device-unique passwords.
BLE variants require device-unique
proof of possession through their constructor or
`FLOVA_SETUP_PROOF_OF_POSSESSION` (1–64 characters). Do not ship shared setup
credentials. `FLOVA_ALLOW_UNAUTHENTICATED_PROVISIONING=1` explicitly enables
BLE setup without proof of possession for local development only, never
production. An open SoftAP does not require that flag.
