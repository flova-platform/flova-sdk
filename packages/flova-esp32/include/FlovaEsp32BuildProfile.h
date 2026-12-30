#pragma once
#include <sdkconfig.h>

#define FLOVA_BOARD_NAME CONFIG_IDF_TARGET

// A firmware image for one SoC cannot boot on another. Preserve the classic
// target and keep the hardware ID (which identifies the device) unchanged.
#define FLOVA_ESP32_DEFAULT_TARGET "custom_arduino_" CONFIG_IDF_TARGET

// Board defaults keep the portable runtime explicitly bounded for a standard
// ESP32. An application may define any value before including a Flova header.
#ifndef FLOVA_DATASTREAM_CAPACITY
#define FLOVA_DATASTREAM_CAPACITY 64
#endif
#ifndef FLOVA_COMMAND_DEDUP_CAPACITY
#define FLOVA_COMMAND_DEDUP_CAPACITY 4
#endif
