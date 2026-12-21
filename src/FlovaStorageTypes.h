#pragma once

#include <stdint.h>

namespace flova {

struct StorageInfo {
  uint32_t usableBytes;
  uint32_t availableBytes;
  uint32_t maxRecordBytes;
  uint32_t eraseBlockBytes;
  uint16_t writeGranularity;
  bool persistent;
  bool wearSensitive;
  StorageInfo()
      : usableBytes(0), availableBytes(0), maxRecordBytes(0), eraseBlockBytes(0),
        writeGranularity(1), persistent(false), wearSensitive(false) {}
};

}  // namespace flova
