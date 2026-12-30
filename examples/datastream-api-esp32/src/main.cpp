#define FLOVA_ENABLE_SOFTAP 1
#include <Arduino.h>
#include <FlovaSDK.h>

// This example focuses on the datastream API:
//   FLOVA_REPORT()    = sensor or externally observed state;
//   FLOVA_ON_WRITE()  = user/cloud/automation/schedule commands;
//   FLOVA_WRITE()     = local application commands;
//   FLOVA_READ()      = local cached state, never a network request.
const uint8_t RELAY_PIN = 2;

FlovaDevice client;
// Link v3 sends these keys directly. Match them to your template.
auto temperature = FLOVA_DATASTREAM(client, float, "temperature");
auto relay = FLOVA_DATASTREAM(client, bool, "relay");
auto cookMode = FLOVA_DATASTREAM(client, flova::Text, "cook_mode");
auto fanMode = FLOVA_DATASTREAM(client, int64_t, "fan_mode");
flova::Timer<1> timers;

void writeRelay(bool enabled) { digitalWrite(RELAY_PIN, enabled ? HIGH : LOW); }

flova::WriteResult writeCookMode(void*, flova::Text mode) {
  // Reject unsupported bounded text values without changing cached state,
  // revision, persistence, or the outgoing state report.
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

  // The managed facade owns Wi-Fi setup and reconnection.
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, LOW);
  // Register handlers before starting the SDK runtime. Remote commands are
  // applied from client.run(), never directly from a transport callback.
  FLOVA_ON_WRITE(relay, writeRelay);
  FLOVA_ON_WRITE(cookMode, writeCookMode, nullptr);
  FLOVA_ON_WRITE(fanMode, writeFanMode);
  if (!client.begin()) Serial.println("[flova] client startup failed");
  if (!FLOVA_INTERVAL(timers, 1000, sampleTemperature))
    Serial.println("[flova] could not register sampling timer");
}

void loop() {
  // Keep this frequent so Link input, acknowledgements, retries, and remote
  // hardware commands remain responsive.
  client.run();
  timers.run(millis());
  yield();
}
