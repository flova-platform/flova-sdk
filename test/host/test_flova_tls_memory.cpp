#include <assert.h>
#include <FlovaEsp8266Memory.h>

int main() {
  using namespace flova;
  // Core 3.1.2 context sizes; the board passes sizeof() rather than hardcoding.
  const uint32_t contexts = 3408 + 3064;
  const uint32_t input = 16384 + kBearSslInputOverheadBytes;
  const uint32_t output = 512 + kBearSslOutputOverheadBytes;
  const uint32_t dram = contexts + kBearSslStackBytes + kTlsDramReserveBytes;
  TlsHeapStats heap;
  const auto status = [&](TlsUse use = TlsUse::Link, bool stack = false) {
    return tlsResourceStatusFor(heap, use, 16384, 512, 3408, 3064, stack);
  };
  heap.dramFree = dram + input + output;
  heap.dramMaxBlock = input;
  assert(status() == TlsResourceStatus::Ready);
  --heap.dramFree;
  assert(status() == TlsResourceStatus::InsufficientMemory);
  ++heap.dramFree;
  --heap.dramMaxBlock;
  assert(status() == TlsResourceStatus::InsufficientMemory);
  heap.dramMaxBlock = input;
  assert(status(TlsUse::Ota) == TlsResourceStatus::InsufficientMemory);
  heap.dramFree += 4096;
  assert(status(TlsUse::Ota) == TlsResourceStatus::Ready);
  // Once allocated, the secondary stack is not charged a second time.
  heap.dramFree = dram + input + output - kBearSslStackBytes;
  assert(status() == TlsResourceStatus::InsufficientMemory);
  assert(status(TlsUse::Link, true) == TlsResourceStatus::Ready);

  const uint32_t boundedInput = 2048 + kBearSslInputOverheadBytes;
  const uint32_t boundedDram = contexts + kBearSslStackBytes + kTlsDramReserveBytes;
  heap = TlsHeapStats();
  heap.dramFree = boundedDram + boundedInput + output;
  heap.dramMaxBlock = kBearSslStackBytes + kTlsDramBlockReserveBytes;
  assert(tlsResourceStatusFor(heap, TlsUse::Link, 2048, 512, 3408, 3064,
                              false) == TlsResourceStatus::Ready);
  assert(heap.dramFree == 22810);
  --heap.dramFree;
  assert(tlsResourceStatusFor(heap, TlsUse::Link, 2048, 512, 3408, 3064,
                              false) == TlsResourceStatus::InsufficientMemory);
  heap.dramFree += 4097;
  assert(tlsResourceStatusFor(heap, TlsUse::Ota, 2048, 512, 3408, 3064,
                              false) == TlsResourceStatus::Ready);
  // OTA also requires a contiguous 4096-byte sector buffer even after thunk stack exists.
  heap.dramMaxBlock = 4095;
  assert(tlsResourceStatusFor(heap, TlsUse::Ota, 2048, 512, 3408, 3064,
                              true) == TlsResourceStatus::InsufficientMemory);
  heap.dramMaxBlock = 4096 + kTlsDramBlockReserveBytes;
  assert(tlsResourceStatusFor(heap, TlsUse::Ota, 2048, 512, 3408, 3064,
                              true) == TlsResourceStatus::Ready);
  // A custom transmit buffer can be the largest contiguous allocation.
  heap.dramFree = boundedDram + boundedInput + 16384 + kBearSslOutputOverheadBytes;
  heap.dramMaxBlock = 16384 + kBearSslOutputOverheadBytes - 1;
  assert(tlsResourceStatusFor(heap, TlsUse::Link, 2048, 16384, 3408, 3064,
                              false) == TlsResourceStatus::InsufficientMemory);
  ++heap.dramMaxBlock;
  assert(tlsResourceStatusFor(heap, TlsUse::Link, 2048, 16384, 3408, 3064,
                              false) == TlsResourceStatus::Ready);
  // BearSSL clamps both buffers to at least 512 bytes.
  heap.dramFree = boundedDram + boundedInput + output - 1;
  assert(tlsResourceStatusFor(heap, TlsUse::Link, 2048, 128, 3408, 3064,
                              false) == TlsResourceStatus::InsufficientMemory);
  return 0;
}
