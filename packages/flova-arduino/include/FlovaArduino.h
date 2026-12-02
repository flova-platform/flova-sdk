#pragma once

#include <FlovaFlashLog.h>

// Advanced Arduino composition entry point. Most applications should include
// FlovaEsp32.h or FlovaEsp8266.h instead. This
// header intentionally exposes FlovaClient and the bounded service seams for
// applications that supply their own Link or provisioning adapter.

#include <stddef.h>
#include <FlovaPhaseStorage.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <FlovaDevice.h>
#include <FlovaLifecycleLog.h>
#include <FlovaLinkCbor.h>
#include "FlovaSdkVersion.h"
#include <FlovaConfiguration.h>
#include <FlovaClientLink.h>
#include <FlovaArduinoPlatform.h>
#include <FlovaProvisioningHandoff.h>
#include <FlovaWifiProvisioning.h>
#include <FlovaLinkConfigurationStorage.h>
#include <FlovaHardware.h>
#include "adapters/ArduinoFlovaServices.h"
#include "FlovaProvisioningAdapter.h"
#include "FlovaManagedClaim.h"
#include "FlovaRuntimeServices.h"
#include "FlovaRetryBackoff.h"
#include "FlovaConfigurationActivation.h"

#ifndef FLOVA_FIRMWARE_VERSION
#define FLOVA_FIRMWARE_VERSION FLOVA_VERSION
#endif

#include "FlovaFirmwareMetadata.h"
#include "FlovaStartup.h"

enum class FlovaLifecycle : uint8_t {
  Idle,
  AwaitingProvisioning,
  Setup,
  WaitingForNetwork,
  Backoff,
  RestoringConfiguration,
  Bootstrapping,
  RestartRequired,
  RestartScheduled,
  Runtime,
  Failed,
};

// Board code owns the actual power state. This status only reports whether
// Flova has safely quiesced its Link work before that board shuts down.
enum class FlovaPowerDownStatus : uint8_t {
  Busy,
  Draining,
  Ready,
  Failed,
};

enum class FlovaRestartReason : uint8_t {
  None,
  ConfigurationActivation,
  OtaActivation,
  ResourceRecovery,
  ProvisioningRecovery,
  FactoryReset,
};

typedef void (*FlovaRestartHandler)(void* context, FlovaRestartReason reason);

enum class FlovaStatusEventKind : uint8_t {
  LifecycleChanged,
  NetworkChanged,
  LinkChanged,
  ReadyChanged,
  ConfigurationChanged,
  ErrorChanged,
  MaintenanceChanged,
};

struct FlovaStatusSnapshot {
  FlovaLifecycle lifecycle;
  bool networkConnected;
  bool tlsReady;
  bool linkConnected;
  bool runtimeReady;
  bool ready;
  bool maintenance;
  FlovaRestartReason restartReason;
  uint32_t configurationGeneration;
  char errorCode[FLOVA_LINK_TEXT_BYTES];
};

struct FlovaStatusEvent {
  FlovaStatusEventKind kind;
  FlovaStatusSnapshot previous;
  FlovaStatusSnapshot current;
};

typedef void (*FlovaStatusListener)(void* context,
                                    const FlovaStatusEvent& event);
#if defined(FLOVA_EXTERNAL_CONFIGURATION_ENABLED)
typedef void (*FlovaConfigurationReportHandler)(
    void* context, const FlovaLinkConfigurationReport& report);
#endif

// Internal Arduino orchestration. Board packages expose the public API.
class FlovaClient {
  struct ProvisioningConfig {
    const char* hardwareId;
    const char* firmwareTarget;
  };

 public:
  FlovaClient(FlovaClientLink& link, FlovaProvisioningAdapter& provisioning,
              FlovaNetworkRuntime& network,
              FlovaTlsClockBootstrap& tlsClock,
              FlovaBoardIdentity& identity, flova::Storage& storage,
              flova::Clock& clock, flova::Logger& logger,
              FlovaEntropySource& entropy, flova::Hardware& hardware)
      : provisioningConfig_{nullptr, nullptr},
        link_(link), provisioning_(provisioning), network_(network),
        tlsClock_(tlsClock), identity_(identity),
        storage_(storage), clock_(clock), logger_(logger), entropy_(entropy),
        configurationStorage_(storage_, kMaximumConfigurationRecords),
        hardware_(hardware), device_(link_, storage_, clock_, logger_) {
    hardware_.attach(device_);
    hardware_.setFactoryResetHandler(handlePhysicalFactoryReset, this);
    device_.setFactoryResetHandler(handleFactoryResetCommand, this);
    link_.setHandshakeHandlers(pauseForHandshake, resumeAfterHandshake, this);
  }

  ~FlovaClient() {
    device_.detachLink();
    link_.setHandshakeHandlers(nullptr, nullptr, nullptr);
    provisioning_.clearHandler();
    hardware_.setFactoryResetHandler(nullptr, nullptr);
    hardware_.detach(device_);
  }

  bool begin(bool allowProvisioning = false) {
#if defined(FLOVA_OTA_METADATA_ENABLED)
    flovaFirmwareMetadataRuntimePointer = flovaFirmwareMetadata;
#endif
    if (lifecycle_ != FlovaLifecycle::Idle) return false;
    uint64_t bootId = 0;
    for (size_t i = 0; i < sizeof(bootId); ++i) bootId = (bootId << 8) | entropy_.byte();
    lifecycleLog_.begin(bootId);
    lifecycleLog_.append(0, identity_.resetReason(), 0, clock_.milliseconds());
    captureStatus(statusEventWorkspace_.previous);
    statusSnapshotValid_ = true;
    flovaPrintStartup();
    managedProvisioning_ = allowProvisioning;
    pending_.lastError[0] = 0;
    if (!beginStorage()) {
      setLastError("storage_begin_failed");
      FLOVA_LOG_ERROR(logger_, "[flova] lifecycle failed reason=storage_begin_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    link_.setDurableGuardrails(storage_.info().persistent);
#endif
    if (!restoreRejectedConfiguration()) {
      hardware_.failSafe();
      writeError("configuration_recovery_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    if (!ensureConfigurationMemory()) return false;
    prepareProvisioningIdentity();
    if (!validFirmwareTarget(provisioningConfig_.firmwareTarget)) {
      setLastError("invalid_firmware_target");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    if (!provisioning_.begin(handleProvisioning, this)) {
      writeError("board_begin_failed");
      FLOVA_LOG_ERROR(logger_, "[flova] lifecycle failed reason=board_begin_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }

    memset(validationWorkspace(), 0, kValidationBytes);
    const bool hasConfiguration =
        storage_.read("config", &configurationMemory_->image,
                      sizeof(configurationMemory_->image)) &&
        flova::verifyConfigurationImage(configurationMemory_->image);
    const bool hasPending = ManagedClaim::read(storage_, pending_);
    memset(&otaPendingRecord_, 0, sizeof(otaPendingRecord_));
    otaPendingRecordValid_ =
        storage_.read("ota_pending", &otaPendingRecord_, sizeof(otaPendingRecord_)) &&
        otaPendingRecord_.magic == kOtaPendingMagic &&
        otaPendingRecord_.installId.present && otaPendingRecord_.releaseId.present &&
        otaPendingRecord_.version[0];
    otaActivationFailurePending_ =
        otaPendingRecordValid_ && strcmp(otaPendingRecord_.version, FLOVA_FIRMWARE_VERSION) != 0;
    otaBootState_ = link_.otaBootState();
    otaRollbackReason_[0] = 0;
    if (otaActivationFailurePending_) {
      otaBootState_ = FlovaOtaBootState::RolledBack;
      copy(otaRollbackReason_, "ota_activation_failed");
    }

    if (hasConfiguration) FLOVA_LOG_INFO(logger_, "[flova] stored configuration accepted");
    else FLOVA_LOG_INFO(logger_, "[flova] stored configuration absent_or_invalid");

    if (hasPending && !hasConfiguration) return startManagedClaim(ClaimStart::BootResume);

    if (hasConfiguration) {
      configurationMemory_->runtime = configurationMemory_->image.configuration;
      startConfigurationRestore(ConfigurationWorkMode::BootRestore);
      return true;
    }

    return managedProvisioning_ ? beginSetup() : awaitProvisioning();
  }

  bool setFirmwareTarget(const char* target) {
    if (lifecycle_ != FlovaLifecycle::Idle || !validFirmwareTarget(target) ||
        !copy(firmwareTargetWorkspace_, target)) {
      setLastError("invalid_firmware_target");
      return false;
    }
    provisioningConfig_.firmwareTarget = firmwareTargetWorkspace_;
    return true;
  }

  void run() {
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    device_.serviceOfflineGuardrails();
#endif
    hardware_.serviceActuators(link_.connected() && network_.connected() && !link_.applicationPaused());
    runLifecycle();
    dispatchStatusChanges();
    if (liveConfiguration_ == LiveConfiguration::Idle) {
      drainLifecycleLog();
      drainLogEvent();
    }
  }

#if defined(FLOVA_EXTERNAL_CONFIGURATION_ENABLED)
  bool beginExternalConfiguration() {
    if (!beginStorage() || !ensureConfigurationMemory()) return false;
    externalConfigurationMode_ = true;
    return true;
  }

  bool queueExternalConfiguration(
      const FlovaLinkConfigurationRecord& record) {
    if (!externalConfigurationMode_ || externalConfigurationPending_) return false;
    externalConfigurationRecord_ = record;
    externalConfigurationPending_ = true;
    return true;
  }

  void runExternalConfiguration() {
    if (!externalConfigurationMode_) return;
    if (!configurationMemory_ && !ensureConfigurationMemory()) return;
    if (configurationWork_.mode != ConfigurationWorkMode::None) {
      stepConfigurationWork();
      return;
    }
    if (externalConfigurationPending_) drainConfiguration(false);
  }

  void setExternalConfigurationReportHandler(
      FlovaConfigurationReportHandler handler, void* context = nullptr) {
    externalConfigurationReportHandler_ = handler;
    externalConfigurationReportContext_ = context;
  }
#endif

 private:
  void runLifecycle() {
    const bool setupLifecycle = lifecycle_ == FlovaLifecycle::Setup ||
                                lifecycle_ == FlovaLifecycle::AwaitingProvisioning;
    if (setupLifecycle || provisioningDuringNetworkStart_)
      provisioning_.loop();
    network_.loop();
    tlsClock_.loop(network_.connected() && !provisioningDuringNetworkStart_ && !networkSetup_);
    if ((setupLifecycle || provisioningDuringNetworkStart_) && handoffAccepted_) {
      handoffAccepted_ = false;
      startManagedClaim(ClaimStart::LiveHandoff);
      return;
    }
    if (setupLifecycle) return;
    if (lifecycle_ == FlovaLifecycle::RestartRequired ||
        lifecycle_ == FlovaLifecycle::RestartScheduled ||
        lifecycle_ == FlovaLifecycle::Failed || lifecycle_ == FlovaLifecycle::Idle) return;

    if (lifecycle_ == FlovaLifecycle::RestoringConfiguration) {
      stepConfigurationWork();
      return;
    }

    if (lifecycle_ == FlovaLifecycle::Backoff) {
      if (static_cast<int32_t>(millis() - bootstrapRetryAt_) < 0) return;
      if (provisioningDuringNetworkStart_ && !network_.connected() &&
          !network_.begin()) {
        failBootstrap("network_start_failed");
        return;
      }
      lifecycle_ = FlovaLifecycle::WaitingForNetwork;
      bootstrapStartedAt_ = millis();
    }
    if (lifecycle_ == FlovaLifecycle::WaitingForNetwork) {
      if (pending_.handoff.token[0]) {
        if (millis() - bootstrapStartedAt_ >= kBootstrapTimeoutMs) {
          failBootstrap(network_.connected() ? "clock_sync_failed"
                                             : network_.connectionError());
          return;
        }
        if (!network_.connected()) return;
        if (provisioningDuringNetworkStart_) {
          if (!provisioning_.stopProvisioning()) {
            failBootstrap("provisioning_stop_failed");
            return;
          }
          provisioningDuringNetworkStart_ = false;
          bootstrapBackoff_.reset();
          // SoftAP shutdown is asynchronous. Return to the board loop before
          // beginning NTP or TLS work; STA is already associated.
          bootstrapStartedAt_ = millis();
          return;
        }
        if (!tlsClock_.ready()) return;
        releaseConfigurationMemory();
        if (!link_.beginBootstrap(pending_.handoff.linkUrl, pending_.handoff.token,
                                  provisioningConfig_.hardwareId,
                                  provisioningConfig_.firmwareTarget,
                                  pending_.handoff.linkSecret)) {
          if (link_.resourceRecoveryRequired()) {
            failBootstrap("resource_unavailable");
            return;
          }
          failBootstrap("bootstrap_start_failed");
          return;
        }
        lifecycle_ = FlovaLifecycle::Bootstrapping;
        bootstrapStartedAt_ = millis();
        return;
      }
      if (!network_.connected() || !tlsClock_.ready()) return;
      beginDeviceRuntime();
      return;
    }

    if (lifecycle_ == FlovaLifecycle::Bootstrapping) {
      link_.pollBootstrap();
      if (configurationWork_.mode != ConfigurationWorkMode::None) {
        stepConfigurationWork();
        return;
      }
      drainConfiguration(true);
      FlovaLinkBootstrapCommitted committed = {};
      if (link_.takeBootstrapCommitted(committed)) {
        if (!configurationCommittedGeneration_ ||
            committed.generation != configurationCommittedGeneration_) {
          failBootstrap("configuration_not_committed");
          return;
        }
        completeBootstrap(committed);
        return;
      }
      char error[flova::kProvisioningErrorBytes] = {};
      if (link_.takeBootstrapError(error, sizeof(error))) {
        failBootstrap(error[0] ? error : "bootstrap_rejected");
        return;
      }
      if (millis() - bootstrapStartedAt_ >= kBootstrapTimeoutMs) {
        failBootstrap("bootstrap_timeout");
      }
      return;
    }

    if (lifecycle_ == FlovaLifecycle::Runtime) {
      if (configurationActivation_.active()) {
        if (configurationActivation_.run(link_, configurationReportWorkspace_, millis())) {
          if (configurationActivation_.failed())
            FLOVA_LOG_WARN(logger_, "[flova] configuration ACK drain failed; report active generation after restart");
          requestRestart(FlovaRestartReason::ConfigurationActivation);
        }
        return;
      }
      if (otaDraining_) { finishOta(); return; }
      if (networkSetupDraining_) {
        device_.run(); // Poll the bounded transport maintenance drain.
        if (!link_.maintenanceReady()) return;
        if (link_.maintenanceFailed()) {
          link_.endMaintenance();
          networkSetupDraining_ = networkSetup_ = false;
          setLastError("network_setup_drain_failed");
          return;
        }
        link_.setConnectionAllowed(false);
        link_.endMaintenance();
        networkSetupDraining_ = false;
      }
      link_.setConnectionAllowed(!networkSetup_ && network_.connected() && tlsClock_.ready());
      serviceLiveConfiguration(!networkSetup_ && network_.connected() && tlsClock_.ready());
      retryConfigurationAck();
      hardware_.setConnected(link_.connected());
      if (!link_.applicationPaused()) hardware_.run();
      if (lifecycle_ != FlovaLifecycle::Runtime) return;
      device_.runLoop(liveConfiguration_ == LiveConfiguration::Idle && !configurationAckPending_);
      hardware_.serviceActuators(link_.connected() && !link_.applicationPaused());
      if (factoryResetRequestedAt_ &&
          (!device_.commandResultPending(factoryResetCommandId_) ||
           millis() - factoryResetRequestedAt_ >= kFactoryResetAckGraceMs)) {
        factoryReset();
        return;
      }
      if (configurationWork_.mode != ConfigurationWorkMode::None) {
        stepConfigurationWork();
        return;
      }
      if (networkSetup_ || liveConfiguration_ != LiveConfiguration::Idle) return;
      drainConfiguration(false);
      if (configurationActivation_.active() || liveConfiguration_ != LiveConfiguration::Idle ||
          configurationAckPending_) return;
      processOta();
      if (otaDraining_) return;
      serviceOtaBoot();
      reportRuntimeStatus();
    }
  }

 public:
  // Board-owned network replacement: never remove Flova configuration.
  bool beginNetworkSetup() {
    if (networkSetup_ || lifecycle_ != FlovaLifecycle::Runtime ||
        configurationMemory_ || configurationTransferActive_ ||
        configurationWork_.mode != ConfigurationWorkMode::None ||
        configurationActivation_.active() || liveConfiguration_ != LiveConfiguration::Idle ||
        otaDraining_ || otaInstallPending_ ||
        otaResultPending_ || factoryResetRequestedAt_ || powerDownDraining_ ||
        powerDownReady_ || device_.commandResultsPending()) return false;
    setLastError("");
    networkSetup_ = networkSetupDraining_ = true;
    link_.beginMaintenance();
    return true;
  }
  bool networkSetupReady() const { return networkSetup_ && !networkSetupDraining_; }
  bool networkSetupActive() const { return networkSetup_; }
  void endNetworkSetup() {
    if (networkSetupDraining_) link_.endMaintenance();
    networkSetup_ = networkSetupDraining_ = false;
  }

  bool startProvisioning() {
    if (networkSetup_) return false;
    link_.disconnect();
    if (!storage_.remove("config") || !ManagedClaim::discard(storage_) ||
        !storage_.remove("prov_error") || !storage_.remove("ota_pending")) {
      writeError("storage_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    otaPendingRecordValid_ = false;
    otaActivationFailurePending_ = false;
    releaseConfigurationMemory();
    memset(&pending_, 0, sizeof(pending_));
    configurationVerifiedGeneration_ = 0;
    configurationCommittedGeneration_ = 0;
    liveConfiguration_ = LiveConfiguration::Idle;
    runtimeReported_ = false;
    if (managedProvisioning_) return provisioningFallback();
    awaitProvisioning();
    return true;
  }

  FlovaProvisioningResponse provision(const flova::ProvisioningHandoff& input) {
    if (lifecycle_ != FlovaLifecycle::Setup &&
        lifecycle_ != FlovaLifecycle::AwaitingProvisioning &&
        !provisioningDuringNetworkStart_)
      return FlovaProvisioningResponse::Invalid;
    const FlovaProvisioningResponse result = acceptProvisioning(input);
    if (result == FlovaProvisioningResponse::Accepted) handoffAccepted_ = true;
    return result;
  }

  bool provisioning() const {
    return lifecycle_ == FlovaLifecycle::Setup ||
           lifecycle_ == FlovaLifecycle::AwaitingProvisioning ||
           pending_.handoff.token[0];
  }
  const char* lastError() const { return pending_.lastError; }
  FlovaLifecycle lifecycle() const { return lifecycle_; }
  bool connected() const { return link_.connected(); }
  bool networkConnected() const { return network_.connected(); }
  bool tlsReady() const { return tlsClock_.ready(); }
  bool runtimeReady() const { return lifecycle_ == FlovaLifecycle::Runtime; }
  bool ready() const { return lifecycle_ == FlovaLifecycle::Runtime && device_.ready(); }
  FlovaPowerDownStatus prepareForPowerDown() {
    if (powerDownReady_) return FlovaPowerDownStatus::Ready;
    if (!powerDownDraining_) {
      if (networkSetup_ || !ready() || configurationMemory_ || configurationTransferActive_ ||
          configurationWork_.mode != ConfigurationWorkMode::None ||
          configurationActivation_.active() || liveConfiguration_ != LiveConfiguration::Idle || otaDraining_ ||
          otaResultPending_ || factoryResetRequestedAt_)
        return FlovaPowerDownStatus::Busy;
      // Maintenance pauses application work and uses the existing bounded
      // transport drain. The board may enter its own power state only after
      // this method reports Ready.
      link_.beginMaintenance();
      powerDownDraining_ = true;
    }
    if (!link_.maintenanceReady()) return FlovaPowerDownStatus::Draining;
    if (link_.maintenanceFailed() || !device_.flushPersistence()) {
      link_.endMaintenance();
      powerDownDraining_ = false;
      return FlovaPowerDownStatus::Failed;
    }
    powerDownDraining_ = false;
    powerDownReady_ = true;
    return FlovaPowerDownStatus::Ready;
  }
  const flova::Diagnostics& diagnostics() const { return device_.diagnostics(); }
  flova::Device& device() { return device_; }
  void status(FlovaStatusSnapshot& output) const { captureStatus(output); }
  void setStatusListener(FlovaStatusListener listener,
                         void* context = nullptr) {
    statusListener_ = listener;
    statusContext_ = context;
  }
  void setRestartHandler(FlovaRestartHandler handler, void* context = nullptr) {
    restartHandler_ = handler;
    restartContext_ = context;
  }
  void setOtaEnabled(bool enabled) { otaEnabled_ = enabled; }
  void setOtaProfile(FlovaOtaStrategy strategy, const char* bootLayoutVersion,
                     bool rollbackCapable) {
    link_.setOtaProfile(strategy, bootLayoutVersion, rollbackCapable);
  }
  bool restartRequired() const {
    return lifecycle_ == FlovaLifecycle::RestartRequired ||
           lifecycle_ == FlovaLifecycle::RestartScheduled;
  }
  FlovaRestartReason restartReason() const { return restartReason_; }

  // Erases Flova runtime/provisioning state. Custom application storage and
  // application-owned network credentials remain outside this boundary.
  bool factoryReset() {
    if (networkSetup_) return false;
    if (!network_.stop() || !network_.clearCredentials()) return false;
    link_.disconnect();
    hardware_.failSafe();
    if (!storage_.clear()) return false;
    factoryResetRequestedAt_ = 0;
    factoryResetCommandId_[0] = 0;
    requestRestart(FlovaRestartReason::FactoryReset);
    return true;
  }

  template <typename T>
  flova::Datastream<T> datastream(const char* key) { return device_.datastream<T>(key); }

  template <typename T>
  flova::Datastream<T> stream(const char* key) { return device_.datastream<T>(key); }
  template <typename T>
  flova::Setting<T> setting(const char* key, const T& defaultValue) {
    return device_.setting<T>(key, defaultValue);
  }

  // Called from the application loop, not an ISR. Success means queued in RAM.
  bool logEvent(const char* code, const char* message = "") {
    if (lifecycle_ == FlovaLifecycle::Idle || lifecycle_ == FlovaLifecycle::Failed ||
        logEvent_.messageId || !code || !message) return false;
    const size_t codeLength = strnlen(code, sizeof(logEvent_.code));
    const size_t messageLength = strnlen(message, sizeof(logEvent_.message));
    if (!codeLength || codeLength == sizeof(logEvent_.code) ||
        messageLength == sizeof(logEvent_.message) || code[0] < 'a' || code[0] > 'z') return false;
    for (size_t i = 1; i < codeLength; ++i) {
      const char c = code[i];
      if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '_') return false;
    }
    if (!flova::link::detail::validUtf8(reinterpret_cast<const uint8_t*>(message), messageLength))
      return false;
    memcpy(logEvent_.code, code, codeLength + 1);
    memcpy(logEvent_.message, message, messageLength + 1);
    logEvent_.bootId = lifecycleLog_.bootId();
    logEvent_.sequence = lifecycleLog_.nextSequence();
    logEvent_.messageId = nextControlMessageId();
    return true;
  }

 private:
  void captureStatus(FlovaStatusSnapshot& output) const {
    output.lifecycle = lifecycle_;
    output.maintenance = link_.maintenanceActive();
    output.networkConnected = network_.connected();
    output.tlsReady = tlsClock_.ready();
    output.linkConnected = link_.connected();
    output.runtimeReady = lifecycle_ == FlovaLifecycle::Runtime;
    output.ready = output.runtimeReady && device_.ready();
    output.restartReason = restartReason_;
    output.configurationGeneration = activeConfigurationGeneration_;
    strncpy(output.errorCode, pending_.lastError,
            sizeof(output.errorCode) - 1);
    output.errorCode[sizeof(output.errorCode) - 1] = 0;
  }

  void dispatchStatusChanges() {
    captureStatus(statusEventWorkspace_.current);
    if (!statusSnapshotValid_) {
      statusEventWorkspace_.previous = statusEventWorkspace_.current;
      statusSnapshotValid_ = true;
      return;
    }
    if (statusEventWorkspace_.previous.maintenance != statusEventWorkspace_.current.maintenance)
      dispatchStatusEvent(FlovaStatusEventKind::MaintenanceChanged);
    if (statusEventWorkspace_.previous.lifecycle != statusEventWorkspace_.current.lifecycle)
      dispatchStatusEvent(FlovaStatusEventKind::LifecycleChanged);
    if (statusEventWorkspace_.previous.networkConnected != statusEventWorkspace_.current.networkConnected ||
        statusEventWorkspace_.previous.tlsReady != statusEventWorkspace_.current.tlsReady)
      dispatchStatusEvent(FlovaStatusEventKind::NetworkChanged);
    if (statusEventWorkspace_.previous.linkConnected != statusEventWorkspace_.current.linkConnected)
      dispatchStatusEvent(FlovaStatusEventKind::LinkChanged);
    if (statusEventWorkspace_.previous.runtimeReady != statusEventWorkspace_.current.runtimeReady ||
        statusEventWorkspace_.previous.ready != statusEventWorkspace_.current.ready)
      dispatchStatusEvent(FlovaStatusEventKind::ReadyChanged);
    if (statusEventWorkspace_.previous.configurationGeneration !=
        statusEventWorkspace_.current.configurationGeneration)
      dispatchStatusEvent(FlovaStatusEventKind::ConfigurationChanged);
    if (strcmp(statusEventWorkspace_.previous.errorCode, statusEventWorkspace_.current.errorCode) != 0)
      dispatchStatusEvent(FlovaStatusEventKind::ErrorChanged);
    statusEventWorkspace_.previous = statusEventWorkspace_.current;
  }

  void dispatchStatusEvent(FlovaStatusEventKind kind) {
    statusEventWorkspace_.kind = kind;
    const FlovaStatusSnapshot& s = statusEventWorkspace_.current;
    uint32_t detail = 0;
    switch (kind) {
      case FlovaStatusEventKind::LifecycleChanged: detail = static_cast<uint32_t>(s.lifecycle); break;
      case FlovaStatusEventKind::NetworkChanged: detail = (s.networkConnected ? 1 : 0) | (s.tlsReady ? 2 : 0); break;
      case FlovaStatusEventKind::LinkChanged: detail = s.linkConnected; break;
      case FlovaStatusEventKind::ReadyChanged: detail = (s.runtimeReady ? 1 : 0) | (s.ready ? 2 : 0); break;
      case FlovaStatusEventKind::ConfigurationChanged: detail = s.configurationGeneration; break;
      case FlovaStatusEventKind::ErrorChanged: detail = s.errorCode[0] ? 1 : 0; break;
      case FlovaStatusEventKind::MaintenanceChanged: detail = s.maintenance; break;
    }
    lifecycleLog_.append(static_cast<uint8_t>(kind) + 1, detail, s.configurationGeneration, clock_.milliseconds());
    if (statusListener_) statusListener_(statusContext_, statusEventWorkspace_);
  }

  void drainLifecycleLog() {
    if (link_.connectionAttempts() != loggedConnectionAttempts_) {
      loggedConnectionAttempts_ = link_.connectionAttempts();
      lifecycleLog_.append(9, loggedConnectionAttempts_, link_.configurationGeneration(), clock_.milliseconds());
    }
    if (link_.connectionFailures() != loggedConnectionFailures_) {
      loggedConnectionFailures_ = link_.connectionFailures();
      lifecycleLog_.append(10, loggedConnectionFailures_, link_.configurationGeneration(), clock_.milliseconds());
    }
    const flova::Diagnostics& d = device_.diagnostics();
    const uint32_t failures = d.storageFailures + d.queueOverflow + d.rejectedDeliveries + d.clockSyncFailures + d.droppedHistory + d.expiredHistory;
    if (failures != loggedDiagnosticFailures_) {
      lifecycleLog_.append(8, failures, link_.configurationGeneration(), clock_.milliseconds());
      loggedDiagnosticFailures_ = failures;
    }
    FlovaLinkLifecycleReport* event = lifecycleLog_.front();
    if (!event) return;
    if (event->messageId && link_.takeLifecycleAck(event->messageId)) {
      lifecycleLog_.acknowledge();
      lifecycleLogSent_ = false;
      return;
    }
    if (!link_.connected() || !link_.lifecycleLogsSupported() || link_.applicationPaused()) return;
    const uint32_t now = millis();
    if (lifecycleLogSent_ && now - lifecycleLogSentAt_ < 5000UL) return;
    if (!event->messageId) event->messageId = nextControlMessageId();
    if (link_.publishLifecycle(*event)) { lifecycleLogSentAt_ = now; lifecycleLogSent_ = true; }
  }

  void drainLogEvent() {
    if (!logEvent_.messageId) return;
    if (link_.takeLogEventCompletion(logEvent_.messageId)) {
      logEvent_.messageId = 0;
      logEventAttempted_ = false;
      return;
    }
    if (!link_.connected() || link_.applicationPaused()) return;
    const uint32_t now = millis();
    if (logEventAttempted_ && now - logEventAttemptedAt_ < 5000UL) return;
    logEventAttemptedAt_ = now;
    logEventAttempted_ = true;
    // A failed send leaves the slot occupied for retry, just like a lost ACK.
    if (!link_.publishLogEvent(logEvent_)) return;
  }

  flova::LifecycleLog lifecycleLog_;
  uint32_t lifecycleLogSentAt_ = 0, loggedDiagnosticFailures_ = 0;
  uint32_t loggedConnectionAttempts_ = 0, loggedConnectionFailures_ = 0;
  bool lifecycleLogSent_ = false;
  FlovaLinkLogEvent logEvent_ = {};
  uint32_t logEventAttemptedAt_ = 0;
  bool logEventAttempted_ = false;

  flova::ConfigurationActivation configurationActivation_;
  enum class LiveConfiguration : uint8_t { Idle, Acknowledge, Report };
  LiveConfiguration liveConfiguration_ = LiveConfiguration::Idle;
  uint32_t liveConfigurationStartedAt_ = 0;
  bool otaDraining_ = false;
  bool powerDownDraining_ = false;
  bool powerDownReady_ = false;
  flova::RetryBackoff bootstrapBackoff_;
  uint32_t bootstrapRetryAt_ = 0;
  static const uint32_t kBootstrapTimeoutMs = 30000UL;
  static const uint32_t kOtaHealthWindowMs = 30000UL;
  static const uint32_t kOtaHealthDeadlineMs = 120000UL;
  static const uint32_t kFactoryResetAckGraceMs = 5000UL;
  static const uint32_t kMaximumConfigurationRecords =
      FLOVA_DATASTREAM_CAPACITY + FLOVA_PARAMETER_CAPACITY + 8;
  static const uint32_t kOtaPendingMagic = 0x4f544131UL;

  enum class ConfigurationWorkMode : uint8_t {
    None,
    BootRestore,
    BootstrapRestore,
    BootstrapApply,
    TransferVerify,
  };

  enum class ConfigurationWorkPhase : uint8_t {
    Idle,
    SelectCandidate,
    Digest,
    Semantic,
    KeyScan,
    References,
    ApplyInit,
    Apply,
    Finish,
  };

  struct ConfigurationWork {
    ConfigurationWorkMode mode = ConfigurationWorkMode::None;
    ConfigurationWorkPhase phase = ConfigurationWorkPhase::Idle;
    uint32_t candidates[2] = {};
    uint8_t candidateIndex = 0;
    uint32_t generation = 0;
    flova::config::GenerationManifest manifest = {};
    uint32_t sequence = 0;
    uint32_t priorSequence = 0;
    char keyTarget[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1] = {};
    bool systemSeen = false;
    bool bootstrapping = false;
    bool liveSettings = false;
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    struct GuardrailReference {
      DatastreamId output;
      DatastreamId input;
    };
    GuardrailReference guardrails[FLOVA_OFFLINE_GUARDRAIL_CAPACITY] = {};
    size_t guardrailCount = 0;
    size_t guardrailTextBytes = 0;
    bool guardrailOutputFound = false;
    bool guardrailInputFound = false;
#endif
  };

  static FlovaProvisioningResponse handleProvisioning(
      void* context, const flova::ProvisioningHandoff& input) {
    if (!context) return FlovaProvisioningResponse::Invalid;
    return static_cast<FlovaClient*>(context)->provision(input);
  }

  static flova::WriteResult handleFactoryResetCommand(void* context,
                                                       const char* commandId) {
    FlovaClient* self = static_cast<FlovaClient*>(context);
    if (!self || self->factoryResetRequestedAt_)
      return flova::WriteResult::noChange();
    if (!copy(self->factoryResetCommandId_, commandId))
      return flova::WriteResult::reject("factory_reset_invalid");
    const uint32_t now = millis();
    self->factoryResetRequestedAt_ = now ? now : 1;
    return flova::WriteResult::accept();
  }

  static void handlePhysicalFactoryReset(void* context) {
    FlovaClient* self = static_cast<FlovaClient*>(context);
    if (self) self->factoryReset();
  }

  FlovaProvisioningResponse acceptProvisioning(
      const flova::ProvisioningHandoff& input) {
    switch (ManagedClaim::accept(storage_, pending_, input, entropy_)) {
      case ManagedClaim::PendingWrite::Accepted: return FlovaProvisioningResponse::Accepted;
      case ManagedClaim::PendingWrite::Invalid: return FlovaProvisioningResponse::Invalid;
      case ManagedClaim::PendingWrite::WriteFailed:
        FLOVA_LOG_ERROR(logger_, "[flova] provisioning storage_failed stage=handoff_pending");
        break;
      case ManagedClaim::PendingWrite::VerifyFailed:
        FLOVA_LOG_ERROR(logger_, "[flova] provisioning storage_failed stage=handoff_verify");
        writeError("storage_verify_failed");
        return FlovaProvisioningResponse::StorageFailed;
      case ManagedClaim::PendingWrite::ClearErrorFailed:
        FLOVA_LOG_ERROR(logger_, "[flova] provisioning storage_failed stage=clear_error");
        break;
    }
    writeError("storage_failed");
    return FlovaProvisioningResponse::StorageFailed;
  }

  bool beginSetup() {
    releaseConfigurationMemory();
    provisioningDuringNetworkStart_ = false;
    if (!network_.stop()) {
      writeError("network_stop_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    if (!provisioning_.startProvisioning()) {
      writeError("provisioning_start_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    lifecycle_ = FlovaLifecycle::Setup;
    FLOVA_LOG_INFO(logger_, "[flova] lifecycle setup_ap");
    return true;
  }

  bool awaitProvisioning() {
    releaseConfigurationMemory();
    lifecycle_ = FlovaLifecycle::AwaitingProvisioning;
    FLOVA_LOG_INFO(logger_, "[flova] lifecycle awaiting_provisioning");
    return true;
  }

  bool provisioningFallback() {
    if (!managedProvisioning_) return awaitProvisioning();
    if (provisioning_.requiresRestartBeforeProvisioning()) {
      requestRestart(FlovaRestartReason::ProvisioningRecovery);
      return true;
    }
    return beginSetup();
  }

  bool beginSavedRuntime() {
    if (!link_.configure(configurationMemory_->runtime.linkUrl,
                         configurationMemory_->runtime.deviceId,
                         configurationMemory_->runtime.linkSecret)) {
      writeError("runtime_link_configuration_failed");
      FLOVA_LOG_ERROR(logger_, "[flova] lifecycle failed reason=runtime_link_configuration_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    if (!network_.begin()) {
      writeError("runtime_network_start_failed");
      FLOVA_LOG_ERROR(logger_, "[flova] lifecycle failed reason=runtime_network_start_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    // Starting the application runtime is independent from cloud reachability.
    // ArduinoFlovaLink keeps connection attempts gated until Wi-Fi and the TLS
    // clock are ready, while Device restores local hardware immediately.
    beginDeviceRuntime();
    return lifecycle_ == FlovaLifecycle::Runtime;
  }

  void beginDeviceRuntime() {
    releaseConfigurationMemory();
    if (!device_.begin()) {
      if (link_.resourceRecoveryRequired()) {
        bootstrapRetryAt_ = millis() + bootstrapBackoff_.next(entropy_.byte());
        lifecycle_ = FlovaLifecycle::Backoff;
        return;
      }
      writeError("runtime_device_begin_failed");
      FLOVA_LOG_ERROR(logger_, "[flova] lifecycle failed reason=runtime_device_begin_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return;
    }
    FLOVA_LOG_INFO(logger_, "[flova] lifecycle runtime");
    lifecycle_ = FlovaLifecycle::Runtime;
  }

  using ManagedClaim = flova::detail::ManagedClaim;
  enum class ClaimStart { BootResume, LiveHandoff };

  bool startManagedClaim(ClaimStart source) {
    // The Engine binds a verified pending handoff idempotently after reset.
    if (source == ClaimStart::BootResume) pending_.inProgress = 0;
    flova::markProvisioningAttempt(pending_);
    if (!ManagedClaim::persistProgress(storage_, pending_)) {
      writeError("storage_failed");
      if (source == ClaimStart::BootResume && !ManagedClaim::discard(storage_))
        writeError("storage_failed");
      return provisioningFallback();
    }
    lifecycle_ = FlovaLifecycle::WaitingForNetwork;
    bootstrapStartedAt_ = millis();
    if (source == ClaimStart::LiveHandoff) {
      provisioningDuringNetworkStart_ = provisioning_.stopAfterNetworkConnected();
      if (!provisioningDuringNetworkStart_ && !provisioning_.stopProvisioning()) {
        failBootstrap("provisioning_stop_failed");
        return true;
      }
    }
    if (!network_.begin()) failBootstrap("network_start_failed");
    return true;
  }

  flova::config::Ack applyConfiguration(
      const FlovaLinkConfigurationRecord& input) {
    if (rejectedConfigurationGeneration_ && input.generation == rejectedConfigurationGeneration_) {
      flova::config::Ack rejected;
      rejected.messageId = input.messageId;
      rejected.generation = input.generation;
      rejected.sequence = input.sequence;
      rejected.status = flova::config::Status::VerificationFailure;
      return rejected;
    }
    if (input.phase == FlovaLinkConfigurationPhase::Begin) {
      if (input.baseGeneration && input.generation != activeConfigurationGeneration_ &&
          (input.baseGeneration != activeConfigurationGeneration_ ||
           input.recordCount != activeConfigurationRecordCount_ ||
           input.sequence >= input.recordCount)) {
        flova::config::Ack rejected;
        rejected.messageId = input.messageId;
        rejected.generation = input.generation;
        rejected.status = flova::config::Status::DeltaUnavailable;
        return rejected;
      }
      flova::config::Begin begin;
      begin.messageId = input.messageId;
      begin.generation = input.generation;
      begin.schemaVersion = input.schemaVersion;
      begin.maximumRecordBytes = input.maximumRecordBytes;
      begin.recordCount = input.recordCount;
      memcpy(begin.checksum.bytes, input.checksum, sizeof(input.checksum));
      return configurationMemory_->installer.begin(begin);
    }
    if (input.phase == FlovaLinkConfigurationPhase::Record) {
      if (configurationDelta_.base &&
          (input.sequence != configurationDelta_.changed ||
           input.recordType != static_cast<uint8_t>(flova::config::RecordKind::Parameter))) {
        flova::config::Ack rejected;
        rejected.messageId = input.messageId;
        rejected.generation = input.generation;
        rejected.sequence = input.sequence;
        rejected.status = flova::config::Status::DeltaUnavailable;
        return rejected;
      }
      flova::config::Record& record = configurationMemory_->installer.workspace();
      record = flova::config::Record();
      record.messageId = input.messageId;
      record.generation = input.generation;
      record.sequence = input.sequence;
      record.kind = static_cast<flova::config::RecordKind>(input.recordType);
      record.length = input.recordLength;
      if (record.length > sizeof(record.body)) {
        flova::config::Ack rejected;
        rejected.messageId = input.messageId;
        rejected.generation = input.generation;
        rejected.sequence = input.sequence;
        rejected.status = flova::config::Status::InvalidRecord;
        return rejected;
      }
      memcpy(record.body, input.record, record.length);
      // Transfer bytes are now owned by the installer. Reuse the input
      // workspace for semantic validation; no input references survive this.
      configurationMemory_->unit = flova::config::Unit();
      if (!link_.decodeStoredConfigurationUnit(record.body, record.length, configurationMemory_->unit) ||
          !device_.validateConfigurationUnit(configurationMemory_->unit) ||
          !hardware_.validate(configurationMemory_->unit)) {
        flova::config::Ack rejected;
        rejected.messageId = record.messageId;
        rejected.generation = record.generation;
        rejected.sequence = record.sequence;
        rejected.status = flova::config::Status::InvalidRecord;
        return rejected;
      }
      return configurationMemory_->installer.record(record);
    }
    flova::config::End end;
    end.messageId = input.messageId;
    end.generation = input.generation;
    end.recordCount = input.recordCount;
    memcpy(end.checksum.bytes, input.checksum, sizeof(input.checksum));
    return configurationMemory_->installer.end(end);
  }

  const char* configurationErrorCode(flova::config::Status status) const {
    if (status == flova::config::Status::InvalidRecord &&
        hardware_.configurationError()[0])
      return hardware_.configurationError();
    switch (status) {
      case flova::config::Status::InvalidBegin:
        return "configuration_invalid_begin";
      case flova::config::Status::InvalidRecord:
        return "configuration_invalid_record";
      case flova::config::Status::InvalidEnd:
        return "configuration_invalid_end";
      case flova::config::Status::TransferActive:
        return "configuration_transfer_active";
      case flova::config::Status::StaleGeneration:
        return "configuration_stale_generation";
      case flova::config::Status::OutOfOrder:
        return "configuration_out_of_order";
      case flova::config::Status::DuplicateMismatch:
        return "configuration_duplicate_mismatch";
      case flova::config::Status::ChecksumMismatch:
        return "configuration_checksum_mismatch";
      case flova::config::Status::StorageFailure:
        return "configuration_storage_failed";
      case flova::config::Status::VerificationFailure:
        return "configuration_verification_failed";
      case flova::config::Status::DeltaUnavailable:
        return "configuration_delta_unavailable";
      case flova::config::Status::Accepted:
      case flova::config::Status::Duplicate:
      case flova::config::Status::AlreadyCommitted:
        return "";
    }
    return "configuration_rejected";
  }

  void drainConfiguration(bool bootstrapping) {
    if (configurationAckPending_) {
      if (bootstrapping) retryConfigurationAck();
      if (configurationAckPending_) return;
    }
    if (configurationDelta_.next < configurationDelta_.copyUntil) {
      copyInheritedConfigurationRecord();
      return;
    }
#if defined(FLOVA_EXTERNAL_CONFIGURATION_ENABLED)
    if (!externalConfigurationPending_ && !link_.configurationRecordPending()) return;
#else
    if (!link_.configurationRecordPending()) return;
#endif
    if (!ensureConfigurationMemory()) return;
    if (configurationWork_.mode != ConfigurationWorkMode::None) return;
    configurationMemory_->record = FlovaLinkConfigurationRecord();
#if defined(FLOVA_EXTERNAL_CONFIGURATION_ENABLED)
    bool received = false;
    if (externalConfigurationPending_) {
      configurationMemory_->record = externalConfigurationRecord_;
      externalConfigurationPending_ = false;
      received = true;
    } else {
      received = link_.takeConfigurationRecord(configurationMemory_->record);
    }
    if (!received) {
      if (!configurationTransferActive_) releaseConfigurationMemory();
      return;
    }
#else
    if (!link_.takeConfigurationRecord(configurationMemory_->record)) {
      if (!configurationTransferActive_) releaseConfigurationMemory();
      return;
    }
#endif
    const auto& input = configurationMemory_->record;
    const auto phase = input.phase;
    const uint32_t baseGeneration = input.baseGeneration;
    const uint32_t changedSequence = input.sequence;
    const uint32_t recordCount = input.recordCount;
    if (phase == FlovaLinkConfigurationPhase::Begin && !baseGeneration &&
        configurationDelta_.base && input.generation == configurationReportWorkspace_.generation) {
      // A delayed delta BEGIN may have arrived just before the full fallback.
      configurationMemory_->installer.reset();
      configurationDelta_ = ConfigurationDelta();
      configurationTransferActive_ = false;
    }
    configurationReportWorkspace_ = FlovaLinkConfigurationReport();
    configurationReportWorkspace_.messageId =
        configurationMemory_->record.messageId;
    configurationReportWorkspace_.generation =
        configurationMemory_->record.generation;
    configurationReportWorkspace_.sequence =
        configurationMemory_->record.sequence;
    memcpy(configurationReportWorkspace_.checksum,
           configurationMemory_->record.checksum,
           sizeof(configurationReportWorkspace_.checksum));
    flova::config::Ack ack = applyConfiguration(input);
    if (phase == FlovaLinkConfigurationPhase::Begin && ack.accepted()) configurationTransferActive_ = true;
    // The CONFIG_END input has a record_count, not a sequence. The installer
    // returns the protocol acknowledgement sequence for each phase, so copy
    // all acknowledgement identity before verification can defer the report.
    configurationReportWorkspace_.messageId = ack.messageId;
    configurationReportWorkspace_.generation = ack.generation;
    configurationReportWorkspace_.sequence = ack.sequence;
    if (ack.status == flova::config::Status::Accepted) {
      if (phase == FlovaLinkConfigurationPhase::Begin && baseGeneration) {
        configurationDelta_.base = baseGeneration;
        configurationDelta_.changed = changedSequence;
        configurationDelta_.count = recordCount;
        configurationDelta_.copyUntil = changedSequence;
        if (changedSequence) return;
      } else if (phase == FlovaLinkConfigurationPhase::Record && configurationDelta_.base) {
        configurationDelta_.next = changedSequence + 1;
        configurationDelta_.copyUntil = configurationDelta_.count;
        if (configurationDelta_.next < configurationDelta_.copyUntil) return;
      }
    }
    if (phase == FlovaLinkConfigurationPhase::End && configurationDelta_.base) {
      configurationDelta_ = ConfigurationDelta();
      if (ack.status == flova::config::Status::ChecksumMismatch)
        ack.status = flova::config::Status::DeltaUnavailable;
    }
    if (ack.status == flova::config::Status::DeltaUnavailable)
      releaseConfigurationMemory();
    if (ack.accepted() && ack.status == flova::config::Status::Accepted &&
        phase == FlovaLinkConfigurationPhase::End) {
      flova::config::GenerationManifest manifest;
      if (configurationStorage_.generationManifest(ack.generation, manifest)) {
        beginConfigurationVerification(ack.generation, manifest, bootstrapping);
        return;
      }
      ack.status = flova::config::Status::StorageFailure;
    }
    publishConfigurationReport(ack.status, phase, bootstrapping);
    if (liveConfiguration_ != LiveConfiguration::Idle) releaseConfigurationMemory();
  }

  void copyInheritedConfigurationRecord() {
    // One inherited record per loop. The active bank remains intact until
    // the complete target passes the ordinary digest and semantic checks.
    auto& delta = configurationDelta_;
    auto& installer = configurationMemory_->installer;
    auto& record = installer.workspace();
    const auto phase = delta.copyUntil == delta.changed
        ? FlovaLinkConfigurationPhase::Begin : FlovaLinkConfigurationPhase::Record;
    if (!configurationStorage_.readRecord(delta.base, delta.next, record) ||
        !link_.rebaseConfigurationRecord(record, configurationReportWorkspace_.generation) ||
        !installer.record(record).accepted()) {
      releaseConfigurationMemory();
      publishConfigurationReport(flova::config::Status::DeltaUnavailable, phase, false);
      return;
    }
    if (++delta.next == delta.copyUntil)
      publishConfigurationReport(flova::config::Status::Accepted, phase, false);
  }

  void startConfigurationRestore(ConfigurationWorkMode mode,
                                 uint32_t generation = 0) {
    if (!ensureConfigurationMemory()) return;
    configurationWork_ = ConfigurationWork();
    configurationWork_.mode = mode;
    configurationWork_.bootstrapping = mode == ConfigurationWorkMode::BootstrapRestore ||
                                        mode == ConfigurationWorkMode::BootstrapApply;
    if (mode == ConfigurationWorkMode::BootstrapRestore) {
      configurationWork_.candidates[0] = generation;
      configurationWork_.candidateIndex = 0;
      configurationWork_.phase = ConfigurationWorkPhase::SelectCandidate;
    } else if (mode == ConfigurationWorkMode::BootstrapApply) {
      configurationWork_.generation = generation;
      configurationWork_.phase = ConfigurationWorkPhase::ApplyInit;
      if (!configurationStorage_.generationManifest(
              generation, configurationWork_.manifest)) {
        failConfigurationWork(false);
        return;
      }
    } else {
      configurationStorage_.generations(configurationWork_.candidates[0],
                                        configurationWork_.candidates[1]);
      configurationWork_.phase = ConfigurationWorkPhase::SelectCandidate;
    }
    lifecycle_ = FlovaLifecycle::RestoringConfiguration;
  }

  void beginConfigurationVerification(
      uint32_t generation, const flova::config::GenerationManifest& manifest,
      bool bootstrapping) {
    configurationWork_ = ConfigurationWork();
    configurationWork_.mode = ConfigurationWorkMode::TransferVerify;
    configurationWork_.phase = ConfigurationWorkPhase::Digest;
    configurationWork_.generation = generation;
    configurationWork_.manifest = manifest;
    configurationWork_.bootstrapping = bootstrapping;
    configurationWork_.sequence = 0;
    configurationWork_.liveSettings = !bootstrapping && activeConfigurationGeneration_ &&
#if defined(FLOVA_EXTERNAL_CONFIGURATION_ENABLED)
        !externalConfigurationMode_ &&
#endif
        activeConfigurationRecordCount_ == manifest.recordCount &&
        activeConfigurationSchemaVersion_ == manifest.schemaVersion;
    if (configurationWork_.liveSettings) {
      configurationMemory_.initializeUnionMember(&configurationMemory_->settings);
      configurationMemory_->settings.count = 0;
    }
    configurationMemory_->digest.reset();
    FLOVA_LOG_INFO(logger_, "[flova] configuration verification started");
  }

  void stepConfigurationWork() {
    switch (configurationWork_.phase) {
      case ConfigurationWorkPhase::SelectCandidate:
        stepConfigurationCandidate();
        return;
      case ConfigurationWorkPhase::Digest:
        stepConfigurationDigest();
        return;
      case ConfigurationWorkPhase::Semantic:
        stepConfigurationSemantic();
        return;
      case ConfigurationWorkPhase::KeyScan:
        stepConfigurationKeyScan();
        return;
      case ConfigurationWorkPhase::References:
        stepConfigurationReferences();
        return;
      case ConfigurationWorkPhase::ApplyInit:
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
        if (!device_.clearOfflineGuardrailsForConfiguration()) {
          failConfigurationWork(false);
          return;
        }
#endif
        hardware_.resetConfiguration();
        configurationWork_.sequence = 0;
        configurationWork_.phase = ConfigurationWorkPhase::Apply;
        return;
      case ConfigurationWorkPhase::Apply:
        stepConfigurationApply();
        return;
      case ConfigurationWorkPhase::Finish:
        finishConfigurationApply();
        return;
      case ConfigurationWorkPhase::Idle:
        return;
    }
  }

  void stepConfigurationCandidate() {
    while (configurationWork_.candidateIndex < 2) {
      const uint32_t generation =
          configurationWork_.candidates[configurationWork_.candidateIndex++];
      if (!generation) continue;
      configurationWork_.generation = generation;
      if (!configurationStorage_.generationManifest(
              generation, configurationWork_.manifest) ||
          !configurationWork_.manifest.finalized ||
          configurationWork_.manifest.recordCount > kMaximumConfigurationRecords) {
        if (!configurationStorage_.discardGeneration(generation)) {
          failConfigurationWork(false);
          return;
        }
        return;
      }
      configurationWork_.sequence = 0;
      configurationMemory_->digest.reset();
      configurationWork_.phase = ConfigurationWorkPhase::Digest;
      FLOVA_LOG_INFO(logger_, "[flova] configuration restore candidate");
      return;
    }
    if (rejectedConfigurationGeneration_ && configurationWork_.mode == ConfigurationWorkMode::BootRestore) {
      failConfigurationWork(false);
      return;
    }
    completeConfigurationRestore();
  }

  void stepConfigurationDigest() {
    if (configurationWork_.sequence < configurationWork_.manifest.recordCount) {
      if (!configurationMemory_->installer.loadWorkspace(
              configurationWork_.generation, configurationWork_.sequence)) {
        failConfigurationWork(true);
        return;
      }
      configurationMemory_->digest.addRecord(configurationMemory_->installer.workspace());
      ++configurationWork_.sequence;
      return;
    }
    flova::config::Checksum checksum;
    configurationMemory_->digest.finish(checksum);
    if (!checksum.equals(configurationWork_.manifest.checksum)) {
      failConfigurationWork(true);
      return;
    }
    configurationWork_.sequence = 0;
    configurationWork_.priorSequence = 0;
    validationDatastreamCount_ = 0;
    configurationWork_.systemSeen = false;
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    configurationWork_.guardrailCount = 0;
    configurationWork_.guardrailTextBytes = 0;
#endif
    memset(validationWorkspace(), 0, kValidationBytes);
    configurationWork_.phase = ConfigurationWorkPhase::Semantic;
  }

  bool validateConfigurationUnit(flova::config::Unit& unit) {
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    if (unit.kind == flova::config::UnitKind::Safety &&
        static_cast<uint8_t>(unit.data.safety.policy) >= 7 && !storage_.info().persistent) return false;
#endif
    if (!hardware_.resolve(unit) || !device_.validateConfigurationUnit(unit) || !hardware_.validate(unit))
      return false;
    if (unit.kind == flova::config::UnitKind::Datastream) {
      if (validationDatastreamCount_ >= FLOVA_DATASTREAM_CAPACITY)
        return false;
      for (size_t i = 0; i < validationDatastreamCount_; ++i)
        if (validatedDatastreamId(i) == unit.data.datastream.id) return false;
      setValidatedDatastreamId(validationDatastreamCount_,
                               unit.data.datastream.id);
      ++validationDatastreamCount_;
      return flova::copyBounded(unit.data.datastream.key,
                                configurationWork_.keyTarget, true);
    }
    if (unit.kind == flova::config::UnitKind::System) {
      if (configurationWork_.systemSeen) return false;
      configurationWork_.systemSeen = true;
      return true;
    }
    return true;
  }

  void stepConfigurationSemantic() {
    if (configurationWork_.sequence >= configurationWork_.manifest.recordCount) {
      configurationWork_.sequence = 0;
      configurationWork_.priorSequence = 0;
      configurationWork_.phase = ConfigurationWorkPhase::References;
      return;
    }
    if (!decodeGenerationUnit(configurationWork_.generation,
                              configurationWork_.sequence) ||
        !validateConfigurationUnit(configurationMemory_->unit)) {
      failConfigurationWork(true);
      return;
    }
    const auto kind = configurationMemory_->unit.kind;
    if (configurationWork_.liveSettings) {
      configurationWork_.liveSettings = kind == flova::config::UnitKind::Parameter
          ? stageLiveSetting()
          : configurationStorage_.matchesRecord(activeConfigurationGeneration_,
                link_.configurationContentOffset(activeConfigurationGeneration_),
                configurationMemory_->installer.workspace(),
                link_.configurationContentOffset(configurationWork_.generation));
    }
    if (kind == flova::config::UnitKind::Datastream) {
      setValidationKeyHash(configurationWork_.sequence,
                           configurationKeyHash(configurationWork_.keyTarget));
      configurationWork_.priorSequence = 0;
      configurationWork_.phase = ConfigurationWorkPhase::KeyScan;
      return;
    }
    ++configurationWork_.sequence;
  }

  bool stageLiveSetting() {
    auto& settings = configurationMemory_->settings;
    const auto& parameter = configurationMemory_->unit.data.parameter;
    const bool hasValue = parameter.hasDefault || parameter.hasValue;
    auto* target = device_.parameterFor(parameter.key);
    if (!target) return false;
    if (hasValue) {
      if (settings.count == LiveSettings::kCapacity) return false;
      for (size_t i = 0; i < settings.count; ++i)
        if (settings.updates[i].target == target) return false;
      auto& update = settings.updates[settings.count++];
      update.target = target;
      update.value = parameter.hasValue ? parameter.value : parameter.defaultValue;
    }
    // Reuse the record workspace only after staging the candidate value.
    if (!decodeGenerationUnit(activeConfigurationGeneration_, configurationWork_.sequence) ||
        configurationMemory_->unit.kind != flova::config::UnitKind::Parameter)
      return false;
    const auto& previous = configurationMemory_->unit.data.parameter;
    return strcmp(previous.key, target->key) == 0 &&
           (hasValue || (!previous.hasDefault && !previous.hasValue));
  }

  void stepConfigurationKeyScan() {
    const uint32_t hash = validationKeyHash(configurationWork_.sequence);
    // Fingerprints only filter candidates. Exact comparison below remains
    // authoritative, including when distinct untrusted keys collide.
    while (configurationWork_.priorSequence < configurationWork_.sequence &&
           validationKeyHash(configurationWork_.priorSequence) != hash)
      ++configurationWork_.priorSequence;
    if (configurationWork_.priorSequence < configurationWork_.sequence) {
      if (!decodeGenerationUnit(configurationWork_.generation,
                                configurationWork_.priorSequence)) {
        failConfigurationWork(true);
        return;
      }
      const flova::config::Unit& unit = configurationMemory_->unit;
      if (unit.kind == flova::config::UnitKind::Datastream &&
          strcmp(unit.data.datastream.key, configurationWork_.keyTarget) == 0) {
        failConfigurationWork(true);
        return;
      }
      ++configurationWork_.priorSequence;
      return;
    }
    ++configurationWork_.sequence;
    configurationWork_.phase = ConfigurationWorkPhase::Semantic;
  }

  void stepConfigurationReferences() {
    if (configurationWork_.sequence >= configurationWork_.manifest.recordCount) {
      if (configurationWork_.mode == ConfigurationWorkMode::TransferVerify) {
        finishConfigurationVerification();
        return;
      }
      FLOVA_LOG_INFO(logger_, "[flova] configuration generation validated");
      configurationWork_.sequence = 0;
      configurationWork_.phase = ConfigurationWorkPhase::ApplyInit;
      return;
    }
    if (!decodeGenerationUnit(configurationWork_.generation,
                              configurationWork_.sequence)) {
      failConfigurationWork(true);
      return;
    }
    const flova::config::Unit& unit = configurationMemory_->unit;
    if (unit.kind == flova::config::UnitKind::Safety &&
        (!hasValidatedDatastream(unit.data.safety.datastreamId) ||
         (unit.data.safety.guardId && !hasValidatedDatastream(unit.data.safety.guardId)))) {
      failConfigurationWork(true);
      return;
    }
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    if (unit.kind == flova::config::UnitKind::Safety &&
        device_.isOfflineGuardrailRecord(unit.data.safety.policy) &&
        !stepGuardrailReferences(unit.data.safety)) return;
#endif
    ++configurationWork_.sequence;
  }

#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
  bool stepGuardrailReferences(const flova::config::Safety& safety) {
    auto& work = configurationWork_;
    if (!work.priorSequence) {
      const size_t textBytes = device_.offlineGuardrailTextBytes(safety);
      if (!flova::detail::GuardrailAdmission::fits(work.guardrailCount,
                                                  work.guardrailTextBytes, textBytes)) {
        failConfigurationWork(true);
        return false;
      }
      for (size_t i = 0; i < work.guardrailCount; ++i) {
        const auto& existing = work.guardrails[i];
        if (flova::detail::GuardrailAdmission::conflicts(
                safety.datastreamId, safety.guardId, existing.output, existing.input)) {
          failConfigurationWork(true);
          return false;
        }
      }
      work.guardrails[work.guardrailCount++] = {safety.datastreamId, safety.guardId};
      work.guardrailTextBytes += textBytes;
      work.guardrailOutputFound = false;
      work.guardrailInputFound = !safety.guardId;
    }

    // The application step requires both streams to have been registered first.
    // Read at most one additional record per loop to preserve control-loop time.
    while (work.priorSequence < work.sequence && !validationKeyHash(work.priorSequence))
      ++work.priorSequence;
    if (work.priorSequence < work.sequence) {
      const auto policy = safety;
      if (!decodeGenerationUnit(work.generation, work.priorSequence++)) {
        failConfigurationWork(true);
        return false;
      }
      const auto& stream = configurationMemory_->unit.data.datastream;
      if (stream.id == policy.datastreamId || stream.id == policy.guardId) {
        if (!device_.validateOfflineGuardrailStream(
                policy, stream)) {
          failConfigurationWork(true);
          return false;
        }
        if (stream.id == policy.datastreamId) work.guardrailOutputFound = true;
        else work.guardrailInputFound = true;
      }
    }
    if (!work.guardrailOutputFound || !work.guardrailInputFound) {
      if (work.priorSequence >= work.sequence) failConfigurationWork(true);
      return false;
    }
    work.priorSequence = 0;
    return true;
  }
#endif

  void stepConfigurationApply() {
    if (configurationWork_.sequence >= configurationWork_.manifest.recordCount) {
      configurationWork_.phase = ConfigurationWorkPhase::Finish;
      return;
    }
    if (!decodeGenerationUnit(configurationWork_.generation,
                              configurationWork_.sequence)) {
      failConfigurationApply();
      return;
    }
    flova::config::Unit& unit = configurationMemory_->unit;
    if (!hardware_.resolve(unit) || !device_.applyConfigurationUnit(unit) || !hardware_.apply(unit)) {
      failConfigurationApply();
      return;
    }
    ++configurationWork_.sequence;
  }

  bool restoreRejectedConfiguration() {
    uint32_t marker[2];
    if (!storage_.read("cfg_rejected", marker, sizeof(marker))) return true;
    if (!marker[0] || marker[1] != ~marker[0]) return false;
    rejectedConfigurationGeneration_ = marker[0];
    uint32_t newest, previous;
    configurationStorage_.generations(newest, previous);
    // Finish rejecting the candidate if power was lost before removing its pointer.
    if (newest == marker[0] || previous == marker[0])
      return configurationStorage_.discardGeneration(marker[0]);
    return true;
  }

  void failConfigurationApply() {
    hardware_.failSafe();
    const uint32_t generation = configurationWork_.generation;
    const bool hasFallback = configurationWork_.mode == ConfigurationWorkMode::BootRestore &&
                             configurationWork_.candidateIndex == 1 &&
                             configurationWork_.candidates[1] != 0;
    if (!hasFallback) {
      failConfigurationWork(false);
      return;
    }

    const uint32_t marker[] = {generation, ~generation};
    uint32_t verified[2];
    if (!storage_.write("cfg_rejected", marker, sizeof(marker)) ||
        !storage_.read("cfg_rejected", verified, sizeof(verified)) ||
        memcmp(marker, verified, sizeof(marker)) != 0 ||
        !configurationStorage_.discardGeneration(generation)) {
      failConfigurationWork(false);
      return;
    }
    writeError("configuration_apply_rollback");
    configurationWork_ = ConfigurationWork();
    requestRestart(FlovaRestartReason::ConfigurationActivation);
  }

  void finishConfigurationApply() {
    FLOVA_LOG_INFO(logger_, "[flova] configuration generation applied");
    const ConfigurationWorkMode mode = configurationWork_.mode;
    updateActiveConfiguration();
    configurationCommittedGeneration_ = configurationWork_.generation;
    link_.setConfigurationGeneration(configurationWork_.generation);
    configurationWork_ = ConfigurationWork();
    if (mode == ConfigurationWorkMode::BootstrapRestore ||
        mode == ConfigurationWorkMode::BootstrapApply) {
      finishBootstrapConfiguration();
      return;
    }
    lifecycle_ = FlovaLifecycle::WaitingForNetwork;
    beginSavedRuntime();
  }

  void updateActiveConfiguration() {
    activeConfigurationGeneration_ = configurationWork_.generation;
    activeConfigurationRecordCount_ = static_cast<uint16_t>(configurationWork_.manifest.recordCount);
    activeConfigurationSchemaVersion_ = configurationWork_.manifest.schemaVersion;
    memcpy(activeConfigurationChecksum_, configurationWork_.manifest.checksum.bytes,
           sizeof(activeConfigurationChecksum_));
    if (rejectedConfigurationGeneration_ &&
        activeConfigurationGeneration_ > rejectedConfigurationGeneration_ &&
        storage_.remove("cfg_rejected"))
      rejectedConfigurationGeneration_ = 0;
  }

  void failConfigurationWork(bool validationFailure) {
    const ConfigurationWorkMode mode = configurationWork_.mode;
    const uint32_t generation = configurationWork_.generation;
    const bool canTryPrevious =
        validationFailure &&
        (mode == ConfigurationWorkMode::BootRestore ||
         mode == ConfigurationWorkMode::BootstrapRestore) &&
        configurationWork_.candidateIndex < 2;
    if (canTryPrevious) {
      configurationStorage_.discardGeneration(generation);
      configurationWork_.phase = ConfigurationWorkPhase::SelectCandidate;
      return;
    }
    if (mode == ConfigurationWorkMode::TransferVerify) {
      const flova::config::Status status =
          configurationStorage_.discardGeneration(generation)
              ? flova::config::Status::VerificationFailure
              : flova::config::Status::StorageFailure;
      configurationMemory_->installer.reset();
      publishConfigurationReport(status, FlovaLinkConfigurationPhase::End,
                                 configurationWork_.bootstrapping);
      configurationWork_ = ConfigurationWork();
      return;
    }
    configurationWork_ = ConfigurationWork();
    writeError("configuration_restore_failed");
    lifecycle_ = FlovaLifecycle::Failed;
  }

  void finishConfigurationVerification() {
    const bool bootstrapping = configurationWork_.bootstrapping;
    const uint32_t generation = configurationWork_.generation;
    if (!configurationMemory_->installer.promote(generation)) {
      configurationStorage_.discardGeneration(generation);
      configurationMemory_->installer.reset();
      publishConfigurationReport(flova::config::Status::StorageFailure,
                                 FlovaLinkConfigurationPhase::End,
                                 bootstrapping);
      configurationWork_ = ConfigurationWork();
      return;
    }
    configurationVerifiedGeneration_ = generation;
    configurationCommittedGeneration_ = generation;
    FLOVA_LOG_INFO(logger_, "[flova] configuration generation committed");
    if (configurationWork_.liveSettings) {
      const auto& settings = configurationMemory_->settings;
      for (size_t i = 0; i < settings.count; ++i)
        device_.storeVerifiedParameterValue(settings.updates[i].target->value, settings.updates[i].value);
      updateActiveConfiguration();
    }
    publishConfigurationReport(flova::config::Status::Accepted,
                               FlovaLinkConfigurationPhase::End,
                               bootstrapping);
    configurationWork_ = ConfigurationWork();
    if (!bootstrapping) releaseConfigurationMemory();
  }

  void publishConfigurationReport(flova::config::Status status,
                                  FlovaLinkConfigurationPhase phase,
                                  bool bootstrapping) {
    configurationReportWorkspace_.status =
        status == flova::config::Status::Accepted ||
                status == flova::config::Status::Duplicate ||
                status == flova::config::Status::AlreadyCommitted
            ? FlovaLinkResultStatus::Ok
            : FlovaLinkResultStatus::Error;
    if (configurationReportWorkspace_.status == FlovaLinkResultStatus::Error) {
      const char* errorCode = configurationErrorCode(status);
      strncpy(configurationReportWorkspace_.errorCode, errorCode,
              sizeof(configurationReportWorkspace_.errorCode) - 1);
      configurationReportWorkspace_
          .errorCode[sizeof(configurationReportWorkspace_.errorCode) - 1] = 0;
      FLOVA_LOGF_WARN(logger_, "[flova] configuration rejected phase=%u generation=%lu sequence=%lu status=%u",
                      static_cast<unsigned>(phase),
                      static_cast<unsigned long>(configurationReportWorkspace_.generation),
                      static_cast<unsigned long>(configurationReportWorkspace_.sequence),
                      static_cast<unsigned>(status));
    }
#if defined(FLOVA_EXTERNAL_CONFIGURATION_ENABLED)
    if (!externalConfigurationMode_ && !bootstrapping && phase == FlovaLinkConfigurationPhase::End &&
        configurationReportWorkspace_.status == FlovaLinkResultStatus::Ok) {
#else
    if (!bootstrapping && phase == FlovaLinkConfigurationPhase::End &&
        configurationReportWorkspace_.status == FlovaLinkResultStatus::Ok) {
#endif
      if (configurationReportWorkspace_.generation == activeConfigurationGeneration_) {
        liveConfigurationStartedAt_ = millis();
        liveConfiguration_ = LiveConfiguration::Acknowledge;
      } else {
        configurationActivation_.begin(millis());
      }
    } else {
#if defined(FLOVA_EXTERNAL_CONFIGURATION_ENABLED)
      if (externalConfigurationMode_) {
        if ((phase == FlovaLinkConfigurationPhase::End ||
             configurationReportWorkspace_.status == FlovaLinkResultStatus::Error) &&
            externalConfigurationReportHandler_) {
          externalConfigurationReportHandler_(externalConfigurationReportContext_,
                                              configurationReportWorkspace_);
        } else {
          link_.publishConfigurationReport(configurationReportWorkspace_);
        }
      } else
#endif
      {
        configurationAckPending_ =
            !link_.publishConfigurationReport(configurationReportWorkspace_);
      }
    }
    if (phase == FlovaLinkConfigurationPhase::End) configurationTransferActive_ = false;
    if (phase == FlovaLinkConfigurationPhase::End &&
        configurationReportWorkspace_.status == FlovaLinkResultStatus::Ok) {
      configurationCommittedGeneration_ = configurationReportWorkspace_.generation;
    }
  }

  void retryConfigurationAck() {
    // The report workspace belongs to this session until MQTT accepts it.
    if (configurationAckPending_)
      configurationAckPending_ =
          !link_.publishConfigurationReport(configurationReportWorkspace_);
  }

  void completeConfigurationRestore() {
    const ConfigurationWorkMode mode = configurationWork_.mode;
    configurationWork_ = ConfigurationWork();
    if (mode == ConfigurationWorkMode::BootstrapRestore ||
        mode == ConfigurationWorkMode::BootstrapApply) {
      finishBootstrapConfiguration();
      return;
    }
    lifecycle_ = FlovaLifecycle::WaitingForNetwork;
    beginSavedRuntime();
  }

  void finishBootstrapConfiguration() {
    if (!link_.configure(configurationMemory_->runtime.linkUrl,
                         configurationMemory_->runtime.deviceId,
                         configurationMemory_->runtime.linkSecret)) {
      writeError("runtime_link_configuration_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return;
    }
    beginDeviceRuntime();
  }

  bool decodeGenerationUnit(uint32_t generation, uint32_t sequence) {
    if (!configurationMemory_->installer.loadWorkspace(generation, sequence))
      return false;
    const flova::config::Record& stored = configurationMemory_->installer.workspace();
    configurationMemory_->unit = flova::config::Unit();
    return link_.decodeStoredConfigurationUnit(
               stored.body, stored.length, configurationMemory_->unit);
  }

  bool hasValidatedDatastream(DatastreamId id) const {
    for (size_t i = 0; i < validationDatastreamCount_; ++i)
      if (validatedDatastreamId(i) == id) return true;
    return false;
  }

  static const size_t kValidationDatastreamBytes =
      FLOVA_DATASTREAM_CAPACITY * sizeof(DatastreamId);
  static const size_t kValidationKeyHashOffset = kValidationDatastreamBytes;
  static const size_t kValidationBytes = kValidationKeyHashOffset +
      kMaximumConfigurationRecords * sizeof(uint32_t);

  uint8_t* validationWorkspace() {
    return configurationMemory_->validation;
  }
  const uint8_t* validationWorkspace() const {
    return configurationMemory_->validation;
  }
  static uint32_t configurationKeyHash(const char* key) {
    uint32_t hash = 2166136261UL;
    while (*key) { hash ^= static_cast<uint8_t>(*key++); hash *= 16777619UL; }
    return hash ? hash : 1;
  }
  uint32_t validationKeyHash(size_t sequence) const {
    uint32_t hash = 0;
    memcpy(&hash, validationWorkspace() + kValidationKeyHashOffset +
                      sequence * sizeof(hash), sizeof(hash));
    return hash;
  }
  void setValidationKeyHash(size_t sequence, uint32_t hash) {
    memcpy(validationWorkspace() + kValidationKeyHashOffset +
               sequence * sizeof(hash), &hash, sizeof(hash));
  }
  DatastreamId validatedDatastreamId(size_t index) const {
    DatastreamId id = FLOVA_INVALID_DATASTREAM_ID;
    memcpy(&id, validationWorkspace() + index * sizeof(id), sizeof(id));
    return id;
  }
  void setValidatedDatastreamId(size_t index, DatastreamId id) {
    memcpy(validationWorkspace() + index * sizeof(id), &id, sizeof(id));
  }
  void processOta() {
    if (configurationMemory_ || link_.applicationPaused()) return;
    if (otaResultPending_ && link_.connected()) {
      if (link_.publishOtaReport(otaResult_)) otaResultPending_ = false;
      return;
    }
    if (!link_.takeOtaOffer(otaOfferWorkspace_)) return;
    const FlovaLinkOtaOffer& offer = otaOfferWorkspace_;
    otaResult_ = FlovaLinkOtaReport();
    otaResult_.messageId = nextControlMessageId();
    otaResult_.installId = offer.installId;
    if (!otaEnabled_) {
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "ota_not_enabled",
              sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
    const uint32_t maxImageBytes = link_.otaMaxImageBytes();
    if (!maxImageBytes || offer.sizeBytes > maxImageBytes) {
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "ota_image_too_large",
              sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
    if (!offer.installId.present || !offer.releaseId.present || !offer.sizeBytes ||
        strncmp(offer.url, "https://", 8) != 0 ||
        (offer.firmwareTarget[0] && provisioningConfig_.firmwareTarget &&
         strcmp(offer.firmwareTarget, provisioningConfig_.firmwareTarget) != 0)) {
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "ota_offer_invalid",
              sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    if (!device_.quiesceOfflineGuardrails()) {
      otaResult_.status = FlovaLinkResultStatus::Error;
      copy(otaResult_.errorCode, "guardrail_safe_write_failed");
      otaResultPending_ = true;
      return;
    }
#endif
    otaPendingRecord_ = {};
    otaPendingRecord_.magic = kOtaPendingMagic;
    otaPendingRecord_.installId = offer.installId;
    otaPendingRecord_.releaseId = offer.releaseId;
    strncpy(otaPendingRecord_.version, offer.version,
            sizeof(otaPendingRecord_.version) - 1);
    if (!storage_.write("ota_pending", &otaPendingRecord_, sizeof(otaPendingRecord_))) {
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "storage_failed",
              sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
    decltype(otaPendingRecord_) verified = {};
    if (!storage_.read("ota_pending", &verified, sizeof(verified)) ||
        memcmp(&verified, &otaPendingRecord_, sizeof(verified)) != 0) {
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "storage_verify_failed", sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
    otaPendingRecordValid_ = true;
    FlovaLinkOtaReport accepted = {};
    accepted.messageId = nextControlMessageId();
    accepted.installId = offer.installId;
    accepted.status = FlovaLinkResultStatus::Accepted;
    strncpy(accepted.errorCode, "ok", sizeof(accepted.errorCode) - 1);
    if (!link_.publishOtaReport(accepted)) {
      storage_.remove("ota_pending");
      otaPendingRecordValid_ = false;
      return;
    }
    if (!device_.flushPersistence()) {
      otaResult_.status = FlovaLinkResultStatus::Error;
      copy(otaResult_.errorCode, "maintenance_checkpoint_failed");
      otaResultPending_ = true;
      return;
    }
    otaDraining_ = true;
    link_.beginMaintenance();
  }

  void finishOta() {
    if (!link_.maintenanceReady()) return;
    if (otaDraining_) {
      otaDraining_ = false;
      if (!link_.maintenanceFailed() && link_.beginOtaInstall(otaOfferWorkspace_)) {
        otaInstallPending_ = true;
        return;
      }
    }
    if (otaInstallPending_) {
      if (link_.otaInstallInProgress()) return;
      flova::OtaInstallResult result = flova::OtaInstallResult::DownloadFailed;
      if (!link_.takeOtaInstallResult(result)) return;
      otaInstallPending_ = false;
      finishOtaResult(result);
      return;
    }
    const flova::OtaInstallResult result = link_.maintenanceFailed()
        ? flova::OtaInstallResult::DownloadFailed
        : link_.installOta(otaOfferWorkspace_);
    finishOtaResult(result);
  }

  void finishOtaResult(const flova::OtaInstallResult result) {
    link_.endMaintenance();
    if (result == flova::OtaInstallResult::Installed) {
      requestRestart(FlovaRestartReason::OtaActivation);
      return;
    }
    otaResult_.status = FlovaLinkResultStatus::Error;
    const char* error = result == flova::OtaInstallResult::HashMismatch
                            ? "ota_hash_mismatch"
                            : result == flova::OtaInstallResult::FlashFailed
                                  ? "ota_flash_failed"
                                  : result == flova::OtaInstallResult::ResourceUnavailable
                                        ? "resource_unavailable"
                                        : "ota_download_failed";
    strncpy(otaResult_.errorCode, error, sizeof(otaResult_.errorCode) - 1);
    storage_.remove("ota_pending");
    otaPendingRecordValid_ = false;
    otaResultPending_ = true;
  }

  bool publishActiveConfiguration() {
    FlovaLinkConfigurationState state = {};
    state.messageId = nextControlMessageId();
    state.generation = activeConfigurationGeneration_;
    memcpy(state.checksum, activeConfigurationChecksum_, sizeof(state.checksum));
    state.status = FlovaLinkResultStatus::Ok;
    return link_.publishConfigurationState(state);
  }

  void serviceLiveConfiguration(bool networkReady) {
    if (liveConfiguration_ == LiveConfiguration::Idle) return;
    if (!networkReady || !link_.connected() || millis() - liveConfigurationStartedAt_ >= 5000UL) {
      // Rebind with the already-applied generation if this session cannot
      // finish the handoff. Never turn a lost ACK into a device restart.
      link_.disconnect();
      link_.setConfigurationGeneration(activeConfigurationGeneration_);
      runtimeReported_ = false;
      liveConfiguration_ = LiveConfiguration::Idle;
      return;
    }
    if (liveConfiguration_ == LiveConfiguration::Acknowledge) {
      if (!link_.publishConfigurationReport(configurationReportWorkspace_)) return;
      liveConfiguration_ = LiveConfiguration::Report;
    }
    if (!publishActiveConfiguration()) return;
    // Keep generation-bearing traffic on the old generation until the active
    // active report is ordered behind the transfer ACK on the same connection.
    link_.setConfigurationGeneration(activeConfigurationGeneration_);
    runtimeReported_ = true;
    liveConfiguration_ = LiveConfiguration::Idle;
  }

  void reportRuntimeStatus() {
    const bool connected = link_.connected();
    if (!connected) {
      runtimeReported_ = false;
      return;
    }
    const uint32_t now = millis();
    if (!runtimeReported_) {
      if (otaActivationFailurePending_) {
        otaResult_ = {};
        otaResult_.messageId = nextControlMessageId();
        otaResult_.installId = otaPendingRecord_.installId;
        otaResult_.status = FlovaLinkResultStatus::Error;
        strncpy(otaResult_.errorCode, "ota_activation_failed",
                sizeof(otaResult_.errorCode) - 1);
        if (!link_.publishOtaReport(otaResult_)) return;
        storage_.remove("ota_pending");
        otaPendingRecordValid_ = false;
        otaActivationFailurePending_ = false;
      }
      if (activeConfigurationGeneration_ && !publishActiveConfiguration()) return;
      runtimeReported_ = true;
      lastHeartbeatAt_ = 0;
    }
    if (lastHeartbeatAt_ && now - lastHeartbeatAt_ < 30000UL) return;
    FlovaLinkHeartbeat heartbeat = {};
    heartbeat.messageId = nextControlMessageId();
    heartbeat.configurationGeneration = activeConfigurationGeneration_;
    heartbeat.uptimeMs = now;
    heartbeat.protocolVersion = 1;
    heartbeat.datastreamSlots = FLOVA_DATASTREAM_CAPACITY;
    const uint32_t maxImageBytes = link_.otaMaxImageBytes();
    heartbeat.otaCapable = otaEnabled_ && maxImageBytes > 0;
    heartbeat.otaMaxImageBytes = heartbeat.otaCapable ? maxImageBytes : 0;
    heartbeat.otaStrategy = heartbeat.otaCapable
                                ? link_.otaStrategy()
                                : FlovaOtaStrategy::None;
    heartbeat.otaRollbackCapable = heartbeat.otaCapable &&
                                   link_.otaRollbackCapable();
    heartbeat.otaBootState = heartbeat.otaCapable ? otaBootState_ : FlovaOtaBootState::Stable;
    if (heartbeat.otaBootState == FlovaOtaBootState::RolledBack)
      copy(heartbeat.otaRollbackReason, otaRollbackReason_);
    if (!copy(heartbeat.otaBootLayoutVersion,
              heartbeat.otaCapable ? link_.otaBootLayoutVersion() : "legacy"))
      return;
    strncpy(heartbeat.firmwareVersion, FLOVA_FIRMWARE_VERSION,
            sizeof(heartbeat.firmwareVersion) - 1);
    if (provisioningConfig_.firmwareTarget) {
      strncpy(heartbeat.firmwareTarget,
              provisioningConfig_.firmwareTarget,
              sizeof(heartbeat.firmwareTarget) - 1);
    }
    if (otaPendingRecordValid_ &&
        strcmp(otaPendingRecord_.version, FLOVA_FIRMWARE_VERSION) == 0) {
      heartbeat.runningReleaseId = otaPendingRecord_.releaseId;
      heartbeat.lastInstallId = otaPendingRecord_.installId;
    }
    if (link_.publishHeartbeat(heartbeat)) lastHeartbeatAt_ = now ? now : 1;
  }

  uint64_t nextControlMessageId() {
    return device_.originateMessageId();
  }

  void failBootstrap(const char* error) {
    configurationAckPending_ = false;
    const bool attemptWasInProgress = pending_.inProgress != 0;
    char previousError[flova::kProvisioningErrorBytes] = {};
    memcpy(previousError, pending_.lastError, sizeof(previousError) - 1);
    flova::markProvisioningFailure(pending_, error);
    if (strcmp(previousError, pending_.lastError) != 0) writeError(error);
    link_.disconnect();
    // Persist the transition once. Backoff retries keep counters in RAM and do
    // not rewrite flash repeatedly for an unchanged outage.
    if (attemptWasInProgress && !ManagedClaim::persistProgress(storage_, pending_)) {
      writeError("storage_failed");
      provisioningFallback();
      return;
    }
    // A local codec/configuration defect cannot be repaired by reconnecting.
    const auto failure = ManagedClaim::classify(error);
    if (failure == ManagedClaim::Failure::Stop) {
      lifecycle_ = FlovaLifecycle::Failed;
      FLOVA_LOG_ERROR(logger_, "[flova] bootstrap stopped: local configuration or codec failure");
      return;
    }
    // Only server-confirmed terminal credentials require a fresh setup session.
    // Network, clock, TLS, and socket failures retain the verified handoff.
    if (failure == ManagedClaim::Failure::FreshSetup) {
      resetPendingConfiguration();
      if (!ManagedClaim::discard(storage_)) writeError("storage_failed");
      provisioningFallback();
      return;
    }
    const uint32_t delayMs = bootstrapBackoff_.next(entropy_.byte());
    bootstrapRetryAt_ = millis() + delayMs;
    lifecycle_ = FlovaLifecycle::Backoff;
    FLOVA_LOGF_WARN(logger_, "[flova] bootstrap retry delay_ms=%lu reason=%s",
                    static_cast<unsigned long>(delayMs), pending_.lastError);
  }

  void resetPendingConfiguration() {
    flova::config::GenerationManifest pending = {};
    uint32_t active = 0;
    if (configurationStorage_.pendingManifest(pending) &&
        configurationStorage_.activeGeneration(active) &&
        pending.generation > active)
      configurationStorage_.discardGeneration(pending.generation);
    if (configurationMemory_) configurationMemory_->installer.reset();
  }

  void completeBootstrap(const FlovaLinkBootstrapCommitted& committed) {
    if (!ensureConfigurationMemory()) return;
    memset(&configurationMemory_->runtime, 0, sizeof(configurationMemory_->runtime));
    copyId(configurationMemory_->runtime.deviceId,
           sizeof(configurationMemory_->runtime.deviceId), committed.deviceId);
    flova::copyBounded(pending_.handoff.linkUrl,
                       configurationMemory_->runtime.linkUrl, true);
    flova::copyBounded(pending_.handoff.linkSecret,
                       configurationMemory_->runtime.linkSecret, true);
    configurationMemory_->runtime.generation = committed.generation;
    if (!configurationMemory_->runtime.deviceId[0]) {
      failBootstrap("bootstrap_device_id_missing");
      return;
    }
    flova::makeConfigurationImage(configurationMemory_->runtime,
                                  configurationMemory_->image);
    if (!storage_.write("config", &configurationMemory_->image,
                        sizeof(configurationMemory_->image))) {
      failBootstrap("configuration_storage_failed");
      return;
    }
    memset(&configurationMemory_->image, 0,
           sizeof(configurationMemory_->image));
    if (!storage_.read("config", &configurationMemory_->image,
                       sizeof(configurationMemory_->image)) ||
        !flova::verifyConfigurationImage(configurationMemory_->image)) {
      failBootstrap("configuration_verification_failed");
      return;
    }
    if (!ManagedClaim::discard(storage_) || !storage_.remove("prov_error")) {
      failBootstrap("configuration_cleanup_failed");
      return;
    }
    link_.disconnect();
    memset(&pending_, 0, sizeof(pending_));
    if (configurationVerifiedGeneration_ == committed.generation) {
      startConfigurationRestore(ConfigurationWorkMode::BootstrapApply,
                                committed.generation);
    } else {
      startConfigurationRestore(ConfigurationWorkMode::BootstrapRestore,
                                committed.generation);
    }
  }

  void serviceOtaBoot() {
    if (otaBootState_ != FlovaOtaBootState::Candidate) return;
    if (!link_.connected() || !device_.ready()) {
      otaHealthStartedAt_ = 0;
      return;
    }
    const uint32_t now = millis();
    if (!otaHealthStartedAt_) otaHealthStartedAt_ = now ? now : 1;
    const uint32_t elapsed = now - otaHealthStartedAt_;
    if (elapsed >= kOtaHealthDeadlineMs) {
      copy(otaRollbackReason_, "ota_health_timeout");
      link_.rollbackOtaBoot();
      return;
    }
    if (elapsed >= kOtaHealthWindowMs) {
      if (link_.confirmOtaBoot()) {
        otaBootState_ = FlovaOtaBootState::Stable;
        otaHealthStartedAt_ = 0;
      }
      return;
    }
  }

  void requestRestart(FlovaRestartReason reason) {
#if FLOVA_OFFLINE_GUARDRAIL_CAPACITY
    if (!device_.quiesceOfflineGuardrails()) {
      setLastError("guardrail_safe_write_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return;
    }
#endif
    restartReason_ = reason;
    if (!restartHandler_) {
      lifecycle_ = FlovaLifecycle::RestartRequired;
      return;
    }
    lifecycle_ = FlovaLifecycle::RestartScheduled;
    restartHandler_(restartContext_, reason);
  }

  static void copyId(char* output, size_t capacity, const FlovaLinkId& id) {
    if (!id.present) return;
    flova::formatUuidText(id.bytes, output, capacity);
  }

  template <size_t Capacity>
  static bool copy(char (&output)[Capacity], const char* input) {
    if (!input) input = "";
    const size_t length = strlen(input);
    if (length >= Capacity) {
      output[0] = 0;
      return false;
    }
    memcpy(output, input, length + 1);
    return true;
  }

  static bool validFirmwareTarget(const char* target) {
    if (!target || !target[0]) return false;
    const size_t length = strlen(target);
    if (length >= FLOVA_LINK_OTA_TARGET_BYTES) return false;
    for (size_t i = 0; i < length; ++i) {
      const char c = target[i];
      const bool alpha = c >= 'a' && c <= 'z';
      const bool digit = c >= '0' && c <= '9';
      if (!alpha && !digit && c != '_' && c != '-' && c != '.') return false;
    }
    return true;
  }

  void writeError(const char* error) {
    setLastError(error);
    FLOVA_LOGF_ERROR(logger_, "[flova] error=%s",
                     pending_.lastError[0] ? pending_.lastError : "unknown");
    storage_.write("prov_error", pending_.lastError,
                   sizeof(pending_.lastError));
  }

  void setLastError(const char* error) {
    flova::sanitizeProvisioningError(error, pending_.lastError);
  }

  void prepareProvisioningIdentity() {
    if (!provisioningConfig_.hardwareId || !provisioningConfig_.hardwareId[0]) {
      if (identity_.hardwareId(hardwareIdWorkspace_, sizeof(hardwareIdWorkspace_)))
        provisioningConfig_.hardwareId = hardwareIdWorkspace_;
    }
    if (!provisioningConfig_.firmwareTarget || !provisioningConfig_.firmwareTarget[0]) {
      provisioningConfig_.firmwareTarget = identity_.firmwareTarget();
    }
  }

  static bool pauseForHandshake(void* context) {
    FlovaClient& self = *static_cast<FlovaClient*>(context);
    // A live configuration transfer cannot overlap another connection. Keep
    // its verified active generation and abort only the transient workspace.
    if (self.configurationWork_.mode != ConfigurationWorkMode::None) return false;
    self.configurationAckPending_ = false;
    self.releaseConfigurationMemory();
    return self.device_.flushPersistence();
  }
  static bool resumeAfterHandshake(void*) { return true; }

  struct LiveSettings {
    // The Engine transfer supports four parameters. Larger custom transfers
    // retain boot activation rather than growing the phase workspace.
    static const size_t kCapacity = FLOVA_PARAMETER_CAPACITY < 4 ? FLOVA_PARAMETER_CAPACITY : 4;
    struct Update {
      flova::Device::ParameterState* target;
      flova::config::Value value;
    } updates[kCapacity];
    size_t count;
  };

  struct ConfigurationMemory {
    explicit ConfigurationMemory(FlovaLinkConfigurationStorage& storage)
        : installer(storage, kMaximumConfigurationRecords) {}
    flova::config::Installer installer;
    flova::config::Digest digest;
    union {
      flova::DeviceConfiguration runtime = {};
      LiveSettings settings;
    };
    union {
      flova::ConfigurationImage image = {};
      uint8_t validation[kValidationBytes];
    };
    union {
      FlovaLinkConfigurationRecord record = {};
      flova::config::Unit unit;
    };
  };
  bool ensureConfigurationMemory() {
    if (!configurationMemory_)
      configurationMemory_.create(configurationStorage_);
    if (configurationMemory_) return true;
    writeError("configuration_memory_unavailable");
    lifecycle_ = FlovaLifecycle::Failed;
    return false;
  }

  bool beginStorage() { return storage_.begin(); }
  struct ConfigurationDelta {
    uint32_t base = 0;
    uint32_t next = 0;
    uint32_t changed = 0;
    uint32_t count = 0;
    uint32_t copyUntil = 0;
  };
  ConfigurationDelta configurationDelta_;

  void releaseConfigurationMemory() {
    configurationMemory_.reset();
    configurationTransferActive_ = false;
    configurationDelta_ = ConfigurationDelta();
  }
  FlovaPhaseStorage<ConfigurationMemory> configurationMemory_;
  bool configurationTransferActive_ = false;
  bool configurationAckPending_ = false;
#if defined(FLOVA_EXTERNAL_CONFIGURATION_ENABLED)
  bool externalConfigurationMode_ = false;
  bool externalConfigurationPending_ = false;
  FlovaLinkConfigurationRecord externalConfigurationRecord_ = {};
  FlovaConfigurationReportHandler externalConfigurationReportHandler_ = nullptr;
  void* externalConfigurationReportContext_ = nullptr;
#endif

  ProvisioningConfig provisioningConfig_;
  FlovaClientLink& link_;
  FlovaProvisioningAdapter& provisioning_;
  FlovaNetworkRuntime& network_;
  FlovaTlsClockBootstrap& tlsClock_;
  FlovaBoardIdentity& identity_;
  flova::Storage& storage_;
  flova::Clock& clock_;
  flova::Logger& logger_;
  FlovaEntropySource& entropy_;
  FlovaLinkConfigurationStorage configurationStorage_;
  flova::Hardware& hardware_;
  flova::Device device_;
  FlovaLifecycle lifecycle_ = FlovaLifecycle::Idle;
  flova::ProvisioningHandoffImage pending_ = {};
  char hardwareIdWorkspace_[64] = {};
  char firmwareTargetWorkspace_[65] = {};
  uint32_t bootstrapStartedAt_ = 0;
  uint32_t activeConfigurationGeneration_ = 0;
  uint16_t activeConfigurationRecordCount_ = 0;
  uint16_t activeConfigurationSchemaVersion_ = 0;
  uint32_t configurationVerifiedGeneration_ = 0;
  uint32_t rejectedConfigurationGeneration_ = 0;
  uint8_t activeConfigurationChecksum_[32] = {};
  uint32_t configurationCommittedGeneration_ = 0;
  FlovaLinkConfigurationReport configurationReportWorkspace_ = {};
  uint32_t lastHeartbeatAt_ = 0;
  bool runtimeReported_ = false;
  bool networkSetup_ = false;
  bool networkSetupDraining_ = false;
  bool managedProvisioning_ = false;
  bool handoffAccepted_ = false;
  bool provisioningDuringNetworkStart_ = false;
  FlovaLinkOtaReport otaResult_ = {};
  FlovaLinkOtaOffer otaOfferWorkspace_ = {};
  bool otaResultPending_ = false;
  bool otaInstallPending_ = false;
  bool otaEnabled_ = false;
  FlovaOtaPendingRecord otaPendingRecord_ = {};
  bool otaPendingRecordValid_ = false;
  bool otaActivationFailurePending_ = false;
  FlovaOtaBootState otaBootState_ = FlovaOtaBootState::Stable;
  char otaRollbackReason_[FLOVA_LINK_TEXT_BYTES] = {};
  uint32_t otaHealthStartedAt_ = 0;
  size_t validationDatastreamCount_ = 0;
  ConfigurationWork configurationWork_ = {};
  FlovaRestartHandler restartHandler_ = nullptr;
  void* restartContext_ = nullptr;
  FlovaRestartReason restartReason_ = FlovaRestartReason::None;
  FlovaStatusListener statusListener_ = nullptr;
  void* statusContext_ = nullptr;
  bool statusSnapshotValid_ = false;
  FlovaStatusEvent statusEventWorkspace_ = {};
  uint32_t factoryResetRequestedAt_ = 0;
  char factoryResetCommandId_[FLOVA_LINK_TEXT_BYTES] = {};
};
