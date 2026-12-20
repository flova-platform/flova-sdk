#pragma once

#include <FlovaEsp8266StationRetry.h>

#include <FlovaEsp8266FlashLog.h>
#include <FlovaFlashLog.h>

#include <ESP8266WiFi.h>
#include <LittleFS.h>
#include <WiFiUdp.h>
#include <stdio.h>
#include <string.h>
#include <user_interface.h>

#include <FlovaRuntimeServices.h>
#include <FlovaWifiProvisioning.h>
#include <FlovaWifiRecovery.h>
#include <adapters/ArduinoFlovaUtcBootstrap.h>

class FlovaEsp8266Storage : public flova::Storage {
 public:
  bool begin() override {
    if (mounted_) return true;
    clearError();
    if (!LittleFS.begin()) {
      setError("mount");
      return false;
    }
    if (LittleFS.exists("/flova")) {
      File directory = LittleFS.open("/flova", "r");
      const bool validDirectory = directory && directory.isDirectory();
      if (directory) directory.close();
      if (!validDirectory) {
        LittleFS.end();
        setError("directory");
        return false;
      }
    } else if (!LittleFS.mkdir("/flova")) {
      LittleFS.end();
      setError("directory");
      return false;
    }
    mounted_ = true;
    refreshCapacity();
    FLOVA_SERIAL_PRINTF_INFO("[flova] storage ready total=%lu available=%lu\n",
                  static_cast<unsigned long>(totalBytes_),
                  static_cast<unsigned long>(availableBytes_));
    return true;
  }

  size_t recordSize(const char* key) override {
    char path[36] = {}, backup[42] = {};
    if (!mounted_ || !makePaths(key, path, sizeof(path), backup, sizeof(backup))) return 0;
    File file = LittleFS.open(path, "r");
    if (!file || file.size() == 0) {
      if (file) file.close();
      file = LittleFS.open(backup, "r");
    }
    const size_t size = file ? file.size() : 0;
    if (file) file.close();
    return size;
  }
  bool read(const char* key, void* output, size_t size) override {
    char path[36] = {}, backup[42] = {};
    if (!mounted_) {
      setError("not_ready");
      return false;
    }
    if (!makePaths(key, path, sizeof(path), backup, sizeof(backup)) ||
        !output || !size || size > kMaximumRecordBytes)
      return false;
    File file = openRecord(path, backup, size);
    if (!file) return false;
    const size_t readBytes = file.read(reinterpret_cast<uint8_t*>(output), size);
    file.close();
    return readBytes == size;
  }

  bool write(const char* key, const void* value, size_t size) override {
    char path[36] = {}, next[40] = {}, backup[42] = {};
    if (!mounted_) {
      setError("not_ready");
      return false;
    }
    const int nextLen = makePath(key, path, sizeof(path))
                            ? FLOVA_FORMAT(next, sizeof(next), "%s.next", path) : -1;
    const int backupLen = nextLen > 0
                            ? FLOVA_FORMAT(backup, sizeof(backup), "%s.backup", path) : -1;
    if (nextLen <= 0 || static_cast<size_t>(nextLen) >= sizeof(next) ||
        backupLen <= 0 || static_cast<size_t>(backupLen) >= sizeof(backup) ||
        !value || !size || size > kMaximumRecordBytes) {
      setError("arguments");
      return false;
    }

    // A reset can leave the staging name behind. Remove it before opening the
    // next record so a retry always starts from a known transaction state.
    if (LittleFS.exists(next) && !LittleFS.remove(next)) {
      setError("remove_next");
      return false;
    }
    File file = LittleFS.open(next, "w");
    if (!file) {
      setError("open_next");
      return false;
    }
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(value);
    size_t writtenBytes = 0;
    while (writtenBytes < size) {
      const size_t chunk = size - writtenBytes < 64 ? size - writtenBytes : 64;
      if (file.write(bytes + writtenBytes, chunk) != chunk) {
        file.close();
        LittleFS.remove(next);
        setError("write_next");
        return false;
      }
      writtenBytes += chunk;
      yield();
    }
    file.close();

    // Verify the staged bytes before moving either name. This catches a
    // partial flash write while the previous primary record is untouched.
    if (!matches(next, value, size)) {
      LittleFS.remove(next);
      setError("verify_next");
      return false;
    }

    if (LittleFS.exists(path)) {
      if (LittleFS.exists(backup) && !LittleFS.remove(backup)) {
        LittleFS.remove(next);
        setError("remove_backup");
        return false;
      }
      if (!LittleFS.rename(path, backup)) {
        LittleFS.remove(next);
        setError("rename_backup");
        return false;
      }
    }
    if (!LittleFS.rename(next, path)) {
      LittleFS.remove(next);
      if (!LittleFS.exists(path) && LittleFS.exists(backup))
        LittleFS.rename(backup, path);
      setError("rename_primary");
      return false;
    }
    if (!matches(path, value, size)) {
      LittleFS.remove(path);
      if (LittleFS.exists(backup)) LittleFS.rename(backup, path);
      setError("verify_primary");
      return false;
    }
    LittleFS.remove(backup);
    clearError();
    return true;
  }

  bool remove(const char* key) override {
    char path[36] = {}, next[40] = {}, backup[42] = {};
    if (!mounted_) {
      setError("not_ready");
      return false;
    }
    const int nextLen = makePath(key, path, sizeof(path))
                            ? FLOVA_FORMAT(next, sizeof(next), "%s.next", path) : -1;
    const int backupLen = nextLen > 0
                            ? FLOVA_FORMAT(backup, sizeof(backup), "%s.backup", path) : -1;
    if (nextLen <= 0 || static_cast<size_t>(nextLen) >= sizeof(next) ||
        backupLen <= 0 || static_cast<size_t>(backupLen) >= sizeof(backup)) {
      setError("arguments");
      return false;
    }
    const bool primaryRemoved = !LittleFS.exists(path) || LittleFS.remove(path);
    const bool nextRemoved = !LittleFS.exists(next) || LittleFS.remove(next);
    const bool backupRemoved =
        !LittleFS.exists(backup) || LittleFS.remove(backup);
    if (!primaryRemoved || !nextRemoved || !backupRemoved) {
      setError("remove");
      return false;
    }
    clearError();
    return true;
  }
  bool clear() override {
    if (!mounted_) return false;
    // Remove one entry per directory scan so LittleFS metadata compaction
    // cannot skip entries during iteration, and avoid heap String churn.
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
      char path[48] = {};
      bool found = false;
      {
        Dir directory = LittleFS.openDir("/flova");
        if (directory.next()) {
          const int written = FLOVA_FORMAT(path, sizeof(path), "/flova/%s",
                                           directory.fileName().c_str());
          if (written <= 0 || static_cast<size_t>(written) >= sizeof(path))
            return false;
          found = true;
        }
      }
      if (!found) return true;
      if (!LittleFS.remove(path)) return false;
      yield();
    }
    return false;
  }

  // Safe for diagnostics: this is an internal operation stage, never a path,
  // credential, token, or payload.
  const char* lastError() const { return lastError_; }

  flova::StorageInfo capabilities() const override {
    flova::StorageInfo value;
    value.usableBytes = totalBytes_;
    value.availableBytes = availableBytes_;
    value.maxRecordBytes = kMaximumRecordBytes;
    value.eraseBlockBytes = 8192;
    value.writeGranularity = 1;
    value.persistent = true;
    value.wearSensitive = true;
    return value;
  }

  void refreshCapacity() override {
    FSInfo info = {};
    if (!mounted_ || !LittleFS.info(info)) return;
    totalBytes_ = info.totalBytes;
    availableBytes_ = info.usedBytes < info.totalBytes
                          ? info.totalBytes - info.usedBytes
                          : 0;
  }

 private:
  static const size_t kMaximumKeyBytes = 21;
  static const size_t kMaximumRecordBytes = 2048;

  static bool makePaths(const char* key, char* path, size_t pathCapacity,
                        char* backup, size_t backupCapacity) {
    if (!makePath(key, path, pathCapacity)) return false;
    const int written = FLOVA_FORMAT(backup, backupCapacity, "%s.backup", path);
    return written > 0 && static_cast<size_t>(written) < backupCapacity;
  }

  static File openRecord(const char* path, const char* backup, size_t size) {
    File file = LittleFS.open(path, "r");
    if (file && static_cast<size_t>(file.size()) == size) return file;
    if (file) file.close();
    file = LittleFS.open(backup, "r");
    if (file && static_cast<size_t>(file.size()) == size) return file;
    if (file) file.close();
    return File();
  }

  void setError(const char* value) { lastError_ = value ? value : "unknown"; }
  void clearError() { lastError_ = "none"; }

  static bool matches(const char* path, const void* value, size_t size) {
    File file = LittleFS.open(path, "r");
    if (!file || static_cast<size_t>(file.size()) != size) {
      if (file) file.close();
      return false;
    }
    const uint8_t* expected = static_cast<const uint8_t*>(value);
    uint8_t chunk[32] = {};
    size_t offset = 0;
    while (offset < size) {
      const size_t count = size - offset < sizeof(chunk)
                               ? size - offset
                               : sizeof(chunk);
      if (file.read(chunk, count) != count ||
          memcmp(chunk, expected + offset, count) != 0) {
        file.close();
        return false;
      }
      offset += count;
    }
    file.close();
    return true;
  }

  static bool makePath(const char* key, char* output, size_t capacity) {
    if (!key || !key[0] || !output) return false;
    size_t length = 0;
    for (const char* cursor = key; *cursor; ++cursor, ++length) {
      if (length >= kMaximumKeyBytes) return false;
      const char value = *cursor;
      if (!((value >= 'a' && value <= 'z') ||
            (value >= 'A' && value <= 'Z') ||
            (value >= '0' && value <= '9') || value == '_' || value == '-' ||
            value == '.' || value == ':'))
        return false;
    }
    if ((strcmp(key, ".") == 0) || (strcmp(key, "..") == 0)) return false;
    const int written = FLOVA_FORMAT(output, capacity, "/flova/%s.bin", key);
    return written > 0 && static_cast<size_t>(written) < capacity;
  }

  bool mounted_ = false;
  uint32_t totalBytes_ = 0;
  uint32_t availableBytes_ = 0;
  const char* lastError_ = "none";
};

class FlovaEsp8266ObservedNetwork final : public FlovaNetworkRuntime {
 public:
  bool connected() const override { return WiFi.status() == WL_CONNECTED; }
};

class FlovaEsp8266StoredNetwork final : public FlovaWifiNetworkRuntime {
 public:
  explicit FlovaEsp8266StoredNetwork(FlovaEsp8266Storage& storage)
      : storage_(storage) {}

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
    credentials_ = wifi;
    retry_.poll(0, false);
    // Accept the valid configuration even if the radio is temporarily down:
    // returning false here would prevent the local device runtime from starting.
    if (!startStation()) FLOVA_SERIAL_PRINTLN_WARN("[flova] Wi-Fi station start failed");
    return true;
  }

  void recoverStation(bool reset) {
    if (!credentials_.ssid[0] || (WiFi.getMode() & WIFI_AP)) return;
    retry_.poll(0, false);
    WiFi.persistent(false);
    if (reset) WiFi.enableSTA(false);
    else WiFi.disconnect(false);
    startStation();
  }

  void serviceRecovery(uint32_t now, bool allowed) {
    using Action = flova::detail::StationRetry::Action;
    const Action action = retry_.poll(now, allowed && credentials_.ssid[0] && !connected() &&
                                         !(WiFi.getMode() & WIFI_AP));
    if (action == Action::None) return;
    WiFi.persistent(false);
    if (action == Action::Restart && !WiFi.enableSTA(false))
      FLOVA_SERIAL_PRINTLN_WARN("[flova] Wi-Fi station stop failed");
    const bool started = action == Action::Reconnect ? WiFi.reconnect() : startStation();
    if (!started) FLOVA_SERIAL_PRINTLN_WARN("[flova] Wi-Fi recovery attempt failed");
  }

  bool stop() override {
    credentials_ = {};
    if (WiFi.getMode() & WIFI_STA) WiFi.disconnect(false);
    return true;
  }

  bool connected() const override { return WiFi.status() == WL_CONNECTED; }
  const char* connectionError() const override {
    const wl_status_t status = WiFi.status();
    if (status == WL_NO_SSID_AVAIL) return "wifi_ap_not_found";
    if (status == WL_WRONG_PASSWORD) return "wifi_auth_failed";
    if (status == WL_CONNECT_FAILED) return "wifi_auth_failed";
    return "network_timeout";
  }
  bool clearCredentials() override {
    credentials_ = {};
    WiFi.disconnect(true);
    const bool removedWifi = storage_.remove("wifi");
    const bool removedTrial = storage_.remove("wifi_trial");
    return removedWifi && removedTrial;
  }

 private:
  bool startStation() {
    WiFi.persistent(false);
    if (!WiFi.mode((WiFi.getMode() & WIFI_AP) ? WIFI_AP_STA : WIFI_STA)) return false;
    const bool automatic = WiFi.setAutoReconnect(true);
    const wl_status_t status = WiFi.begin(credentials_.ssid, credentials_.password);
    return automatic && status != WL_CONNECT_FAILED && status != WL_WRONG_PASSWORD;
  }

  flova::detail::StationRetry retry_;
  flova::WifiRuntimeData credentials_ = {};
  FlovaEsp8266Storage& storage_;
};

class FlovaEsp8266Identity final : public FlovaBoardIdentity {
 public:
  explicit FlovaEsp8266Identity(const char* firmwareTarget)
      : firmwareTarget_(firmwareTarget) {}

  bool hardwareId(char* output, size_t capacity) const override {
    if (!output || capacity < 24) return false;
    const int written = FLOVA_FORMAT(output, capacity, "esp8266-%06lx",
                                     static_cast<unsigned long>(ESP.getChipId()));
    return written > 0 && static_cast<size_t>(written) < capacity;
  }

  const char* firmwareTarget() const override { return firmwareTarget_; }
  uint32_t resetReason() const override {
    const rst_info* info = ESP.getResetInfoPtr();
    return info ? info->reason : 0;
  }

 private:
  const char* firmwareTarget_;
};

// Minimal 5-byte deferred restart helper for builds without SoftAP recovery.
class FlovaEsp8266RestartTimer final {
 public:
  void requestRestart(uint32_t now) {
    if (!pending_) {
      pending_ = true;
      requestedAt_ = now;
    }
  }
  void restartIfDue(uint32_t now) {
    if (pending_ && static_cast<uint32_t>(now - requestedAt_) >= 1000UL) ESP.restart();
  }
  const char* error() const { return ""; }

 private:
  uint32_t requestedAt_ = 0;
  bool pending_ = false;
};

// The managed composition owns restart policy; passive applications do not.
class FlovaEsp8266WifiRecovery final : public FlovaWifiRecovery {
 public:
  FlovaEsp8266WifiRecovery(flova::Storage& storage, FlovaWifiNetworkRuntime& network)
      : FlovaWifiRecovery(storage, network) {}
  void restartIfDue(uint32_t now) { if (restartDue(now)) ESP.restart(); }
};
