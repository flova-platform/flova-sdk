#pragma once


namespace flova {

class Device;

class Hardware {
 public:
  virtual ~Hardware() {}
  virtual void attach(Device& device) = 0;
  virtual void detach(Device&) {}
  virtual void setFactoryResetHandler(void (*)(void*), void*) {}
  virtual void failSafe() {}
  virtual void run() = 0;
  virtual void serviceActuators(bool) {}
  virtual void setConnected(bool connected) = 0;
};

}  // namespace flova
