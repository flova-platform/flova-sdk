#pragma once

#include <esp_system.h>
#include <esp_random.h>

#include <FlovaEsp32BuildProfile.h>
#include <FlovaArduino.h>
#include <FlovaDatastreamHelpers.h>
#include <FlovaEsp32Platform.h>
#include <FlovaEsp32Services.h>
#if FLOVA_ENABLE_SOFTAP
#include <FlovaEsp32Provisioning.h>
#endif
#include <FlovaManagedWifi.h>

class FlovaEsp32Entropy : public FlovaEntropySource {
 public:
  uint8_t byte() override { return static_cast<uint8_t>(esp_random()); }
};

namespace flova {
namespace detail {

struct Esp32Wifi {
  using Platform = FlovaEsp32Platform;
  using Entropy = FlovaEsp32Entropy;
  using Storage = FlovaEsp32Storage;
  using Network = FlovaEsp32StoredNetwork;
  using Identity = FlovaEsp32Identity;
  using Udp = WiFiUDP;
#if FLOVA_ENABLE_SOFTAP
  using Provisioning = FlovaEsp32ProvisioningWithWifiRecovery;
  using Recovery = FlovaEsp32WifiRecovery;
#else
  using Recovery = FlovaEsp32RestartTimer;
#endif
  static const char* defaultTarget() { return FLOVA_ESP32_DEFAULT_TARGET; }
  static void serviceStation(Network&, const FlovaClient&, const FlovaClientLink&) {}
};

}  // namespace detail
}  // namespace flova

using FlovaEsp32 = flova::detail::ManagedWifi<flova::detail::Esp32Wifi>;
using FlovaEsp32WithLink = flova::detail::ManagedWifiWithLink<flova::detail::Esp32Wifi>;
