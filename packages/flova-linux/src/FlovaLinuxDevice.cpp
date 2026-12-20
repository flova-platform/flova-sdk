#include <FlovaLinux.h>

#include <FlovaLinuxArduinoCompat.h>

#include <FlovaArduinoPlatform.h>
#include <FlovaEntropy.h>
#include <FlovaSdkVersion.h>
#include <adapters/ArduinoFlovaLink.h>

#include "FlovaLinuxPlatform.h"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <cstdlib>
#include <string.h>

namespace {

class Entropy final : public FlovaEntropySource {
 public:
  uint8_t byte() override {
    uint8_t value = 0;
    if (RAND_bytes(&value, sizeof(value)) == 1) return value;
    ERR_clear_error();
    return static_cast<uint8_t>(millis() ^ (++fallbackCounter_ * 131U) ^
                                reinterpret_cast<uintptr_t>(this));
  }

 private:
  uint32_t fallbackCounter_ = 0;
};

FlovaLinux::Config configFromEnvironment() {
  FlovaLinux::Config config = {std::getenv("FLOVA_LINK_URL"),
                              std::getenv("FLOVA_DEVICE_ID"),
                              std::getenv("FLOVA_DEVICE_SECRET"),
                              std::getenv("FLOVA_STATE_DIRECTORY")};
  if (!config.stateDirectory) config.stateDirectory = "/var/lib/flova/device";
  return config;
}

template <size_t N>
void copyOwned(const char* source, char (&dest)[N], bool& ok) {
  if (!source) {
    dest[0] = 0;
    ok = false;
    return;
  }
  const size_t length = strnlen(source, N);
  if (length >= N) {
    dest[0] = 0;
    ok = false;
    return;
  }
  memcpy(dest, source, length + 1);
}

}  // namespace

struct FlovaLinux::Impl {
  explicit Impl(const Config& input)
      : storage(input.stateDirectory),
        device(link, storage, clock, logger),
        settings(device, storage, errorHandler) {
    copyOwned(input.url, url, configValid);
    copyOwned(input.deviceId, deviceId, configValid);
    copyOwned(input.secret, secret, configValid);
  }
  ~Impl() {
    link.setSettingsHandler(nullptr, nullptr);
    OPENSSL_cleanse(secret, sizeof(secret));
  }

  bool begin() {
    if (started) return true;
    error = "";
    if (!configValid || !link.configure(url, deviceId, secret)) {
      error = "invalid_linux_device_config";
      return false;
    }
    // The facade owns durable file storage. Create/validate its directory before
    // Device::begin() attempts recovery or accepts commands requiring a ledger.
    if (!storage.begin()) {
      error = "storage_begin_failed";
      return false;
    }
    settings.attach(link);
    link.setConnectionAllowed(true);
    if (!device.begin()) {
      link.setSettingsHandler(nullptr, nullptr);
      link.setConnectionAllowed(false);
      error = "device_begin_failed";
      return false;
    }
    OPENSSL_cleanse(secret, sizeof(secret));
    started = true;
    return true;
  }

  void run() {
    if (!started) return;
    const uint64_t now = clock.milliseconds();
    if (link.connected() && now >= nextHeartbeat) {
      FlovaLinkHeartbeat heartbeat = {};
      if (!++heartbeatSequence) ++heartbeatSequence;
      heartbeat.messageId = heartbeatSequence;
      heartbeat.configurationGeneration = settings.revision();
      heartbeat.uptimeMs = static_cast<uint32_t>(now);
      static_assert(sizeof(FLOVA_SDK_VERSION) <= sizeof(heartbeat.firmwareVersion),
                    "FLOVA_SDK_VERSION exceeds firmwareVersion field");
      strncpy(heartbeat.firmwareVersion, FLOVA_SDK_VERSION,
              sizeof(heartbeat.firmwareVersion) - 1);
      strncpy(heartbeat.firmwareTarget, "linux",
              sizeof(heartbeat.firmwareTarget) - 1);
      strncpy(heartbeat.otaBootLayoutVersion, "none",
              sizeof(heartbeat.otaBootLayoutVersion) - 1);
      if (link.publishHeartbeat(heartbeat)) nextHeartbeat = now + 30000;
    }
    device.run();
    if (online != link.connected()) {
      online = link.connected();
      if (!online) nextHeartbeat = 0;
      auto callback = online ? connectedHandler : disconnectedHandler;
      if (callback) callback();
    }
    if (failures != link.connectionFailures()) {
      failures = link.connectionFailures();
      if (errorHandler) errorHandler(link.connectionError());
    }
  }

  const char* lastError() const {
    return error[0] ? error : link.connectionError();
  }

  void (*connectedHandler)() = nullptr;
  void (*disconnectedHandler)() = nullptr;
  void (*errorHandler)(const char*) = nullptr;
  char url[flova::kLinkUrlBytes] = {};
  char deviceId[flova::kDeviceIdBytes] = {};
  char secret[flova::kSecretTextBytes] = {};
  bool configValid = true;
  Entropy entropy;
  flova_linux::detail::LinuxPlatform platform;
  ArduinoFlovaLink link{platform, entropy};
  flova_linux::FileStorage storage;
  flova_linux::Clock clock;
  flova_linux::Logger logger;
  flova::Device device;
  FlovaManagedRegistry registry{device};
  uint16_t heartbeatSequence = 0;
  FlovaSettingsStore settings;
  uint64_t nextHeartbeat = 0;
  uint32_t failures = 0;
  bool online = false;
  bool started = false;
  const char* error = "";
};

FlovaLinux::FlovaLinux() : FlovaLinux(configFromEnvironment()) {}
FlovaLinux::FlovaLinux(const Config& config) : impl_(new Impl(config)) {}
FlovaLinux::~FlovaLinux() { delete impl_; }
const flova::Diagnostics& FlovaLinux::diagnostics() const { return impl_->device.diagnostics(); }
flova::Device& FlovaLinux::device() { return impl_->device; }
void FlovaLinux::onConnected(void (*fn)()) { impl_->connectedHandler = fn; }
void FlovaLinux::onDisconnected(void (*fn)()) { impl_->disconnectedHandler = fn; }
void FlovaLinux::onError(void (*fn)(const char*)) { impl_->errorHandler = fn; }
FlovaLinux::State FlovaLinux::state() const {
  if (!running()) return *lastError() ? State::Failed : State::Starting;
  if (ready()) return State::Online;
  return *lastError() ? State::Retrying : State::ConnectingCloud;
}
void FlovaLinux::notifyState() {
  const State current = state();
  if (current == previousState_) return;
  previousState_ = current;
  if (stateHandler_) stateHandler_(current);
}
bool FlovaLinux::begin() {
  const bool started = impl_->begin();
  notifyState();
  return started;
}
void FlovaLinux::run() {
  impl_->run();
  notifyState();
}
bool FlovaLinux::connected() const { return impl_->link.connected(); }
bool FlovaLinux::ready() const { return impl_->device.ready(); }
bool FlovaLinux::running() const { return impl_->started; }
const char* FlovaLinux::lastError() const { return impl_->lastError(); }
