#pragma once

#include <FlovaFlashLog.h>

#include <Arduino.h>
#include <new>

#include <FlovaDevice.h>
#include <FlovaClientLink.h>
#include <FlovaArduinoPlatform.h>
#include <FlovaRetryBackoff.h>
#include "ArduinoDeviceLink.h"

// Canonical flova::Link adapter for Arduino projects. It deliberately maps
// only the core state/command/time contract; provisioning, OTA,
// and configuration installation remain opt-in board services.
class ArduinoFlovaLink : public FlovaClientLink {
 public:
  ArduinoFlovaLink(FlovaArduinoPlatform& platform, FlovaEntropySource& entropy)
      : platform_(platform), transport_(platform, entropy), messageNonce_(readNonce(entropy)) {}

  const uint8_t* deviceUuid() const { return transport_.deviceUuid(); }

  bool configure(const char* url, const char* deviceId, const char* secret) {
    return transport_.setIdentity(deviceId, secret) && transport_.configure(url);
  }

  bool beginBootstrap(const char* url, const char* token, const char* hardwareId,
                       const char* firmwareTarget, const char* secret) {
    ++connectionAttempts_;
    if (!transport_.configure(url)) return false;
    if (!ensureTransport()) return false;
    return startSession(Attempt::Bootstrap, [&] {
      return transport_.connectBootstrap(token, hardwareId, firmwareTarget, secret);
    });
  }

  void pollBootstrap() { pollSession(); }
  bool applicationPaused() const override { return maintenance_ || handshakePaused_; }
  bool maintenanceActive() const override { return maintenance_; }
  void setHandshakeHandlers(bool (*enter)(void*), bool (*leave)(void*), void* context) override {
    enterHandshake_ = enter; leaveHandshake_ = leave; handshakeContext_ = context;
  }
  void beginMaintenance() override {
    maintenance_ = true;
    transport_.beginDrain();
  }
  bool maintenanceReady() override {
    pollSession();
    if (!transport_.drainComplete()) return false;
    resetPendingRecords();
    return true;
  }
  void endMaintenance() override { maintenance_ = false; }
  bool maintenanceFailed() const override { return transport_.drainFailed(); }

  bool takeBootstrapCommitted(FlovaLinkBootstrapCommitted& output) {
    if (!bootstrapCommittedPending_) return false;
    output = pendingRecords_->bootstrapCommitted_;
    bootstrapCommittedPending_ = false;
    return true;
  }

  bool takeBootstrapError(char* output, size_t capacity) {
    return transport_.takeBootstrapError(output, capacity);
  }

  bool configurationRecordPending() const override {
    return configurationPendingCount_ != 0;
  }

  bool takeConfigurationRecord(FlovaLinkConfigurationRecord& output) override {
    if (!configurationPendingCount_) return false;
    output = pendingRecords_->configuration_[configurationPendingHead_];
    configurationPendingHead_ =
        static_cast<uint8_t>((configurationPendingHead_ + 1) %
                             kConfigurationPendingSlots);
    --configurationPendingCount_;
    return true;
  }

  bool queueConfigurationRecord(const FlovaLinkConfigurationRecord& input) {
    return pendingRecords_.create() && enqueueConfigurationRecord(input);
  }

  bool decodeConfigurationPayload(const char* phase, const uint8_t* payload,
                                  size_t length,
                                  FlovaLinkConfigurationRecord& output) {
    return transport_.decodeConfigurationPayload(phase, payload, length, output);
  }

  bool publishConfigurationReport(
      const FlovaLinkConfigurationReport& report) override {
    return transport_.publishConfigurationReport(report);
  }

  bool publishConfigurationState(
      const FlovaLinkConfigurationState& state) override {
    return transport_.publishConfigurationState(state);
  }

  bool lifecycleLogsSupported() const override { return transport_.lifecycleLogsSupported(); }
  uint32_t connectionAttempts() const override { return connectionAttempts_; }
  uint32_t connectionFailures() const override { return connectionFailures_; }
  const char* connectionError() const override { return transport_.connectionError(); }
  bool publishLifecycle(const FlovaLinkLifecycleReport& report) override {
    if (!transport_.publishLifecycle(report)) return false;
    lifecyclePendingId_ = report.messageId;
    return true;
  }
  bool takeLifecycleAck(uint64_t id) override {
    if (lifecycleAckId_ != id || !id) return false;
    lifecycleAckId_ = 0;
    return true;
  }

  bool publishLogEvent(const FlovaLinkLogEvent& event) override {
    if (!transport_.publishLogEvent(event)) return false;
    logEventPendingId_ = event.messageId;
    return true;
  }
  bool takeLogEventCompletion(uint64_t id) override {
    if (!id || logEventCompletedId_ != id) return false;
    logEventCompletedId_ = 0;
    return true;
  }

  bool publishHeartbeat(const FlovaLinkHeartbeat& heartbeat) override {
    if (!transport_.publishHeartbeat(heartbeat)) return false;
    // Legacy peers don't advertise ACK support. Probe each interval until
    // confirmed, then never extend the oldest outstanding deadline.
    if (!heartbeatAckSupported_ || !pendingHeartbeatId_) {
      pendingHeartbeatId_ = heartbeat.messageId;
      pendingHeartbeatAt_ = millis();
    }
    return true;
  }

  void schedulingDeclarations(flova::SchedulingReader reader, void* context,
                              size_t count) override {
    transport_.schedulingDeclarations(reader, context, count);
  }

  bool takeOtaOffer(FlovaLinkOtaOffer& offer) override {
    if (!otaPending_) return false;
    offer = pendingRecords_->otaOffer_;
    otaPending_ = false;
    return true;
  }

  bool publishOtaReport(const FlovaLinkOtaReport& report) override {
    return transport_.publishOtaReport(report);
  }

  flova::OtaInstallResult installOta(
      const FlovaLinkOtaOffer& input) override {
    return platform_.installOta(input);
  }
  bool beginOtaInstall(const FlovaLinkOtaOffer& input) override {
    return platform_.beginOtaInstall(input);
  }
  bool otaInstallInProgress() const override {
    return platform_.otaInstallInProgress();
  }
  bool takeOtaInstallResult(flova::OtaInstallResult& output) override {
    return platform_.takeOtaInstallResult(output);
  }

  uint32_t otaMaxImageBytes() const override {
    return platform_.otaMaxImageBytes();
  }

  FlovaOtaStrategy otaStrategy() const override {
    return otaProfileSet_ ? otaStrategy_ : platform_.otaStrategy();
  }

  const char* otaBootLayoutVersion() const override {
    return otaProfileSet_ ? otaBootLayoutVersion_ : platform_.otaBootLayoutVersion();
  }

  bool otaRollbackCapable() const override {
    return otaProfileSet_ ? otaRollbackCapable_ : platform_.otaRollbackCapable();
  }

  FlovaOtaBootState otaBootState() const override {
    return platform_.otaBootState();
  }

  bool confirmOtaBoot() override { return platform_.confirmOtaBoot(); }

  bool rollbackOtaBoot() override { return platform_.rollbackOtaBoot(); }

  void setOtaProfile(FlovaOtaStrategy strategy, const char* bootLayoutVersion,
                     bool rollbackCapable) override {
    otaStrategy_ = strategy;
    otaRollbackCapable_ = rollbackCapable;
    otaProfileSet_ = true;
    if (!copy(bootLayoutVersion, otaBootLayoutVersion_,
              sizeof(otaBootLayoutVersion_))) {
      otaStrategy_ = FlovaOtaStrategy::None;
      otaRollbackCapable_ = false;
      copy("legacy", otaBootLayoutVersion_, sizeof(otaBootLayoutVersion_));
    }
  }

  bool decodeStoredConfigurationUnit(
      const uint8_t* payload, size_t length,
      flova::config::Unit& output) override {
    return transport_.decodeStoredConfigurationUnit(payload, length, output);
  }

  bool rebaseConfigurationRecord(flova::config::Record& record, uint32_t generation) override {
    return transport_.rebaseConfigurationRecord(record, generation);
  }

  uint8_t configurationContentOffset(uint32_t generation) const override {
    // Canonical CONFIG_RECORD starts with map(3), key 0, and a uint32 generation.
    return generation < 24 ? 3 : generation < 256 ? 4 : generation < 65536 ? 5 : 7;
  }

  void setConfigurationGeneration(uint32_t generation) override {
    configurationGeneration_ = generation;
    transport_.setConfigurationGeneration(generation);
  }


  uint32_t configurationGeneration() const override {
    return configurationGeneration_;
  }

  bool resourceRecoveryRequired() const override {
    return resourceUnavailable_ || transport_.resourceRecoveryRequired();
  }

  void disconnect() {
    transport_.disconnect();
    finishSession();
  }

  bool begin() override {
    if (!ensureTransport()) return false;
    // Local runtime starts before networking. poll() opens the connection only
    // after FlovaClient confirms that Wi-Fi and the TLS clock are ready.
    retryDelayMs_ = 0;
    return true;
  }

  bool connected() const override {
    return const_cast<ArduinoDeviceLink&>(transport_).connected() && bound_;
  }

  bool send(const flova::Message& message) override {
    if (!connected()) return false;
    if (message.kind == flova::MessageKind::StateUpdate) {
      FlovaLinkStateBatch batch = {};
      batch.messageId = message.messageId;
      batch.configurationGeneration = configurationGeneration_;
      batch.count = 1;
      batch.readings[0].datastreamId = message.datastreamId;
      batch.readings[0].revision = message.revision;
      if (!toLinkValue(batch.readings[0].value, message.value)) return false;
      return transport_.publishState(batch);
    }
    if (message.kind == flova::MessageKind::TimeRequest) {
      FlovaLinkTimeRequest request = {};
      request.messageId = message.messageId;
      request.monotonicMs = message.monotonic;
      pendingTimeRequestId_ = request.messageId;
      flova::Value::copy(pendingTimeCommandId_, message.commandId);
      return transport_.publishTimeRequest(request);
    }
    if (message.kind != flova::MessageKind::Acknowledgement && message.kind != flova::MessageKind::Error)
      return false;

    FlovaLinkCommandResult result = {};
    result.messageId = message.messageId;
    if (!parseId(message.commandId, result.commandId)) return false;
    if (!parseOptionalId(message.correlationId, result.correlationId)) return false;
    result.desiredVersion = message.revision;
    result.datastreamId = message.datastreamId;
    result.status = message.kind == flova::MessageKind::Acknowledgement
                        ? message.resultStatus == 2
                              ? FlovaLinkResultStatus::Duplicate
                              : FlovaLinkResultStatus::Ok
                        : message.resultStatus == 4
                              ? FlovaLinkResultStatus::Rejected
                              : FlovaLinkResultStatus::Error;
    result.duplicate = result.status == FlovaLinkResultStatus::Duplicate;
    if (!toLinkValue(result.value, message.value)) return false;
    strncpy(result.errorCode, message.reason, sizeof(result.errorCode) - 1);
    result.errorCode[sizeof(result.errorCode) - 1] = 0;
    return transport_.publishCommandResult(result);
  }

  void poll() override {
    if (retryDelayMs_ && millis() - retryStartedAt_ >= retryDelayMs_) retryDelayMs_ = 0;
    if (maintenance_) { pollSession(); return; }
    if (!connectionAllowed_) {
      disconnect();
      return;
    }
    const bool opening = transport_.connectionInProgress();
    const bool shortSession = online_ && millis() - onlineSince_ < 30000UL;
    pollSession();
    if ((opening || shortSession) && !transport_.connected() && !transport_.connectionInProgress()) {
      scheduleRetry();
      return;
    }
    if (transport_.connected()) {
      // Short-lived sessions should not reset an escalating retry delay.
      if (!online_) {
        online_ = true;
        onlineSince_ = millis();
      }
      if (millis() - onlineSince_ >= 30000UL) {
        retryDelayMs_ = 0;
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
        consecutiveFailures_ = 0;
#endif
        reconnectBackoff_.reset();
      }
    }
    if (heartbeatAckSupported_ && pendingHeartbeatId_ &&
        millis() - pendingHeartbeatAt_ >= kHeartbeatAckTimeoutMs) {
      transport_.failConnection("link_heartbeat_timeout");
      noteFailedAttempt();
    }
    if (!transport_.connected() && !transport_.connectionInProgress() && !retryDelayMs_) {
      ++connectionAttempts_;
      resourceUnavailable_ = false;
      if (!startSession(Attempt::Reconnect, [this] { return transport_.connect(); }))
        scheduleRetry();
    }
  }

  void setConnectionAllowed(bool allowed) override {
    connectionAllowed_ = allowed;
  }

  void setReceiver(flova::MessageReceiver receiver, void* context) override {
    receiver_ = receiver;
    receiverContext_ = context;
  }

  uint32_t messageNonce() const override { return messageNonce_; }
#if FLOVA_ACTUATOR_CONTROL || FLOVA_OFFLINE_GUARDRAIL_CAPACITY
  uint32_t connectionEpoch() const override { return connectionEpoch_; }
#endif

  bool batchesState() const override { return true; }
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
  void setDurableGuardrails(bool enabled) override { transport_.setDurableGuardrails(enabled); }

  bool sendGuardrailStatus(DatastreamId id, flova::GuardrailStatus status,
                           uint64_t latch, uint64_t messageId, flova::GuardrailIncident incident,
                           uint64_t incidentId) override {
    return connected() && transport_.publishGuardrailStatus(id, static_cast<uint8_t>(status), latch,
                                                           messageId, static_cast<uint8_t>(incident), incidentId);
  }
#endif
  size_t sendStateBatch(flova::StateUpdateReader reader, void* context,
                       size_t count, uint64_t messageId) override {
    if (!connected() || !reader || !count || count > FLOVA_LINK_MAX_STATE_READINGS) return 0;
    FlovaLinkStateBatch batch = {};
    batch.messageId = messageId;
    batch.configurationGeneration = configurationGeneration_;
    batch.count = static_cast<uint8_t>(count);
    flova::Value value;
    for (size_t i = 0; i < count; ++i) {
      auto& reading = batch.readings[i];
      if (!reader(context, i, reading.datastreamId, reading.revision, value) ||
          !toLinkValue(reading.value, value)) return 0;
    }
    return transport_.publishState(batch) ? count : 0;
  }

  bool bindDatastreams(const char* const* keys, size_t count, DatastreamId* ids) override {
    if (!keys || !ids || !count || count > ArduinoDeviceLink::kMaximumDatastreamBindings) return false;
    if (count > 255) return false;
    bindingCount_ = static_cast<uint8_t>(count);
    for (size_t i = 0; i < count; ++i) {
      ids[i] = FLOVA_INVALID_DATASTREAM_ID;
    }
    bound_ = false;
    return transport_.setDatastreamKeys(keys, bindingCount_);
  }

  bool bindDatastreamKeys(flova::DatastreamKeyReader reader, void* context,
                          size_t count, DatastreamId* ids) override {
    if (!reader || !ids || !count || count > ArduinoDeviceLink::kMaximumDatastreamBindings)
      return false;
    bindingCount_ = static_cast<uint8_t>(count);
    for (size_t i = 0; i < count; ++i) ids[i] = FLOVA_INVALID_DATASTREAM_ID;
    bound_ = false;
    return transport_.setDatastreamKeyReader(reader, context, bindingCount_);
  }

  bool bindingReady() const override { return bindingCount_ == 0 || bound_; }

  void clearDatastreamBindings() override {
    bindingCount_ = 0;
    bound_ = false;
    transport_.clearDatastreamBindings();
  }

  bool readDatastreamBinding(DatastreamId* ids, size_t count) const override {
    if (count != bindingCount_ || (count && !ids) || !bindingReady()) return false;
    for (size_t i = 0; i < count; ++i) ids[i] = boundIds_[i];
    return true;
  }

 private:
  struct PendingRecords {
    FlovaLinkBootstrapCommitted bootstrapCommitted_ = {};
    FlovaLinkConfigurationRecord configuration_[2] = {};
    FlovaLinkOtaOffer otaOffer_ = {};
    // Borrowed for the synchronous receiver call; keep it off the command/ACK stack.
    flova::Message inboundMessage_;
  };
  FlovaPhaseStorage<PendingRecords> pendingRecords_;

  enum class Attempt { Bootstrap, Reconnect };
  template <typename Connect>
  bool startSession(Attempt attempt, Connect connect) {
    if (!enterHandshake()) {
      if (attempt == Attempt::Reconnect) noteFailedAttempt();
      return false;
    }
    if (connect()) return true;
    noteFailedAttempt();
    return false;
  }

  void scheduleRetry() {
    // Measure from failure, not the start of a potentially slow handshake.
    retryStartedAt_ = millis();
    retryDelayMs_ = reconnectBackoff_.next(static_cast<uint8_t>(messageNonce_));
    if (resourceRecoveryRequired() && retryDelayMs_ < 15000UL) retryDelayMs_ = 15000UL;
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
    if (consecutiveFailures_ != UINT16_MAX) ++consecutiveFailures_;
    FLOVA_SERIAL_PRINTF_DEBUG("[flova] Link failed attempts=%u retry_ms=%lu stage=%s\n",
                              static_cast<unsigned>(consecutiveFailures_),
                              static_cast<unsigned long>(retryDelayMs_), connectionError());
#endif
  }

  void noteFailedAttempt() {
    ++connectionFailures_;
    transport_.takeConnectionAttemptFailure();
    finishSession();
  }

  void clearPendingHeartbeat() {
    pendingHeartbeatId_ = 0;
    pendingHeartbeatAt_ = 0;
  }

  void finishSession() {
    // Received records remain readable until the drain completes or the next
    // attempt takes ownership. Inbound callbacks borrow their workspace.
    clearPendingHeartbeat();
    online_ = false;
    bound_ = false;
    leaveHandshake();
  }

  void resetPendingRecords() {
    pendingRecords_.reset();
    bootstrapCommittedPending_ = otaPending_ = false;
    configurationPendingHead_ = configurationPendingTail_ = configurationPendingCount_ = 0;
  }

  bool enterHandshake() {
    if (handshakePaused_) return true;
    if (enterHandshake_ && !enterHandshake_(handshakeContext_)) return false;
    resetPendingRecords();
    handshakePaused_ = true;
    return true;
  }
  void leaveHandshake() {
    if (!handshakePaused_) return;
    handshakePaused_ = false;
    if (leaveHandshake_ && !leaveHandshake_(handshakeContext_)) {
      resourceUnavailable_ = true;
      transport_.disconnect();
      connectionAllowed_ = false;
    }
  }
  void pollSession() {
    using Phase = ArduinoDeviceLink::WorkspacePhase;
    const auto phase = transport_.pollWorkspacePhase();
    if (transport_.takeConnectionAttemptFailure()) ++connectionFailures_;
    if (phase == Phase::Idle) {
      finishSession();
      return;
    }
    if (!handshakePaused_ || phase == Phase::TlsOpening) return;
    if (!pendingRecords_.create()) {
      resourceUnavailable_ = true;
      transport_.setConnectionError("link_workspace_unavailable");
      ++connectionFailures_;
      disconnect();
      return;
    }
    leaveHandshake();
  }
  bool (*enterHandshake_)(void*) = nullptr;
  bool (*leaveHandshake_)(void*) = nullptr;
  void* handshakeContext_ = nullptr;
  bool handshakePaused_ = false;
  bool maintenance_ = false;
  uint32_t connectionAttempts_ = 0, connectionFailures_ = 0;
  flova::RetryBackoff reconnectBackoff_;
  static uint32_t readNonce(FlovaEntropySource& entropy) {
    uint32_t value = 0;
    for (uint8_t i = 0; i < 4; ++i)
      value = (value << 8) | entropy.byte();
    return value ? value : 1;
  }

  static bool copy(const char* source, char* target, size_t capacity) {
    if (!source || !target || !capacity) return false;
    const size_t length = strlen(source);
    if (!length || length >= capacity) return false;
    memcpy(target, source, length + 1);
    return true;
  }

  bool ensureTransport() {
    resourceUnavailable_ = false;
    transport_.setConfigurationGeneration(configurationGeneration_);
    transport_.setCallbackContext(receive, this);
    configured_ = transport_.begin();
    if (configured_ && !platform_.beginLink()) {
      resourceUnavailable_ = platform_.resourceRecoveryRequired();
      configured_ = false;
    }
    return configured_;
  }

  static int hex(char value) {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
  }

  static bool parseId(const char* text, FlovaLinkId& output) {
    output = FlovaLinkId();
    if (!text || strlen(text) != 32) return false;
    for (size_t i = 0; i < sizeof(output.bytes); ++i) {
      const int high = hex(text[i * 2]);
      const int low = hex(text[i * 2 + 1]);
      if (high < 0 || low < 0) return false;
      output.bytes[i] = static_cast<uint8_t>((high << 4) | low);
    }
    output.present = true;
    return true;
  }

  static bool parseOptionalId(const char* text, FlovaLinkId& output) {
    output = FlovaLinkId();
    return !text || !text[0] || parseId(text, output);
  }

  static bool toLinkValue(FlovaLinkValue& output, const flova::Value& value) {
    output = FlovaLinkValue();
    switch (value.type) {
      case flova::ValueType::Boolean: output.kind = FlovaLinkValueKind::Bool; output.data.boolean = value.scalar.boolean; return true;
      case flova::ValueType::Int64: output.kind = FlovaLinkValueKind::Int64; output.data.integer = value.scalar.integer; return true;
      case flova::ValueType::Float: output.kind = FlovaLinkValueKind::Float32; output.data.float32 = value.scalar.floating; return true;
      case flova::ValueType::Double: output.kind = FlovaLinkValueKind::Float64; output.data.float64 = value.scalar.number; return true;
      case flova::ValueType::Text:
        output.kind = FlovaLinkValueKind::Text;
        strncpy(output.data.text, value.text, sizeof(output.data.text) - 1);
        output.data.text[sizeof(output.data.text) - 1] = 0;
        return true;
    }
    return false;
  }

  static bool fromLinkValue(flova::Value& output, const FlovaLinkValue& value) {
    switch (value.kind) {
      case FlovaLinkValueKind::Bool: output = flova::Value::from(value.data.boolean); return true;
      case FlovaLinkValueKind::Int64: output = flova::Value::from(value.data.integer); return true;
      case FlovaLinkValueKind::Float32: output = flova::Value::from(value.data.float32); return true;
      case FlovaLinkValueKind::Float64: output = flova::Value::from(value.data.float64); return true;
      case FlovaLinkValueKind::Text: output = flova::Value::from(value.data.text); return true;
    }
    return false;
  }

  static flova::Origin origin(bool userCommand) {
    return userCommand ? flova::Origin::UserCommand : flova::Origin::CloudAutomation;
  }

  static void idText(char* output, size_t capacity, const FlovaLinkId& id) {
    static const char digits[] = "0123456789abcdef";
    if (!output || capacity < 33 || !id.present) { if (output && capacity) output[0] = 0; return; }
    for (size_t i = 0; i < sizeof(id.bytes); ++i) {
      output[i * 2] = digits[id.bytes[i] >> 4];
      output[i * 2 + 1] = digits[id.bytes[i] & 0x0f];
    }
    output[32] = 0;
  }

  static void receive(void* context, const FlovaLinkInboundMessage& inbound) {
    if (!context) return;
    static_cast<ArduinoFlovaLink*>(context)->accept(inbound);
  }

  bool enqueueConfigurationRecord(const FlovaLinkConfigurationRecord& input) {
    if (!pendingRecords_ || configurationPendingCount_ >= kConfigurationPendingSlots)
      return false;
    pendingRecords_->configuration_[configurationPendingTail_] = input;
    configurationPendingTail_ = static_cast<uint8_t>(
        (configurationPendingTail_ + 1) % kConfigurationPendingSlots);
    ++configurationPendingCount_;
    return true;
  }

  void accept(const FlovaLinkInboundMessage& inbound) {
    if (inbound.type == FlovaLinkMessageType::BootstrapCommitted) {
      pendingRecords_->bootstrapCommitted_ = inbound.body.bootstrapCommitted;
      bootstrapCommittedPending_ = true;
      return;
    }
    if (inbound.type == FlovaLinkMessageType::OtaOffer) {
      if (otaPending_) return;
      pendingRecords_->otaOffer_ = inbound.body.otaOffer;
      otaPending_ = true;
      return;
    }
    if (inbound.type == FlovaLinkMessageType::ConfigurationBegin ||
        inbound.type == FlovaLinkMessageType::ConfigurationRecord ||
        inbound.type == FlovaLinkMessageType::ConfigurationEnd) {
      // Transport callbacks only use storage allocated at phase entry.
      (void)enqueueConfigurationRecord(inbound.body.configuration);
      return;
    }
    if (inbound.type == FlovaLinkMessageType::DatastreamBound) {
      if (inbound.body.datastreamBound.count != bindingCount_) return;
      for (uint8_t i = 0; i < bindingCount_; ++i) boundIds_[i] = inbound.body.datastreamBound.ids[i];
#if FLOVA_ACTUATOR_CONTROL || FLOVA_OFFLINE_GUARDRAIL_CAPACITY
      if (!bound_ || configurationGeneration_ != inbound.body.datastreamBound.generation) {
        if (++connectionEpoch_ == 0) ++connectionEpoch_;
      }
#endif
      configurationGeneration_ = inbound.body.datastreamBound.generation;
      transport_.setConfigurationGeneration(configurationGeneration_);
      bound_ = true;
      return;
    }
    if (inbound.type == FlovaLinkMessageType::Acknowledgement && lifecyclePendingId_ &&
        inbound.body.acknowledgement.acknowledgedMessageId == lifecyclePendingId_) {
      lifecycleAckId_ = lifecyclePendingId_;
      lifecyclePendingId_ = 0;
      return;
    }
    if (logEventPendingId_ && inbound.messageId == logEventPendingId_ &&
        (inbound.type == FlovaLinkMessageType::Acknowledgement ||
         inbound.type == FlovaLinkMessageType::Rejection ||
         inbound.type == FlovaLinkMessageType::FlowControl)) {
      // Log backpressure must not pause telemetry; the log slot retries in 5 s.
      if (inbound.type != FlovaLinkMessageType::FlowControl) {
        logEventCompletedId_ = logEventPendingId_;
        logEventPendingId_ = 0;
      }
      return;
    }
    if (inbound.type == FlovaLinkMessageType::Acknowledgement &&
        pendingHeartbeatId_ &&
        inbound.body.acknowledgement.acknowledgedMessageId ==
            pendingHeartbeatId_) {
      clearPendingHeartbeat();
      heartbeatAckSupported_ = true;
      return;
    }
    if (!receiver_) return;
    flova::Message& message = pendingRecords_->inboundMessage_;
    message.~Message();
    new (&message) flova::Message();
    if (inbound.type == FlovaLinkMessageType::Acknowledgement) {
      message.kind = flova::MessageKind::Acknowledgement;
      message.messageId = inbound.body.acknowledgement.acknowledgedMessageId;
    } else if (inbound.type == FlovaLinkMessageType::FlowControl) {
      message.kind = flova::MessageKind::FlowControl;
      message.messageId = inbound.body.acknowledgement.acknowledgedMessageId;
      message.retryAfterMs = inbound.body.acknowledgement.retryAfterMs;
    } else if (inbound.type == FlovaLinkMessageType::Rejection) {
      message.kind = flova::MessageKind::Rejection;
      message.messageId = inbound.body.acknowledgement.acknowledgedMessageId;
      strncpy(message.reason, inbound.body.acknowledgement.reasonCode,
              sizeof(message.reason) - 1);
    } else if (inbound.type == FlovaLinkMessageType::Command) {
      message.kind = flova::MessageKind::WriteRequest;
      message.datastreamId = inbound.body.command.datastreamId;
      message.revision = inbound.body.command.desiredVersion;
      message.expiresAtUtcMs = inbound.body.command.expiresAtUtcMs;
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
      if (inbound.body.command.guardrailLatch) {
        message.monotonic = inbound.body.command.guardrailLatch;
        if (!message.revision) {
          message.kind = flova::MessageKind::GuardrailRearm;
          message.timestamp = connectionEpoch_;
        }
      }
#endif
      message.origin = origin(inbound.body.command.isUserCommand);
      idText(message.commandId, sizeof(message.commandId), inbound.body.command.commandId);
      idText(message.correlationId, sizeof(message.correlationId), inbound.body.command.correlationId);
      if (!fromLinkValue(message.value, inbound.body.command.value)) return;
    } else if (inbound.type == FlovaLinkMessageType::TimeResponse) {
      if (inbound.body.timeResponse.requestId != pendingTimeRequestId_) return;
      message.kind = flova::MessageKind::TimeResponse;
      message.timestamp = inbound.body.timeResponse.serverUtcMs;
      flova::Value::copy(message.commandId, pendingTimeCommandId_);
      pendingTimeRequestId_ = 0;
    } else {
      return;
    }
    receiver_(receiverContext_, message);
  }

  FlovaArduinoPlatform& platform_;
  ArduinoDeviceLink transport_;
  static const uint8_t kConfigurationPendingSlots = 2;
  DatastreamId boundIds_[ArduinoDeviceLink::kMaximumDatastreamBindings] = {};
  uint8_t bindingCount_ = 0;
  bool bound_ = false;
#if FLOVA_ACTUATOR_CONTROL || FLOVA_OFFLINE_GUARDRAIL_CAPACITY
  uint32_t connectionEpoch_ = 0;
#endif
  bool configured_ = false;
  bool bootstrapCommittedPending_ = false;
  uint8_t configurationPendingHead_ = 0;
  uint8_t configurationPendingTail_ = 0;
  uint8_t configurationPendingCount_ = 0;
  bool otaPending_ = false;
  bool resourceUnavailable_ = false;
  bool connectionAllowed_ = false;
  uint32_t retryStartedAt_ = 0;
  uint32_t retryDelayMs_ = 0;
  uint32_t onlineSince_ = 0;
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
  uint16_t consecutiveFailures_ = 0;
#endif
  bool online_ = false;
  uint32_t configurationGeneration_ = 0;
  uint32_t messageNonce_;
  static const uint32_t kHeartbeatAckTimeoutMs = 15000UL;
  uint64_t pendingHeartbeatId_ = 0;
  uint64_t lifecyclePendingId_ = 0;
  uint64_t lifecycleAckId_ = 0;
  uint64_t logEventPendingId_ = 0, logEventCompletedId_ = 0;
  uint32_t pendingHeartbeatAt_ = 0;
  bool heartbeatAckSupported_ = false;
  FlovaOtaStrategy otaStrategy_ = FlovaOtaStrategy::None;
  bool otaRollbackCapable_ = false;
  bool otaProfileSet_ = false;
  char otaBootLayoutVersion_[FLOVA_LINK_OTA_TARGET_BYTES] = "legacy";
  uint64_t pendingTimeRequestId_ = 0;
  char pendingTimeCommandId_[flova::kMaxText] = {};
  flova::MessageReceiver receiver_ = nullptr;
  void* receiverContext_ = nullptr;
};
