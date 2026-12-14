<div align="center">
  <table width="100%" border="0" cellpadding="0" cellspacing="0">
    <tr>
      <td width="120" align="center" valign="middle">
        <img
          width="88"
          height="84"
          alt="Flova logo"
          src="https://github.com/user-attachments/assets/8ebefeda-3e85-4fef-9a0d-6577076f2de8"
        />
      </td>
      <td align="left" valign="middle">
        <h1>FlovaSDK</h1>
        <p><strong>Build connected Linux, ESP32, and ESP8266 devices with Flova.</strong></p>
      </td>
    </tr>
    <tr>
      <td colspan="2" align="center">
        <p>
          <a href="README_FA.md">فارسی</a> ·
          <a href="https://docs.flova-cloud.xyz/en/docs/sdk/overview">Documentation</a> ·
          <a href="https://docs.flova-cloud.xyz/en/docs/sdk/first-sketch/">Tutorial</a> ·
          <a href="https://docs.flova-cloud.xyz/en/docs/sdk/install">Installation</a> ·
          <a href="https://docs.flova-cloud.xyz/en/docs/sdk/reference">API Reference</a> ·
          <a href="https://github.com/flova-platform/flova-sdk/tags">SDK Versions</a>
        </p>
      </td>
    </tr>
    <tr>
      <td colspan="2" align="center">
        <p>
          <a href="https://github.com/flova-platform/flova-sdk/tags">
            <img
              alt="SDK version"
              src="https://img.shields.io/github/v/tag/flova-platform/flova-sdk?filter=v*&sort=semver&style=flat-square&label=SDK"
            />
          </a>
          <a href="https://registry.platformio.org/libraries/flova-platform/FlovaSDK">
            <img
              alt="PlatformIO Registry"
              src="https://badges.registry.platformio.org/packages/flova-platform/library/FlovaSDK.svg"
            />
          </a>
          <a href="https://www.arduinolibraries.info/libraries/flova-sdk">
            <img
              alt="Arduino Library Manager"
              src="https://img.shields.io/badge/Arduino-Library_Manager-00979D?style=flat-square&logo=arduino&logoColor=white"
            />
          </a>
          <a href="LICENSE">
            <img
              alt="MIT License"
              src="https://img.shields.io/github/license/flova-platform/flova-sdk?style=flat-square"
            />
          </a>
        </p>
      </td>
    </tr>
  </table>
</div>

FlovaSDK is the official embedded C++ SDK for connecting ESP32, ESP8266, Linux, and custom C++ devices to the [Flova](https://flova-cloud.xyz) platform.

It provides a simple interface for device provisioning, configuration, typed datastreams, and communication with Flova.

[Upgrading to Link v2](protocol/README.md#upgrading-to-link-v2) requires a coordinated Engine and firmware upgrade. Devices exchange datastream keys over MQTT/TLS using CBOR. Ordinary reports and commands can start after authentication. For remote settings on ESP, set `FLOVA_PARAMETER_CAPACITY` across your build.

## Installation

**PlatformIO**

Add FlovaSDK to your `platformio.ini`:

```ini
lib_deps =
    flova-platform/FlovaSDK
```

**Arduino IDE**

Install `FlovaSDK` through the Library Manager.

**Linux and custom boards**

See the [Installation Guide](https://docs.flova-cloud.xyz/en/docs/sdk/install).

## Usage

```cpp
#include <Arduino.h>
#include <FlovaSDK.h>

FlovaEsp32 device;
auto led = FLOVA_DATASTREAM(device, bool, "led");

void setup() {
    pinMode(2, OUTPUT);

    FLOVA_ON_WRITE(led, [](bool enabled) {
        digitalWrite(2, enabled ? HIGH : LOW);
    });

    device.begin();
}

void loop() {
    device.run();
}
```

Create the matching writable datastream in your Flova device template before using the application.

## Documentation

For detailed guides, API references, examples, supported platforms, and advanced usage, visit the [Flova Documentation](https://docs.flova-cloud.xyz/).

## License

FlovaSDK is available under the [MIT License](LICENSE).
