// Report-only ESP32 example. Supply local credentials and the broker's trusted root.
#include <Arduino.h>
#include <WiFiClientSecure.h>
#include <WiFi.h>
#include <PubSubClient.h>

constexpr char ssid[] = "YOUR_WIFI";
constexpr char wifiPassword[] = "YOUR_WIFI_PASSWORD";
constexpr char host[] = "YOUR_MQTT_HOST";
constexpr char deviceId[] = "YOUR_DEVICE_UUID";
constexpr char password[] = "YOUR_DEVICE_PASSWORD";
constexpr char ca[] = R"PEM(-----BEGIN CERTIFICATE-----
REPLACE_WITH_CA_CERTIFICATE
-----END CERTIFICATE-----
)PEM";

WiFiClientSecure tls;
PubSubClient client(tls);
String prefix;
uint32_t lastReport, lastAttempt;

void setup() {
  WiFi.begin(ssid, wifiPassword);
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  tls.setCACert(ca);
  client.setServer(host, 8883);
  client.setKeepAlive(45);
  client.setBufferSize(768);
}

void loop() {
  delay(10);
  if (!WiFi.isConnected() || time(nullptr) < 1700000000) return;
  const uint32_t now = millis();
  if (!client.connected()) {
    if (now - lastAttempt < 5000) return;
    lastAttempt = now;
    char epoch[17];
    snprintf(epoch, sizeof(epoch), "%08lx%08lx", (unsigned long)esp_random(),
             (unsigned long)esp_random());
    String user = String("p-") + deviceId;
    prefix = String("flova/1/") + deviceId + "/" + epoch + "/";
    if (!client.connect((user + ":" + epoch).c_str(), user.c_str(), password,
                        (prefix + "offline").c_str(), 1, false, "", true)) return;
    lastReport = now - 30000;
  }
  if (client.loop() && now - lastReport >= 30000) {
    lastReport = now;
    if (!client.publish((prefix + "heartbeat").c_str(), "") ||
        !client.publish((prefix + "ds/uptime").c_str(), String(now / 1000).c_str()))
      tls.stop();
  }
}
