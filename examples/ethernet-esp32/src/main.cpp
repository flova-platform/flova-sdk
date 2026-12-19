#include <Arduino.h>

// Set your deployment's API hostname (no scheme or path) and template UUID.
#define FLOVA_DEVICE_TEMPLATE_ID "template-id"
#define FLOVA_CLOUD_HOST "api.flova-cloud.xyz"

#include <FlovaEsp32Ethernet.h>

FlovaEsp32Ethernet client;
auto enabled = FLOVA_DATASTREAM(client, bool, "enabled");

flova::WriteResult setEnabled(bool value) {
  // Replace this with the application's relay or output write.
  digitalWrite(2, value ? HIGH : LOW);
  return flova::WriteResult::accept();
}

void setup() {
  Serial.begin(115200);
  pinMode(2, OUTPUT);
  FLOVA_ON_WRITE(enabled, setEnabled);
  if (!client.begin()) Serial.println("Ethernet startup failed");
  else Serial.printf("Enrollment fingerprint: %s\n", client.enrollmentFingerprint());
}

void loop() {
  client.run();
  delay(1);
}
