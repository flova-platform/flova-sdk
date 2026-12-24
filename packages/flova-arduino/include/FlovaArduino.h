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
#include <FlovaLinkPayload.h>
#include "FlovaSdkVersion.h"
#include <FlovaConfiguration.h>
#include <FlovaClientLink.h>
#include <FlovaArduinoPlatform.h>
#include <FlovaProvisioningHandoff.h>
#include <FlovaHardware.h>
#include <FlovaStatusTypes.h>
#include "adapters/ArduinoFlovaServices.h"
#include "FlovaProvisioningAdapter.h"
#include "FlovaManagedClaim.h"
#include "FlovaRuntimeServices.h"
#include "FlovaRetryBackoff.h"
#include "FlovaRecovery.h"

#ifndef FLOVA_FIRMWARE_VERSION
#define FLOVA_FIRMWARE_VERSION FLOVA_VERSION
#endif

#include "FlovaFirmwareMetadata.h"
#include "FlovaStartup.h"

static_assert(sizeof(FLOVA_FIRMWARE_VERSION) <= FLOVA_LINK_OTA_VERSION_BYTES,
              "FLOVA_FIRMWARE_VERSION exceeds FLOVA_LINK_OTA_VERSION_BYTES");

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
        hardware_(hardware), device_(link_, storage_, clock_, logger_) {
    hardware_.attach(device_);
    hardware_.setFactoryResetHandler(handlePhysicalFactoryReset, this);
    device_.setFactoryResetHandler(handleFactoryResetCommand, this);
  }

  ~FlovaClient() {
    link_.setSettingsHandler(nullptr, nullptr);
    device_.detachLink();
    provisioning_.clearHandler();
    hardware_.setFactoryResetHandler(nullptr, nullptr);
    hardware_.detach(device_);
  }

  bool begin(bool allowProvisioning = false) {
#if defined(FLOVA_OTA_METADATA_ENABLED) && FLOVA_OTA_METADATA_ENABLED
    flovaFirmwareMetadataRuntimePointer = flovaFirmwareMetadataTag();
#endif
    if (lifecycle_ != FlovaLifecycle::Idle) return false;
    link_.streamCapacity(device_.datastreamCapacity());
    uint64_t bootId = 0;
    for (size_t i = 0; i < sizeof(bootId); ++i) bootId = (bootId << 8) | entropy_.byte();
    lifecycleLog_.begin(bootId);
    lifecycleLog_.append(0, identity_.resetReason(), 0, clock_.milliseconds());
    captureStatus(statusEventWorkspace_.previous);
    statusSnapshotValid_ = true;
    flovaPrintStartup();
    managedProvisioning_ = allowProvisioning;
    lastError_[0] = 0;
    if (!beginStorage()) {
      setLastError("storage_begin_failed");
      FLOVA_LOG_ERROR(logger_, "[flova] lifecycle failed reason=storage_begin_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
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

    // The existing checksummed credential image is independent of the
    // optional policy banks. Read it without constructing an installer.
    FlovaPhaseStorage<flova::ConfigurationImage> identity;
    if (!identity.create()) {
      writeError("identity_memory_unavailable");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    const bool hasIdentity =
        storage_.read("config", &*identity, sizeof(*identity)) &&
        flova::verifyConfigurationImage(*identity);
    const bool hasPending = pending_.create() && ManagedClaim::read(storage_, *pending_);
    if (!hasPending) pending_.reset();
    memset(&otaPendingRecord_, 0, sizeof(otaPendingRecord_));
    otaPendingRecordValid_ =
        storage_.read("ota_pending", &otaPendingRecord_, sizeof(otaPendingRecord_)) &&
        otaPendingRecord_.magic == kOtaPendingMagic &&
        otaPendingRecord_.installId.present && otaPendingRecord_.releaseId.present &&
        memchr(otaPendingRecord_.version, 0, sizeof(otaPendingRecord_.version)) != nullptr &&
        otaPendingRecord_.version[0];
    otaActivationFailurePending_ =
        otaPendingRecordValid_ && strcmp(otaPendingRecord_.version, FLOVA_FIRMWARE_VERSION) != 0;
    otaBootState_ = link_.otaBootState();
    otaRollbackReason_[0] = 0;
    if (otaActivationFailurePending_) {
      otaBootState_ = FlovaOtaBootState::RolledBack;
      copy(otaRollbackReason_, "ota_activation_failed");
    }

    if (hasIdentity) FLOVA_LOG_INFO(logger_, "[flova] stored identity accepted");
    else FLOVA_LOG_INFO(logger_, "[flova] stored identity absent_or_invalid");

    if (hasPending && !hasIdentity) return startManagedClaim(ClaimStart::BootResume);

    if (hasIdentity) {
      pending_.reset();
      if (hasPending) ManagedClaim::discard(storage_);
      if (!configureIdentity(identity->configuration)) return false;
      identity.reset();
      return beginSavedRuntime();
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

  using State = flova::ConnectionState;
  State state() const {
    if (lifecycle_ == FlovaLifecycle::Failed) return State::Failed;
    if (lifecycle_ == FlovaLifecycle::Idle) return State::Starting;
    if (networkSetup_ || provisioning()) return State::Provisioning;
    if (otaActive()) return State::Updating;
    if (!network_.connected()) return State::ConnectingNetwork;
    if (!tlsClock_.ready()) return State::SynchronizingTime;
    if (ready()) return State::Online;
    return *lastError() ? State::Retrying : State::ConnectingCloud;
  }
  void onConnected(void (*fn)()) { connectedHandler_ = fn; }
  void onDisconnected(void (*fn)()) { disconnectedHandler_ = fn; }
  void onStateChange(void (*fn)(State)) { stateHandler_ = fn; }
  void onError(void (*fn)(const char*)) { errorHandler_ = fn; }

  // Only the managed board owns its radio and restart policy. Disarm a
  // recovery restart across boots until a stable, acknowledged session.
  template<class Network>
  void recoverManaged(Network& network) {
    using Recovery = flova::detail::Recovery;
    if (!runtimeReady() || networkSetup_ || otaActive() || link_.maintenanceActive()) return;
    const uint32_t now = millis();
    if (link_.heartbeatConfirmed() && connected()) {
      recovery_.healthy();
      if (!healthyTracking_) {
        healthyTracking_ = true;
        healthySince_ = now;
      }
      if (recoveryBlocked_ && static_cast<uint32_t>(now - healthySince_) >= 60000UL &&
          storage_.remove("recovery_lock"))
        recoveryBlocked_ = false;
      return;
    }
    healthyTracking_ = false;
    healthySince_ = 0;
    if (link_.connectionFailures() == recoveryFailures_) return;
    recoveryFailures_ = link_.connectionFailures();
    const char* error = link_.connectionError();
    if (!error) error = "";
    const bool networkFailure = !strcmp(error, "link_dns_failed") ||
                                !strcmp(error, "link_tcp_failed") ||
                                !strcmp(error, "link_open_timeout");
    const auto reason = link_.resourceRecoveryRequired() ? Recovery::Failure::Memory :
        networkFailure ? Recovery::Failure::Network : Recovery::Failure::Remote;
    const auto action = recovery_.failed(now, reason);
    if (action == Recovery::Action::Restart && !recoveryBlocked_) {
      const uint32_t marker = 1;
      if (storage_.write("recovery_lock", &marker, sizeof(marker))) {
        recoveryBlocked_ = true;
        requestRestart(FlovaRestartReason::ResourceRecovery);
      }
    } else if (action == Recovery::Action::Rejoin || action == Recovery::Action::ResetStation) {
      link_.disconnect();
      network.recoverStation(action == Recovery::Action::ResetStation);
    }
  }

  void run() {
    runLifecycle();
    dispatchStatusChanges();
    dispatchConnection();
    drainLifecycleLog();
    drainLogEvent();
  }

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


    if (lifecycle_ == FlovaLifecycle::Backoff) {
      if (static_cast<int32_t>(millis() - bootstrapRetryAt_) < 0) return;
      if (!network_.connected() && !network_.begin()) {
        failBootstrap("network_start_failed");
        return;
      }
      lifecycle_ = FlovaLifecycle::WaitingForNetwork;
      bootstrapStartedAt_ = millis();
    }
    if (lifecycle_ == FlovaLifecycle::WaitingForNetwork) {
      if (pending_ && pending_->handoff.token[0]) {
        if (static_cast<uint32_t>(millis() - bootstrapStartedAt_) >= kBootstrapTimeoutMs) {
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
        if (!link_.beginBootstrap(pending_->handoff.linkUrl, pending_->handoff.token,
                                  provisioningConfig_.hardwareId,
                                  provisioningConfig_.firmwareTarget,
                                  pending_->handoff.linkSecret)) {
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
      FlovaLinkBootstrapCommitted committed = {};
      if (link_.takeBootstrapCommitted(committed)) {
        completeBootstrap(committed);
        return;
      }
      char error[flova::kProvisioningErrorBytes] = {};
      if (link_.takeBootstrapError(error, sizeof(error))) {
        failBootstrap(error[0] ? error : "bootstrap_rejected");
        return;
      }
      if (static_cast<uint32_t>(millis() - bootstrapStartedAt_) >= kBootstrapTimeoutMs) {
        failBootstrap("bootstrap_timeout");
      }
      return;
    }

    if (lifecycle_ == FlovaLifecycle::Runtime) {
      if (otaActive()) { serviceOtaInstall(); return; }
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
      const bool networkReady = !networkSetup_ && network_.connected() && tlsClock_.ready();
      link_.setConnectionAllowed(networkReady);
      hardware_.setConnected(link_.connected());
      if (!link_.applicationPaused()) hardware_.run();
      if (lifecycle_ != FlovaLifecycle::Runtime) return;
      device_.runLoop(true);
      if (lifecycle_ != FlovaLifecycle::Runtime) return;
      hardware_.serviceActuators(link_.connected() && !link_.applicationPaused());
      if (factoryResetPending_) {
        const auto resultStatus = device_.commandResultStatus(factoryResetCommandId_);
        const bool authRejected =
            !link_.connected() && strcmp(link_.connectionError(), "link_auth_rejected") == 0;
        if (resultStatus == flova::CommandResultStatus::Acknowledged || authRejected) {
          factoryReset();
          return;
        }
        if (resultStatus == flova::CommandResultStatus::Rejected ||
            static_cast<uint32_t>(millis() - factoryResetRequestedAt_) >= kFactoryResetConfirmTimeoutMs) {
          factoryResetPending_ = false;
          factoryResetRequestedAt_ = 0;
          factoryResetCommandId_[0] = 0;
        }
      }
      if (networkSetup_) return;
      processOta();
      if (otaActive()) return;
      serviceOtaBoot();
      reportRuntimeStatus();
    }
  }

 public:
  // Board-owned network replacement: never remove Flova configuration.
  bool beginNetworkSetup() {
    if (networkSetup_ || lifecycle_ != FlovaLifecycle::Runtime ||
        otaActive() ||
        otaResultPending_ || factoryResetPending_ || powerDownDraining_ ||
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
    if (networkSetup_ || otaActive() || powerDownDraining_) return false;
    if (link_.maintenanceActive()) link_.endMaintenance();
    link_.disconnect();
    device_.detachLink();
    device_.resetIdentityState();
    link_.setSettingsHandler(nullptr, nullptr);
    settings_.reset();
    if (!storage_.remove("settings") || !storage_.remove("config") || !ManagedClaim::discard(storage_) ||
        !storage_.remove("prov_error") || !storage_.remove("ota_pending")) {
      writeError("storage_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    handoffAccepted_ = false;
    provisioningDuringNetworkStart_ = false;
    otaResultPending_ = false;
    otaAcceptStartedAt_ = 0;
    otaOfferWorkspace_.reset();
    factoryResetPending_ = false;
    factoryResetRequestedAt_ = 0;
    factoryResetCommandId_[0] = 0;
    powerDownReady_ = false;
    otaPendingRecordValid_ = false;
    otaActivationFailurePending_ = false;
    logEvent_ = {};
    logEventAttempted_ = false;
    lifecycleLogSent_ = false;
    pending_.reset();
    lastError_[0] = 0;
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
           (pending_ && pending_->handoff.token[0]);
  }
  const char* lastError() const { return lastError_[0] ? lastError_ : link_.connectionError(); }
  FlovaLifecycle lifecycle() const { return lifecycle_; }
  bool connected() const { return link_.connected(); }
  bool networkConnected() const { return network_.connected(); }
  bool tlsReady() const { return tlsClock_.ready(); }
  bool runtimeReady() const { return lifecycle_ == FlovaLifecycle::Runtime; }
  bool ready() const { return lifecycle_ == FlovaLifecycle::Runtime && device_.ready(); }
  FlovaPowerDownStatus prepareForPowerDown() {
    if (powerDownReady_) return FlovaPowerDownStatus::Ready;
    if (!powerDownDraining_) {
      if (networkSetup_ || !ready() || otaActive() ||
          otaResultPending_ || factoryResetPending_ || device_.commandResultsPending())
        return FlovaPowerDownStatus::Busy;
      // Maintenance pauses application work and uses the existing bounded
      // transport drain. The board may enter its own power state only after
      // this method reports Ready.
      link_.beginMaintenance();
      powerDownDraining_ = true;
    }
    if (!link_.maintenanceReady()) return FlovaPowerDownStatus::Draining;
    if (link_.maintenanceFailed()) {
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
    if (!provisioning_.invalidateOfflineAccess()) return false;
    if (!network_.stop() || !network_.clearCredentials()) return false;
    link_.disconnect();
    hardware_.failSafe();
    if (!storage_.clear()) return false;
    factoryResetPending_ = false;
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
    if (!flova::link::validUtf8(reinterpret_cast<const uint8_t*>(message), messageLength))
      return false;
    memcpy(logEvent_.code, code, codeLength + 1);
    memcpy(logEvent_.message, message, messageLength + 1);
    logEvent_.bootId = lifecycleLog_.bootId();
    logEvent_.sequence = lifecycleLog_.nextSequence();
    logEvent_.messageId = nextControlMessageId();
    return true;
  }

 private:
  State previousState_ = State::Starting;
  flova::detail::Recovery recovery_;
  uint32_t healthySince_ = 0, recoveryFailures_ = 0;
  bool healthyTracking_ = false;
  bool recoveryBlocked_ = false;
  void (*connectedHandler_)() = nullptr;
  void (*disconnectedHandler_)() = nullptr;
  void (*stateHandler_)(State) = nullptr;
  void (*errorHandler_)(const char*) = nullptr;

  State stateFromSnapshot(const FlovaStatusSnapshot& s) const {
    if (s.lifecycle == FlovaLifecycle::Failed) return State::Failed;
    if (s.lifecycle == FlovaLifecycle::Idle) return State::Starting;
    if (networkSetup_ || provisioning()) return State::Provisioning;
    if (otaActive()) return State::Updating;
    if (!s.networkConnected) return State::ConnectingNetwork;
    if (!s.tlsReady) return State::SynchronizingTime;
    if (s.ready) return State::Online;
    return *s.errorCode ? State::Retrying : State::ConnectingCloud;
  }

  void dispatchConnection() {
    const State current = statusSnapshotValid_
                              ? stateFromSnapshot(statusEventWorkspace_.current)
                              : state();
    if (current == previousState_) return;
    const bool left = previousState_ == State::Online;
    previousState_ = current;
    if (left && disconnectedHandler_) disconnectedHandler_();
    if (current == State::Online && connectedHandler_) connectedHandler_();
    if (stateHandler_) stateHandler_(current);
  }

  static uint32_t errorDetail(const char* code) {
    if (!code || !*code) return 0;
    // Indices 2..14 are aligned with server-side numeric error detail enums.
    // Keep slot 9 preserved so downstream detail codes (10..12) never shift.
    const char* const stages[] = {"link_dns_failed", "link_tcp_failed", "link_tls_failed",
      "insufficient_tls_heap", "link_transport_read_failed", "link_transport_write_failed", "link_auth_timeout",
      "link_heartbeat_timeout", "link_workspace_unavailable", "link_transport_write_failed",
      "link_auth_rejected", "link_open_timeout", "settings_storage_failed"};
    for (size_t i = 0; i < sizeof(stages) / sizeof(*stages); ++i)
      if (!strcmp(stages[i], code)) return i + 2;
    return 1;
  }

  void captureStatus(FlovaStatusSnapshot& output) const {
    output.lifecycle = lifecycle_;
    output.maintenance = link_.maintenanceActive();
    output.networkConnected = network_.connected();
    output.tlsReady = tlsClock_.ready();
    output.linkConnected = link_.connected();
    output.runtimeReady = lifecycle_ == FlovaLifecycle::Runtime;
    output.ready = output.runtimeReady && device_.ready();
    output.restartReason = restartReason_;
    output.configurationGeneration = settings_.revision();
    const char* error = lastError_;
    if (!*error && output.runtimeReady && !output.linkConnected && !networkSetup_ &&
        !output.maintenance && output.networkConnected && output.tlsReady)
      error = link_.connectionError();
    flova::Value::copy(output.errorCode, error);
  }

  void dispatchStatusChanges() {
    captureStatus(statusEventWorkspace_.current);
    if (!statusSnapshotValid_) {
      statusEventWorkspace_.previous = statusEventWorkspace_.current;
      statusSnapshotValid_ = true;
      return;
    }
    bool changed = false;
    if (statusEventWorkspace_.previous.maintenance != statusEventWorkspace_.current.maintenance) {
      changed = true;
      dispatchStatusEvent(FlovaStatusEventKind::MaintenanceChanged);
    }
    if (statusEventWorkspace_.previous.lifecycle != statusEventWorkspace_.current.lifecycle) {
      changed = true;
      dispatchStatusEvent(FlovaStatusEventKind::LifecycleChanged);
    }
    if (statusEventWorkspace_.previous.networkConnected != statusEventWorkspace_.current.networkConnected ||
        statusEventWorkspace_.previous.tlsReady != statusEventWorkspace_.current.tlsReady) {
      changed = true;
      dispatchStatusEvent(FlovaStatusEventKind::NetworkChanged);
    }
    if (statusEventWorkspace_.previous.linkConnected != statusEventWorkspace_.current.linkConnected) {
      changed = true;
      dispatchStatusEvent(FlovaStatusEventKind::LinkChanged);
    }
    if (statusEventWorkspace_.previous.runtimeReady != statusEventWorkspace_.current.runtimeReady ||
        statusEventWorkspace_.previous.ready != statusEventWorkspace_.current.ready) {
      changed = true;
      dispatchStatusEvent(FlovaStatusEventKind::ReadyChanged);
    }
    if (statusEventWorkspace_.previous.configurationGeneration != statusEventWorkspace_.current.configurationGeneration) {
      changed = true;
      dispatchStatusEvent(FlovaStatusEventKind::ConfigurationChanged);
    }
    if (strcmp(statusEventWorkspace_.previous.errorCode, statusEventWorkspace_.current.errorCode) != 0) {
      changed = true;
      dispatchStatusEvent(FlovaStatusEventKind::ErrorChanged);
    }
    if (changed) statusEventWorkspace_.previous = statusEventWorkspace_.current;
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
      case FlovaStatusEventKind::ErrorChanged:
        detail = errorDetail(s.errorCode);
        if (detail && errorHandler_) errorHandler_(s.errorCode);
        break;
      case FlovaStatusEventKind::MaintenanceChanged: detail = s.maintenance; break;
    }
    lifecycleLog_.append(static_cast<uint8_t>(kind) + 1, detail, s.configurationGeneration, clock_.milliseconds());
    if (statusListener_) statusListener_(statusContext_, statusEventWorkspace_);
  }

  void drainLifecycleLog() {
    if (link_.connectionAttempts() != loggedConnectionAttempts_) {
      loggedConnectionAttempts_ = link_.connectionAttempts();
      lifecycleLog_.append(9, loggedConnectionAttempts_, settings_.revision(), clock_.milliseconds());
    }
    if (link_.connectionFailures() != loggedConnectionFailures_) {
      loggedConnectionFailures_ = link_.connectionFailures();
      lifecycleLog_.append(10, loggedConnectionFailures_, settings_.revision(), clock_.milliseconds());
    }
    const flova::Diagnostics& d = device_.diagnostics();
    const uint32_t failures = d.storageFailures + d.queueOverflow + d.rejectedDeliveries + d.clockSyncFailures;
    if (failures != loggedDiagnosticFailures_) {
      lifecycleLog_.append(8, failures, settings_.revision(), clock_.milliseconds());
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
    if (logEventAttempted_ && static_cast<uint32_t>(now - logEventAttemptedAt_) < 5000UL) return;
    logEventAttemptedAt_ = now;
    logEventAttempted_ = true;
    // A failed send leaves the slot occupied for retry, just like a lost ACK.
    link_.publishLogEvent(logEvent_);
  }

  flova::LifecycleLog lifecycleLog_;
  uint32_t lifecycleLogSentAt_ = 0, loggedDiagnosticFailures_ = 0;
  uint32_t loggedConnectionAttempts_ = 0, loggedConnectionFailures_ = 0;
  bool lifecycleLogSent_ = false;
  FlovaLinkLogEvent logEvent_ = {};
  uint32_t logEventAttemptedAt_ = 0;
  bool logEventAttempted_ = false;

  bool powerDownDraining_ = false;
  bool powerDownReady_ = false;
  flova::RetryBackoff bootstrapBackoff_;
  uint32_t bootstrapRetryAt_ = 0;
  static const uint32_t kBootstrapTimeoutMs = 30000UL;
  static const uint32_t kOtaHealthWindowMs = 30000UL;
  static const uint32_t kOtaHealthDeadlineMs = 120000UL;
  static const uint32_t kFactoryResetConfirmTimeoutMs = 60000UL;
  static const uint32_t kOtaPendingMagic = 0x4f544131UL;

  static FlovaProvisioningResponse handleProvisioning(
      void* context, const flova::ProvisioningHandoff& input) {
    if (!context) return FlovaProvisioningResponse::Invalid;
    return static_cast<FlovaClient*>(context)->provision(input);
  }

  static flova::WriteResult handleFactoryResetCommand(void* context,
                                                       const char* commandId) {
    FlovaClient* self = static_cast<FlovaClient*>(context);
    if (!self || self->factoryResetPending_)
      return flova::WriteResult::noChange();
    if (self->networkSetup_)
      return flova::WriteResult::reject("network_setup_active");
    if (!copy(self->factoryResetCommandId_, commandId))
      return flova::WriteResult::reject("factory_reset_invalid");
    if (!self->provisioning_.invalidateOfflineAccess())
      return flova::WriteResult::reject("storage_failed");
    self->factoryResetPending_ = true;
    self->factoryResetRequestedAt_ = millis();
    return flova::WriteResult::accept();
  }

  static void handlePhysicalFactoryReset(void* context) {
    FlovaClient* self = static_cast<FlovaClient*>(context);
    if (self) self->factoryReset();
  }

  bool ensurePending() {
    if (!pending_) {
      if (!pending_.create()) return false;
      memset(&*pending_, 0, sizeof(*pending_));
    }
    return true;
  }

  FlovaProvisioningResponse acceptProvisioning(
      const flova::ProvisioningHandoff& input) {
    if (!ensurePending()) {
      writeError("storage_failed");
      return FlovaProvisioningResponse::StorageFailed;
    }
    switch (ManagedClaim::accept(storage_, *pending_, input, entropy_, &provisioning_)) {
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

  bool configureIdentity(const flova::DeviceConfiguration& identity) {
    if (!link_.configure(identity.linkUrl, identity.deviceId, identity.linkSecret)) {
      writeError("runtime_link_configuration_failed");
      FLOVA_LOG_ERROR(logger_, "[flova] lifecycle failed reason=runtime_link_configuration_failed");
      lifecycle_ = FlovaLifecycle::Failed;
      return false;
    }
    return true;
  }

  bool beginSavedRuntime() {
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
    uint32_t marker = 0;
    recoveryBlocked_ = storage_.read("recovery_lock", &marker, sizeof(marker));
    settings_.attach(link_);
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
    if (!ensurePending()) {
      writeError("storage_failed");
      return provisioningFallback();
    }
    // A verified pending handoff can be retried safely after reset.
    if (source == ClaimStart::BootResume) pending_->inProgress = 0;
    flova::markProvisioningAttempt(*pending_);
    if (!ManagedClaim::persistProgress(storage_, *pending_)) {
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

  bool otaActive() const { return otaInstallPhase_ != OtaInstallPhase::Idle; }

  void clearOtaPendingRecord() {
    storage_.remove("ota_pending");
    otaPendingRecordValid_ = false;
  }

  void processOta() {
    if (link_.applicationPaused()) return;
    if (otaResultPending_) {
      if (link_.connected() && link_.publishOtaReport(otaResult_))
        otaResultPending_ = false;
      return;
    }
    if (!link_.hasOtaOffer()) return;
    if (!otaOfferWorkspace_.create()) return;
    if (!link_.takeOtaOffer(*otaOfferWorkspace_)) {
      otaOfferWorkspace_.reset();
      return;
    }
    const FlovaLinkOtaOffer& offer = *otaOfferWorkspace_;
    if (!offer.installId.present) {
      otaOfferWorkspace_.reset();
      return;
    }
    otaResult_ = FlovaLinkOtaReport();
    otaResult_.messageId = nextControlMessageId();
    otaResult_.installId = offer.installId;
    if (!otaEnabled_) {
      otaOfferWorkspace_.reset();
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "ota_not_enabled",
              sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
    const uint32_t maxImageBytes = link_.otaMaxImageBytes();
    if (!maxImageBytes || offer.sizeBytes > maxImageBytes) {
      otaOfferWorkspace_.reset();
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "ota_image_too_large",
              sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
    if (!offer.releaseId.present || !offer.sizeBytes ||
        strncmp(offer.url, "https://", 8) != 0 ||
        (offer.firmwareTarget[0] && provisioningConfig_.firmwareTarget &&
         strcmp(offer.firmwareTarget, provisioningConfig_.firmwareTarget) != 0)) {
      otaOfferWorkspace_.reset();
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "ota_offer_invalid",
              sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
    memset(&otaPendingRecord_, 0, sizeof(otaPendingRecord_));
    otaPendingRecord_.magic = kOtaPendingMagic;
    otaPendingRecord_.installId = offer.installId;
    otaPendingRecord_.releaseId = offer.releaseId;
    if (!copy(otaPendingRecord_.version, offer.version)) {
      otaOfferWorkspace_.reset();
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "ota_offer_invalid",
              sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
    if (!storage_.write("ota_pending", &otaPendingRecord_, sizeof(otaPendingRecord_))) {
      otaOfferWorkspace_.reset();
      otaResult_.status = FlovaLinkResultStatus::Error;
      strncpy(otaResult_.errorCode, "storage_failed",
              sizeof(otaResult_.errorCode) - 1);
      otaResultPending_ = true;
      return;
    }
    decltype(otaPendingRecord_) verified;
    memset(&verified, 0, sizeof(verified));
    if (!storage_.read("ota_pending", &verified, sizeof(verified)) ||
        memcmp(&verified, &otaPendingRecord_, sizeof(verified)) != 0) {
      clearOtaPendingRecord();
      otaOfferWorkspace_.reset();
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
      // Retain offer and retry sending Accepted once write backpressure clears.
      otaResult_ = accepted;
      otaAcceptStartedAt_ = millis();
      otaInstallPhase_ = OtaInstallPhase::Accepting;
      return;
    }
    otaInstallPhase_ = OtaInstallPhase::Draining;
    link_.beginMaintenance();
  }

  void serviceOtaInstall() {
    if (otaInstallPhase_ == OtaInstallPhase::Accepting) {
      if (link_.connected() && link_.publishOtaReport(otaResult_)) {
        otaInstallPhase_ = OtaInstallPhase::Draining;
        link_.beginMaintenance();
        return;
      }
      if (!link_.connected() ||
          static_cast<uint32_t>(millis() - otaAcceptStartedAt_) >= 5000UL) {
        clearOtaPendingRecord();
        otaOfferWorkspace_.reset();
        otaInstallPhase_ = OtaInstallPhase::Idle;
        otaResultPending_ = false;
      }
      return;
    }
    if (otaInstallPhase_ == OtaInstallPhase::Installing) {
      if (link_.otaInstallInProgress()) return;
      flova::OtaInstallResult result = flova::OtaInstallResult::DownloadFailed;
      finishOtaResult(link_.takeOtaInstallResult(result)
                          ? result
                          : flova::OtaInstallResult::DownloadFailed);
      return;
    }

    if (!link_.maintenanceReady()) return;
    if (link_.maintenanceFailed()) {
      finishOtaResult(flova::OtaInstallResult::DownloadFailed);
    } else if (!otaOfferWorkspace_) {
      finishOtaResult(flova::OtaInstallResult::ResourceUnavailable);
    } else if (link_.beginOtaInstall(*otaOfferWorkspace_)) {
      otaInstallPhase_ = OtaInstallPhase::Installing;
    } else {
      finishOtaResult(link_.installOta(*otaOfferWorkspace_));
    }
  }

  void finishOtaResult(const flova::OtaInstallResult result) {
    otaInstallPhase_ = OtaInstallPhase::Idle;
    otaOfferWorkspace_.reset();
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
    clearOtaPendingRecord();
    otaResultPending_ = true;
  }

  void reportRuntimeStatus() {
    if (factoryResetPending_) return;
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
        clearOtaPendingRecord();
        otaActivationFailurePending_ = false;
      }
      runtimeReported_ = true;
      heartbeatSent_ = false;
      lastHeartbeatAt_ = 0;
    }
    if (heartbeatSent_ && static_cast<uint32_t>(now - lastHeartbeatAt_) < 30000UL) return;
    FlovaLinkHeartbeat heartbeat = {};
    // Durable records use nonce-prefixed IDs. Heartbeat IDs only live in this session.
    if (!++heartbeatSequence_) ++heartbeatSequence_;
    heartbeat.messageId = heartbeatSequence_;
    heartbeat.configurationGeneration = settings_.revision();
    heartbeat.uptimeMs = now;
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
    if (link_.publishHeartbeat(heartbeat)) {
      heartbeatSent_ = true;
      lastHeartbeatAt_ = now;
    }
  }

  uint16_t heartbeatSequence_ = 0;
  uint64_t nextControlMessageId() {
    return device_.originateMessageId();
  }

  void failBootstrap(const char* error) {
    const bool attemptWasInProgress = pending_ && pending_->inProgress != 0;
    char previousError[flova::kProvisioningErrorBytes] = {};
    flova::Value::copy(previousError, lastError_);
    if (pending_) flova::markProvisioningFailure(*pending_, error);
    setLastError(error);
    if (strcmp(previousError, lastError_) != 0) writeError(error);
    link_.disconnect();
    // Persist the transition once. Backoff retries keep counters in RAM and do
    // not rewrite flash repeatedly for an unchanged outage.
    if (attemptWasInProgress && !ManagedClaim::persistProgress(storage_, *pending_)) {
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
      if (!ManagedClaim::discard(storage_)) writeError("storage_failed");
      pending_.reset();
      provisioningFallback();
      return;
    }
    const uint32_t delayMs = bootstrapBackoff_.next(entropy_.byte());
    bootstrapRetryAt_ = millis() + delayMs;
    lifecycle_ = FlovaLifecycle::Backoff;
    FLOVA_LOGF_WARN(logger_, "[flova] bootstrap retry delay_ms=%lu reason=%s",
                    static_cast<unsigned long>(delayMs), lastError_);
  }

  void completeBootstrap(const FlovaLinkBootstrapCommitted& committed) {
    if (!pending_) return failBootstrap("bootstrap_state_missing");
    FlovaPhaseStorage<flova::ConfigurationImage> identity;
    if (!identity.create()) return failBootstrap("identity_memory_unavailable");
    auto& credentials = identity->configuration;
    copyId(credentials.deviceId, sizeof(credentials.deviceId), committed.deviceId);
    flova::copyBounded(pending_->handoff.linkUrl, credentials.linkUrl, true);
    flova::copyBounded(pending_->handoff.linkSecret, credentials.linkSecret, true);
    credentials.generation = 0;
    if (!credentials.deviceId[0]) return failBootstrap("bootstrap_device_id_missing");
    flova::makeConfigurationImage(credentials, *identity);
    const uint32_t expected = identity->checksum;
    if (!storage_.write("config", &*identity, sizeof(*identity)))
      return failBootstrap("configuration_storage_failed");
    *identity = {};
    if (!storage_.read("config", &*identity, sizeof(*identity)) ||
        !flova::verifyConfigurationImage(*identity) || identity->checksum != expected)
      return failBootstrap("configuration_verification_failed");
    if (!ManagedClaim::discard(storage_) || !storage_.remove("prov_error")) {
      failBootstrap("configuration_cleanup_failed");
      return;
    }
    link_.disconnect();
    pending_.reset();
    lastError_[0] = 0;
    bootstrapBackoff_.reset();
    if (!configureIdentity(identity->configuration)) return;
    identity.reset();
    beginDeviceRuntime();
  }

  void serviceOtaBoot() {
    if (otaBootState_ != FlovaOtaBootState::Candidate) return;
    const uint32_t now = millis();
    if (!otaBootTimerStarted_) {
      otaBootTimerStarted_ = true;
      otaBootStartedAt_ = now;
    }
    if (static_cast<uint32_t>(now - otaBootStartedAt_) >= kOtaHealthDeadlineMs) {
      copy(otaRollbackReason_, "ota_health_timeout");
      link_.rollbackOtaBoot();
      return;
    }
    if (!link_.connected() || !device_.ready()) {
      otaHealthy_ = false;
      otaHealthySince_ = 0;
      return;
    }
    if (!otaHealthy_) {
      otaHealthy_ = true;
      otaHealthySince_ = now;
    }
    if (static_cast<uint32_t>(now - otaHealthySince_) >= kOtaHealthWindowMs) {
      if (link_.confirmOtaBoot()) {
        otaBootState_ = FlovaOtaBootState::Stable;
        otaBootTimerStarted_ = false;
        otaBootStartedAt_ = 0;
        otaHealthy_ = false;
        otaHealthySince_ = 0;
      }
      return;
    }
  }

  void requestRestart(FlovaRestartReason reason) {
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
                     lastError_[0] ? lastError_ : "unknown");
    storage_.write("prov_error", lastError_, sizeof(lastError_));
  }

  void setLastError(const char* error) {
    if (!error || !error[0]) {
      lastError_[0] = 0;
      if (pending_) pending_->lastError[0] = 0;
      return;
    }
    flova::sanitizeProvisioningError(error, lastError_);
    if (pending_) flova::sanitizeProvisioningError(error, pending_->lastError);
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

  bool beginStorage() { return storage_.begin(); }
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
  flova::Hardware& hardware_;
  flova::Device device_;
  FlovaManagedRegistry registry_{device_};
  FlovaSettingsStore settings_{device_, storage_, errorHandler_};
  FlovaPhaseStorage<flova::ProvisioningHandoffImage> pending_;
  FlovaPhaseStorage<FlovaLinkOtaOffer> otaOfferWorkspace_;
  FlovaLinkOtaReport otaResult_ = {};
  FlovaOtaPendingRecord otaPendingRecord_ = {};
  FlovaStatusEvent statusEventWorkspace_ = {};
  FlovaRestartHandler restartHandler_ = nullptr;
  void* restartContext_ = nullptr;
  FlovaStatusListener statusListener_ = nullptr;
  void* statusContext_ = nullptr;
  uint32_t bootstrapStartedAt_ = 0;
  uint32_t lastHeartbeatAt_ = 0;
  uint32_t otaAcceptStartedAt_ = 0;
  uint32_t otaBootStartedAt_ = 0;
  uint32_t otaHealthySince_ = 0;
  uint32_t factoryResetRequestedAt_ = 0;
  char lastError_[flova::kProvisioningErrorBytes] = {};
  char hardwareIdWorkspace_[64] = {};
  char firmwareTargetWorkspace_[FLOVA_LINK_OTA_TARGET_BYTES] = {};
  char otaRollbackReason_[FLOVA_LINK_CODE_BYTES] = {};
  char factoryResetCommandId_[37] = {};
  enum class OtaInstallPhase : uint8_t { Idle, Accepting, Draining, Installing };
  FlovaLifecycle lifecycle_ = FlovaLifecycle::Idle;
  OtaInstallPhase otaInstallPhase_ = OtaInstallPhase::Idle;
  FlovaOtaBootState otaBootState_ = FlovaOtaBootState::Stable;
  FlovaRestartReason restartReason_ = FlovaRestartReason::None;
  bool heartbeatSent_ = false;
  bool runtimeReported_ = false;
  bool networkSetup_ = false;
  bool networkSetupDraining_ = false;
  bool managedProvisioning_ = false;
  bool handoffAccepted_ = false;
  bool provisioningDuringNetworkStart_ = false;
  bool otaResultPending_ = false;
  bool otaEnabled_ = FLOVA_ENABLE_OTA != 0;
  bool otaPendingRecordValid_ = false;
  bool otaActivationFailurePending_ = false;
  bool otaBootTimerStarted_ = false;
  bool otaHealthy_ = false;
  bool statusSnapshotValid_ = false;
  bool factoryResetPending_ = false;
};
