#pragma once

#include "FlovaLinkMessages.h"

namespace flova {
// RAM-only, fixed capacity. Never writes flash or blocks runtime work. Preserve
// the oldest events (including boot); overflow is explicit in later uploads.
class LifecycleLog {
 public:
  static const size_t capacity = 16;
  static constexpr uint8_t kMaxCode = 10;
  static constexpr uint8_t kCodeState = 1;
  static constexpr uint8_t kCodeReady = 3;
  static constexpr uint8_t kCodeLink = 4;
  static constexpr uint8_t kCodeAttempt = 5;
  static constexpr uint8_t kCodeWarningA = 8;
  static constexpr uint8_t kCodeStage = 9;
  static constexpr uint8_t kCodeWarningB = 10;
  static constexpr uint32_t kDetailRetained = 10;
  static constexpr uint64_t kWarningThrottleMs = 60000ULL;

  void begin(uint64_t bootId) {
    bootId_ = bootId;
    head_ = 0;
    count_ = 0;
    sequence_ = 0;
    dropped_ = 0;
    warningAt_[0] = warningAt_[1] = 0;
    warningSeen_[0] = warningSeen_[1] = false;
  }
  uint64_t bootId() const { return bootId_; }
  // Identify each event by device, boot and sequence number across retries.
  uint32_t nextSequence() { return ++sequence_; }
  bool append(uint8_t code, uint32_t detail, uint32_t generation, uint64_t uptime) {
    if (code > kMaxCode) return false;
    // Internal stage, ready/link duplication and connection attempt counters
    // belong to local status callbacks, not the production operational log.
    if (code == kCodeStage || code == kCodeReady || code == kCodeLink ||
        code == kCodeAttempt || (code == kCodeState && detail != kDetailRetained)) return true;
    const bool isWarning = (code == kCodeWarningA || code == kCodeWarningB);
    const size_t warningIndex = (code == kCodeWarningB) ? 1 : 0;
    if (isWarning && warningSeen_[warningIndex] &&
        uptime >= warningAt_[warningIndex] &&
        uptime - warningAt_[warningIndex] < kWarningThrottleMs) return true;
    if (count_ == capacity) {
      if (dropped_ != UINT32_MAX) ++dropped_;
      return false;
    }
    if (isWarning) {
      warningSeen_[warningIndex] = true;
      warningAt_[warningIndex] = uptime;
    }
    const uint32_t sequence = nextSequence();
    FlovaLinkLifecycleReport& event = entries_[(head_ + count_) % capacity];
    event = FlovaLinkLifecycleReport();
    event.bootId = bootId_;
    event.sequence = sequence;
    event.uptimeMs = uptime;
    event.code = code;
    event.detail = detail;
    event.generation = generation;
    ++count_;
    return true;
  }
  FlovaLinkLifecycleReport* front() {
    if (!count_) return nullptr;
    entries_[head_].dropped = dropped_;
    return &entries_[head_];
  }
  void acknowledge() { if (count_) { head_ = (head_ + 1) % capacity; --count_; } }
  uint32_t dropped() const { return dropped_; }
 private:
  FlovaLinkLifecycleReport entries_[capacity] = {};
  uint64_t bootId_ = 0;
  uint32_t sequence_ = 0, dropped_ = 0;
  size_t head_ = 0, count_ = 0;
  uint64_t warningAt_[2] = {};
  bool warningSeen_[2] = {};
};
}  // namespace flova
