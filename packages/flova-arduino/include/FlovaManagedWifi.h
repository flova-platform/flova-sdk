#pragma once

#include <FlovaArduino.h>
#include <FlovaFacadeMacros.h>
#include <FlovaProvisioningSecurity.h>
#include <FlovaWifiRecovery.h>
#include <adapters/ArduinoFlovaLink.h>
#include <adapters/ArduinoFlovaManualHardware.h>
#include <adapters/ArduinoFlovaUtcBootstrap.h>

namespace flova {
namespace detail {

template <typename Platform>
class OwnedWifiLink {
 public:
  explicit OwnedWifiLink(FlovaEntropySource& entropy) : link_(platform_, entropy) {}
  FlovaClientLink& link() { return link_; }

 private:
  Platform platform_;
  ArduinoFlovaLink link_;
};

// Both Wi-Fi boards use the same lifecycle and setup ordering. The board
// supplies the concrete radio, storage, clock transport and restart policy.
template <typename Board, typename Transport = OwnedWifiLink<typename Board::Platform>,
          typename... LinkArgs>
class ManagedWifi final {
 public:
  explicit ManagedWifi(LinkArgs... args, const char* setupPassword = FLOVA_SETUP_PASSWORD)
      : transport_(entropy_, args...),
#if FLOVA_ENABLE_SOFTAP
        provisioning_(storage_, setupPassword),
#endif
        network_(storage_), identity_(Board::defaultTarget()),
        client_(transport_.link(), provisioning_, network_, tlsClock_, identity_,
                storage_, clock_, logger_, entropy_, hardware_)
#if FLOVA_ENABLE_SOFTAP
        , recovery_(storage_, network_)
#endif
  {
    (void)setupPassword;
    client_.setRestartHandler(scheduleManagedRestart, this);
  }

  using State = FlovaClient::State;
  FLOVA_CLIENT_FACADE_COMMON_METHODS(client_)
  FlovaProvisioningResponse provision(const flova::ProvisioningHandoff& input) {
    return client_.provision(input);
  }
  bool startProvisioning() { return client_.startProvisioning(); }
  bool factoryReset() { return client_.factoryReset(); }

  bool begin() { return client_.begin(FLOVA_ENABLE_SOFTAP != 0); }
  void run() {
    client_.run();
    client_.recoverManaged(network_);
    Board::serviceStation(network_, client_, transport_.link());
    recovery_.restartIfDue(millis());
#if FLOVA_ENABLE_SOFTAP
    recovery_.serviceSetup(client_, provisioning_, clock_);
#endif
  }
  bool startWifiSetup() { return FLOVA_ENABLE_SOFTAP && client_.beginNetworkSetup(); }
  bool cancelWifiSetup() {
#if FLOVA_ENABLE_SOFTAP
    if (!client_.networkSetupActive()) return false;
    if (recovery_.state() == FlovaWifiRecovery::State::Idle) {
      client_.endNetworkSetup();
      return true;
    }
    return recovery_.cancel();
#else
    return false;
#endif
  }
  bool wifiSetupActive() const { return client_.networkSetupActive(); }
  const char* wifiSetupError() const {
    return recovery_.error()[0] ? recovery_.error() : client_.lastError();
  }
  void setRestartHandler(FlovaRestartHandler handler, void* context = nullptr) {
    client_.setRestartHandler(handler ? handler : scheduleManagedRestart,
                              handler ? context : this);
  }

 private:
  static void scheduleManagedRestart(void* context, FlovaRestartReason) {
    static_cast<ManagedWifi*>(context)->recovery_.requestRestart(millis());
  }
  typename Board::Entropy entropy_;
  Transport transport_;
  typename Board::Storage storage_;
  ArduinoFlovaClock clock_;
  ArduinoFlovaLogger logger_;
  ArduinoFlovaManualHardware hardware_;
#if FLOVA_ENABLE_SOFTAP
  typename Board::Provisioning provisioning_;
#else
  FlovaProvisioningAdapter provisioning_;
#endif
  typename Board::Network network_;
  ArduinoFlovaUtcBootstrap<typename Board::Udp> tlsClock_;
  typename Board::Identity identity_;
  FlovaClient client_;
  typename Board::Recovery recovery_;
};

template <typename Board>
using ManagedWifiWithLink = ManagedWifi<Board, BorrowedManagedLink, FlovaClientLink&>;

}  // namespace detail
}  // namespace flova
