#pragma once

#include "FlovaConfigurationRuntime.h"

namespace flova {

class Device;

class Hardware {
 public:
  virtual ~Hardware() {}
  virtual void attach(Device& device) = 0;
  virtual void detach(Device&) {}
  virtual void setFactoryResetHandler(void (*)(void*), void*) {}
  virtual bool resolve(config::Unit&) { return true; }
  virtual bool validate(const config::Unit&) { return true; }
  virtual bool apply(const config::Unit& unit) = 0;
  virtual void resetConfiguration() {}
  virtual void failSafe() {}
  virtual void run() = 0;
  virtual void serviceActuators(bool) {}
  virtual void setConnected(bool connected) = 0;
  virtual const char* configurationError() const { return ""; }
};

}  // namespace flova
