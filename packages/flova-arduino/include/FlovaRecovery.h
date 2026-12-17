#pragma once
#include <stdint.h>

namespace flova { namespace detail {
// Count failed attempts once. Only network failures justify resetting Wi-Fi.
class Recovery {
 public:
  enum class Failure : uint8_t { Remote, Network, Memory };
  enum class Action : uint8_t { None, Rejoin, ResetStation, Restart };

  void healthy() { *this = Recovery(); }
  Action failed(uint32_t now, Failure reason) {
    if (reason != reason_) {
      reason_ = reason;
      since_ = now;
      count_ = 0;
    }
    if (count_ < 255) ++count_;
    if (count_ < 3 || reason == Failure::Remote) return Action::None;
    const uint32_t elapsed = now - since_;
    if (reason == Failure::Memory && elapsed >= 120000 && !restart_) {
      restart_ = true;
      return Action::Restart;
    }
    if (reason == Failure::Network && elapsed >= 120000 && !rejoined_) {
      rejoined_ = true;
      since_ = now;
      count_ = 0;
      return Action::Rejoin;
    }
    if (reason == Failure::Network && elapsed >= 180000 && !reset_) {
      reset_ = true;
      return Action::ResetStation;
    }
    return Action::None;
  }
 private:
  Failure reason_ = Failure::Remote;
  uint32_t since_ = 0;
  uint8_t count_ = 0;
  bool rejoined_ = false, reset_ = false, restart_ = false;
};
} }
