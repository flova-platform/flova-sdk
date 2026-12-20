#pragma once

#include <Arduino.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include <FlovaRuntimeServices.h>

// Supplies UTC for TLS without installing a global SNTP configuration or
// changing the application's timezone. Network ownership remains external.
template <typename Udp>
class ArduinoFlovaUtcBootstrap final : public FlovaTlsClockBootstrap {
 public:
  void loop(bool networkConnected) override {
    if (ready()) {
      stop();
      return;
    }
    if (!networkConnected) {
      stop();
      requested_ = false;
      lastRequestAt_ = 0;
      return;
    }
    if (!started_ && !udp_.begin(0)) return;
    started_ = true;

    const int packetSize = udp_.parsePacket();
    if (packetSize >= static_cast<int>(sizeof(packet_))) {
      const uint16_t sourcePort = udp_.remotePort();
      const int count = udp_.read(packet_, sizeof(packet_));
      if (packetSize > static_cast<int>(sizeof(packet_))) {
        while (udp_.available()) udp_.read();
      }
      if (count == static_cast<int>(sizeof(packet_)) && sourcePort == 123)
        applyResponse();
    } else if (packetSize > 0) {
      while (udp_.available()) udp_.read();
    }
    if (ready()) {
      stop();
      return;
    }

    const uint32_t now = millis();
    if (requested_ && static_cast<uint32_t>(now - lastRequestAt_) < 5000UL) return;
    memset(packet_, 0, sizeof(packet_));
    packet_[0] = 0x1b;
    const uint32_t mix = micros() ^ (now * 2654435761UL) ^ (++requestSequence_);
    const uint32_t mix2 = (now ^ (requestSequence_ * 16777619UL));
    nonce_[0] = static_cast<uint8_t>(mix >> 24);
    nonce_[1] = static_cast<uint8_t>(mix >> 16);
    nonce_[2] = static_cast<uint8_t>(mix >> 8);
    nonce_[3] = static_cast<uint8_t>(mix);
    nonce_[4] = static_cast<uint8_t>(mix2 >> 24);
    nonce_[5] = static_cast<uint8_t>(mix2 >> 16);
    nonce_[6] = static_cast<uint8_t>(mix2 >> 8);
    nonce_[7] = static_cast<uint8_t>(mix2);
    memcpy(packet_ + 40, nonce_, sizeof(nonce_));
    if (udp_.beginPacket("pool.ntp.org", 123) == 1) {
      udp_.write(packet_, sizeof(packet_));
      udp_.endPacket();
    }
    requested_ = true;
    lastRequestAt_ = now;
  }

  bool ready() const override { return time(nullptr) >= 1700000000; }

 private:
  void applyResponse() {
    static const uint32_t kNtpEpochOffset = 2208988800UL;
    if (!requested_ || memcmp(packet_ + 24, nonce_, sizeof(nonce_)) != 0) return;
    const uint8_t leapIndicator = packet_[0] >> 6;
    const uint8_t mode = packet_[0] & 0x07;
    const uint8_t stratum = packet_[1];
    if (leapIndicator == 3 || mode != 4 || stratum == 0 || stratum > 15)
      return;
    const uint32_t ntpSeconds =
        (static_cast<uint32_t>(packet_[40]) << 24) |
        (static_cast<uint32_t>(packet_[41]) << 16) |
        (static_cast<uint32_t>(packet_[42]) << 8) |
        static_cast<uint32_t>(packet_[43]);
    if (ntpSeconds <= kNtpEpochOffset + 1700000000UL) return;
    timeval value = {};
    value.tv_sec = static_cast<time_t>(ntpSeconds - kNtpEpochOffset);
    settimeofday(&value, nullptr);
  }

  void stop() {
    if (started_) udp_.stop();
    started_ = false;
  }

  Udp udp_;
  uint8_t packet_[48] = {};
  uint8_t nonce_[8] = {};
  uint32_t requestSequence_ = 0;
  uint32_t lastRequestAt_ = 0;
  bool requested_ = false;
  bool started_ = false;
};
