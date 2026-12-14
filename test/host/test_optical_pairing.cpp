#include <assert.h>
#include <string.h>
#include "FlovaOpticalPairing.h"

int main() {
  // This frame is also consumed by the Android OpticalDecoderTest.
  const char frame[] =
    "000000001111110111101111011110010011111010100111101010111110010101111001011111100111011110011111111010010111101001111110101101111010111111101101011110110111111011100111101110110101101111010101111";
  static_assert(sizeof(frame) == 196, "unexpected frame length");
  uint8_t seed[16];
  for (unsigned i = 0; i < sizeof(seed); ++i) seed[i] = i;
  FlovaOpticalPairing pairing;
  const uint32_t start = UINT32_MAX - 150;
  pairing.start(seed, start);
  for (unsigned tick = 0; tick < 2 * 195 * 90; ++tick)
    assert(pairing.on(start + tick) == (frame[(tick / 90) % 195] == '1'));
  assert(!pairing.expired(start + 299999));
  assert(pairing.expired(start + 300000));
  return 0;
}
