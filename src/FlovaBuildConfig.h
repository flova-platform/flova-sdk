#pragma once

#include "FlovaLogging.h"

// Managed clients allocate any settings beyond this optional static reserve.
#ifndef FLOVA_PARAMETER_CAPACITY
#define FLOVA_PARAMETER_CAPACITY 0
#endif

// Board profiles set the stream reserve and command reply queue size.
#if !defined(FLOVA_DATASTREAM_CAPACITY) || \
    !defined(FLOVA_COMMAND_DEDUP_CAPACITY)
#error "Define the Flova resource capacities in the board build profile"
#endif

// Runtime Link timing is intentionally off by default. ESP8266 serial output
// is synchronous and changes the latency being measured.
#ifndef FLOVA_LINK_PERFORMANCE_LOGGING
#define FLOVA_LINK_PERFORMANCE_LOGGING 0
#endif
