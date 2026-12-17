#pragma once

#include <stddef.h>
#include <stdint.h>

namespace flova {
namespace link {

// The stream adapter passes one complete Link frame at a time.
// The header is transport metadata only; payload bytes are schema-specific binary.
static const size_t kHeaderBytes = 6;
static const size_t kLongHeaderBytes = 12;
inline size_t headerBytes(uint64_t id) { return id <= UINT16_MAX ? kHeaderBytes : kLongHeaderBytes; }
static const size_t kMaximumFrameBytes = 512;
static const size_t kMaximumPayloadBytes = kMaximumFrameBytes - kLongHeaderBytes;
static const uint8_t kWireVersion = 3;

inline bool isKnownMessageType(uint8_t messageType) {
  switch (messageType) {
    case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06:
    case 0x07: case 0x08: case 0x10: case 0x11: case 0x12:
    case 0x14: case 0x17: case 0x19: case 0x1a: case 0x20:
    case 0x21: case 0x23: case 0x25: case 0x26: case 0x27: case 0x30:
    case 0x31: case 0x32: case 0x33: case 0x34: case 0x7f:
      return true;
    default:
      return false;
  }
}

struct FrameView {
  uint8_t messageType;
  uint64_t messageId;
  const uint8_t* payload;
  uint16_t payloadLength;
};

enum class FrameResult : uint8_t { Complete, Invalid };

inline bool encodeFrameHeader(uint8_t* frame, size_t frameCapacity,
                              uint8_t messageType,
                              uint64_t messageId, size_t payloadLength) {
  if (!frame || !isKnownMessageType(messageType) ||
      payloadLength > kMaximumPayloadBytes ||
      frameCapacity < headerBytes(messageId) + payloadLength)
    return false;

  frame[0] = messageType;
  frame[1] = kWireVersion | (messageId > UINT16_MAX ? 0x80 : 0);
  frame[2] = static_cast<uint8_t>(payloadLength >> 8);
  frame[3] = static_cast<uint8_t>(payloadLength);
  for (size_t i = headerBytes(messageId); i > 4; --i) {
    frame[i - 1] = static_cast<uint8_t>(messageId);
    messageId >>= 8;
  }
  return true;
}

inline FrameResult decodeFrame(const uint8_t* message,
                                                 size_t messageLength,
                                                 FrameView& frame) {
  if (!message || messageLength < kHeaderBytes ||
      messageLength > kMaximumFrameBytes)
    return FrameResult::Invalid;
  if (!isKnownMessageType(message[0]) || (message[1] & 0x7f) != kWireVersion)
    return FrameResult::Invalid;

  const size_t header = message[1] & 0x80 ? kLongHeaderBytes : kHeaderBytes;
  const size_t payloadLength =
      (static_cast<size_t>(message[2]) << 8) | message[3];
  if (payloadLength > kMaximumPayloadBytes ||
      messageLength != header + payloadLength)
    return FrameResult::Invalid;

  uint64_t messageId = 0;
  for (size_t i = 4; i < header; ++i) messageId = (messageId << 8) | message[i];
  if (header != headerBytes(messageId)) return FrameResult::Invalid;

  frame.messageType = message[0];
  frame.messageId = messageId;
  frame.payload = message + header;
  frame.payloadLength = static_cast<uint16_t>(payloadLength);
  return FrameResult::Complete;
}

}  // namespace link
}  // namespace flova
