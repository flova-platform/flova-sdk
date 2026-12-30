#pragma once

#include <limits.h>
#include <stddef.h>

#include <FlovaConfiguration.h>
#include <FlovaDevice.h>
#include <FlovaPhaseStorage.h>
#include <FlovaEntropy.h>
#include <FlovaLinkMessages.h>

#include <FlovaLinkPayload.h>
#include <memory>

enum class FlovaSettingsResult { Rejected, Pending, Applied };

namespace flova {
enum class OtaInstallResult : uint8_t {
  Installed,
  DownloadFailed,
  HashMismatch,
  FlashFailed,
  ResourceUnavailable
};
namespace detail {
inline bool fromLinkValue(Value& output, const FlovaLinkValue& value) {
  switch (value.kind) {
    case FlovaLinkValueKind::Bool:
      output = Value::from(value.data.boolean);
      return true;
    case FlovaLinkValueKind::Int64:
      output = Value::from(value.data.integer);
      return true;
    case FlovaLinkValueKind::Float32:
      output = Value::from(value.data.float32);
      return true;
    case FlovaLinkValueKind::Float64:
      output = Value::from(value.data.float64);
      return true;
    case FlovaLinkValueKind::Text:
      // Deliver allocation failure to Device::apply for a negative reply.
      output = Value::from(Text(value.data.text.bytes, value.data.text.length));
      return true;
  }
  return false;
}
}  // namespace detail
}  // namespace flova

// The facade needs a small bootstrap lifecycle in addition to the portable
// Link contract. Board implementations provide it; the runtime never knows
// which TLS, Wi-Fi, or socket type is underneath.

class FlovaClientLink : public flova::Link {
 public:
  // Borrowed 16-byte UUID, when the transport exposes its configured identity.
  virtual const uint8_t* deviceUuid() const { return nullptr; }
  virtual void setHandshakeHandlers(bool (*)(void*), bool (*)(void*), void*) {}
  virtual bool configure(const char* url, const char* deviceId,
                         const char* secret) = 0;
  virtual bool beginBootstrap(const char* url, const char* token,
                              const char* hardwareId,
                              const char* firmwareTarget,
                              const char* secret) = 0;
  virtual void pollBootstrap() = 0;
  virtual bool takeBootstrapCommitted(FlovaLinkBootstrapCommitted&) = 0;
  virtual bool takeBootstrapError(char* output, size_t capacity) = 0;
  using SettingsHandler = FlovaSettingsResult (*)(void*, const flova::link::FrameView&);
  virtual void setSettingsHandler(SettingsHandler, void*) {}
  virtual bool heartbeatConfirmed() const { return false; }
  virtual bool publishHeartbeat(const FlovaLinkHeartbeat& heartbeat) = 0;
  virtual bool lifecycleLogsSupported() const { return false; }
  virtual bool publishLifecycle(const FlovaLinkLifecycleReport&) { return false; }
  virtual bool takeLifecycleAck(uint64_t) { return false; }
  virtual bool publishLogEvent(const FlovaLinkLogEvent&) { return false; }
  virtual bool takeLogEventCompletion(uint64_t) { return false; }
  virtual uint32_t connectionAttempts() const { return 0; }
  virtual uint32_t connectionFailures() const { return 0; }
  virtual const char* connectionError() const { return ""; }
  virtual bool hasOtaOffer() const { return false; }
  virtual bool takeOtaOffer(FlovaLinkOtaOffer& offer) = 0;
  virtual bool publishOtaReport(const FlovaLinkOtaReport& report) = 0;
  virtual flova::OtaInstallResult installOta(
      const FlovaLinkOtaOffer& offer) = 0;
  // Platforms with a worker can stage OTA without blocking the device loop.
  // Returning false preserves the synchronous compatibility path.
  virtual bool beginOtaInstall(const FlovaLinkOtaOffer&) { return false; }
  virtual bool otaInstallInProgress() const { return false; }
  virtual bool takeOtaInstallResult(flova::OtaInstallResult&) { return false; }
  virtual uint32_t otaMaxImageBytes() const { return 0; }
  virtual FlovaOtaStrategy otaStrategy() const {
    return FlovaOtaStrategy::None;
  }
  virtual const char* otaBootLayoutVersion() const { return "legacy"; }
  virtual bool otaRollbackCapable() const { return false; }
  virtual FlovaOtaBootState otaBootState() const {
    return FlovaOtaBootState::Stable;
  }
  virtual bool confirmOtaBoot() { return false; }
  virtual bool rollbackOtaBoot() { return false; }
  // Board compositions may publish their actual boot layout and recovery
  // contract. The defaults describe the portable, non-transactional updater.
  virtual void setOtaProfile(FlovaOtaStrategy, const char*, bool) {}
  // Normal runtime may start before network and TLS prerequisites are ready.
  // Board links must not attempt a connection while this gate is closed.
  virtual void setConnectionAllowed(bool) {}
  virtual bool resourceRecoveryRequired() const { return false; }
  virtual void disconnect() = 0;
  // Explicit maintenance is independent of temporary handshake pauses.
  virtual bool maintenanceActive() const { return false; }
  virtual void beginMaintenance() { disconnect(); }
  virtual bool maintenanceReady() { return true; }
  virtual bool maintenanceFailed() const { return false; }
  virtual void endMaintenance() {}
};

namespace flova {
namespace detail {
class BorrowedManagedLink {
 public:
  BorrowedManagedLink(FlovaEntropySource&, FlovaClientLink& link) : link_(link) {}
  FlovaClientLink& link() { return link_; }

 private:
  FlovaClientLink& link_;
};
}  // namespace detail
}  // namespace flova

// Registration storage shared by managed ESP and Linux clients. The portable
// runtime can also be used alone with just its static reserves.
class FlovaManagedRegistry {
  flova::Device& device_;
 public:
  explicit FlovaManagedRegistry(flova::Device& device) : device_(device) {
    device_.allocatePage_ = []() { return new (std::nothrow) flova::Device::StreamPage; };
    device_.allocateParameter_ = []() { return new (std::nothrow) flova::Device::ParameterState; };
  }
  FlovaManagedRegistry(const FlovaManagedRegistry&) = delete;
  FlovaManagedRegistry& operator=(const FlovaManagedRegistry&) = delete;
  ~FlovaManagedRegistry() {
    device_.allocatePage_ = nullptr;
    while (device_.pages_) {
      auto* page = device_.pages_;
      device_.pages_ = page->next;
      delete page;
    }
    if (device_.count_ > flova::kMaxDatastreams) device_.count_ = flova::kMaxDatastreams;
    device_.allocateParameter_ = nullptr;
    // The static reserve is consumed first. Later registrations are prepended.
    while (device_.parameterCount_ > FLOVA_PARAMETER_CAPACITY) {
      auto* entry = device_.firstParameter_;
      device_.firstParameter_ = entry->next;
      --device_.parameterCount_;
      delete entry;
    }
  }
};

#include <FlovaSettingsStore.h>
