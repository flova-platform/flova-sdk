#include <Arduino.h>
#include <FlovaEsp32LocalControl.h>

// SoftAP provisioning and Wi-Fi runtime, with a separate opt-in BLE fallback.
FlovaEsp32 board;
auto led = FLOVA_DATASTREAM(board, bool, "LED");
constexpr DatastreamId localStreams[] = {FLOVA_LED_RUNTIME_ID};
FlovaEsp32LocalControl nearby(FLOVA_LOCAL_CONTROL_CODE, localStreams);
bool started = false;

void setLed(bool on) { digitalWrite(2, on ? HIGH : LOW); }

void setup() {
  pinMode(2, OUTPUT);
  setLed(false);
  FLOVA_ON_WRITE(led, setLed);
  led.offline(flova::OfflinePolicy::KeepLatest);
  started = board.begin();
}

void loop() {
  if (!started) {
    delay(100);
    return;
  }
  board.run();
  if (board.runtimeReady() && !FLOVA_HAS_VALUE(led))
    FLOVA_REPORT(led, digitalRead(2) == HIGH);
  nearby.run(board);
  yield();
}
