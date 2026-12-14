#pragma once
#include <stdint.h>

// Camera-readable 4B5B frame. The sync run is longer than any data run.
// A malformed frame is discarded, never used as an alternative credential.
class FlovaOpticalPairing {
 public:
  void start(const uint8_t* seed, uint32_t now) {
    uint16_t crc = 0xffff;
    for (unsigned i=0; i<16; ++i) {
      frame_[i] = seed[i];
      crc ^= uint16_t(seed[i]) << 8;
      for (int b=0; b<8; ++b)
        crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
    }
    frame_[16] = crc >> 8;
    frame_[17] = crc;
    start_ = now;
  }
  bool expired(uint32_t now) const { return now - start_ >= 300000; }
  bool on(uint32_t now) const {
    static constexpr uint8_t codes[] = {
      30, 9, 20, 21, 10, 11, 14, 15, 18, 19, 22, 23, 26, 27, 28, 29
    };
    unsigned bit = ((now - start_) / 90) % 195;
    if (bit < 15) return bit >= 8 && bit < 14;
    bit -= 15;
    unsigned nibble = (frame_[bit/10] >> (bit%10 < 5 ? 4 : 0)) & 15;
    return (codes[nibble] >> (4 - bit%5)) & 1;
  }
 private:
  uint8_t frame_[18] = {};
  uint32_t start_ = 0;
};
