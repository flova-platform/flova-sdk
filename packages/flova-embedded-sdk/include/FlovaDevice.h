#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include "FlovaBuildConfig.h"
#include "FlovaDatastreamId.h"
#include "FlovaStorageTypes.h"
#include "FlovaText.h"

// Board ports provide Link, Storage, Clock and Logger. The runtime dispatches
// commands on the thread that calls Device::run().
class FlovaClient;
class FlovaSettingsStore;
class FlovaManagedRegistry;

namespace flova {

static const size_t kMaxDatastreams = FLOVA_DATASTREAM_CAPACITY;

enum class ConnectionState : uint8_t {
  Starting, Provisioning, ConnectingNetwork, SynchronizingTime,
  ConnectingCloud, Online, Retrying, Updating, Failed
};
enum class ValueType : uint8_t { Boolean, Int64, Float, Double, Text };
enum class Mode : uint8_t { State, Sample, Command, Event };
enum class Origin : uint8_t { Unknown, LocalLogic, SensorRead, PhysicalInput, UserCommand, CloudAutomation, DeviceRestore, Internal };
enum class Quality : uint8_t { Good, Stale, Invalid, HardwareError };
enum class WriteStatus : uint8_t { Accepted, Rejected, NoChange, Failed };
enum class MessageKind : uint8_t {
  StateUpdate,
  WriteRequest,
  Acknowledgement,
  Error,
  FlowControl,
  Rejection,
  Heartbeat,
  TimeRequest,
  TimeResponse,
};

struct WriteResult {
  WriteStatus status;
  const char* reason;
  const char* message;
  static WriteResult accept() { return {WriteStatus::Accepted, "", ""}; }
  static WriteResult reject(const char* reason, const char* message = "") { return {WriteStatus::Rejected, reason, message}; }
  static WriteResult noChange() { return {WriteStatus::NoChange, "", ""}; }
  static WriteResult failure(const char* reason, const char* message = "") { return {WriteStatus::Failed, reason, message}; }
  bool accepted() const { return status == WriteStatus::Accepted || status == WriteStatus::NoChange; }
};

inline WriteResult accept() { return WriteResult::accept(); }
inline WriteResult unchanged() { return WriteResult::noChange(); }
inline WriteResult reject(const char* reason, const char* message = "") {
  return WriteResult::reject(reason, message);
}

struct RgbColor { uint8_t r, g, b; };

inline int rgbHexDigit(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  return -1;
}

inline bool parseRgbHex(const Text& text, RgbColor& color) {
  if (!text.valid()) return false;
  const char* hex = text.c_str();
  if (strnlen(hex, 8) != 7 || hex[0] != '#') return false;
  uint8_t channels[3];
  for (size_t index = 0; index < 3; ++index) {
    const int high = rgbHexDigit(hex[index * 2 + 1]);
    const int low = rgbHexDigit(hex[index * 2 + 2]);
    if (high < 0 || low < 0) return false;
    channels[index] = static_cast<uint8_t>((high << 4) | low);
  }
  color = {channels[0], channels[1], channels[2]};
  return true;
}

inline Text formatRgbHex(const RgbColor& color) {
  char hex[8];
  snprintf(hex, sizeof(hex), "#%02X%02X%02X", color.r, color.g, color.b);
  return Text(hex);
}

struct Value {
  ValueType type;
  union { bool boolean; int64_t integer; float floating; double number; } scalar;
  Text text;
  Value() : type(ValueType::Text), scalar{} {}
  static Value from(bool v) { Value out; out.type = ValueType::Boolean; out.scalar.boolean = v; return out; }
  static Value from(int64_t v) { Value out; out.type = ValueType::Int64; out.scalar.integer = v; return out; }
  static Value from(float v) { Value out; out.type = ValueType::Float; out.scalar.floating = v; return out; }
  static Value from(double v) { Value out; out.type = ValueType::Double; out.scalar.number = v; return out; }
  static Value from(const char* v) { return from(Text(v)); }
  static Value from(const Text& v) { Value out; out.text = v; return out; }
  template <size_t N>
  static void copy(char (&target)[N], const char* source) {
    if (!source) source = "";
    const size_t length = strnlen(source, N - 1);
    memcpy(target, source, length);
    target[length] = 0;
  }
};

inline bool validValue(const Value& value) {
  switch (value.type) {
    case ValueType::Boolean: case ValueType::Int64: return true;
    case ValueType::Float: return isfinite(value.scalar.floating);
    case ValueType::Double: return isfinite(value.scalar.number);
    case ValueType::Text: return value.text.valid();
  }
  return false;
}

inline bool operator==(const Value& a, const Value& b) {
  if (a.type != b.type) return false;
  if (a.type == ValueType::Boolean) return a.scalar.boolean == b.scalar.boolean;
  if (a.type == ValueType::Int64) return a.scalar.integer == b.scalar.integer;
  if (a.type == ValueType::Float) return a.scalar.floating == b.scalar.floating;
  if (a.type == ValueType::Double) return a.scalar.number == b.scalar.number;
  return strcmp(a.text.c_str(), b.text.c_str()) == 0;
}


struct Message {
  MessageKind kind;
  DatastreamId datastreamId;
  Value value;
  char unresolvedKey[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1] = {};
  char commandId[37];
  char correlationId[37];
  char reason[49];
  uint32_t revision;
  uint64_t messageId;
  uint64_t timestamp;
  uint64_t monotonic;
  uint64_t expiresAtUtcMs;
  uint32_t retryAfterMs;
  Origin origin;
  uint8_t resultStatus;
  Message()
      : kind(MessageKind::StateUpdate),
        datastreamId(FLOVA_INVALID_DATASTREAM_ID), value(),
        revision(0),
        messageId(0),
        timestamp(0),
        monotonic(0),
        expiresAtUtcMs(0),
        retryAfterMs(0),
        origin(Origin::Unknown),
        resultStatus(0) {
    commandId[0] = correlationId[0] = reason[0] = 0;
  }
};

typedef bool (*DatastreamKeyReader)(void*, size_t, char*, size_t);

typedef void (*MessageReceiver)(void* context, const Message& message);


class Clock;
class Link {
 public:
  virtual ~Link() {}
  // Transport callbacks must queue bounded work and return. Device::run()
  // owns the point at which queued messages may invoke application hardware.
  virtual bool begin() = 0;
  virtual bool connected() const = 0;
  virtual bool applicationPaused() const { return false; }
  virtual bool acceptsText(const Text&, size_t, uint32_t) const { return true; }
  virtual bool send(const Message& message) = 0;
  virtual void poll() = 0;
  virtual void setReceiver(MessageReceiver receiver, void* context) = 0;
  virtual uint32_t messageNonce() const = 0;
  virtual void streamKeys(DatastreamKeyReader, void*) {}
  virtual void streamCapacity(uint16_t) {}
  virtual void attachClock(Clock*) {}
};

class Storage {
 public:
  virtual ~Storage() {}
  // The runtime owns service startup. Volatile or application-initialized
  // storage can keep the default; board storage overrides it.
  virtual bool begin() { return true; }
  virtual bool read(const char* key, void* output, size_t size) = 0;
  virtual size_t recordSize(const char*) { return 0; }
  virtual bool write(const char* key, const void* value, size_t size) = 0;
  virtual bool remove(const char* key) = 0;
  // Removes only records owned by the Flova runtime.
  virtual bool clear() { return false; }
  virtual StorageInfo capabilities() const { return StorageInfo(); }
  // Backend facts for explicit developer diagnostics, never feature opt-in.
  virtual StorageInfo info() const { return capabilities(); }
  // Explicit diagnostics may refresh expensive filesystem accounting. Normal
  // mutations must not traverse the filesystem just to update a usage counter.
  virtual void refreshCapacity() {}
};

class Clock {
 public:
  virtual ~Clock() {}
  virtual uint64_t milliseconds() const = 0;
  virtual bool utcValid() const { return false; }
  virtual uint64_t utcMilliseconds() const { return 0; }
  virtual void setUtc(uint64_t, uint64_t) {}
};
class Logger { public: virtual ~Logger() {} virtual void log(const char* message) = 0; };

struct Diagnostics {
  uint32_t droppedHistory, expiredHistory, rejectedDeliveries, queueOverflow,
      storageFailures, duplicateCommands, clockSyncFailures;
  Diagnostics()
      : droppedHistory(0), expiredHistory(0), rejectedDeliveries(0),
        queueOverflow(0), storageFailures(0), duplicateCommands(0),
        clockSyncFailures(0) {}
};

template <typename T> struct Snapshot {
  T value;
  bool hasValue;
  uint64_t updatedAt;
  Origin origin;
  Quality quality;
  bool dirty;
  uint32_t revision;
};

class Device;
template <typename T> class Datastream;
template <typename T> class Setting;
template <typename T> struct Codec;

class Device {
 public:
  typedef WriteResult (*FactoryResetHandler)(void* context,
                                             const char* commandId);
  Device(Link& link, Storage& storage, Clock& clock, Logger& logger)
      : link_(link), storage_(storage), clock_(clock), logger_(logger), count_(0),
        nextMessageId_(static_cast<uint64_t>(link.messageNonce()) << 32),
        factoryResetHandler_(nullptr), factoryResetContext_(nullptr), started_(false) {}

  bool begin() {
    if (started_) return false;
    if (!link_.messageNonce()) return false;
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
  }

  // Call from the board loop. Hardware handlers and queued remote commands
  // are applied only through this lifecycle boundary.
  void run() { runLoop(true); }

 private:
  void runLoop(bool publishOutbound) {
    link_.poll();
    if (!publishOutbound || !started_ || !link_.connected()) {
      if (wasOnline_) {
        for (auto& d : deliveries_) d = Delivery{};
        stateRetryAt_ = 0;
        for (size_t i = 0; i < count_; ++i) stateAt(i).dirty = false;
        wasOnline_ = false;
      }
      return;
    }
    wasOnline_ = true;
    if (link_.applicationPaused()) return;
    flushResults();
    syncTime();
    // One latest value per key. Live samples are never replayed after reconnect.
    const size_t start = publishCursor_;
    for (size_t n = 0; n < count_; ++n) {
      State& state = stateAt((start + n) % count_);
      if (state.dirty) publish(state);
    }
  }

 public:
  const Diagnostics& diagnostics() const { return diagnostics_; }
  StorageInfo storageInfo(bool refresh = false) {
    if (refresh) storage_.refreshCapacity();
    return storage_.info();
  }
  void clearBluetoothControls() {
    for (size_t i = 0; i < count_; ++i) stateAt(i).bluetooth = false;
  }
  void bluetoothControls(DatastreamId (&ids)[4]) const {
    size_t n = 0;
    for (size_t i = 0; i < count_ && n < 4; ++i)
      if (stateAt(i).bluetooth) ids[n++] = stateAt(i).id;
    while (n < 4) ids[n++] = FLOVA_INVALID_DATASTREAM_ID;
  }
  size_t datastreamCount() const { return count_; }
  uint16_t datastreamCapacity() const {
    return static_cast<uint16_t>(count_ > kMaxDatastreams ? count_ : kMaxDatastreams);
  }
  bool ready() const { return started_ && link_.connected(); }
  uint64_t originateMessageId() { return ++nextMessageId_; }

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
  friend class ::FlovaClient;
  friend class ::FlovaSettingsStore;
  friend class ::FlovaManagedRegistry;

  // Cast back to the exact registered function type before invocation.
  using WriteHandler = void (*)();
  struct Descriptor {
    char key[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1] = {};
  };

  struct ParameterState {
    ParameterState* next = nullptr;
    bool seen = false;
    Value staged;
    char key[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1] = {};
    Value value;
    ValueType valueType = ValueType::Text;
  };

  ParameterState* parameterFor(const char* key) {
    if (!key || !*key || strnlen(key, FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1) > FLOVA_MAX_DATASTREAM_KEY_LENGTH) return nullptr;
    for (auto* p = firstParameter_; p; p = p->next)
      if (!strcmp(p->key, key)) return p;
    return nullptr;
  }

  template <typename T> ParameterState* registerParameter(const char* key, const T& defaultValue) {
    if (started_ || !key || !*key || strnlen(key, FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1) > FLOVA_MAX_DATASTREAM_KEY_LENGTH) return nullptr;
    if (ParameterState* existing = parameterFor(key)) return existing->valueType == Codec<T>::encode(defaultValue).type ? existing : nullptr;
    Value encoded = Codec<T>::encode(defaultValue);
    if (!Codec<T>::valid(defaultValue) || !validValue(encoded)) return nullptr;
    ParameterState* parameter = nullptr;
#if FLOVA_PARAMETER_CAPACITY
    if (parameterCount_ < FLOVA_PARAMETER_CAPACITY) parameter = &parameters_[parameterCount_];
#endif
    if (!parameter && allocateParameter_) parameter = allocateParameter_();
    if (!parameter) return nullptr;
    memcpy(parameter->key, key, strlen(key) + 1);
    parameter->valueType = encoded.type;
    parameter->value = encoded;
    parameter->next = firstParameter_;
    firstParameter_ = parameter;
    ++parameterCount_;
    return parameter;
  }

  const Descriptor* descriptorFor(size_t slot) {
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
    Value payload;
    uint8_t keyLength = 0;
    uint64_t updatedAt = 0;
    uint32_t revision = 0;
    uint32_t lastCloudRevision = 0;
    WriteHandler writeHandler = nullptr;
    WriteResult (*dispatch)(WriteHandler, void*, const Value&) = nullptr;
    void* writeContext = nullptr;
    DatastreamId id = FLOVA_INVALID_DATASTREAM_ID;
    ValueType valueType : 3;
    bool bluetooth = false;
    Mode mode : 2;
    Origin origin : 3;
    Quality quality : 2;
    bool hasValue : 1;
    bool dirty : 1;
    State() : valueType(ValueType::Text), mode(Mode::State),
        origin(Origin::Unknown), quality(Quality::Stale), hasValue(false),
        dirty(false)
    {}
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
  static Value readValue(const State& state) { return state.payload; }
  static void storeValue(State& state, const Value& value) { state.payload = value; }

  // Keep results across reconnects, not reboots. Never evict a pending reply.
  struct Outcome {
    Message reply;
    uint64_t retryAt = 0;
    bool pending = false;
  };

  Outcome* pendingResult(uint64_t id) {
    for (auto& slot : outcomes_)
      if (slot.pending && slot.reply.messageId == id) return &slot;
    return nullptr;
  }

  State* state(const char* key, ValueType type) {
    if (!key || !*key || strlen(key) > FLOVA_MAX_DATASTREAM_KEY_LENGTH ||
        !strcmp(key, "__flova.factory_reset")) return nullptr;
    for (size_t i = 0; i < count_; ++i) {
      const Descriptor* descriptor = descriptorFor(i);
      if (!descriptor) return nullptr;
      if (strcmp(descriptor->key, key) == 0)
        return stateAt(i).valueType == type ? &stateAt(i) : nullptr;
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
    memcpy(descriptorAt(count_).key, key, strlen(key) + 1);
    State& out = stateAt(count_++);
    out.valueType = type;
    out.keyLength = strlen(key);
    // Sensor helpers may first resolve inside loop(), after begin().
    if (started_) out.id = static_cast<DatastreamId>(count_);
    return &out;
  }
  State* stateForId(DatastreamId id) {
    if (!flovaValidDatastreamId(id) || id > count_) return nullptr;
    State& entry = stateAt(id - 1);
    return entry.id == id ? &entry : nullptr;
  }

  static void receive(void* context, const Message& message) { static_cast<Device*>(context)->receive(message); }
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
      if (auto* slot = pendingResult(message.messageId)) slot->retryAt = until;
      else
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
    slot->reply.messageId = 0;  // Reserved while the application callback runs.
    Value::copy(slot->reply.commandId, message.commandId);
    if (message.datastreamId == FLOVA_FACTORY_RESET_DATASTREAM_ID) {
      if (message.expiresAtUtcMs &&
          (!clock_.utcValid() || clock_.utcMilliseconds() >= message.expiresAtUtcMs))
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
    if (!current) return acknowledge(*slot, message, WriteResult::reject("unknown_datastream"), 0);
    if (message.expiresAtUtcMs && (!clock_.utcValid() || clock_.utcMilliseconds() >= message.expiresAtUtcMs)) return acknowledge(*slot, message, WriteResult::reject(clock_.utcValid() ? "command_expired" : "utc_time_required"), current);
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

  // Release the comparison Value before receive() builds a reply.
#if defined(__GNUC__)
  __attribute__((noinline))
#endif
  WriteResult apply(State& state, const Value& value, Origin origin, bool publishState = true) {
    if (link_.applicationPaused()) return WriteResult::failure("maintenance");
    if (state.valueType != value.type) return WriteResult::reject("type_mismatch");
    if (!validValue(value)) return WriteResult::reject("invalid_value");
    if (value.type == ValueType::Text &&
        !link_.acceptsText(value.text, state.keyLength, state.revision + 1))
      return WriteResult::reject("invalid_text_payload");
    if ((state.mode == Mode::Sample || state.mode == Mode::Event)) return WriteResult::reject("not_writable");
    if (state.hasValue && readValue(state) == value && state.mode != Mode::Command) return WriteResult::noChange();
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
    if (link_.applicationPaused()) return WriteResult::failure("maintenance");
    if (state.valueType != value.type) return WriteResult::reject("type_mismatch");
    if (!validValue(value)) return WriteResult::reject("invalid_value");
    if (value.type == ValueType::Text &&
        !link_.acceptsText(value.text, state.keyLength, state.revision + 1))
      return WriteResult::reject("invalid_text_payload");
    if (!link_.connected()) return WriteResult::reject("offline");
    update(state, value, origin);
    return WriteResult::accept();
  }

  static WriteResult invoke(State& state, const Value& value) {
    if (!state.dispatch) return WriteResult::failure("write_handler_missing");
    return state.dispatch(state.writeHandler, state.writeContext, value);
  }

  void update(State& state, const Value& value, Origin origin, bool publishState = true) {
    storeValue(state, value); state.hasValue = true; state.origin = origin; state.quality = Quality::Good; state.revision++; state.updatedAt = clock_.milliseconds();
    const bool bound = flovaValidDatastreamId(state.id);
    state.dirty = publishState && bound && link_.connected();
    if (state.dirty) publish(state);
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
    if (!flovaValidDatastreamId(state.id) || clock_.milliseconds() < stateRetryAt_) return;
    const size_t slot = state.id - 1;
    Delivery* delivery = nullptr;
    for (auto& entry : deliveries_) {
      if (entry.messageId && entry.slot == slot) { delivery = &entry; break; }
    }
    const uint64_t now = clock_.milliseconds();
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
    if (!delivery->messageId || delivery->revision != state.revision) {
      delivery->messageId = originateMessageId();
      delivery->revision = state.revision;
      delivery->slot = static_cast<uint16_t>(slot);
    }
    Message message; message.kind = MessageKind::StateUpdate;
    message.messageId = delivery->messageId; message.datastreamId = state.id;
    message.value = readValue(state); message.revision = delivery->revision;
    message.origin = state.origin;
    message.timestamp = clock_.utcValid() ? clock_.utcMilliseconds() : 0;
    message.monotonic = now;
    if (link_.send(message)) {
      delivery->sentAt = now;
      if (state.mode == Mode::Sample || state.mode == Mode::Event) state.dirty = false;
      publishCursor_ = (slot + 1) % count_;
    } else {
      *delivery = Delivery{};
    }
  }

  bool finishDelivery(uint64_t messageId, bool rejected) {
    bool found = false;
    for (auto& delivery : deliveries_) {
      if (!delivery.messageId || delivery.messageId != messageId) continue;
      State& state = stateAt(delivery.slot);
      if (state.revision == delivery.revision) state.dirty = false;
      if (rejected) ++diagnostics_.rejectedDeliveries;
      delivery = Delivery{};
      found = true;
    }
    return found;
  }

  void acknowledge(Outcome& slot, const Message& request, const WriteResult& result, const State* state) {
    slot.reply = Message();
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
    reply.revision = request.revision;
    reply.resultStatus = accepted ? 0 : result.status == WriteStatus::Rejected ? 4 : 3;
    if (result.status == WriteStatus::NoChange) reply.resultStatus = 2;
    if (!request.datastreamId) Value::copy(reply.unresolvedKey, request.unresolvedKey);
    else if (state && state->hasValue) reply.value = readValue(*state);
  }

  void sendResult(Outcome& slot, uint64_t now) {
    // Allow five seconds for an ACK only after the transport accepts the
    // result. A busy link has nothing to acknowledge. Retry the same ID.
    slot.retryAt = now + 5000;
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
    if (clock_.utcValid() && now - lastTimeRequest_ < 21600000ULL) return;
    Message request;
    request.kind = MessageKind::TimeRequest;
    request.messageId = originateMessageId();
    request.monotonic = now;
    snprintf(request.commandId, sizeof(request.commandId), "time-%lu",
             static_cast<unsigned long>(++timeSequence_));
    if (link_.send(request)) {
      lastTimeRequest_ = now;
      Value::copy(pendingTimeId_, request.commandId);
    }
  }
  void acceptTime(const Message& response) {
    if (!pendingTimeId_[0] || !response.timestamp || strcmp(response.commandId, pendingTimeId_)) return;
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
      slot->retryAt = 0;
      if (rejected) ++diagnostics_.rejectedDeliveries;
      return;
    }
    if (finishDelivery(messageId, rejected)) return;
  }

  Link& link_; Storage& storage_; Clock& clock_; Logger& logger_; State states_[kMaxDatastreams]; size_t count_;
#if FLOVA_PARAMETER_CAPACITY
  ParameterState parameters_[FLOVA_PARAMETER_CAPACITY];
#endif
  ParameterState* firstParameter_ = nullptr;
  ParameterState* (*allocateParameter_)() = nullptr;
  size_t parameterCount_ = 0;
  Descriptor descriptors_[kMaxDatastreams]{};
  Delivery deliveries_[4];
  size_t publishCursor_ = 0;
  Outcome outcomes_[FLOVA_COMMAND_DEDUP_CAPACITY];
  uint64_t lastTimeRequest_ = 0;
  uint32_t timeSequence_ = 0;
  char pendingTimeId_[sizeof("time-4294967295")] = {};
  uint64_t nextMessageId_;
  Diagnostics diagnostics_;
  FactoryResetHandler factoryResetHandler_; void* factoryResetContext_;
  bool started_;
  bool wasOnline_ = false;
  uint64_t stateRetryAt_ = 0;
  bool linkAttached_ = false;
};

template <> struct Codec<bool> { static bool valid(bool) { return true; } static Value encode(bool v) { return Value::from(v); } static bool decode(const Value& v) { return v.scalar.boolean; } };
template <> struct Codec<int> { static bool valid(int) { return true; } static Value encode(int v) { return Value::from(int64_t(v)); } static int decode(const Value& v) { return static_cast<int>(v.scalar.integer); } };
template <> struct Codec<int64_t> { static bool valid(int64_t) { return true; } static Value encode(int64_t v) { return Value::from(v); } static int64_t decode(const Value& v) { return v.scalar.integer; } };
template <> struct Codec<float> { static bool valid(float) { return true; } static Value encode(float v) { return Value::from(v); } static float decode(const Value& v) { return v.scalar.floating; } };
template <> struct Codec<double> { static bool valid(double) { return true; } static Value encode(double v) { return Value::from(v); } static double decode(const Value& v) { return v.scalar.number; } };
template <> struct Codec<Text> { static bool valid(const Text& v) { return v.valid(); } static Value encode(const Text& v) { return Value::from(v); } static Text decode(const Value& v) { return Text(v.text); } };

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
    return current && current->hasValue ? Codec<T>::decode(device_->readValue(*current)) : T();
  }
  Snapshot<T> snapshot() const {
    const Device::State* current = state();
    if (!current) return {T(), false, 0, Origin::Unknown, Quality::Stale, false, 0};
    const T value = current->hasValue ? Codec<T>::decode(device_->readValue(*current)) : T();
    return {value, current->hasValue, current->updatedAt, current->origin,
            current->quality, current->dirty, current->revision};
  }
  WriteResult write(const T& value) {
    if (!Codec<T>::valid(value)) return WriteResult::reject("invalid_text");
    Device::State* current = state();
    if (!current) return WriteResult::failure("registration_full");
    return device_->apply(*current, Codec<T>::encode(value), Origin::LocalLogic);
  }
  WriteResult report(const T& value, Origin origin = Origin::SensorRead) {
    if (!Codec<T>::valid(value)) return WriteResult::reject("invalid_text");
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
  Setting(Device& device, Device::ParameterState* parameter) : device_(device), parameter_(parameter) {}
  bool valid() const { return parameter_ != nullptr; }
  bool hasValue() const { return valid(); }
  T value() const { return hasValue() ? Codec<T>::decode(parameter_->value) : T(); }
 private:
  Device& device_;
  Device::ParameterState* parameter_;
};

template <> inline Datastream<bool> Device::datastream<bool>(const char* key) { return Datastream<bool>(*this, state(key, ValueType::Boolean)); }
template <> inline Datastream<int> Device::datastream<int>(const char* key) { return Datastream<int>(*this, state(key, ValueType::Int64)); }
template <> inline Datastream<int64_t> Device::datastream<int64_t>(const char* key) { return Datastream<int64_t>(*this, state(key, ValueType::Int64)); }
template <> inline Datastream<float> Device::datastream<float>(const char* key) { return Datastream<float>(*this, state(key, ValueType::Float)); }
template <> inline Datastream<double> Device::datastream<double>(const char* key) { return Datastream<double>(*this, state(key, ValueType::Double)); }
template <> inline Datastream<Text> Device::datastream<Text>(const char* key) { return Datastream<Text>(*this, state(key, ValueType::Text)); }

template <typename T> inline Setting<T> Device::setting(const char* key, const T& defaultValue) {
  return Setting<T>(*this, registerParameter(key, defaultValue));
}

}  // namespace flova
