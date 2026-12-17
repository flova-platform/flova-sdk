#pragma once

#include <FlovaHardware.h>

// Custom applications own their pins.
class ArduinoFlovaManualHardware final : public flova::Hardware {
 public:
  void attach(flova::Device&) override {}

  void run() override {}
  void setConnected(bool) override {}
};
