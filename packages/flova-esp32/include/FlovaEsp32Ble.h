#pragma once

#include <FlovaEsp32.h>
#include <FlovaEsp32BleIdentity.h>
#if FLOVA_ENABLE_BLE_PROVISIONING
#include <FlovaEsp32BleProvisioning.h>
#if FLOVA_ENABLE_SOFTAP
#include <FlovaEsp32DualProvisioning.h>
#endif
#endif

class FlovaEsp32Ble final {
 public:
  FlovaEsp32Ble()
      : linkPlatform_(), link_(linkPlatform_, entropy_),
        identity_(FLOVA_ESP32_DEFAULT_TARGET "_ble"),
        client_(link_, provisioning_, network_, tlsClock_, identity_, storage_,
                clock_, logger_, entropy_, hardware_) {}

  // Optional first-claim policy runs on the BLE task; never block here.
  bool begin(int pairingLed = -1, bool (*allowEnrollment)() = nullptr) {
#if FLOVA_ENABLE_BLE_PROVISIONING
    const bool initialized = managed_.begin(pairingLed, allowEnrollment);
#else
    (void)pairingLed;
    (void)allowEnrollment;
    const bool initialized = managed_.resume();
#endif
    if (!initialized) {
      FLOVA_SERIAL_PRINTLN_ERROR("[flova] Bluetooth identity initialization failed");
      return false;
    }
    if (managed_.automatic()) storage_.useBluetoothStorage();
#if FLOVA_ENABLE_BLE_PROVISIONING
    provisioning_.configure(managed_);
#endif
    started_ = client_.begin(FLOVA_ENABLE_BLE_PROVISIONING != 0);
    return started_;
  }
  void run() {
#if FLOVA_ENABLE_BLE_PROVISIONING
    if (client_.provisioning()) managed_.poll();
#endif
    if (!started_) return;
    client_.run();
    client_.recoverManaged(network_);
    if (client_.restartRequired() && !customRestart_) {
      const uint32_t now = millis();
      restartTimer_.requestRestart(now);
      restartTimer_.restartIfDue(now);
    } else {
      restartTimer_.cancel();
    }
  }
  using State = FlovaClient::State;
  FLOVA_CLIENT_FACADE_COMMON_METHODS(client_)
  void setRestartHandler(FlovaRestartHandler handler, void* context = nullptr) {
    customRestart_ = handler != nullptr;
    client_.setRestartHandler(handler, context);
  }
  bool startProvisioning() { return client_.startProvisioning(); }
  bool factoryReset() { return client_.factoryReset(); }

 private:
  FlovaEsp32Entropy entropy_;
  FlovaEsp32Platform linkPlatform_;
  ArduinoFlovaLink link_;
  FlovaEsp32Storage storage_;
  ArduinoFlovaClock clock_;
  ArduinoFlovaLogger logger_;
  FlovaEsp32BleIdentity managed_;
#if FLOVA_ENABLE_BLE_PROVISIONING
#if FLOVA_ENABLE_SOFTAP
  FlovaEsp32DualProvisioning provisioning_{storage_};
#else
  FlovaEsp32BleProvisioning provisioning_;
#endif
#else
  // A factory reset must still revoke an existing owner's offline keys.
  class StoredIdentityAdapter final : public FlovaProvisioningAdapter {
   public:
    explicit StoredIdentityAdapter(FlovaEsp32BleIdentity& identity) : identity_(identity) {}
    bool invalidateOfflineAccess() override { return identity_.invalidateOfflineAccess(); }
   private:
    FlovaEsp32BleIdentity& identity_;
  } provisioning_{managed_};
#endif
#if FLOVA_ENABLE_BLE_PROVISIONING && FLOVA_ENABLE_SOFTAP
  FlovaEsp32DualNetwork network_{storage_};
#else
  FlovaEsp32PlatformNetwork network_;
#endif
  ArduinoFlovaUtcBootstrap<WiFiUDP> tlsClock_;
  FlovaEsp32Identity identity_;
  ArduinoFlovaManualHardware hardware_;
  FlovaClient client_;
  bool started_ = false;
  bool customRestart_ = false;
  FlovaEsp32RestartTimer restartTimer_;
};
