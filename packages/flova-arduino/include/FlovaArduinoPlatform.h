#pragma once

#include <stddef.h>
#include <stdint.h>

#include <FlovaFeatures.h>

#include <FlovaClientLink.h>

enum class FlovaLinkOpenStatus : uint8_t {
  InProgress,
  Connected,
  Failed
};

// Board policy for the bounded Arduino Device Link core. The core owns the
// protocol queues and TCP stream parser; a board owns the concrete client,
// TLS/resource setup, non-blocking write behavior, and OTA implementation.
class FlovaArduinoPlatform {
 public:
  virtual ~FlovaArduinoPlatform() {}
  virtual bool connected() = 0;
  virtual int available() = 0;
  virtual int read() = 0;
  virtual int read(uint8_t* dst, size_t maxLen) {
    size_t count = 0;
    while (count < maxLen) {
      const int byte = read();
      if (byte < 0) break;
      dst[count++] = static_cast<uint8_t>(byte);
    }
    return static_cast<int>(count);
  }
  virtual bool linkClosed() const = 0;
  virtual bool beginLink() { return true; }
  virtual bool startLink(const char* host, uint16_t port) = 0;
  virtual FlovaLinkOpenStatus pollLink() = 0;
  virtual void closeLink() = 0;
#if FLOVA_LOGGING_ENABLED && FLOVA_LOG_LEVEL >= FLOVA_LOG_LEVEL_DEBUG
  virtual void logLinkHeap(const char*) {}
#endif
  virtual const char* linkError() const { return "link_open_failed"; }
  virtual bool resourceRecoveryRequired() const { return false; }
  virtual bool linkWriteBusy() const { return false; }
  // The encoder keeps this frame alive and unchanged until linkWriteBusy()
  // clears or closeLink() returns. Cooperative transports may borrow it.
  virtual bool submitLinkWrite(const uint8_t* data, size_t length) = 0;
  virtual bool serviceLinkWrite() { return true; }
  virtual uint32_t otaMaxImageBytes() const { return 0; }
  virtual FlovaOtaStrategy otaStrategy() const {
    return FlovaOtaStrategy::None;
  }
  virtual const char* otaBootLayoutVersion() const { return "legacy"; }
  virtual bool otaRollbackCapable() const { return false; }
  virtual FlovaOtaBootState otaBootState() const {
    return FlovaOtaBootState::Stable;
  }
  virtual bool confirmOtaBoot() { return false; }
  virtual bool rollbackOtaBoot() { return false; }
  virtual flova::OtaInstallResult installOta(
      const FlovaLinkOtaOffer&) { return flova::OtaInstallResult::ResourceUnavailable; }
  virtual bool beginOtaInstall(const FlovaLinkOtaOffer&) { return false; }
  virtual bool otaInstallInProgress() const { return false; }
  virtual bool takeOtaInstallResult(flova::OtaInstallResult&) { return false; }
};
