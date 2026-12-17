#include <assert.h>
#include <map>
#include <string>
#include <vector>
#include <string.h>
#include <FlovaDatastreamHelpers.h>
#include <FlovaDevice.h>
#include <FlovaFactoryResetGesture.h>
#include <FlovaProvisioning.h>
#include <FlovaScheduler.h>

class TestLink : public flova::Link {
 public:
  bool online = true; int sends = 0, stateSends = 0, errorSends = 0; double stateValues[64]; flova::Message last, lastError, lastResult; flova::MessageReceiver receiver = 0; void* context = 0;
  bool begin() override { return true; }
  bool connected() const override { return online; }
  uint32_t epoch = 1;
  bool send(const flova::Message& message) override { sends++; last = message; if (message.kind == flova::MessageKind::Acknowledgement || message.kind == flova::MessageKind::Error) lastResult = message; if (message.kind == flova::MessageKind::StateUpdate) { if (message.value.type == flova::ValueType::Float) stateValues[stateSends] = message.value.scalar.floating; stateSends++; } if (message.kind == flova::MessageKind::Error) { errorSends++; lastError = message; } return online; }
  void poll() override {}
  void setReceiver(flova::MessageReceiver callback, void* value) override { receiver = callback; context = value; }
  uint32_t messageNonce() const override { return 0x12345678UL; }
  void inject(const flova::Message& message) { receiver(context, message); }
  void acknowledge(uint64_t messageId) {
    flova::Message message;
    message.kind = flova::MessageKind::Acknowledgement;
    message.messageId = messageId;
    inject(message);
  }
};
class TestStorage : public flova::Storage { public:
  std::map<std::string, std::vector<uint8_t>> records;
  std::map<std::string, unsigned> reads, writes, removals;
  bool failWrites = false;
  bool read(const char* key, void* out, size_t size) override {
    ++reads[key];
    auto found = records.find(key);
    if (found == records.end() || found->second.size() != size) return false;
    memcpy(out, found->second.data(), size); return true;
  }
  bool write(const char* key, const void* data, size_t size) override {
    ++writes[key];
    if (failWrites) return false;
    const auto* bytes = static_cast<const uint8_t*>(data);
    records[key] = std::vector<uint8_t>(bytes, bytes + size); return true;
  }
  bool remove(const char* key) override { ++removals[key]; records.erase(key); return true; } flova::StorageInfo capabilities() const override { flova::StorageInfo value; value.usableBytes = 65536; value.availableBytes = 65536; value.persistent = true; return value; } };
class TestClock : public flova::Clock { public: uint64_t now = 1, utc = 0; uint64_t milliseconds() const override { return now; } bool utcValid() const override { return utc != 0; } uint64_t utcMilliseconds() const override { return utc + now; } void setUtc(uint64_t value, uint64_t) override { utc = value - now; } };
class TestLogger : public flova::Logger { public: void log(const char*) override {} };

static int writes;
static int factoryResets;
static flova::WriteResult requestFactoryReset(void*, const char*) { factoryResets++; return flova::WriteResult::accept(); }
static int numericWrites;
static int voidWrites;
static bool reject;
static bool noChange;
static flova::WriteResult writeRelay(bool) { writes++; return reject ? flova::WriteResult::reject("safety_lock") : noChange ? flova::WriteResult::noChange() : flova::WriteResult::accept(); }
static flova::WriteResult writeSetpoint(double) { numericWrites++; return flova::WriteResult::accept(); }
  static void writeCounter(int64_t) { voidWrites++; }

class SessionStorage : public flova::Storage { public: flova::ProvisioningSession session; bool present = false; bool read(const char* key, void* out, size_t size) override { if (!present || strcmp(key, "session") || size != sizeof(session)) return false; memcpy(out, &session, size); return true; } bool write(const char* key, const void* value, size_t size) override { if (!strcmp(key, "session") && size == sizeof(session)) { memcpy(&session, value, size); present = true; } return true; } bool remove(const char*) override { return true; } };
class TestBootstrap : public flova::LinkBootstrapClient { public: bool beginBootstrap(const flova::ProvisioningRequest&) override { return true; } flova::ProvisioningPoll poll(flova::ProvisioningSession& out) override { out.schemaVersion = 1; flova::Value::copy(out.deviceId, "device-1"); flova::Value::copy(out.linkUrl, "tls://device.example:9444"); flova::Value::copy(out.secret, "device-secret"); out.serverUtcMs = 100000; return flova::ProvisioningPoll::Complete; } };
class TestWallClock : public flova::WallClock { public: bool valid = false; flova::LocalTime now = {2026, 7, 15, 3, 20, 0}; bool synchronized() const override { return valid; } bool localTime(const char*, flova::LocalTime& out) const override { out = now; return true; } };
static int scheduledRuns;
static void scheduledWrite() { scheduledRuns++; }
static void verifyCallbackBinding() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  auto relay = device.datastream<bool>("relay");
  int calls = 0;
  assert(relay.tryOnWrite(+[](bool) { return flova::reject("blocked"); }));
  assert(!relay.write(true).accepted() && !relay.hasValue());
  assert(relay.tryOnWrite(+[](void* c, bool) { ++*static_cast<int*>(c); }, &calls));
  assert(relay.write(true).accepted() && calls == 1);
}

static void verifyLocalTimers() {
  TestWallClock clock;
  flova::Scheduler scheduler(clock);
  const int before = scheduledRuns;
  assert(!scheduler.daily(24, 0, "UTC0", scheduledWrite));
  assert(!scheduler.daily(20, 60, "UTC0", scheduledWrite));
  assert(!scheduler.daily(20, 0, "", scheduledWrite));
  assert(!scheduler.daily(20, 0, "UTC0", scheduledWrite, 0x80));
  assert(scheduler.daily(20, 0, "UTC0", scheduledWrite));
  scheduler.run(); assert(scheduledRuns == before);
  clock.valid = true;
  scheduler.run(); scheduler.run(); assert(scheduledRuns == before + 1);
  clock.now.day++; clock.now.minute = 1;
  scheduler.run(); assert(scheduledRuns == before + 1); // no catch-up
  clock.now.day++; clock.now.minute = 0;
  scheduler.run(); assert(scheduledRuns == before + 2);
  clock.now.day -= 2;
  scheduler.run(); assert(scheduledRuns == before + 2); // clock correction
  flova::Scheduler reset(clock);
  reset.run(); assert(scheduledRuns == before + 2); // no persisted entries
  for (size_t i = 1; i < flova::Scheduler::kCapacity; ++i)
    assert(scheduler.daily(21, 0, "UTC0", scheduledWrite));
  assert(!scheduler.daily(21, 0, "UTC0", scheduledWrite));
  scheduledRuns = before;
}

static void verifyFullCapacityAndIntegerSafety() {
  TestLink link;
  TestStorage storage;
  TestClock clock;
  TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  char key[49] = {};
  char value[257] = {};
  memset(value, 'v', sizeof(value) - 1);
  for (unsigned i = 0; i < 64; ++i) {
    memset(key, 'k', 48);
    key[0] = 'A' + i / 26; key[1] = 'a' + i % 26;
    auto stream = device.datastream<flova::Text>(key);
    assert(stream.report(flova::Text(value)).accepted());
    assert(strcmp(stream.value().c_str(), value) == 0);
  }
  assert(device.datastreamCount() == 64 && device.begin());
  assert(!device.datastream<bool>("overflow").write(true).accepted());
  device.run();
  assert(device.datastreamCount() == 64);

  flova::Device numeric(link, storage, clock, logger);
  auto integer = numeric.datastream<int64_t>("integer");
  auto humidityLimit = numeric.setting<float>("humidity_limit", 60.0f);
  assert(humidityLimit.valid() && humidityLimit.hasValue() && humidityLimit.value() == 60.0f);
  integer.onWrite(+[](int64_t) { return flova::accept(); });
  assert(numeric.begin());
  assert(integer.write(INT64_MAX).accepted() && integer.value() == INT64_MAX);
  assert(integer.write(INT64_MIN).accepted() && integer.value() == INT64_MIN);
}

static void verifyCustomCodeHelpers() {
  TestLink link;
  TestStorage storage;
  TestClock clock;
  TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  auto relay = FLOVA_DATASTREAM(device, bool, "relay");
  auto status = FLOVA_DATASTREAM(device, flova::Text, "status");

  FLOVA_ON_WRITE(relay, writeRelay);
  assert(device.begin());
  assert(!FLOVA_HAS_VALUE(relay));
  assert(FLOVA_WRITE(relay, true).accepted());
  assert(FLOVA_HAS_VALUE(relay));
  assert(FLOVA_READ(relay));
  assert(FLOVA_REPORT(status, flova::Text("ready")).accepted());
  assert(strcmp(FLOVA_READ(status).c_str(), "ready") == 0);
}

static void verifyCommandLedger() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  auto relay = device.datastream<bool>("relay"); relay.onWrite(writeRelay);
  assert(device.begin());
  flova::Message command;
  command.kind = flova::MessageKind::WriteRequest;
  command.datastreamId = 1; command.value = flova::Value::from(true);
  strcpy(command.commandId, "rejected");
  reject = true;
  const int before = writes;
  link.inject(command);
  const uint64_t rejectedId = link.lastResult.messageId;
  assert(writes == before + 1 && link.lastResult.kind == flova::MessageKind::Error);
  reject = false;
  link.acknowledge(rejectedId);
  // More than four other commands must not erase a retained outcome.
  for (unsigned i = 0; i < 6; ++i) {
    snprintf(command.commandId, sizeof(command.commandId), "other-%u", i);
    command.value = flova::Value::from((i % 2) == 0);
    link.inject(command); link.acknowledge(link.lastResult.messageId);
  }
  const int after = writes;
  strcpy(command.commandId, "rejected"); command.value = flova::Value::from(true);
  link.inject(command);
  assert(writes == after && link.lastResult.messageId == rejectedId);
  assert(link.lastResult.kind == flova::MessageKind::Error && !strcmp(link.lastResult.reason, "safety_lock"));
  strcpy(command.commandId, "versioned"); command.revision = 10;
  link.inject(command); link.acknowledge(link.lastResult.messageId);
  const int fencedWrites = writes;
  strcpy(command.commandId, "older-version"); command.revision = 9;
  command.value = flova::Value::from(false); link.inject(command);
  assert(writes == fencedWrites && link.lastResult.resultStatus == 2);
  command.revision = 0;

  TestStorage fullStorage; TestLink fullLink;
  flova::Device full(fullLink, fullStorage, clock, logger);
  full.datastream<bool>("relay").onWrite(writeRelay); assert(full.begin());
  for (unsigned i = 0; i < FLOVA_COMMAND_DEDUP_CAPACITY; ++i) {
    snprintf(command.commandId, sizeof(command.commandId), "pending-%u", i);
    command.value = flova::Value::from((i % 2) == 0); fullLink.inject(command);
  }
  const int saturated = writes;
  strcpy(command.commandId, "overflow"); fullLink.inject(command);
  assert(writes == saturated && full.diagnostics().queueOverflow == 1);
  assert(fullLink.lastResult.kind == flova::MessageKind::Error);
  fullLink.acknowledge(fullLink.lastResult.messageId); // Best effort failure has no ledger slot.

  TestStorage failedStorage; failedStorage.failWrites = true; TestLink failedLink;
  flova::Device failed(failedLink, failedStorage, clock, logger);
  failed.datastream<bool>("relay").onWrite(writeRelay); assert(failed.begin());
  failedLink.inject(command);
  assert(writes == saturated + 1 && failedLink.lastResult.kind == flova::MessageKind::Acknowledgement);
}

static bool verifyRamCommands() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  auto relay = device.datastream<bool>("relay");
  relay.onWrite(writeRelay);
  if (!device.begin()) return false;
  flova::Message command;
  command.kind = flova::MessageKind::WriteRequest;
  command.datastreamId = 1;
  command.value = flova::Value::from(true);
  strcpy(command.commandId, "toggle");
  const int before = writes;
  link.inject(command);
  const uint64_t id = link.lastResult.messageId;
  if (link.stateSends || relay.snapshot().dirty || !relay.value() ||
      !link.lastResult.value.scalar.boolean) return false;
  link.online = false; device.run();
  clock.now += 6000;
  link.online = true; device.run();
  if (!device.commandResultPending("toggle") || link.lastResult.messageId != id) return false;
  link.acknowledge(id);
  command.value = flova::Value::from(false);
  link.inject(command);
  if (writes != before + 1 || link.lastResult.messageId != id || device.commandResultsPending()) return false;
  if (!relay.write(false).accepted() || link.stateSends != 1) return false;
  TestLink fresh;
  flova::Device reboot(fresh, storage, clock, logger);
  reboot.datastream<bool>("relay").onWrite(writeRelay);
  if (!reboot.begin()) return false;
  fresh.inject(command);
  return writes == before + 3 && storage.writes.empty() && storage.reads.empty() && storage.removals.empty();
}

static void verifyFiniteSafetyAndRestore() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  assert(!device.setting<double>("invalid", NAN).valid());
  auto setpoint = device.datastream<double>("setpoint");
  setpoint.onWrite(writeSetpoint);
  assert(device.begin());
  assert(setpoint.write(90).accepted());
  const int before = numericWrites;
  const uint32_t revision = setpoint.snapshot().revision;
  assert(!setpoint.write(NAN).accepted() && !setpoint.write(INFINITY).accepted());
  assert(!setpoint.report(NAN).accepted() && setpoint.snapshot().revision == revision);
  assert(numericWrites == before);
}

static void verifyFlowControlBoundary() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  auto sample = device.datastream<double>("sample"); assert(device.begin());
  flova::Message control; control.kind = flova::MessageKind::FlowControl; control.retryAfterMs = 1000;
  link.inject(control); const int sent = link.stateSends;
  assert(sample.report(1).accepted()); device.run(); assert(link.stateSends == sent);
  clock.now += 1000; device.run(); assert(link.stateSends == sent + 1);
}

static void verifyLateSensor() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  assert(device.begin() && device.ready());
  auto sample = device.datastream<double>("temperature");
  assert(sample.report(21.5).accepted());
  assert(link.last.kind == flova::MessageKind::StateUpdate);
  assert(link.stateSends == 1);
  assert(link.last.datastreamId == 1 && link.last.value.scalar.number == 21.5);
}

static void verifyTerminalResultRejection() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  device.datastream<bool>("relay").onWrite(writeRelay);
  assert(device.begin());
  flova::Message request;
  request.kind = flova::MessageKind::WriteRequest;
  request.datastreamId = 1;
  request.value = flova::Value::from(true);
  for (unsigned i = 0; i < FLOVA_COMMAND_DEDUP_CAPACITY + 2; ++i) {
    snprintf(request.commandId, sizeof(request.commandId), "terminal-%u", i);
    request.revision = i + 1;
    link.inject(request);
    assert(device.commandResultPending(request.commandId));
    flova::Message rejected;
    rejected.kind = flova::MessageKind::Rejection;
    rejected.messageId = link.lastResult.messageId;
    link.inject(rejected);
    assert(!device.commandResultPending(request.commandId));
  }
  const int before = writes;
  link.inject(request);
  assert(writes == before && !device.commandResultPending(request.commandId));
  TestLink restoredLink;
  flova::Device restored(restoredLink, storage, clock, logger);
  restored.datastream<bool>("relay").onWrite(writeRelay);
  assert(restored.begin() && !restored.commandResultPending(request.commandId));
  restoredLink.inject(request);
  assert(writes == before + 1);
}

static void verifyBusyResultRetry() {
  struct BusyOnce : TestLink {
    int attempts = 0;
    bool send(const flova::Message& m) override {
      return TestLink::send(m) && (m.kind != flova::MessageKind::Acknowledgement || ++attempts > 1);
    }
  } link;
  TestStorage storage; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  device.datastream<bool>("relay").onWrite(writeRelay);
  assert(device.begin());
  flova::Message request;
  request.kind = flova::MessageKind::WriteRequest;
  request.datastreamId = 1; request.value = flova::Value::from(true);
  flova::Value::copy(request.commandId, "busy-result");
  const int before = writes;
  link.inject(request);
  const auto id = link.lastResult.messageId;
  clock.now += 49; device.run();
  assert(link.attempts == 1);
  ++clock.now; device.run();
  assert(link.attempts == 2 && link.lastResult.messageId == id);
  clock.now += 4999; device.run();
  assert(link.attempts == 2);
  ++clock.now; link.inject(request); device.run();
  assert(link.attempts == 3 && writes == before + 1);
  link.acknowledge(id);
  clock.now += 5000; device.run();
  assert(link.attempts == 3 && !device.commandResultPending(request.commandId));
  link.attempts = 0;
  link.inject(request); // A settled duplicate also encounters a busy transport.
  clock.now += 50; device.run();
  assert(link.attempts == 2 && link.lastResult.messageId == id && writes == before + 1);
  link.acknowledge(id);
}

static void verifyResultFlowControl() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  device.datastream<bool>("relay").onWrite(writeRelay);
  assert(device.begin());
  flova::Message request;
  request.kind = flova::MessageKind::WriteRequest;
  request.datastreamId = 1; request.value = flova::Value::from(true);
  flova::Value::copy(request.commandId, "backoff-result");
  link.inject(request);
  const uint64_t resultId = link.lastResult.messageId;
  flova::Message control;
  control.kind = flova::MessageKind::FlowControl;
  control.messageId = resultId; control.retryAfterMs = 60000;
  link.inject(control);
  const int before = link.sends - link.stateSends;
  clock.utc = 100000;
  clock.now += 5001; device.run(); link.inject(request);
  assert(link.sends - link.stateSends == before);
  clock.now += 55000; device.run();
  assert(link.sends - link.stateSends > before && link.lastResult.messageId == resultId);
}

static void verifyClockBoundaries() {
  TestClock clock;
  TestLogger logger;
  TestLink link;
  TestStorage storage;
  flova::Device device(link, storage, clock, logger);
  clock.now = 0;
  assert(device.begin());
  device.run();
  device.run();
  assert(link.sends == 1 && link.last.kind == flova::MessageKind::TimeRequest);
  flova::Message reply;
  reply.kind = flova::MessageKind::TimeResponse;
  flova::Value::copy(reply.commandId, link.last.commandId);
  reply.timestamp = UINT64_MAX;
  clock.now = 10;
  link.inject(reply);
  assert(!clock.utcValid() && device.diagnostics().clockSyncFailures == 1);
  device.run();
  reply.timestamp = 100000;
  link.inject(reply);  // prior correlation ID
  assert(!clock.utcValid());
  flova::Value::copy(reply.commandId, link.last.commandId);
  clock.now += 30001;
  link.inject(reply);
  assert(!clock.utcValid() && device.diagnostics().clockSyncFailures == 2);
  device.run();
  flova::Value::copy(reply.commandId, link.last.commandId);
  clock.now += 20;
  link.inject(reply);
  assert(clock.utcMilliseconds() == 100010);
}

int main() {
  verifyClockBoundaries();
  assert(verifyRamCommands());
  verifyCommandLedger();
  verifyFiniteSafetyAndRestore();
  verifyFlowControlBoundary();
  verifyTerminalResultRejection();
  verifyBusyResultRetry();
  verifyResultFlowControl();
  verifyLateSensor();
  writes = numericWrites = 0;
  verifyCallbackBinding();
  verifyLocalTimers();
  flova::RgbColor rgb = {0, 0, 0};
  assert(flova::parseRgbHex(flova::Text("#fF8000"), rgb));
  assert(rgb.r == 255 && rgb.g == 128 && rgb.b == 0);
  assert(strcmp(flova::formatRgbHex(rgb).c_str(), "#FF8000") == 0);
  assert(!flova::parseRgbHex(flova::Text("#GG8000"), rgb));
  assert(!flova::parseRgbHex(flova::Text("#12345"), rgb));
  assert(!flova::parseRgbHex(flova::Text("#1234567"), rgb));
  assert(!flova::parseRgbHex(flova::Text("1234567"), rgb));
  verifyFullCapacityAndIntegerSafety();
  verifyCustomCodeHelpers();
  FlovaFactoryResetGesture resetGesture;
  resetGesture.configure();
  uint32_t gestureNow = 100;
  assert(resetGesture.update(false, gestureNow) == FlovaFactoryResetGesture::None);
  gestureNow += 500;
  assert(resetGesture.update(false, gestureNow) == FlovaFactoryResetGesture::Armed);
  for (int tap = 0; tap < 3; tap++) {
    gestureNow += 10; resetGesture.update(true, gestureNow);
    gestureNow += 50; resetGesture.update(true, gestureNow);
    gestureNow += 10; resetGesture.update(false, gestureNow);
    gestureNow += 50;
    assert(resetGesture.update(false, gestureNow) == FlovaFactoryResetGesture::TapAccepted);
  }
  gestureNow += 10; resetGesture.update(true, gestureNow);
  gestureNow += 50;
  assert(resetGesture.update(true, gestureNow) == FlovaFactoryResetGesture::HoldStarted);
  gestureNow += 10000;
  assert(resetGesture.update(true, gestureNow) == FlovaFactoryResetGesture::ReleaseRequested);
  gestureNow += 10; resetGesture.update(false, gestureNow);
  gestureNow += 50;
  assert(resetGesture.update(false, gestureNow) == FlovaFactoryResetGesture::Confirmed);

  FlovaFactoryResetGesture stuckGesture;
  stuckGesture.configure();
  assert(stuckGesture.update(true, 100) == FlovaFactoryResetGesture::None);
  assert(stuckGesture.update(true, 60100) == FlovaFactoryResetGesture::WindowClosed);

  FlovaFactoryResetGesture holdGesture;
  holdGesture.configure(3000, FlovaFactoryResetGesture::Hold, 1, 0, 20, false);
  uint32_t holdNow = 100;
  holdGesture.update(false, holdNow);
  holdNow += 500;
  assert(holdGesture.update(false, holdNow) == FlovaFactoryResetGesture::Armed);
  holdNow += 20;
  holdGesture.update(true, holdNow);
  holdNow += 20;
  assert(holdGesture.update(true, holdNow) == FlovaFactoryResetGesture::HoldStarted);
  holdNow += 3000;
  assert(holdGesture.update(true, holdNow) == FlovaFactoryResetGesture::Confirmed);

  FlovaFactoryResetGesture wrapGesture;
  wrapGesture.configure();
  uint32_t wrapNow = 0xFFFFFF00UL;
  wrapGesture.update(false, wrapNow);
  wrapNow += 500;
  assert(wrapGesture.update(false, wrapNow) == FlovaFactoryResetGesture::Armed);


  TestLink link; TestStorage storage; TestClock clock; TestLogger logger; flova::Device device(link, storage, clock, logger);
  flova::Datastream<bool> relay = device.datastream<bool>("relay");
  flova::Datastream<float> temperature = device.datastream<float>("temperature");
  flova::Datastream<double> setpoint = device.datastream<double>("setpoint");
  flova::Datastream<int64_t> counter = device.datastream<int64_t>("counter");
  flova::Datastream<flova::Text> status = device.datastream<flova::Text>("status");
  setpoint.onWrite(writeSetpoint);
  counter.onWrite(writeCounter);
  relay.onWrite(writeRelay);
  assert(temperature.report(31.5f).accepted() && link.sends == 0);
  assert(device.begin());
  assert(relay.valid() && counter.valid());

  device.setFactoryResetHandler(requestFactoryReset, nullptr);
  flova::Message resetCommand;
  resetCommand.kind = flova::MessageKind::WriteRequest;
  resetCommand.datastreamId = FLOVA_FACTORY_RESET_DATASTREAM_ID;
  resetCommand.value = flova::Value::from(true);
  flova::Value::copy(resetCommand.commandId, "factory-reset-1");
  link.inject(resetCommand);
  assert(factoryResets == 1 && device.commandResultPending("factory-reset-1"));
  device.run();
  assert(link.lastResult.kind == flova::MessageKind::Acknowledgement);
  link.acknowledge(link.lastResult.messageId);
  assert(!device.commandResultPending("factory-reset-1"));

  assert(temperature.hasValue() && temperature.value() == 31.5f);
  assert(counter.write(INT64_MAX).accepted() && counter.value() == INT64_MAX && voidWrites == 1);
  assert(status.report("ready").accepted() && !strcmp(status.value().c_str(), "ready"));
  char longText[1025]; memset(longText, 'x', sizeof(longText)); longText[sizeof(longText) - 1] = 0;
  assert(status.report(longText).accepted());
  auto saved = status.value();
  longText[0] = 'y';
  assert(status.report("next").accepted());
  assert(saved.size() == 1024 && saved.c_str()[0] == 'x');
  assert(relay.write(false).accepted()); reject = true; assert(!relay.write(true).accepted() && relay.value() == false);
  reject = false; noChange = true; assert(relay.write(true).accepted() && relay.value()); noChange = false; assert(relay.write(false).accepted());

  flova::Message command; command.kind = flova::MessageKind::WriteRequest; command.datastreamId = 1; flova::Value::copy(command.commandId, "cmd-1"); command.value = flova::Value::from(true); command.revision = 1; command.origin = flova::Origin::UserCommand;
  int before = writes; link.inject(command); assert(writes == before + 1 && relay.value()); assert(link.last.kind == flova::MessageKind::Acknowledgement);
  link.inject(command); assert(writes == before + 1);  // stale retry is acknowledged without hardware.
  command.revision = 0; link.inject(command); assert(writes == before + 1);  // command ID also deduplicates imperative writes.
  command.datastreamId = 99; flova::Value::copy(command.commandId, "cmd-2"); link.inject(command); assert(link.last.kind == flova::MessageKind::Error && strcmp(link.last.reason, "unknown_datastream") == 0);
  command.datastreamId = 1; command.revision = 2; command.value = flova::Value::from(1.0f); flova::Value::copy(command.commandId, "cmd-wrong-type"); link.inject(command); assert(writes == before + 1 && link.last.kind == flova::MessageKind::Error && strcmp(link.last.reason, "type_mismatch") == 0);

  link.online = false;
  assert(!temperature.report(5.0f).accepted() && temperature.value() == 31.5f);
  assert(relay.write(false).accepted() && !relay.value());
  link.online = true;
  clock.now += 5000;
  device.run();
  flova::Message time; time.kind = flova::MessageKind::TimeResponse; time.timestamp = 200000; flova::Value::copy(time.commandId, "time-1"); link.inject(time); assert(clock.utcValid());

  assert(setpoint.write(15).accepted() && numericWrites == 1);
  flova::Message expired = command; expired.datastreamId = 1; expired.value = flova::Value::from(true); expired.expiresAtUtcMs = clock.utcMilliseconds() - 1; flova::Value::copy(expired.commandId, "cmd-expired"); link.inject(expired); assert(link.last.kind == flova::MessageKind::Error && strcmp(link.last.reason, "command_expired") == 0);

  SessionStorage sessionStorage; TestBootstrap bootstrap; flova::Provisioner provisioner(bootstrap, sessionStorage, clock); flova::ProvisioningRequest request; flova::Value::copy(request.engineUrl, "https://device.example"); flova::Value::copy(request.token, "one-time-token"); flova::Value::copy(request.hardwareId, "stm32-123"); assert(provisioner.begin(request)); provisioner.run(); flova::ProvisioningSession restored; assert(provisioner.status() == flova::ProvisioningStatus::Ready && provisioner.load(restored) && !strcmp(restored.deviceId, "device-1") && clock.utcValid());
  TestWallClock wallClock; flova::Scheduler scheduler(wallClock); assert(scheduler.daily(20, 0, "IRST-3:30", scheduledWrite)); scheduler.run(); assert(scheduledRuns == 0); wallClock.valid = true; scheduler.run(); scheduler.run(); assert(scheduledRuns == 1); wallClock.now.day++; scheduler.run(); assert(scheduledRuns == 2);

  return 0;
}
