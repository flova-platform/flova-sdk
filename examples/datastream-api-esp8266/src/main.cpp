#define FLOVA_ENABLE_SOFTAP 1
#include <Arduino.h>
#include <FlovaSDK.h>

// ESP8266 version of the helper-based datastream example. The SDK surface is the same;
// only board-owned Arduino includes and active-low LED behavior differ.
const uint8_t RELAY_PIN = LED_BUILTIN;

FlovaEsp8266 client;
// Link v3 sends these keys directly. Match them to your template.
auto temperature = FLOVA_DATASTREAM(client, float, "temperature");
auto relay = FLOVA_DATASTREAM(client, bool, "relay");
auto cookMode = FLOVA_DATASTREAM(client, flova::Text, "cook_mode");
auto fanMode = FLOVA_DATASTREAM(client, int64_t, "fan_mode");
flova::Timer<1> timers;

void writeRelay(bool enabled) { digitalWrite(RELAY_PIN, enabled ? LOW : HIGH); }

flova::WriteResult writeCookMode(void*, flova::Text mode) {
  // Returning reject() keeps the previous value and revision authoritative.
  const char* value = mode.c_str();
  return !strcmp(value, "start") || !strcmp(value, "pause") ||
                 !strcmp(value, "resume") || !strcmp(value, "cancel")
             ? flova::accept()
             : flova::reject("mode_not_supported");
}

flova::WriteResult writeFanMode(int64_t value) {
  // Match the Console enum: 0 = Off, 10 = Low, 20 = High.
  return value == 0 || value == 10 || value == 20
             ? flova::accept() : flova::reject("mode_not_supported");
}

void sampleTemperature() {
  // report() submits an observation without invoking the write handler.
  FLOVA_REPORT(temperature, 25.0f);
  if (FLOVA_READ(temperature) > 30.0f) FLOVA_WRITE(relay, false);
}

void setup() {
  Serial.begin(115200);

  // SoftAP setup supplies Wi-Fi and Flova credentials.
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, HIGH);
  FLOVA_ON_WRITE(relay, writeRelay);
  // Custom handlers remain available for application-specific validation such
  // as the bounded cook-mode values.
  FLOVA_ON_WRITE(cookMode, writeCookMode, nullptr);
  FLOVA_ON_WRITE(fanMode, writeFanMode);
  if (!client.begin()) Serial.println("[flova] client startup failed");
  if (!FLOVA_INTERVAL(timers, 1000, sampleTemperature))
    Serial.println("[flova] could not register sampling timer");
}

void loop() {
  // This is where queued device commands become hardware writes. Keep it
  // responsive even when the application has other work to perform.
  client.run();
  timers.run(millis());
  yield();
}
