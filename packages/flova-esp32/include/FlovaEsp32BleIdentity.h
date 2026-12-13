#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include <FlovaProvisioningHandoff.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>

// Provision only over a physically attached serial port. Never print keys.
class FlovaEsp32BleIdentity {
 public:
  char setup[33] = {};
  char control[33] = {};
  char tag[13] = {};

  bool begin() {
    Serial.begin(115200);
    if (!store_.begin("flova-ble", false)) return false;
    ready_ = store_.getBytesLength("root") == sizeof(root_) &&
             store_.getBytes("root", root_, sizeof(root_)) == sizeof(root_) &&
             derive("setup", setup, 16) && derive("control", control, 16) &&
             derive("discovery", tag, 6);
    return ready_;
  }

  // Prove possession of the installed root for this specific provisioning token.
  bool linkSecret(const char* token, char (&output)[flova::kSecretTextBytes]) {
    if (!ready_ || strlen(token) != 43) return false;
    char purpose[49];
    snprintf(purpose, sizeof(purpose), "link:%s", token);
    uint8_t bytes[32] = {};
    const bool ok = expand(purpose, bytes) && flova::encodeSecret(output, bytes);
    mbedtls_platform_zeroize(bytes, sizeof(bytes));
    return ok;
  }

  void poll() {
    for (int i = 0; i < 96 && Serial.available(); ++i) {
      int c = Serial.read();
      if (c == '\r') continue;
      if (c == '\n') {
        if (length_ < sizeof(line_)) {
          line_[length_] = 0;
          command();
        }
        mbedtls_platform_zeroize(line_, sizeof(line_));
        length_ = 0;
      } else if (length_ < sizeof(line_)) {
        line_[length_++] = static_cast<char>(c);
      }
    }
  }

 private:
  Preferences store_;
  uint8_t root_[32] = {};
  bool ready_ = false;
  char line_[96] = {};
  size_t length_ = 0;

  bool expand(const char* purpose, uint8_t (&bytes)[32]) {
    const char salt[] = "flova-ble-v1";
    // RFC 5869 extract and single-block expand (ESP32 Arduino omits mbedtls_hkdf).
    const auto* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    uint8_t prk[32] = {};
    uint8_t info[49] = {};
    const size_t length = strlen(purpose);
    if (!md || length >= sizeof(info)) return false;
    memcpy(info, purpose, length);
    info[length] = 1;
    const bool ok = !mbedtls_md_hmac(md, reinterpret_cast<const uint8_t*>(salt),
        sizeof(salt)-1, root_, sizeof(root_), prk) &&
        !mbedtls_md_hmac(md, prk, sizeof(prk), info, length+1, bytes);
    mbedtls_platform_zeroize(prk, sizeof(prk));
    return ok;
  }

  bool derive(const char* purpose, char* out, size_t n) {
    uint8_t bytes[32] = {};
    if (n > sizeof(bytes) || !expand(purpose, bytes)) return false;
    for (size_t i = 0; i < n; ++i) snprintf(out + 2*i, 3, "%02x", bytes[i]);
    mbedtls_platform_zeroize(bytes, sizeof(bytes));
    return true;
  }

  void command() {
    if (!strcmp(line_, "FLV1 INFO")) {
      Serial.printf("FLV1 INFO esp32-%012llx %s\n", ESP.getEfuseMac(), ready_ ? tag : "-");
    } else if (ready_ && length_ == 43 && !strncmp(line_, "FLV1 CHECK ", 11)) {
      char proof[65] = {};
      if (derive(line_ + 5, proof, 32)) Serial.printf("FLV1 PROOF %s\n", proof);
    } else if (!ready_ && length_ == 73 && !strncmp(line_, "FLV1 PUT ", 9)) {
      if (strspn(line_ + 9, "0123456789abcdef") != 64) return;
      for (size_t i = 0; i < sizeof(root_); ++i) {
        char pair[] = {line_[9+2*i], line_[10+2*i], 0};
        root_[i] = static_cast<uint8_t>(strtoul(pair, nullptr, 16));
      }
      if (!store_.isKey("root") && store_.putBytes("root", root_, sizeof(root_)) == sizeof(root_)) {
        Serial.println("FLV1 SAVED");
        Serial.flush();
        ESP.restart();
      }
    }
  }
};
