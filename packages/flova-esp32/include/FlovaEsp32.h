#pragma once

#include <esp_system.h>

#include <FlovaEsp32BuildProfile.h>
#include <FlovaArduino.h>
#include <FlovaFacadeMacros.h>
#include <FlovaDatastreamHelpers.h>
#include <FlovaTlsRoots.h>
#include <FlovaEsp32Platform.h>
#include <FlovaEsp32Services.h>
#include <FlovaWifiProvisioning.h>
#include <FlovaProvisioningSecurity.h>
#if FLOVA_ENABLE_SOFTAP
#include <FlovaEsp32Provisioning.h>
#endif
#include <adapters/ArduinoFlovaLink.h>
#include <adapters/ArduinoFlovaManualHardware.h>

class FlovaEsp32Entropy : public FlovaEntropySource {
 public:
  uint8_t byte() override { return static_cast<uint8_t>(esp_random()); }
};

namespace flova {
namespace detail {

class FlovaEsp32OwnedLink {
 public:
  explicit FlovaEsp32OwnedLink(FlovaEsp32Entropy& entropy) : link_(platform_, entropy) {}
  FlovaClientLink& link() { return link_; }
  const uint8_t* deviceUuid() const { return link_.deviceUuid(); }

 private:
  FlovaEsp32Platform platform_;
  ArduinoFlovaLink link_;
};

template <typename Transport>
class ManagedEsp32 {
 public:
  template <typename... Args>
  explicit ManagedEsp32(const char* setupPassword, Args&... args)
      : transport_(entropy_, args...),
#if FLOVA_ENABLE_SOFTAP
        provisioning_(storage_, setupPassword),
#endif
        network_(storage_), identity_("custom_arduino_esp32"),
        client_(transport_.link(), provisioning_, network_, tlsClock_, identity_,
                storage_, clock_, logger_, entropy_, hardware_)
#if FLOVA_ENABLE_SOFTAP
        , recovery_(storage_, network_)
#endif
  {
    (void)setupPassword;
    client_.setRestartHandler(scheduleManagedRestart, this);
  }

 public:
  bool begin() { return client_.begin(FLOVA_ENABLE_SOFTAP != 0); }
  void run() {
    client_.run();
    client_.recoverManaged(network_);
    recovery_.restartIfDue(millis());
#if FLOVA_ENABLE_SOFTAP
    recovery_.serviceSetup(client_, provisioning_, clock_);
#endif
  }
  bool startWifiSetup() { return FLOVA_ENABLE_SOFTAP && client_.beginNetworkSetup(); }
  bool cancelWifiSetup() {
#if FLOVA_ENABLE_SOFTAP
    if (!client_.networkSetupActive()) return false;
    if (recovery_.state() == FlovaWifiRecovery::State::Idle) {
      client_.endNetworkSetup(); return true;
    }
    return recovery_.cancel();
#else
    return false;
#endif
  }
  bool wifiSetupActive() const { return client_.networkSetupActive(); }
  const char* wifiSetupError() const {
    return recovery_.error()[0] ? recovery_.error() : client_.lastError();
  }
  using State = FlovaClient::State;
  FLOVA_CLIENT_FACADE_COMMON_METHODS(client_)
  void setOtaEnabled(bool enabled) { enableOta(enabled); }
  void setOtaProfile(FlovaOtaStrategy strategy, const char* bootLayoutVersion) {
    client_.setOtaProfile(strategy, bootLayoutVersion, false);
  }
  FlovaProvisioningResponse provision(const flova::ProvisioningHandoff& input) {
    return client_.provision(input);
  }
  bool startProvisioning() { return client_.startProvisioning(); }
  void setRestartHandler(FlovaRestartHandler handler, void* context = nullptr) {
    client_.setRestartHandler(handler ? handler : scheduleManagedRestart,
                              handler ? context : this);
  }
  bool factoryReset() { return client_.factoryReset(); }

  const uint8_t* managedDeviceUuid() const { return transport_.deviceUuid(); }

 private:
  static void scheduleManagedRestart(void* context, FlovaRestartReason) {
    static_cast<ManagedEsp32*>(context)->recovery_.requestRestart(millis());
  }
  FlovaEsp32Entropy entropy_;
  Transport transport_;
  FlovaEsp32Storage storage_;
  ArduinoFlovaClock clock_;
  ArduinoFlovaLogger logger_;
  ArduinoFlovaManualHardware hardware_;
#if FLOVA_ENABLE_SOFTAP
  FlovaEsp32ProvisioningWithWifiRecovery provisioning_;
#else
  FlovaProvisioningAdapter provisioning_;
#endif
  FlovaEsp32StoredNetwork network_;
  ArduinoFlovaUtcBootstrap<WiFiUDP> tlsClock_;
  FlovaEsp32Identity identity_;
  FlovaClient client_;
#if FLOVA_ENABLE_SOFTAP
  FlovaEsp32WifiRecovery recovery_;
#else
  FlovaEsp32RestartTimer recovery_;
#endif
};

}  // namespace detail
}  // namespace flova

class FlovaEsp32 final {
 public:
  using State = FlovaClient::State;
  explicit FlovaEsp32(const char* setupPassword = FLOVA_SETUP_PASSWORD) : managed_(setupPassword) {}
  bool begin() { return managed_.begin(); }
  void run() { managed_.run(); }
  bool startWifiSetup() { return managed_.startWifiSetup(); }
  bool cancelWifiSetup() { return managed_.cancelWifiSetup(); }
  bool wifiSetupActive() const { return managed_.wifiSetupActive(); }
  const char* wifiSetupError() const { return managed_.wifiSetupError(); }
  FLOVA_CLIENT_FACADE_COMMON_METHODS(managed_)
  void setOtaProfile(FlovaOtaStrategy strategy, const char* bootLayoutVersion) {
    managed_.setOtaProfile(strategy, bootLayoutVersion, false);
  }
  FlovaProvisioningResponse provision(const flova::ProvisioningHandoff& input) { return managed_.provision(input); }
  bool startProvisioning() { return managed_.startProvisioning(); }
  void setRestartHandler(FlovaRestartHandler handler, void* context = nullptr) { managed_.setRestartHandler(handler, context); }
  bool factoryReset() { return managed_.factoryReset(); }
  const uint8_t* deviceUuid() const { return managed_.managedDeviceUuid(); }
 private:
  flova::detail::ManagedEsp32<flova::detail::FlovaEsp32OwnedLink> managed_;
};

class FlovaEsp32WithLink final {
 public:
  using State = FlovaClient::State;
  explicit FlovaEsp32WithLink(FlovaClientLink& link, const char* setupPassword = FLOVA_SETUP_PASSWORD)
      : managed_(setupPassword, link) {}
  bool begin() { return managed_.begin(); }
  void run() { managed_.run(); }
  bool startWifiSetup() { return managed_.startWifiSetup(); }
  bool cancelWifiSetup() { return managed_.cancelWifiSetup(); }
  bool wifiSetupActive() const { return managed_.wifiSetupActive(); }
  const char* wifiSetupError() const { return managed_.wifiSetupError(); }
  FLOVA_CLIENT_FACADE_COMMON_METHODS(managed_)
  void setOtaProfile(FlovaOtaStrategy strategy, const char* bootLayoutVersion) {
    managed_.setOtaProfile(strategy, bootLayoutVersion, false);
  }
  FlovaProvisioningResponse provision(const flova::ProvisioningHandoff& input) { return managed_.provision(input); }
  bool startProvisioning() { return managed_.startProvisioning(); }
  void setRestartHandler(FlovaRestartHandler handler, void* context = nullptr) { managed_.setRestartHandler(handler, context); }
  bool factoryReset() { return managed_.factoryReset(); }
 private:
  flova::detail::ManagedEsp32<flova::detail::BorrowedManagedLink> managed_;
};
