#pragma once
#define FLOVA_BOARD_NAME "ESP32"

// Board defaults keep the portable runtime explicitly bounded for a standard
// ESP32. An application may define any value before including a Flova header.
#ifndef FLOVA_PROVISIONING_V1_FIELD_BYTES
#define FLOVA_PROVISIONING_V1_FIELD_BYTES 96
#endif
#ifndef FLOVA_DATASTREAM_CAPACITY
#define FLOVA_DATASTREAM_CAPACITY 64
#endif
#ifndef FLOVA_COMMAND_DEDUP_CAPACITY
#define FLOVA_COMMAND_DEDUP_CAPACITY 4
#endif
