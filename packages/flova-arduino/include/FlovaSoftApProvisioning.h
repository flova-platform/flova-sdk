#pragma once

#include <FlovaFlashLog.h>
#include <FlovaWifiRecovery.h>
#include <FlovaManagedClaim.h>
#include <FlovaProvisioningSecurity.h>
#include <FlovaSoftApPortal.h>

namespace flova {
namespace detail {

template <typename Server>
struct SoftApSession {
  Server server{80};
  ProvisioningHandoff input;
  WifiRuntimeData wifi = {};

  ~SoftApSession() { server.stop(); }
};

// The board adapter owns the radio and server teardown order. All routes
// enforce the same local-interface check before reading or mutating state.
template <typename Board, bool WifiRecoveryEnabled>
class SoftApProvisioning : public FlovaProvisioningAdapter {
 public:
  explicit SoftApProvisioning(typename Board::Storage& storage,
                              const char* setupPassword = FLOVA_SETUP_PASSWORD)
      : storage_(storage), setupPassword_(setupPassword) {}

  ~SoftApProvisioning() override { stopProvisioning(); }

  bool begin(FlovaProvisioningHandler handler, void* context) override {
    handler_ = handler;
    context_ = context;
    return true;
  }
  void clearHandler() override { handler_ = nullptr; context_ = nullptr; }
  void loop() override { if (setup_) setup_->server.handleClient(); }
  bool stopAfterNetworkConnected() const override { return true; }
  bool startWifiSetup(FlovaWifiRecovery& recovery) {
    return WifiRecoveryEnabled && start(&recovery);
  }
  bool startProvisioning() override { return start(nullptr); }
  bool stopProvisioning() override {
    recovery_ = nullptr;
    return Board::stop(setup_);
  }

 private:
  bool start(FlovaWifiRecovery* recovery) {
    if (!validSetupPassword(setupPassword_) || !stopProvisioning()) return false;
    if (!recovery) {
      const bool removedWifi = storage_.remove("wifi");
      const bool removedTrial = storage_.remove("wifi_trial");
      if (!removedWifi || !removedTrial) return false;
    }
    if (!setup_.create()) return false;
    recovery_ = recovery;
    auto& server = setup_->server;
    server.on("/setup", Board::get, [this]() { handleSetup(); });
    server.on("/", Board::get, [this]() { handleSetup(); });
    server.on("/status", Board::get, [this]() { handleStatus(); });
    server.on("/provision", Board::post, [this]() { handleProvision(); });
    if (WifiRecoveryEnabled) {
      server.on("/wifi", Board::post, [this]() { handleWifi(); });
      server.on("/wifi/cancel", Board::post, [this]() {
        if (!allowedClient()) return;
        if (!recovery_ || !recovery_->cancel())
          return serverReply(409, PSTR("{\"error\":\"wifi_cancel_unavailable\"}"));
        serverReply(202, PSTR("{}"));
      });
    }
    if (!Board::start(setupPassword_)) {
      stopProvisioning();
      return false;
    }
    server.begin();
    return true;
  }

  bool allowedClient() {
    if (Board::allowedClient(setup_->server)) return true;
    setup_->server.send(403);
    return false;
  }

  void serverReply(int status, const char* json) {
    setup_->server.send_P(status, "application/json", json);
  }

  void handleSetup() {
    if (!allowedClient()) return;
    setup_->server.sendHeader(F("Cache-Control"), F("no-store"));
    setup_->server.sendHeader(F("X-Frame-Options"), F("DENY"));
    setup_->server.send_P(200, "text/html; charset=utf-8",
                          WifiRecoveryEnabled && recovery_ ? kWifiRecoveryPage : kSoftApSetupPage);
  }

  void handleStatus() {
    if (!allowedClient()) return;
    setup_->server.sendHeader(F("Cache-Control"), F("no-store"));
    // The setup server handles one request at a time. Reuse its handoff
    // workspace for status JSON rather than allocating another frame.
    char* body = reinterpret_cast<char*>(&setup_->input);
    const size_t capacity = sizeof(setup_->input);
    if (WifiRecoveryEnabled && recovery_) {
      FLOVA_FORMAT(body, capacity,
                   "{\"status\":\"wifi_setup\",\"testing\":%s,\"error\":\"%s\"}",
                   recovery_->state() == FlovaWifiRecovery::State::Associating ||
                       recovery_->state() == FlovaWifiRecovery::State::Queued
                       ? "true" : "false",
                   recovery_->error());
      setup_->server.send(200, "application/json", body);
      return;
    }
    char error[flova::kProvisioningErrorBytes] = {};
    const bool hasError =
        storage_.read("prov_error", error, sizeof(error)) && error[0];
    error[sizeof(error) - 1] = 0;
    if (hasError) {
      FLOVA_FORMAT(body, capacity,
                   "{\"status\":\"setup_mode\",\"protocol\":\"flova-link-v1\",\"browser_handoff\":\"fragment-v1\",\"can_retry\":true,\"last_error_code\":\"%s\"}",
                   error);
      setup_->server.send(200, "application/json", body);
    } else {
      setup_->server.send_P(200, "application/json",
                            PSTR("{\"status\":\"setup_mode\",\"protocol\":\"flova-link-v1\",\"browser_handoff\":\"fragment-v1\",\"can_retry\":true}"));
    }
  }

  void handleWifi() {
    if (!allowedClient()) return;
    const auto& body = setup_->server.arg("plain");
    if (!recovery_ || !recovery_->canSubmit() || body.length() >= 256 ||
        !parseWifiProvisioningHandoff(body.c_str(), body.length(), setup_->input,
                                      &setup_->wifi, true) ||
        !recovery_->submit(setup_->wifi))
      return serverReply(400, PSTR("{\"error\":\"invalid_wifi_settings\"}"));
    serverReply(202, PSTR("{\"status\":\"testing\"}"));
  }

  void handleProvision() {
    if (!allowedClient()) return;
    if (WifiRecoveryEnabled && recovery_) return serverReply(409, PSTR("{\"error\":\"wifi_only_setup\"}"));
    const auto& body = setup_->server.arg("plain");
    if (handler_ && parseWifiProvisioningHandoff(body.c_str(), body.length(),
                                                 setup_->input, &setup_->wifi)) {
      const auto result = ManagedClaim::submit(storage_, setup_->wifi, setup_->input,
                                               handler_, context_);
      if (result == ManagedClaim::Submission::Accepted)
        return serverReply(202, PSTR("{\"ok\":true,\"status\":\"accepted\"}"));
      if (result != ManagedClaim::Submission::Invalid) {
        Board::reportFailure(storage_, result);
        return serverReply(500, PSTR("{\"ok\":false,\"error\":\"storage_failed\"}"));
      }
    }
    serverReply(400, PSTR("{\"ok\":false,\"error\":\"invalid_handoff\"}"));
  }

  typename Board::Storage& storage_;
  const char* setupPassword_;
  FlovaWifiRecovery* recovery_ = nullptr;
  FlovaPhaseStorage<typename Board::Session> setup_;
  FlovaProvisioningHandler handler_ = nullptr;
  void* context_ = nullptr;
};

}  // namespace detail
}  // namespace flova
