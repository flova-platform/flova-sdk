#pragma once

#include <new>

// Test executables are single translation units. SDK phase owners use
// nonthrowing new; broker and storage fixtures use ordinary new.
static unsigned phaseAllocations, failAllocation;
void* operator new(size_t bytes, const std::nothrow_t&) noexcept {
  if (++phaseAllocations == failAllocation) return nullptr;
  return ::operator new(bytes);
}
