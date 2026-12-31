#pragma once

#include <FlovaConfiguration.h>
#include <FlovaDevicePorts.h>
#include <FlovaLinkMessages.h>

namespace flova {
namespace detail {

// ota_pending keeps its original on-flash layout for older firmware. Before
// replacing it, save the running image so a power cut or rollback cannot
// substitute the candidate's IDs for the IDs of the image that actually boots.
class OtaInstallation {
 public:
  explicit OtaInstallation(Storage& storage) : storage_(storage) {}

  void boot(const char* version) {
    failedInstall_ = {};
    if (read("ota_pending", running_)) {
      if (!strcmp(running_.version, version)) return;
      failedInstall_ = running_.installId;
    }
    if (!read("ota_previous", running_) || strcmp(running_.version, version))
      running_ = {};
  }

  bool activationFailed() const { return failedInstall_.present; }
  const FlovaLinkId& failedInstall() const { return failedInstall_; }

  void describe(FlovaLinkHeartbeat& heartbeat) const {
    heartbeat.runningReleaseId = running_.releaseId;
    heartbeat.lastInstallId = running_.installId;
  }

  // Null indicates a verified stage. Never overwrite the primary if the
  // fallback could not be saved and read back.
  const char* stage(const FlovaLinkOtaOffer& offer, const char* runningVersion) {
    if (activationFailed()) return "ota_activation_failed";
    FlovaOtaPendingRecord candidate = {};
    candidate.magic = kMagic;
    candidate.installId = offer.installId;
    candidate.releaseId = offer.releaseId;
    if (!candidate.installId.present || !candidate.releaseId.present ||
        !copyBounded(offer.version, candidate.version, true))
      return "ota_offer_invalid";
    // Boot can only identify an image by version. A power cut before flashing
    // must never make the running image look like a newly installed release.
    if (!strcmp(candidate.version, runningVersion)) return "ota_offer_invalid";
    if (running_.installId.present) {
      if (const char* error = writeVerified("ota_previous", running_)) return error;
    }
    if (const char* error = writeVerified("ota_pending", candidate)) {
      // A backend can report failure after replacing the file.
      return restore() ? error : "ota_restore_failed";
    }
    return nullptr;
  }

  bool restore() {
    // The failed install has already been reported. A flash error must not
    // cause a fresh failure report and another write on every loop turn.
    failedInstall_ = {};
    if (running_.installId.present) {
      if (writeVerified("ota_pending", running_)) return false;
    } else if (!storage_.remove("ota_pending")) {
      return false;
    }
    return true;
  }

  bool clear() {
    if (!storage_.remove("ota_previous") || !storage_.remove("ota_pending")) return false;
    failedInstall_ = {};
    running_ = {};
    return true;
  }

 private:
  static const uint32_t kMagic = 0x4f544131UL;

  bool read(const char* key, FlovaOtaPendingRecord& record) {
    return storage_.read(key, &record, sizeof(record)) && record.magic == kMagic &&
           record.installId.present && record.releaseId.present &&
           record.version[0] && memchr(record.version, 0, sizeof(record.version));
  }

  const char* writeVerified(const char* key, const FlovaOtaPendingRecord& record) {
    if (!storage_.write(key, &record, sizeof(record))) return "storage_failed";
    FlovaOtaPendingRecord verified = {};
    if (!storage_.read(key, &verified, sizeof(verified)) ||
        memcmp(&verified, &record, sizeof(record))) return "storage_verify_failed";
    return nullptr;
  }

  Storage& storage_;
  FlovaOtaPendingRecord running_ = {};
  FlovaLinkId failedInstall_ = {};
};

}  // namespace detail
}  // namespace flova
