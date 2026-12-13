#pragma once

#include <stdint.h>

namespace flova {
namespace detail {

// Only the managed runtime may recover a station. A setup trial owns the
// radio exclusively and a cloud failure alone must never cycle Wi-Fi.
class StationRetry {
 public:
  enum class Action : uint8_t { None, Reconnect, Rejoin, Restart };

  Action poll(uint32_t now, bool offline) {
    if (!offline) {
      next_ = Action::None;
      return Action::None;
    }
    if (next_ == Action::None) {
      next_ = Action::Reconnect;
      since_ = now;
      return Action::None;
    }
    const uint32_t wait = next_ == Action::Reconnect ? 30000UL :
                          next_ == Action::Rejoin ? 60000UL : 90000UL;
    if (now - since_ < wait) return Action::None;
    since_ = now;
    const Action action = next_;
    next_ = action == Action::Reconnect ? Action::Rejoin : Action::Restart;
    return action;
  }

 private:
  uint32_t since_ = 0;
  Action next_ = Action::None;
};

}  // namespace detail
}  // namespace flova
