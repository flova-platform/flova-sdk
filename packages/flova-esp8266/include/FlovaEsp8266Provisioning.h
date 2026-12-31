#pragma once

#include <FlovaEsp8266FlashLog.h>
#include <FlovaFlashLog.h>

#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <FlovaEsp8266Services.h>
#include <FlovaSoftApProvisioning.h>

namespace flova {
namespace detail {

struct Esp8266SoftAp {
  using Storage = FlovaEsp8266Storage;
  using Session = SoftApSession<ESP8266WebServer>;
  static constexpr auto get = HTTP_GET;
  static constexpr auto post = HTTP_POST;

  static bool allowedClient(ESP8266WebServer& server) {
    return server.client().localIP() == WiFi.softAPIP();
  }

  static bool start(const char* password) {
    WiFi.persistent(false);
    WiFi.disconnect(false);
    WiFi.mode(WIFI_AP);
    WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1),
                      IPAddress(255, 255, 255, 0));
    char ssid[33] = {};
#ifdef FLOVA_SOFTAP_NAME
    static_assert(sizeof(FLOVA_SOFTAP_NAME) > 1 && sizeof(FLOVA_SOFTAP_NAME) <= 14,
                  "FLOVA_SOFTAP_NAME must be 1 to 13 UTF-8 bytes");
    FLOVA_FORMAT(ssid, sizeof(ssid), "Flova-Setup-%s-%06lx",
             FLOVA_SOFTAP_NAME, static_cast<unsigned long>(ESP.getChipId()) & 0xffffffUL);
#else
    FLOVA_FORMAT(ssid, sizeof(ssid), "Flova-Setup-%06lx",
             static_cast<unsigned long>(ESP.getChipId()));
#endif
    return WiFi.softAP(ssid, password, 1, false, 4);
  }

  static bool stop(FlovaPhaseStorage<Session>& setup) {
    const bool hadSetup = static_cast<bool>(setup);
    const bool hadAp = (WiFi.getMode() & WIFI_AP) != 0;
    if (!hadSetup && !hadAp) return true;
    logHeap(0);
    setup.reset();
    if (hadSetup) logHeap(1);
    bool stopped = WiFi.softAPdisconnect(true);
    if (WiFi.getMode() & WIFI_AP) {
      yield();
      stopped = WiFi.mode(WIFI_STA) && stopped;
    }
    const bool apDisabled = (WiFi.getMode() & WIFI_AP) == 0;
    logHeap(2);
    return stopped && apDisabled;
  }

  static void reportFailure(Storage& storage, ManagedClaim::Submission result) {
    if (result == ManagedClaim::Submission::WifiWriteFailed)
      FLOVA_SERIAL_PRINTF_ERROR("[flova] provisioning storage_failed stage=wifi reason=%s\n",
                                storage.lastError());
    else
      FLOVA_SERIAL_PRINTLN_ERROR("[flova] provisioning storage_failed stage=handoff");
  }

 private:
  static void logHeap(uint8_t stage) {
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
    uint32_t freeBytes = 0;
    uint32_t largestBlock = 0;
    uint8_t fragmentation = 0;
    ESP.getHeapStats(&freeBytes, &largestBlock, &fragmentation);
    FLOVA_SERIAL_PRINTF_DEBUG(
        "[flova] provisioning heap stage=%u dram_free=%lu dram_max=%lu dram_frag=%u%% mode=%u\n",
        static_cast<unsigned>(stage),
        static_cast<unsigned long>(freeBytes),
        static_cast<unsigned long>(largestBlock),
        static_cast<unsigned>(fragmentation),
        static_cast<unsigned>(WiFi.getMode()));
#else
    (void)stage;
#endif
  }
};

}  // namespace detail
}  // namespace flova

template <bool WifiRecoveryEnabled>
using FlovaEsp8266ProvisioningBase =
    flova::detail::SoftApProvisioning<flova::detail::Esp8266SoftAp, WifiRecoveryEnabled>;

using FlovaEsp8266Provisioning = FlovaEsp8266ProvisioningBase<false>;
using FlovaEsp8266ProvisioningWithWifiRecovery = FlovaEsp8266ProvisioningBase<true>;
