#pragma once

#include <esp_system.h>
#include <Preferences.h>
#include <nvs.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <stdio.h>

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
  bool recordAbsent(const char* key) override {
    char physical[16] = {};
    if (!ready_ || !flova::makeNvsStorageKey(key, physical, sizeof(physical))) return false;
    nvs_handle_t handle;
    if (nvs_open(namespace_, NVS_READONLY, &handle) != ESP_OK) return false;
    size_t size = 0;
    const esp_err_t result = nvs_get_blob(handle, physical, nullptr, &size);
    nvs_close(handle);
    return result == ESP_ERR_NVS_NOT_FOUND;
  }
  size_t recordSize(const char* key) override {
    char physical[16] = {};
    return ready_ && flova::makeNvsStorageKey(key, physical, sizeof(physical)) &&
           preferences_.isKey(physical) ? preferences_.getBytesLength(physical) : 0;
  }
  bool read(const char* key, void* output, size_t size) override {
    char physical[16] = {};
    return ready_ && output && size && size <= kMaximumRecordBytes &&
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

namespace flova {
namespace esp32 {
namespace detail {
inline void recoverStation(FlovaNetworkRuntime& network, bool reset) {
  if (WiFi.getMode() & WIFI_MODE_AP) return;
  WiFi.disconnect(reset, false);
  network.begin();
}
}  // namespace detail
}  // namespace esp32
}  // namespace flova

class FlovaEsp32StoredNetwork final : public FlovaWifiNetworkRuntime {
 public:
  explicit FlovaEsp32StoredNetwork(FlovaEsp32Storage& storage)
      : storage_(storage) {}

  void recoverStation(bool reset) {
    flova::esp32::detail::recoverStation(*this, reset);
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
    if (!WiFi.mode((WiFi.getMode() & WIFI_MODE_AP) ? WIFI_AP_STA : WIFI_STA))
      return false;
    WiFi.setAutoReconnect(true);
    const wl_status_t status = WiFi.begin(wifi.ssid, wifi.password);
    return status != WL_CONNECT_FAILED && status != WL_NO_SHIELD;
  }

  bool stop() override {
    if (WiFi.getMode() & WIFI_MODE_STA) WiFi.disconnect(false, false);
    return true;
  }
  bool clearCredentials() override {
    WiFi.disconnect(true, true);
    const bool removedWifi = storage_.remove("wifi");
    const bool removedTrial = storage_.remove("wifi_trial");
    return removedWifi && removedTrial;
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
    flova::esp32::detail::recoverStation(*this, reset);
  }
  bool begin() override {
    if (!WiFi.mode(WIFI_STA)) return false;
    WiFi.setAutoReconnect(true);
    const wl_status_t status = WiFi.begin();
    return status != WL_CONNECT_FAILED && status != WL_NO_SHIELD;
  }

  bool stop() override {
    if (WiFi.getMode() & WIFI_MODE_STA) WiFi.disconnect(false, false);
    return true;
  }

  bool clearCredentials() override {
    WiFi.disconnect(true, true);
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

// Deferred restart helper for builds without SoftAP recovery.
class FlovaEsp32RestartTimer final {
 public:
  void requestRestart(uint32_t now) {
    if (!pending_) {
      pending_ = true;
      requestedAt_ = now;
    }
  }
  void cancel() { pending_ = false; }
  void restartIfDue(uint32_t now) {
    if (pending_ && static_cast<uint32_t>(now - requestedAt_) >= 1000UL) ESP.restart();
  }
  const char* error() const { return ""; }

 private:
  uint32_t requestedAt_ = 0;
  bool pending_ = false;
};

// The managed composition owns restart policy; passive applications do not.
class FlovaEsp32WifiRecovery final : public FlovaWifiRecovery {
 public:
  FlovaEsp32WifiRecovery(flova::Storage& storage, FlovaWifiNetworkRuntime& network)
      : FlovaWifiRecovery(storage, network) {}
  void restartIfDue(uint32_t now) { if (restartDue(now)) ESP.restart(); }
};
