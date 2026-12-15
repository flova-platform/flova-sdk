#define FLOVA_ENABLE_SOFTAP 1
#include <Arduino.h>
#define FLOVA_SOFTAP_NAME "Touch Light"  // Optional, up to 13 UTF-8 bytes.
#include <FlovaSDK.h>

const uint8_t TOUCH_PIN = 4;
const uint8_t LED_PIN = 2;
const uint32_t DEBOUNCE_MS = 60;


FlovaEsp32 device;
auto led = FLOVA_DATASTREAM(device, bool, "LED");
auto touch = FLOVA_DATASTREAM(device, bool, "TOUCH_SENSOR");

bool touchState = false;
bool lastRawTouch = false;
uint32_t rawTouchChangedAt = 0;

void writeLed(bool enabled) { digitalWrite(LED_PIN, enabled ? HIGH : LOW); }

void pollTouch() {
  const uint32_t now = millis();
  const bool rawTouch = digitalRead(TOUCH_PIN) == HIGH;

  if (rawTouch != lastRawTouch) {
    lastRawTouch = rawTouch;
    rawTouchChangedAt = now;
  }

  if (rawTouch == touchState || now - rawTouchChangedAt < DEBOUNCE_MS)
    return;

  touchState = rawTouch;
  FLOVA_REPORT(touch, touchState, flova::Origin::PhysicalInput);
  if (touchState) FLOVA_WRITE(led, !FLOVA_HAS_VALUE(led) || !FLOVA_READ(led));
}

void setup() {
  Serial.begin(115200);
  pinMode(TOUCH_PIN, INPUT);
  pinMode(LED_PIN, OUTPUT);
  FLOVA_ON_WRITE(led, writeLed);
  led.persist(flova::PersistencePolicy::Persistent);
  led.offline(flova::OfflinePolicy::KeepLatest);
  touch.offline(flova::OfflinePolicy::KeepLatest);
  if (!device.begin()) Serial.println("[flova] startup failed");
}

void loop() {
  device.run();
  pollTouch();
  yield();
}
