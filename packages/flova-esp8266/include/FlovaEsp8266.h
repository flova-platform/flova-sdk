#pragma once

#include <user_interface.h>

#include <FlovaEsp8266BuildProfile.h>
#include <FlovaArduino.h>
#include <FlovaDatastreamHelpers.h>
#include <FlovaEsp8266Platform.h>
#include <FlovaEsp8266Services.h>
#if FLOVA_ENABLE_SOFTAP
#include <FlovaEsp8266Provisioning.h>
#endif
#include <FlovaManagedWifi.h>

class FlovaEsp8266Entropy : public FlovaEntropySource {
 public:
  uint8_t byte() override { return static_cast<uint8_t>(os_random()); }
};

namespace flova {
namespace detail {

struct Esp8266Wifi {
  using Platform = FlovaEsp8266Platform;
  using Entropy = FlovaEsp8266Entropy;
  using Storage = FlovaEsp8266Storage;
  using Network = FlovaEsp8266StoredNetwork;
  using Identity = FlovaEsp8266Identity;
  using Udp = WiFiUDP;
#if FLOVA_ENABLE_SOFTAP
  using Provisioning = FlovaEsp8266ProvisioningWithWifiRecovery;
  using Recovery = FlovaEsp8266WifiRecovery;
#else
  using Recovery = FlovaEsp8266RestartTimer;
#endif
  static const char* defaultTarget() { return "custom_arduino_esp8266"; }
  static void serviceStation(Network& network, const FlovaClient& client,
                             const FlovaClientLink& link) {
    network.serviceRecovery(millis(), client.runtimeReady() && !client.networkSetupActive() &&
                                      !link.maintenanceActive());
  }
};

}  // namespace detail
}  // namespace flova

using FlovaEsp8266 = flova::detail::ManagedWifi<flova::detail::Esp8266Wifi>;
using FlovaEsp8266WithLink = flova::detail::ManagedWifiWithLink<flova::detail::Esp8266Wifi>;
