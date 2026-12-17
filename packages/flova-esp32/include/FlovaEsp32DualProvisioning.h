#pragma once

#include <FlovaEsp32BleProvisioning.h>
#include <FlovaEsp32Provisioning.h>

// Both transports deliver their durable handoff on the board loop. BLE events
// only stage input; never tear down a server from its own request callback.
class FlovaEsp32DualProvisioning final : public FlovaProvisioningAdapter {
 public:
  explicit FlovaEsp32DualProvisioning(FlovaEsp32Storage& storage)
      : storage_(storage), portal_(storage) {}

  void configure(FlovaEsp32BleIdentity& identity) {
    identity_ = &identity;
    ble_.configure(identity);
  }

  bool begin(FlovaProvisioningHandler handler, void* context) override {
    handler_ = handler;
    context_ = context;
    return handler && ble_.begin(submitBle, this) && portal_.begin(submitPortal, this);
  }
  void clearHandler() override {
    ble_.clearHandler();
    portal_.clearHandler();
    handler_ = nullptr;
    context_ = nullptr;
  }
  bool startProvisioning() override {
    if (running_) return true;
    if (!identity_ || !ble_.startProvisioning()) return false;
    // Never offer an alternate claim path around an existing BLE owner.
    if (identity_->pairing() && !portal_.startProvisioning()) {
      ble_.stopProvisioning();
      return false;
    }
    accepted_ = false;
    running_ = true;
    return true;
  }
  void loop() override {
    if (!running_ || accepted_) return;
    ble_.loop();
    if (!accepted_) portal_.loop();
  }
  bool stopProvisioning() override {
    if (!running_) return true;
    running_ = false;
    portal_.stopProvisioning();
    return ble_.stopProvisioning();
  }
  bool requiresRestartBeforeProvisioning() const override {
    return ble_.requiresRestartBeforeProvisioning();
  }
  bool invalidateOfflineAccess() override { return ble_.invalidateOfflineAccess(); }
  bool linkSecret(const char* token, char (&output)[flova::kSecretTextBytes],
                  FlovaEntropySource& entropy) override {
    return submittingPortal_ ? portal_.linkSecret(token, output, entropy)
                             : ble_.linkSecret(token, output, entropy);
  }

 private:
  static FlovaProvisioningResponse submitBle(void* ctx, const flova::ProvisioningHandoff& input) {
    return static_cast<FlovaEsp32DualProvisioning*>(ctx)->submit(input, false);
  }
  static FlovaProvisioningResponse submitPortal(void* ctx, const flova::ProvisioningHandoff& input) {
    return static_cast<FlovaEsp32DualProvisioning*>(ctx)->submit(input, true);
  }
  FlovaProvisioningResponse submit(const flova::ProvisioningHandoff& input, bool portal) {
    if (!handler_ || accepted_ || (portal && !identity_->allowPortalClaim()))
      return FlovaProvisioningResponse::Invalid;
    // A failed portal submission may have left a Wi-Fi record. BLE stores
    // credentials in the platform instead, including on a boot resume.
    if (!portal && !storage_.remove("wifi")) return FlovaProvisioningResponse::StorageFailed;
    submittingPortal_ = portal;
    const auto result = handler_(context_, input);
    submittingPortal_ = false;
    accepted_ = result == FlovaProvisioningResponse::Accepted;
    return result;
  }
  FlovaEsp32Storage& storage_;
  FlovaEsp32ProvisioningBase<false, true> portal_;
  FlovaEsp32BleProvisioning ble_;
  FlovaEsp32BleIdentity* identity_ = nullptr;
  FlovaProvisioningHandler handler_ = nullptr;
  void* context_ = nullptr;
  bool running_ = false, accepted_ = false, submittingPortal_ = false;
};

class FlovaEsp32DualNetwork final : public FlovaNetworkRuntime {
 public:
  explicit FlovaEsp32DualNetwork(FlovaEsp32Storage& storage) : storage_(storage), stored_(storage) {}
  void recoverStation(bool reset) {
    if (WiFi.getMode() & WIFI_MODE_AP) return;
    WiFi.disconnect(reset, false);
    begin();
  }
  bool begin() override {
    flova::WifiRuntimeData wifi = {};
    return storage_.read("wifi", &wifi, sizeof(wifi)) ? stored_.begin() : platform_.begin();
  }
  bool connected() const override { return stored_.connected(); }
  bool stop() override { return stored_.stop(); }
  bool clearCredentials() override { return stored_.clearCredentials(); }
  const char* connectionError() const override { return stored_.connectionError(); }
 private:
  FlovaEsp32Storage& storage_;
  FlovaEsp32StoredNetwork stored_;
  FlovaEsp32PlatformNetwork platform_;
};
