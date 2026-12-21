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
              src="https://img.shields.io/github/v/tag/flova-platform/flova-sdk?filter=sdk-v*&style=flat-square&label=SDK"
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

In 3.0, Linux applications include `<FlovaLinux.h>` directly. `<FlovaSDK.h>` is for ESP32 and ESP8266. For custom boards, see the [portable example](examples/board-port-basic/src/main.cpp).

## Installation

**PlatformIO**

Add FlovaSDK to your `platformio.ini`:

```ini
lib_deps =
    flova-platform/FlovaSDK@^3.0.0
```

**Arduino IDE**

Install `FlovaSDK` through the Library Manager.

**Linux and custom boards**

See the [Installation Guide](https://docs.flova-cloud.xyz/en/docs/sdk/install).

## ESP32 example

Create a writable Boolean datastream named `led` in your device template. This sketch controls an active-high LED on GPIO 2.

```cpp
#define FLOVA_ENABLE_SOFTAP 1
#include <Arduino.h>
#include <FlovaSDK.h>

FlovaEsp32 device;
auto led = device.stream<bool>("led");

void setup() {
    pinMode(2, OUTPUT);

    led.onWrite([](bool enabled) {
        digitalWrite(2, enabled ? HIGH : LOW);
    });

    device.begin();
}

void loop() {
    device.run();
}
```

The [full sketch](examples/firmware/src/main.cpp) shows how to report setup and connection errors over serial.

## Documentation

For detailed guides, API references, examples, supported platforms, and advanced usage, visit the [Flova Documentation](https://docs.flova-cloud.xyz/).

## License

FlovaSDK is available under the [MIT License](LICENSE).
