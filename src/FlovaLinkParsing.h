#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <FlovaConfiguration.h>

namespace flova {

inline bool sha256HexMatches(const uint8_t* digest, size_t digestSize,
                             const char* expectedHex) {
  static const char kHex[] = "0123456789abcdef";
  if (!digest || !expectedHex || strlen(expectedHex) != digestSize * 2) return false;
  for (size_t i = 0; i < digestSize; ++i) {
    if (expectedHex[i * 2] != kHex[digest[i] >> 4] ||
        expectedHex[i * 2 + 1] != kHex[digest[i] & 0x0f]) return false;
  }
  return true;
}

namespace detail {

inline int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

inline bool parseUuid(const char* text, uint8_t (&out)[16]) {
  if (!text || strlen(text) != 36) return false;
  uint8_t index = 0;
  bool high = true;
  uint8_t nibble = 0;
  for (uint8_t i = 0; i < 36; ++i) {
    const bool expectHyphen = (i == 8 || i == 13 || i == 18 || i == 23);
    if (expectHyphen) {
      if (text[i] != '-') return false;
      continue;
    }
    const int value = hexNibble(text[i]);
    if (value < 0 || index >= 16) return false;
    if (high) nibble = static_cast<uint8_t>(value << 4);
    else out[index++] = static_cast<uint8_t>(nibble | value);
    high = !high;
  }
  return index == 16 && high;
}

inline bool decodeBase64UrlSecret(const char* text, uint8_t (&out)[32]) {
  if (!text) return false;
  const size_t length = strlen(text);
  uint32_t bits = 0;
  uint8_t available = 0;
  uint8_t output = 0;
  for (size_t i = 0; i < length; ++i) {
    const char c = text[i];
    const int value = (c >= 'A' && c <= 'Z') ? c - 'A'
                    : (c >= 'a' && c <= 'z') ? c - 'a' + 26
                    : (c >= '0' && c <= '9') ? c - '0' + 52
                    : (c == '-') ? 62
                    : (c == '_') ? 63
                    : -1;
    if (value < 0) return false;
    bits = (bits << 6) | static_cast<uint32_t>(value);
    available = static_cast<uint8_t>(available + 6);
    while (available >= 8) {
      available = static_cast<uint8_t>(available - 8);
      if (output >= sizeof(out)) return false;
      out[output++] = static_cast<uint8_t>(bits >> available);
    }
  }
  return output == sizeof(out);
}

inline bool copyProvisionToken(const char* text, uint8_t (&out)[64], size_t& length) {
  if (!text) return false;
  length = strlen(text);
  if (length < 32 || length > sizeof(out)) return false;
  memcpy(out, text, length);
  return true;
}

template <size_t N>
inline bool parseLinkUrl(const char* url, char (&hostOut)[N], uint16_t& portOut) {
  url = nativeLinkUrl(url);
  if (strncmp(url, "tls://", 6) != 0) return false;
  const char* authority = url + 6;
  const char* slash = strchr(authority, '/');
  if (slash && strcmp(slash, "/")) return false;
  const size_t authorityLength = slash ? static_cast<size_t>(slash - authority) : strlen(authority);
  if (!authorityLength || authorityLength >= N) return false;
  const char* colon = static_cast<const char*>(memchr(authority, ':', authorityLength));
  const size_t hostLength = colon ? static_cast<size_t>(colon - authority) : authorityLength;
  if (!hostLength || hostLength >= N) return false;
  for (size_t i = 0; i < hostLength; ++i) {
    const uint8_t character = static_cast<uint8_t>(authority[i]);
    if (character < 0x21 || character == 0x7F || authority[i] == '/' ||
        authority[i] == '?' || authority[i] == '#' || authority[i] == '@')
      return false;
  }
  if (colon && static_cast<size_t>(colon - authority) + 1 >= authorityLength) return false;
  if (colon && memchr(colon + 1, ':', authorityLength - hostLength - 1)) return false;
  uint16_t parsedPort = 9444;
  if (colon) {
    uint32_t value = 0;
    for (const char* cursor = colon + 1; cursor < authority + authorityLength; ++cursor) {
      if (*cursor < '0' || *cursor > '9') return false;
      value = value * 10 + static_cast<uint32_t>(*cursor - '0');
      if (value > 65535) return false;
    }
    if (!value) return false;
    parsedPort = static_cast<uint16_t>(value);
  }
  memcpy(hostOut, authority, hostLength);
  hostOut[hostLength] = 0;
  portOut = parsedPort;
  return true;
}

}  // namespace detail
}  // namespace flova
