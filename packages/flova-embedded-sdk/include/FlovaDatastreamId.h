#pragma once

#include <stddef.h>
#include <stdint.h>

using DatastreamId = uint16_t;

static constexpr DatastreamId FLOVA_INVALID_DATASTREAM_ID = 0;
static constexpr DatastreamId FLOVA_FACTORY_RESET_DATASTREAM_ID = UINT16_MAX;
static constexpr size_t FLOVA_MAX_DATASTREAM_KEY_LENGTH = 48;

inline bool flovaValidDatastreamId(DatastreamId id) {
  return id != FLOVA_INVALID_DATASTREAM_ID &&
         id != FLOVA_FACTORY_RESET_DATASTREAM_ID;
}

struct DatastreamRuntime {
  DatastreamId id;
  uint8_t type;
  uint8_t flags;
};
