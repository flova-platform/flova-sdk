#if defined(ARDUINO_ARCH_ESP32)

#include <sdkconfig.h>

namespace flova {
namespace esp32 {
namespace detail {

// Anchors this translation unit into every ESP32 build that constructs
// FlovaEsp32Platform, ensuring the strong verifyRollbackLater() override is
// pulled out of the static archive even for SoftAP-only and Ethernet apps.
void ensureOtaRollbackSupport() {}

}  // namespace detail
}  // namespace esp32
}  // namespace flova

// Keep a pending OTA image pending until FlovaClient has authenticated,
// restored configuration, and completed its runtime health window.
#if defined(CONFIG_APP_ROLLBACK_ENABLE) && CONFIG_APP_ROLLBACK_ENABLE
extern "C" bool verifyRollbackLater() { return true; }
#endif

#endif  // ARDUINO_ARCH_ESP32
