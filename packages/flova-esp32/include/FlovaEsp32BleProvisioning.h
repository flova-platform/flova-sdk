#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <esp_err.h>
#include <protocomm.h>
#include <wifi_provisioning/manager.h>
#include <wifi_provisioning/scheme_ble.h>

#include <FlovaProvisioningAdapter.h>
#include <FlovaEsp32BleIdentity.h>
#include <FlovaProvisioningSecurity.h>
#include <FlovaWifiProvisioning.h>

namespace flova {
namespace esp32 {
namespace detail {

// Forces the package's Arduino BLE compatibility object into the final image
// when this adapter is used. The object supplies the framework hook before
// initArduino() releases Bluetooth memory.
void ensureBleArduinoSupport();

}  // namespace detail
}  // namespace esp32
}  // namespace flova

// ESP-IDF's provisioning manager owns the BLE transport and its internal
// buffers. This adapter only retains bounded application records and lets
// FlovaClient perform durable handoff acceptance from the cooperative loop.
class FlovaEsp32BleProvisioning final : public FlovaProvisioningAdapter {
 public:
  FlovaEsp32BleProvisioning() : proofValid_(false) {
    flova::esp32::detail::ensureBleArduinoSupport();
  }
  ~FlovaEsp32BleProvisioning() override { stopProvisioning(); }
  FlovaEsp32BleProvisioning(const FlovaEsp32BleProvisioning&) = delete;
  FlovaEsp32BleProvisioning& operator=(const FlovaEsp32BleProvisioning&) = delete;

  void configure(FlovaEsp32BleIdentity& identity) {
    identity_ = &identity;
    const auto& proof = identity.setup;
    const auto& tag = identity.tag;
    const bool validProof = identity.pairing()
                                ? (proof[0] == 0)
                                : (flova::validSetupProofOfPossession(proof) && strlen(proof) == 32);
    proofValid_ = validProof && strlen(tag) == 12;
    memcpy(pop_, proof, sizeof(proof));
    memcpy(tag_, tag, sizeof(tag));
  }

  bool linkSecret(const char* token, char (&output)[flova::kSecretTextBytes],
                  FlovaEntropySource&) override {
    return identity_ && identity_->linkSecret(token, output);
  }

  bool begin(FlovaProvisioningHandler handler, void* context) override {
    handler_ = handler;
    context_ = context;
    return handler_ != nullptr;
  }
  bool invalidateOfflineAccess() override {
    return identity_ && identity_->invalidateOfflineAccess();
  }
  void clearHandler() override { handler_ = nullptr; context_ = nullptr; }

  void loop() override {
    if (!managerStarted_) return;
    portENTER_CRITICAL(&lock_);
    const bool failPending = credentialFailurePending_;
    if (failPending) credentialFailurePending_ = false;
    portEXIT_CRITICAL(&lock_);
    if (failPending) {
      // WiFiGeneric may have started a reconnect from its STA_DISCONNECTED
      // callback. Cancel that attempt from the cooperative loop before
      // resetting the provisioning manager, rather than changing Wi-Fi state
      // re-entrantly from the provisioning callback.
      WiFi.setAutoReconnect(false);
      WiFi.disconnect(false, false);
      if (wifi_prov_mgr_reset_sm_state_on_failure() != ESP_OK)
        copyError("wifi_reset_failed");
    }

    if (!handler_) return;
    flova::ProvisioningHandoff handoff;
    bool readyToSubmit = false;
    portENTER_CRITICAL(&lock_);
    if (handoffReady_ && credentialsReady_ && !attempted_) {
      if (credentialSuccessPending_ &&
          static_cast<uint32_t>(millis() - credentialSuccessAtMs_) < kCredentialSuccessGraceMs) {
        portEXIT_CRITICAL(&lock_);
        return;
      }
      credentialSuccessPending_ = false;
      attempted_ = true;
      handoff = handoff_;
      readyToSubmit = true;
    }
    portEXIT_CRITICAL(&lock_);
    if (!readyToSubmit) return;

    const FlovaProvisioningResponse result = handler_(context_, handoff);
    portENTER_CRITICAL(&lock_);
    if (result == FlovaProvisioningResponse::Accepted) {
      accepted_ = true;
      lastError_[0] = 0;
    } else if (result == FlovaProvisioningResponse::StorageFailed) {
      accepted_ = false;
      handoffReady_ = false;
      copyErrorLocked("storage_failed");
    } else {
      accepted_ = false;
      handoffReady_ = false;
      copyErrorLocked("invalid_handoff");
    }
    portEXIT_CRITICAL(&lock_);
  }

  bool startProvisioning() override {
    if (managerStarted_) return true;
    if (identity_) configure(*identity_);
    if (!proofValid_ || (identity_ && !identity_->pairing() && !pop_[0])) {
      copyError("proof_of_possession_required");
      return false;
    }
    if (bleMemoryReleased_) {
      copyError("ble_restart_required");
      return false;
    }

    autoReconnectBeforeProvisioning_ = WiFi.getAutoReconnect();
    autoReconnectSaved_ = true;
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(true, true);
    WiFi.mode(WIFI_STA);
    portENTER_CRITICAL(&lock_);
    handoffReady_ = false;
    credentialsReady_ = false;
    credentialFailurePending_ = false;
    credentialSuccessPending_ = false;
    attempted_ = false;
    accepted_ = false;
    lastError_[0] = 0;
    portEXIT_CRITICAL(&lock_);

    wifi_prov_mgr_config_t config = {};
    config.scheme = wifi_prov_scheme_ble;
#if FLOVA_ENABLE_BLE_CONTROL
    config.scheme_event_handler = WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BT;
#else
    config.scheme_event_handler = WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM;
#endif
    config.app_event_handler.event_cb = provisioningEvent;
    config.app_event_handler.user_data = this;
    if (wifi_prov_mgr_init(config) != ESP_OK) {
      restoreAutoReconnect();
      copyError("ble_manager_init_failed");
      return false;
    }
    managerInitialized_ = true;

    if (wifi_prov_mgr_endpoint_create(kHandoffEndpoint) != ESP_OK ||
        wifi_prov_mgr_endpoint_create(kStatusEndpoint) != ESP_OK ||
        wifi_prov_mgr_disable_auto_stop(1000) != ESP_OK) {
      deinitManager();
      restoreAutoReconnect();
      copyError("ble_endpoint_init_failed");
      return false;
    }

    const char* capabilities[] = {kHandoffEndpoint, kStatusEndpoint};
    wifi_prov_mgr_set_app_info("flova", FLOVA_FIRMWARE_VERSION, capabilities,
                               sizeof(capabilities) / sizeof(capabilities[0]));

    char serviceName[30] = {};
#ifdef FLOVA_BLE_NAME
    // Bound devices must keep the account-derived discovery tag.
    static_assert(sizeof(FLOVA_BLE_NAME) > 1 && sizeof(FLOVA_BLE_NAME) <= 23,
                  "FLOVA_BLE_NAME must be 1 to 22 UTF-8 bytes");
    if (tag_[0] == 'N') {
      // Flova first-time setup service, little-endian on the wire.
      // cef6fa7b-c7d4-468b-9603-c3aac3333070
      static uint8_t setupUuid[] = {0x70, 0x30, 0x33, 0xc3, 0xaa, 0xc3, 0x03, 0x96,
                                    0x8b, 0x46, 0xd4, 0xc7, 0x7b, 0xfa, 0xf6, 0xce};
      wifi_prov_scheme_ble_set_service_uuid(setupUuid);
      snprintf(serviceName, sizeof(serviceName), "%s-%06lX",
               FLOVA_BLE_NAME, static_cast<unsigned long>(ESP.getEfuseMac() >> 24) & 0xffffffUL);
    } else
#endif
    {
      snprintf(serviceName, sizeof(serviceName), "Flova-BLE-%s", tag_);
    }
    if (wifi_prov_mgr_start_provisioning(
            WIFI_PROV_SECURITY_1, pop_[0] ? pop_ : nullptr, serviceName,
            nullptr) != ESP_OK) {
      deinitManager();
      restoreAutoReconnect();
      copyError("ble_start_failed");
      return false;
    }

    if (wifi_prov_mgr_endpoint_register(kHandoffEndpoint, handleHandoff,
                                        this) != ESP_OK ||
        wifi_prov_mgr_endpoint_register(kStatusEndpoint, handleStatus,
                                        this) != ESP_OK) {
      stopProvisioning();
      copyError("ble_endpoint_register_failed");
      return false;
    }

    managerStarted_ = true;
    return true;
  }

  bool stopProvisioning() override {
    if (managerInitialized_) {
      wifi_prov_mgr_stop_provisioning();
      wifi_prov_mgr_wait();
      deinitManager();
    }
    portENTER_CRITICAL(&lock_);
    credentialFailurePending_ = false;
    credentialSuccessPending_ = false;
    portEXIT_CRITICAL(&lock_);
    restoreAutoReconnect();
    return true;
  }

  bool requiresRestartBeforeProvisioning() const override {
    return bleMemoryReleased_;
  }

 private:
  FlovaEsp32BleIdentity* identity_ = nullptr;
  static const uint32_t kCredentialSuccessGraceMs = 1500UL;
  static constexpr const char* kHandoffEndpoint = "flova-handoff";
  static constexpr const char* kStatusEndpoint = "flova-status";

  static void provisioningEvent(void* context, wifi_prov_cb_event_t event,
                                void* eventData) {
    FlovaEsp32BleProvisioning* self =
        static_cast<FlovaEsp32BleProvisioning*>(context);
    if (!self) return;

    if (event == WIFI_PROV_CRED_RECV) {
      if (self->identity_) self->identity_->wifiAttempt(false);
      // A new credential submission supersedes the previous retryable error.
      // The manager owns the actual station attempt and reports its result
      // through the following CRED_SUCCESS/CRED_FAIL event.
      portENTER_CRITICAL(&self->lock_);
      self->credentialsReady_ = false;
      self->credentialFailurePending_ = false;
      self->credentialSuccessPending_ = false;
      self->lastError_[0] = 0;
      portEXIT_CRITICAL(&self->lock_);
    } else if (event == WIFI_PROV_CRED_SUCCESS) {
      const uint32_t now = millis();
      portENTER_CRITICAL(&self->lock_);
      self->credentialsReady_ = true;
      self->credentialFailurePending_ = false;
      self->credentialSuccessAtMs_ = now;
      self->credentialSuccessPending_ = true;
      portEXIT_CRITICAL(&self->lock_);
    } else if (event == WIFI_PROV_CRED_FAIL) {
      if (self->identity_) self->identity_->wifiAttempt(true);
      const char* error = "wifi_failed";
      if (eventData) {
        const wifi_prov_sta_fail_reason_t reason =
            *static_cast<const wifi_prov_sta_fail_reason_t*>(eventData);
        if (reason == WIFI_PROV_STA_AP_NOT_FOUND) {
          error = "wifi_ap_not_found";
        } else if (reason == WIFI_PROV_STA_AUTH_ERROR) {
          error = "wifi_auth_failed";
        }
      }
      portENTER_CRITICAL(&self->lock_);
      self->credentialsReady_ = false;
      self->copyErrorLocked(error);
      self->credentialSuccessPending_ = false;
      // Defer the reset until loop() so the manager and Arduino Wi-Fi event
      // callbacks cannot mutate the STA state re-entrantly. The reset clears
      // the failed credentials while retaining the BLE provisioning session.
      self->credentialFailurePending_ = true;
      self->handoffReady_ = false;
      portEXIT_CRITICAL(&self->lock_);
    }
  }

  static esp_err_t handleHandoff(uint32_t session, const uint8_t* input, ssize_t length,
                                 uint8_t** output, ssize_t* outputLength,
                                 void* context) {
    FlovaEsp32BleProvisioning* self =
        static_cast<FlovaEsp32BleProvisioning*>(context);
    if (!self || !input || length <= 0 ||
        static_cast<size_t>(length) >= kMaxHandoffBytes)
      return ESP_ERR_INVALID_ARG;

    if (length == 110 && input[0] == 'E' && input[1] == '2') {
      char response[300];
      portENTER_CRITICAL(&self->lock_);
      const bool ready = self->handoffReady_;
      portEXIT_CRITICAL(&self->lock_);
      if (!self->identity_ || ready ||
          !self->identity_->enroll(session, input, length, response, sizeof(response)))
        return ESP_ERR_INVALID_ARG;
      return makeResponse(response, output, outputLength);
    }
    flova::ProvisioningHandoff handoff;
    if (!flova::parseWifiProvisioningHandoff(
            reinterpret_cast<const char*>(input), static_cast<size_t>(length), handoff)) {
      self->copyError("invalid_handoff");
      return makeResponse("{\"ok\":false,\"error\":\"invalid_handoff\"}",
                          output, outputLength);
    }

    if (!self->identity_ || !self->identity_->acceptsHandoff(session, handoff.token))
      return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&self->lock_);
    self->handoff_ = handoff;
    self->handoffReady_ = true;
    self->attempted_ = false;
    self->accepted_ = false;
    self->lastError_[0] = 0;
    portEXIT_CRITICAL(&self->lock_);
    return makeResponse("{\"ok\":true,\"status\":\"received\"}", output,
                        outputLength);
  }

  static esp_err_t handleStatus(uint32_t, const uint8_t*, ssize_t, uint8_t** output,
                                ssize_t* outputLength, void* context) {
    FlovaEsp32BleProvisioning* self =
        static_cast<FlovaEsp32BleProvisioning*>(context);
    if (!self) return ESP_ERR_INVALID_ARG;
    char error[sizeof(self->lastError_)] = {};
    portENTER_CRITICAL(&self->lock_);
    const bool accepted = self->accepted_;
    memcpy(error, self->lastError_, sizeof(error));
    portEXIT_CRITICAL(&self->lock_);
    error[sizeof(error) - 1] = 0;
    char response[160] = {};
    if (accepted) {
      strcpy(response, "{\"status\":\"accepted\"}");
    } else if (error[0]) {
      snprintf(response, sizeof(response),
               "{\"status\":\"setup_mode\",\"protocol\":\"flova-link-v1\",\"can_retry\":true,\"last_error_code\":\"%s\"}",
               error);
    } else {
      strcpy(response,
             "{\"status\":\"setup_mode\",\"protocol\":\"flova-link-v1\",\"can_retry\":true}");
    }
    return makeResponse(response, output, outputLength);
  }

  static esp_err_t makeResponse(const char* value, uint8_t** output,
                                ssize_t* outputLength) {
    if (!value || !output || !outputLength) return ESP_ERR_INVALID_ARG;
    const size_t length = strlen(value);
    // protocomm owns and releases endpoint response buffers after dispatch;
    // keep this allocation limited to the bounded setup response path.
    uint8_t* buffer = static_cast<uint8_t*>(malloc(length));
    if (!buffer) return ESP_ERR_NO_MEM;
    memcpy(buffer, value, length);
    *output = buffer;
    *outputLength = static_cast<ssize_t>(length);
    return ESP_OK;
  }

  void deinitManager() {
    wifi_prov_mgr_deinit();
#if !FLOVA_ENABLE_BLE_CONTROL
    bleMemoryReleased_ = true;
#endif
    managerInitialized_ = false;
    managerStarted_ = false;
  }

  void copyErrorLocked(const char* value) {
    if (!value) return;
    strncpy(lastError_, value, sizeof(lastError_) - 1);
    lastError_[sizeof(lastError_) - 1] = 0;
  }

  void copyError(const char* value) {
    portENTER_CRITICAL(&lock_);
    copyErrorLocked(value);
    portEXIT_CRITICAL(&lock_);
  }

  void restoreAutoReconnect() {
    if (!autoReconnectSaved_) return;
    WiFi.setAutoReconnect(autoReconnectBeforeProvisioning_);
    autoReconnectSaved_ = false;
  }

  static const size_t kMaxHandoffBytes = 768;
  portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
  FlovaProvisioningHandler handler_ = nullptr;
  void* context_ = nullptr;
  char pop_[34] = {};
  char tag_[13] = {};
  bool proofValid_;
  char lastError_[40] = {};
  flova::ProvisioningHandoff handoff_;
  bool managerInitialized_ = false;
  bool managerStarted_ = false;
  bool bleMemoryReleased_ = false;
  bool handoffReady_ = false;
  bool credentialsReady_ = false;
  bool credentialFailurePending_ = false;
  bool credentialSuccessPending_ = false;
  uint32_t credentialSuccessAtMs_ = 0;
  bool attempted_ = false;
  bool accepted_ = false;
  bool autoReconnectBeforeProvisioning_ = true;
  bool autoReconnectSaved_ = false;
};
