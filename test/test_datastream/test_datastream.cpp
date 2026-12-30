#include <Arduino.h>
#include <FlovaSDK.h>
#include <FlovaWifiProvisioning.h>
#include <unity.h>
#include <memory>
#include <type_traits>
#include <utility>

#if defined(ARDUINO_ARCH_ESP8266)
using Board = FlovaEsp8266;
using BoardWithLink = FlovaEsp8266WithLink;
#else
using Board = FlovaEsp32;
using BoardWithLink = FlovaEsp32WithLink;
#endif

static_assert(std::is_same<FlovaDevice, Board>::value, "wrong default Wi-Fi facade");
static_assert(std::is_same<FlovaDeviceWithLink, BoardWithLink>::value, "wrong custom link facade");

// Compile the same public API checks on both toolchains, without a radio.
template <typename Client>
struct WifiApi {
  static_assert(std::is_same<decltype(std::declval<const Client&>().deviceUuid()),
                             const uint8_t*>::value, "missing device UUID");
  static_assert(std::is_same<decltype(std::declval<Client&>().startWifiSetup()),
                             bool>::value, "missing Wi-Fi recovery");
  static_assert(std::is_same<decltype(std::declval<Client&>().enableOta()),
                             void>::value, "missing OTA switch");
};
template struct WifiApi<Board>;
template struct WifiApi<BoardWithLink>;

class TestLink final : public flova::Link {
 public:
  bool online = true;
  uint16_t sends = 0;
  flova::Message last;

  bool begin() override { return true; }
  bool connected() const override { return online; }
  bool send(const flova::Message& message) override {
    if (!online) return false;
    last = message;
    ++sends;
    return true;
  }
  void poll() override {}
  void setReceiver(flova::MessageReceiver receiver, void* context) override {
    receiver_ = receiver;
    context_ = context;
  }
  uint32_t messageNonce() const override { return 0x12345678UL; }
  void inject(const flova::Message& message) {
    if (receiver_) receiver_(context_, message);
  }

 private:
  flova::MessageReceiver receiver_ = nullptr;
  void* context_ = nullptr;
};

class TestStorage final : public flova::Storage {
 public:
  bool read(const char*, void*, size_t) override { return false; }
  bool write(const char* key, const void*, size_t) override {
    if (strncmp(key, "dsid:", 5) == 0) ++valueWrites;
    return true;
  }
  bool remove(const char*) override { return true; }
  unsigned valueWrites = 0;
};

class TestClock final : public flova::Clock {
 public:
  uint64_t now = 100;
  uint64_t utc = 100000;
  uint64_t milliseconds() const override { return now; }
  bool utcValid() const override { return true; }
  uint64_t utcMilliseconds() const override { return utc + now; }
};

class TestLogger final : public flova::Logger {
 public:
  void log(const char*) override {}
};

void setUp() {}
void tearDown() {}

static void test_typed_state_uses_bound_compact_id() {
  TestLink link;
  TestStorage storage;
  TestClock clock;
  TestLogger logger;
  std::unique_ptr<flova::Device> runtime(new flova::Device(link, storage, clock, logger));
  flova::Device& device = *runtime;
  flova::Datastream<float> temperature = device.datastream<float>("temperature");
  TEST_ASSERT_TRUE(device.begin());
  TEST_ASSERT_TRUE(temperature.report(31.5f).accepted());
  TEST_ASSERT_EQUAL_UINT16(1, link.last.datastreamId);
  TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(flova::ValueType::Float),
                          static_cast<uint8_t>(link.last.value.type));
}

static void test_state_retries_until_matching_ack() {
  TestLink link;
  TestStorage storage;
  TestClock clock;
  TestLogger logger;
  std::unique_ptr<flova::Device> runtime(new flova::Device(link, storage, clock, logger));
  flova::Device& device = *runtime;
  flova::Datastream<bool> relay = device.datastream<bool>("relay");
  TEST_ASSERT_TRUE(device.begin());
  TEST_ASSERT_TRUE(relay.report(true).accepted());
  const uint64_t messageId = link.last.messageId;
  TEST_ASSERT_TRUE(messageId != 0);
  TEST_ASSERT_EQUAL_UINT16(1, link.sends);

  clock.now += 4999;
  device.run();
  TEST_ASSERT_EQUAL_UINT16(1, link.sends);
  clock.now += 1;
  device.run();
  TEST_ASSERT_EQUAL_UINT16(2, link.sends);
  TEST_ASSERT_TRUE(messageId == link.last.messageId);

  flova::Message ack;
  ack.kind = flova::MessageKind::Acknowledgement;
  ack.messageId = messageId;
  link.inject(ack);
  clock.now += 6000;
  device.run();
  TEST_ASSERT_EQUAL_UINT16(2, link.sends);
}

static void test_configured_datastream_owns_its_key() {
  TestLink link;
  TestStorage storage;
  TestClock clock;
  TestLogger logger;
  std::unique_ptr<flova::Device> runtime(new flova::Device(link, storage, clock, logger));
  flova::Device& device = *runtime;
  char key[] = "relay";
  TEST_ASSERT_TRUE(device.datastream<bool>(key).valid());
  strcpy(key, "other");
  TEST_ASSERT_TRUE(device.datastream<bool>(key).valid());
  TEST_ASSERT_TRUE(device.datastream<bool>("relay").valid());
  TEST_ASSERT_EQUAL_UINT16(2, device.datastreamCount());
  TEST_ASSERT_TRUE(device.begin());
}

static void test_samples_are_live_only() {
  TestLink link; TestStorage storage; TestClock clock; TestLogger logger;
  std::unique_ptr<flova::Device> runtime(new flova::Device(link, storage, clock, logger));
  auto sample = runtime->datastream<float>("sample");
  TEST_ASSERT_TRUE(runtime->begin());
  link.online = false;
  TEST_ASSERT_FALSE(sample.report(1).accepted());
  link.online = true;
  TEST_ASSERT_TRUE(sample.report(2).accepted());
  TEST_ASSERT_EQUAL_FLOAT(2, sample.value());
  TEST_ASSERT_EQUAL_UINT(0, storage.valueWrites);
}

static void test_provisioning_parser_is_bounded_and_rejects_duplicates() {
  const char valid[] =
      "{\"wifi_ssid\":\"lab\",\"wifi_password\":\"secret\","
      "\"link_url\":\"tls://device.example:9444\",\"token\":\"once\"}";
  flova::ProvisioningHandoff input;
  flova::WifiRuntimeData wifi = {};
  TEST_ASSERT_TRUE(
      flova::parseWifiProvisioningHandoff(valid, strlen(valid), input, &wifi));
  TEST_ASSERT_TRUE(flova::validWifiRuntimeData(wifi));
  TEST_ASSERT_EQUAL_STRING("lab", wifi.ssid);
  TEST_ASSERT_EQUAL_STRING("tls://device.example:9444", input.linkUrl);

  const char websocket[] =
      "{\"wifi_ssid\":\"lab\",\"wifi_password\":\"secret\","
      "\"link_url\":\"wss://device.example/link\",\"token\":\"once\"}";
  TEST_ASSERT_FALSE(
      flova::parseWifiProvisioningHandoff(websocket, strlen(websocket), input));

  const char duplicate[] =
      "{\"wifi_ssid\":\"lab\",\"wifi_ssid\":\"other\","
      "\"link_url\":\"tls://device.example:9444\",\"token\":\"once\"}";
  TEST_ASSERT_FALSE(
      flova::parseWifiProvisioningHandoff(duplicate, strlen(duplicate), input));
  TEST_ASSERT_FALSE(
      flova::parseWifiProvisioningHandoff(valid, strlen(valid) - 1, input));
  const char nested[] =
      "{\"wrapper\":{\"wifi_ssid\":\"lab\"},"
      "\"link_url\":\"tls://device.example:9444\",\"token\":\"once\"}";
  TEST_ASSERT_FALSE(
      flova::parseWifiProvisioningHandoff(nested, strlen(nested), input));
  const char trailing[] =
      "{\"wifi_ssid\":\"lab\",\"link_url\":\"tls://device.example:9444\","
      "\"token\":\"once\",}";
  TEST_ASSERT_FALSE(
      flova::parseWifiProvisioningHandoff(trailing, strlen(trailing), input));
}

void setup() {
  Serial.begin(115200);
  delay(2000);
  UNITY_BEGIN();
  RUN_TEST(test_typed_state_uses_bound_compact_id);
  RUN_TEST(test_state_retries_until_matching_ack);
  RUN_TEST(test_configured_datastream_owns_its_key);
  RUN_TEST(test_samples_are_live_only);
  RUN_TEST(test_provisioning_parser_is_bounded_and_rejects_duplicates);
  UNITY_END();
}

void loop() {}
