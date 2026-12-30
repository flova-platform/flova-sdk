#pragma once

// Shared forwarding methods for composition-based board facades.
// Keeps every facade strictly delegating to its private FlovaClient member
// without inheritance or platform-specific symbols.
#define FLOVA_CLIENT_FACADE_COMMON_METHODS(target)                                 \
  flova::ConnectionState state() const { return (target).state(); }                \
  void onConnected(void (*fn)()) { (target).onConnected(fn); }                     \
  void onDisconnected(void (*fn)()) { (target).onDisconnected(fn); }               \
  void onStateChange(void (*fn)(flova::ConnectionState)) {                         \
    (target).onStateChange(fn);                                                    \
  }                                                                                \
  void onError(void (*fn)(const char*)) { (target).onError(fn); }                  \
  template <typename T>                                                            \
  flova::Datastream<T> stream(const char* key) {                                   \
    return (target).template stream<T>(key);                                       \
  }                                                                                \
  template <typename T>                                                            \
  flova::Datastream<T> datastream(const char* key) {                               \
    return (target).template datastream<T>(key);                                   \
  }                                                                                \
  template <typename T>                                                            \
  flova::Setting<T> setting(const char* key, const T& value) {                     \
    return (target).template setting<T>(key, value);                               \
  }                                                                                \
  bool setFirmwareTarget(const char* value) {                                      \
    return (target).setFirmwareTarget(value);                                      \
  }                                                                                \
  bool logEvent(const char* code, const char* message = "") {                      \
    return (target).logEvent(code, message);                                       \
  }                                                                                \
  bool provisioning() const { return (target).provisioning(); }                    \
  bool networkConnected() const { return (target).networkConnected(); }            \
  bool tlsReady() const { return (target).tlsReady(); }                            \
  const uint8_t* deviceUuid() const { return (target).deviceUuid(); }              \
  bool connected() const { return (target).connected(); }                          \
  bool runtimeReady() const { return (target).runtimeReady(); }                    \
  bool ready() const { return (target).ready(); }                                  \
  FlovaPowerDownStatus prepareForPowerDown() {                                     \
    return (target).prepareForPowerDown();                                         \
  }                                                                                \
  bool restartRequired() const { return (target).restartRequired(); }              \
  FlovaRestartReason restartReason() const { return (target).restartReason(); }    \
  const char* lastError() const { return (target).lastError(); }                   \
  FlovaLifecycle lifecycle() const { return (target).lifecycle(); }                \
  const flova::Diagnostics& diagnostics() const { return (target).diagnostics(); } \
  flova::Device& device() { return (target).device(); }                            \
  void status(FlovaStatusSnapshot& output) const { (target).status(output); }      \
  void setStatusListener(FlovaStatusListener listener, void* context = nullptr) {  \
    (target).setStatusListener(listener, context);                                 \
  }                                                                                \
  void enableOta(bool enabled = true) { (target).setOtaEnabled(enabled); }         \
  void setOtaProfile(FlovaOtaStrategy strategy, const char* bootLayoutVersion,     \
                     bool rollbackCapable = false) {                               \
    (target).setOtaProfile(strategy, bootLayoutVersion, rollbackCapable);          \
  }
