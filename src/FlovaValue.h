#pragma once

#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "FlovaText.h"

namespace flova {
namespace detail {

inline size_t boundedLength(const char* value, size_t limit) {
  if (!value) return 0;
  size_t length = 0;
  while (length < limit && value[length] != '\0') ++length;
  return length;
}

inline bool validUtf8(const char* data, size_t length) {
  size_t i = 0;
  while (i < length) {
    const uint8_t c = static_cast<uint8_t>(data[i]);
    if (c < 0x80) { ++i; continue; }
    if (c >= 0xC2 && c <= 0xDF && i + 1 < length &&
        (static_cast<uint8_t>(data[i + 1]) & 0xC0) == 0x80) { i += 2; continue; }
    if (c >= 0xE0 && c <= 0xEF && i + 2 < length) {
      const uint8_t c1 = static_cast<uint8_t>(data[i + 1]);
      const uint8_t c2 = static_cast<uint8_t>(data[i + 2]);
      if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 &&
          !(c == 0xE0 && c1 < 0xA0) && !(c == 0xED && c1 >= 0xA0)) { i += 3; continue; }
    }
    if (c >= 0xF0 && c <= 0xF4 && i + 3 < length) {
      const uint8_t c1 = static_cast<uint8_t>(data[i + 1]);
      const uint8_t c2 = static_cast<uint8_t>(data[i + 2]);
      const uint8_t c3 = static_cast<uint8_t>(data[i + 3]);
      if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80 &&
          !(c == 0xF0 && c1 < 0x90) && !(c == 0xF4 && c1 >= 0x90)) { i += 4; continue; }
    }
    return false;
  }
  return true;
}

}  // namespace detail

enum class ConnectionState : uint8_t {
  Starting, Provisioning, ConnectingNetwork, SynchronizingTime,
  ConnectingCloud, Online, Retrying, Updating, Failed
};
enum class ValueType : uint8_t { Boolean, Int64, Float, Double, Text };
enum class Mode : uint8_t { State, Sample, Command, Event };
enum class Origin : uint8_t {
  Unknown, LocalLogic, SensorRead, PhysicalInput, UserCommand,
  CloudAutomation, DeviceRestore, Internal
};
enum class Quality : uint8_t { Good, Stale, Invalid, HardwareError };
enum class WriteStatus : uint8_t { Accepted, Rejected, NoChange, Failed };

struct WriteResult {
  WriteStatus status;
  const char* reason;
  const char* message;
  static WriteResult accept() { return {WriteStatus::Accepted, "", ""}; }
  static WriteResult reject(const char* reason, const char* message = "") {
    return {WriteStatus::Rejected, reason, message};
  }
  static WriteResult noChange() { return {WriteStatus::NoChange, "", ""}; }
  static WriteResult failure(const char* reason, const char* message = "") {
    return {WriteStatus::Failed, reason, message};
  }
  bool accepted() const {
    return status == WriteStatus::Accepted || status == WriteStatus::NoChange;
  }
};

inline WriteResult accept() { return WriteResult::accept(); }
inline WriteResult unchanged() { return WriteResult::noChange(); }
inline WriteResult reject(const char* reason, const char* message = "") {
  return WriteResult::reject(reason, message);
}

struct Value {
  union { bool boolean; int64_t integer; float floating; double number; } scalar;
  Text text;
  ValueType type;
  Value() : scalar{}, text(), type(ValueType::Text) {}
  static Value from(bool v) { Value out; out.type = ValueType::Boolean; out.scalar.boolean = v; return out; }
  static Value from(int64_t v) { Value out; out.type = ValueType::Int64; out.scalar.integer = v; return out; }
  static Value from(float v) { Value out; out.type = ValueType::Float; out.scalar.floating = v; return out; }
  static Value from(double v) { Value out; out.type = ValueType::Double; out.scalar.number = v; return out; }
  static Value from(const char* v) { return from(Text(v)); }
  static Value from(const Text& v) { Value out; out.text = v; return out; }
  template <size_t N>
  static void copy(char (&target)[N], const char* source) {
    if (!source) source = "";
    const size_t length = detail::boundedLength(source, N - 1);
    if (length) memcpy(target, source, length);
    target[length] = 0;
  }
};

inline bool validValue(const Value& value) {
  switch (value.type) {
    case ValueType::Boolean:
    case ValueType::Int64:
      return true;
    case ValueType::Float:
      return isfinite(value.scalar.floating);
    case ValueType::Double:
      return isfinite(value.scalar.number);
    case ValueType::Text:
      return value.text.valid();
  }
  return false;
}

inline bool operator==(const Value& a, const Value& b) {
  if (a.type != b.type) return false;
  switch (a.type) {
    case ValueType::Boolean: return a.scalar.boolean == b.scalar.boolean;
    case ValueType::Int64: return a.scalar.integer == b.scalar.integer;
    case ValueType::Float: return a.scalar.floating == b.scalar.floating;
    case ValueType::Double: return a.scalar.number == b.scalar.number;
    case ValueType::Text:
      return a.text.valid() && b.text.valid() && a.text.size() == b.text.size() &&
             (!a.text.size() || memcmp(a.text.c_str(), b.text.c_str(), a.text.size()) == 0);
  }
  return false;
}

struct Diagnostics {
  uint32_t rejectedDeliveries, queueOverflow,
      storageFailures, duplicateCommands, clockSyncFailures;
  Diagnostics()
      : rejectedDeliveries(0),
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

template <typename T> struct Codec;

template <> struct Codec<bool> {
  static constexpr ValueType valueType = ValueType::Boolean;
  static constexpr bool isNarrowInt = false;
  static bool valid(bool) { return true; }
  static bool inRange(const Value&) { return true; }
  static Value encode(bool v) { return Value::from(v); }
  static bool decode(const Value& v) { return v.scalar.boolean; }
};
template <> struct Codec<int> {
  static constexpr ValueType valueType = ValueType::Int64;
  static constexpr bool isNarrowInt = true;
  static bool valid(int) { return true; }
  static bool inRange(const Value& v) {
    return v.scalar.integer >= INT_MIN && v.scalar.integer <= INT_MAX;
  }
  static Value encode(int v) { return Value::from(int64_t(v)); }
  static int decode(const Value& v) { return static_cast<int>(v.scalar.integer); }
};
template <> struct Codec<int64_t> {
  static constexpr ValueType valueType = ValueType::Int64;
  static constexpr bool isNarrowInt = false;
  static bool valid(int64_t) { return true; }
  static bool inRange(const Value&) { return true; }
  static Value encode(int64_t v) { return Value::from(v); }
  static int64_t decode(const Value& v) { return v.scalar.integer; }
};
template <> struct Codec<float> {
  static constexpr ValueType valueType = ValueType::Float;
  static constexpr bool isNarrowInt = false;
  static bool valid(float) { return true; }
  static bool inRange(const Value&) { return true; }
  static Value encode(float v) { return Value::from(v); }
  static float decode(const Value& v) { return v.scalar.floating; }
};
template <> struct Codec<double> {
  static constexpr ValueType valueType = ValueType::Double;
  static constexpr bool isNarrowInt = false;
  static bool valid(double) { return true; }
  static bool inRange(const Value&) { return true; }
  static Value encode(double v) { return Value::from(v); }
  static double decode(const Value& v) { return v.scalar.number; }
};
template <> struct Codec<Text> {
  static constexpr ValueType valueType = ValueType::Text;
  static constexpr bool isNarrowInt = false;
  static bool valid(const Text& v) { return v.valid(); }
  static bool inRange(const Value&) { return true; }
  static Value encode(const Text& v) { return Value::from(v); }
  static Text decode(const Value& v) { return Text(v.text); }
};

}  // namespace flova
