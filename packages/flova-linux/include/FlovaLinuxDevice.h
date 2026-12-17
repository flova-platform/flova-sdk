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
  const flova::Diagnostics& diagnostics() const { return impl_->device().diagnostics(); }
  using State = flova::ConnectionState;
  State state() const;
  void onStateChange(void (*fn)(State)) { stateHandler_ = fn; }
  void onConnected(void (*fn)()) { impl_->connectedHandler = fn; }
  void onDisconnected(void (*fn)()) { impl_->disconnectedHandler = fn; }
  void onError(void (*fn)(const char*)) { impl_->errorHandler = fn; }

  template <typename T>
  flova::Setting<T> setting(const char* key, const T& defaultValue) {
    return impl_->device().setting<T>(key, defaultValue);
  }

  template <typename T>
  flova::Datastream<T> stream(const char* key) {
    return impl_->device().datastream<T>(key);
  }

 private:
  class Impl {
   public:
    explicit Impl(const Config& config);
    ~Impl();
    bool begin();
    void run();
    bool connected() const;
    bool ready() const;
    bool running() const;
    const char* lastError() const;
    flova::Device& device();
    void (*connectedHandler)() = nullptr;
    void (*disconnectedHandler)() = nullptr;
    void (*errorHandler)(const char*) = nullptr;

   private:
    struct State;
    State* state_;
  };
  Impl* impl_;
  State previousState_ = State::Starting;
  void (*stateHandler_)(State) = nullptr;
  void notifyState();
};
