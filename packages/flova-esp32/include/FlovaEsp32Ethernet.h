#pragma once

#include <ETH.h>
#ifdef FLOVA_CLOUD_HOST
#include <HTTPClient.h>
#include <bootloader_random.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#endif

#include <FlovaEsp32.h>

// Ethernet uses ESP32's normal IP/TLS stack. This facade owns the repetitive
// composition and direct-device bootstrap retry; the application still owns
// PHY wiring and datastream handlers.
class FlovaEsp32EthernetNetwork final : public FlovaNetworkRuntime {
 public:
  bool connected() const override {
    return ETH.linkUp() && static_cast<uint32_t>(ETH.localIP()) != 0;
  }
};

class FlovaEsp32Ethernet final {
 public:
  FlovaEsp32Ethernet(uint8_t phyAddress = 0, int power = -1, int mdc = 23,
                     int mdio = 18,
                     eth_clock_mode_t clockMode = ETH_CLOCK_GPIO0_IN,
                     eth_phy_type_t phyType = ETH_PHY_LAN8720)
      : phyAddress_(phyAddress), power_(power), mdc_(mdc), mdio_(mdio),
        clockMode_(clockMode), phyType_(phyType), linkPlatform_(),
        link_(linkPlatform_, entropy_), identity_("custom_ethernet_esp32"),
        client_(link_, provisioning_, network_, tlsClock_, identity_, storage_,
                clock_, logger_, entropy_, hardware_) {
    client_.setRestartHandler(scheduleManagedRestart, this);
  }

  bool begin() {
    if (!FLOVA_DEVICE_TEMPLATE_ID[0]) return false;
    if (FLOVA_DEVICE_PROVISION_TOKEN[0]) {
      if (strncmp(FLOVA_DEVICE_LINK_URL, "tls://", 6) != 0) return false;
    } else {
#ifdef FLOVA_CLOUD_HOST
      const char* host = FLOVA_CLOUD_HOST;
      if (!host[0] || host[strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-")] ||
          !loadIdentity()) return false;
#else
      return false;
#endif
    }
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    if (!ETH.begin(phyType_, phyAddress_, mdc_, mdio_, power_, clockMode_))
      return false;
#else
    if (!ETH.begin(phyAddress_, power_, mdc_, mdio_, phyType_, clockMode_))
      return false;
#endif
    return client_.begin(false);
  }

  void run() {
    client_.run();
    restartTimer_.restartIfDue(millis());
    const uint32_t now = millis();
    if (network_.connected() && tlsClock_.ready() &&
        client_.lifecycle() == FlovaLifecycle::AwaitingProvisioning &&
        (!attempted_ || static_cast<uint32_t>(now - lastAttempt_) >= 30000UL)) {
      attempted_ = true;
      lastAttempt_ = now;
      if (FLOVA_DEVICE_PROVISION_TOKEN[0]) {
        client_.provision(flova::ProvisioningHandoff(
            FLOVA_DEVICE_LINK_URL, FLOVA_DEVICE_PROVISION_TOKEN));
      }
#ifdef FLOVA_CLOUD_HOST
      else {
        String url = discover();
        if (url.startsWith("tls://") && url.length() < flova::kLinkUrlBytes)
          client_.provision(flova::ProvisioningHandoff(url.c_str(), token_));
      }
#endif
    }
  }

  const char* enrollmentFingerprint() const { return fingerprint_; }

  bool logEvent(const char* code, const char* message = "") {
    return client_.logEvent(code, message);
  }
  using State = FlovaClient::State;
  State state() const { return client_.state(); }
  void onConnected(void (*fn)()) { client_.onConnected(fn); }
  void onDisconnected(void (*fn)()) { client_.onDisconnected(fn); }
  void onStateChange(void (*fn)(State)) { client_.onStateChange(fn); }
  void onError(void (*fn)(const char*)) { client_.onError(fn); }
  const flova::Diagnostics& diagnostics() const { return client_.diagnostics(); }
  FlovaLifecycle lifecycle() const { return client_.lifecycle(); }
  bool connected() const { return client_.connected(); }
  bool ready() const { return client_.ready(); }
  const char* lastError() const { return client_.lastError(); }
  void enableOta(bool enabled = true) { client_.setOtaEnabled(enabled); }
  void setRestartHandler(FlovaRestartHandler handler, void* context = nullptr) {
    client_.setRestartHandler(handler ? handler : scheduleManagedRestart,
                              handler ? context : this);
  }
  bool restartRequired() const { return client_.restartRequired(); }
  FlovaRestartReason restartReason() const { return client_.restartReason(); }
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
  char fingerprint_[65] = {};
#ifdef FLOVA_CLOUD_HOST
  char token_[65] = {};

  static bool digestHex(const void* data, size_t size, char (&out)[65]) {
    uint8_t digest[32];
#if MBEDTLS_VERSION_MAJOR >= 3
    if (mbedtls_sha256(static_cast<const uint8_t*>(data), size, digest, 0)) return false;
#else
    if (mbedtls_sha256_ret(static_cast<const uint8_t*>(data), size, digest, 0)) return false;
#endif
    const char* hex = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); ++i) {
      out[2*i] = hex[digest[i] >> 4];
      out[2*i+1] = hex[digest[i] & 15];
    }
    out[64] = 0;
    return true;
  }

  bool loadIdentity() {
    // Keep the board seed separate from resettable runtime credentials.
    Preferences nvs;
    if (!nvs.begin("flova-eth", false)) return false;
    uint8_t seed[32] = {};
    if (nvs.isKey("seed")) {
      if (nvs.getBytes("seed", seed, sizeof(seed)) != sizeof(seed)) {
        mbedtls_platform_zeroize(seed, sizeof(seed));
        return false;
      }
    } else {
      // Wired boards have no active Wi-Fi/BLE radio supplying entropy.
      bootloader_random_enable();
      esp_fill_random(seed, sizeof(seed));
      bootloader_random_disable();
      if (nvs.putBytes("seed", seed, sizeof(seed)) != sizeof(seed)) {
        mbedtls_platform_zeroize(seed, sizeof(seed));
        return false;
      }
    }
    const char scope[] = FLOVA_CLOUD_HOST "/" FLOVA_DEVICE_TEMPLATE_ID;
    uint8_t input[sizeof(seed) + sizeof(scope)];
    memcpy(input, seed, sizeof(seed));
    memcpy(input + sizeof(seed), scope, sizeof(scope));
    const bool ok = digestHex(input, sizeof(input), token_) &&
                    digestHex(token_, 64, fingerprint_);
    mbedtls_platform_zeroize(seed, sizeof(seed));
    mbedtls_platform_zeroize(input, sizeof(input));
    return ok;
  }

  String discover() {
    WiFiClientSecure tls;
    tls.setCACert(FLOVA_TLS_ROOT_CERTS);
    tls.setHandshakeTimeout(10);
    tls.setTimeout((FLOVA_HTTPS_TIMEOUT_MS + 999UL) / 1000UL);
    HTTPClient http;
    if (!http.begin(tls, "https://" FLOVA_CLOUD_HOST "/api/device-link/ethernet")) return {};
    http.setTimeout(FLOVA_HTTPS_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    char body[160] = {};
    const int bodyLen = snprintf(body, sizeof(body), "template_id=%s&fingerprint=%s",
                                 FLOVA_DEVICE_TEMPLATE_ID, fingerprint_);
    String url;
    if (bodyLen > 0 && static_cast<size_t>(bodyLen) < sizeof(body)) {
      const int status = http.POST(reinterpret_cast<uint8_t*>(body), static_cast<size_t>(bodyLen));
      if (status == 200) {
        url = http.getString();
        if (url.length() <= 6 || url.length() >= flova::kLinkUrlBytes) url = String();
      }
    }
    http.end();
    return url;
  }
#endif
  static void scheduleManagedRestart(void* context, FlovaRestartReason) {
    static_cast<FlovaEsp32Ethernet*>(context)->restartTimer_.requestRestart(millis());
  }
  FlovaEsp32RestartTimer restartTimer_;
  uint8_t phyAddress_;
  int power_;
  int mdc_;
  int mdio_;
  eth_clock_mode_t clockMode_;
  eth_phy_type_t phyType_;
  FlovaEsp32Entropy entropy_;
  FlovaEsp32Platform linkPlatform_;
  ArduinoFlovaLink link_;
  FlovaEsp32Storage storage_;
  ArduinoFlovaClock clock_;
  ArduinoFlovaLogger logger_;
  ArduinoFlovaManualHardware hardware_;
  FlovaProvisioningAdapter provisioning_;
  FlovaEsp32EthernetNetwork network_;
  ArduinoFlovaUtcBootstrap<WiFiUDP> tlsClock_;
  FlovaEsp32Identity identity_;
  FlovaClient client_;
  uint32_t lastAttempt_ = 0;
  bool attempted_ = false;
};
