#pragma once

#include <stddef.h>
#include <stdint.h>

namespace flova {
namespace detail {

inline bool validUtf8(const uint8_t* text, size_t length) {
  for (size_t i = 0; i < length;) {
    const uint8_t first = text[i++];
    if (first <= 0x7f) continue;

    uint32_t codepoint = 0;
    uint8_t continuation = 0;
    if (first >= 0xc2 && first <= 0xdf) {
      codepoint = first & 0x1f;
      continuation = 1;
    } else if (first >= 0xe0 && first <= 0xef) {
      codepoint = first & 0x0f;
      continuation = 2;
    } else if (first >= 0xf0 && first <= 0xf4) {
      codepoint = first & 0x07;
      continuation = 3;
    } else {
      return false;
    }

    if (continuation > length - i) return false;
    for (uint8_t part = 0; part < continuation; ++part) {
      const uint8_t next = text[i++];
      if ((next & 0xc0) != 0x80) return false;
      codepoint = (codepoint << 6) | (next & 0x3f);
    }
    if ((continuation == 2 && codepoint < 0x800) ||
        (continuation == 3 && codepoint < 0x10000) ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff) || codepoint > 0x10ffff)
      return false;
  }
  return true;
}

inline bool validUtf8(const char* text, size_t length) {
  return validUtf8(reinterpret_cast<const uint8_t*>(text), length);
}

}  // namespace detail
}  // namespace flova
