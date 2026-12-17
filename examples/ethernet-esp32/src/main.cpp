#include <Arduino.h>

// Supply the factory provisioning token for this device. Keep the activation QR code separate.
#define FLOVA_DEVICE_TEMPLATE_ID "template-id"
#define FLOVA_DEVICE_NAME "Ethernet relay"
#define FLOVA_DEVICE_PROVISION_TOKEN "factory-token"
#define FLOVA_DEVICE_LINK_URL "tls://device.example:9444"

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
}

void loop() {
  client.run();
  delay(1);
}
