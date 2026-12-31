#define FLOVA_ENABLE_SOFTAP 1
#include <Arduino.h>
#include <FlovaSDK.h>

// Create a read-only Location datastream with the key GPS in Console.
FlovaDevice client;
auto location = FLOVA_LOCATION(client, "GPS");
flova::Timer<1> timers;

void reportPosition() {
  if (!client.ready()) return;
  // Replace this example fix with a valid GPS reading in decimal degrees.
  // Skip reporting while the receiver has no fix.
  const auto result = location.report(51.507351, -0.127758);
  if (!result.accepted()) {
    Serial.print("Position report rejected: ");
    Serial.println(result.reason);
  }
}

void setup() {
  Serial.begin(115200);
  if (!location.valid()) {
    Serial.println("Could not register GPS");
    return;
  }
  if (!client.begin()) {
    Serial.print("Startup failed: ");
    Serial.println(client.lastError());
    return;
  }
  FLOVA_INTERVAL(timers, 30000, reportPosition);
}

void loop() {
  client.run();
  timers.run(millis());
  yield();
}
