#pragma once

#include <FlovaHardware.h>

// Custom applications own their pins. This policy keeps cloud configuration
// from silently claiming hardware that the application controls explicitly.
class ArduinoFlovaManualHardware final : public flova::Hardware {
 public:
  void attach(flova::Device&) override {}

  // Legacy mapping records are never applied to firmware-owned pins.
  bool validate(const flova::config::Unit& unit) override {
    if (unit.kind != flova::config::UnitKind::Safety) return true;
    const uint8_t policy = static_cast<uint8_t>(unit.data.safety.policy);
    return policy <= 4 || (FLOVA_OFFLINE_GUARDRAIL_CAPACITY && policy >= 7);
  }

  bool apply(const flova::config::Unit&) override { return true; }

  void resetConfiguration() override {}
  void run() override {}
  void setConnected(bool) override {}
};
