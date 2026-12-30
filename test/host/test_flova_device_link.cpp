#include <FlovaRecovery.h>
#include <adapters/ArduinoFlovaLink.h>
#include <FlovaEsp8266StationRetry.h>
#include <adapters/ArduinoFlovaServices.h>
#include "flova_link_vectors.h"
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

// Scripted TLS byte stream.
class TlsPeer final : public FlovaArduinoPlatform {
 public:
  bool open = true, failOpen = false, failWrite = false;
  bool slowOpen = false;
  unsigned writeTicks = 0;
  std::deque<uint8_t> incoming;
  std::vector<std::vector<uint8_t> > frames;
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
    frames.emplace_back(bytes, bytes + length);
    return true;
  }
  flova::OtaInstallResult installOta(const FlovaLinkOtaOffer&) override {
    return flova::OtaInstallResult::DownloadFailed;
  }
  void feed(std::initializer_list<uint8_t> bytes) { incoming.insert(incoming.end(), bytes); }
  template <size_t N>
  void sendFrame(uint64_t id, const uint8_t (&fixture)[N]) {
    uint8_t frame[512];
    flova::link::FrameView decoded = {};
    if (flova::link::decodeFrame(fixture, N, decoded) != flova::link::FrameResult::Complete) abort();
    const size_t header = flova::link::headerBytes(id);
    const size_t length = header + decoded.payloadLength;
    if (!flova::link::encodeFrameHeader(frame, sizeof(frame), fixture[0], id, decoded.payloadLength)) abort();
    memcpy(frame + header, decoded.payload, decoded.payloadLength);
    incoming.insert(incoming.end(), frame, frame + length);
  }
  flova::link::FrameView lastFrame(uint8_t type) {
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
      flova::link::FrameView frame = {};
      assert(flova::link::decodeFrame(it->data(), it->size(), frame) == flova::link::FrameResult::Complete);
      if (frame.messageType == type) return frame;
    }
    assert(false); return flova::link::FrameView();
  }
};

static void tick(ArduinoDeviceLink& link) { for (unsigned i = 0; i < 32; ++i) link.loop(); }
static unsigned commands;
static void received(const FlovaLinkInboundMessage& message) {
  if (message.type == FlovaLinkMessageType::Command) ++commands;

}
static void authenticate(TlsPeer& peer, ArduinoDeviceLink& link) {
  assert(link.configure("tls://device.example:9444"));
  assert(link.connect("00112233-4455-6677-8899-aabbccddeeff", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));
  tick(link);
  assert(peer.lastFrame(1).messageId == 0);
  peer.sendFrame(0, flova_link_vector_auth_ok);
  tick(link);
}

static bool verifyComposedBootstrapPhases(Entropy& entropy) {
  TlsPeer peer;
  ArduinoFlovaLink link(peer, entropy);
  char label[493] = {};
  memset(label, 'v', sizeof(label) - 1);
  assert(!link.acceptsText(flova::Text(label), 1, 1));
  label[491] = 0;
  assert(link.acceptsText(flova::Text(label), 1, 1));
  assert(!link.acceptsText(flova::Text(label), 1, 128));
  assert(!link.acceptsText(flova::Text("\xff"), 1, 1));
  struct Hooks { unsigned pause = 0, resume = 0; } hooks;
  link.setHandshakeHandlers(
      [](void* context) { ++static_cast<Hooks*>(context)->pause; return true; },
      [](void* context) { ++static_cast<Hooks*>(context)->resume; return true; }, &hooks);
  const auto start = [&] {
    return link.beginBootstrap("tls://device.example:9444",
                               "ttttttttttttttttttttttttttttttttttttttttttt",
                               "test-board", "universal_esp32",
                               "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
  };
  peer.slowOpen = true;
  if (!start()) return false;
  link.pollBootstrap();
  if (!link.applicationPaused() || link.maintenanceActive() ||
      hooks.pause != 1 || hooks.resume || !peer.frames.empty())
    return false;
  link.disconnect();
  if (link.applicationPaused() || hooks.resume != 1 || !peer.linkClosed()) return false;

  if (!start()) return false;
  peer.failOpen = true;
  link.pollBootstrap();
  char error[48] = {};
  if (link.applicationPaused() || hooks.resume != 2 || !peer.linkClosed() ||
      !link.takeBootstrapError(error, sizeof(error))) return false;

  peer.failOpen = peer.slowOpen = false;
  if (!start()) return false;
  for (unsigned i = 0; i < 32 && peer.frames.empty(); ++i) link.pollBootstrap();
  if (peer.frames.empty() || link.applicationPaused() || hooks.pause != 3 || hooks.resume != 3)
    return false;
  peer.sendFrame(1, flova_link_vector_bootstrap_committed);
  for (unsigned i = 0; i < 32; ++i) link.pollBootstrap();
  FlovaLinkBootstrapCommitted result = {};
  if (!link.takeBootstrapCommitted(result) || result.generation != 7 ||
      link.takeBootstrapCommitted(result)) return false;

  link.disconnect();
  peer.slowOpen = true;
  if (!start() || !link.applicationPaused() || hooks.pause != 4) return false;
  link.beginMaintenance();
  if (!link.maintenanceReady() || !peer.linkClosed() || hooks.resume != 4 ||
      !link.maintenanceActive() || !link.applicationPaused()) return false;
  link.endMaintenance();
  return !link.applicationPaused();
}

static bool verifyHeartbeatAcrossReconnect(Entropy& entropy) {
  TlsPeer peer;
  ArduinoFlovaLink link(peer, entropy);
  ArduinoFlovaClock clock;
  link.attachClock(&clock);
  if (!link.configure("tls://device.example:9444",
                      "00112233-4455-6677-8899-aabbccddeeff",
                      "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA") ||
      !link.begin()) return false;
  link.setConnectionAllowed(true);
  const auto poll = [&] {
    for (unsigned i = 0; i < 32; ++i) link.poll();
  };
  const auto authenticateSession = [&] {
    poll();
    peer.sendFrame(0, flova_link_vector_auth_ok);
    poll();
  };

  authenticateSession();
  if (!clock.utcValid()) return false;
  link.streamCapacity(1);
  link.streamKeys([](void*, size_t, char* key, size_t) { strcpy(key, "label"); return true; }, nullptr);
  flova::Message incoming;
  link.setReceiver([](void* context, const flova::Message& message) {
    if (message.kind == flova::MessageKind::WriteRequest)
      *static_cast<flova::Message*>(context) = message;
  }, &incoming);
  uint8_t frame[512];
  flova::link::Writer command(frame + 6, 500);
  FlovaLinkId commandId = {};
  commandId.present = true;
  std::string label(310, 'z');
  assert(command.number(7) && command.id(commandId) && command.text("label") &&
         command.number(4) && command.bytes(reinterpret_cast<const uint8_t*>(label.data()), label.size()) &&
         command.number(2) && command.number(0) && command.number(0));
  assert(flova::link::encodeFrameHeader(frame, sizeof(frame), 0x20, 8, command.size()));
  peer.incoming.insert(peer.incoming.end(), frame, frame + 6 + command.size());
  poll();
  assert(incoming.value.text.c_str() == label);
  incoming.kind = flova::MessageKind::StateUpdate;
  incoming.messageId = 9;
  assert(link.send(incoming));
  flova::link::Reader state(peer.lastFrame(0x11));
  char stateKey[49];
  FlovaLinkValue scalar = {};
  assert(state.expect(1) && state.expect(1) && state.expect(4) && state.text(stateKey) &&
         state.scalar(scalar) && state.expect(2) && state.done());
  assert(scalar.kind == FlovaLinkValueKind::Text && scalar.data.text.length == label.size() &&
         !memcmp(scalar.data.text.bytes, label.data(), label.size()));
  FlovaLinkHeartbeat heartbeat = {};
  strcpy(heartbeat.firmwareVersion, "1.0.0");
  strcpy(heartbeat.firmwareTarget, "test-board");
  strcpy(heartbeat.otaBootLayoutVersion, "legacy");
  heartbeat.messageId = 100;
  if (!link.publishHeartbeat(heartbeat)) return false;
  poll();
  nowMs += 15000;
  poll();
  if (link.connectionAttempts() != 1 || !peer.linkClosed() ||
      strcmp(link.connectionError(), "link_heartbeat_timeout")) return false;
  nowMs += 1000;
  authenticateSession();
  ++heartbeat.messageId;
  if (!link.publishHeartbeat(heartbeat)) return false;
  peer.sendFrame(heartbeat.messageId, flova_link_vector_ingestion_ack);
  poll();

  ++heartbeat.messageId;
  if (!link.publishHeartbeat(heartbeat)) return false;
  poll();
  peer.open = false;
  nowMs += 5000;
  poll();
  nowMs += 2000;
  authenticateSession();
  const uint32_t attempts = link.connectionAttempts();
  if (attempts != 3) return false;
  ++heartbeat.messageId;
  if (!link.publishHeartbeat(heartbeat)) return false;
  poll();

  nowMs += 10000;
  poll();
  if (link.connectionAttempts() != attempts) return false;

  nowMs += 5000;
  poll();
  if (!peer.linkClosed() || link.connectionAttempts() != attempts) return false;
  nowMs += 5000;
  poll();
  if (link.connectionAttempts() != attempts + 1) return false;
  peer.sendFrame(0, flova_link_vector_auth_ok);
  poll();
  for (unsigned cycle = 0; cycle < 100; ++cycle) {
    peer.open = false;
    poll();
    nowMs += cycle ? 4000 : 60000;
    authenticateSession();
    if (peer.lastFrame(1).payloadLength != 51) return false;
    ++heartbeat.messageId;
    if (!link.publishHeartbeat(heartbeat)) return false;
    peer.sendFrame(heartbeat.messageId, flova_link_vector_ingestion_ack);
    poll();
    if (!link.connected()) return false;
  }
  return link.connectionAttempts() == attempts + 101;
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
  for (unsigned fail = 1; fail <= 2; ++fail) {
    TlsPeer peer;
    ArduinoFlovaLink link(peer, entropy);
    if (!link.configure("tls://device.example:9444", "00112233-4455-6677-8899-aabbccddeeff",
                        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA") || !link.begin()) return false;
    link.setConnectionAllowed(true);
    phaseAllocations = 0;
    failAllocation = fail;
    for (unsigned i = 0; i < 32; ++i) link.poll();
    if (phaseAllocations != fail || !peer.linkClosed() || !link.resourceRecoveryRequired() ||
        link.applicationPaused() || link.connectionFailures() != 1) return false;
    failAllocation = 0;
    peer.incoming.clear();
    nowMs += 15000;
    for (unsigned i = 0; i < 32; ++i) link.poll();
    if (peer.frames.empty() || link.resourceRecoveryRequired()) return false;
    peer.sendFrame(0, flova_link_vector_auth_ok);
    const unsigned allocated = phaseAllocations;
    for (unsigned i = 0; i < 1000; ++i) link.poll();
    if (peer.linkClosed() || *link.connectionError() || phaseAllocations != allocated) return false;
  }
  return true;
}

static bool verifyRuntimeRecovery(Entropy& entropy) {
  TlsPeer peer;
  ArduinoFlovaLink link(peer, entropy);
  nowMs = UINT32_MAX - 20000;
  if (!link.configure("tls://device.example:9444", "00112233-4455-6677-8899-aabbccddeeff",
                      "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA") || !link.begin()) return false;
  link.setConnectionAllowed(true);
  const auto poll = [&] { for (unsigned i = 0; i < 32; ++i) link.poll(); };
  peer.failOpen = peer.failWrite = true;
  poll();
  if (!link.resourceRecoveryRequired() || strcmp(link.connectionError(), "insufficient_tls_heap") ||
      !peer.linkClosed() || link.connectionAttempts() != 1) return false;
  peer.failOpen = peer.failWrite = false;
  nowMs += 14999;
  poll();
  if (link.connectionAttempts() != 1) return false;
  ++nowMs;
  poll();
  if (link.resourceRecoveryRequired() || peer.frames.empty()) return false;
  // The TLS connection opens, but authentication times out across millis() wrap.
  nowMs += 14999;
  poll();
  if (link.connectionAttempts() != 2) return false;
  ++nowMs;
  poll();
  if (link.connectionAttempts() != 2 || !peer.linkClosed() || link.connectionFailures() != 2 ||
      strcmp(link.connectionError(), "link_auth_timeout")) return false;
  nowMs += 2000;
  poll();
  if (link.connectionAttempts() != 3) return false;
  peer.sendFrame(0, flova_link_vector_auth_ok);
  poll();
  if (*link.connectionError()) return false;
  nowMs += 0x81000000U;
  peer.open = false;
  poll();
  nowMs += 60000;
  poll();
  if (link.connectionAttempts() != 4) return false;
  ArduinoFlovaClock clock;
  const uint64_t start = clock.milliseconds();
  const uint32_t step = 3153600;  // 100,000 sessions span ten 365-day years.
  for (unsigned i = 0; i < 100000; ++i) {
    peer.sendFrame(0, flova_link_vector_auth_ok);
    poll();
    if (*link.connectionError() || peer.linkClosed() || !peer.incoming.empty()) return false;
    peer.frames.clear();
    nowMs += step - (i ? 60000 : 0);
    if (clock.milliseconds() - start != static_cast<uint64_t>(i + 1) * step) return false;
    peer.open = false;
    poll();
    nowMs += 60000;
    poll();
    if (link.connectionAttempts() != i + 5 || peer.frames.empty()) return false;
  }
  for (unsigned i = 0; i < 10000; ++i) {
    peer.sendFrame(0, flova_link_vector_auth_error);
    poll();
    if (!peer.linkClosed() || strcmp(link.connectionError(), "link_auth_rejected")) return false;
    peer.frames.clear();
    nowMs += 60000;
    poll();
    if (peer.frames.empty()) return false;
  }
  peer.slowOpen = true;
  link.disconnect();
  poll();
  nowMs += 30000;
  poll();
  return peer.linkClosed() && !link.applicationPaused() &&
         !strcmp(link.connectionError(), "link_open_timeout");
}

static bool verifyProlongedFailure() {
  using Policy = flova::detail::Recovery;
  for (auto cause : {Policy::Failure::Network, Policy::Failure::Memory, Policy::Failure::Remote}) {
    Policy policy;
    unsigned rejoin = 0, reset = 0, restart = 0;
    for (uint32_t seconds = 0; seconds < 36000; seconds += 30) {
      const auto action = policy.failed(UINT32_MAX - 60000 + seconds * 1000, cause);
      rejoin += action == Policy::Action::Rejoin;
      reset += action == Policy::Action::ResetStation;
      restart += action == Policy::Action::Restart;
    }
    if (rejoin != (cause == Policy::Failure::Network) || reset != rejoin ||
        restart != (cause == Policy::Failure::Memory)) return false;
    policy.healthy();
    if (policy.failed(0, cause) != Policy::Action::None) return false;
  }
  return true;
}

int main() {
  Entropy entropy;
  {
    TlsPeer peer;
    ArduinoFlovaLink link(peer, entropy);
    assert(link.configure("tls://device.example:9444", "00112233-4455-6677-8899-aabbccddeeff",
                          "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA") && link.begin());
    link.setConnectionAllowed(true);
    link.poll();
    link.poll();
    peer.sendFrame(0, flova_link_vector_auth_ok);
    link.poll();
    assert(link.connected());
    // While accepting OTA the client does not poll application frames.
    // A partially written previous frame still needs cooperative progress.
    peer.writeTicks = 2;
    FlovaLinkOtaReport report = {};
    report.messageId = 42;
    report.installId.present = true;
    report.status = FlovaLinkResultStatus::Accepted;
    strcpy(report.errorCode, "ok");
    assert(!link.publishOtaReport(report));
    assert(link.publishOtaReport(report));
    assert(peer.lastFrame(0x14).messageId == 42);
  }
  assert(verifyProlongedFailure());
  assert(verifyStationRetry());
  assert(verifyAllocationRecovery(entropy));
  assert(verifyHeartbeatAcrossReconnect(entropy));
  assert(verifyRuntimeRecovery(entropy));
  assert(verifyComposedBootstrapPhases(entropy));
  nowMs = 0;
  {
    TlsPeer peer;
    ArduinoDeviceLink link(peer, entropy);
    unsigned installs = 0;
    link.settingsContext = &installs;
    link.settingsHandler = [](void* context, const flova::link::FrameView& frame) {
      if (frame.messageId != 71) return FlovaSettingsResult::Rejected;
      ++*static_cast<unsigned*>(context);
      return FlovaSettingsResult::Applied;
    };
    authenticate(peer, link);
    peer.sendFrame(72, flova_link_vector_settings);
    tick(link);
    assert(installs == 0 && peer.lastFrame(0x33).messageId == 72 && link.connected());
    peer.sendFrame(71, flova_link_vector_settings);
    tick(link);
    assert(installs == 1 && peer.lastFrame(0x32).messageId == 71 && link.connected());
    link.settingsContext = &peer;
    link.settingsHandler = [](void* context, const flova::link::FrameView&) {
      static_cast<TlsPeer*>(context)->failWrite = true;
      return FlovaSettingsResult::Applied;
    };
    peer.sendFrame(71, flova_link_vector_settings);
    tick(link);
    assert(!link.connected());
  }
  {
    TlsPeer peer;
    ArduinoDeviceLink link(peer, entropy);
    FlovaLinkLogEvent event = {73, 42, 2, "temperature_high", "Above 80 C"};
    assert(!link.publishLogEvent(event));
    authenticate(peer, link);
    assert(link.publishLogEvent(event));
    const auto frame = peer.lastFrame(0x1a);
    flova::link::Reader r(frame);
    char code[33], text[97];
    assert(frame.messageId == 73 && r.expect(4) && r.expect(42) && r.expect(2));
    assert(r.text(code) && r.text(text) && r.done());
    assert(!strcmp(code, event.code) && !strcmp(text, event.message));
  }
  {
    TlsPeer peer; ArduinoDeviceLink link(peer, entropy);
    link.streamKeys([](void*, size_t, char* key, size_t) { strcpy(key, "temp"); return true; }, nullptr);
    authenticate(peer, link);
    assert(link.connected());
    std::string large(480, 'x');
    FlovaLinkCommandResult stale = {};
    stale.messageId = 93;
    stale.datastreamId = 37;
    stale.duplicate = true;
    stale.commandId.present = stale.correlationId.present = true;
    stale.value.kind = FlovaLinkValueKind::Text;
    stale.value.data.text = {large.data(), large.size()};
    assert(link.publishCommandResult(stale));
    flova::link::Reader rejected(peer.lastFrame(0x12));
    FlovaLinkId id = {};
    char staleKey[49], reason[49];
    assert(rejected.expect(7) && rejected.id(id) && rejected.text(staleKey) && rejected.expect(4));
    assert(rejected.text(reason) && !strcmp(reason, "result_too_large"));
    FlovaLinkStateBatch batch = {};
    batch.messageId = 77;
    batch.count = 1;
    batch.readings[0].datastreamId = 37;
    batch.readings[0].value.kind = FlovaLinkValueKind::Int64;
    batch.readings[0].value.data.integer = 24;
    assert(link.publishState(batch));
    tick(link);
    const auto frame = peer.lastFrame(0x11);
    flova::link::Reader r(frame);
    char key[49];
    FlovaLinkValue v = {};
    assert(frame.messageId == 77 && r.expect(1) && r.expect(1) && r.expect(4));
    assert(r.text(key) && !strcmp(key, "temp") && r.scalar(v) && r.expect(0) && r.done());
    assert(v.kind == FlovaLinkValueKind::Int64 && v.data.integer == 24);
  }
  {
    TlsPeer peer; ArduinoDeviceLink link(peer, entropy);
    link.setCallback(received); commands = 0;
    authenticate(peer, link);
    link.streamKeys([](void*, size_t, char* key, size_t) { strcpy(key, "relay"); return true; }, nullptr);
    peer.writeTicks = 8;
    for (unsigned i = 0; i < 3; ++i) peer.sendFrame(42 + i, flova_link_vector_command);
    tick(link); tick(link);
    assert(link.connected() && commands == 3);
  }
  {
    TlsPeer peer; ArduinoDeviceLink link(peer, entropy);
    assert(!link.configure("wss://device.example/link"));
    assert(!link.configure("mqtt://mqtt.example:1883"));
    assert(!link.configure("tls://device.example:9444/arbitrary"));
    assert(link.configure("tls://device.example:9444"));
    assert(link.connectBootstrap("ttttttttttttttttttttttttttttttttttttttttttt", "esp8266-test",
                                 "universal_esp8266", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));
    tick(link); assert(link.connected()); assert(peer.lastFrame(6).messageId == 0);
    FlovaLinkLifecycleReport report = {};
    report.code = 1;
    report.messageId = 1;
    assert(!link.publishLifecycle(report));
    link.beginDrain(); tick(link); assert(link.drainComplete() && !link.drainFailed());
  }
  {
    TlsPeer peer; ArduinoDeviceLink link(peer, entropy);
    assert(!link.configure("mqtts://other.example:8883"));
    authenticate(peer, link);
    peer.sendFrame(65536, flova_link_vector_ingestion_ack);
    auto bytes = peer.incoming;
    peer.incoming.clear();
    for (uint8_t byte : bytes) {
      peer.incoming.push_back(byte);
      link.loop();
      assert(link.connected());
    }
    peer.feed({0x11, 3, 1, 245}); // 501-byte payload is impossible
    link.loop();
    assert(!link.connected());
  }
  {
    // Regression: bootstrap rejects AUTH_OK (0x02) and fails immediately on malformed 0x07/0x08.
    TlsPeer peer; ArduinoDeviceLink link(peer, entropy);
    assert(link.configure("tls://device.example:9444"));
    assert(link.connectBootstrap("ttttttttttttttttttttttttttttttttttttttttttt", "esp8266-test",
                                 "universal_esp8266", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));
    tick(link);
    peer.feed({0x02, 3, 0, 1, 0, 0, 0, 0, 0});
    link.loop();
    assert(!link.connected());
    char error[48] = {};
    assert(link.takeBootstrapError(error, sizeof(error)));
    assert(strcmp(error, "bootstrap_unexpected_auth_ok") == 0);

    assert(link.connectBootstrap("ttttttttttttttttttttttttttttttttttttttttttt", "esp8266-test",
                                 "universal_esp8266", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));
    tick(link);
    peer.feed({0x08, 3, 0, 1, 0, 0, 0, 0, 0}); // malformed bootstrap error frame
    link.loop();
    assert(!link.connected());
    assert(link.takeBootstrapError(error, sizeof(error)));
    assert(strcmp(error, "bootstrap_error_decode_failed") == 0);
  }
  {
    // Pass 2: drain at exact 5000ms boundary succeeds when write already completed.
    TlsPeer peer; ArduinoDeviceLink link(peer, entropy);
    authenticate(peer, link);
    link.beginDrain();
    nowMs += 5000;
    link.loop();
    assert(link.drainComplete() && !link.drainFailed());
  }
  {
    // Pass 2: empty/invalid-UTF-8 errorCode falls back cleanly instead of failing encode.
    TlsPeer peer; ArduinoDeviceLink link(peer, entropy);
    authenticate(peer, link);
    FlovaLinkCommandResult res = {};
    res.messageId = 10;
    res.commandId.present = true;
    res.commandId.bytes[0] = 1;
    res.datastreamId = 0;
    strcpy(res.unresolvedKey, "missing");
    res.status = FlovaLinkResultStatus::Rejected;
    res.errorCode[0] = 0;
    peer.frames.clear();
    assert(link.publishCommandResult(res));
    assert(!peer.frames.empty());
  }
  {
    // End-to-end 0x30 factory_reset command -> 0x12 command_result with Bool(true).
    TlsPeer peer;
    ArduinoFlovaLink link(peer, entropy);
    struct MemStorage final : public flova::Storage {
      bool read(const char*, void*, size_t) override { return false; }
      bool write(const char*, const void*, size_t) override { return true; }
      bool remove(const char*) override { return true; }
      bool clear() override { return true; }
    } storage;
    struct FixedClock final : public flova::Clock {
      uint64_t milliseconds() const override { return nowMs; }
      bool utcValid() const override { return true; }
      uint64_t utcMilliseconds() const override { return 1799999999000ULL; }
    } clock;
    struct NullLogger final : public flova::Logger {
      void log(const char*) override {}
    } logger;
    flova::Device device(link, storage, clock, logger);
    static int frCalls = 0;
    frCalls = 0;
    device.setFactoryResetHandler([](void*, const char*) {
      ++frCalls;
      return flova::WriteResult::accept();
    }, nullptr);
    assert(link.configure("tls://device.example:9444",
                          "00112233-4455-6677-8899-aabbccddeeff",
                          "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));
    link.setConnectionAllowed(true);
    assert(device.begin());
    for (int i = 0; i < 4; ++i) device.run();
    peer.sendFrame(0, flova_link_vector_auth_ok);
    for (int i = 0; i < 4; ++i) device.run();
    assert(link.connected());
    peer.frames.clear();
    peer.sendFrame(15, flova_link_vector_factory_reset);
    for (int i = 0; i < 4; ++i) device.run();
    assert(frCalls == 1 && device.commandResultsPending());
    flova::link::Reader r(peer.lastFrame(0x12));
    FlovaLinkId cmdId = {}, corrId = {};
    char key[49] = {};
    FlovaLinkValue v = {};
    assert(r.expect(7) && r.id(cmdId) && cmdId.present &&
           r.text(key) && !strcmp(key, "__flova.factory_reset") &&
           r.expect(0) && r.scalar(v) &&
           v.kind == FlovaLinkValueKind::Bool && v.data.boolean == true &&
           r.expect(0) && r.id(corrId) && corrId.present && r.done());
  }
}
