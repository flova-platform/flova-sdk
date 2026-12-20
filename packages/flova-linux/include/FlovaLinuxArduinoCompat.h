#pragma once

// POSIX clock and logging helpers for the shared Link adapter.
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

inline uint32_t millis() {
  struct timespec value = {};
  clock_gettime(CLOCK_MONOTONIC, &value);
  return static_cast<uint32_t>(
      static_cast<uint64_t>(value.tv_sec) * 1000ULL +
      static_cast<uint64_t>(value.tv_nsec) / 1000000ULL);
}

inline void yield() {}
inline void delay(unsigned long milliseconds) {
  struct timespec request = {static_cast<time_t>(milliseconds / 1000UL),
                             static_cast<long>((milliseconds % 1000UL) * 1000000UL)};
  struct timespec remaining = {};
  while (nanosleep(&request, &remaining) == -1 && errno == EINTR) {
    request = remaining;
  }
}
#define F(value) value

class FlovaLinuxSerial {
 public:
  void printf(const char* format, ...) __attribute__((format(printf, 2, 3))) {
    va_list args;
    va_start(args, format);
    ::vfprintf(stderr, format, args);
    va_end(args);
  }
  void println(const char* value) {
    if (value) ::fprintf(stderr, "%s\n", value);
  }
};

static FlovaLinuxSerial Serial;
