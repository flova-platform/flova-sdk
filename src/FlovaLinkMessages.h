#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "FlovaBuildConfig.h"
#include "FlovaDatastreamId.h"

// Internal Link records. Board ports implement flova::Link in FlovaDevice.h.
static const size_t FLOVA_LINK_CODE_BYTES = 49;
static const size_t FLOVA_LINK_OTA_URL_BYTES = 257;
static const size_t FLOVA_LINK_OTA_SHA256_BYTES = 65;
static const size_t FLOVA_LINK_OTA_VERSION_BYTES = 33;
static const size_t FLOVA_LINK_OTA_TARGET_BYTES = 33;
// The count and byte limits are independent. Long keys and values can fill
// the 500-byte payload before the fourth reading.
static const uint8_t FLOVA_LINK_MAX_STATE_READINGS = 4;

struct FlovaLinkLifecycleReport {
  uint64_t messageId;
  uint64_t bootId;
  uint64_t uptimeMs;
  uint32_t sequence;
  uint32_t detail;
  uint32_t generation;
  uint32_t dropped;
  uint8_t code;
};

struct FlovaLinkLogEvent {
  uint64_t messageId;
  uint64_t bootId;
  uint32_t sequence;
  char code[33];
  char message[97];
};

enum class FlovaLinkMessageType : uint8_t {
  State,
  Command,
  CommandResult,
  Acknowledgement,
  Rejection,
  Heartbeat,
  BootstrapCommitted,
  OtaOffer,
  OtaReport,
  TimeRequest,
  TimeResponse,
  FlowControl
};

enum class FlovaLinkResultStatus : uint8_t { Ok = 0, Accepted = 1, Duplicate = 2, Error = 3, Rejected = 4 };
enum class FlovaOtaStrategy : uint8_t { None = 0, Ab = 1, AbRecovery = 2 };
enum class FlovaOtaBootState : uint8_t { Stable = 0, Candidate = 1, RolledBack = 2 };
// Stable binary scalar discriminator. The transport encodes this as the first
// item of a fixed array; text is the only variable-size alternative and is
// borrowed from the frame or owning value until synchronous dispatch ends.
enum class FlovaLinkValueKind : uint8_t { Bool = 0, Int64 = 1, Float32 = 2, Float64 = 3, Text = 4 };

struct FlovaLinkId {
  uint8_t bytes[16];
  bool present;
};

struct FlovaLinkValue {
  FlovaLinkValueKind kind;
  union {
    bool boolean;
    int64_t integer;
    float float32;
    double float64;
    struct { const char* bytes; size_t length; } text;
  } data;
};

struct FlovaLinkStateReading {
  DatastreamId datastreamId;
  FlovaLinkValue value;
  uint32_t revision;
};

struct FlovaLinkStateBatch {
  uint64_t messageId;
  uint8_t count;
  FlovaLinkStateReading readings[FLOVA_LINK_MAX_STATE_READINGS];
};

struct FlovaLinkCommand {
  FlovaLinkId commandId;
  FlovaLinkId correlationId;
  uint32_t desiredVersion;
  DatastreamId datastreamId;
  bool isUserCommand;
  // Zero means no expiry protection. A non-zero deadline requires a valid UTC
  // clock and is rejected before the application write handler is called.
  uint64_t expiresAtUtcMs;
  union {
    FlovaLinkValue value;
    char unresolvedKey[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1];
  };
};

struct FlovaLinkCommandResult {
  uint64_t messageId;
  FlovaLinkId commandId;
  FlovaLinkId correlationId;
  uint32_t desiredVersion;
  DatastreamId datastreamId;
  FlovaLinkResultStatus status;
  bool duplicate;
  union {
    FlovaLinkValue value;
    char unresolvedKey[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1];
  };
  char errorCode[FLOVA_LINK_CODE_BYTES];
};

struct FlovaLinkAcknowledgement {
  uint64_t acknowledgedMessageId;
  uint32_t retryAfterMs;
  char reasonCode[FLOVA_LINK_CODE_BYTES];
};

struct FlovaLinkBootstrapCommitted {
  FlovaLinkId deviceId;
  uint32_t generation;
  uint64_t serverUtcMs;
};

struct FlovaLinkOtaOffer {
  uint64_t messageId;
  FlovaLinkId installId;
  FlovaLinkId releaseId;
  char version[FLOVA_LINK_OTA_VERSION_BYTES];
  char firmwareTarget[FLOVA_LINK_OTA_TARGET_BYTES];
  char url[FLOVA_LINK_OTA_URL_BYTES];
  char sha256[FLOVA_LINK_OTA_SHA256_BYTES];
  uint32_t sizeBytes;
};

struct FlovaOtaPendingRecord {
  uint32_t magic;
  FlovaLinkId installId;
  FlovaLinkId releaseId;
  char version[FLOVA_LINK_OTA_VERSION_BYTES];
};

struct FlovaLinkOtaReport {
  uint64_t messageId;
  FlovaLinkId installId;
  FlovaLinkResultStatus status;
  char errorCode[FLOVA_LINK_CODE_BYTES];
};

struct FlovaLinkHeartbeat {
  uint64_t messageId;
  uint32_t configurationGeneration;
  uint32_t uptimeMs;
  uint32_t capabilityMask;
  uint16_t protocolVersion;
  uint16_t datastreamSlots;
  bool otaCapable;
  char firmwareVersion[FLOVA_LINK_OTA_VERSION_BYTES];
  char firmwareTarget[FLOVA_LINK_OTA_TARGET_BYTES];
  FlovaLinkId runningReleaseId;
  FlovaLinkId lastInstallId;
  uint32_t otaMaxImageBytes;
  FlovaOtaStrategy otaStrategy;
  bool otaRollbackCapable;
  char otaBootLayoutVersion[FLOVA_LINK_OTA_TARGET_BYTES];
  FlovaOtaBootState otaBootState;
  char otaRollbackReason[FLOVA_LINK_CODE_BYTES];
};

struct FlovaLinkTimeRequest {
  uint64_t messageId;
  uint32_t monotonicMs;
};

struct FlovaLinkTimeResponse {
  uint64_t requestId;
  uint64_t serverUtcMs;
};

struct FlovaLinkInboundMessage {
  FlovaLinkMessageType type;
  uint64_t messageId;
  union {
    FlovaLinkCommand command;
    FlovaLinkAcknowledgement acknowledgement;
    FlovaLinkBootstrapCommitted bootstrapCommitted;
    FlovaLinkOtaOffer otaOffer;
    FlovaLinkTimeResponse timeResponse;
  } body;
};

typedef void (*FlovaMessageCallback)(const FlovaLinkInboundMessage& message);
typedef void (*FlovaMessageCallbackWithContext)(void* context, const FlovaLinkInboundMessage& message);
