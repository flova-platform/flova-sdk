#pragma once

#include <Preferences.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <stdio.h>
#include <time.h>

#include <FlovaRuntimeServices.h>
#include <FlovaEsp32StorageKey.h>
#include <FlovaWifiProvisioning.h>
#include <FlovaWifiRecovery.h>
#include <adapters/ArduinoFlovaUtcBootstrap.h>

class FlovaEsp32Storage : public flova::Storage {
 public:
  void useBluetoothStorage() { if (!ready_) namespace_ = "flova-ble-v2"; }
  bool begin() override {
    if (ready_) return true;
    ready_ = preferences_.begin(namespace_, false);
    return ready_;
  }
  size_t recordSize(const char* key) override {
    char physical[16] = {};
    return ready_ && flova::makeNvsStorageKey(key, physical, sizeof(physical)) &&
           preferences_.isKey(physical) ? preferences_.getBytesLength(physical) : 0;
  }
  bool read(const char* key, void* output, size_t size) override {
    char physical[16] = {};
    return ready_ && output && size <= kMaximumRecordBytes &&
           flova::makeNvsStorageKey(key, physical, sizeof(physical)) &&
           preferences_.isKey(physical) &&
           preferences_.getBytesLength(physical) == size &&
           preferences_.getBytes(physical, output, size) == size;
  }
  bool write(const char* key, const void* value, size_t size) override {
    char physical[16] = {};
    return ready_ && value && size && size <= kMaximumRecordBytes &&
           flova::makeNvsStorageKey(key, physical, sizeof(physical)) &&
           preferences_.putBytes(physical, value, size) == size;
  }
  bool remove(const char* key) override {
    char physical[16] = {};
    return ready_ && flova::makeNvsStorageKey(key, physical, sizeof(physical)) &&
           (!preferences_.isKey(physical) || preferences_.remove(physical));
  }
  bool clear() override { return ready_ && preferences_.clear(); }
  flova::StorageInfo capabilities() const override {
    flova::StorageInfo value;
    value.usableBytes = 16384;
    value.availableBytes = 16384;
    value.maxRecordBytes = kMaximumRecordBytes;
    value.eraseBlockBytes = 4096;
    value.writeGranularity = 1;
    value.persistent = true;
    value.wearSensitive = true;
    return value;
  }
 private:
  static const size_t kMaximumRecordBytes = 16384;
  Preferences preferences_;
  const char* namespace_ = "flova";
  bool ready_ = false;
};

class FlovaEsp32ObservedNetwork final : public FlovaNetworkRuntime {
 public:
  bool connected() const override { return WiFi.status() == WL_CONNECTED; }
};

class FlovaEsp32StoredNetwork final : public FlovaWifiNetworkRuntime {
 public:
  explicit FlovaEsp32StoredNetwork(FlovaEsp32Storage& storage)
      : storage_(storage) {}

  void recoverStation(bool reset) {
    if (WiFi.getMode() & WIFI_MODE_AP) return;
    WiFi.disconnect(reset, false);
    begin();
  }

  bool begin() override {
    if (!flova::restoreWifiRecovery(storage_)) return false;
    flova::WifiRuntimeData wifi = {};
    if (!storage_.read("wifi", &wifi, sizeof(wifi)) ||
        !flova::validWifiRuntimeData(wifi))
      return false;
    return connectWifi(wifi);
  }

  bool connectWifi(const flova::WifiRuntimeData& wifi) override {
    if (!flova::validWifiRuntimeData(wifi)) return false;
    WiFi.persistent(false);
    WiFi.mode((WiFi.getMode() & WIFI_MODE_AP) ? WIFI_AP_STA : WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifi.ssid, wifi.password);
    return true;
  }

  bool stop() override {
    if (WiFi.getMode() & WIFI_MODE_STA) WiFi.disconnect(false, false);
    return true;
  }
  bool clearCredentials() override {
    WiFi.disconnect(true, true);
    return storage_.remove("wifi") && storage_.remove("wifi_trial");
  }

  bool connected() const override { return WiFi.status() == WL_CONNECTED; }
  const char* connectionError() const override {
    const wl_status_t status = WiFi.status();
    if (status == WL_NO_SSID_AVAIL) return "wifi_ap_not_found";
    if (status == WL_CONNECT_FAILED) return "wifi_auth_failed";
    return "network_timeout";
  }

 private:
  FlovaEsp32Storage& storage_;
};

class FlovaEsp32PlatformNetwork final : public FlovaNetworkRuntime {
 public:
  void recoverStation(bool reset) {
    if (WiFi.getMode() & WIFI_MODE_AP) return;
    WiFi.disconnect(reset, false);
    begin();
  }
  bool begin() override {
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    const wl_status_t status = WiFi.begin();
    return status != WL_CONNECT_FAILED && status != WL_NO_SHIELD;
  }

  bool stop() override {
    if (WiFi.getMode() & WIFI_MODE_STA) WiFi.disconnect(false, false);
    return true;
  }

  bool connected() const override { return WiFi.status() == WL_CONNECTED; }
};

class FlovaEsp32Identity final : public FlovaBoardIdentity {
 public:
  explicit FlovaEsp32Identity(const char* firmwareTarget)
      : firmwareTarget_(firmwareTarget) {}

  bool hardwareId(char* output, size_t capacity) const override {
    if (!output || capacity < 25) return false;
    const uint64_t mac = ESP.getEfuseMac();
    const int written = snprintf(output, capacity, "esp32-%04lx%08lx",
        static_cast<unsigned long>((mac >> 32) & 0xffffUL),
        static_cast<unsigned long>(mac & 0xffffffffUL));
    return written > 0 && static_cast<size_t>(written) < capacity;
  }

  const char* firmwareTarget() const override { return firmwareTarget_; }
  uint32_t resetReason() const override { return static_cast<uint32_t>(esp_reset_reason()); }

 private:
  const char* firmwareTarget_;
};

// The managed composition owns restart policy; passive applications do not.
class FlovaEsp32WifiRecovery final : public FlovaWifiRecovery {
 public:
  FlovaEsp32WifiRecovery(flova::Storage& storage, FlovaWifiNetworkRuntime& network)
      : FlovaWifiRecovery(storage, network) {}
  void restartIfDue(uint32_t now) { if (restartDue(now)) ESP.restart(); }
};
