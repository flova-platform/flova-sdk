#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include <FlovaProvisioningHandoff.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>

#include <mbedtls/ecdh.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#include <bootloader_random.h>

class FlovaEsp32BleIdentity {
 public:
  char setup[33] = {};
  char control[33] = {};
  char tag[13] = {};

  // Runtime-only builds must never generate a pairing identity or open enrollment.
  bool resume(bool controlEnabled) {
    if (!store_.begin("flova-ble", false)) return false;
    if (!controlEnabled || !store_.isKey("root")) return true;
    return store_.getBytes("root", root_, sizeof(root_)) == sizeof(root_) &&
           derive("control", control, 16);
  }

  bool begin(int ledPin, bool (*allowEnrollment)()) {
    if (!store_.begin("flova-ble", false)) return false;
    if (store_.isKey("root")) {
      return store_.getBytes("root", root_, sizeof(root_)) == sizeof(root_) &&
             derive("setup", setup, 16) && derive("control", control, 16) &&
             derive("discovery", tag, 6);
    }
    if (ledPin >= 0 && !GPIO_IS_VALID_OUTPUT_GPIO(ledPin)) return false;
    allowEnrollment_ = allowEnrollment;
    pin_ = ledPin;
    if (pin_ >= 0) pinMode(pin_, OUTPUT);
    // Called before the provisioning adapter starts Wi-Fi or Bluetooth.
    uint8_t randomTag[6];
    bootloader_random_enable();
    esp_fill_random(randomTag, sizeof(randomTag));
    const bool identityReady = ensurePrivateKey();
    bootloader_random_disable();
    if (!identityReady) return false;
    portENTER_CRITICAL(&lock_);
    pairing_ = true;
    portEXIT_CRITICAL(&lock_);
    hex(randomTag, sizeof(randomTag), tag);
    tag[0] = 'N';  // New board; enrolled tags are entirely hexadecimal.
    return true;
  }

  bool invalidateOfflineAccess() {
    // A legacy root must survive until its existing transfer protocol completes.
    if (!store_.isKey("private")) return true;
    if (store_.isKey("root") && !store_.remove("root")) return false;
    portENTER_CRITICAL(&lock_);
    mbedtls_platform_zeroize(root_, sizeof(root_));
    mbedtls_platform_zeroize(control, sizeof(control));
    portEXIT_CRITICAL(&lock_);
    return true;
  }

  bool automatic() { return pairing() || store_.isKey("private"); }
  bool pairing() const {
    portENTER_CRITICAL(&lock_);
    const bool value = pairing_;
    portEXIT_CRITICAL(&lock_);
    return value;
  }
  bool allowPortalClaim() const {
    return pairing() && (!allowEnrollment_ || allowEnrollment_());
  }

  void poll() {
    if (!pairing() || pin_ < 0) return;
    const uint32_t now = millis();
    portENTER_CRITICAL(&lock_);
    bool failed = failed_;
    const bool connecting = connecting_;
    const uint32_t failedAt = failedAt_;
    const uint32_t elapsed = static_cast<uint32_t>(now - failedAt);
    if (failed && elapsed >= 900) {
      failed_ = false;
      failed = false;
    }
    portEXIT_CRITICAL(&lock_);
    const bool on = failed ? elapsed % 300 < 150
                           : (now / (connecting ? 125 : 750)) % 2;
    digitalWrite(pin_, on ? HIGH : LOW);
  }

  void wifiAttempt(bool failed) {
    const uint32_t now = millis();
    portENTER_CRITICAL(&lock_);
    failedAt_ = now;
    failed_ = failed;
    connecting_ = !failed;
    portEXIT_CRITICAL(&lock_);
  }

  // E2 || uncompressed P-256 public key || session token, over Security 1.
  bool enroll(uint32_t session, const uint8_t* input, size_t size, char* response, size_t capacity) {
    if (!pairing() || size != 110 || input[2] != 4) return false;
    if (allowEnrollment_ && !allowEnrollment_()) return false;
    char token[44] = {};
    memcpy(token, input + 67, 43);
    if (strlen(token) != 43) return false;
    char hw[19];
    snprintf(hw, sizeof(hw), "esp32-%012llx",
             static_cast<unsigned long long>(ESP.getEfuseMac() & 0xffffffffffffULL));
    portENTER_CRITICAL(&lock_);
    session_ = session;
    pending_ = false;
    memcpy(token_, token, sizeof(token_));
    portEXIT_CRITICAL(&lock_);
    if (!exchange(input + 2)) return false;
    char purpose[80], proof[65];
    snprintf(purpose, sizeof(purpose), "bind:%s:%s", hw, token);
    if (!derive(purpose, proof, 32)) return false;
    const int written = snprintf(response, capacity,
        R"({"hardware_id":"%s","public_key":"%s","proof":"%s"})", hw, public_, proof);
    const bool ok = written > 0 && size_t(written) < capacity;
    portENTER_CRITICAL(&lock_);
    pending_ = ok;
    portEXIT_CRITICAL(&lock_);
    return ok;
  }

  bool acceptsHandoff(uint32_t session, const char* token) const {
    if (!token) return false;
    portENTER_CRITICAL(&lock_);
    const bool ok = !pairing_ || (session == session_ && pending_ && !strcmp(token_, token));
    portEXIT_CRITICAL(&lock_);
    return ok;
  }

  bool accepts(const char* token) const {
    if (!token) return false;
    portENTER_CRITICAL(&lock_);
    const bool ok = !pairing_ || (pending_ && !strcmp(token_, token));
    portEXIT_CRITICAL(&lock_);
    return ok;
  }

  bool linkSecret(const char* token, char (&output)[flova::kSecretTextBytes]) {
    if (!token || strlen(token) != 43 || !accepts(token)) return false;
    if (pairing()) {
      uint8_t rootCopy[32] = {};
      char nextControl[sizeof(control)] = {};
      char nextSetup[sizeof(setup)] = {};
      char nextTag[sizeof(tag)] = {};
      portENTER_CRITICAL(&lock_);
      memcpy(rootCopy, root_, sizeof(rootCopy));
      portEXIT_CRITICAL(&lock_);
      const bool stored = derive("control", nextControl, 16) &&
                          derive("setup", nextSetup, 16) &&
                          derive("discovery", nextTag, 6) &&
                          store_.putBytes("root", rootCopy, sizeof(rootCopy)) == sizeof(rootCopy);
      mbedtls_platform_zeroize(rootCopy, sizeof(rootCopy));
      if (!stored) {
        mbedtls_platform_zeroize(nextControl, sizeof(nextControl));
        mbedtls_platform_zeroize(nextSetup, sizeof(nextSetup));
        mbedtls_platform_zeroize(nextTag, sizeof(nextTag));
        return false;
      }
      if (pin_ >= 0) digitalWrite(pin_, LOW);
      portENTER_CRITICAL(&lock_);
      memcpy(control, nextControl, sizeof(control));
      memcpy(setup, nextSetup, sizeof(setup));
      memcpy(tag, nextTag, sizeof(tag));
      pairing_ = false;
      portEXIT_CRITICAL(&lock_);
      mbedtls_platform_zeroize(nextControl, sizeof(nextControl));
      mbedtls_platform_zeroize(nextSetup, sizeof(nextSetup));
      mbedtls_platform_zeroize(nextTag, sizeof(nextTag));
    }
    char purpose[49];
    snprintf(purpose, sizeof(purpose), "link:%s", token);
    uint8_t bytes[32] = {};
    const bool ok = expand(purpose, bytes) && flova::encodeSecret(output, bytes);
    mbedtls_platform_zeroize(bytes, sizeof(bytes));
    return ok;
  }

 private:
  Preferences store_;
  mutable portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
  bool pairing_ = false;
  bool (*allowEnrollment_)() = nullptr;
  uint32_t session_ = 0;
  bool connecting_ = false, failed_ = false;
  uint32_t failedAt_ = 0;
  int pin_ = -1;
  bool pending_ = false;
  char token_[44] = {};
  char public_[131] = {};
  uint8_t root_[32] = {};

  static void hex(const uint8_t* bytes, size_t n, char* out) {
    for (size_t i=0; i<n; ++i) snprintf(out + 2*i, 3, "%02x", bytes[i]);
  }

  static int randomBytes(void*, unsigned char* out, size_t n) {
    esp_fill_random(out, n);
    return 0;
  }

  bool ensurePrivateKey() {
    if (store_.isKey("private")) return store_.getBytesLength("private") == 32;
    mbedtls_ecp_group group;
    mbedtls_mpi key;
    mbedtls_ecp_group_init(&group);
    mbedtls_mpi_init(&key);
    uint8_t scalar[32] = {};
    const bool ok = !mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) &&
        !mbedtls_ecp_gen_privkey(&group, &key, randomBytes, nullptr) &&
        !mbedtls_mpi_write_binary(&key, scalar, sizeof(scalar)) &&
        store_.putBytes("private", scalar, sizeof(scalar)) == sizeof(scalar);
    mbedtls_platform_zeroize(scalar, sizeof(scalar));
    mbedtls_mpi_free(&key);
    mbedtls_ecp_group_free(&group);
    return ok;
  }

  // The persistent private scalar never leaves NVS. Radio entropy is active here.
  bool exchange(const uint8_t* peer) {
    mbedtls_ecp_group group;
    mbedtls_ecp_point remote, local;
    mbedtls_mpi key, secret;
    mbedtls_ecp_group_init(&group);
    mbedtls_ecp_point_init(&remote);
    mbedtls_ecp_point_init(&local);
    mbedtls_mpi_init(&key);
    mbedtls_mpi_init(&secret);
    uint8_t scalar[32] = {}, encoded[65], nextRoot[32] = {};
    size_t n = 0;
    bool ok = false;
    do {
      if (mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) ||
          mbedtls_ecp_point_read_binary(&group, &remote, peer, 65) ||
          mbedtls_ecp_check_pubkey(&group, &remote)) break;
      if (store_.getBytes("private", scalar, 32) != 32 ||
          mbedtls_mpi_read_binary(&key, scalar, 32) ||
          mbedtls_ecp_check_privkey(&group, &key) ||
          mbedtls_ecp_mul(&group, &local, &key, &group.G, randomBytes, nullptr)) break;
      if (mbedtls_ecp_point_write_binary(&group, &local, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                         &n, encoded, sizeof(encoded)) || n != 65 ||
          mbedtls_ecdh_compute_shared(&group, &secret, &remote, &key, randomBytes, nullptr) ||
          mbedtls_mpi_write_binary(&secret, scalar, 32) ||
#if MBEDTLS_VERSION_MAJOR >= 3
          mbedtls_sha256(scalar, 32, nextRoot, 0)
#else
          mbedtls_sha256_ret(scalar, 32, nextRoot, 0)
#endif
          ) break;
      portENTER_CRITICAL(&lock_);
      memcpy(root_, nextRoot, sizeof(root_));
      portEXIT_CRITICAL(&lock_);
      hex(encoded, n, public_);
      ok = true;
    } while (false);
    mbedtls_platform_zeroize(nextRoot, sizeof(nextRoot));
    mbedtls_platform_zeroize(scalar, sizeof(scalar));
    mbedtls_mpi_free(&key);
    mbedtls_mpi_free(&secret);
    mbedtls_ecp_point_free(&local);
    mbedtls_ecp_point_free(&remote);
    mbedtls_ecp_group_free(&group);
    return ok;
  }

  bool expand(const char* purpose, uint8_t (&bytes)[32]) {
    const char salt[] = "flova-ble-v1";
    // RFC 5869 extract and single-block expand (ESP32 Arduino omits mbedtls_hkdf).
    const auto* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    uint8_t prk[32] = {};
    uint8_t rootCopy[32] = {};
    portENTER_CRITICAL(&lock_);
    memcpy(rootCopy, root_, sizeof(rootCopy));
    portEXIT_CRITICAL(&lock_);
    uint8_t info[81] = {};
    const size_t length = strlen(purpose);
    if (!md || length >= sizeof(info)) {
      mbedtls_platform_zeroize(rootCopy, sizeof(rootCopy));
      return false;
    }
    memcpy(info, purpose, length);
    info[length] = 1;
    const bool ok = !mbedtls_md_hmac(md, reinterpret_cast<const uint8_t*>(salt),
        sizeof(salt)-1, rootCopy, sizeof(rootCopy), prk) &&
        !mbedtls_md_hmac(md, prk, sizeof(prk), info, length+1, bytes);
    mbedtls_platform_zeroize(rootCopy, sizeof(rootCopy));
    mbedtls_platform_zeroize(prk, sizeof(prk));
    return ok;
  }

  bool derive(const char* purpose, char* out, size_t n) {
    uint8_t bytes[32] = {};
    if (n > sizeof(bytes) || !expand(purpose, bytes)) return false;
    hex(bytes, n, out);
    mbedtls_platform_zeroize(bytes, sizeof(bytes));
    return true;
  }

};
