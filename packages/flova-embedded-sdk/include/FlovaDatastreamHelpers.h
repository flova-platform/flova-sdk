#pragma once

// Convenience macros for the typed datastream API.
#include "FlovaDevice.h"
#include "FlovaTimer.h"

#define FLOVA_DATASTREAM(client, type, key) ((client).stream<type>(key))
#define FLOVA_WRITE(stream, value) ((stream).write(value))
#define FLOVA_READ(stream) ((stream).value())
#define FLOVA_REPORT(stream, ...) ((stream).report(__VA_ARGS__))
#define FLOVA_ON_WRITE(stream, ...) ((stream).onWrite(__VA_ARGS__))
#define FLOVA_HAS_VALUE(stream) ((stream).hasValue())
#define FLOVA_SETTING(client, type, key, default_value) ((client).setting<type>(key, default_value))
#define FLOVA_LOG_EVENT(client, ...) ((client).logEvent(__VA_ARGS__))
