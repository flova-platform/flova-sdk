#pragma once

#include <FlovaFlashLog.h>

#include <Arduino.h>
#include <FlovaPhaseStorage.h>

#include <FlovaLinkCbor.h>
#include <FlovaLinkCodec.h>
#include <FlovaConfigurationInstaller.h>
#include <FlovaArduinoPlatform.h>
#include <FlovaMqtt.h>
#include <FlovaEntropy.h>
#include <FlovaLinkMessages.h>
#include <FlovaScheduling.h>

extern "C" {
#include <flova_link_decode.h>
#include <flova_link_encode.h>
}

// The adapter is the only Arduino-facing Device Link codec. It owns a small
// deferred receive queue and one transmit frame; application code sees typed SDK
// records and never sees CBOR, JSON, or a serialized configuration document.
// Network bytes are copied into the fixed queue; board code drains it from
// loop(), where application hardware is allowed to run.
class ArduinoDeviceLink final {
  enum class SendFailure : uint8_t {
    None,
    WriteBusy,
    CborSchema,
    CborCanonical,
    FrameHeader,
    TransportSubmit,
    TransportWrite,
    BootstrapFields,
  };

 public:
  static const size_t kFrameBytes = flova::link::kMaximumFrameBytes;
  static const size_t kPayloadBytes = flova::link::kMaximumPayloadBytes;
  static const size_t kTransmitWorkspaceBytes =
      kFrameBytes;
  // Authentication and CONFIG_BEGIN can arrive in the same network turn.
  // Two slots cover that burst without taking another transport-sized buffer.
  static const uint8_t kPendingFrameSlots = 2;
  static const size_t kUrlBytes = 193;
  static const uint8_t kMaximumDatastreamBindings = FLOVA_MAX_ACTIVE_DATASTREAMS;

  static_assert(kFrameBytes == 512, "Flova Link v1 frame budget changed");
  static_assert(sizeof(struct config_record) <= 384,
                "generated CONFIG_RECORD decode workspace exceeded its budget");

  ArduinoDeviceLink(FlovaArduinoPlatform& platform, FlovaEntropySource& entropy)
      : platform_(platform), entropy_(entropy) {}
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

  bool setDatastreamKeys(const char* const* keys, uint8_t count) {
    if (count > kMaximumDatastreamBindings || (count && !keys)) return false;
    for (uint8_t i = 0; i < count; ++i) {
      if (!keys[i] || !*keys[i] || strlen(keys[i]) > FLOVA_MAX_DATASTREAM_KEY_LENGTH) return false;
      for (uint8_t prior = 0; prior < i; ++prior)
        if (strcmp(keys[prior], keys[i]) == 0) return false;
      bindingKeys_[i] = keys[i];
    }
    bindingKeyReader_ = nullptr;
    bindingKeyContext_ = nullptr;
    bindingCount_ = count;
    bindingPending_ = false;
    bindingOffset_ = bindingBatchCount_ = 0;
    return true;
  }

  bool setDatastreamKeyReader(flova::DatastreamKeyReader reader, void* context,
                              uint8_t count) {
    if (count > kMaximumDatastreamBindings || (count && !reader)) return false;
    bindingKeyReader_ = reader;
    bindingKeyContext_ = context;
    bindingCount_ = count;
    bindingPending_ = false;
    bindingOffset_ = bindingBatchCount_ = 0;
    return true;
  }

  void clearDatastreamBindings() {
    setDatastreamKeys(nullptr, 0);
    memset(bindingKeys_, 0, sizeof(bindingKeys_));
  }

  bool decodeStoredConfigurationUnit(const uint8_t* payload, size_t length,
                                     flova::config::Unit& output) {
    if (!payload || length > kPayloadBytes || !ensureWorkspace()) return false;
    memset(&workspace_->configurationDecodeWorkspace_, 0, sizeof(workspace_->configurationDecodeWorkspace_));
    struct config_record& value = workspace_->configurationDecodeWorkspace_;
    if (flova::link::decodeCanonical(payload, length, value, cbor_decode_config_record,
                                     cbor_encode_config_record, workspace_->tx_, kPayloadBytes) != flova::link::CborResult::Complete)
      return false;
    return readConfigurationUnit(output, value.config_record_record_body);
  }

  bool rebaseConfigurationRecord(flova::config::Record& record, uint32_t generation) {
    if (!workspace_ || !record.length || record.length > sizeof(record.body)) return false;
    auto& value = workspace_->configurationDecodeWorkspace_;
    memset(&value, 0, sizeof(value));
    if (flova::link::decodeCanonical(record.body, record.length, value,
                                     cbor_decode_config_record, cbor_encode_config_record,
                                     workspace_->tx_, kPayloadBytes) != flova::link::CborResult::Complete ||
        value.config_record_record_generation != record.generation ||
        value.config_record_record_sequence != record.sequence)
      return false;
    value.config_record_record_generation = generation;
    size_t length = 0;
    if (cbor_encode_config_record(workspace_->tx_, sizeof(record.body), &value, &length) != 0 ||
        length > sizeof(record.body))
      return false;
    memcpy(record.body, workspace_->tx_, length);
    record.generation = generation;
    record.length = static_cast<uint16_t>(length);
    return true;
  }

  // MQTT configuration uses the same bounded CBOR payloads as Flova Link,
  // wrapped in a small JSON envelope. Decode them through this existing codec
  // so MQTT cannot create a second configuration representation.
  bool decodeConfigurationPayload(const char* phase, const uint8_t* payload,
                                  size_t length,
                                  FlovaLinkConfigurationRecord& output) {
    if (!phase || !payload || length > kPayloadBytes || !ensureWorkspace())
      return false;
    output = FlovaLinkConfigurationRecord();
    struct config_begin begin = {};
    struct config_end end = {};
    memset(&workspace_->configurationDecodeWorkspace_, 0,
           sizeof(workspace_->configurationDecodeWorkspace_));
    struct config_record& record = workspace_->configurationDecodeWorkspace_;

    if (!strcmp(phase, "begin")) {
      if (flova::link::decodeCanonical(payload, length, begin,
                                       cbor_decode_config_begin,
                                       cbor_encode_config_begin,
                                       workspace_->tx_, kPayloadBytes) !=
          flova::link::CborResult::Complete)
        return false;
      if (begin.config_begin_config_settings_delta_present) return false;
      output.phase = FlovaLinkConfigurationPhase::Begin;
      output.generation = static_cast<uint32_t>(begin.config_begin_config_generation);
      output.recordCount = static_cast<uint32_t>(begin.config_begin_config_record_count);
      output.schemaVersion = 1;
      output.maximumRecordBytes = flova::config::kMaximumRecordBytes;
      copyBytes(output.checksum, begin.config_begin_config_checksum);
      return true;
    }
    if (!strcmp(phase, "record")) {
      size_t encodedLength = 0;
      if (flova::link::decodeCanonical(payload, length, record,
                                       cbor_decode_config_record,
                                       cbor_encode_config_record,
                                       workspace_->tx_, kPayloadBytes) !=
              flova::link::CborResult::Complete ||
          cbor_encode_config_record(output.record, FLOVA_LINK_RECORD_BYTES,
                                    &record, &encodedLength) != 0 ||
          encodedLength > FLOVA_LINK_RECORD_BYTES)
        return false;
      output.phase = FlovaLinkConfigurationPhase::Record;
      output.generation = static_cast<uint32_t>(record.config_record_record_generation);
      output.sequence = static_cast<uint32_t>(record.config_record_record_sequence);
      switch (record.config_record_record_body.config_record_body_choice) {
        case config_record_body_r::config_record_body_datastream_record_m_c:
          output.recordType = 0; break;
        case config_record_body_r::config_record_body_system_record_m_c:
          output.recordType = 1; break;
          output.recordType = 2; break;
        case config_record_body_r::config_record_body_safety_record_m_c:
          output.recordType = 3; break;
          output.recordType = 4; break;
        case config_record_body_r::config_record_body_parameter_record_m_c:
          output.recordType = 5; break;
        default: return false;
      }
      output.recordLength = static_cast<uint16_t>(encodedLength);
      return true;
    }
    if (strcmp(phase, "end")) return false;
    if (flova::link::decodeCanonical(payload, length, end,
                                     cbor_decode_config_end,
                                     cbor_encode_config_end,
                                     workspace_->tx_, kPayloadBytes) !=
        flova::link::CborResult::Complete)
      return false;
    output.phase = FlovaLinkConfigurationPhase::End;
    output.generation = static_cast<uint32_t>(end.config_end_end_generation);
    output.recordCount = static_cast<uint32_t>(end.config_end_end_record_count);
    output.schemaVersion = 1;
    output.maximumRecordBytes = flova::config::kMaximumRecordBytes;
    copyBytes(output.checksum, end.config_end_end_checksum);
    return true;
  }

  bool begin() {
    return host_[0] != 0;
  }

  bool connected() {
    return active_ && mqtt_ && mqtt_->ready() &&
           (bootstrap_ || (authenticated_ && !bindingPending_));
  }

  bool tlsOpening() const { return connecting_ && transportOpening_; }

  bool connectionInProgress() const {
    return connecting_ || (active_ && (!authenticated_ || bindingPending_));
  }

  const uint8_t* deviceUuid() const { return identityValid_ ? deviceId_ : nullptr; }

  bool setIdentity(const char* deviceId, const char* secret) {
    identityValid_ = parseUuid(deviceId, deviceId_) && decodeSecret(secret, secret_);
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
    // TLS and broker/application authentication advance from the board loop.
    return true;
  }

  bool connectBootstrap(const char* token, const char* hardwareId,
                        const char* firmwareTarget, const char* secret) {
    bootstrapErrorPending_ = false;
    connectionError_[0] = 0;
    if (!copyToken(token, bootstrapToken_, bootstrapTokenLength_) ||
        !decodeSecret(secret, bootstrapSecret_) ||
        !copyBounded(hardwareId, bootstrapHardwareId_, sizeof(bootstrapHardwareId_)) ||
        !copyBounded(firmwareTarget, bootstrapFirmwareTarget_, sizeof(bootstrapFirmwareTarget_)) ||
        !begin()) return false;
    disconnect();
    connectionAttemptFailed_ = false;
    resourceUnavailable_ = false;
    return openConnection(true);
  }

  bool resourceRecoveryRequired() const { return resourceUnavailable_; }
  const char* connectionError() const { return connectionError_; }
  bool takeConnectionAttemptFailure() {
    const bool failed = connectionAttemptFailed_;
    connectionAttemptFailed_ = false;
    return failed;
  }

  void setConfigurationGeneration(uint32_t generation) {
    if (configurationGeneration_ != generation) {
      schedulingDirty_ = true;
      schedulingOffset_ = 0;
      schedulingSent_ = false;
    }
    configurationGeneration_ = generation;
  }

  void schedulingDeclarations(flova::SchedulingReader reader, void* context,
                              size_t count) {
    schedulingReader_ = reader;
    schedulingContext_ = context;
    schedulingCount_ = count;
    schedulingDirty_ = true;
    schedulingOffset_ = 0;
    schedulingSent_ = false;
  }


  bool publishState(const FlovaLinkStateBatch& message) {
    if (!connected() || !message.count || message.count > FLOVA_LINK_MAX_STATE_READINGS) return false;
    struct state value = {};
    value.state_generation = message.configurationGeneration;
    value.state_values.state_readings_state_reading_m_count = message.count;
    for (uint8_t i = 0; i < message.count; ++i) {
      struct state_reading& reading = value.state_values.state_readings_state_reading_m[i];
      reading.state_reading_reading_compact_id = message.readings[i].datastreamId;
      reading.state_reading_reading_revision = message.readings[i].revision;
      if (!fillTypedValue(reading.state_reading_typed_value_fields_m, message.readings[i].value)) return false;
    }
    return sendEncoded(0x11, message.messageId, value, cbor_encode_state);
  }

  bool publishCommandResult(const FlovaLinkCommandResult& message) {
    if (!connected()) return false;
    struct command_result_r value = {};
    const bool ok = message.status == FlovaLinkResultStatus::Ok ||
                    message.status == FlovaLinkResultStatus::Duplicate;
    if (ok) {
      value.command_result_choice = command_result_r::command_result_ok_m_c;
      struct command_result_ok& result = value.command_result_ok_m;
      result.command_result_ok_result_ok_generation = configurationGeneration_;
      if (!setId(result.command_result_ok_result_ok_command_id, message.commandId)) return false;
      result.command_result_ok_result_ok_compact_id = message.datastreamId;
      result.command_result_ok_result_ok_status = message.duplicate ? 2 : 0;
      result.command_result_ok_result_ok_version = message.desiredVersion;
      if (!fillTypedValue(result.command_result_ok_typed_value_fields_m, message.value) ||
          !fillCorrelation(result.command_result_ok_result_ok_correlation_id, message.correlationId)) return false;
    } else {
      value.command_result_choice = command_result_r::command_result_error_m_c;
      struct command_result_error& result = value.command_result_error_m;
      result.command_result_error_result_error_generation = configurationGeneration_;
      if (!setId(result.command_result_error_result_error_command_id, message.commandId) ||
          !setText(result.command_result_error_result_error_code, message.errorCode, sizeof(message.errorCode)) ||
          !setText(result.command_result_error_result_error_message, message.errorCode, sizeof(message.errorCode)) ||
          !fillCorrelation(result.command_result_error_result_error_correlation_id, message.correlationId)) return false;
      result.command_result_error_result_error_compact_id = message.datastreamId;
      result.command_result_error_result_error_status =
          message.status == FlovaLinkResultStatus::Rejected ? 4 : 3;
      result.command_result_error_result_error_version = message.desiredVersion;
    }
    return sendEncoded(0x12, message.messageId, value, cbor_encode_command_result);
  }

#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
  void setDurableGuardrails(bool enabled) { durableGuardrails_ = enabled; }

  bool publishGuardrailStatus(DatastreamId id, uint8_t status,
                              uint64_t latch, uint64_t messageId, uint8_t incident, uint64_t incidentId) {
    if (!connected() || !configurationGeneration_) return false;
    struct guardrail_report report = {};
    report.guardrail_report_guardrail_generation = configurationGeneration_;
    report.guardrail_report_guardrail_stream = id;
    report.guardrail_report_guardrail_status = status;
    report.guardrail_report_guardrail_latch = latch;
    report.guardrail_report_guardrail_incident_l_present = incident != 0;
    auto& detail = report.guardrail_report_guardrail_incident_l;
    detail.guardrail_report_guardrail_incident_l_guardrail_incident = incident;
    detail.guardrail_report_guardrail_incident_l_guardrail_incident_id = incidentId;
    return sendEncoded(0x1b, messageId, report, cbor_encode_guardrail_report);
  }
#endif

  bool lifecycleLogsSupported() const { return lifecycleSupported_; }

  bool publishLifecycle(const FlovaLinkLifecycleReport& message) {
    if (!connected() || !lifecycleSupported_) return false;
    struct lifecycle_report value = {};
    value.lifecycle_report_log_boot_id = message.bootId;
    value.lifecycle_report_log_sequence = message.sequence;
    value.lifecycle_report_log_uptime_ms = message.uptimeMs;
    value.lifecycle_report_log_code = message.code;
    value.lifecycle_report_log_detail = message.detail;
    value.lifecycle_report_log_generation = message.generation;
    value.lifecycle_report_log_dropped = message.dropped;
    return sendEncoded(0x19, message.messageId, value, cbor_encode_lifecycle_report);
  }

  bool publishLogEvent(const FlovaLinkLogEvent& event) {
    if (!connected() || bootstrap_) return false;
    struct log_event value = {};
    value.log_event_event_boot_id = event.bootId;
    value.log_event_event_sequence = event.sequence;
    if (!setText(value.log_event_event_code, event.code, sizeof(event.code)) ||
        !setText(value.log_event_event_message, event.message, sizeof(event.message))) return false;
    return sendEncoded(0x1a, event.messageId, value, cbor_encode_log_event);
  }

  bool publishHeartbeat(const FlovaLinkHeartbeat& message) {
    if (!connected()) return false;
    struct heartbeat value = {};
    value.heartbeat_generation = configurationGeneration_;
    value.heartbeat_uptime_ms = message.uptimeMs;
    value.heartbeat_status = message.otaCapable ? 1 : 0;
    if (!setText(value.heartbeat_firmware_version, message.firmwareVersion,
                 sizeof(message.firmwareVersion)) ||
        !setText(value.heartbeat_firmware_target, message.firmwareTarget,
                 sizeof(message.firmwareTarget))) return false;
    value.heartbeat_running_release_id_choice =
        message.runningReleaseId.present
            ? heartbeat::heartbeat_running_release_id_uuid_m_c
            : heartbeat::heartbeat_running_release_id_empty_id_m_c;
    value.heartbeat_running_release_id_uuid_m.value = message.runningReleaseId.bytes;
    value.heartbeat_running_release_id_uuid_m.len =
        message.runningReleaseId.present ? sizeof(message.runningReleaseId.bytes) : 0;
    value.heartbeat_last_install_id_choice =
        message.lastInstallId.present
            ? heartbeat::heartbeat_last_install_id_uuid_m_c
            : heartbeat::heartbeat_last_install_id_empty_id_m_c;
    value.heartbeat_last_install_id_uuid_m.value = message.lastInstallId.bytes;
    value.heartbeat_last_install_id_uuid_m.len =
        message.lastInstallId.present ? sizeof(message.lastInstallId.bytes) : 0;
    value.heartbeat_ota_profile.ota_profile_ota_max_image_bytes =
        message.otaMaxImageBytes;
    value.heartbeat_ota_profile.ota_profile_ota_strategy =
        static_cast<uint8_t>(message.otaStrategy);
    value.heartbeat_ota_profile.ota_profile_ota_rollback_capable =
        message.otaRollbackCapable;
    if (!setText(value.heartbeat_ota_profile.ota_profile_ota_boot_layout_version,
                 message.otaBootLayoutVersion,
                 sizeof(message.otaBootLayoutVersion))) return false;
    value.heartbeat_ota_profile.ota_profile_ota_boot_state.ota_profile_ota_boot_state =
        static_cast<uint8_t>(message.otaBootState);
    value.heartbeat_ota_profile.ota_profile_ota_boot_state_present = true;
    if (message.otaRollbackReason[0]) {
      if (!setText(value.heartbeat_ota_profile.ota_profile_ota_rollback_reason
                       .ota_profile_ota_rollback_reason,
                   message.otaRollbackReason,
                   sizeof(message.otaRollbackReason))) return false;
      value.heartbeat_ota_profile.ota_profile_ota_rollback_reason_present = true;
    }
    value.heartbeat_capabilities_present = true;
    fillCapabilities(value.heartbeat_capabilities);
    return sendEncoded(0x10, message.messageId, value, cbor_encode_heartbeat);
  }

  bool publishConfigurationReport(const FlovaLinkConfigurationReport& message) {
    if (!connected()) return false;
    struct config_ack value = {};
    value.config_ack_ack_generation = message.generation;
    value.config_ack_ack_sequence = message.sequence;
    value.config_ack_ack_status = message.status == FlovaLinkResultStatus::Error
                                      ? 2
                                      : message.status == FlovaLinkResultStatus::Duplicate ? 1 : 0;
    const char* reason = message.errorCode[0] ? message.errorCode : "ok";
    if (!setText(value.config_ack_ack_reason, reason, sizeof(message.errorCode))) return false;
    return sendEncoded(0x18, message.messageId, value, cbor_encode_config_ack);
  }

  bool publishConfigurationState(const FlovaLinkConfigurationState& message) {
    if (!connected()) return false;
    struct config_reported value = {};
    value.config_reported_reported_config_generation = message.generation;
    value.config_reported_reported_config_status =
        message.status == FlovaLinkResultStatus::Error ? 2 : 0;
    value.config_reported_reported_config_checksum.value = message.checksum;
    value.config_reported_reported_config_checksum.len = sizeof(message.checksum);
    return sendEncoded(0x13, message.messageId, value, cbor_encode_config_reported);
  }

  bool publishOtaReport(const FlovaLinkOtaReport& message) {
    if (!connected()) return false;
    struct ota_reported value = {};
    if (!setId(value.ota_reported_reported_ota_id, message.installId) ||
        !setText(value.ota_reported_reported_ota_error, message.errorCode, sizeof(message.errorCode))) return false;
    value.ota_reported_reported_ota_status = static_cast<uint8_t>(message.status);
    return sendEncoded(0x14, message.messageId, value, cbor_encode_ota_reported);
  }



  bool publishTimeRequest(const FlovaLinkTimeRequest& message) {
    if (!connected()) return false;
    struct time_request value = {};
    value.time_request_id = message.messageId;
    value.time_request_monotonic_ms = message.monotonicMs;
    return sendEncoded(0x17, message.messageId, value, cbor_encode_time_request);
  }

  void setCallback(FlovaMessageCallback callback) { callback_ = callback; }
  void setCallbackContext(FlovaMessageCallbackWithContext callback, void* context) {
    callbackWithContext_ = callback;
    callbackContext_ = context;
  }
  void loop() {
    if (draining_) {
      const bool ok = platform_.serviceLinkWrite() && (!mqtt_ || mqtt_->poll());
      if (!ok || millis() - drainStartedAt_ >= 5000UL ||
          (!platform_.linkWriteBusy() && (!mqtt_ || !mqtt_->busy()))) {
        drainFailed_ = !ok || millis() - drainStartedAt_ >= 5000UL;
        draining_ = false;
        disconnect(false);
      }
      return;
    }
    if (!active_ && !connecting_) return;
    if (!platform_.serviceLinkWrite()) return failConnection("link_transport_write_failed");
    if (connecting_) {
      if (transportOpening_) {
        const FlovaLinkOpenStatus status = platform_.pollLink();
        if (status == FlovaLinkOpenStatus::InProgress) {
          if (millis() - responseStartedAt_ >= 30000UL) failConnection("link_open_timeout");
          return;
        }
        if (status == FlovaLinkOpenStatus::Failed) {
          resourceUnavailable_ = platform_.resourceRecoveryRequired();
          return failConnection(platform_.linkError());
        }
        if (!startMqttSession()) return failConnection("mqtt_session_failed");
        transportOpening_ = false;
      }
      if (!mqtt_ || !mqtt_->poll()) {
        if (mqtt_ && mqtt_->credentialsRejected())
          return failConnection(bootstrap_ ? "mqtt_bootstrap_not_authorized" : "mqtt_not_authorized");
        return failConnection("mqtt_handshake_failed");
      }
      if (!mqtt_->ready()) return;
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
      platform_.logLinkHeap("MQTT ready");
#endif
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
    // MQTT PUBACK only confirms broker receipt. The engine may never reply.
    if (!bootstrap_ && !authenticated_ && millis() - responseStartedAt_ >= 15000UL)
      return failConnection("link_auth_timeout");
    // Drain application work before accepting another MQTT receive batch. In
    // particular, a slow PUBACK write must not make already-ACKed downlinks
    // overflow this queue and disappear during a disconnect.
    for (uint8_t i = 0; i < kPendingFrameSlots && pendingFrameCount_ && active_; ++i) {
      if (platform_.linkWriteBusy()) return;
      dispatchPendingFrame();
      if (!platform_.serviceLinkWrite()) { disconnect(false); return; }
    }
    if (!active_ || pendingFrameCount_ || platform_.linkWriteBusy()) return;
    if (!mqtt_ || !mqtt_->poll()) {
      if (bootstrap_) return disconnect();
      return failConnection("mqtt_runtime_failed");
    }
    if (active_ && authenticated_ && !bindingPending_ && lifecycleProbePending_ && !mqtt_->busy()) {
      const uint8_t empty = 0;
      if (sendEncoded(0x04, UINT64_MAX, empty, encodeLifecycleProbe)) lifecycleProbePending_ = false;
    }
    if (active_ && authenticated_ && !bindingPending_ && !mqtt_->busy()) {
      const uint8_t empty = 0;
      if (schedulingProbePending_) {
        if (sendEncoded(0x04, UINT64_MAX - 1, empty, encodeLifecycleProbe)) schedulingProbePending_ = false;
      } else if (settingsDeltaProbePending_) {
        if (sendEncoded(0x04, UINT64_MAX - 2, empty, encodeLifecycleProbe))
          settingsDeltaProbePending_ = false;
      } else if (schedulingSupported_ && schedulingDirty_ &&
                 (!schedulingSent_ || millis() - schedulingSentAt_ >= 5000UL)) {
        if (sendSchedulingDeclarations()) {
          schedulingSentAt_ = millis();
          schedulingSent_ = true;
        }
      }
    }
    if (active_ && bindingPending_) {
      if (bindingBatchCount_) {
        if (millis() - responseStartedAt_ >= 15000UL) return failConnection("link_binding_timeout");
      } else if (!mqtt_->busy()) {
        if (!sendDatastreamBinding()) { disconnect(); return; }
      }
    }
    for (uint8_t i = 0; i < kPendingFrameSlots && active_; ++i) {
      if (!platform_.linkWriteBusy()) dispatchPendingFrame();
      if (!platform_.serviceLinkWrite()) {
        connectionAttemptFailed_ = true;
        disconnect();
      }
    }
  }

  void dispatchPendingFrame() {
    // Decode and dispatch only from the board-owned loop. Keep a few frames
    // because the Engine may answer authentication and queue the first
    // configuration frame in the same network turn.
    if (!pendingFrameCount_ || !active_) return;
    const uint8_t slot = pendingFrameHead_;
    const size_t frameLength = pendingFrameLengths_[slot];
    pendingFrameHead_ = static_cast<uint8_t>((pendingFrameHead_ + 1) % kPendingFrameSlots);
    --pendingFrameCount_;
    flova::link::FrameView frame = {};
    if (flova::link::decodeWebSocketBinaryMessage(workspace_->pendingFrames_[slot], frameLength, frame) !=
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
    handleFrame(frame);
    // Configuration decoding uses generated CBOR structs that may be larger
    // than a small Arduino callback stack. Dispatch after handleFrame() has
    // returned and those temporary structs have been released.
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
    draining_ = false;
    const bool hadConnection = active_ || connecting_ || authenticated_ || bootstrap_ ||
                               pendingFrameCount_ != 0 || (mqtt_ && mqtt_->connected());
    active_ = false;
    connecting_ = false;
    transportOpening_ = false;
    authenticated_ = false;
    bindingPending_ = false;
    bindingOffset_ = bindingBatchCount_ = 0;
    bootstrap_ = false;
    pendingFrameCount_ = 0;
    pendingFrameHead_ = 0;
    pendingFrameTail_ = 0;
    pendingCallback_ = false;
    (void)notifyPeer;
    if (hadConnection || !platform_.linkClosed()) platform_.closeLink();
    disconnecting_ = false;
    releaseIdleWorkspace();
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
    if (hadConnection && !dispatching_) platform_.logLinkHeap("Link closed");
#endif
  }

  // Offline configuration reads may borrow the same bounded workspace. Release
  // it before constructing TLS and after the last callback borrow has ended.
  void releaseIdleWorkspace() {
    if (!active_ && !connecting_ && !dispatching_) {
      workspace_.reset();
      mqtt_.reset();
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
  static_assert(sizeof(uintptr_t) > 4 || sizeof(datastream_bind) <= sizeof(FlovaLinkInboundMessage), "Binding encode must fit the existing inbound slot");
  static_assert(sizeof(uintptr_t) > 4 || sizeof(datastream_bound) <= sizeof(FlovaLinkInboundMessage), "Binding decode must fit the existing inbound slot");
  static_assert(sizeof(scheduling_declarations) <= kPayloadBytes,
                "Scheduling declarations must fit the shared bounded codec workspace");
  struct Workspace {
    uint8_t tx_[kTransmitWorkspaceBytes] = {};
    uint8_t pendingFrames_[kPendingFrameSlots][kFrameBytes] = {};
    union {
      FlovaLinkInboundMessage inbound_ = {};
      struct datastream_bind bindingEncodeWorkspace_;
      struct datastream_bound bindingDecodeWorkspace_;
    };
    union {
      struct config_record configurationDecodeWorkspace_ = {};
      char bindingNames_[9][FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1];
      struct scheduling_declarations schedulingWorkspace_;
    };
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
  typedef int (*Encoder)(uint8_t*, size_t, const void*, size_t*);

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

  bool startMqttSession() {
    if (!ensureWorkspace() || !mqtt_.create(platform_)) {
      resourceUnavailable_ = true;
      return false;
    }
    static const char hex[] = "0123456789abcdef";
    char epoch[17] = {};
    for (size_t i = 0; i < 8; ++i) {
      const uint8_t value = entropy_.byte();
      epoch[i * 2] = hex[value >> 4];
      epoch[i * 2 + 1] = hex[value & 15];
    }
    char principal[67] = {};
    char password[65] = {};
    if (bootstrap_) {
      const flova::config::Checksum digest = flova::config::Digest::hash(bootstrapToken_, bootstrapTokenLength_);
      principal[0] = 'b'; principal[1] = '-';
      for (size_t i = 0; i < sizeof(digest.bytes); ++i) {
        principal[2 + i * 2] = hex[digest.bytes[i] >> 4];
        principal[3 + i * 2] = hex[digest.bytes[i] & 15];
      }
      memcpy(password, bootstrapToken_, bootstrapTokenLength_);
    } else {
      char id[37] = {};
      const struct zcbor_string bytes = {deviceId_, sizeof(deviceId_)};
      if (!copyUuidText(id, bytes)) return false;
      snprintf(principal, sizeof(principal), "d-%s", id);
      static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
      uint32_t bits = 0;
      uint8_t available = 0;
      size_t cursor = 0;
      for (size_t i = 0; i < sizeof(secret_); ++i) {
        bits = (bits << 8) | secret_[i];
        available = static_cast<uint8_t>(available + 8);
        while (available >= 6) {
          available = static_cast<uint8_t>(available - 6);
          password[cursor++] = alphabet[(bits >> available) & 63];
        }
      }
      if (available) password[cursor] = alphabet[(bits << (6 - available)) & 63];
    }
    const bool ok = mqtt_->connect(principal, password, epoch, receiveMqttFrame, this);
    memset(password, 0, sizeof(password));
    return ok;
  }

  static bool receiveMqttFrame(void* context, const uint8_t* bytes, size_t length) {
    ArduinoDeviceLink& self = *static_cast<ArduinoDeviceLink*>(context);
    if (!self.workspace_ || !length || length > kFrameBytes || self.pendingFrameCount_ >= kPendingFrameSlots)
      return false;
    const uint8_t slot = self.pendingFrameTail_;
    memcpy(self.workspace_->pendingFrames_[slot], bytes, length);
    self.pendingFrameLengths_[slot] = length;
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
    self.pendingFrameQueuedAtMs_[slot] = millis();
#endif
    self.pendingFrameTail_ = static_cast<uint8_t>((self.pendingFrameTail_ + 1) % kPendingFrameSlots);
    ++self.pendingFrameCount_;
    return true;
  }

  template <typename T>
  bool sendEncoded(uint8_t type, uint64_t messageId, const T& value,
                   int (*encoder)(uint8_t*, size_t, const T*, size_t*),
                   SendFailure* failure = nullptr) {
    if (failure) *failure = SendFailure::None;
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
    const uint32_t startedAt = millis();
#endif
    size_t payloadLength = 0;
    uint8_t* frame = workspace_->tx_;
    if (!mqtt_ || mqtt_->busy())
      return setSendFailure(failure, SendFailure::WriteBusy);
    if (encoder(frame + flova::link::kHeaderBytes, kPayloadBytes, &value,
                &payloadLength) != 0 ||
        !payloadLength || payloadLength > kPayloadBytes)
      return setSendFailure(failure, SendFailure::CborSchema);
    if (!flova::link::validateCanonicalCbor(frame + flova::link::kHeaderBytes,
                                            payloadLength))
      return setSendFailure(failure, SendFailure::CborCanonical);
    if (!flova::link::encodeFrameHeader(frame, kFrameBytes, type, 0, messageId,
                                        payloadLength))
      return setSendFailure(failure, SendFailure::FrameHeader);
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
    const uint32_t encodedAt = millis();
#endif
    if (!mqtt_->publish(frame, flova::link::kHeaderBytes + payloadLength))
      return setSendFailure(failure, SendFailure::TransportSubmit);
    const bool sent = platform_.serviceLinkWrite();
    if (!sent) return setSendFailure(failure, SendFailure::TransportWrite);
#if FLOVA_LINK_PERFORMANCE_LOGGING && FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_TRACE
    FLOVA_SERIAL_PRINTF_TRACE("[flova] MQTT send type=0x%02x id=%llu bytes=%u encode_ms=%lu send_ms=%lu accepted=%u\n",
                  static_cast<unsigned>(type),
                  static_cast<unsigned long long>(messageId),
                  static_cast<unsigned>(flova::link::kHeaderBytes + payloadLength),
                  static_cast<unsigned long>(encodedAt - startedAt),
                  static_cast<unsigned long>(millis() - encodedAt), sent ? 1U : 0U);
#endif
    return sent;
  }

  bool sendAuthentication(SendFailure* failure = nullptr) {
    struct auth value = {};
    value.auth_device_id.value = deviceId_;
    value.auth_device_id.len = sizeof(deviceId_);
    value.auth_secret.value = secret_;
    value.auth_secret.len = sizeof(secret_);
    return sendEncoded(0x01, 0, value, cbor_encode_auth, failure);
  }

  bool sendDatastreamBinding() {
    // Nine maximum-length (48-byte UTF-8) keys plus CBOR metadata fit in
    // the 500-byte payload. Only one request may be outstanding.
    const uint8_t remaining = bindingCount_ - bindingOffset_;
    bindingBatchCount_ = remaining > 9 ? 9 : remaining;
    if (!bindingBatchCount_) return false;
    // Sent before frame dispatch, so the inbound callback slot is idle.
    auto& value = workspace_->bindingEncodeWorkspace_;
    value = {};
    value.datastream_bind_binding_generation = configurationGeneration_;
    value.datastream_bind_binding_keys.datastream_binding_keys_tstr1_48_count = bindingBatchCount_;
    for (uint8_t i = 0; i < bindingBatchCount_; ++i) {
      const char* key = bindingKeys_[bindingOffset_ + i];
      if (bindingKeyReader_) {
        if (!bindingKeyReader_(bindingKeyContext_, bindingOffset_ + i,
                              workspace_->bindingNames_[i], sizeof(workspace_->bindingNames_[i]))) return false;
        key = workspace_->bindingNames_[i];
      }
      const size_t length = strlen(key);
      if (!length || length > FLOVA_MAX_DATASTREAM_KEY_LENGTH) return false;
      value.datastream_bind_binding_keys.datastream_binding_keys_tstr1_48[i].value =
          reinterpret_cast<const uint8_t*>(key);
      value.datastream_bind_binding_keys.datastream_binding_keys_tstr1_48[i].len = length;
    }
    responseStartedAt_ = millis();
    return sendEncoded(0x09, ++bindingRequestId_, value, cbor_encode_datastream_bind);
  }

  bool sendSchedulingDeclarations() {
    if (!schedulingReader_ || schedulingCount_ > 64 || !ensureWorkspace()) return false;
    auto& value = workspace_->schedulingWorkspace_;
    memset(&value, 0, sizeof(value));
    value.scheduling_declarations_scheduling_generation = configurationGeneration_;
    const size_t remaining = schedulingCount_ - schedulingOffset_;
    const size_t count = remaining > 16 ? 16 : remaining;
    value.scheduling_declarations_scheduling_offset = schedulingOffset_;
    value.scheduling_declarations_scheduling_total = schedulingCount_;
    value.scheduling_declarations_scheduling_streams_scheduling_stream_m_count = count;
    for (size_t i = 0; i < count; ++i) {
      uint16_t id = 0;
      flova::Scheduling mode = flova::Scheduling::Disabled;
      if (!schedulingReader_(schedulingContext_, schedulingOffset_ + i, id, mode)) return false;
      value.scheduling_declarations_scheduling_streams_scheduling_stream_m[i].scheduling_stream_scheduling_id = id;
      value.scheduling_declarations_scheduling_streams_scheduling_stream_m[i].scheduling_stream_scheduling_mode = static_cast<uint8_t>(mode);
    }
    return sendEncoded(0x2f, schedulingReportId(), value, cbor_encode_scheduling_declarations);
  }
  uint64_t schedulingReportId() const {
    return UINT64_MAX - 2 - static_cast<uint64_t>(configurationGeneration_) * 5 - schedulingOffset_ / 16;
  }

  bool sendBootstrapAuthentication(SendFailure* failure = nullptr) {
    if (failure) *failure = SendFailure::None;
    struct bootstrap_auth value = {};
    value.bootstrap_auth_bootstrap_token.value = bootstrapToken_;
    value.bootstrap_auth_bootstrap_token.len = bootstrapTokenLength_;
    value.bootstrap_auth_bootstrap_secret.value = bootstrapSecret_;
    value.bootstrap_auth_bootstrap_secret.len = sizeof(bootstrapSecret_);
    if (!setText(value.bootstrap_auth_hardware_id, bootstrapHardwareId_, sizeof(bootstrapHardwareId_)) ||
        !setText(value.bootstrap_auth_firmware_target, bootstrapFirmwareTarget_, sizeof(bootstrapFirmwareTarget_)))
      return setSendFailure(failure, SendFailure::BootstrapFields);
    fillCapabilities(value.bootstrap_auth_bootstrap_capabilities);
    return sendEncoded(0x06, 0, value, cbor_encode_bootstrap_auth, failure);
  }

  void fillCapabilities(struct capabilities& caps) const {
    caps.capabilities_datastream_slots = FLOVA_DATASTREAM_CAPACITY;
    caps.capabilities_input_slots = 0;
    caps.capabilities_output_slots = 0;
    caps.capabilities_command_slots = FLOVA_COMMAND_DEDUP_CAPACITY;
    caps.capabilities_schedule_slots = 0;
    caps.capabilities_manifest_bytes = 0;
    caps.capabilities_history_bytes = 0;
    caps.capabilities_pin_references_present = true;
    caps.capabilities_pin_references.capabilities_pin_references = false;
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    caps.capabilities_offline_guardrail_slots_present = durableGuardrails_;
    caps.capabilities_offline_guardrail_slots.capabilities_offline_guardrail_slots = FLOVA_OFFLINE_GUARDRAIL_CAPACITY;
#endif
  }

  static bool readPin(uint16_t& pin, char (&reference)[65], const pin_reference_r& input) {
    reference[0] = 0;
    if (input.pin_reference_choice == pin_reference_r::pin_reference_uint16_m_c) {
      if (input.pin_reference_uint16_m > UINT16_MAX) return false;
      pin = static_cast<uint16_t>(input.pin_reference_uint16_m);
      return true;
    }
    return readPinText(reference, input.pin_reference_tstr1_64);
  }

  static bool readPin(uint8_t& pin, char (&reference)[65], const system_pin_reference_r& input) {
    reference[0] = 0;
    if (input.system_pin_reference_choice == system_pin_reference_r::system_pin_reference_uint8_m_c) {
      if (input.system_pin_reference_uint8_m > UINT8_MAX) return false;
      pin = static_cast<uint8_t>(input.system_pin_reference_uint8_m);
      return true;
    }
    return readPinText(reference, input.system_pin_reference_tstr1_64);
  }

  static bool readPinText(char (&reference)[65], const zcbor_string& text) {
    if (!text.len || text.len > 64) return false;
    for (size_t i = 0; i < text.len; ++i) {
      const uint8_t c = text.value[i];
      const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
      if (!letter && (i == 0 || !((c >= '0' && c <= '9') || c == '_'))) return false;
      reference[i] = c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
    }
    reference[text.len] = 0;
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
      case SendFailure::CborSchema: error = "bootstrap_auth_cbor_schema"; break;
      case SendFailure::CborCanonical: error = "bootstrap_auth_cbor_canonical"; break;
      case SendFailure::FrameHeader: error = "bootstrap_auth_frame_failed"; break;
      case SendFailure::TransportSubmit: error = "bootstrap_auth_submit_failed"; break;
      case SendFailure::TransportWrite: error = "bootstrap_auth_write_failed"; break;
      case SendFailure::BootstrapFields: error = "bootstrap_auth_fields_failed"; break;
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

  static int encodeLifecycleProbe(uint8_t* output, size_t length, const uint8_t* value, size_t* written) {
    return cbor_encode_ping(output, length, value, written);
  }

  void handleFrame(const flova::link::FrameView& frame) {
    if (frame.messageType == 0x02) {
      struct auth_ok value = {};
      if (decode(frame, value, cbor_decode_auth_ok, cbor_encode_auth_ok)) {
        authenticated_ = true;
        connectionError_[0] = 0;
        lifecycleSupported_ = false;
        lifecycleProbePending_ = true;
        schedulingSupported_ = false;
        schedulingProbePending_ = true;
        settingsDeltaProbePending_ = true;
        schedulingDirty_ = true;
        schedulingSent_ = false;
        schedulingOffset_ = 0;
        bindingPending_ = bindingCount_ != 0;
        bindingOffset_ = bindingBatchCount_ = 0;
      } else {
        failConnection("auth_ok_decode_failed");
      }
      return;
    }
    if (frame.messageType == 0x0a && authenticated_) return handleDatastreamBound(frame);
    if (frame.messageType == 0x03) {
      if (!bootstrap_) setConnectionError("link_auth_rejected");
      connectionAttemptFailed_ = true;
      zcbor_string reason = {};
      if (decode(frame, reason, cbor_decode_auth_error, cbor_encode_auth_error)) {
        FLOVA_SERIAL_PRINTF_ERROR("[flova] Link auth rejected reason=%.*s\n",
                      static_cast<int>(reason.len),
                      reinterpret_cast<const char*>(reason.value));
      } else {
        FLOVA_SERIAL_PRINTLN_ERROR("[flova] Link auth rejected reason=auth_error_decode_failed");
      }
      disconnect();
      return;
    }
    if (frame.messageType == 0x07 && bootstrap_) {
      struct bootstrap_committed value = {};
      if (!decode(frame, value, cbor_decode_bootstrap_committed,
                  cbor_encode_bootstrap_committed)) return disconnect();
      workspace_->inbound_ = FlovaLinkInboundMessage();
      workspace_->inbound_.type = FlovaLinkMessageType::BootstrapCommitted;
      workspace_->inbound_.messageId = frame.messageId;
      copyId(workspace_->inbound_.body.bootstrapCommitted.deviceId, value.bootstrap_committed_committed_device_id);
      workspace_->inbound_.body.bootstrapCommitted.generation = static_cast<uint32_t>(value.bootstrap_committed_committed_generation);
      workspace_->inbound_.body.bootstrapCommitted.serverUtcMs = value.bootstrap_committed_committed_server_utc_ms;
      pendingCallback_ = true;
      return;
    }
    if (frame.messageType == 0x08 && bootstrap_) {
      zcbor_string reason = {};
      if (decode(frame, reason, cbor_decode_bootstrap_error,
                 cbor_encode_bootstrap_error)) {
        copyText(connectionError_, reason);
        bootstrapErrorPending_ = true;
        FLOVA_SERIAL_PRINTF_WARN("[flova] bootstrap error=%.*s\n",
                      static_cast<int>(reason.len),
                      reinterpret_cast<const char*>(reason.value));
      }
      disconnect(false);
      return;
    }
    if (!authenticated_ && !bootstrap_) return;
    if (frame.messageType == 0x2d && authenticated_) {
      // The empty schema is canonical CBOR 0x80. No payload is retained.
      lifecycleSupported_ = frame.payloadLength == 1 && frame.payload[0] == 0x80;
      return;
    }
    if (frame.messageType == 0x2e && authenticated_ && frame.messageId == UINT64_MAX - 1) {
      schedulingSupported_ = frame.payloadLength == 1 && frame.payload[0] == 0x80;
      return;
    }
    if (frame.messageType == 0x20) return handleCommand(frame);
    if (frame.messageType == 0x21) {
      if (schedulingSent_ && frame.messageId == schedulingReportId()) {
        const size_t remaining = schedulingCount_ - schedulingOffset_;
        schedulingOffset_ += remaining > 16 ? 16 : remaining;
        schedulingDirty_ = schedulingOffset_ < schedulingCount_;
        schedulingSent_ = false;
        return;
      }
      // INGESTION_ACK has an empty payload; the frame id identifies the
      // state message being acknowledged.
      workspace_->inbound_ = FlovaLinkInboundMessage();
      workspace_->inbound_.type = FlovaLinkMessageType::Acknowledgement;
      workspace_->inbound_.messageId = frame.messageId;
      workspace_->inbound_.body.acknowledgement.acknowledgedMessageId = frame.messageId;
      pendingCallback_ = true;
      return;
    }
    if (frame.messageType == 0x26) {
      struct flow_control value = {};
      if (!decode(frame, value, cbor_decode_flow_control, cbor_encode_flow_control)) return disconnect();
      workspace_->inbound_ = FlovaLinkInboundMessage();
      workspace_->inbound_.type = FlovaLinkMessageType::FlowControl;
      workspace_->inbound_.messageId = frame.messageId;
      workspace_->inbound_.body.acknowledgement.acknowledgedMessageId = frame.messageId;
      workspace_->inbound_.body.acknowledgement.retryAfterMs = static_cast<uint32_t>(value.flow_control_flow_retry_after_ms);
      copyText(workspace_->inbound_.body.acknowledgement.reasonCode, value.flow_control_flow_reason);
      pendingCallback_ = true;
      return;
    }
    if (frame.messageType == 0x27) {
      zcbor_string reason = {};
      if (!decode(frame, reason, cbor_decode_message_rejected, cbor_encode_message_rejected)) return disconnect();
      workspace_->inbound_ = FlovaLinkInboundMessage();
      workspace_->inbound_.type = FlovaLinkMessageType::Rejection;
      workspace_->inbound_.messageId = frame.messageId;
      workspace_->inbound_.body.acknowledgement.acknowledgedMessageId = frame.messageId;
      copyText(workspace_->inbound_.body.acknowledgement.reasonCode, reason);
      pendingCallback_ = true;
      return;
    }
    if (frame.messageType == 0x23) return handleOta(frame);
    if (frame.messageType == 0x25) return handleTime(frame);
    if (frame.messageType == 0x28 || frame.messageType == 0x29 || frame.messageType == 0x2a)
      return handleConfiguration(frame);
  }

  template <typename T>
  bool decode(const flova::link::FrameView& frame, T& value,
              int (*decoder)(const uint8_t*, size_t, T*, size_t*),
              int (*encoder)(uint8_t*, size_t, const T*, size_t*)) {
    return flova::link::decodeCanonical(frame.payload, frame.payloadLength, value, decoder,
                                        encoder,
                                        workspace_->tx_, kPayloadBytes) == flova::link::CborResult::Complete;
  }

  void handleCommand(const flova::link::FrameView& frame) {
    struct command value = {};
    if (!decode(frame, value, cbor_decode_command, cbor_encode_command) ||
        value.command_id.len != sizeof(deviceId_) ||
        value.command_generation != configurationGeneration_) return disconnect();
    workspace_->inbound_ = FlovaLinkInboundMessage();
    workspace_->inbound_.type = FlovaLinkMessageType::Command;
    workspace_->inbound_.messageId = frame.messageId;
    workspace_->inbound_.body.command.configurationGeneration = static_cast<uint32_t>(value.command_generation);
    workspace_->inbound_.body.command.datastreamId = static_cast<DatastreamId>(value.command_compact_id);
    workspace_->inbound_.body.command.desiredVersion = static_cast<uint32_t>(value.command_desired_version);
    workspace_->inbound_.body.command.expiresAtUtcMs = value.command_expires_at_utc_ms;
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    if (value.command_guardrail_latch_present && !value.command_guardrail_latch) return disconnect();
    workspace_->inbound_.body.command.guardrailLatch = value.command_guardrail_latch;
#else
    if (value.command_guardrail_latch_present) return disconnect();
#endif
    copyId(workspace_->inbound_.body.command.commandId, value.command_id);
    if (!readCorrelation(workspace_->inbound_.body.command.correlationId, value.command_correlation_id) ||
        !readTypedValue(workspace_->inbound_.body.command.value, value.command_typed_value_fields_m)) return disconnect();
    pendingCallback_ = true;
  }

  void handleDatastreamBound(const flova::link::FrameView& frame) {
    // Binding decode borrows the inbound slot, then copies ids before creating the callback.
    auto& value = workspace_->bindingDecodeWorkspace_;
    value = {};
    if (!bindingPending_ || !bindingBatchCount_ || frame.messageId != bindingRequestId_ ||
        !decode(frame, value, cbor_decode_datastream_bound, cbor_encode_datastream_bound) ||
        value.datastream_bound_bound_ids.datastream_bound_ids_compact_id_m_count != bindingBatchCount_ ||
        value.datastream_bound_bound_generation != configurationGeneration_)
      return disconnect();
    for (uint8_t i = 0; i < bindingBatchCount_; ++i) {
      const DatastreamId id = static_cast<DatastreamId>(
          value.datastream_bound_bound_ids.datastream_bound_ids_compact_id_m[i]);
      if (!flovaValidDatastreamId(id)) return disconnect();
      for (uint8_t prior = 0; prior < bindingOffset_ + i; ++prior)
        if (bindingIds_[prior] == id) return disconnect();
      bindingIds_[bindingOffset_ + i] = id;
    }
    bindingOffset_ += bindingBatchCount_;
    bindingBatchCount_ = 0;
    if (bindingOffset_ != bindingCount_) return;
    workspace_->inbound_ = FlovaLinkInboundMessage();
    workspace_->inbound_.type = FlovaLinkMessageType::DatastreamBound;
    workspace_->inbound_.messageId = frame.messageId;
    workspace_->inbound_.body.datastreamBound.generation = configurationGeneration_;
    workspace_->inbound_.body.datastreamBound.count = bindingCount_;
    memcpy(workspace_->inbound_.body.datastreamBound.ids, bindingIds_, bindingCount_ * sizeof(DatastreamId));
    bindingPending_ = false;
    pendingCallback_ = true;
  }

  void handleOta(const flova::link::FrameView& frame) {
    struct ota_desired value = {};
    if (!decode(frame, value, cbor_decode_ota_desired, cbor_encode_ota_desired)) return disconnect();
    workspace_->inbound_ = FlovaLinkInboundMessage();
    workspace_->inbound_.type = FlovaLinkMessageType::OtaOffer;
    workspace_->inbound_.messageId = frame.messageId;
    copyId(workspace_->inbound_.body.otaOffer.installId, value.ota_desired_ota_install_id);
    if (!copyTextBounded(workspace_->inbound_.body.otaOffer.version,
                         sizeof(workspace_->inbound_.body.otaOffer.version),
                         value.ota_desired_ota_version) ||
        !copyTextBounded(workspace_->inbound_.body.otaOffer.url,
                         sizeof(workspace_->inbound_.body.otaOffer.url),
                         value.ota_desired_ota_url))
      return disconnect();
    if (value.ota_desired_ota_target_present)
      if (!copyTextBounded(workspace_->inbound_.body.otaOffer.firmwareTarget,
                           sizeof(workspace_->inbound_.body.otaOffer.firmwareTarget),
                           value.ota_desired_ota_target.ota_desired_ota_target))
        return disconnect();
    if (value.ota_desired_ota_release_id_present)
      copyId(workspace_->inbound_.body.otaOffer.releaseId,
             value.ota_desired_ota_release_id.ota_desired_ota_release_id);
    if (!copyHex(workspace_->inbound_.body.otaOffer.sha256, sizeof(workspace_->inbound_.body.otaOffer.sha256),
                 value.ota_desired_ota_checksum)) return disconnect();
    workspace_->inbound_.body.otaOffer.sizeBytes = static_cast<uint32_t>(value.ota_desired_ota_size);
    pendingCallback_ = true;
  }

  void handleTime(const flova::link::FrameView& frame) {
    struct time_response value = {};
    if (!decode(frame, value, cbor_decode_time_response, cbor_encode_time_response)) return disconnect();
    workspace_->inbound_ = FlovaLinkInboundMessage();
    workspace_->inbound_.type = FlovaLinkMessageType::TimeResponse;
    workspace_->inbound_.messageId = frame.messageId;
    workspace_->inbound_.body.timeResponse.requestId = value.time_response_request_id;
    workspace_->inbound_.body.timeResponse.serverUtcMs = value.time_response_server_utc_ms;
    pendingCallback_ = true;
  }

  void handleConfiguration(const flova::link::FrameView& frame) {
    workspace_->inbound_ = FlovaLinkInboundMessage();
    workspace_->inbound_.type = frame.messageType == 0x28
                        ? FlovaLinkMessageType::ConfigurationBegin
                        : frame.messageType == 0x29
                              ? FlovaLinkMessageType::ConfigurationRecord
                              : FlovaLinkMessageType::ConfigurationEnd;
    workspace_->inbound_.messageId = frame.messageId;
    workspace_->inbound_.body.configuration.messageId = frame.messageId;
    workspace_->inbound_.body.configuration.phase = frame.messageType == 0x28 ? FlovaLinkConfigurationPhase::Begin :
                                       frame.messageType == 0x29 ? FlovaLinkConfigurationPhase::Record :
                                                                  FlovaLinkConfigurationPhase::End;
    size_t encodedLength = 0;
    if (frame.messageType == 0x28) {
      struct config_begin value = {};
      if (!decode(frame, value, cbor_decode_config_begin, cbor_encode_config_begin)) return disconnect();
      workspace_->inbound_.body.configuration.generation = static_cast<uint32_t>(value.config_begin_config_generation);
      workspace_->inbound_.body.configuration.recordCount = static_cast<uint32_t>(value.config_begin_config_record_count);
      workspace_->inbound_.body.configuration.schemaVersion = 1;
      workspace_->inbound_.body.configuration.maximumRecordBytes = flova::config::kMaximumRecordBytes;
      copyBytes(workspace_->inbound_.body.configuration.checksum, value.config_begin_config_checksum);
      workspace_->inbound_.body.configuration.recordLength = 0;
      if (value.config_begin_config_settings_delta_present) {
        const auto& delta = value.config_begin_config_settings_delta;
        workspace_->inbound_.body.configuration.baseGeneration =
            static_cast<uint32_t>(delta.config_begin_config_settings_delta_base_generation);
        workspace_->inbound_.body.configuration.sequence =
            static_cast<uint32_t>(delta.config_begin_config_settings_delta_changed_sequence);
      }
    } else if (frame.messageType == 0x29) {
      memset(&workspace_->configurationDecodeWorkspace_, 0, sizeof(workspace_->configurationDecodeWorkspace_));
      struct config_record& value = workspace_->configurationDecodeWorkspace_;
      if (!decode(frame, value, cbor_decode_config_record, cbor_encode_config_record) ||
          cbor_encode_config_record(workspace_->inbound_.body.configuration.record, FLOVA_LINK_RECORD_BYTES, &value, &encodedLength) != 0 ||
          encodedLength > FLOVA_LINK_RECORD_BYTES) return disconnect();
      workspace_->inbound_.body.configuration.generation = static_cast<uint32_t>(value.config_record_record_generation);
      workspace_->inbound_.body.configuration.sequence = static_cast<uint32_t>(value.config_record_record_sequence);
      // The CBOR union order is an implementation detail. Keep the persisted
      // record kind aligned with the public configuration enum.
      switch (value.config_record_record_body.config_record_body_choice) {
        case config_record_body_r::config_record_body_datastream_record_m_c: workspace_->inbound_.body.configuration.recordType = 0; break;
        case config_record_body_r::config_record_body_system_record_m_c: workspace_->inbound_.body.configuration.recordType = 1; break;
        case config_record_body_r::config_record_body_safety_record_m_c: workspace_->inbound_.body.configuration.recordType = 3; break;
        case config_record_body_r::config_record_body_parameter_record_m_c: workspace_->inbound_.body.configuration.recordType = 5; break;
        default: return disconnect();
      }
      workspace_->inbound_.body.configuration.recordLength = static_cast<uint16_t>(encodedLength);
      // Typed semantic validation belongs to the installer loop, before ACK.
    } else {
      struct config_end value = {};
      if (!decode(frame, value, cbor_decode_config_end, cbor_encode_config_end)) return disconnect();
      workspace_->inbound_.body.configuration.generation = static_cast<uint32_t>(value.config_end_end_generation);
      workspace_->inbound_.body.configuration.recordCount = static_cast<uint32_t>(value.config_end_end_record_count);
      workspace_->inbound_.body.configuration.schemaVersion = 1;
      workspace_->inbound_.body.configuration.maximumRecordBytes = flova::config::kMaximumRecordBytes;
      copyBytes(workspace_->inbound_.body.configuration.checksum, value.config_end_end_checksum);
    }
    pendingCallback_ = true;
  }

  static bool setText(struct zcbor_string& out, const char* value, size_t maxLength) {
    if (!value) return false;
    const size_t length = strnlen(value, maxLength);
    if (length >= maxLength) return false;
    out.value = reinterpret_cast<const uint8_t*>(value);
    out.len = length;
    return true;
  }

  static bool setId(struct zcbor_string& out, const FlovaLinkId& id) {
    if (!id.present) return false;
    out.value = id.bytes;
    out.len = sizeof(id.bytes);
    return true;
  }

  static void copyId(FlovaLinkId& out, const struct zcbor_string& input) {
    out = FlovaLinkId();
    if (input.len == sizeof(out.bytes)) {
      memcpy(out.bytes, input.value, sizeof(out.bytes));
      out.present = true;
    }
  }

  static void copyBytes(uint8_t (&out)[32], const struct zcbor_string& input) {
    memset(out, 0, sizeof(out));
    if (input.len == sizeof(out)) memcpy(out, input.value, sizeof(out));
  }

  static void copyText(char* out, const struct zcbor_string& input) {
    copyTextBounded(out, FLOVA_TEXT_CAPACITY, input);
  }

  static bool copyTextBounded(char* out, size_t capacity,
                              const struct zcbor_string& input) {
    if (!out || capacity < 1 || input.len >= capacity) return false;
    memcpy(out, input.value, input.len);
    out[input.len] = 0;
    return true;
  }

  static bool copyUuidText(char (&out)[37], const struct zcbor_string& input) {
    static const char hex[] = "0123456789abcdef";
    if (input.len != 16) return false;
    size_t cursor = 0;
    for (size_t i = 0; i < 16; ++i) {
      if (i == 4 || i == 6 || i == 8 || i == 10) out[cursor++] = '-';
      out[cursor++] = hex[input.value[i] >> 4];
      out[cursor++] = hex[input.value[i] & 0x0f];
    }
    out[cursor] = 0;
    return true;
  }

  static bool readConfigurationValue(flova::config::Value& out,
                                     const struct typed_value_fields_r& input) {
    switch (input.typed_value_fields_choice) {
      case typed_value_fields_r::typed_value_fields_value_bool_type_l_c:
        out.kind = flova::config::ValueKind::Boolean;
        out.data.boolean = input.typed_value_fields_value_bool_type_l_value_bool;
        return true;
      case typed_value_fields_r::typed_value_fields_value_int_type_l_c:
        out.kind = flova::config::ValueKind::Int64;
        out.data.integer = input.typed_value_fields_value_int_type_l_value_int;
        return true;
      case typed_value_fields_r::typed_value_fields_value_f32_type_l_c:
        out.kind = flova::config::ValueKind::Float32;
        out.data.float32 = input.typed_value_fields_value_f32_type_l_value_f32;
        return true;
      case typed_value_fields_r::typed_value_fields_value_f64_type_l_c:
        out.kind = flova::config::ValueKind::Float64;
        out.data.float64 = input.typed_value_fields_value_f64_type_l_value_f64;
        return true;
      case typed_value_fields_r::typed_value_fields_value_text_type_l_c:
        if (input.typed_value_fields_value_text_type_l_value_text.len >= FLOVA_TEXT_CAPACITY) return false;
        out.kind = flova::config::ValueKind::Text;
        memcpy(out.data.text, input.typed_value_fields_value_text_type_l_value_text.value,
               input.typed_value_fields_value_text_type_l_value_text.len);
        out.data.text[input.typed_value_fields_value_text_type_l_value_text.len] = 0;
        return true;
    }
    return false;
  }

  static bool readConfigurationUnit(flova::config::Unit& out,
                                     const struct config_record_body_r& input) {
    out = flova::config::Unit();
    switch (input.config_record_body_choice) {
      case config_record_body_r::config_record_body_datastream_record_m_c: {
        const datastream_record& source = input.config_record_body_datastream_record_m;
        out.kind = flova::config::UnitKind::Datastream;
        if (source.datastream_record_datastream_compact_id == 0 ||
            source.datastream_record_datastream_compact_id > UINT16_MAX ||
            source.datastream_record_datastream_value_type > 4 ||
            !copyUuidText(out.data.datastream.uuid, source.datastream_record_datastream_uuid) ||
            source.datastream_record_datastream_key.len >= FLOVA_TEXT_CAPACITY) return false;
        out.data.datastream.id = static_cast<DatastreamId>(source.datastream_record_datastream_compact_id);
        out.data.datastream.valueType = static_cast<uint8_t>(source.datastream_record_datastream_value_type);
        out.data.datastream.bluetooth = source.datastream_record_datastream_ble_present &&
            source.datastream_record_datastream_ble.datastream_record_datastream_ble;
        copyText(out.data.datastream.key, source.datastream_record_datastream_key);
        if (source.datastream_record_datastream_minimum_present) {
          if (!readConfigurationValue(out.data.datastream.minimum, source.datastream_record_datastream_minimum.datastream_record_datastream_minimum)) return false;
          out.data.datastream.hasMinimum = true;
        }
        if (source.datastream_record_datastream_maximum_present) {
          if (!readConfigurationValue(out.data.datastream.maximum, source.datastream_record_datastream_maximum.datastream_record_datastream_maximum)) return false;
          out.data.datastream.hasMaximum = true;
        }
        if (source.datastream_record_datastream_default_present) {
          if (!readConfigurationValue(out.data.datastream.defaultValue, source.datastream_record_datastream_default.datastream_record_datastream_default)) return false;
          out.data.datastream.hasDefault = true;
        }
        if (source.datastream_record_datastream_mapping_present) {
          const hardware_mapping& mapping = source.datastream_record_datastream_mapping.datastream_record_datastream_mapping;
          if (mapping.hardware_mapping_mapping_kind > 3) return false;
          out.data.datastream.hasMapping = true;
          out.data.datastream.mapping.kind = static_cast<flova::config::MappingKind>(mapping.hardware_mapping_mapping_kind);
          if (!readPin(out.data.datastream.mapping.pin, out.data.datastream.mapping.pinReference, mapping.hardware_mapping_mapping_pin)) return false;
          out.data.datastream.mapping.hasActiveHigh = mapping.hardware_mapping_mapping_active_high_present;
          out.data.datastream.mapping.activeHigh = mapping.hardware_mapping_mapping_active_high.hardware_mapping_mapping_active_high;
          out.data.datastream.mapping.hasPull = mapping.hardware_mapping_mapping_pull_present;
          out.data.datastream.mapping.pull = static_cast<uint8_t>(mapping.hardware_mapping_mapping_pull.hardware_mapping_mapping_pull);
          out.data.datastream.mapping.hasDebounceMs = mapping.hardware_mapping_mapping_debounce_ms_present;
          out.data.datastream.mapping.debounceMs = static_cast<uint32_t>(mapping.hardware_mapping_mapping_debounce_ms.hardware_mapping_mapping_debounce_ms);
          out.data.datastream.mapping.hasSampleMs = mapping.hardware_mapping_mapping_sample_ms_present;
          out.data.datastream.mapping.sampleMs = static_cast<uint32_t>(mapping.hardware_mapping_mapping_sample_ms.hardware_mapping_mapping_sample_ms);
          out.data.datastream.mapping.hasMinimumOutputMs = mapping.hardware_mapping_mapping_min_output_ms_present;
          out.data.datastream.mapping.minimumOutputMs = static_cast<uint32_t>(mapping.hardware_mapping_mapping_min_output_ms.hardware_mapping_mapping_min_output_ms);
        }
        return true;
      }
      case config_record_body_r::config_record_body_system_record_m_c: {
        const system_record& source = input.config_record_body_system_record_m;
        out.kind = flova::config::UnitKind::System;
        out.data.system.hasHeartbeatMs = source.system_record_system_heartbeat_ms_present;
        out.data.system.heartbeatMs = static_cast<uint32_t>(source.system_record_system_heartbeat_ms.system_record_system_heartbeat_ms);
        out.data.system.hasStatusLedPin = source.system_record_system_status_led_pin_present;
        if (out.data.system.hasStatusLedPin && !readPin(out.data.system.statusLedPin, out.data.system.statusLedPinReference, source.system_record_system_status_led_pin.system_record_system_status_led_pin)) return false;
        out.data.system.hasStatusLedActiveLow = source.system_record_system_status_led_active_low_present;
        out.data.system.statusLedActiveLow = source.system_record_system_status_led_active_low.system_record_system_status_led_active_low;
        out.data.system.hasBatchFlushMs = source.system_record_system_batch_flush_ms_present;
        out.data.system.batchFlushMs = static_cast<uint32_t>(source.system_record_system_batch_flush_ms.system_record_system_batch_flush_ms);
        out.data.system.hasFactoryResetPin = source.system_record_system_factory_reset_pin_present;
        if (out.data.system.hasFactoryResetPin && !readPin(out.data.system.factoryResetPin, out.data.system.factoryResetPinReference, source.system_record_system_factory_reset_pin.system_record_system_factory_reset_pin)) return false;
        out.data.system.hasFactoryResetActiveLow = source.system_record_system_factory_reset_active_low_present;
        out.data.system.factoryResetActiveLow = source.system_record_system_factory_reset_active_low.system_record_system_factory_reset_active_low;
        out.data.system.hasFactoryResetProfile = source.system_record_system_factory_reset_profile_present;
        out.data.system.factoryResetProfile = static_cast<uint8_t>(source.system_record_system_factory_reset_profile.system_record_system_factory_reset_profile);
        out.data.system.hasFactoryResetTapCount = source.system_record_system_factory_reset_tap_count_present;
        out.data.system.factoryResetTapCount = static_cast<uint8_t>(source.system_record_system_factory_reset_tap_count.system_record_system_factory_reset_tap_count);
        out.data.system.hasFactoryResetHoldMs = source.system_record_system_factory_reset_hold_ms_present;
        out.data.system.factoryResetHoldMs = static_cast<uint32_t>(source.system_record_system_factory_reset_hold_ms.system_record_system_factory_reset_hold_ms);
        out.data.system.hasFactoryResetWindowMs = source.system_record_system_factory_reset_window_ms_present;
        out.data.system.factoryResetWindowMs = static_cast<uint32_t>(source.system_record_system_factory_reset_window_ms.system_record_system_factory_reset_window_ms);
        out.data.system.hasFactoryResetDebounceMs = source.system_record_system_factory_reset_debounce_ms_present;
        out.data.system.factoryResetDebounceMs = static_cast<uint32_t>(source.system_record_system_factory_reset_debounce_ms.system_record_system_factory_reset_debounce_ms);
        out.data.system.hasFactoryResetReleaseConfirm = source.system_record_system_factory_reset_release_confirm_present;
        out.data.system.factoryResetReleaseConfirm = source.system_record_system_factory_reset_release_confirm.system_record_system_factory_reset_release_confirm;
        return true;
      }


      case config_record_body_r::config_record_body_safety_record_m_c: {
        const safety_record& source = input.config_record_body_safety_record_m;
        if (source.safety_record_safety_compact_id == 0 || source.safety_record_safety_compact_id > UINT16_MAX || source.safety_record_safety_policy > 9) return false;
        out.kind = flova::config::UnitKind::Safety;
        out.data.safety.datastreamId = static_cast<DatastreamId>(source.safety_record_safety_compact_id);
        out.data.safety.policy = static_cast<flova::config::SafetyPolicy>(source.safety_record_safety_policy);
        if (source.safety_record_safety_minimum_present) {
          if (!readConfigurationValue(out.data.safety.minimum, source.safety_record_safety_minimum.safety_record_safety_minimum)) return false;
          out.data.safety.hasMinimum = true;
        }
        if (source.safety_record_safety_maximum_present) {
          if (!readConfigurationValue(out.data.safety.maximum, source.safety_record_safety_maximum.safety_record_safety_maximum)) return false;
          out.data.safety.hasMaximum = true;
        }
        if (source.safety_record_safety_guard_id_present) {
          const uint64_t guard = source.safety_record_safety_guard_id.safety_record_safety_guard_id;
          if (guard == 0 || guard >= UINT16_MAX) return false;
          out.data.safety.guardId = static_cast<DatastreamId>(guard);
        } else {
          out.data.safety.guardId = FLOVA_INVALID_DATASTREAM_ID;
        }
        out.data.safety.hasTimeoutMs = source.safety_record_safety_timeout_ms_present;
        if (out.data.safety.hasTimeoutMs) {
          const uint64_t timeout = source.safety_record_safety_timeout_ms.safety_record_safety_timeout_ms;
          if (timeout > UINT32_MAX) return false;
          out.data.safety.timeoutMs = static_cast<uint32_t>(timeout);
        }
        if (source.safety_record_safety_safe_value_present) {
          if (!readConfigurationValue(out.data.safety.safeValue, source.safety_record_safety_safe_value.safety_record_safety_safe_value)) return false;
          out.data.safety.hasSafeValue = true;
        }
        if (source.safety_record_safety_guard_max_age_ms_present) {
          const uint64_t age = source.safety_record_safety_guard_max_age_ms.safety_record_safety_guard_max_age_ms;
          if (!age || age > UINT32_MAX) return false;
          out.data.safety.guardMaxAgeMs = static_cast<uint32_t>(age);
        }
        return true;
      }
      case config_record_body_r::config_record_body_parameter_record_m_c: {
        const parameter_record& source = input.config_record_body_parameter_record_m;
        out.kind = flova::config::UnitKind::Parameter;
        if (source.parameter_record_parameter_key.len == 0 ||
            source.parameter_record_parameter_key.len > FLOVA_MAX_DATASTREAM_KEY_LENGTH ||
            source.parameter_record_parameter_value_type > 4)
          return false;
        copyText(out.data.parameter.key, source.parameter_record_parameter_key);
        out.data.parameter.valueType = static_cast<uint8_t>(source.parameter_record_parameter_value_type);
        if (source.parameter_record_parameter_value_present) {
          if (!readConfigurationValue(out.data.parameter.value,
                                      source.parameter_record_parameter_value.parameter_record_parameter_value)) return false;
          out.data.parameter.hasValue = true;
        }
        if (source.parameter_record_parameter_default_present) {
          if (!readConfigurationValue(out.data.parameter.defaultValue,
                                      source.parameter_record_parameter_default.parameter_record_parameter_default)) return false;
          out.data.parameter.hasDefault = true;
        }
        return true;
      }
    }
    return false;
  }

  static bool copyHex(char* out, size_t outSize, const struct zcbor_string& input) {
    static const char hex[] = "0123456789abcdef";
    if (!out || input.len != 32 || outSize < 65) return false;
    for (size_t i = 0; i < input.len; ++i) {
      out[i * 2] = hex[input.value[i] >> 4];
      out[i * 2 + 1] = hex[input.value[i] & 0x0f];
    }
    out[64] = 0;
    return true;
  }

  static bool fillCorrelation(struct correlation_id_r& out, const FlovaLinkId& id) {
    out.correlation_id_choice = id.present ? correlation_id_r::correlation_id_uuid_m_c : correlation_id_r::correlation_id_empty_id_m_c;
    out.correlation_id_uuid_m.value = id.bytes;
    out.correlation_id_uuid_m.len = id.present ? sizeof(id.bytes) : 0;
    return true;
  }

  static bool readCorrelation(FlovaLinkId& out, const struct correlation_id_r& input) {
    out = FlovaLinkId();
    if (input.correlation_id_choice == correlation_id_r::correlation_id_empty_id_m_c) return true;
    if (input.correlation_id_uuid_m.len != sizeof(out.bytes)) return false;
    memcpy(out.bytes, input.correlation_id_uuid_m.value, sizeof(out.bytes));
    out.present = true;
    return true;
  }

  static bool fillTypedValue(struct typed_value_fields_r& out, const FlovaLinkValue& value) {
    switch (value.kind) {
      case FlovaLinkValueKind::Bool:
        out.typed_value_fields_choice = typed_value_fields_r::typed_value_fields_value_bool_type_l_c;
        out.typed_value_fields_value_bool_type_l_value_bool = value.data.boolean;
        return true;
      case FlovaLinkValueKind::Int64:
        out.typed_value_fields_choice = typed_value_fields_r::typed_value_fields_value_int_type_l_c;
        out.typed_value_fields_value_int_type_l_value_int = value.data.integer;
        return true;
      case FlovaLinkValueKind::Float32:
        out.typed_value_fields_choice = typed_value_fields_r::typed_value_fields_value_f32_type_l_c;
        out.typed_value_fields_value_f32_type_l_value_f32 = value.data.float32;
        return true;
      case FlovaLinkValueKind::Float64:
        out.typed_value_fields_choice = typed_value_fields_r::typed_value_fields_value_f64_type_l_c;
        out.typed_value_fields_value_f64_type_l_value_f64 = value.data.float64;
        return true;
      case FlovaLinkValueKind::Text:
        out.typed_value_fields_choice = typed_value_fields_r::typed_value_fields_value_text_type_l_c;
        out.typed_value_fields_value_text_type_l_value_text.value = reinterpret_cast<const uint8_t*>(value.data.text);
        out.typed_value_fields_value_text_type_l_value_text.len = strnlen(value.data.text, sizeof(value.data.text));
        return out.typed_value_fields_value_text_type_l_value_text.len < sizeof(value.data.text);
    }
    return false;
  }

  static bool readTypedValue(FlovaLinkValue& out, const struct typed_value_fields_r& value) {
    out = FlovaLinkValue();
    switch (value.typed_value_fields_choice) {
      case typed_value_fields_r::typed_value_fields_value_bool_type_l_c:
        out.kind = FlovaLinkValueKind::Bool;
        out.data.boolean = value.typed_value_fields_value_bool_type_l_value_bool;
        return true;
      case typed_value_fields_r::typed_value_fields_value_int_type_l_c:
        out.kind = FlovaLinkValueKind::Int64;
        out.data.integer = value.typed_value_fields_value_int_type_l_value_int;
        return true;
      case typed_value_fields_r::typed_value_fields_value_f32_type_l_c:
        out.kind = FlovaLinkValueKind::Float32;
        out.data.float32 = value.typed_value_fields_value_f32_type_l_value_f32;
        return true;
      case typed_value_fields_r::typed_value_fields_value_f64_type_l_c:
        out.kind = FlovaLinkValueKind::Float64;
        out.data.float64 = value.typed_value_fields_value_f64_type_l_value_f64;
        return true;
      case typed_value_fields_r::typed_value_fields_value_text_type_l_c:
        if (value.typed_value_fields_value_text_type_l_value_text.len >= sizeof(out.data.text)) return false;
        out.kind = FlovaLinkValueKind::Text;
        memcpy(out.data.text, value.typed_value_fields_value_text_type_l_value_text.value,
               value.typed_value_fields_value_text_type_l_value_text.len);
        out.data.text[value.typed_value_fields_value_text_type_l_value_text.len] = 0;
        return true;
    }
    return false;
  }

  static bool parseUuid(const char* text, uint8_t (&out)[16]) {
    if (!text || strlen(text) != 36) return false;
    uint8_t index = 0;
    bool high = true;
    uint8_t nibble = 0;
    for (uint8_t i = 0; i < 36; ++i) {
      if (text[i] == '-') continue;
      const char c = text[i];
      const int value = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
      if (value < 0 || index >= 16) return false;
      if (high) nibble = static_cast<uint8_t>(value << 4);
      else out[index++] = static_cast<uint8_t>(nibble | value);
      high = !high;
    }
    return index == 16 && high;
  }

  static bool decodeSecret(const char* text, uint8_t (&out)[32]) {
    if (!text) return false;
    const size_t length = strlen(text);
    uint32_t bits = 0;
    uint8_t available = 0;
    uint8_t output = 0;
    for (size_t i = 0; i < length; ++i) {
      const char c = text[i];
      const int value = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '-' ? 62 : c == '_' ? 63 : -1;
      if (value < 0) return false;
      bits = (bits << 6) | static_cast<uint32_t>(value);
      available = static_cast<uint8_t>(available + 6);
      while (available >= 8) {
        available = static_cast<uint8_t>(available - 8);
        if (output >= sizeof(out)) return false;
        out[output++] = static_cast<uint8_t>(bits >> available);
      }
    }
    return output == sizeof(out);
  }

  static bool copyToken(const char* text, uint8_t (&out)[64], size_t& length) {
    if (!text) return false;
    length = strlen(text);
    if (length < 32 || length > sizeof(out)) return false;
    memcpy(out, text, length);
    return true;
  }

  static bool copyBounded(const char* input, char* output, size_t capacity) {
    if (!input || !output || !capacity) return false;
    const size_t length = strnlen(input, capacity);
    if (length >= capacity) return false;
    memcpy(output, input, length + 1);
    return true;
  }

  bool parseUrl(const char* url) {
    if (strncmp(url, "mqtts://", 8) != 0) return false;
    const char* authority = url + 8;
    const char* slash = strchr(authority, '/');
    if (slash && strcmp(slash, "/")) return false;
    const size_t authorityLength = slash ? static_cast<size_t>(slash - authority) : strlen(authority);
    if (!authorityLength || authorityLength >= sizeof(host_)) return false;
    const char* colon = static_cast<const char*>(memchr(authority, ':', authorityLength));
    const size_t hostLength = colon ? static_cast<size_t>(colon - authority) : authorityLength;
    if (!hostLength || hostLength >= sizeof(host_)) return false;
    for (size_t i = 0; i < hostLength; ++i) {
      const uint8_t character = static_cast<uint8_t>(authority[i]);
      if (character < 0x21 || character == 0x7F || authority[i] == '/' ||
          authority[i] == '?' || authority[i] == '#' || authority[i] == '@')
        return false;
    }
    if (colon && static_cast<size_t>(colon - authority) + 1 >= authorityLength) return false;
    if (colon && memchr(colon + 1, ':', authorityLength - hostLength - 1)) return false;
    if (colon) {
      uint32_t parsedPort = 0;
      for (const char* cursor = colon + 1; cursor < authority + authorityLength; ++cursor) {
        if (*cursor < '0' || *cursor > '9') return false;
        parsedPort = parsedPort * 10 + static_cast<uint32_t>(*cursor - '0');
        if (parsedPort > 65535) return false;
      }
      if (!parsedPort) return false;
      port_ = static_cast<uint16_t>(parsedPort);
    } else {
      port_ = 8883;
    }
    // Publish only the validated endpoint; reconnect never borrows the URL.
    memcpy(host_, authority, hostLength);
    host_[hostLength] = 0;
    return true;
  }

  char host_[kUrlBytes] = {};
  uint16_t port_ = 8883;
  bool active_ = false;
  bool connecting_ = false;
  bool transportOpening_ = false;
  bool authenticated_ = false;
  bool bootstrap_ = false;
  FlovaArduinoPlatform& platform_;
  FlovaEntropySource& entropy_;
  FlovaPhaseStorage<FlovaMqtt> mqtt_;
  bool identityValid_ = false;
  uint8_t deviceId_[16] = {};
  uint8_t secret_[32] = {};
  uint8_t bootstrapToken_[64] = {};
  size_t bootstrapTokenLength_ = 0;
  uint8_t bootstrapSecret_[32] = {};
  char connectionError_[FLOVA_TEXT_CAPACITY] = {};
  char bootstrapHardwareId_[97] = {};
  char bootstrapFirmwareTarget_[65] = {};
  flova::SchedulingReader schedulingReader_ = nullptr;
  void* schedulingContext_ = nullptr;
  size_t schedulingCount_ = 0;
  size_t schedulingOffset_ = 0;
  bool schedulingSupported_ = false, schedulingProbePending_ = false;
  bool settingsDeltaProbePending_ = false;
  bool schedulingDirty_ = true, schedulingSent_ = false;
  uint32_t schedulingSentAt_ = 0;
  const char* bindingKeys_[kMaximumDatastreamBindings] = {};
  uint8_t bindingCount_ = 0;
  bool bindingPending_ = false;
  uint8_t bindingOffset_ = 0;
  uint8_t bindingBatchCount_ = 0;
  uint32_t responseStartedAt_ = 0;  // Opening, authentication and binding are sequential.
  uint64_t bindingRequestId_ = 0;
  DatastreamId bindingIds_[kMaximumDatastreamBindings] = {};
  uint32_t configurationGeneration_ = 0;
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
  bool durableGuardrails_ = false;
#endif
  bool lifecycleSupported_ = false;
  bool lifecycleProbePending_ = false;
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
  flova::DatastreamKeyReader bindingKeyReader_ = nullptr;
  void* bindingKeyContext_ = nullptr;

};
