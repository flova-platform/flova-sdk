#pragma once

// POSIX clock and logging helpers for the shared Link adapter.
#include <stdint.h>
#include <stdio.h>
#include <time.h>

inline unsigned long millis() {
  struct timespec value = {};
  clock_gettime(CLOCK_MONOTONIC, &value);
  return static_cast<unsigned long>(value.tv_sec * 1000UL +
                                    value.tv_nsec / 1000000UL);
}

inline void yield() {}
inline void delay(unsigned long milliseconds) {
  struct timespec duration = {static_cast<time_t>(milliseconds / 1000UL),
                             static_cast<long>((milliseconds % 1000UL) * 1000000UL)};
  nanosleep(&duration, nullptr);
}
#define F(value) value

class FlovaLinuxSerial {
 public:
  template <typename... Args>
  void printf(const char* format, Args... args) {
    ::fprintf(stderr, format, args...);
  }
  void println(const char* value) {
    if (value) ::fprintf(stderr, "%s\n", value);
  }
};

static FlovaLinuxSerial Serial;
