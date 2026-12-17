#include <FlovaLinux.h>

#include <FlovaLinuxArduinoCompat.h>

#include <FlovaArduinoPlatform.h>
#include <FlovaEntropy.h>
#include <FlovaSdkVersion.h>
#include <adapters/ArduinoFlovaLink.h>

#include "FlovaLinuxPlatform.h"

#include <openssl/rand.h>
#include <cstdlib>

namespace {

class Entropy final : public FlovaEntropySource {
 public:
  uint8_t byte() override {
    uint8_t value = 0;
    if (RAND_bytes(&value, sizeof(value)) == 1) return value;
    return static_cast<uint8_t>(millis() ^ reinterpret_cast<uintptr_t>(this));
  }
};

FlovaLinux::Config configFromEnvironment() {
  FlovaLinux::Config config = {std::getenv("FLOVA_LINK_URL"),
                              std::getenv("FLOVA_DEVICE_ID"),
                              std::getenv("FLOVA_DEVICE_SECRET"),
                              std::getenv("FLOVA_STATE_DIRECTORY")};
  if (!config.stateDirectory) config.stateDirectory = "/var/lib/flova/device";
  return config;
}
}  // namespace

struct FlovaLinux::Impl::State {
  State(const Config& input, FlovaSettingsStore::ErrorHandler& handler)
      : config(input),
        storage(input.stateDirectory),
        device(link, storage, clock, logger), settings(device, storage, handler) {}
  ~State() { link.setSettingsHandler(nullptr, nullptr); }

  Config config;
  Entropy entropy;
  LinuxPlatform platform;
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

FlovaLinux::Impl::Impl(const Config& config) : state_(new State(config, errorHandler)) {}
FlovaLinux::Impl::~Impl() { delete state_; }

bool FlovaLinux::Impl::begin() {
  State& state = *state_;
  if (!state.config.url || !state.config.deviceId || !state.config.secret ||
      !state.link.configure(state.config.url, state.config.deviceId,
                            state.config.secret)) {
    state.error = "invalid_linux_device_config";
    return false;
  }
  // The facade owns durable file storage. Create/validate its directory before
  // Device::begin() attempts recovery or accepts commands requiring a ledger.
  if (!state.storage.begin()) {
    state.error = "storage_begin_failed";
    return false;
  }
  state.settings.attach(state.link);
  state.link.setConnectionAllowed(true);
  if (!state.device.begin()) {
    state.error = "device_begin_failed";
    return false;
  }
  state.started = true;
  return true;
}

void FlovaLinux::Impl::run() {
  State& state = *state_;
  if (!state.started) return;
  const uint64_t now = state.clock.milliseconds();
  if (state.link.connected() && now >= state.nextHeartbeat) {
    FlovaLinkHeartbeat heartbeat = {};
    if (!++state.heartbeatSequence) ++state.heartbeatSequence;
    heartbeat.messageId = state.heartbeatSequence;
    heartbeat.configurationGeneration = state.settings.revision();
    heartbeat.uptimeMs = static_cast<uint32_t>(now);
    strcpy(heartbeat.firmwareVersion, FLOVA_SDK_VERSION);
    strcpy(heartbeat.firmwareTarget, "linux");
    strcpy(heartbeat.otaBootLayoutVersion, "none");
    if (state.link.publishHeartbeat(heartbeat)) state.nextHeartbeat = now + 30000;
  }
  state.device.run();
  if (state.online != connected()) {
    state.online = connected();
    if (!state.online) state.nextHeartbeat = 0;
    auto callback = state.online ? connectedHandler : disconnectedHandler;
    if (callback) callback();
  }
  if (state.failures != state.link.connectionFailures()) {
    state.failures = state.link.connectionFailures();
    if (errorHandler) errorHandler(state.link.connectionError());
  }
}

bool FlovaLinux::Impl::connected() const { return state_->link.connected(); }
bool FlovaLinux::Impl::ready() const { return state_->device.ready(); }
bool FlovaLinux::Impl::running() const { return state_->started; }
const char* FlovaLinux::Impl::lastError() const {
  return state_->error[0] ? state_->error : state_->link.connectionError();
}
flova::Device& FlovaLinux::Impl::device() { return state_->device; }


FlovaLinux::FlovaLinux() : FlovaLinux(configFromEnvironment()) {}
FlovaLinux::FlovaLinux(const Config& config) : impl_(new Impl(config)) {}
FlovaLinux::~FlovaLinux() { delete impl_; }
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
bool FlovaLinux::connected() const { return impl_->connected(); }
bool FlovaLinux::ready() const { return impl_->ready(); }
bool FlovaLinux::running() const { return impl_->running(); }
const char* FlovaLinux::lastError() const { return impl_->lastError(); }
