#include <adapters/ArduinoFlovaLink.h>
#include <FlovaEsp8266StationRetry.h>
#include <adapters/ArduinoFlovaServices.h>
#include <flova_link_vectors.h>
#include <assert.h>
#include <stdlib.h>
#include <deque>
#include <string>
#include <vector>

#include "phase_allocations.h"

HardwareSerial Serial;
static uint32_t nowMs;
uint32_t millis() { return nowMs; }
unsigned long micros() { return nowMs * 1000UL; }
void delay(unsigned long ms) { nowMs += ms; }
class Entropy final : public FlovaEntropySource {
 public: uint8_t byte() override { return next++; }
 private: uint8_t next = 1;
};

// Scripted broker fixtures. MQTT payloads are decoded using the upstream
// library; CBOR application frames always use the production SDK codec.
class Broker final : public FlovaArduinoPlatform {
 public:
  bool open = true, failOpen = false, failWrite = false;
  bool slowOpen = false;
  bool slowAcks = false;
  uint8_t connackReason = 0;
  unsigned writeTicks = 0;
  uint16_t nextDownlinkId = 22;
  std::deque<uint8_t> incoming;
  std::vector<uint8_t> wire;
  std::vector<std::vector<uint8_t> > frames;
  std::string down;
  bool connected() override { return open; }
  int available() override { return incoming.size(); }
  int read() override {
    if (incoming.empty()) return -1;
    const int value = incoming.front(); incoming.pop_front(); return value;
  }
  bool linkClosed() const override { return !open; }
  bool startLink(const char*, uint16_t) override { open = true; return true; }
  FlovaLinkOpenStatus pollLink() override {
    if (failOpen) return FlovaLinkOpenStatus::Failed;
    return slowOpen ? FlovaLinkOpenStatus::InProgress : FlovaLinkOpenStatus::Connected;
  }
  const char* linkError() const override { return "insufficient_tls_heap"; }
  bool resourceRecoveryRequired() const override { return failOpen; }
  void closeLink() override { open = false; }
  bool linkWriteBusy() const override { return writeTicks != 0; }
  bool serviceLinkWrite() override { if (writeTicks) --writeTicks; return !failWrite; }
  bool submitLinkWrite(const uint8_t* bytes, size_t length) override {
    if (failWrite) return false;
    assert(length <= 512);
    assert(!writeTicks);
    if (slowAcks && bytes[0] == 0x40) writeTicks = 8;
    wire.insert(wire.end(), bytes, bytes + length);
    serviceBroker();
    return true;
  }
  flova::OtaInstallResult installOta(const FlovaLinkOtaOffer&) override {
    return flova::OtaInstallResult::DownloadFailed;
  }
  void feed(std::initializer_list<uint8_t> bytes) { incoming.insert(incoming.end(), bytes); }
  void serviceBroker() {
    while (wire.size() >= 2) {
      size_t length = 0, multiplier = 1, offset = 1;
      uint8_t byte;
      do {
        if (offset == wire.size()) return;
        byte = wire[offset++]; length += (byte & 127) * multiplier; multiplier *= 128;
        assert(offset <= 5);
      } while (byte & 128);
      if (length > wire.size() - offset) return;
      uint8_t* body = wire.data() + offset;
      if (wire[0] == 0x10) feed({0x20, 3, 0, connackReason, 0});
      else if (wire[0] == 0x82) {
        assert(length >= 6 && body[2] == 0);
        const size_t topicLength = body[3] * 256 + body[4];
        assert(topicLength + 6 == length);
        down.assign(reinterpret_cast<char*>(body + 5), topicLength);
        feed({0x90, 4, body[0], body[1], 0, 1});
      } else if ((wire[0] & 0xf0) == 0x30) {
        MQTTPacketInfo_t packet = {};
        packet.type = wire[0]; packet.remainingLength = length; packet.pRemainingData = body;
        MQTTPublishInfo_t message = {}; MQTTPropBuilder_t properties = {}; uint16_t id = 0;
        if (MQTT_DeserializePublish(&packet, &id, &message, &properties, 640, 0) != MQTTSuccess)
          abort();
        const uint8_t* frame = static_cast<const uint8_t*>(message.pPayload);
        frames.push_back(std::vector<uint8_t>(frame, frame + message.payloadLength));
        feed({0x40, 4, static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id), 0, 0});
      } else if (wire[0] == 0xc0) feed({0xd0, 0});
      wire.erase(wire.begin(), wire.begin() + offset + length);
    }
  }
  template <typename T, typename Encoder>
  void sendFrame(uint8_t type, uint64_t id, const T& value, Encoder encode) {
    uint8_t frame[512] = {}; size_t length = 0;
    if (encode(frame + 12, 500, &value, &length) != 0 ||
        !flova::link::encodeFrameHeader(frame, sizeof(frame), type, 0, id, length)) abort();
    length += 12;
    const size_t remaining = 2 + down.size() + 2 + 1 + length;
    incoming.push_back(0x32);
    size_t left = remaining;
    do { const uint8_t byte = left % 128; left /= 128; incoming.push_back(left ? byte | 128 : byte); } while (left);
    incoming.push_back(down.size() >> 8); incoming.push_back(down.size());
    incoming.insert(incoming.end(), down.begin(), down.end());
    incoming.push_back(nextDownlinkId >> 8); incoming.push_back(nextDownlinkId);
    if (++nextDownlinkId == 0) ++nextDownlinkId;  // MQTT packet IDs exclude zero.
    incoming.push_back(0);
    incoming.insert(incoming.end(), frame, frame + length);
  }
  flova::link::FrameView lastFrame(uint8_t type) {
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
      flova::link::FrameView frame = {};
      assert(flova::link::decodeWebSocketBinaryMessage(it->data(), it->size(), frame) == flova::link::FrameResult::Complete);
      if (frame.messageType == type) return frame;
    }
    assert(false); return flova::link::FrameView();
  }
};

static void tick(ArduinoDeviceLink& link) { for (unsigned i = 0; i < 32; ++i) link.loop(); }
static unsigned commands, bindings;
static void received(const FlovaLinkInboundMessage& message) {
  if (message.type == FlovaLinkMessageType::Command) ++commands;
  if (message.type == FlovaLinkMessageType::DatastreamBound) {
    assert(message.body.datastreamBound.count == 64);
    for (size_t i = 0; i < 64; ++i) assert(message.body.datastreamBound.ids[i] == i + 1);
    ++bindings;
  }
}
static void authenticate(Broker& broker, ArduinoDeviceLink& link) {
  assert(link.configure("mqtts://mqtt.example:8883"));
  assert(link.connect("00112233-4455-6677-8899-aabbccddeeff", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));
  tick(link);
  assert(broker.lastFrame(1).messageId == 0);
  struct auth_ok auth = {1700000000000ULL, 30000, 1};
  broker.sendFrame(2, 0, auth, cbor_encode_auth_ok);
  tick(link);
}

static bool verifyComposedBootstrapPhases(Entropy& entropy) {
  Broker broker;
  ArduinoFlovaLink link(broker, entropy);
  struct Hooks { unsigned pause = 0, resume = 0; } hooks;
  link.setHandshakeHandlers(
      [](void* context) { ++static_cast<Hooks*>(context)->pause; return true; },
      [](void* context) { ++static_cast<Hooks*>(context)->resume; return true; }, &hooks);
  const auto start = [&] {
    return link.beginBootstrap("mqtts://mqtt.example:8883",
                               "ttttttttttttttttttttttttttttttttttttttttttt",
                               "test-board", "universal_esp32",
                               "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
  };
  broker.slowOpen = true;
  if (!start()) return false;
  link.pollBootstrap();
  if (!link.applicationPaused() || link.maintenanceActive() ||
      hooks.pause != 1 || hooks.resume || !broker.frames.empty())
    return false;
  link.disconnect();
  if (link.applicationPaused() || hooks.resume != 1 || !broker.linkClosed()) return false;

  if (!start()) return false;
  broker.failOpen = true;
  link.pollBootstrap();
  char error[48] = {};
  if (link.applicationPaused() || hooks.resume != 2 || !broker.linkClosed() ||
      !link.takeBootstrapError(error, sizeof(error))) return false;

  broker.failOpen = broker.slowOpen = false;
  if (!start()) return false;
  for (unsigned i = 0; i < 32 && broker.frames.empty(); ++i) link.pollBootstrap();
  if (broker.frames.empty() || link.applicationPaused() || hooks.pause != 3 || hooks.resume != 3)
    return false;
  const uint8_t deviceId[16] = {1};
  const struct bootstrap_committed committed = {{deviceId, sizeof(deviceId)}, 7, 1700000000000ULL};
  broker.sendFrame(0x07, 1, committed, cbor_encode_bootstrap_committed);
  for (unsigned i = 0; i < 32; ++i) link.pollBootstrap();
  FlovaLinkBootstrapCommitted result = {};
  if (!link.takeBootstrapCommitted(result) || result.generation != 7 ||
      link.takeBootstrapCommitted(result)) return false;

  link.disconnect();
  broker.slowOpen = true;
  if (!start() || !link.applicationPaused() || hooks.pause != 4) return false;
  link.beginMaintenance();
  if (!link.maintenanceReady() || !broker.linkClosed() || hooks.resume != 4 ||
      !link.maintenanceActive() || !link.applicationPaused()) return false;
  link.endMaintenance();
  return !link.applicationPaused();
}

static bool verifyHeartbeatAcrossReconnect(Entropy& entropy) {
  Broker broker;
  ArduinoFlovaLink link(broker, entropy);
  if (!link.configure("mqtts://mqtt.example:8883",
                      "00112233-4455-6677-8899-aabbccddeeff",
                      "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA") ||
      !link.begin()) return false;
  link.setConnectionAllowed(true);
  const auto poll = [&] {
    for (unsigned i = 0; i < 32; ++i) link.poll();
  };
  const auto authenticateSession = [&] {
    poll();
    const struct auth_ok auth = {1700000000000ULL, 30000, 1};
    broker.sendFrame(2, 0, auth, cbor_encode_auth_ok);
    poll();
  };

  authenticateSession();
  FlovaLinkHeartbeat heartbeat = {};
  strcpy(heartbeat.firmwareVersion, "1.0.0");
  strcpy(heartbeat.firmwareTarget, "test-board");
  strcpy(heartbeat.otaBootLayoutVersion, "legacy");
  heartbeat.messageId = 100;
  // Lose the first application ACK, as with a legacy peer. A later ACK
  // must still enable timeout detection for this and subsequent sessions.
  if (!link.publishHeartbeat(heartbeat)) return false;
  poll();
  nowMs += 30000;
  poll();
  if (link.connectionAttempts() != 1) return false;
  ++heartbeat.messageId;
  if (!link.publishHeartbeat(heartbeat)) return false;
  const uint8_t empty = 0;
  broker.sendFrame(0x21, heartbeat.messageId, empty, cbor_encode_ping);
  poll();

  ++heartbeat.messageId;
  if (!link.publishHeartbeat(heartbeat)) return false;
  poll();
  broker.open = false;
  nowMs += 5000;
  poll();
  nowMs += 1000;
  authenticateSession();
  const uint32_t attempts = link.connectionAttempts();
  if (attempts != 2) return false;
  ++heartbeat.messageId;
  if (!link.publishHeartbeat(heartbeat)) return false;
  poll();

  nowMs += 10000;
  poll();
  if (link.connectionAttempts() != attempts) return false;

  nowMs += 5000;
  poll();
  return link.connectionAttempts() == attempts + 1;
}

static bool verifyStationRetry() {
  using Retry = flova::detail::StationRetry;
  using Action = Retry::Action;
  Retry retry;
  const uint32_t start = UINT32_MAX - 10000;
  return retry.poll(start, true) == Action::None &&
         retry.poll(start + 29999, true) == Action::None &&
         retry.poll(start + 30000, true) == Action::Reconnect &&
         retry.poll(start + 89999, true) == Action::None &&
         retry.poll(start + 90000, true) == Action::Rejoin &&
         retry.poll(start + 180000, true) == Action::Restart &&
         retry.poll(start + 180001, true) == Action::None &&
         retry.poll(start + 270000, false) == Action::None &&
         retry.poll(start + 300000, true) == Action::None &&
         retry.poll(start + 330000, true) == Action::Reconnect;
}

static bool verifyAllocationRecovery(Entropy& entropy) {
  for (unsigned fail = 1; fail <= 3; ++fail) {
    Broker broker;
    ArduinoFlovaLink link(broker, entropy);
    if (!link.configure("mqtts://mqtt.example:8883", "00112233-4455-6677-8899-aabbccddeeff",
                        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA") || !link.begin()) return false;
    link.setConnectionAllowed(true);
    phaseAllocations = 0;
    failAllocation = fail;
    for (unsigned i = 0; i < 32; ++i) link.poll();
    if (phaseAllocations != fail || !broker.linkClosed() || !link.resourceRecoveryRequired() ||
        link.applicationPaused() || link.connectionFailures() != 1) return false;
    failAllocation = 0;
    broker.incoming.clear();
    nowMs += 15000;
    for (unsigned i = 0; i < 32; ++i) link.poll();
    if (broker.frames.empty() || link.resourceRecoveryRequired()) return false;
    const struct auth_ok auth = {1700000000000ULL, 30000, 1};
    broker.sendFrame(2, 0, auth, cbor_encode_auth_ok);
    const unsigned allocated = phaseAllocations;
    for (unsigned i = 0; i < 1000; ++i) link.poll();
    if (broker.linkClosed() || *link.connectionError() || phaseAllocations != allocated) return false;
  }
  return true;
}

static bool verifyRuntimeRecovery(Entropy& entropy) {
  Broker broker;
  ArduinoFlovaLink link(broker, entropy);
  nowMs = UINT32_MAX - 20000;
  if (!link.configure("mqtts://mqtt.example:8883", "00112233-4455-6677-8899-aabbccddeeff",
                      "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA") || !link.begin()) return false;
  link.setConnectionAllowed(true);
  const auto poll = [&] { for (unsigned i = 0; i < 32; ++i) link.poll(); };
  broker.failOpen = true;
  poll();
  if (!link.resourceRecoveryRequired() || strcmp(link.connectionError(), "insufficient_tls_heap") ||
      !broker.linkClosed() || link.connectionAttempts() != 1) return false;
  broker.failOpen = false;
  nowMs += 14999;
  poll();
  if (link.connectionAttempts() != 1) return false;
  ++nowMs;
  poll();
  if (link.resourceRecoveryRequired() || broker.frames.empty()) return false;
  // Broker sends PUBACK, but engine is silent across millis() wrap.
  nowMs += 14999;
  poll();
  if (link.connectionAttempts() != 2) return false;
  ++nowMs;
  poll();
  if (link.connectionAttempts() != 2 || !broker.linkClosed() || link.connectionFailures() != 2 ||
      strcmp(link.connectionError(), "link_auth_timeout")) return false;
  nowMs += 2000;
  poll();
  if (link.connectionAttempts() != 3) return false;
  const struct auth_ok auth = {1700000000000ULL, 30000, 1};
  broker.sendFrame(2, 0, auth, cbor_encode_auth_ok);
  poll();
  if (*link.connectionError()) return false;
  nowMs += 0x81000000U;
  broker.open = false;
  poll();
  if (link.connectionAttempts() != 4) return false;
  ArduinoFlovaClock clock;
  const uint64_t start = clock.milliseconds();
  const uint32_t step = 3153600;  // 100,000 sessions span ten 365-day years.
  for (unsigned i = 0; i < 100000; ++i) {
    broker.sendFrame(2, 0, auth, cbor_encode_auth_ok);
    poll();
    if (*link.connectionError() || broker.linkClosed() || !broker.incoming.empty()) return false;
    broker.frames.clear();
    nowMs += step;
    if (clock.milliseconds() - start != static_cast<uint64_t>(i + 1) * step) return false;
    broker.open = false;
    poll();
    if (link.connectionAttempts() != i + 5 || broker.frames.empty()) return false;
  }
  const uint8_t reason[] = "denied";
  const zcbor_string rejection = {reason, sizeof(reason) - 1};
  for (unsigned i = 0; i < 10000; ++i) {
    broker.sendFrame(3, 0, rejection, cbor_encode_auth_error);
    poll();
    if (!broker.linkClosed() || strcmp(link.connectionError(), "link_auth_rejected")) return false;
    broker.frames.clear();
    nowMs += 60000;
    poll();
    if (broker.frames.empty()) return false;
  }
  broker.slowOpen = true;
  link.disconnect();
  poll();
  nowMs += 30000;
  poll();
  return broker.linkClosed() && !link.applicationPaused() &&
         !strcmp(link.connectionError(), "link_open_timeout");
}

static bool verifyConfigurationRebase(Entropy& entropy) {
  Broker broker;
  ArduinoDeviceLink link(broker, entropy);
  if (!link.configure("mqtts://mqtt.example:8883") || !link.begin()) return false;
  const FlovaLinkVector* vector = nullptr;
  for (size_t i = 0; i < flova_link_vector_count; ++i) {
    if (strcmp(flova_link_vectors[i].name, "config_record") == 0) {
      vector = &flova_link_vectors[i];
      break;
    }
  }
  if (!vector) return false;
  FlovaLinkConfigurationRecord input = {};
  if (!link.decodeConfigurationPayload("record", vector->frame + flova::link::kHeaderBytes,
                                       vector->frame_size - flova::link::kHeaderBytes, input))
    return false;
  flova::config::Record record;
  record.generation = input.generation;
  record.sequence = input.sequence;
  record.length = input.recordLength;
  memcpy(record.body, input.record, input.recordLength);
  if (!link.rebaseConfigurationRecord(record, 256) || record.generation != 256 ||
      record.length != input.recordLength + 2 ||
      !link.rebaseConfigurationRecord(record, input.generation))
    return false;
  return record.length == input.recordLength &&
         memcmp(record.body, input.record, input.recordLength) == 0;
}

int main(int argc, char** argv) {
  Entropy entropy;
  if (argc == 2 && strcmp(argv[1], "--recovery") == 0)
    return verifyStationRetry() && verifyAllocationRecovery(entropy) && verifyHeartbeatAcrossReconnect(entropy) &&
           verifyRuntimeRecovery(entropy) ? 0 : 1;
  if (argc == 2 && strcmp(argv[1], "--session-phases") == 0)
    return verifyComposedBootstrapPhases(entropy) ? 0 : 1;
  if (argc == 2 && strcmp(argv[1], "--settings-rebase") == 0)
    return verifyConfigurationRebase(entropy) ? 0 : 1;
  if (!verifyConfigurationRebase(entropy) || !verifyHeartbeatAcrossReconnect(entropy)) return 1;
  nowMs = 0;
  {
    Broker broker;
    ArduinoDeviceLink link(broker, entropy);
    FlovaLinkLogEvent event = {73, 42, 2, "temperature_high", "Above 80 C"};
    assert(!link.publishLogEvent(event));
    authenticate(broker, link);
    assert(link.publishLogEvent(event));
    const auto frame = broker.lastFrame(0x1a);
    struct log_event encoded = {};
    size_t consumed = 0;
    assert(cbor_decode_log_event(frame.payload, frame.payloadLength, &encoded, &consumed) == 0);
    assert(frame.messageId == 73 && consumed == frame.payloadLength);
    assert(encoded.log_event_event_boot_id == 42 && encoded.log_event_event_sequence == 2);
    assert(encoded.log_event_event_code.len == strlen(event.code));
    assert(!memcmp(encoded.log_event_event_code.value, event.code, strlen(event.code)));
    assert(encoded.log_event_event_message.len == strlen(event.message));
    assert(!memcmp(encoded.log_event_event_message.value, event.message, strlen(event.message)));
  }
  for (uint32_t generation = 6; generation <= 8; ++generation) {
    Broker broker; ArduinoDeviceLink link(broker, entropy);
    link.setConfigurationGeneration(7); link.setCallback(received); commands = 0;
    authenticate(broker, link); assert(link.connected());
    const uint8_t id[16] = {1}; struct command value = {};
    value.command_generation = generation; value.command_id = {id, sizeof(id)};
    value.command_compact_id = 1;
    value.command_typed_value_fields_m.typed_value_fields_choice = typed_value_fields_r::typed_value_fields_value_bool_type_l_c;
    value.command_typed_value_fields_m.typed_value_fields_value_bool_type_l_value_bool = true;
    value.command_correlation_id.correlation_id_choice = correlation_id_r::correlation_id_empty_id_m_c;
    value.command_correlation_id.correlation_id_empty_id_m = {id, 0};
    broker.sendFrame(0x20, 42, value, cbor_encode_command); tick(link);
    assert(commands == (generation == 7 ? 1U : 0U));
    assert(link.connected() == (generation == 7));
  }
  for (unsigned failure = 0; failure < 5; ++failure) {
    Broker broker; ArduinoDeviceLink link(broker, entropy);
    char keys[64][49] = {}; const char* names[64] = {};
    for (unsigned i = 0; i < 64; ++i) {
      memset(keys[i], 'x', 48); keys[i][0] = 'A' + i / 26; keys[i][1] = 'a' + i % 26; names[i] = keys[i];
    }
    assert(link.setDatastreamKeys(names, 64));
    link.setConfigurationGeneration(7); link.setCallback(received); bindings = 0;
    authenticate(broker, link);
    size_t offset = 0;
    while (offset < 64) {
      const auto frame = broker.lastFrame(9); struct datastream_bind request = {}; size_t consumed = 0;
      assert(cbor_decode_datastream_bind(frame.payload, frame.payloadLength, &request, &consumed) == 0);
      const size_t count = request.datastream_bind_binding_keys.datastream_binding_keys_tstr1_48_count;
      assert(count == (64 - offset > 9 ? 9 : 64 - offset));
      for (size_t i = 0; i < count; ++i) {
        const auto& key = request.datastream_bind_binding_keys.datastream_binding_keys_tstr1_48[i];
        assert(key.len == 48 && !memcmp(key.value, names[offset + i], 48));
      }
      if (offset && failure == 4) { nowMs += 15001; link.loop(); assert(broker.linkClosed()); break; }
      struct datastream_bound reply = {};
      reply.datastream_bound_bound_generation = offset && failure == 2 ? 8 : 7;
      reply.datastream_bound_bound_ids.datastream_bound_ids_compact_id_m_count = count;
      for (size_t i = 0; i < count; ++i) reply.datastream_bound_bound_ids.datastream_bound_ids_compact_id_m[i] = offset + i + 1;
      if (offset && failure == 3) reply.datastream_bound_bound_ids.datastream_bound_ids_compact_id_m[0] = 1;
      broker.sendFrame(10, frame.messageId + (offset && failure == 1 ? 1 : 0), reply, cbor_encode_datastream_bound);
      tick(link);
      if (offset && failure) { assert(broker.linkClosed()); break; }
      offset += count;
    }
    assert(bindings == (failure ? 0U : 1U)); assert(link.connected() == !failure);
  }
  {
    Broker broker; ArduinoDeviceLink link(broker, entropy);
    link.setConfigurationGeneration(7); link.setCallback(received); commands = 0;
    authenticate(broker, link);
    const uint8_t id[16] = {1}; struct command value = {};
    value.command_generation = 7; value.command_id = {id, sizeof(id)};
    value.command_compact_id = 1;
    value.command_typed_value_fields_m.typed_value_fields_choice = typed_value_fields_r::typed_value_fields_value_bool_type_l_c;
    value.command_correlation_id.correlation_id_choice = correlation_id_r::correlation_id_empty_id_m_c;
    value.command_correlation_id.correlation_id_empty_id_m = {id, 0};
    broker.slowAcks = true;
    for (unsigned i = 0; i < 3; ++i) broker.sendFrame(0x20, 42 + i, value, cbor_encode_command);
    tick(link); tick(link);
    assert(link.connected() && commands == 3);
  }
  {
    Broker broker; ArduinoDeviceLink link(broker, entropy);
    assert(!link.configure("wss://engine.example/api/device-link"));
    assert(!link.configure("mqtt://mqtt.example:1883"));
    assert(!link.configure("mqtts://mqtt.example:8883/arbitrary"));
    assert(link.configure("mqtts://mqtt.example:8883"));
    assert(link.connectBootstrap("ttttttttttttttttttttttttttttttttttttttttttt", "esp8266-test",
                                 "universal_esp8266", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));
    tick(link); assert(link.connected()); assert(broker.lastFrame(6).messageId == 0);
    FlovaLinkConfigurationReport report = {}; report.messageId = 17; report.generation = 2;
    report.status = FlovaLinkResultStatus::Ok;
    assert(link.publishConfigurationReport(report)); tick(link);
    assert(broker.lastFrame(0x18).messageId == 17);
    link.beginDrain(); tick(link); assert(link.drainComplete() && !link.drainFailed());
  }
  for (const auto reason : {MQTT_REASON_CONNACK_NOT_AUTHORIZED,
                            MQTT_REASON_CONNACK_BAD_USER_NAME_OR_PASSWORD,
                            MQTT_REASON_CONNACK_SERVER_BUSY}) {
    Broker broker;
    ArduinoDeviceLink link(broker, entropy);
    broker.connackReason = static_cast<uint8_t>(reason);
    char error[48] = {};
    if (!link.configure("mqtts://mqtt.example:8883") ||
        !link.connectBootstrap("ttttttttttttttttttttttttttttttttttttttttttt",
                               "test-board", "universal_esp32",
                               "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"))
      return 1;
    tick(link);
    const char* expected = reason == MQTT_REASON_CONNACK_SERVER_BUSY
                               ? "mqtt_handshake_failed"
                               : "mqtt_bootstrap_not_authorized";
    if (!link.takeBootstrapError(error, sizeof(error)) ||
        strcmp(error, expected) != 0 || !broker.frames.empty())
      return 1;
  }
  {
    Broker broker; ArduinoFlovaLink link(broker, entropy);
    FlovaLinkConfigurationRecord record = {}, output = {};
    record.generation = 1; assert(link.queueConfigurationRecord(record));
    record.generation = 2; assert(link.queueConfigurationRecord(record));
    record.generation = 3; assert(!link.queueConfigurationRecord(record));
    assert(link.takeConfigurationRecord(output) && output.generation == 1);
    assert(link.queueConfigurationRecord(record));
    assert(link.takeConfigurationRecord(output) && output.generation == 2);
    assert(link.takeConfigurationRecord(output) && output.generation == 3);
  }
}
