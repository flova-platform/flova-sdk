#pragma once

#include <FlovaFeatures.h>

#if FLOVA_ENABLE_OTA
#include <FlovaEsp8266OtaWriter.h>

#endif
#include <FlovaEsp8266FlashLog.h>
#include <FlovaFlashLog.h>

#include <Arduino.h>
#include <ESP8266WiFi.h>
#if FLOVA_ENABLE_OTA
#include <ESP8266HTTPClient.h>
#include <Updater.h>
#endif
#include <WiFiClientSecureBearSSL.h>
#include <bearssl/bearssl_hash.h>
#include <new>

#include <FlovaArduinoPlatform.h>
#include <FlovaLinkParsing.h>
#include <FlovaOtaTimeout.h>
#include <FlovaEsp8266TlsProfile.h>

class FlovaEsp8266Platform final : public FlovaArduinoPlatform {
 public:
  ~FlovaEsp8266Platform() override { releaseClient(); delete trustAnchors_; }
  FlovaEsp8266Platform() = default;
  FlovaEsp8266Platform(const FlovaEsp8266Platform&) = delete;
  FlovaEsp8266Platform& operator=(const FlovaEsp8266Platform&) = delete;

  bool connected() override { return client_ && client_->connected(); }
  int available() override { return client_ ? client_->available() : 0; }
  int read() override { return client_ ? client_->read() : -1; }
  int read(uint8_t* dst, size_t maxLen) override {
    if (!client_ || !dst || !maxLen) return 0;
    return client_->read(dst, maxLen);
  }
  bool linkClosed() const override { return !open_; }

  bool beginLink() override {
    if (trustAnchors_) return trustAnchors_->getCount() != 0;
    static const char roots[] PROGMEM = FLOVA_TLS_ROOT_CERTS;
    trustAnchors_ = new (std::nothrow) BearSSL::X509List(roots);
    resourceUnavailable_ = !trustAnchors_ || !trustAnchors_->getCount();
    if (resourceUnavailable_) { delete trustAnchors_; trustAnchors_ = nullptr; }
    return !resourceUnavailable_;
  }

  bool startLink(const char* host, uint16_t port) override {
    if (!host || !*host || strlen(host) >= sizeof(linkHost_) ||
        !port || open_ || !trustAnchors_) return false;
    memcpy(linkHost_, host, strlen(host) + 1);
    linkPort_ = port;
    opening_ = true;
    open_ = true;
    resourceUnavailable_ = false;
    linkError_ = "link_open_failed";
    return true;
  }

  FlovaLinkOpenStatus pollLink() override {
    if (opening_) {
      opening_ = false;
      const auto resources = flova::tlsResourceStatus(flova::TlsUse::Link);
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
      logLinkHeap("before Link");
#endif
      if (resources != flova::TlsResourceStatus::Ready) {
        resourceUnavailable_ = true;
        linkError_ = flova::tlsResourceError(resources);
        closeLink();
        return FlovaLinkOpenStatus::Failed;
      }
      if (!createClient()) {
        resourceUnavailable_ = true;
        linkError_ = "tls_client_allocation_failed";
        closeLink();
        return FlovaLinkOpenStatus::Failed;
      }
      flova::configureLinkTls(*client_, *trustAnchors_, time(nullptr));
      // Stock BearSSL is synchronous. This operation can pause device.run();
      // no polling facade can make its cryptographic work nonblocking.
      const uint32_t started = millis();
      bool connected = false;
      IPAddress address;
      // Resolve explicitly to distinguish a stalled resolver from a server
      // failure. BearSSL still connects by name for SNI and hostname checks.
      if (!WiFi.hostByName(linkHost_, address, 5000)) {
        linkError_ = "link_dns_failed";
        closeLink();
        return FlovaLinkOpenStatus::Failed;
      }
      connected = client_->connect(linkHost_, linkPort_);
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
      logLinkHeap(connected ? "TLS open" : "TLS failed");
#endif
      if (!connected) {
        const int code = client_->getLastSSLError();
        resourceUnavailable_ = code == -1000;
        linkError_ = resourceUnavailable_ ? "insufficient_tls_heap" :
                     code == 0 ? "link_tcp_failed" : "link_tls_failed";
        flova::logLinkTlsFailure(*client_);
        FLOVA_SERIAL_PRINTF_DEBUG("[flova] Link open elapsed_ms=%lu\n",
                      static_cast<unsigned long>(millis() - started));
        (void)started;
        closeLink();
        return FlovaLinkOpenStatus::Failed;
      }
      client_->setTimeout(5000);
      client_->setNoDelay(true);
    }
    return client_ && client_->connected() ? FlovaLinkOpenStatus::Connected
                               : FlovaLinkOpenStatus::Failed;
  }

  void closeLink() override {
    clearWrite();
    releaseClient();
    opening_ = false;
    open_ = false;
  }
  bool resourceRecoveryRequired() const override { return resourceUnavailable_; }
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
  void logLinkHeap(const char* stage) override {
    const auto stats = flova::tlsHeapStats();
    if (stats.dramFree < minHeap_) minHeap_ = stats.dramFree;
    if (stats.dramMaxBlock < minBlock_) minBlock_ = stats.dramMaxBlock;
    flova::logTlsHeap(stage, stats);
    FLOVA_SERIAL_PRINTF_DEBUG("[flova] Link sampled_min_heap=%lu sampled_min_block=%lu\n",
                              static_cast<unsigned long>(minHeap_),
                              static_cast<unsigned long>(minBlock_));
  }
#endif
  const char* linkError() const override { return linkError_; }
  bool linkWriteBusy() const override {
    return writeOffset_ < writeLength_;
  }

  bool submitLinkWrite(const uint8_t* data, size_t length) override {
    if (linkWriteBusy() || !data || !length || length > sizeof(writeData_) ||
        (!client_ || !client_->connected())) return false;
    memcpy(writeData_, data, length);
    writeLength_ = length;
    writeOffset_ = 0;
    return true;
  }

  bool serviceLinkWrite() override {
    if (!linkWriteBusy()) return true;
    if (!client_) return false;
    // Stock BearSSL::write() already flushes each TLS fragment. A second TCP
    // flush here only adds another peer-ACK wait; application delivery is
    // tracked by Link ACKs, not by waiting synchronously for TCP ACKs.
    const size_t written = client_->write(writeData_ + writeOffset_,
                                         writeLength_ - writeOffset_);
    if (!written) return false;
    writeOffset_ += written;
    return true;
  }

#if FLOVA_ENABLE_OTA
  uint32_t otaMaxImageBytes() const override { return ESP.getFreeSketchSpace(); }
  FlovaOtaStrategy otaStrategy() const override { return FlovaOtaStrategy::Ab; }
  const char* otaBootLayoutVersion() const override {
#if defined(FLOVA_OTA_BOOT_LAYOUT_VERSION)
    return FLOVA_OTA_BOOT_LAYOUT_VERSION;
#else
    return "esp8266-staged-copy";
#endif
  }
  bool otaRollbackCapable() const override { return false; }

  flova::OtaInstallResult installOta(const FlovaLinkOtaOffer& offer) override {
    const uint32_t startedAt = millis();
    if (!linkClosed() || !trustAnchors_) return flova::OtaInstallResult::ResourceUnavailable;
    if (strncmp(offer.url, "https://", 8) != 0 || !offer.sizeBytes ||
        offer.sizeBytes > otaMaxImageBytes())
      return flova::OtaInstallResult::DownloadFailed;
    flova::TlsHeapStats heap;
    const flova::TlsResourceStatus resources = flova::tlsResourceStatus(flova::TlsUse::Ota, &heap);
    flova::logTlsHeap("before OTA", heap);
    if (resources != flova::TlsResourceStatus::Ready)
      return flova::OtaInstallResult::ResourceUnavailable;

    if (!createClient()) return flova::OtaInstallResult::ResourceUnavailable;
    // The HTTP borrower must be destroyed before releasing the TLS owner.
    ClientRelease release{*this};
    HTTPClient http;
    BearSSL::WiFiClientSecure& client = *client_;
    flova::configureOtaTls(client, time(nullptr));
    client.setTrustAnchors(trustAnchors_);
    if (!http.begin(client, offer.url))
      return flova::OtaInstallResult::DownloadFailed;
    http.setTimeout(flova::kHttpsTimeoutMs);
    int status = 0;
    // OTA uses the same stock DRAM allocator as Device Link.
    status = http.GET();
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
    flova::Esp8266OtaWriter<UpdaterClass> writer(Update, offer.sizeBytes);

    br_sha256_context hash;
    br_sha256_init(&hash);
    uint32_t written = 0;
    uint32_t lastProgressAt = millis();
    while ((http.connected() || stream->available() > 0) && written < offer.sizeBytes) {
      if (flovaOtaTimedOut(millis(), startedAt, lastProgressAt, flova::kHttpsTimeoutMs)) {
        writer.abort();
        http.end();
        return flova::OtaInstallResult::DownloadFailed;
      }
      const int avail = stream->available();
      if (avail <= 0) {
        delay(1);
        continue;
      }
      const size_t available = static_cast<size_t>(avail);
      const size_t remaining = offer.sizeBytes - written;
      const size_t count = stream->readBytes(writeData_, min(remaining, min(available, sizeof(writeData_))));
      if (!count) {
        writer.abort();
        http.end();
        return flova::OtaInstallResult::DownloadFailed;
      }
      if (!writer.write(writeData_, count)) {
        writer.abort();
        http.end();
        return flova::OtaInstallResult::FlashFailed;
      }
      br_sha256_update(&hash, writeData_, count);
      written += count;
      lastProgressAt = millis();
    }
    http.end();
    if (written != offer.sizeBytes) {
      writer.finish(false);
      return flova::OtaInstallResult::DownloadFailed;
    }
    uint8_t digest[32] = {};
    br_sha256_out(&hash, digest);
    if (!flova::sha256HexMatches(digest, sizeof(digest), offer.sha256)) {
      writer.finish(false);
      return flova::OtaInstallResult::HashMismatch;
    }
    return writer.finish(true) ? flova::OtaInstallResult::Installed
                            : flova::OtaInstallResult::FlashFailed;
  }

#endif
 private:
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
  uint32_t minHeap_ = UINT32_MAX;
  uint32_t minBlock_ = UINT32_MAX;
#endif
  bool createClient() {
    if (client_) return true;
    client_ = new (std::nothrow) BearSSL::WiFiClientSecure;
    return client_ != nullptr;
  }
  void releaseClient() {
    if (client_) { client_->stop(0); delete client_; client_ = nullptr; }
  }
  struct ClientRelease {
    FlovaEsp8266Platform& owner;
    ~ClientRelease() { owner.releaseClient(); }
  };
  void clearWrite() {
    writeLength_ = 0;
    writeOffset_ = 0;
  }

  BearSSL::WiFiClientSecure* client_ = nullptr;
  BearSSL::X509List* trustAnchors_ = nullptr;
  bool open_ = false;
  bool opening_ = false;
  char linkHost_[128] = {};
  uint16_t linkPort_ = 0;
  uint8_t writeData_[512] = {};
  size_t writeLength_ = 0;
  size_t writeOffset_ = 0;
  bool resourceUnavailable_ = false;
  const char* linkError_ = "link_open_failed";
};
