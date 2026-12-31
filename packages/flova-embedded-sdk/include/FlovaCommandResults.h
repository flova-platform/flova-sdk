#pragma once

#include "FlovaDevicePorts.h"

namespace flova {

enum class CommandResultStatus : uint8_t { Unknown, Pending, Acknowledged, Rejected, Expired };

namespace detail {

// Fixed capacity. An outcome survives reconnects but belongs to one identity.
// The transport may still owe a duplicate replay after the original ACK.
class CommandResults {
  static_assert(FLOVA_COMMAND_DEDUP_CAPACITY > 0, "FLOVA_COMMAND_DEDUP_CAPACITY must be positive");

  struct Outcome {
    Message reply;
    uint64_t retryAt = 0;
    CommandResultStatus status = CommandResultStatus::Unknown;
    bool flowControlled = false;
    bool replayQueued = false;

    bool pending() const { return status == CommandResultStatus::Pending || replayQueued; }
  };

 public:
  CommandResults(Link& link, Clock& clock, Diagnostics& diagnostics)
      : link_(link), clock_(clock), diagnostics_(diagnostics) {}

  // Reserve before invoking application code. A duplicate, including one
  // received during that callback, can never invoke the writer twice.
  template <typename Apply, typename NextId>
  void receive(const Message& request, Apply apply, NextId nextId) {
    if (!request.commandId[0] || !memchr(request.commandId, 0, sizeof(request.commandId))) return;
    // A poll can cross the deadline before delivering another request.
    expireReset();
    Outcome* slot = nullptr;
    for (auto& entry : outcomes_) {
      if (!strcmp(entry.reply.commandId, request.commandId)) {
        ++diagnostics_.duplicateCommands;
        if (entry.status == CommandResultStatus::Expired) return;
        const uint64_t now = clock_.milliseconds();
        if (entry.reply.messageId && now >= entry.retryAt) sendResult(entry, now);
        return;
      }
      if (!entry.pending() && (!slot || entry.reply.messageId < slot->reply.messageId)) slot = &entry;
    }
    if (!slot) {
      ++diagnostics_.queueOverflow;
      return replyQueueFull(request, nextId());
    }
    slot->status = CommandResultStatus::Pending;
    slot->reply.reset();
    Value::copy(slot->reply.commandId, request.commandId);
    const Value* value = nullptr;
    const WriteResult result = apply(value);
    acknowledge(*slot, request, nextId(), result, value);
  }

  bool defer(uint64_t id, uint64_t until) {
    Outcome* slot = pendingResult(id);
    if (!slot) return false;
    slot->retryAt = until;
    slot->flowControlled = true;
    return true;
  }

  bool settle(uint64_t id, bool rejected) {
    Outcome* slot = pendingResult(id);
    if (!slot) return false;
    slot->status = rejected ? CommandResultStatus::Rejected : CommandResultStatus::Acknowledged;
    slot->retryAt = 0;
    slot->flowControlled = false;
    if (rejected) ++diagnostics_.rejectedDeliveries;
    // The next frame in this same poll may already reuse the settled slot.
    if (slot == pendingReset_) {
      resetStatus_ = slot->status;
      pendingReset_ = nullptr;
    }
    return true;
  }

  void flush() {
    const uint64_t now = clock_.milliseconds();
    for (auto& slot : outcomes_)
      if (slot.pending() && slot.reply.messageId && now >= slot.retryAt) sendResult(slot, now);
  }

  void disconnected() {
    // Drop the old socket's ACK window, but honor explicit flow control.
    for (auto& slot : outcomes_)
      if (slot.pending() && !slot.flowControlled) slot.retryAt = 0;
  }

  void resetIdentity() {
    clearReset();
    for (auto& slot : outcomes_) {
      slot.reply.reset();
      slot.status = CommandResultStatus::Unknown;
      slot.retryAt = 0;
      slot.flowControlled = slot.replayQueued = false;
    }
  }

  bool pending() const {
    for (const auto& slot : outcomes_) if (slot.pending()) return true;
    return false;
  }
  bool pending(const char* commandId) const {
    const Outcome* slot = find(commandId);
    return slot && slot->pending();
  }
  CommandResultStatus status(const char* commandId) const {
    const Outcome* slot = find(commandId);
    return slot ? slot->status : CommandResultStatus::Unknown;
  }

  CommandResultStatus resetStatus() const {
    // The board may also check for authentication rejection after polling.
    return resetExpired() ? CommandResultStatus::Unknown : resetStatus_;
  }
  void expireReset() {
    if (resetExpired()) clearReset();
  }
  void clearReset() {
    // Retain the command ID for deduplication without replaying a success.
    if (pendingReset_) pendingReset_->status = CommandResultStatus::Expired;
    pendingReset_ = nullptr;
    resetStatus_ = CommandResultStatus::Unknown;
  }

 private:
  bool resetExpired() const {
    return pendingReset_ && static_cast<uint32_t>(clock_.milliseconds() - resetStartedAt_) >= 60000UL;
  }

  const Outcome* find(const char* id) const {
    if (!id || !*id) return nullptr;
    for (const auto& slot : outcomes_)
      if (!strcmp(slot.reply.commandId, id)) return &slot;
    return nullptr;
  }
  Outcome* pendingResult(uint64_t id) {
    // Check at receipt, before a late ACK can become a terminal decision.
    expireReset();
    for (auto& slot : outcomes_)
      if (slot.status == CommandResultStatus::Pending && slot.reply.messageId == id) return &slot;
    return nullptr;
  }

  // Keep the overflow reply off the normal callback stack.
#if defined(__GNUC__)
  __attribute__((noinline))
#endif
  void replyQueueFull(const Message& request, uint64_t id) {
    Message reply;
    fillReply(reply, request, id, WriteResult::failure("command_queue_full"), nullptr);
    link_.send(reply);
  }

  void acknowledge(Outcome& slot, const Message& request, uint64_t id,
                   const WriteResult& result, const Value* value) {
    fillReply(slot.reply, request, id, result, value);
    const uint64_t now = clock_.milliseconds();
    if (request.datastreamId == FLOVA_FACTORY_RESET_DATASTREAM_ID &&
        result.status == WriteStatus::Accepted) {
      pendingReset_ = &slot;
      resetStartedAt_ = static_cast<uint32_t>(now);
      resetStatus_ = CommandResultStatus::Pending;
    }
    sendResult(slot, now);
  }

  static void fillReply(Message& reply, const Message& request, uint64_t id,
                        const WriteResult& result, const Value* value) {
    const bool accepted = result.accepted();
    reply.kind = accepted ? MessageKind::Acknowledgement : MessageKind::Error;
    reply.messageId = id;
    reply.datastreamId = request.datastreamId;
    Value::copy(reply.commandId, request.commandId);
    Value::copy(reply.correlationId, request.correlationId);
    Value::copy(reply.reason, result.reason);
    if (!accepted) {
      const size_t reasonLen = detail::boundedLength(reply.reason, sizeof(reply.reason) - 1);
      if (!reasonLen || !detail::validUtf8(reply.reason, reasonLen))
        Value::copy(reply.reason,
                    result.status == WriteStatus::Rejected ? "rejected" : "failed");
    }
    reply.revision = request.revision;
    reply.resultStatus = accepted ? 0 : result.status == WriteStatus::Rejected ? 4 : 3;
    if (result.status == WriteStatus::NoChange) reply.resultStatus = 2;
    if (!request.datastreamId) Value::copy(reply.unresolvedKey, request.unresolvedKey);
    else if (request.datastreamId == FLOVA_FACTORY_RESET_DATASTREAM_ID && accepted)
      reply.value = Value::from(true);
    else if (value) reply.value = *value;
  }

  void sendResult(Outcome& slot, uint64_t now) {
    // Earlier sends in the same flush may have taken us past the deadline.
    if (&slot == pendingReset_ && resetExpired()) {
      clearReset();
      return;
    }
    slot.flowControlled = false;
    // A settled duplicate only needs a transport retry. It already has a
    // terminal decision, so never start a second ACK window for it.
    if (slot.status != CommandResultStatus::Pending) {
      slot.replayQueued = !link_.send(slot.reply);
      slot.retryAt = slot.replayQueued ? now + 50 : 0;
      return;
    }
    // Allow five seconds for an ACK (two seconds for factory reset so retries
    // happen promptly) only after the transport accepts the result. A busy link
    // has nothing to acknowledge. Retry the same ID.
    const uint64_t ackWindow =
        slot.reply.datastreamId == FLOVA_FACTORY_RESET_DATASTREAM_ID ? 2000 : 5000;
    slot.retryAt = now + ackWindow;
    if (!link_.send(slot.reply)) slot.retryAt = now + 50;
  }

  Link& link_;
  Clock& clock_;
  Diagnostics& diagnostics_;
  Outcome outcomes_[FLOVA_COMMAND_DEDUP_CAPACITY];
  Outcome* pendingReset_ = nullptr;
  uint32_t resetStartedAt_ = 0;
  CommandResultStatus resetStatus_ = CommandResultStatus::Unknown;
};

}  // namespace detail
}  // namespace flova
