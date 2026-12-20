#pragma once

#include <stddef.h>
#include <stdint.h>

#include <FlovaDatastreamHelpers.h>


class FlovaLinux {
 public:
  struct Config {
    const char* url;
    const char* deviceId;
    const char* secret;
    const char* stateDirectory;
  };

  FlovaLinux();
  explicit FlovaLinux(const Config& config);
  ~FlovaLinux();
  FlovaLinux(const FlovaLinux&) = delete;
  FlovaLinux& operator=(const FlovaLinux&) = delete;

  bool begin();
  void run();
  bool connected() const;
  bool ready() const;
  bool running() const;
  const char* lastError() const;
  const flova::Diagnostics& diagnostics() const;
  using State = flova::ConnectionState;
  State state() const;
  void onStateChange(void (*fn)(State)) { stateHandler_ = fn; }
  void onConnected(void (*fn)());
  void onDisconnected(void (*fn)());
  void onError(void (*fn)(const char*));

  template <typename T>
  flova::Setting<T> setting(const char* key, const T& defaultValue) {
    return device().setting<T>(key, defaultValue);
  }

  template <typename T>
  flova::Datastream<T> stream(const char* key) {
    return device().datastream<T>(key);
  }

 private:
  struct Impl;
  flova::Device& device();
  Impl* impl_;
  State previousState_ = State::Starting;
  void (*stateHandler_)(State) = nullptr;
  void notifyState();
};
