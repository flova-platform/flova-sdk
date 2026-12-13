#pragma once

#include <string.h>


#ifndef FLOVA_SETUP_PASSWORD
// Optional: nullptr keeps the setup SoftAP open.
#define FLOVA_SETUP_PASSWORD nullptr
#endif

namespace flova {

inline bool validSetupPassword(const char* password) {
  if (!password) return true;
  const size_t length = strlen(password);
  return length >= 8 && length <= 63;
}

inline bool validSetupProofOfPossession(const char* proof) {
  if (!proof || !proof[0])
    return false;
  return strlen(proof) <= 64;
}

}  // namespace flova
