#pragma once

#include <FlovaFlashLog.h>

#include <Arduino.h>
#include <FlovaPhaseStorage.h>

#include <FlovaLinkPayload.h>
#include <FlovaLinkCodec.h>
#include <FlovaArduinoPlatform.h>
#include <FlovaConfiguration.h>
#include <FlovaEntropy.h>
#include <FlovaLinkMessages.h>
#include <FlovaLinkParsing.h>
#include <FlovaClientLink.h>

// Queue incoming frames until loop() can dispatch them on the application thread.
class ArduinoDeviceLink final {
  enum class SendFailure : uint8_t {
    None,
    WriteBusy,
    InvalidPayload,
    FrameHeader,
    TransportSubmit,
    TransportWrite,
  };

 public:
  static const size_t kFrameBytes = flova::link::kMaximumFrameBytes;
  static const size_t kPayloadBytes = flova::link::kMaximumPayloadBytes;
  static const size_t kTransmitWorkspaceBytes =
      kFrameBytes;
  // Authentication and settings can arrive in the same network turn.
  // Two slots cover that burst without taking another transport-sized buffer.
  static const uint8_t kPendingFrameSlots = 2;
  static const size_t kUrlBytes = 193;

  static_assert(kFrameBytes == 512, "Flova Link v3 frame budget changed");

  ArduinoDeviceLink(FlovaArduinoPlatform& platform, FlovaEntropySource&)
      : platform_(platform) {}
  ~ArduinoDeviceLink() { disconnect(false); }
  void beginDrain() {
    drainFailed_ = false;
    draining_ = true;
    drainStartedAt_ = millis();
  }
  bool drainComplete() const { return !draining_ && platform_.linkClosed(); }
  bool drainFailed() const { return drainFailed_; }

  bool configure(const char* url) {
    host_[0] = 0;
    return url && strnlen(url, kUrlBytes) < kUrlBytes && parseUrl(url);
  }

  FlovaClientLink::SettingsHandler settingsHandler = nullptr;
  void* settingsContext = nullptr;

  void streamKeys(flova::DatastreamKeyReader reader, void* context) {
    keyReader_ = reader;
    keyContext_ = context;
  }

  bool begin() {
    return host_[0] != 0;
  }

  bool connected() {
    return active_ && platform_.connected() &&
           (bootstrap_ || (authenticated_));
  }

  bool tlsOpening() const { return connecting_ && transportOpening_; }

  bool connectionInProgress() const {
    return connecting_ || (active_ && (!authenticated_));
  }

  const uint8_t* deviceUuid() const { return identityValid_ ? deviceId_ : nullptr; }

  bool setIdentity(const char* deviceId, const char* secret) {
    identityValid_ = flova::detail::parseUuid(deviceId, deviceId_) &&
                     flova::detail::decodeBase64UrlSecret(secret, secret_);
    return identityValid_;
  }
  bool connect(const char* deviceId, const char* secret) {
    return setIdentity(deviceId, secret) && connect();
  }
  bool connect() {
    if (!identityValid_ || !begin()) return false;
    disconnect();
    connectionAttemptFailed_ = false;
    resourceUnavailable_ = false;
    if (!openConnection(false)) return false;
    return true;
  }

  bool connectBootstrap(const char* token, const char* hardwareId,
                        const char* firmwareTarget, const char* secret) {
    bootstrapErrorPending_ = false;
    connectionError_[0] = 0;
    disconnect();
    if (!bootstrapCredentials_.create()) {
      resourceUnavailable_ = true;
      setBootstrapError("bootstrap_memory_unavailable");
      return false;
    }
    BootstrapCredentials& creds = *bootstrapCredentials_;
    if (!flova::detail::copyProvisionToken(token, creds.token, creds.tokenLength) ||
        !flova::detail::decodeBase64UrlSecret(secret, creds.secret) ||
        !copyBounded(hardwareId, creds.hardwareId, sizeof(creds.hardwareId)) ||
        !copyBounded(firmwareTarget, creds.firmwareTarget, sizeof(creds.firmwareTarget)) ||
        !begin()) {
      bootstrapCredentials_.reset();
      return false;
    }
    connectionAttemptFailed_ = false;
    resourceUnavailable_ = false;
    if (!openConnection(true)) {
      bootstrapCredentials_.reset();
      return false;
    }
    return true;
  }

  bool resourceRecoveryRequired() const { return resourceUnavailable_; }
  const char* connectionError() const { return connectionError_; }
  bool takeConnectionAttemptFailure() {
    const bool failed = connectionAttemptFailed_;
    connectionAttemptFailed_ = false;
    return failed;
  }



  using Writer = flova::link::Writer;
  using Reader = flova::link::Reader;

  bool publishState(const FlovaLinkStateBatch& message, bool* tooLarge = nullptr) {
    if (!connected() || !message.count || message.count > FLOVA_LINK_MAX_STATE_READINGS) return false;
    SendFailure failure;
    const bool sent = sendEncoded(0x11, message.messageId, [&](Writer& w) {
      if (!w.number(1) || !w.number(message.count)) return false;
      for (uint8_t i = 0; i < message.count; ++i) {
        const auto& r = message.readings[i];
        if (!w.number(4) || !streamKey(w, r.datastreamId) || !w.scalar(r.value) ||
            !w.number(r.revision)) return false;
      }
      return true;
    }, &failure);
    if (tooLarge) *tooLarge = failure == SendFailure::InvalidPayload;
    return sent;
  }

  bool publishCommandResult(const FlovaLinkCommandResult& m) {
    if (!connected() || !m.commandId.present) return false;
    SendFailure failure;
    const bool sent = sendEncoded(0x12, m.messageId, [&](Writer& w) {
      const uint8_t status = m.duplicate ? 2 : static_cast<uint8_t>(m.status);
      if (!w.number(7) || !w.id(m.commandId) ||
          !(m.datastreamId ? streamKey(w, m.datastreamId) : status >= 3 && w.text(m.unresolvedKey, 48)) ||
          !w.number(status)) return false;
      if (status < 3) {
        if (!w.scalar(m.value)) return false;
      } else {
        const size_t codeLen = flova::detail::boundedLength(m.errorCode, 48);
        if (codeLen && flova::detail::validUtf8(m.errorCode, codeLen)) {
          if (!w.text(m.errorCode, 48) || !w.text(m.errorCode)) return false;
        } else if (status == 4) {
          if (!w.text("rejected", 48) || !w.text("rejected")) return false;
        } else {
          if (!w.text("failed", 48) || !w.text("failed")) return false;
        }
      }
      return w.number(m.desiredVersion) && w.id(m.correlationId);
    }, &failure);
    // A stale command may need to echo a newer local value. It can fit a
    // state frame but exceed the result envelope with its two UUIDs.
    if (failure != SendFailure::InvalidPayload || !m.duplicate || !m.datastreamId ||
        m.value.kind != FlovaLinkValueKind::Text) return sent;
    return sendEncoded(0x12, m.messageId, [&](Writer& w) {
      return w.number(7) && w.id(m.commandId) && streamKey(w, m.datastreamId) &&
             w.number(4) && w.text("result_too_large") && w.text("result_too_large") &&
             w.number(m.desiredVersion) && w.id(m.correlationId);
    });
  }

  bool lifecycleLogsSupported() const { return true; }

  bool publishLifecycle(const FlovaLinkLifecycleReport& m) {
    return connected() && !bootstrap_ && m.code <= 10 && sendEncoded(0x19, m.messageId, [&](Writer& w) {
      return w.number(7) && w.number(m.bootId) && w.number(m.sequence) && w.number(m.uptimeMs) &&
             w.number(m.code) && w.number(m.detail) && w.number(m.generation) && w.number(m.dropped);
    });
  }

  bool publishLogEvent(const FlovaLinkLogEvent& m) {
    return connected() && !bootstrap_ && sendEncoded(0x1a, m.messageId, [&](Writer& w) {
      return w.number(4) && w.number(m.bootId) && w.number(m.sequence) &&
             w.text(m.code, 32) && w.text(m.message, 96, true);
    });
  }

  bool publishHeartbeat(const FlovaLinkHeartbeat& m) {
    return connected() && sendEncoded(0x10, m.messageId, [&](Writer& w) {
      return w.number(9) && w.number(m.configurationGeneration) && w.number(m.uptimeMs) &&
             w.number(m.otaCapable) && w.text(m.firmwareVersion, 32) && w.text(m.firmwareTarget, 32) &&
             w.id(m.runningReleaseId) && w.id(m.lastInstallId) && w.number(m.otaRollbackReason[0] ? 6 : 5) &&
             w.number(0) && w.number(m.otaMaxImageBytes) &&
             w.number(1) && w.number(static_cast<uint8_t>(m.otaStrategy)) &&
             w.number(2) && w.text(m.otaBootLayoutVersion, 32) &&
             w.number(3) && w.number(m.otaRollbackCapable) &&
             w.number(4) && w.number(static_cast<uint8_t>(m.otaBootState)) &&
             (!m.otaRollbackReason[0] || (w.number(5) && w.text(m.otaRollbackReason, 48))) &&
             capabilities(w);
    });
  }

  bool publishOtaReport(const FlovaLinkOtaReport& m) {
    return connected() && m.installId.present && sendEncoded(0x14, m.messageId, [&](Writer& w) {
      return w.number(4) && w.id(m.installId) && w.number(static_cast<uint8_t>(m.status)) &&
             w.text(m.errorCode, 48) && w.number(0);
    });
  }

  bool publishTimeRequest(const FlovaLinkTimeRequest& m) {
    return connected() && sendEncoded(0x17, m.messageId, [&](Writer& w) {
      return w.number(2) && w.number(m.messageId) && w.number(m.monotonicMs);
    });
  }

  void setCallback(FlovaMessageCallback callback) { callback_ = callback; }
  void setCallbackContext(FlovaMessageCallbackWithContext callback, void* context) {
    callbackWithContext_ = callback;
    callbackContext_ = context;
  }
  void loop() {
    if (draining_) {
      const bool ok = platform_.serviceLinkWrite();
      const uint32_t elapsed = static_cast<uint32_t>(millis() - drainStartedAt_);
      if (!ok || elapsed >= 5000UL || !platform_.linkWriteBusy()) {
        drainFailed_ = !ok || (platform_.linkWriteBusy() && elapsed >= 5000UL);
        draining_ = false;
        disconnect(false);
      }
      return;
    }
    if (!active_ && !connecting_) return;
    // A transport worker that failed during open also reports writes unavailable.
    // Read the open result first so the recovery policy sees the actual cause.
    if (!transportOpening_ && !platform_.serviceLinkWrite()) return failConnection("link_transport_write_failed");
    if (connecting_) {
      if (transportOpening_) {
        const FlovaLinkOpenStatus status = platform_.pollLink();
        if (status == FlovaLinkOpenStatus::InProgress) {
          if (static_cast<uint32_t>(millis() - responseStartedAt_) >= 30000UL) failConnection("link_open_timeout");
          return;
        }
        if (status == FlovaLinkOpenStatus::Failed) {
          resourceUnavailable_ = platform_.resourceRecoveryRequired();
          return failConnection(platform_.linkError());
        }
        transportOpening_ = false;
        if (!ensureWorkspace()) return failConnection("link_workspace_failed");
      }
      connecting_ = false;
      active_ = true;
      SendFailure failure = SendFailure::None;
      const bool sent = bootstrap_
          ? sendBootstrapAuthentication(&failure)
          : sendAuthentication(&failure);
      if (!sent) {
        if (!bootstrap_) return failConnection("link_auth_send_failed");
        setBootstrapSendError(failure);
        connectionAttemptFailed_ = true;
        disconnect();
      } else if (!bootstrap_) responseStartedAt_ = millis();
      return;
    }
    if (!bootstrap_ && !authenticated_ && static_cast<uint32_t>(millis() - responseStartedAt_) >= 15000UL)
      return failConnection("link_auth_timeout");
    // Process buffered frames before reading another bounded batch.
    for (uint8_t i = 0; i < kPendingFrameSlots && pendingFrameCount_ && active_; ++i) {
      if (platform_.linkWriteBusy()) return;
      dispatchPendingFrame();
      if (!platform_.serviceLinkWrite()) return failConnection("link_transport_write_failed");
    }
    if (!active_ || pendingFrameCount_ || platform_.linkWriteBusy()) return;
    if (!receiveFrames()) return failConnection("link_transport_read_failed");
    for (uint8_t i = 0; i < kPendingFrameSlots && pendingFrameCount_ && active_; ++i) {
      if (!platform_.linkWriteBusy()) dispatchPendingFrame();
      if (!platform_.serviceLinkWrite()) return failConnection("link_transport_write_failed");
    }
  }

  void dispatchPendingFrame() {
    // Decode and dispatch only from the board-owned loop. Keep a few frames
    // because the server may answer authentication and queue the first
    // settings frame in the same network turn.
    if (!pendingFrameCount_ || !active_) return;
    const uint8_t slot = pendingFrameHead_;
    const size_t frameLength = pendingFrameLengths_[slot];
    pendingFrameHead_ = static_cast<uint8_t>((pendingFrameHead_ + 1) % kPendingFrameSlots);
    --pendingFrameCount_;
    flova::link::FrameView frame = {};
    if (flova::link::decodeFrame(workspace_->pendingFrames_[slot], frameLength, frame) !=
        flova::link::FrameResult::Complete) {
      FLOVA_SERIAL_PRINTLN_WARN("[flova] Link frame rejected=invalid_header");
      disconnect();
      return;
    }
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
    FLOVA_SERIAL_PRINTF_TRACE("[flova] Link frame received type=0x%02x id=%llu bytes=%u queue_ms=%lu\n",
                  static_cast<unsigned>(frame.messageType),
                  static_cast<unsigned long long>(frame.messageId),
                  static_cast<unsigned>(frameLength),
                  static_cast<unsigned long>(millis() - pendingFrameQueuedAtMs_[slot]));
#endif
    dispatching_ = true;
    // Keep filesystem writes out of the general decoder's stack frame.
    if (frame.messageType == 0x31 && authenticated_) handleSettings(frame);
    else handleFrame(frame);
    // Release the decoder's stack frame before invoking application code.
    if (pendingCallback_ && (callback_ || callbackWithContext_) && active_) {
      pendingCallback_ = false;
      if (callbackWithContext_) callbackWithContext_(callbackContext_, workspace_->inbound_);
      else callback_(workspace_->inbound_);
    }
    dispatching_ = false;
    releaseIdleWorkspace();
  }
  bool takeBootstrapError() {
    const bool pending = bootstrapErrorPending_;
    bootstrapErrorPending_ = false;
    return pending;
  }
  bool takeBootstrapError(char* output, size_t capacity) {
    const bool pending = bootstrapErrorPending_;
    if (pending && output && capacity) {
      const size_t length = strnlen(connectionError_, capacity - 1);
      memcpy(output, connectionError_, length);
      output[length] = 0;
    }
    bootstrapErrorPending_ = false;
    return pending;
  }
  void disconnect(bool notifyPeer = false) {
    if (disconnecting_) return;
    disconnecting_ = true;
    if (settingsPending_ && settingsHandler) settingsHandler(settingsContext, {});
    settingsPending_ = false;
    draining_ = false;
    const bool hadConnection = active_ || connecting_ || authenticated_ || bootstrap_ ||
                               pendingFrameCount_ != 0;
    active_ = false;
    connecting_ = false;
    transportOpening_ = false;
    authenticated_ = false;
    bootstrap_ = false;
    pendingFrameCount_ = 0;
    pendingFrameHead_ = 0;
    pendingFrameTail_ = 0;
    pendingCallback_ = false;
    if (workspace_) {
      workspace_->received = 0;
      workspace_->expected = 0;
    }
    bootstrapCredentials_.reset();
    (void)notifyPeer;
    if (hadConnection || !platform_.linkClosed()) platform_.closeLink();
    disconnecting_ = false;
    releaseIdleWorkspace();
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
    if (hadConnection && !dispatching_) platform_.logLinkHeap("Link closed");
#endif
  }

  // Release after the last callback borrow and before the next TLS handshake.
  void releaseIdleWorkspace() {
    if (!active_ && !connecting_ && !dispatching_) {
      workspace_.reset();
    }
  }

 private:
  friend class ArduinoFlovaLink;
  enum class WorkspacePhase { TlsOpening, LinkWork, Idle };

  // Report the phase at the end of the poll, before a subsequent poll can
  // dispatch application frames. Only this module interprets connection flags.
  WorkspacePhase pollWorkspacePhase() {
    loop();
    if (tlsOpening()) return WorkspacePhase::TlsOpening;
    if (connectionInProgress() || connected()) return WorkspacePhase::LinkWork;
    return WorkspacePhase::Idle;
  }

  // The embedded memory budget uses 32-bit pointers; host codec records are larger.
  struct Workspace {
    uint8_t tx_[kTransmitWorkspaceBytes] = {};
    uint8_t pendingFrames_[kPendingFrameSlots][kFrameBytes] = {};
    uint16_t received = 0;
    uint16_t expected = 0;
    FlovaLinkInboundMessage inbound_ = {};

  };
  bool ensureWorkspace() {
    workspace_.create();
    if (!workspace_) resourceUnavailable_ = true;
    return static_cast<bool>(workspace_);
  }
  FlovaPhaseStorage<Workspace> workspace_;
  bool dispatching_ = false;
  bool draining_ = false;
  bool drainFailed_ = false;
  uint32_t drainStartedAt_ = 0;

  bool openConnection(bool bootstrap) {
    releaseIdleWorkspace();
    if (!platform_.startLink(host_, port_)) {
      resourceUnavailable_ = platform_.resourceRecoveryRequired();
      if (!bootstrap) setConnectionError(platform_.linkError());
      connectionAttemptFailed_ = true;
      return false;
    }
    connecting_ = true;
    responseStartedAt_ = millis();
    transportOpening_ = true;
    bootstrap_ = bootstrap;
    authenticated_ = false;
    return true;
  }

  // TCP reads can split either header or payload, or contain multiple frames.
  // Assemble directly in the free tail slot and never consume a third frame.
  bool receiveFrames() {
    Workspace& w = *workspace_;
    while (pendingFrameCount_ < kPendingFrameSlots) {
      int available = platform_.available();
      if (available <= 0) return pendingFrameCount_ || platform_.connected();
      while (available > 0 && pendingFrameCount_ < kPendingFrameSlots) {
        uint8_t* frame = w.pendingFrames_[pendingFrameTail_];
        size_t want = w.received < 4 ? (4 - w.received) : (w.expected - w.received);
        if (want > static_cast<size_t>(available)) want = static_cast<size_t>(available);
        const int got = platform_.read(frame + w.received, want);
        if (got < 0) return false;
        if (got == 0) return pendingFrameCount_ || platform_.connected();
        available -= got;
        w.received = static_cast<uint16_t>(w.received + got);
        if (w.received == 4 && !w.expected) {
          const size_t payload = (static_cast<size_t>(frame[2]) << 8) | frame[3];
          if ((frame[1] & 0x7f) != flova::link::kWireVersion ||
              !flova::link::isKnownMessageType(frame[0]) || payload > kPayloadBytes) return false;
          w.expected = static_cast<uint16_t>(
              payload + ((frame[1] & 0x80) ? flova::link::kLongHeaderBytes
                                           : flova::link::kHeaderBytes));
        }
        if (w.received != w.expected) continue;
        pendingFrameLengths_[pendingFrameTail_] = w.received;
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
        pendingFrameQueuedAtMs_[pendingFrameTail_] = millis();
#endif
        pendingFrameTail_ = static_cast<uint8_t>((pendingFrameTail_ + 1) % kPendingFrameSlots);
        ++pendingFrameCount_;
        w.received = w.expected = 0;
      }
    }
    return true;
  }

  template <typename T>
  bool sendEncoded(uint8_t type, uint64_t messageId, T encode,
                   SendFailure* failure = nullptr) {
    if (failure) *failure = SendFailure::None;
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
    const uint32_t startedAt = millis();
#endif
    if (!workspace_ || platform_.linkWriteBusy())
      return setSendFailure(failure, SendFailure::WriteBusy);
    uint8_t* frame = workspace_->tx_;
    Writer payload(frame + flova::link::headerBytes(messageId), kPayloadBytes);
    if (!encode(payload)) return setSendFailure(failure, SendFailure::InvalidPayload);
    const size_t payloadLength = payload.size();
    if (!flova::link::encodeFrameHeader(frame, kFrameBytes, type, messageId,
                                        payloadLength))
      return setSendFailure(failure, SendFailure::FrameHeader);
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
    const uint32_t encodedAt = millis();
#endif
    if (!platform_.submitLinkWrite(frame, flova::link::headerBytes(messageId) + payloadLength))
      return setSendFailure(failure, SendFailure::TransportSubmit);
    const bool sent = platform_.serviceLinkWrite();
    if (!sent) return setSendFailure(failure, SendFailure::TransportWrite);
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
    FLOVA_SERIAL_PRINTF_TRACE("[flova] Link send type=0x%02x id=%llu bytes=%u encode_ms=%lu send_ms=%lu accepted=%u\n",
                  static_cast<unsigned>(type),
                  static_cast<unsigned long long>(messageId),
                  static_cast<unsigned>(flova::link::headerBytes(messageId) + payloadLength),
                  static_cast<unsigned long>(encodedAt - startedAt),
                  static_cast<unsigned long>(millis() - encodedAt), sent ? 1U : 0U);
#endif
    return sent;
  }

  bool sendAuthentication(SendFailure* failure = nullptr) {
    return sendEncoded(0x01, 0, [&](Writer& w) {
      return w.number(2) && w.bytes(deviceId_, sizeof(deviceId_)) && w.bytes(secret_, sizeof(secret_));
    }, failure);
  }

  static bool emptyRecord(Writer& w) { return w.number(0); }
  using Key = char[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1];

  bool streamKey(Writer& w, DatastreamId id) {
    if (id == FLOVA_FACTORY_RESET_DATASTREAM_ID) return w.text("__flova.factory_reset");
    Key key;
    return keyReader_ && id && keyReader_(keyContext_, id - 1, key, sizeof(key)) && w.text(key, 48);
  }

  DatastreamId localStream(const Key& name) {
    Key key;
    for (size_t slot = 0; keyReader_ && slot < streamCapacity_; ++slot) {
      if (!keyReader_(keyContext_, slot, key, sizeof(key))) break;
      if (!strcmp(key, name)) return static_cast<DatastreamId>(slot + 1);
    }
    return 0;
  }

  bool sendBootstrapAuthentication(SendFailure* failure = nullptr) {
    if (!bootstrapCredentials_)
      return setSendFailure(failure, SendFailure::InvalidPayload);
    const BootstrapCredentials& creds = *bootstrapCredentials_;
    return sendEncoded(0x06, 0, [&](Writer& w) {
      return w.number(5) && w.number(0) && w.bytes(creds.token, creds.tokenLength) &&
             w.number(1) && w.bytes(creds.secret, sizeof(creds.secret)) &&
             w.number(2) && w.text(creds.hardwareId) && w.number(3) &&
             w.text(creds.firmwareTarget, 64) && w.number(4) && capabilities(w);
    }, failure);
  }

  uint16_t streamCapacity_ = FLOVA_DATASTREAM_CAPACITY;
  flova::Clock* clock_ = nullptr;
  bool capabilities(Writer& w) const {
    const uint16_t values[] = {streamCapacity_, 0, 0, FLOVA_COMMAND_DEDUP_CAPACITY,
                               0, 0, 0, kFrameBytes, 0};
    if (!w.number(9)) return false;
    for (uint8_t i = 0; i < 9; ++i)
      if (!w.number(i) || !w.number(values[i])) return false;
    return true;
  }

  static bool setSendFailure(SendFailure* output, SendFailure failure) {
    if (output) *output = failure;
    return false;
  }

  void setBootstrapSendError(SendFailure failure) {
    const char* error = "bootstrap_auth_send_failed";
    switch (failure) {
      case SendFailure::WriteBusy: error = "bootstrap_auth_write_busy"; break;
      case SendFailure::InvalidPayload: error = "bootstrap_auth_invalid_payload"; break;

      case SendFailure::FrameHeader: error = "bootstrap_auth_frame_failed"; break;
      case SendFailure::TransportSubmit: error = "bootstrap_auth_submit_failed"; break;
      case SendFailure::TransportWrite: error = "bootstrap_auth_write_failed"; break;
      case SendFailure::None: break;
    }
    setBootstrapError(error);
  }

  void setConnectionError(const char* error) {
    if (!error || !*error) error = bootstrap_ ? "bootstrap_transport_failed" : "link_open_failed";
    strncpy(connectionError_, error, sizeof(connectionError_) - 1);
    connectionError_[sizeof(connectionError_) - 1] = 0;
  }

  void failConnection(const char* error) {
    setConnectionError(error);
    FLOVA_SERIAL_PRINTF_WARN("[flova] Link failed stage=%s\n", connectionError_);
    if (bootstrap_) bootstrapErrorPending_ = true;
    connectionAttemptFailed_ = true;
    disconnect();
  }

  void setBootstrapError(const char* error) {
    setConnectionError(error);
    bootstrapErrorPending_ = true;
  }

  void handleFrame(const flova::link::FrameView& frame) {
    Reader r(frame);
    if (frame.messageType == 0x02) {
      if (bootstrap_) return failConnection("bootstrap_unexpected_auth_ok");
      uint64_t utc;
      uint32_t heartbeat, generation;
      if (!r.expect(4) || !r.number(utc) || !r.number(heartbeat) || !r.expect(512) ||
          !r.number(generation) || !r.done()) return failConnection("auth_ok_decode_failed");
      // The server can queue a command directly behind AUTH_OK. Seed UTC before
      // dispatching it rather than waiting for the first time-request exchange.
      const uint32_t elapsed = static_cast<uint32_t>(millis() - responseStartedAt_);
      if (clock_ && !clock_->utcValid() && utc && utc <= UINT64_MAX - elapsed)
        clock_->setUtc(utc + elapsed / 2, elapsed / 2);
      authenticated_ = true;
      connectionError_[0] = 0;
      return;
    }
    if (frame.messageType == 0x03) {
      char reason[49];
      if (r.expect(1) && r.text(reason, 48) && r.done()) {
        FLOVA_SERIAL_PRINTF_ERROR("[flova] Link auth rejected reason=%s\n", reason);
      }
      return failConnection("link_auth_rejected");
    }
    if (frame.messageType == 0x08 && bootstrap_) {
      if (r.expect(1) && r.text(connectionError_, 48) && r.done()) {
        bootstrapErrorPending_ = true;
        connectionAttemptFailed_ = true;
        return disconnect();
      }
      return failConnection("bootstrap_error_decode_failed");
    }
    auto& inbound = workspace_->inbound_;
    inbound = FlovaLinkInboundMessage();
    inbound.messageId = frame.messageId;
    if (frame.messageType == 0x07 && bootstrap_) {
      inbound.type = FlovaLinkMessageType::BootstrapCommitted;
      auto& b = inbound.body.bootstrapCommitted;
      if (!r.expect(3) || !r.id(b.deviceId) || !r.number(b.generation) ||
          !r.number(b.serverUtcMs) || !r.done()) return failConnection("bootstrap_commit_decode_failed");
      pendingCallback_ = true;
      return;
    }
    if (!authenticated_) return;
    switch (frame.messageType) {
      case 0x30: case 0x20: {
        inbound.type = FlovaLinkMessageType::Command;
        auto& c = inbound.body.command;
        if (frame.messageType == 0x30) {
          if (!r.expect(3) || !r.id(c.commandId) || !r.number(c.expiresAtUtcMs) ||
              !c.expiresAtUtcMs) return disconnect();
          c.datastreamId = FLOVA_FACTORY_RESET_DATASTREAM_ID;
          c.value.kind = FlovaLinkValueKind::Bool;
          c.value.data.boolean = true;
        } else {
          Key name;
          if (!r.expect(7) || !r.id(c.commandId) || !r.text(name, 48) || !r.scalar(c.value) ||
              !r.number(c.desiredVersion) || !r.number(c.expiresAtUtcMs)) return disconnect();
          c.datastreamId = localStream(name);
          if (!c.datastreamId) memcpy(c.unresolvedKey, name, strlen(name) + 1);
        }
        if (!r.id(c.correlationId, true)) return disconnect();
        break;
      }
      case 0x21: case 0x26: case 0x27: {
        auto& ack = inbound.body.acknowledgement;
        ack.acknowledgedMessageId = frame.messageId;
        if (frame.messageType == 0x21) {
          inbound.type = FlovaLinkMessageType::Acknowledgement;
          if (!r.expect(0)) return disconnect();
        } else if (frame.messageType == 0x26) {
          inbound.type = FlovaLinkMessageType::FlowControl;
          uint16_t capacity;
          if (!r.expect(3) || !r.number(ack.retryAfterMs) || !r.text(ack.reasonCode, 48) ||
              !r.number(capacity)) return disconnect();
        } else {
          inbound.type = FlovaLinkMessageType::Rejection;
          if (!r.expect(1) || !r.text(ack.reasonCode, 48)) return disconnect();
        }
        break;
      }
      case 0x23: {
        inbound.type = FlovaLinkMessageType::OtaOffer;
        auto& ota = inbound.body.otaOffer;
        uint8_t count;
        if (!r.number(count) || (count != 6 && count != 7) ||
            !r.expect(0) || !r.id(ota.installId) || !r.expect(1) || !r.text(ota.version, 32) ||
            !r.expect(2) || !r.text(ota.url, 256) || !r.expect(3) || !r.checksum(ota.sha256) ||
            !r.expect(4) || !r.number(ota.sizeBytes) ||
            (count == 7 && (!r.expect(5) || !r.text(ota.firmwareTarget, 32))) ||
            !r.expect(6) || !r.id(ota.releaseId)) return disconnect();
        break;
      }
      case 0x25: {
        inbound.type = FlovaLinkMessageType::TimeResponse;
        auto& t = inbound.body.timeResponse;
        if (!r.expect(2) || !r.number(t.requestId) || !r.number(t.serverUtcMs)) return disconnect();
        break;
      }
      default: return;
    }
    if (!r.done()) return disconnect();
    pendingCallback_ = true;
  }

  void handleSettings(const flova::link::FrameView& frame) {
    const auto result = settingsHandler ? settingsHandler(settingsContext, frame)
                                        : FlovaSettingsResult::Rejected;
    settingsPending_ = result == FlovaSettingsResult::Pending;
    if (settingsPending_) return;
    if (!sendEncoded(result == FlovaSettingsResult::Applied ? 0x32 : 0x33,
                     frame.messageId, emptyRecord)) disconnect();
  }

  struct BootstrapCredentials {
    uint8_t token[64] = {};
    size_t tokenLength = 0;
    uint8_t secret[32] = {};
    char hardwareId[97] = {};
    char firmwareTarget[65] = {};
  };

  static bool copyBounded(const char* input, char* output, size_t capacity) {
    if (!input || !output || !capacity) return false;
    const size_t length = strnlen(input, capacity);
    if (length >= capacity) return false;
    memcpy(output, input, length + 1);
    return true;
  }

  bool parseUrl(const char* url) {
    return flova::detail::parseLinkUrl(url, host_, port_);
  }

  char host_[kUrlBytes] = {};
  uint16_t port_ = 9444;
  bool active_ = false;
  bool connecting_ = false;
  bool transportOpening_ = false;
  bool authenticated_ = false;
  bool bootstrap_ = false;
  FlovaArduinoPlatform& platform_;
  bool identityValid_ = false;
  uint8_t deviceId_[16] = {};
  uint8_t secret_[32] = {};
  FlovaPhaseStorage<BootstrapCredentials> bootstrapCredentials_;
  char connectionError_[FLOVA_LINK_CODE_BYTES] = {};
  uint32_t responseStartedAt_ = 0;

  FlovaMessageCallback callback_ = nullptr;
  FlovaMessageCallbackWithContext callbackWithContext_ = nullptr;
  void* callbackContext_ = nullptr;
  bool disconnecting_ = false;
  bool connectionAttemptFailed_ = false;
  bool resourceUnavailable_ = false;
  bool bootstrapErrorPending_ = false;
  size_t pendingFrameLengths_[kPendingFrameSlots] = {};
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
  uint32_t pendingFrameQueuedAtMs_[kPendingFrameSlots] = {};
#endif
  uint8_t pendingFrameHead_ = 0;
  uint8_t pendingFrameTail_ = 0;
  uint8_t pendingFrameCount_ = 0;
  bool pendingCallback_ = false;
  bool settingsPending_ = false;
  flova::DatastreamKeyReader keyReader_ = nullptr;
  void* keyContext_ = nullptr;

};
