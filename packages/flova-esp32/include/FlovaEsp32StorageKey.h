#pragma once

#include <stddef.h>
#include <string.h>

namespace flova {

inline bool copyEsp32StorageKey(const char* value, char* output,
                                size_t capacity) {
  if (!value || !output || !capacity) return false;
  const size_t length = strlen(value);
  if (!length || length >= capacity) return false;
  memcpy(output, value, length + 1);
  return true;
}

// ESP32 Preferences keys are limited to 15 characters. Keep the logical
// storage namespace stable while mapping it to bounded NVS keys.
inline bool makeNvsStorageKey(const char* logical, char* output,
                              size_t capacity) {
  if (!logical || !output || capacity < 16) return false;
  struct FixedKey {
    const char* logical;
    const char* physical;
  };
  static const FixedKey fixed[] = {
      {"config", "cfg"},
      {"settings", "st"},
      {"recovery_lock", "rl"},
      {"prov_pending", "pp"},
      {"prov_error", "pe"},
      {"ota_pending", "op"},
      {"ota_previous", "ov"},
      {"wifi", "wf"},
      {"wifi_trial", "wt"},
  };
  for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i) {
    if (strcmp(logical, fixed[i].logical) == 0)
      return copyEsp32StorageKey(fixed[i].physical, output, capacity);
  }
  return false;
}

}  // namespace flova
