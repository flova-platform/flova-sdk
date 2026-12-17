#pragma once

#include <stddef.h>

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
}  // namespace flova

// The facade needs a small bootstrap lifecycle in addition to the portable
// Link contract. Board implementations provide it; the runtime never knows
// which TLS, Wi-Fi, or socket type is underneath.

class FlovaClientLink : public flova::Link {
 public:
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

// One snapshot implementation for every Link adapter, including Linux.
class FlovaSettingsStore {
 public:
  using ErrorHandler = void (*)(const char*);
  FlovaSettingsStore(flova::Device& device, flova::Storage& storage, ErrorHandler& handler)
      : device_(device), storage_(storage), errorHandler_(handler) {}
  uint32_t revision() const { return settingsRevision_; }
  void attach(FlovaClientLink& link) {
    restoreSettings();
    link.setSettingsHandler(applySettings, this);
  }

 private:
  flova::Device& device_;
  flova::Storage& storage_;
  ErrorHandler& errorHandler_;
  uint32_t settingsRevision_ = 0;

  using Result = FlovaSettingsResult;
  using Reader = flova::link::Reader;
  // Keep the original four-entry layout readable across firmware upgrades.
  template <size_t Width> struct LegacySettings {
    struct LegacyValue {
      flova::ValueType type;
      union { decltype(flova::Value::scalar) scalar; char text[Width]; };
    };
    struct Entry { char key[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1]; LegacyValue value; };
    uint32_t revision;
    struct { Entry entries[4]; uint8_t count; } values;
    uint32_t checksum;
  };

  // Flash image: revision, original wire snapshot, checksum. The same allocation
  // stages fragments; no array of worst-case text values is required.
  std::unique_ptr<uint8_t[]> image_;
  size_t total_ = 0, received_ = 0;
  static uint32_t digest(const uint8_t* bytes, size_t size) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
  }
  bool fits(size_t total) const {
    const size_t limit = storage_.capabilities().maxRecordBytes;
    // Reject oversized fragment declarations before allocating. Backends
    // without a reported record limit use the largest supported board record.
    return device_.parameterCount_ && total && total <= UINT32_MAX - 8 &&
           total + 8 <= (limit ? limit : 16384);
  }
  static Result applySettings(void* context, const flova::link::FrameView& frame) {
    auto& store = *static_cast<FlovaSettingsStore*>(context);
    const Result result = store.receive(frame);
    if (result != Result::Pending) store.image_.reset();
    return result;
  }
  Result receive(const flova::link::FrameView& frame) {
    if (!frame.messageId || frame.messageId > UINT32_MAX || frame.messageId < settingsRevision_ ||
        !frame.payloadLength) return Result::Rejected;
    const uint32_t revision = static_cast<uint32_t>(frame.messageId);
    size_t total = frame.payloadLength, offset = 0, bytes = total;
    if (!frame.payload[0]) {
      Reader r(frame);
      if (!r.expect(0) || !r.number(total) || !r.number(offset)) return Result::Rejected;
      bytes = r.remaining();
    }
    if (!bytes || !fits(total) || offset > total || bytes > total - offset) return Result::Rejected;
    if (!offset) {
      image_.reset();
      image_.reset(new (std::nothrow) uint8_t[total + 8]);
      if (!image_) return Result::Rejected;
      memcpy(image_.get(), &revision, 4);
      received_ = 0;
      total_ = total;
    }
    if (!image_ || received_ != offset || total_ != total || memcmp(image_.get(), &revision, 4))
      return Result::Rejected;
    memcpy(image_.get() + 4 + offset, frame.payload + frame.payloadLength - bytes, bytes);
    received_ += bytes;
    if (received_ < total) return Result::Pending;
    return installSettings(revision, false) ? Result::Applied : Result::Rejected;
  }
  bool stage(uint32_t revision) {
    Reader r(image_.get() + 4, total_);
    size_t count;
    if (!r.expect(1) || !r.number(count) || !count || count > device_.parameterCount_) return false;

    while (count--) {
      char key[FLOVA_MAX_DATASTREAM_KEY_LENGTH + 1];
      FlovaLinkValue v = {};
      if (!r.expect(4) || !r.text(key, 48) || !r.scalar(v) || !r.expect(revision)) return false;
      auto* target = device_.parameterFor(key);
      if (!target || target->seen) return false;
      target->seen = true;
      flova::Value value;
      switch (v.kind) {
        case FlovaLinkValueKind::Bool: value = flova::Value::from(v.data.boolean); break;
        case FlovaLinkValueKind::Int64: value = flova::Value::from(v.data.integer); break;
        case FlovaLinkValueKind::Float32: value = flova::Value::from(v.data.float32); break;
        case FlovaLinkValueKind::Float64: value = flova::Value::from(v.data.float64); break;
        case FlovaLinkValueKind::Text: value = flova::Value::from(flova::Text(v.data.text.bytes, v.data.text.length)); break;
      }
      if (target->valueType != value.type || !flova::validValue(value) ||
          (revision == settingsRevision_ && !(target->value == value))) return false;
      target->staged = value;
    }
    return r.done();
  }
  // Allocate and validate every value before touching storage. Commit only
  // shares already-owned bytes, so allocation failure cannot split a snapshot.
  struct Staging {
    flova::Device& device;
    bool commit;
    ~Staging() {
      for (auto* p = device.firstParameter_; p; p = p->next) {
        if (!p->seen) continue;
        if (commit) p->value = p->staged;
        p->staged = flova::Value();
        p->seen = false;
      }
    }
  };
  bool installSettings(uint32_t revision, bool restore) {
    Staging staging{device_, false};
    if (!revision || revision < settingsRevision_ || !stage(revision)) return false;
    if (revision == settingsRevision_) return true;
    if (!restore) {
      const uint32_t checksum = digest(image_.get(), total_ + 4);
      memcpy(image_.get() + total_ + 4, &checksum, 4);
      if (!storage_.write("settings", image_.get(), total_ + 8)) {
        if (errorHandler_) errorHandler_("settings_storage_failed");
        return false;
      }
    }
    staging.commit = true;
    settingsRevision_ = revision;
    return true;
  }
  void restoreSettings() {
    if (!device_.parameterCount_) return;
    const size_t size = storage_.recordSize("settings");
    if (size > 8 && fits(size - 8)) {
      image_.reset(new (std::nothrow) uint8_t[size]);
      total_ = size - 8;
      if (image_ && storage_.read("settings", image_.get(), size)) {
        uint32_t revision, checksum;
        memcpy(&revision, image_.get(), 4);
        memcpy(&checksum, image_.get() + size - 4, 4);
        if (digest(image_.get(), size - 4) == checksum && installSettings(revision, true)) {
          image_.reset();
          return;
        }
      }
      image_.reset();
    }
    restoreLegacy<48>(size) || restoreLegacy<64>(size) ||
        restoreLegacy<96>(size) || restoreLegacy<128>(size);
  }
  template <size_t Width> bool restoreLegacy(size_t size) {
    using Record = LegacySettings<Width>;
    if (size && size != sizeof(Record)) return false;
    FlovaPhaseStorage<Record> old;
    if (!old.create() || !storage_.read("settings", &*old, sizeof(*old)) || !old->revision ||
        old->checksum != digest(reinterpret_cast<const uint8_t*>(&*old), offsetof(Record, checksum)) ||
        !old->values.count || old->values.count > 4) return false;
    Staging staging{device_, false};
    for (size_t i = 0; i < old->values.count; ++i) {
      const auto& item = old->values.entries[i];
      if (!memchr(item.key, 0, sizeof(item.key))) return false;
      auto* target = device_.parameterFor(item.key);
      if (!target || target->seen || target->valueType != item.value.type) return false;
      target->seen = true;
      target->staged.type = item.value.type;
      if (item.value.type == flova::ValueType::Text) {
        if (!memchr(item.value.text, 0, Width)) return false;
        target->staged.text = flova::Text(item.value.text);
      } else {
        target->staged.scalar = item.value.scalar;
      }
      if (!flova::validValue(target->staged)) return false;
    }
    staging.commit = true;
    settingsRevision_ = old->revision;
    return true;
  }
};
