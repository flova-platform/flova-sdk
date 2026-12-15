#define FLOVA_ENABLE_BLE_PROVISIONING 1
#define FLOVA_ENABLE_BLE_CONTROL 1
#include <Arduino.h>
#define FLOVA_BLE_NAME "LED Light"  // Optional, up to 22 UTF-8 bytes.
#include <FlovaEsp32Ble.h>

constexpr uint8_t kLedPin = 2;
FlovaEsp32Ble device;
auto led = FLOVA_DATASTREAM(device, bool, "LED");

void setLed(bool on) { digitalWrite(kLedPin, on ? HIGH : LOW); }

void setup() {
  pinMode(kLedPin, OUTPUT);
  setLed(false);
  FLOVA_ON_WRITE(led, setLed);
  device.begin(kLedPin);
}

void loop() {
  device.run();
  if (device.runtimeReady() && !FLOVA_HAS_VALUE(led))
    FLOVA_REPORT(led, digitalRead(kLedPin) == HIGH);
  yield();
}
