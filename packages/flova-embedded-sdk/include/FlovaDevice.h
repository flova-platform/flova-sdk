#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "FlovaBuildConfig.h"
#include "FlovaDatastreamId.h"
#include "FlovaDevicePorts.h"
#include "FlovaStorageTypes.h"
#include "FlovaText.h"
#include "FlovaValue.h"

// Board ports provide Link, Storage, Clock and Logger. The runtime dispatches
// commands on the thread that calls Device::run().
class FlovaSettingsStore;
class FlovaManagedRegistry;

namespace flova {

static const size_t kMaxDatastreams = FLOVA_DATASTREAM_CAPACITY;

class Device;
template <typename T> class Datastream;
template <typename T> class Setting;

enum class CommandResultStatus : uint8_t { Unknown, Pending, Acknowledged, Rejected };

class Device {
 public:
  typedef WriteResult (*FactoryResetHandler)(void* context,
                                             const char* commandId);
  Device(Link& link, Storage& storage, Clock& clock, Logger&)
      : link_(link), storage_(storage), clock_(clock),
        nextMessageId_(static_cast<uint64_t>(link.messageNonce()) << 32),
        count_(0),
        factoryResetHandler_(nullptr), factoryResetContext_(nullptr), started_(false) {}

  bool begin() {
    if (started_) return false;
    const uint32_t nonce = link_.messageNonce();
    if (!nonce) return false;
    if ((nextMessageId_ >> 32) == 0) nextMessageId_ = static_cast<uint64_t>(nonce) << 32;
    linkAttached_ = true;
    link_.streamKeys(readKey, this);
    link_.attachClock(&clock_);
    link_.setReceiver(receive, this);
    link_.streamCapacity(datastreamCapacity());
    for (size_t i = 0; i < count_; ++i) stateAt(i).id = static_cast<DatastreamId>(i + 1);
    if (!link_.begin()) return failBegin();
    started_ = true;
    return true;
  }

  ~Device() { detachLink(); }
  Device(const Device&) = delete;
  Device& operator=(const Device&) = delete;

  // The application stops polling before detaching a borrowed link.
  void detachLink() {
    if (!linkAttached_) return;
    link_.setReceiver(nullptr, nullptr);
    link_.streamKeys(nullptr, nullptr);
    link_.attachClock(nullptr);
    linkAttached_ = false;
    started_ = false;
    resetSessionState();
  }

  // Call from the board loop. Hardware handlers and queued remote commands
  // are applied only through this lifecycle boundary.
  void run() {
    link_.poll();
    if (!started_ || !link_.connected()) {
      if (wasOnline_) resetSessionState();
      return;
    }
    wasOnline_ = true;
    if (link_.applicationPaused()) return;
    flushResults();
    syncTime();
    // Idle polls need no registry traversal, even for paged registrations.
    if (!dirtyCount_ || clock_.milliseconds() < stateRetryAt_) return;
    const size_t start = publishCursor_;
    publishRange(start, count_);
    publishRange(0, start);
  }

  void resetIdentityState() {
    for (auto& slot : outcomes_) {
      slot.reply.reset();
      slot.retryAt = 0;
      slot.pending = false;
      slot.flowControlled = false;
      slot.status = CommandResultStatus::Unknown;
    }
    for (size_t i = 0; i < count_; ++i) stateAt(i).lastCloudRevision = 0;
    resetSessionState();
  }

 private:
  void resetSessionState() {
    // The old socket can no longer deliver its ACK. Replay the cached result
    // on reconnect, preserving explicit backpressure and the original ID.
    for (auto& slot : outcomes_)
      if (slot.pending && !slot.flowControlled) slot.retryAt = 0;
    for (auto& d : deliveries_) d = Delivery{};
    stateRetryAt_ = 0;
    pendingTimeId_[0] = 0;
    timeRetryAt_ = 0;
    if (dirtyCount_) {
      for (size_t i = 0; i < count_; ++i) stateAt(i).dirty = false;
      dirtyCount_ = 0;
    }
    wasOnline_ = false;
  }

 public:
  const Diagnostics& diagnostics() const { return diagnostics_; }
  StorageInfo storageInfo(bool refresh = false) {
    if (refresh) storage_.refreshCapacity();
    return storage_.info();
  }
  size_t datastreamCount() const { return count_; }
  uint16_t datastreamCapacity() const {
    return static_cast<uint16_t>(count_ > kMaxDatastreams ? count_ : kMaxDatastreams);
  }
  bool ready() const { return started_ && link_.connected(); }
  uint64_t originateMessageId() {
    if (++nextMessageId_ == 0) ++nextMessageId_;
    return nextMessageId_;
  }

  void setFactoryResetHandler(FactoryResetHandler handler, void* context) {
    factoryResetHandler_ = handler;
    factoryResetContext_ = context;
  }

  bool commandResultsPending() const {
    for (const auto& slot : outcomes_) if (slot.pending) return true;
    return false;
  }

  bool commandResultPending(const char* commandId) const {
    if (!commandId || !*commandId) return false;
    for (const auto& slot : outcomes_)
      if (slot.pending && !strcmp(slot.reply.commandId, commandId)) return true;
    return false;
  }

  CommandResultStatus commandResultStatus(const char* commandId) const {
    if (!commandId || !*commandId) return CommandResultStatus::Unknown;
    for (const auto& slot : outcomes_)
      if (!strcmp(slot.reply.commandId, commandId)) return slot.status;
    return CommandResultStatus::Unknown;
  }

  template <typename T> Datastream<T> datastream(const char* key);
  template <typename T> Datastream<T> stream(const char* key) { return datastream<T>(key); }
  template <typename T> Setting<T> setting(const char* key, const T& defaultValue);

  WriteResult write(DatastreamId id, const Value& value,
                    Origin origin = Origin::LocalLogic) {
    State* current = stateForId(id);
    return current ? apply(*current, value, origin)
                   : WriteResult::failure("unknown_datastream");
  }

  WriteResult report(DatastreamId id, const Value& value,
                     Origin origin = Origin::SensorRead) {
    State* current = stateForId(id);
    return current ? report(*current, value, origin)
                   : WriteResult::failure("unknown_datastream");
  }

 private:
  template <typename T> friend class Datastream;
  template <typename T> friend class Setting;
  friend class ::FlovaSettingsStore;
  friend class ::FlovaManagedRegistry;

  static_assert(FLOVA_COMMAND_DEDUP_CAPACITY > 0,
                "FLOVA_COMMAND_DEDUP_CAPACITY must be positive");

  static bool validKey(const char* key, size_t& outLength) {
    if (!key || !*key) return false;
    const size_t length = detail::boundedLength(key, FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1);
    if (length > FLOVA_MAX_DATASTREAM_KEY_LENGTH) return false;
    outLength = length;
    return true;
  }

  bool isCommandExpired(const Message& message) const {
    return message.expiresAtUtcMs &&
           (!clock_.utcValid() || clock_.utcMilliseconds() >= message.expiresAtUtcMs);
  }

  // Cast back to the exact registered function type before invocation.
  using WriteHandler = void (*)();
  struct Descriptor {
    char key[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1] = {};
  };

  struct ParameterState {
    Value staged;
    Value value;
    ParameterState* next = nullptr;
    char key[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1] = {};
    ValueType valueType : 3;
    bool narrowInt : 1;
    bool seen : 1;
    ParameterState() : valueType(ValueType::Text), narrowInt(false), seen(false) {}
  };

  ParameterState* parameterFor(const char* key) const {
    size_t length = 0;
    if (!validKey(key, length)) return nullptr;
    for (auto* p = firstParameter_; p; p = p->next)
      if (!strcmp(p->key, key)) return p;
    return nullptr;
  }

  template <typename T> ParameterState* registerParameter(const char* key, const T& defaultValue) {
    size_t length = 0;
    if (started_ || !validKey(key, length)) return nullptr;
    if (ParameterState* existing = parameterFor(key)) {
      if (existing->valueType != Codec<T>::valueType) return nullptr;
      if (Codec<T>::isNarrowInt && !existing->narrowInt) return nullptr;
      return existing;
    }
    Value encoded = Codec<T>::encode(defaultValue);
    if (!Codec<T>::valid(defaultValue) || !validValue(encoded)) return nullptr;
    ParameterState* parameter = nullptr;
#if FLOVA_PARAMETER_CAPACITY
    if (parameterCount_ < FLOVA_PARAMETER_CAPACITY) parameter = &parameters_[parameterCount_];
#endif
    if (!parameter && allocateParameter_) parameter = allocateParameter_();
    if (!parameter) return nullptr;
    memcpy(parameter->key, key, length + 1);
    parameter->valueType = Codec<T>::valueType;
    parameter->narrowInt = Codec<T>::isNarrowInt;
    parameter->value = encoded;
    parameter->next = firstParameter_;
    firstParameter_ = parameter;
    ++parameterCount_;
    return parameter;
  }

  const Descriptor* descriptorFor(size_t slot) const {
    if (slot >= count_) return nullptr;
    return &descriptorAt(slot);
  }

  static bool readKey(void* context, size_t slot, char* output, size_t capacity) {
    Device& self = *static_cast<Device*>(context);
    const Descriptor* descriptor = self.descriptorFor(slot);
    if (!descriptor) return false;
    const size_t length = strlen(descriptor->key);
    if (!output || capacity <= length) return false;
    memcpy(output, descriptor->key, length + 1);
    return true;
  }

  struct State {
    uint64_t updatedAt = 0;
    Value payload;
    WriteHandler writeHandler = nullptr;
    WriteResult (*dispatch)(WriteHandler, void*, const Value&) = nullptr;
    void* writeContext = nullptr;
    uint32_t revision = 0;
    uint32_t lastCloudRevision = 0;
    DatastreamId id = FLOVA_INVALID_DATASTREAM_ID;
    uint8_t keyLength = 0;
    ValueType valueType : 3;
    Mode mode : 2;
    Origin origin : 3;
    Quality quality : 2;
    bool narrowInt : 1;
    bool hasValue : 1;
    bool dirty : 1;
    State()
        : valueType(ValueType::Text),
          mode(Mode::State),
          origin(Origin::Unknown),
          quality(Quality::Stale),
          narrowInt(false),
          hasValue(false),
          dirty(false) {}
  };

  // Managed clients can append pages during setup. Existing handles never move
  // and polling, commands and reports never allocate a page.
  static_assert(kMaxDatastreams > 0 && kMaxDatastreams < FLOVA_FACTORY_RESET_DATASTREAM_ID,
                "Invalid datastream reserve");
  static constexpr size_t kPageSize = 4;
  struct StreamPage {
    State states[kPageSize];
    Descriptor descriptors[kPageSize];
    StreamPage* next = nullptr;
  };
  StreamPage* pages_ = nullptr;
  StreamPage* (*allocatePage_)() = nullptr;
  StreamPage& pageAt(size_t slot) const {
    StreamPage* page = pages_;
    for (size_t n = (slot - kMaxDatastreams) / kPageSize; n; --n) page = page->next;
    return *page;
  }
  State& stateAt(size_t slot) {
    if (slot < kMaxDatastreams) return states_[slot];
    return pageAt(slot).states[(slot - kMaxDatastreams) % kPageSize];
  }
  const State& stateAt(size_t slot) const {
    if (slot < kMaxDatastreams) return states_[slot];
    return pageAt(slot).states[(slot - kMaxDatastreams) % kPageSize];
  }
  Descriptor& descriptorAt(size_t slot) {
    if (slot < kMaxDatastreams) return descriptors_[slot];
    return pageAt(slot).descriptors[(slot - kMaxDatastreams) % kPageSize];
  }
  const Descriptor& descriptorAt(size_t slot) const {
    if (slot < kMaxDatastreams) return descriptors_[slot];
    return pageAt(slot).descriptors[(slot - kMaxDatastreams) % kPageSize];
  }

  // Keep results across reconnects, not reboots. Never evict a pending reply.
  struct Outcome {
    Message reply;
    uint64_t retryAt = 0;
    bool pending = false;
    bool flowControlled = false;
    CommandResultStatus status = CommandResultStatus::Unknown;
  };

  Outcome* pendingResult(uint64_t id) {
    for (auto& slot : outcomes_)
      if (slot.pending && slot.reply.messageId == id) return &slot;
    return nullptr;
  }

  State* state(const char* key, ValueType type, bool narrowInt = false) {
    size_t length = 0;
    if (!validKey(key, length) || !strcmp(key, "__flova.factory_reset")) return nullptr;
    for (size_t i = 0; i < count_; ++i) {
      if (strcmp(descriptorAt(i).key, key) == 0) {
        State& existing = stateAt(i);
        if (existing.valueType != type || existing.narrowInt != narrowInt) return nullptr;
        return &existing;
      }
    }
    if (count_ >= FLOVA_FACTORY_RESET_DATASTREAM_ID - 1) return nullptr;
    if (count_ >= kMaxDatastreams) {
      if (started_ || !allocatePage_) return nullptr;
      if ((count_ - kMaxDatastreams) % kPageSize == 0) {
        StreamPage* page = allocatePage_();
        if (!page) return nullptr;
        if (!pages_) pages_ = page;
        else pageAt(count_ - 1).next = page;
      }
    }
    memcpy(descriptorAt(count_).key, key, length + 1);
    State& out = stateAt(count_++);
    out.valueType = type;
    out.narrowInt = narrowInt;
    out.keyLength = static_cast<uint8_t>(length);
    // Sensor helpers may first resolve inside loop(), after begin().
    if (started_) out.id = static_cast<DatastreamId>(count_);
    return &out;
  }
  State* stateForId(DatastreamId id) {
    if (!flovaValidDatastreamId(id) || id > count_) return nullptr;
    State& entry = stateAt(id - 1);
    return entry.id == id ? &entry : nullptr;
  }

  static void receive(void* context, const Message& message) {
    static_cast<Device*>(context)->receive(message);
  }
  bool failBegin() {
    detachLink();
    return false;
  }
  void receive(const Message& message) {
    if (message.kind == MessageKind::TimeResponse) return acceptTime(message);
    if (message.kind == MessageKind::Acknowledgement) {
      settleDelivery(message.messageId, false);
      return;
    }
    if (message.kind == MessageKind::FlowControl) {
      const uint64_t until = clock_.milliseconds() + message.retryAfterMs;
      if (!message.messageId) {
        stateRetryAt_ = until;
        return;
      }
      if (auto* slot = pendingResult(message.messageId)) {
        slot->retryAt = until;
        slot->flowControlled = true;
      } else
        for (auto& entry : deliveries_)
          if (entry.messageId && entry.messageId == message.messageId) entry.retryAt = until;
      return;
    }
    if (message.kind == MessageKind::Rejection) {
      settleDelivery(message.messageId, true);
      return;
    }
    if (message.kind != MessageKind::WriteRequest) return;
    if (!message.commandId[0] || !memchr(message.commandId, 0, sizeof(message.commandId))) return;
    Outcome* slot = nullptr;
    for (auto& entry : outcomes_) {
      if (!strcmp(entry.reply.commandId, message.commandId)) {
        ++diagnostics_.duplicateCommands;
        const uint64_t now = clock_.milliseconds();
        if (entry.reply.messageId && now >= entry.retryAt) {
          if (entry.pending) sendResult(entry, now);
          else if (!link_.send(entry.reply)) {
            // A replay of a settled result only needs retrying if it never left.
            entry.pending = true;
            entry.status = CommandResultStatus::Pending;
            entry.retryAt = now + 50;
          }
        }
        return;
      }
      if (!entry.pending && (!slot || entry.reply.messageId < slot->reply.messageId)) slot = &entry;
    }
    if (!slot) {
      ++diagnostics_.queueOverflow;
      return replyQueueFull(message);
    }
    slot->pending = true;
    slot->status = CommandResultStatus::Pending;
    slot->reply.messageId = 0;  // Reserved while the application callback runs.
    Value::copy(slot->reply.commandId, message.commandId);
    if (message.datastreamId == FLOVA_FACTORY_RESET_DATASTREAM_ID) {
      if (link_.applicationPaused())
        return acknowledge(*slot, message, WriteResult::failure("maintenance"), nullptr);
      if (isCommandExpired(message))
        return acknowledge(*slot, message, WriteResult::reject(clock_.utcValid() ? "command_expired" : "utc_time_required"), nullptr);
      const WriteResult result =
          message.value.type == ValueType::Boolean && message.value.scalar.boolean &&
                  factoryResetHandler_
              ? factoryResetHandler_(factoryResetContext_, message.commandId)
              : WriteResult::reject("factory_reset_invalid");
      acknowledge(*slot, message, result, nullptr);
      return;
    }
    State* current = stateForId(message.datastreamId);
    if (!current) return acknowledge(*slot, message, WriteResult::reject("unknown_datastream"), nullptr);
    if (isCommandExpired(message))
      return acknowledge(*slot, message, WriteResult::reject(clock_.utcValid() ? "command_expired" : "utc_time_required"), current);
    bool stale = message.revision && message.revision <= current->lastCloudRevision;
    WriteResult result = stale
        ? current->hasValue ? WriteResult::noChange() : WriteResult::reject("state_unavailable")
        : apply(*current, message.value, message.origin, false);
    if (result.accepted() && message.revision > current->lastCloudRevision) current->lastCloudRevision = message.revision;
    acknowledge(*slot, message, result, current);
  }

  // Keep the overflow reply off the normal callback stack.
#if defined(__GNUC__)
  __attribute__((noinline))
#endif
  void replyQueueFull(const Message& request) {
    Message reply;
    fillReply(reply, request, WriteResult::failure("command_queue_full"), nullptr);
    link_.send(reply);
  }

  const char* validateWriteValue(const State& state, const Value& value) const {
    if (link_.applicationPaused()) return "maintenance";
    if (state.valueType != value.type) return "type_mismatch";
    if (!validValue(value)) return "invalid_value";
    if (state.narrowInt && value.type == ValueType::Int64 &&
        (value.scalar.integer < INT_MIN || value.scalar.integer > INT_MAX))
      return "out_of_range";
    if (value.type == ValueType::Text &&
        !link_.acceptsText(value.text, state.keyLength, state.revision + 1))
      return "invalid_text_payload";
    return nullptr;
  }

  // Keep application callbacks off the command decoder stack.
#if defined(__GNUC__)
  __attribute__((noinline))
#endif
  WriteResult apply(State& state, const Value& value, Origin origin, bool publishState = true) {
    if (const char* error = validateWriteValue(state, value)) {
      return link_.applicationPaused() ? WriteResult::failure(error) : WriteResult::reject(error);
    }
    if (state.mode == Mode::Sample || state.mode == Mode::Event)
      return WriteResult::reject("not_writable");
    if (state.hasValue && state.payload == value && state.mode != Mode::Command)
      return WriteResult::noChange();
    return applyToWriter(state, value, origin, publishState);
  }

  WriteResult applyToWriter(State& state, const Value& value, Origin origin, bool publishState) {
    WriteResult result = invoke(state, value);
    // The command result already carries the applied value. Only local
    // writes need a separate state report.
    if (result.accepted()) update(state, value, origin, publishState);
    return result;
  }

  WriteResult report(State& state, const Value& value, Origin origin) {
    if (const char* error = validateWriteValue(state, value)) {
      return link_.applicationPaused() ? WriteResult::failure(error) : WriteResult::reject(error);
    }
    if (!link_.connected()) return WriteResult::reject("offline");
    update(state, value, origin);
    return WriteResult::accept();
  }

  static WriteResult invoke(State& state, const Value& value) {
    if (!state.dispatch) return WriteResult::failure("write_handler_missing");
    return state.dispatch(state.writeHandler, state.writeContext, value);
  }

  void update(State& state, const Value& value, Origin origin, bool publishState = true) {
    state.payload = value;
    state.hasValue = true;
    state.origin = origin;
    state.quality = Quality::Good;
    if (++state.revision == 0) state.revision = 1;
    state.updatedAt = clock_.milliseconds();
    const bool bound = flovaValidDatastreamId(state.id);
    setDirty(state, publishState && started_ && bound && link_.connected());
    if (state.dirty) publish(state);
  }

  void setDirty(State& state, bool dirty) {
    if (state.dirty == dirty) return;
    state.dirty = dirty;
    if (dirty) ++dirtyCount_;
    else --dirtyCount_;
  }

  // Walk overflow pages once in cursor order. Looking up each slot from
  // the head makes a scan quadratic once the static reserve is exceeded.
  void publishRange(size_t slot, size_t end) {
    if (slot >= end || !dirtyCount_) return;
    while (slot < end && slot < kMaxDatastreams) {
      State& state = states_[slot++];
      if (state.dirty) publish(state);
    }
    if (slot >= end) return;
    StreamPage* page = &pageAt(slot);
    size_t offset = (slot - kMaxDatastreams) % kPageSize;
    while (slot < end) {
      State& state = page->states[offset++];
      if (state.dirty) publish(state);
      ++slot;
      if (offset == kPageSize) {
        page = page->next;
        offset = 0;
      }
    }
  }

  struct Delivery {
    uint64_t messageId = 0;
    uint64_t sentAt = 0, retryAt = 0;
    uint32_t revision = 0;
    uint16_t slot = 0;
  };
  // Coalesced state needs a bounded number of outstanding transmissions, not
  // one timer/message record per declared datastream. A retry of a changed
  // value receives a fresh ID; an ACK only retires the revision actually sent.
  void publish(State& state) {
    const uint64_t now = clock_.milliseconds();
    if (!flovaValidDatastreamId(state.id) || now < stateRetryAt_) return;
    const size_t slot = state.id - 1;
    Delivery* delivery = nullptr;
    for (auto& entry : deliveries_) {
      if (entry.messageId && entry.slot == slot) { delivery = &entry; break; }
    }
    if (delivery && (now < delivery->retryAt ||
        (delivery->revision == state.revision && now - delivery->sentAt < 5000))) return;
    if (!delivery) {
      // Timed-out sample receipts do not monopolize the four live slots.
      for (auto& entry : deliveries_) {
        if (entry.messageId && !stateAt(entry.slot).dirty && now >= entry.retryAt &&
            now - entry.sentAt >= 5000) entry = Delivery{};
      }
    }
    if (!delivery) {
      for (auto& entry : deliveries_) if (!entry.messageId) { delivery = &entry; break; }
    }
    if (!delivery) return;
    const bool hadPriorSend = delivery->messageId != 0;
    const uint64_t messageId =
        hadPriorSend && delivery->revision == state.revision
            ? delivery->messageId
            : originateMessageId();
    Message message;
    message.kind = MessageKind::StateUpdate;
    message.messageId = messageId;
    message.datastreamId = state.id;
    message.value = state.payload;
    message.revision = state.revision;
    message.origin = state.origin;
    message.timestamp = clock_.utcValid() ? clock_.utcMilliseconds() : 0;
    message.monotonic = now;
    if (link_.send(message)) {
      delivery->slot = static_cast<uint16_t>(slot);
      delivery->messageId = messageId;
      delivery->revision = state.revision;
      delivery->sentAt = now;
      delivery->retryAt = 0;
      if (state.mode == Mode::Sample || state.mode == Mode::Event) setDirty(state, false);
      publishCursor_ = (slot + 1) % count_;
    } else if (hadPriorSend) {
      delivery->retryAt = now + 50;
    } else {
      stateRetryAt_ = now + 50;
    }
  }

  void finishDelivery(uint64_t messageId, bool rejected) {
    for (auto& delivery : deliveries_) {
      if (!delivery.messageId || delivery.messageId != messageId) continue;
      State& state = stateAt(delivery.slot);
      if (state.revision == delivery.revision) setDirty(state, false);
      if (rejected) ++diagnostics_.rejectedDeliveries;
      delivery = Delivery{};
      return;
    }
  }

  void acknowledge(Outcome& slot, const Message& request, const WriteResult& result, const State* state) {
    slot.reply.reset();
    fillReply(slot.reply, request, result, state);
    sendResult(slot, clock_.milliseconds());
  }

  void fillReply(Message& reply, const Message& request, const WriteResult& result, const State* state) {
    const bool accepted = result.accepted();
    reply.kind = accepted ? MessageKind::Acknowledgement : MessageKind::Error;
    reply.messageId = originateMessageId();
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
    else if (state && state->hasValue) reply.value = state->payload;
  }

  void sendResult(Outcome& slot, uint64_t now) {
    slot.flowControlled = false;
    // Allow five seconds for an ACK (two seconds for factory reset so retries
    // happen promptly) only after the transport accepts the result. A busy link
    // has nothing to acknowledge. Retry the same ID.
    const uint64_t ackWindow =
        slot.reply.datastreamId == FLOVA_FACTORY_RESET_DATASTREAM_ID ? 2000 : 5000;
    slot.retryAt = now + ackWindow;
    if (!link_.send(slot.reply)) slot.retryAt = now + 50;
  }

  void flushResults() {
    const uint64_t now = clock_.milliseconds();
    for (auto& slot : outcomes_)
      if (slot.pending && slot.reply.messageId && now >= slot.retryAt) sendResult(slot, now);
  }

  void syncTime() {
    const uint64_t now = clock_.milliseconds();
    // Tick zero is a valid send time. The ID marks an outstanding request.
    if (pendingTimeId_[0]) {
      if (now - lastTimeRequest_ <= 30000) return;
      pendingTimeId_[0] = 0;
      ++diagnostics_.clockSyncFailures;
    }
    if (now < timeRetryAt_) return;
    if (clock_.utcValid() && now - lastTimeRequest_ < 21600000ULL) return;
    Message request;
    request.kind = MessageKind::TimeRequest;
    request.messageId = originateMessageId();
    request.monotonic = now;
    snprintf(request.commandId, sizeof(request.commandId), "time-%lu",
             static_cast<unsigned long>(++timeSequence_));
    if (link_.send(request)) {
      lastTimeRequest_ = now;
      timeRetryAt_ = 0;
      Value::copy(pendingTimeId_, request.commandId);
    } else {
      timeRetryAt_ = now + 1000;
    }
  }
  void acceptTime(const Message& response) {
    if (!pendingTimeId_[0] || !response.timestamp ||
        !memchr(response.commandId, 0, sizeof(response.commandId)) ||
        strcmp(response.commandId, pendingTimeId_)) return;
    const uint64_t elapsed = clock_.milliseconds() - lastTimeRequest_;
    const uint64_t uncertainty = elapsed / 2;
    pendingTimeId_[0] = 0;
    if (elapsed > 30000 || response.timestamp > UINT64_MAX - uncertainty) {
      ++diagnostics_.clockSyncFailures;
      return;
    }
    clock_.setUtc(response.timestamp + uncertainty, uncertainty);
  }

  void settleDelivery(uint64_t messageId, bool rejected) {
    if (!messageId) return;
    if (auto* slot = pendingResult(messageId)) {
      slot->pending = false;
      slot->status = rejected ? CommandResultStatus::Rejected : CommandResultStatus::Acknowledged;
      slot->retryAt = 0;
      if (rejected) ++diagnostics_.rejectedDeliveries;
      return;
    }
    finishDelivery(messageId, rejected);
  }

  Link& link_;
  Storage& storage_;
  Clock& clock_;
  State states_[kMaxDatastreams];
#if FLOVA_PARAMETER_CAPACITY
  ParameterState parameters_[FLOVA_PARAMETER_CAPACITY];
#endif
  Descriptor descriptors_[kMaxDatastreams]{};
  Delivery deliveries_[4];
  Outcome outcomes_[FLOVA_COMMAND_DEDUP_CAPACITY];
  uint64_t lastTimeRequest_ = 0;
  uint64_t timeRetryAt_ = 0;
  uint64_t stateRetryAt_ = 0;
  uint64_t nextMessageId_;
  ParameterState* firstParameter_ = nullptr;
  ParameterState* (*allocateParameter_)() = nullptr;
  size_t count_;
  size_t parameterCount_ = 0;
  size_t publishCursor_ = 0;
  FactoryResetHandler factoryResetHandler_;
  void* factoryResetContext_;
  Diagnostics diagnostics_;
  uint32_t timeSequence_ = 0;
  char pendingTimeId_[sizeof("time-4294967295")] = {};
  uint16_t dirtyCount_ = 0;
  bool started_;
  bool wasOnline_ = false;
  bool linkAttached_ = false;
};

template <typename T> class Datastream {
 public:
  Datastream() : device_(nullptr), state_(nullptr) {}
  Datastream(Device& device, Device::State* state) : device_(&device), state_(state) {}
  bool valid() const { return state() != nullptr; }
  bool hasValue() const {
    const Device::State* current = state();
    return current && current->hasValue;
  }
  T value() const {
    const Device::State* current = state();
    return current && current->hasValue ? Codec<T>::decode(current->payload) : T();
  }
  Snapshot<T> snapshot() const {
    const Device::State* current = state();
    if (!current) return {T(), false, 0, Origin::Unknown, Quality::Stale, false, 0};
    const T value = current->hasValue ? Codec<T>::decode(current->payload) : T();
    return {value, current->hasValue, current->updatedAt, current->origin,
            current->quality, current->dirty, current->revision};
  }
  WriteResult write(const T& value) {
    if (!Codec<T>::valid(value)) return WriteResult::reject("invalid_value");
    Device::State* current = state();
    if (!current) return WriteResult::failure("registration_full");
    return device_->apply(*current, Codec<T>::encode(value), Origin::LocalLogic);
  }
  WriteResult report(const T& value, Origin origin = Origin::SensorRead) {
    if (!Codec<T>::valid(value)) return WriteResult::reject("invalid_value");
    Device::State* current = state();
    if (!current) return WriteResult::failure("registration_full");
    return device_->report(*current, Codec<T>::encode(value), origin);
  }
  bool tryMode(Mode value) {
    Device::State* current = state();
    if (!current || static_cast<uint8_t>(value) > static_cast<uint8_t>(Mode::Event))
      return false;
    current->mode = value;
    return true;
  }
  Datastream& mode(Mode value) { tryMode(value); return *this; }
  bool tryOnWrite(WriteResult (*handler)(T)) { return registerWrite(handler); }
  bool tryOnWrite(WriteResult (*handler)(void*, T), void* context) { return registerWrite(handler, context); }
  bool tryOnWrite(void (*handler)(T)) { return registerWrite(handler); }
  bool tryOnWrite(void (*handler)(void*, T), void* context) { return registerWrite(handler, context); }
  Datastream& onWrite(WriteResult (*handler)(T)) { tryOnWrite(handler); return *this; }
  Datastream& onWrite(WriteResult (*handler)(void*, T), void* context) { tryOnWrite(handler, context); return *this; }
  Datastream& onWrite(void (*handler)(T)) { tryOnWrite(handler); return *this; }
  Datastream& onWrite(void (*handler)(void*, T), void* context) { tryOnWrite(handler, context); return *this; }
 private:
  static WriteResult call(WriteResult (*fn)(T), void*, T value) { return fn(value); }
  static WriteResult call(WriteResult (*fn)(void*, T), void* ctx, T value) { return fn(ctx, value); }
  static WriteResult call(void (*fn)(T), void*, T value) { fn(value); return WriteResult::accept(); }
  static WriteResult call(void (*fn)(void*, T), void* ctx, T value) { fn(ctx, value); return WriteResult::accept(); }
  static void* contextOf(void* context = nullptr) { return context; }
  template <typename Handler, typename... Args>
  bool registerWrite(Handler handler, Args... args) {
    Device::State* current = state();
    if (!current || !handler) return false;
    current->writeHandler = reinterpret_cast<Device::WriteHandler>(handler);
    current->writeContext = contextOf(args...);
    current->dispatch = [](Device::WriteHandler raw, void* context, const Value& value) {
      return call(reinterpret_cast<Handler>(raw), context, Codec<T>::decode(value));
    };
    return true;
  }
  Device::State* state() const { return state_; }
  Device* device_;
  Device::State* state_;
};

template <typename T> class Setting {
 public:
  Setting() : parameter_(nullptr) {}
  explicit Setting(Device::ParameterState* parameter) : parameter_(parameter) {}
  Setting(Device&, Device::ParameterState* parameter) : parameter_(parameter) {}
  bool valid() const { return parameter_ != nullptr; }
  bool hasValue() const { return valid(); }
  T value() const { return hasValue() ? Codec<T>::decode(parameter_->value) : T(); }
 private:
  Device::ParameterState* parameter_;
};

template <> inline Datastream<bool> Device::datastream<bool>(const char* key) { return Datastream<bool>(*this, state(key, ValueType::Boolean)); }
template <> inline Datastream<int> Device::datastream<int>(const char* key) { return Datastream<int>(*this, state(key, ValueType::Int64, true)); }
template <> inline Datastream<int64_t> Device::datastream<int64_t>(const char* key) { return Datastream<int64_t>(*this, state(key, ValueType::Int64, false)); }
template <> inline Datastream<float> Device::datastream<float>(const char* key) { return Datastream<float>(*this, state(key, ValueType::Float)); }
template <> inline Datastream<double> Device::datastream<double>(const char* key) { return Datastream<double>(*this, state(key, ValueType::Double)); }
template <> inline Datastream<Text> Device::datastream<Text>(const char* key) { return Datastream<Text>(*this, state(key, ValueType::Text)); }

template <typename T> inline Setting<T> Device::setting(const char* key, const T& defaultValue) {
  return Setting<T>(registerParameter(key, defaultValue));
}

}  // namespace flova
