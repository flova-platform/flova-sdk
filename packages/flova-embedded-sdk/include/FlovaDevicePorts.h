#pragma once

#include <stddef.h>
#include <stdint.h>
#include "FlovaBuildConfig.h"
#include "FlovaDatastreamId.h"
#include "FlovaStorageTypes.h"
#include "FlovaValue.h"

namespace flova {

enum class MessageKind : uint8_t {
  StateUpdate,
  WriteRequest,
  Acknowledgement,
  Error,
  FlowControl,
  Rejection,
  TimeRequest,
  TimeResponse,
};

struct Message {
  uint64_t messageId;
  uint64_t timestamp;
  uint64_t monotonic;
  uint64_t expiresAtUtcMs;
  Value value;
  uint32_t revision;
  uint32_t retryAfterMs;
  DatastreamId datastreamId;
  MessageKind kind;
  Origin origin;
  uint8_t resultStatus;
  char unresolvedKey[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1];
  char commandId[37];
  char correlationId[37];
  char reason[49];
  Message() { reset(); }
  void reset() {
    messageId = 0;
    timestamp = 0;
    monotonic = 0;
    expiresAtUtcMs = 0;
    value = Value();
    revision = 0;
    retryAfterMs = 0;
    datastreamId = FLOVA_INVALID_DATASTREAM_ID;
    kind = MessageKind::StateUpdate;
    origin = Origin::Unknown;
    resultStatus = 0;
    unresolvedKey[0] = 0;
    commandId[0] = 0;
    correlationId[0] = 0;
    reason[0] = 0;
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
  // After a failed read, distinguish missing optional records from I/O errors.
  // Legacy stores use their size convention. Board stores check presence directly.
  virtual bool recordAbsent(const char* key) { return recordSize(key) == 0; }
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

class Logger {
 public:
  virtual ~Logger() {}
  virtual void log(const char* message) = 0;
};

}  // namespace flova
