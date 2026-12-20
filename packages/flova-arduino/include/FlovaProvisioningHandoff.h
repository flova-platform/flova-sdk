#pragma once

#include <stdint.h>

#include <FlovaConfiguration.h>
#include <FlovaEntropy.h>

namespace flova {

inline char base64UrlChar(uint8_t value) {
  value &= 63;
  if (value < 26) return static_cast<char>('A' + value);
  if (value < 52) return static_cast<char>('a' + (value - 26));
  if (value < 62) return static_cast<char>('0' + (value - 52));
  return value == 62 ? '-' : '_';
}

inline bool encodeSecret(char (&output)[kSecretTextBytes], const uint8_t (&raw)[32]) {
  size_t outputLength = 0;
  uint32_t bits = 0;
  uint8_t available = 0;
  for (size_t i = 0; i < sizeof(raw); ++i) {
    bits = (bits << 8) | raw[i];
    available = static_cast<uint8_t>(available + 8);
    while (available >= 6) {
      available = static_cast<uint8_t>(available - 6);
      output[outputLength++] = base64UrlChar(static_cast<uint8_t>(bits >> available));
    }
  }
  if (available)
    output[outputLength++] = base64UrlChar(static_cast<uint8_t>(bits << (6 - available)));
  output[outputLength] = 0;
  return outputLength == 43;
}

inline bool generateSecret(char (&output)[kSecretTextBytes], FlovaEntropySource& entropy) {
  uint8_t raw[32] = {};
  for (size_t i = 0; i < sizeof(raw); ++i) raw[i] = entropy.byte();
  const bool ok = encodeSecret(output, raw);
  volatile uint8_t* wipe = raw;
  for (size_t i = 0; i < sizeof(raw); ++i) wipe[i] = 0;
  return ok;
}

}  // namespace flova
