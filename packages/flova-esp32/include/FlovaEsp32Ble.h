#pragma once

#include <FlovaEsp32.h>
#include <FlovaEsp32BleIdentity.h>
#if FLOVA_ENABLE_BLE_CONTROL
#include <FlovaEsp32LocalControl.h>
#endif
#if FLOVA_ENABLE_BLE_PROVISIONING
#include <FlovaEsp32BleProvisioning.h>
#if FLOVA_ENABLE_SOFTAP
#include <FlovaEsp32DualProvisioning.h>
#endif
#endif

#if defined(FLOVA_FIRMWARE_TARGET)
#define FLOVA_ESP32_BLE_TARGET FLOVA_FIRMWARE_TARGET
#else
#define FLOVA_ESP32_BLE_TARGET "custom_arduino_esp32_ble"
#endif

#if defined(FLOVA_OTA_BOOT_LAYOUT_VERSION)
#define FLOVA_ESP32_BLE_LAYOUT FLOVA_OTA_BOOT_LAYOUT_VERSION
#else
#define FLOVA_ESP32_BLE_LAYOUT "esp32-ab"
#endif

class FlovaEsp32Ble final {
 public:
  FlovaEsp32Ble()
      : linkPlatform_(), link_(linkPlatform_, entropy_),
        identity_(FLOVA_ESP32_BLE_TARGET),
        client_(link_, provisioning_, network_, tlsClock_, identity_, storage_,
                clock_, logger_, entropy_, hardware_) {
    client_.setFirmwareTarget(FLOVA_ESP32_BLE_TARGET);
#if FLOVA_ENABLE_OTA
    client_.setOtaProfile(FlovaOtaStrategy::Ab, FLOVA_ESP32_BLE_LAYOUT,
                          linkPlatform_.otaRollbackCapable());
#endif
  }

  // Optional first-claim policy runs on the BLE task; never block here.
  bool begin(int pairingLed = -1, bool (*allowEnrollment)() = nullptr) {
#if FLOVA_ENABLE_BLE_PROVISIONING
    const bool initialized = managed_.begin(pairingLed, allowEnrollment);
#else
    (void)pairingLed;
    (void)allowEnrollment;
    const bool initialized = managed_.resume(FLOVA_ENABLE_BLE_CONTROL != 0);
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
  bool logEvent(const char* code, const char* message = "") {
    return client_.logEvent(code, message);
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
      if (!restartPending_) {
        restartPending_ = true;
        restartRequestedAt_ = now;
      } else if (static_cast<uint32_t>(now - restartRequestedAt_) >= 1000UL) {
        ESP.restart();
      }
    } else {
      restartPending_ = false;
    }
#if FLOVA_ENABLE_BLE_CONTROL
    client_.device().bluetoothControls(allowed_);
    nearby_.run(*this);
#endif
  }
  bool provisioning() const { return client_.provisioning(); }
  FlovaLifecycle lifecycle() const { return client_.lifecycle(); }
  using State = FlovaClient::State;
  State state() const { return client_.state(); }
  void onConnected(void (*fn)()) { client_.onConnected(fn); }
  void onDisconnected(void (*fn)()) { client_.onDisconnected(fn); }
  void onStateChange(void (*fn)(State)) { client_.onStateChange(fn); }
  void onError(void (*fn)(const char*)) { client_.onError(fn); }
  bool connected() const { return client_.connected(); }
  const uint8_t* deviceUuid() const { return link_.deviceUuid(); }
  bool networkConnected() const { return client_.networkConnected(); }
  bool tlsReady() const { return client_.tlsReady(); }
  bool runtimeReady() const { return client_.runtimeReady(); }
  bool ready() const { return client_.ready(); }
  FlovaPowerDownStatus prepareForPowerDown() {
    return client_.prepareForPowerDown();
  }
  const char* lastError() const { return client_.lastError(); }
  const flova::Diagnostics& diagnostics() const { return client_.diagnostics(); }
  flova::Device& device() { return client_.device(); }
  void status(FlovaStatusSnapshot& output) const { client_.status(output); }
  void setStatusListener(FlovaStatusListener listener,
                         void* context = nullptr) {
    client_.setStatusListener(listener, context);
  }
  bool setFirmwareTarget(const char* target) { return client_.setFirmwareTarget(target); }
  void enableOta(bool enabled = true) { client_.setOtaEnabled(enabled); }
  void setOtaProfile(FlovaOtaStrategy strategy, const char* bootLayoutVersion,
                     bool rollbackCapable = false) {
    client_.setOtaProfile(strategy, bootLayoutVersion, rollbackCapable);
  }
  void setRestartHandler(FlovaRestartHandler handler, void* context = nullptr) {
    customRestart_ = handler != nullptr;
    client_.setRestartHandler(handler, context);
  }
  bool restartRequired() const { return client_.restartRequired(); }
  FlovaRestartReason restartReason() const { return client_.restartReason(); }
  bool startProvisioning() {
#if FLOVA_ENABLE_BLE_CONTROL
    nearby_.stop();
#endif
    return client_.startProvisioning();
  }
  bool factoryReset() { return client_.factoryReset(); }

  template <typename T>
  flova::Datastream<T> datastream(const char* key) {
    return client_.datastream<T>(key);
  }
  template <typename T>
  flova::Datastream<T> stream(const char* key) {
    return client_.datastream<T>(key);
  }
  template <typename T>
  flova::Setting<T> setting(const char* key, const T& defaultValue) {
    return client_.setting<T>(key, defaultValue);
  }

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
#if FLOVA_ENABLE_BLE_CONTROL
  DatastreamId allowed_[4] = {};
  FlovaEsp32LocalControl nearby_{managed_.control, allowed_};
#endif
  bool started_ = false;
  bool customRestart_ = false;
  bool restartPending_ = false;
  uint32_t restartRequestedAt_ = 0;
};
