#pragma once

#if defined(ARDUINO_ARCH_ESP32)
#include <FlovaEsp32.h>
using FlovaDevice = FlovaEsp32;
using FlovaDeviceWithLink = FlovaEsp32WithLink;
#elif defined(ARDUINO_ARCH_ESP8266)
#include <FlovaEsp8266.h>
using FlovaDevice = FlovaEsp8266;
using FlovaDeviceWithLink = FlovaEsp8266WithLink;
#else
#error "Select an ESP32 family or ESP8266 Arduino board. For custom ports include FlovaDevice.h."
#endif
