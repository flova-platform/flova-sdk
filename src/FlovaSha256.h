#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace flova { namespace detail {

class Sha256 {
 public:
  struct Hash { uint8_t bytes[32]; };
  Sha256() { reset(); }

  static Hash hash(const uint8_t* bytes, size_t length) {
    Sha256 digest;
    digest.update(bytes, length);
    Hash output;
    digest.finish(output);
    return output;
  }

 private:
  void reset() {
    state_[0] = 0x6a09e667U;
    state_[1] = 0xbb67ae85U;
    state_[2] = 0x3c6ef372U;
    state_[3] = 0xa54ff53aU;
    state_[4] = 0x510e527fU;
    state_[5] = 0x9b05688cU;
    state_[6] = 0x1f83d9abU;
    state_[7] = 0x5be0cd19U;
    bitLength_ = 0;
    bufferLength_ = 0;
  }

  void finish(Hash& output) const {
    Sha256 copy(*this);
    copy.pad();
    for (size_t i = 0; i < 8; ++i) {
      output.bytes[i * 4] = static_cast<uint8_t>(copy.state_[i] >> 24);
      output.bytes[i * 4 + 1] = static_cast<uint8_t>(copy.state_[i] >> 16);
      output.bytes[i * 4 + 2] = static_cast<uint8_t>(copy.state_[i] >> 8);
      output.bytes[i * 4 + 3] = static_cast<uint8_t>(copy.state_[i]);
    }
  }

  static uint32_t rotateRight(uint32_t value, uint8_t bits) {
    return (value >> bits) | (value << (32 - bits));
  }

  static uint32_t choose(uint32_t x, uint32_t y, uint32_t z) {
    return (x & y) ^ (~x & z);
  }

  static uint32_t majority(uint32_t x, uint32_t y, uint32_t z) {
    return (x & y) ^ (x & z) ^ (y & z);
  }

  static uint32_t bigEndian(const uint8_t* value) {
    return (static_cast<uint32_t>(value[0]) << 24) |
           (static_cast<uint32_t>(value[1]) << 16) |
           (static_cast<uint32_t>(value[2]) << 8) | value[3];
  }

  void update(const uint8_t* data, size_t length) {
    if (!data || !length) return;
    bitLength_ += static_cast<uint64_t>(length) * 8U;
    while (length) {
      const size_t available = sizeof(buffer_) - bufferLength_;
      const size_t copied = length < available ? length : available;
      memcpy(buffer_ + bufferLength_, data, copied);
      bufferLength_ += copied;
      data += copied;
      length -= copied;
      if (bufferLength_ == sizeof(buffer_)) {
        transform(buffer_);
        bufferLength_ = 0;
      }
    }
  }

  void pad() {
    const uint64_t length = bitLength_;
    buffer_[bufferLength_++] = 0x80;
    if (bufferLength_ > 56) {
      while (bufferLength_ < sizeof(buffer_)) buffer_[bufferLength_++] = 0;
      transform(buffer_);
      bufferLength_ = 0;
    }
    while (bufferLength_ < 56) buffer_[bufferLength_++] = 0;
    for (uint8_t i = 0; i < 8; ++i)
      buffer_[56 + i] = static_cast<uint8_t>(length >> (56 - i * 8));
    transform(buffer_);
    bufferLength_ = 0;
  }

  void transform(const uint8_t* block) {
    static const uint32_t constants[64] = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
        0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
        0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
        0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
        0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
        0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
        0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
        0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
        0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
        0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
        0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
        0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};
    uint32_t words[64];
    for (size_t i = 0; i < 16; ++i) words[i] = bigEndian(block + i * 4);
    for (size_t i = 16; i < 64; ++i) {
      const uint32_t a = rotateRight(words[i - 15], 7) ^
                         rotateRight(words[i - 15], 18) ^ (words[i - 15] >> 3);
      const uint32_t b = rotateRight(words[i - 2], 17) ^
                         rotateRight(words[i - 2], 19) ^ (words[i - 2] >> 10);
      words[i] = words[i - 16] + a + words[i - 7] + b;
    }
    uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (size_t i = 0; i < 64; ++i) {
      const uint32_t s1 = rotateRight(e, 6) ^ rotateRight(e, 11) ^ rotateRight(e, 25);
      const uint32_t temporary1 = h + s1 + choose(e, f, g) + constants[i] + words[i];
      const uint32_t s0 = rotateRight(a, 2) ^ rotateRight(a, 13) ^ rotateRight(a, 22);
      const uint32_t temporary2 = s0 + majority(a, b, c);
      h = g; g = f; f = e; e = d + temporary1;
      d = c; c = b; b = a; a = temporary1 + temporary2;
    }
    state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
    state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
  }

  uint32_t state_[8];
  uint64_t bitLength_;
  uint8_t buffer_[64];
  size_t bufferLength_;
};

} }
