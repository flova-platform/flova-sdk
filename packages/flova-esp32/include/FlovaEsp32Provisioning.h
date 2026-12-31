#pragma once

#include <WebServer.h>
#include <WiFi.h>
#include <FlovaEsp32Services.h>
#include <FlovaSoftApProvisioning.h>

namespace flova {
namespace detail {

template <bool SharedStation>
struct Esp32SoftAp {
  using Storage = FlovaEsp32Storage;
  using Session = SoftApSession<WebServer>;
  static constexpr auto get = HTTP_GET;
  static constexpr auto post = HTTP_POST;

  static bool allowedClient(WebServer& server) {
    return server.client().localIP() == WiFi.softAPIP();
  }

  static bool start(const char* password) {
    if (SharedStation) {
      if (!WiFi.mode(WIFI_AP_STA)) return false;
    } else {
      WiFi.persistent(false);
      WiFi.disconnect(false, false);
      WiFi.mode(WIFI_AP);
    }
    char ssid[33] = {};
#ifdef FLOVA_SOFTAP_NAME
    static_assert(sizeof(FLOVA_SOFTAP_NAME) > 1 && sizeof(FLOVA_SOFTAP_NAME) <= 14,
                  "FLOVA_SOFTAP_NAME must be 1 to 13 UTF-8 bytes");
    snprintf(ssid, sizeof(ssid), "Flova-Setup-%s-%06lx",
             FLOVA_SOFTAP_NAME, static_cast<unsigned long>(ESP.getEfuseMac() >> 24) & 0xffffffUL);
#else
    snprintf(ssid, sizeof(ssid), "Flova-Setup-%08lx",
             static_cast<unsigned long>(ESP.getEfuseMac()));
#endif
    return WiFi.softAP(ssid, password);
  }

  static bool stop(FlovaPhaseStorage<Session>& setup) {
    setup.reset();
    if (WiFi.getMode() & WIFI_MODE_AP) WiFi.softAPdisconnect(true);
    return true;
  }

  static void reportFailure(Storage&, ManagedClaim::Submission) {}
};

}  // namespace detail
}  // namespace flova

template <bool WifiRecoveryEnabled, bool SharedStation = false>
using FlovaEsp32ProvisioningBase =
    flova::detail::SoftApProvisioning<flova::detail::Esp32SoftAp<SharedStation>, WifiRecoveryEnabled>;

using FlovaEsp32Provisioning = FlovaEsp32ProvisioningBase<false>;
using FlovaEsp32ProvisioningWithWifiRecovery = FlovaEsp32ProvisioningBase<true>;
