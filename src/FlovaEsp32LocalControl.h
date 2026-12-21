#pragma once

#include <Arduino.h>
#include <esp_system.h>
#include <math.h>

#include <FlovaArduino.h>
#ifdef FLOVA_NIMBLE_CONTROL
#include <FlovaNimbleControl.h>
#else
#include <protocomm_ble.h>
#endif
#include <protocomm_security1.h>
#include <mbedtls/md.h>

namespace flova { namespace esp32 { namespace detail {
void ensureBleArduinoSupport();
} } }

// One static instance per board. The code and allowlist must outlive the service.
// No provisioning endpoints are registered on this transport.
class FlovaEsp32LocalControl final {
 public:
  template <size_t N>
  FlovaEsp32LocalControl(const char (&code)[33], const DatastreamId (&allowed)[N])
      : key_(reinterpret_cast<const uint8_t*>(code)), allowed_(allowed), count_(N) {
    static_assert(N > 0 && N <= 4, "Allow one to four home controls");
    flova::esp32::detail::ensureBleArduinoSupport();
  }
  ~FlovaEsp32LocalControl() { if (pc_) stop(); }
  FlovaEsp32LocalControl(const FlovaEsp32LocalControl&) = delete;
  FlovaEsp32LocalControl& operator=(const FlovaEsp32LocalControl&) = delete;

  template <typename Board>
  void run(Board& board) {
    FlovaStatusSnapshot status;
    board.status(status);
    const uint8_t* uuid = board.deviceUuid();
    // The owner's phone can be offline while the board is still connected.
    bool available = key_ && key_[0] && allowed_[0] && uuid && status.runtimeReady &&
        !status.maintenance &&
        !board.restartRequired() && !board.provisioning();
#ifndef FLOVA_NIMBLE_CONTROL
    available = available && !status.linkConnected;
#endif
    if (!available || stopping_) {
      waiting_ = false;
      attempted_ = false;
      if (pc_) stop();
      return;
    }
    if (!pc_) {
      const uint32_t now = millis();
      if (!waiting_) {
        waiting_ = true;
        since_ = now;
      }
      const bool immediate = !attempted_ && status.linkConnected;
      if (immediate || static_cast<uint32_t>(now - since_) >= 15000UL) {
        attempted_ = true;
        since_ = now;
        start(uuid);
      }
      return;
    }
    portENTER_CRITICAL(&lock_);
    const bool pending = phase_ == Pending;
    if (pending) phase_ = Applying;
    portEXIT_CRITICAL(&lock_);
    if (!pending) return;

    // The callback cannot replace a request in Applying. Only this loop writes hardware.
    const bool accepted = apply(board.device(), uuid);
    frame_[43] = accepted ? 1 : 0;
    const bool signedResult = hmacSha256(result_ + 1, frame_, 44);
    result_[0] = frame_[43];
    portENTER_CRITICAL(&lock_);
    phase_ = signedResult ? Done : Idle;
    portEXIT_CRITICAL(&lock_);
  }

  void stop() {
    if (!pc_) return;
    stopping_ = true;
#ifdef FLOVA_NIMBLE_CONTROL
    transport_.stop();
#else
    protocomm_ble_stop(pc_);
#endif
    protocomm_delete(pc_);
    pc_ = nullptr;
    phase_ = Idle;
    stopping_ = false;
  }

 private:
  bool hmacSha256(uint8_t out[32], const uint8_t* data, size_t len) const {
    const auto* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return md && mbedtls_md_hmac(md, key_, 32, data, len, out) == 0;
  }
  enum Phase { Idle, Challenged, Pending, Applying, Done };
  // challenge[16], UUID[16], big-endian stream ID, type, little-endian binary64, MAC[32].
  bool apply(flova::Device& device, const uint8_t* uuid) {
    uint8_t expected[32] = {};
    if (millis() - issued_ > 10000UL || memcmp(uuid, frame_ + 16, 16) ||
        !hmacSha256(expected, frame_, 43)) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < sizeof(expected); ++i) diff |= static_cast<uint8_t>(expected[i] ^ frame_[43 + i]);
    if (diff != 0) return false;
    const DatastreamId id = static_cast<DatastreamId>((frame_[32] << 8) | frame_[33]);
    if (!flovaValidDatastreamId(id)) return false;
    size_t index = 0;
    while (index < count_ && allowed_[index] != id) ++index;
    if (index == count_) return false;
    double value;
    memcpy(&value, frame_ + 35, sizeof(value));
    if (!isfinite(value)) return false;
    if (frame_[34] == 1 && (value == 0 || value == 1))
      return device.write(id, flova::Value::from(value == 1)).accepted();
    if (frame_[34] == 2) return device.write(id, flova::Value::from(value)).accepted();
    return false;
  }

  static esp_err_t endpoint(uint32_t session, const uint8_t* input, ssize_t length,
                            uint8_t** output, ssize_t* size, void* context) {
    if (!input || !output || !size || !context || (length != 1 && length != 75))
      return ESP_ERR_INVALID_ARG;
    auto& self = *static_cast<FlovaEsp32LocalControl*>(context);
    // protocomm requires an owned response and frees it after encryption.
    *output = static_cast<uint8_t*>(malloc(33));
    if (!*output) return ESP_ERR_NO_MEM;
    *size = 1;
    **output = 0xff;
    const bool challenge = length == 1 && input[0] == 1;
    if (challenge) esp_fill_random(*output, 16);
    portENTER_CRITICAL(&self.lock_);
    if (challenge && self.phase_ != Pending && self.phase_ != Applying) {
      self.session_ = session;
      self.issued_ = millis();
      memcpy(self.frame_, *output, 16);
      self.phase_ = Challenged;
      *size = 16;
    } else if (session == self.session_ && length == 75 && self.phase_ == Challenged &&
               !memcmp(input, self.frame_, 16)) {
      memcpy(self.frame_, input, 75);
      self.phase_ = Pending;
      **output = 2;
    } else if (session == self.session_ && length == 1 && input[0] == 2) {
      if (self.phase_ == Done) {
        memcpy(*output, self.result_, 33);
        *size = 33;
      } else if (self.phase_ == Pending || self.phase_ == Applying) {
        **output = 2;
      }
    }
    portEXIT_CRITICAL(&self.lock_);
    return ESP_OK;
  }

  void start(const uint8_t* uuid) {
    for (size_t i = 0; i < 32; ++i) {
      if (!(key_[i] >= '0' && key_[i] <= '9') && !(key_[i] >= 'a' && key_[i] <= 'f')) return;
    }
    pc_ = protocomm_new();
    if (!pc_) return;
#ifdef FLOVA_NIMBLE_CONTROL
    char name[17];
    snprintf(name, sizeof(name), "Flova-C-%02x%02x%02x%02x", uuid[0], uuid[1], uuid[2], uuid[3]);
#else
    auto& config = config_;
    snprintf(config.device_name, sizeof(config.device_name), "Flova-C-%02x%02x%02x%02x",
             uuid[0], uuid[1], uuid[2], uuid[3]);
    const uint8_t service[16] = {0x52,0xbd,0x09,0xe8,0x1a,0xb4,0x42,0x81,0xa7,0xd4,0x19,0x0c,0x00,0xff,0xb1,0x9e};
    memcpy(config.service_uuid, service, sizeof(service));
    config.nu_lookup = endpoints_;
    config.nu_lookup_count = 3;
    if (protocomm_ble_start(pc_, &config) != ESP_OK) {
      protocomm_delete(pc_);
      pc_ = nullptr;
      return;
    }
#endif
    proof_.data = key_;
    proof_.len = 32;
    if (protocomm_set_security(pc_, "prov-session", &protocomm_security1, &proof_) != ESP_OK ||
        protocomm_set_version(pc_, "proto-ver", "{\"prov\":{\"ver\":\"v1.1\",\"sec_ver\":1,\"cap\":[]}}") != ESP_OK ||
        protocomm_add_endpoint(pc_, "flova-control", endpoint, this) != ESP_OK) {
      stop();
      return;
    }
#ifdef FLOVA_NIMBLE_CONTROL
    if (!transport_.start(pc_, name)) stop();
#endif
  }

  const uint8_t* key_;
  const DatastreamId* allowed_;
  const size_t count_;
  protocomm_t* pc_ = nullptr;
#ifdef FLOVA_NIMBLE_CONTROL
  FlovaNimbleControl transport_;
#else
  // protocomm retains pointers into the config during asynchronous GATT setup.
  protocomm_ble_config_t config_ = {};
  protocomm_ble_name_uuid_t endpoints_[3] = {
      {"prov-session", 0xff51}, {"proto-ver", 0xff52}, {"flova-control", 0xff53}};
#endif
  protocomm_security_pop_t proof_ = {};
  portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
  Phase phase_ = Idle;
  bool waiting_ = false;
  bool attempted_ = false;
  bool stopping_ = false;
  uint32_t since_ = 0, issued_ = 0, session_ = 0;
  uint8_t frame_[75] = {}, result_[33] = {};
};
