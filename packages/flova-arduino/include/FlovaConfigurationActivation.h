#pragma once

#include <stdint.h>

#include "FlovaLinkMessages.h"

namespace flova {
// Own the report from record intake through Link acceptance and activation.
class ConfigurationActivation {
 public:
  enum class LiveResult : uint8_t { Pending, Reported, Rebind };
  enum class RestartResult : uint8_t { Pending, Drained, DrainFailed };

  FlovaLinkConfigurationReport& report() { return report_; }
  bool replyPending() const { return state_ == Reply; }
  bool livePending() const { return state_ == LiveAck || state_ == LiveReport; }
  bool restartPending() const { return state_ == RestartAck || state_ == RestartDrain; }
  bool pending() const { return state_ != Idle; }

  void discardReply() {
    if (replyPending()) state_ = Idle;
  }
  void discardLive() {
    if (livePending()) state_ = Idle;
  }

  template <typename Link>
  void submitReply(Link& link) {
    state_ = link.publishConfigurationReport(report_) ? Idle : Reply;
  }

  template <typename Link>
  void retryReply(Link& link) {
    if (replyPending()) submitReply(link);
  }

  void beginLive(uint32_t now) { state_ = LiveAck; started_ = now; }
  void beginRestart(uint32_t now) { state_ = RestartAck; started_ = now; }

  template <typename Link, typename PublishActive>
  LiveResult serviceLive(Link& link, uint32_t now, bool networkReady,
                         PublishActive publishActive) {
    if (!livePending()) return LiveResult::Pending;
    if (!networkReady || !link.connected() || expired(now)) {
      // A reconnect binds the generation that already took effect locally.
      link.disconnect();
      link.setConfigurationGeneration(report_.generation);
      state_ = Idle;
      return LiveResult::Rebind;
    }
    if (state_ == LiveAck) {
      if (!link.publishConfigurationReport(report_)) return LiveResult::Pending;
      state_ = LiveReport;
    }
    if (!publishActive()) return LiveResult::Pending;
    // Keep generation-bearing traffic on the old generation until the active
    // report is ordered behind the transfer ACK on the same connection.
    link.setConfigurationGeneration(report_.generation);
    state_ = Idle;
    return LiveResult::Reported;
  }

  template <typename Link>
  RestartResult serviceRestart(Link& link, uint32_t now) {
    if (!restartPending()) return RestartResult::Pending;
    if (state_ == RestartAck) {
      link.pollBootstrap();
      if (link.publishConfigurationReport(report_)) {
        state_ = RestartDrain;
        link.beginMaintenance();
      } else if (expired(now)) {
        link.disconnect();
        state_ = Idle;
        return RestartResult::DrainFailed;
      } else {
        return RestartResult::Pending;
      }
    }
    if (!link.maintenanceReady()) return RestartResult::Pending;
    state_ = Idle;
    return link.maintenanceFailed() ? RestartResult::DrainFailed : RestartResult::Drained;
  }

 private:
  bool expired(uint32_t now) const { return now - started_ >= 5000UL; }

  enum State : uint8_t { Idle, Reply, LiveAck, LiveReport, RestartAck, RestartDrain };
  FlovaLinkConfigurationReport report_ = {};
  uint32_t started_ = 0;
  State state_ = Idle;
};
}  // namespace flova
