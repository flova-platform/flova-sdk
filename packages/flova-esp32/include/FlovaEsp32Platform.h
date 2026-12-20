#pragma once

#include <FlovaFeatures.h>

#include <Arduino.h>
#if FLOVA_ENABLE_OTA
#include <HTTPClient.h>
#include <Update.h>
#endif
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509.h>
#include <atomic>
#include <sdkconfig.h>
#include <esp_ota_ops.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <errno.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>

#include <FlovaArduinoPlatform.h>
#include <FlovaLinkParsing.h>
#include <FlovaOtaTimeout.h>
#include <FlovaTlsRoots.h>

namespace flova {
namespace esp32 {
namespace detail {
void ensureOtaRollbackSupport();
}  // namespace detail
}  // namespace esp32
}  // namespace flova

#ifndef FLOVA_HTTPS_TIMEOUT_MS
#define FLOVA_HTTPS_TIMEOUT_MS 15000
#endif

// ESP32 owns the concrete socket, TLS policy, flash updater, and partition
// capability. The Arduino package only sees the bounded Client/platform seam.
class FlovaEsp32Platform final : public FlovaArduinoPlatform {
 public:
  FlovaEsp32Platform() { flova::esp32::detail::ensureOtaRollbackSupport(); }
  ~FlovaEsp32Platform() override {
    stopping_.store(true);
    closeLink();
    // The worker finishes TLS using its own deadlines. Never destroy its
    // client or storage from another task.
    while (linkTask_ && !exited_.load()) delay(1);
#if FLOVA_ENABLE_OTA
    while (otaStatus_.load() == OtaTaskStatus::Running) delay(1);
#endif
  }

  bool connected() override {
    return !linkCancel_.load() && linkOpenStatus_.load() == LinkOpenStatus::Connected;
  }
  int available() override {
    return connected() ? static_cast<int>(rxProduced_.load() - rxConsumed_.load()) : 0;
  }
  int read() override {
    const uint32_t tail = rxConsumed_.load();
    if (!connected() || tail == rxProduced_.load()) return -1;
    const uint8_t value = rx_[tail % sizeof(rx_)];
    rxConsumed_.store(tail + 1);
    return value;
  }
  int read(uint8_t* dst, size_t maxLen) override {
    if (!connected() || !dst || !maxLen) return 0;
    const uint32_t tail = rxConsumed_.load();
    const uint32_t avail = rxProduced_.load() - tail;
    if (!avail) return 0;
    size_t count = avail;
    if (count > maxLen) count = maxLen;
    const size_t offset = tail % sizeof(rx_);
    const size_t first = sizeof(rx_) - offset;
    if (count <= first) {
      memcpy(dst, rx_ + offset, count);
    } else {
      memcpy(dst, rx_ + offset, first);
      memcpy(dst + first, rx_, count - first);
    }
    rxConsumed_.store(tail + static_cast<uint32_t>(count));
    return static_cast<int>(count);
  }
  bool linkClosed() const override {
    const LinkOpenStatus state = linkOpenStatus_.load();
    return state == LinkOpenStatus::Idle || state == LinkOpenStatus::Failed;
  }

  bool startLink(const char* host, uint16_t port) override {
    if (!host || !host[0] || strlen(host) >= sizeof(linkHost_) || !port ||
        !linkClosed() ||
#if FLOVA_ENABLE_OTA
        otaStatus_.load() != OtaTaskStatus::Idle ||
#endif
        stopping_.load()) return false;
    memcpy(linkHost_, host, strlen(host) + 1);
    linkPort_ = port;
    rxProduced_.store(0);
    rxConsumed_.store(0);
    txLength_.store(0);
    linkCancel_.store(false);
    generation_.fetch_add(1);
    openFailure_.store(OpenFailure::Unknown);
    linkOpenStatus_.store(LinkOpenStatus::Opening);
    if (!linkTask_ &&
        xTaskCreate(runLinkTask, "flova-link", kLinkTaskStackBytes, this,
                    1, &linkTask_) != pdPASS) {
      openFailure_.store(OpenFailure::Memory);
      linkOpenStatus_.store(LinkOpenStatus::Failed);
      return false;
    }
    return true;
  }

  FlovaLinkOpenStatus pollLink() override {
    if (connected()) return FlovaLinkOpenStatus::Connected;
    return linkClosed() ? FlovaLinkOpenStatus::Failed : FlovaLinkOpenStatus::InProgress;
  }

  void closeLink() override {
    generation_.fetch_add(1);
    linkCancel_.store(true);
    openFailure_.store(OpenFailure::Unknown);
  }
  bool resourceRecoveryRequired() const override { return openFailure_.load() == OpenFailure::Memory; }
  const char* linkError() const override {
    switch (openFailure_.load()) {
      case OpenFailure::Dns: return "link_dns_failed";
      case OpenFailure::Network: return "link_tcp_failed";
      case OpenFailure::Memory: return "insufficient_tls_heap";
      case OpenFailure::Tls: return "link_tls_failed";
      default: return "link_open_failed";
    }
  }
  bool linkWriteBusy() const override { return txLength_.load() != 0; }

  bool submitLinkWrite(const uint8_t* data, size_t length) override {
    if (!connected() || linkWriteBusy() || !data || !length ||
        length > sizeof(tx_)) return false;
    memcpy(tx_, data, length);
    txLength_.store(length);
    return true;
  }
  bool serviceLinkWrite() override {
    return linkOpenStatus_.load() != LinkOpenStatus::Failed;
  }

#if FLOVA_ENABLE_OTA
  uint32_t otaMaxImageBytes() const override {
    return ESP.getFreeSketchSpace();
  }

  FlovaOtaStrategy otaStrategy() const override {
    return FlovaOtaStrategy::Ab;
  }

  const char* otaBootLayoutVersion() const override {
#if defined(FLOVA_OTA_BOOT_LAYOUT_VERSION)
    return FLOVA_OTA_BOOT_LAYOUT_VERSION;
#else
    return "esp32-ab";
#endif
  }

  bool otaRollbackCapable() const override {
#if defined(CONFIG_APP_ROLLBACK_ENABLE) && CONFIG_APP_ROLLBACK_ENABLE
    return true;
#else
    return false;
#endif
  }

#endif
  FlovaOtaBootState otaBootState() const override {
#if defined(CONFIG_APP_ROLLBACK_ENABLE) && CONFIG_APP_ROLLBACK_ENABLE
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY)
      return FlovaOtaBootState::Candidate;
#endif
    return FlovaOtaBootState::Stable;
  }

  bool confirmOtaBoot() override {
#if defined(CONFIG_APP_ROLLBACK_ENABLE) && CONFIG_APP_ROLLBACK_ENABLE
    return esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
#else
    return false;
#endif
  }

  bool rollbackOtaBoot() override {
#if defined(CONFIG_APP_ROLLBACK_ENABLE) && CONFIG_APP_ROLLBACK_ENABLE
    return esp_ota_mark_app_invalid_rollback_and_reboot() == ESP_OK;
#else
    return false;
#endif
  }

#if FLOVA_ENABLE_OTA
  flova::OtaInstallResult installOta(const FlovaLinkOtaOffer& offer) override {
    // Board-loop fallback when task creation fails. Never compete with a
    // running installer for the shared Link write buffer.
    if (otaStatus_.load() != OtaTaskStatus::Idle) return flova::OtaInstallResult::ResourceUnavailable;
    return transferOta(offer);
  }

 private:
  flova::OtaInstallResult transferOta(const FlovaLinkOtaOffer& offer) {
    const uint32_t startedAt = millis();
    if (!linkClosed()) return flova::OtaInstallResult::ResourceUnavailable;
    if (strncmp(offer.url, "https://", 8) != 0 || !offer.sizeBytes ||
        offer.sizeBytes > otaMaxImageBytes())
      return flova::OtaInstallResult::DownloadFailed;

    HTTPClient http;
    WiFiClientSecure client;
    client.setHandshakeTimeout(10);
    client.setCACert(FLOVA_TLS_ROOT_CERTS);
    client.setTimeout((FLOVA_HTTPS_TIMEOUT_MS + 999UL) / 1000UL);
    if (!http.begin(client, offer.url))
      return flova::OtaInstallResult::DownloadFailed;
    http.setTimeout(FLOVA_HTTPS_TIMEOUT_MS);
    const int status = http.GET();
    if (status != HTTP_CODE_OK || static_cast<uint32_t>(http.getSize()) != offer.sizeBytes) {
      http.end();
      return flova::OtaInstallResult::DownloadFailed;
    }
    WiFiClient* stream = http.getStreamPtr();
    if (!stream) {
      http.end();
      return flova::OtaInstallResult::DownloadFailed;
    }
    if (!Update.begin(offer.sizeBytes)) {
      http.end();
      return flova::OtaInstallResult::FlashFailed;
    }

    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
#if MBEDTLS_VERSION_MAJOR >= 3
    if (mbedtls_sha256_starts(&hash, 0) != 0) {
#else
    if (mbedtls_sha256_starts_ret(&hash, 0) != 0) {
#endif
      mbedtls_sha256_free(&hash);
      abortUpdate();
      http.end();
      return flova::OtaInstallResult::HashMismatch;
    }

    uint32_t written = 0;
    uint32_t lastProgressAt = millis();
    while ((http.connected() || stream->available() > 0) && written < offer.sizeBytes) {
      if (flovaOtaTimedOut(millis(), startedAt, lastProgressAt, FLOVA_HTTPS_TIMEOUT_MS)) {
        abortUpdate();
        http.end();
        mbedtls_sha256_free(&hash);
        return flova::OtaInstallResult::DownloadFailed;
      }
      const int avail = stream->available();
      if (avail <= 0) {
        delay(1);
        continue;
      }
      const size_t available = static_cast<size_t>(avail);
      const size_t remaining = offer.sizeBytes - written;
      const size_t count = stream->readBytes(tx_, min(remaining, min(available, sizeof(tx_))));
      if (!count) {
        abortUpdate();
        http.end();
        mbedtls_sha256_free(&hash);
        return flova::OtaInstallResult::DownloadFailed;
      }
      if (Update.write(tx_, count) != count) {
        abortUpdate();
        http.end();
        mbedtls_sha256_free(&hash);
        return flova::OtaInstallResult::FlashFailed;
      }
#if MBEDTLS_VERSION_MAJOR >= 3
      if (mbedtls_sha256_update(&hash, tx_, count) != 0) {
#else
      if (mbedtls_sha256_update_ret(&hash, tx_, count) != 0) {
#endif
        abortUpdate();
        http.end();
        mbedtls_sha256_free(&hash);
        return flova::OtaInstallResult::HashMismatch;
      }
      written += count;
      lastProgressAt = millis();
    }
    http.end();

    uint8_t digest[32] = {};
#if MBEDTLS_VERSION_MAJOR >= 3
    const bool hashed = mbedtls_sha256_finish(&hash, digest) == 0;
#else
    const bool hashed = mbedtls_sha256_finish_ret(&hash, digest) == 0;
#endif
    mbedtls_sha256_free(&hash);
    if (written != offer.sizeBytes) {
      abortUpdate();
      return flova::OtaInstallResult::DownloadFailed;
    }
    if (!hashed || !flova::sha256HexMatches(digest, sizeof(digest), offer.sha256)) {
      abortUpdate();
      return flova::OtaInstallResult::HashMismatch;
    }
    return Update.end(true) ? flova::OtaInstallResult::Installed
                            : flova::OtaInstallResult::FlashFailed;
  }

 public:
  bool beginOtaInstall(const FlovaLinkOtaOffer& offer) override {
    if (!linkClosed() || otaStatus_.load() != OtaTaskStatus::Idle) return false;
    otaOffer_ = offer;
    otaStatus_.store(OtaTaskStatus::Running);
    if (xTaskCreate(runOtaTask, "flova-ota", kOtaTaskStackBytes, this,
                    1, nullptr) != pdPASS) {
      otaStatus_.store(OtaTaskStatus::Idle);
      return false;
    }
    return true;
  }

  bool otaInstallInProgress() const override {
    return otaStatus_.load() == OtaTaskStatus::Running;
  }

  bool takeOtaInstallResult(flova::OtaInstallResult& output) override {
    if (otaStatus_.load() != OtaTaskStatus::Complete) return false;
    output = otaResult_;
    otaStatus_.store(OtaTaskStatus::Idle);
    return true;
  }

#endif
 private:
  enum class LinkOpenStatus : uint8_t { Idle, Opening, Connected, Failed };
  enum class OtaTaskStatus : uint8_t { Idle, Running, Complete };
  static const uint32_t kLinkTaskStackBytes = 8192;
#if FLOVA_ENABLE_OTA
  static const uint32_t kOtaTaskStackBytes = 8192;

  static void runOtaTask(void* context) {
    FlovaEsp32Platform* self = static_cast<FlovaEsp32Platform*>(context);
    self->otaResult_ = self->transferOta(self->otaOffer_);
    self->otaStatus_.store(OtaTaskStatus::Complete);
    vTaskDelete(nullptr);
  }

#endif
  static void runLinkTask(void* context) {
    FlovaEsp32Platform* self = static_cast<FlovaEsp32Platform*>(context);
    {
      // This task is the sole owner for the entire socket lifetime.
      WiFiClientSecure client;
      while (!self->stopping_.load()) {
        if (self->linkOpenStatus_.load() != LinkOpenStatus::Opening) {
          vTaskDelay(1);
          continue;
        }
        const uint32_t generation = self->generation_.load();
        client.setCACert(FLOVA_TLS_ROOT_CERTS);
        client.setHandshakeTimeout(10);
        // The connect overload below sets the 5000 ms timeout before opening
        // TLS. Calling setTimeout() here would apply socket options to the
        // uninitialized TLS descriptor on this Arduino ESP32 core.
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_WARN
        const uint32_t started = millis();
#endif
        errno = 0;
        bool ok = !self->linkCancel_.load() &&
                  client.connect(self->linkHost_, self->linkPort_, 5000);
        // Arduino ESP32's TLS connect already enables TCP_NODELAY; do not
        // repeat the socket option operation after the handshake.
        if (!ok && !self->linkCancel_.load() &&
            generation == self->generation_.load()) {
          const int socketError = errno;
          const int native = client.lastError(nullptr, 0);
          IPAddress address;
          OpenFailure failure = OpenFailure::Unknown;
          if (native == MBEDTLS_ERR_SSL_ALLOC_FAILED || native == MBEDTLS_ERR_X509_ALLOC_FAILED)
            failure = OpenFailure::Memory;
          else if (native < -1) failure = OpenFailure::Tls;
          else if (!WiFi.hostByName(self->linkHost_, address)) failure = OpenFailure::Dns;
          else if (native == -1 && (socketError == ENETUNREACH || socketError == EHOSTUNREACH))
            failure = OpenFailure::Network;
          self->openFailure_.store(failure);
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_WARN
          FLOVA_SERIAL_PRINTF_WARN("[flova] Link open failed generation=%lu native=%d elapsed_ms=%lu\n",
                                   static_cast<unsigned long>(generation), native,
                                   static_cast<unsigned long>(millis() - started));
#endif
        }
        if (ok && generation == self->generation_.load() && !self->linkCancel_.load())
          self->linkOpenStatus_.store(LinkOpenStatus::Connected);
        size_t offset = 0;
        uint32_t progressAt = millis();
        while (ok && !self->stopping_.load() && !self->linkCancel_.load() &&
               generation == self->generation_.load()) {
          const size_t length = self->txLength_.load();
          if (length) {
            if (!offset) progressAt = millis();
            const size_t count = client.write(self->tx_ + offset, length - offset);
            if (!count) { ok = false; break; }
            offset += count;
            if (offset == length) {
              offset = 0;
              self->txLength_.store(0);
            } else if (millis() - progressAt >= 5000UL) {
              ok = false;
              break;
            }
          }
          // Stop reading when the ring is full; TCP supplies backpressure.
          uint32_t head = self->rxProduced_.load();
          const uint32_t tail = self->rxConsumed_.load();
          size_t budget = 128;
          while (budget-- && head - tail < sizeof(self->rx_) && client.available() > 0) {
            const int byte = client.read();
            if (byte < 0) break;
            self->rx_[head++ % sizeof(self->rx_)] = static_cast<uint8_t>(byte);
            self->rxProduced_.store(head);
          }
          if (!client.connected() && client.available() == 0 &&
              self->rxProduced_.load() == self->rxConsumed_.load()) ok = false;
          vTaskDelay(1);
        }
        client.stop();
        self->txLength_.store(0);
        self->linkOpenStatus_.store(self->linkCancel_.load()
            ? LinkOpenStatus::Idle : LinkOpenStatus::Failed);
      }
    }
    self->exited_.store(true);
    vTaskDelete(nullptr);
  }

#if FLOVA_ENABLE_OTA
  void abortUpdate() { Update.abort(); }
#endif
  TaskHandle_t linkTask_ = nullptr;
  std::atomic<LinkOpenStatus> linkOpenStatus_{LinkOpenStatus::Idle};
  std::atomic<bool> linkCancel_{false};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> exited_{false};
  std::atomic<uint32_t> generation_{0};
#if FLOVA_ENABLE_OTA
  std::atomic<OtaTaskStatus> otaStatus_{OtaTaskStatus::Idle};
  FlovaLinkOtaOffer otaOffer_ = {};
  flova::OtaInstallResult otaResult_ = flova::OtaInstallResult::DownloadFailed;
#endif
  std::atomic<uint32_t> rxProduced_{0}, rxConsumed_{0};
  std::atomic<size_t> txLength_{0};
  uint8_t rx_[1024] = {};
  // The Link worker publishes Idle/Failed after its last write. OTA may then
  // borrow tx_ until completion; startLink rejects that entire interval.
  uint8_t tx_[512] = {};
  enum class OpenFailure : uint8_t { Unknown, Dns, Network, Memory, Tls };
  std::atomic<OpenFailure> openFailure_{OpenFailure::Unknown};
  char linkHost_[128] = {};
  uint16_t linkPort_ = 0;
};
