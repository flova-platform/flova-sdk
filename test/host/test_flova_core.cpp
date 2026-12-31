#include <assert.h>
#include <limits>
#include <map>
#include <string>
#include <vector>
#include <string.h>
#include <FlovaDatastreamHelpers.h>
#include <FlovaDevice.h>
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
  auto overflowLocation = FLOVA_LOCATION(device, "GPS");
  assert(!overflowLocation.valid());
  assert(!overflowLocation.report(0, 0).accepted());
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

static void verifyLocation() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  auto location = FLOVA_LOCATION(device, "GPS");
  assert(location.valid() && device.begin());
  assert(device.datastreamCount() == 1);

  auto check = [&](double latitude, double longitude, const char* expected) {
    const int before = link.stateSends;
    assert(location.report(latitude, longitude).accepted());
    assert(link.stateSends == before + 1);
    assert(link.last.kind == flova::MessageKind::StateUpdate);
    assert(link.last.value.type == flova::ValueType::Text);
    assert(strcmp(link.last.value.text.c_str(), expected) == 0);
    link.acknowledge(link.last.messageId);
  };
  check(51.507351, -0.127758, "51.507351,-0.127758");
  // A stationary receiver can send the same coordinates as a fresh sample.
  check(51.507351, -0.127758, "51.507351,-0.127758");
  check(-90, -180, "-90.000000,-180.000000");
  check(90, 180, "90.000000,180.000000");
  check(-0.0, -0.0000001, "0.000000,0.000000");
  check(-0.0000008, 12.9999999, "-0.000001,13.000000");

  const int before = link.stateSends;
  const auto invalid = location.report(90.0000001, 0);
  assert(!invalid.accepted() && strcmp(invalid.reason, "invalid_location") == 0);
  assert(!location.report(0, -180.0000001).accepted());
  assert(!location.report(std::numeric_limits<double>::quiet_NaN(), 0).accepted());
  assert(!location.report(0, std::numeric_limits<double>::infinity()).accepted());
  link.online = false;
  assert(!location.report(10, 20).accepted());
  assert(link.stateSends == before);
  auto stream = device.stream<flova::Text>("GPS");
  assert(strcmp(stream.write("0.000000,0.000000").reason, "not_writable") == 0);
  assert(strcmp(stream.value().c_str(), "-0.000001,13.000000") == 0);
  assert(FLOVA_LOCATION(device, "GPS").valid());

  // A location helper must not repurpose another handle's shared state.
  auto label = device.stream<flova::Text>("label");
  label.onWrite(+[](flova::Text) {});
  auto conflict = FLOVA_LOCATION(device, "label");
  assert(!conflict.valid() && !conflict.report(0, 0).accepted());
  assert(label.write("kitchen").accepted());
  auto event = device.stream<flova::Text>("event");
  event.mode(flova::Mode::Event);
  assert(!FLOVA_LOCATION(device, "event").valid());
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

static void verifyStateDisconnect() {
  struct ReconnectingLink final : TestLink {
    bool reconnect = false;
    void poll() override { if (reconnect) online = true; }
  };
  for (bool runFirst : {false, true}) {
    for (bool reconnectInPoll : {false, true}) {
      TestStorage storage; ReconnectingLink link; TestClock clock; TestLogger logger;
      flova::Device device(link, storage, clock, logger);
      auto temp = device.datastream<int64_t>("temp");
      assert(device.begin());
      if (runFirst) device.run();
      assert(temp.report(1).accepted() && link.stateSends == 1);
      const uint64_t oldId = link.last.messageId;
      link.online = false;
      link.reconnect = reconnectInPoll;
      device.run();
      assert(!temp.snapshot().dirty && temp.value() == 1);
      clock.now += 6000;
      link.online = true;
      device.run();
      assert(link.stateSends == 1);
      assert(temp.report(2).accepted() && link.stateSends == 2);
      const uint64_t currentId = link.last.messageId;
      assert(currentId != oldId);
      link.acknowledge(oldId);
      assert(temp.snapshot().dirty);
      link.acknowledge(currentId);
      assert(!temp.snapshot().dirty);
    }
  }
}

static bool verifyRamCommands(bool runFirst) {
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
  if (runFirst) device.run();
  link.inject(command);
  const uint64_t id = link.lastResult.messageId;
  if (link.stateSends || relay.snapshot().dirty || !relay.value() ||
      !link.lastResult.value.scalar.boolean) return false;
  link.lastResult.messageId = 0;
  link.online = false; device.run();
  clock.now += 200;
  link.online = true; device.run();
  if (!device.commandResultPending("toggle") || link.lastResult.messageId != id) return false;
  link.acknowledge(id);
  command.value = flova::Value::from(false);
  link.inject(command);
  if (device.diagnostics().duplicateCommands != 1) return false;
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
  assert(device.commandResultPending("busy-result"));
  assert(device.commandResultStatus("busy-result") == flova::CommandResultStatus::Acknowledged);
  flova::Message late;
  late.kind = flova::MessageKind::Rejection;
  late.messageId = id;
  link.inject(late);
  assert(device.diagnostics().rejectedDeliveries == 0);
  clock.now += 50; device.run();
  assert(link.attempts == 2 && link.lastResult.messageId == id && writes == before + 1);
  assert(!device.commandResultsPending());
  assert(device.commandResultStatus("busy-result") == flova::CommandResultStatus::Acknowledged);
  clock.now += 5000; device.run();
  assert(link.attempts == 2);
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
  device.run();
  link.online = false; device.run();
  link.online = true;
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
  verifyStateDisconnect();
  assert(verifyRamCommands(false));
  assert(verifyRamCommands(true));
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
  verifyFullCapacityAndIntegerSafety();
  verifyCustomCodeHelpers();
  verifyLocation();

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
  assert(device.commandResultStatus("factory-reset-1") == flova::CommandResultStatus::Pending);
  assert(link.lastResult.value.type == flova::ValueType::Boolean &&
         link.lastResult.value.scalar.boolean == true);
  device.run();
  assert(link.lastResult.kind == flova::MessageKind::Acknowledgement);
  link.acknowledge(link.lastResult.messageId);
  assert(!device.commandResultPending("factory-reset-1"));
  assert(device.commandResultStatus("factory-reset-1") == flova::CommandResultStatus::Acknowledged);

  flova::Message rejectedReset;
  rejectedReset.kind = flova::MessageKind::WriteRequest;
  rejectedReset.datastreamId = FLOVA_FACTORY_RESET_DATASTREAM_ID;
  rejectedReset.value = flova::Value::from(true);
  flova::Value::copy(rejectedReset.commandId, "factory-reset-rej");
  link.inject(rejectedReset);
  assert(device.commandResultStatus("factory-reset-rej") == flova::CommandResultStatus::Pending);
  flova::Message rejection;
  rejection.kind = flova::MessageKind::Rejection;
  rejection.messageId = link.lastResult.messageId;
  link.inject(rejection);
  assert(!device.commandResultPending("factory-reset-rej"));
  assert(device.commandResultStatus("factory-reset-rej") == flova::CommandResultStatus::Rejected);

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

  TestWallClock wallClock; flova::Scheduler scheduler(wallClock); assert(scheduler.daily(20, 0, "IRST-3:30", scheduledWrite)); scheduler.run(); assert(scheduledRuns == 0); wallClock.valid = true; scheduler.run(); scheduler.run(); assert(scheduledRuns == 1); wallClock.now.day++; scheduler.run(); assert(scheduledRuns == 2);

  // Regression: Narrow int datastream rejects out-of-range int64 commands.
  {
    TestLink narrowLink;
    TestStorage narrowStorage;
    TestClock narrowClock;
    TestLogger narrowLogger;
    flova::Device narrowDevice(narrowLink, narrowStorage, narrowClock, narrowLogger);
    auto mode = narrowDevice.datastream<int>("mode");
    static int lastMode = 0;
    mode.onWrite(+[](int v) { lastMode = v; });
    assert(narrowDevice.begin());
    flova::Message bad;
    bad.kind = flova::MessageKind::WriteRequest;
    bad.datastreamId = 1;
    bad.value = flova::Value::from(int64_t(3000000000LL));
    flova::Value::copy(bad.commandId, "narrow-1");
    narrowLink.inject(bad);
    assert(narrowLink.lastResult.kind == flova::MessageKind::Error);
    assert(strcmp(narrowLink.lastResult.reason, "out_of_range") == 0);
    assert(!mode.hasValue() && lastMode == 0);
  }

  // Regression: invalid Text is not equal to "".
  {
    flova::Text invalid(nullptr, 5);
    assert(!invalid.valid());
    assert(!(flova::Value::from(invalid) == flova::Value::from("")));
  }

  // Pass 2: Text pointer-size packing, invalid sentinel, and move semantics.
  {
    static_assert(sizeof(flova::Text) == sizeof(void*),
                  "flova::Text must pack to a single pointer");
    flova::Text a("hello");
    flova::Text b(static_cast<flova::Text&&>(a));
    assert(a.valid() && a.empty());
    assert(b.valid() && strcmp(b.c_str(), "hello") == 0);
    flova::Text c;
    c = static_cast<flova::Text&&>(b);
    assert(b.valid() && b.empty());
    assert(c.valid() && strcmp(c.c_str(), "hello") == 0);
    flova::Text bad(nullptr, 3);
    flova::Text badCopy(bad);
    assert(!badCopy.valid() && badCopy.empty() && strcmp(badCopy.c_str(), "") == 0);
  }

  // Pass 2: empty/invalid-UTF-8 WriteResult::reason falls back safely;
  //         narrow int mismatch rejected; factory reset blocked while paused;
  //         resetIdentityState() clears outcomes and lastCloudRevision.
  {
    TestLink link;
    TestStorage storage;
    TestClock clock;
    TestLogger logger;
    flova::Device device(link, storage, clock, logger);
    auto wide = device.datastream<int64_t>("count");
    assert(wide.valid());
    assert(!device.datastream<int>("count").valid());
    auto cmd = device.datastream<bool>("cmd");
    cmd.onWrite(+[](bool) { return flova::WriteResult::reject(""); });
    auto badUtf8 = device.datastream<bool>("bad_utf8");
    badUtf8.onWrite(+[](bool) { return flova::WriteResult::failure("\xC3"); });
    assert(device.begin());

    flova::Message req;
    req.kind = flova::MessageKind::WriteRequest;
    req.datastreamId = 2;
    req.revision = 5;
    req.value = flova::Value::from(true);
    flova::Value::copy(req.commandId, "empty-reason");
    link.inject(req);
    assert(link.lastResult.kind == flova::MessageKind::Error);
    assert(strcmp(link.lastResult.reason, "rejected") == 0);

    req.datastreamId = 3;
    flova::Value::copy(req.commandId, "bad-utf8-reason");
    link.inject(req);
    assert(link.lastResult.kind == flova::MessageKind::Error);
    assert(strcmp(link.lastResult.reason, "failed") == 0);

    device.resetIdentityState();
    assert(!device.commandResultsPending());
  }

  // Pass 2: rapid local updates while prior revision is in-flight must not stall 5 s
  //         and must keep the prior messageId intact for ACK settlement (incl. now == 0).
  {
    struct BusyLink : TestLink {
      bool rejectSends = false;
      bool send(const flova::Message& message) override {
        if (rejectSends) return false;
        return TestLink::send(message);
      }
    } link;
    TestStorage storage;
    TestClock clock;
    clock.now = 0;
    TestLogger logger;
    flova::Device device(link, storage, clock, logger);
    auto temp = device.datastream<int64_t>("temp");
    assert(device.begin());
    link.online = true;
    assert(temp.report(1).accepted());
    const uint64_t m1 = link.last.messageId;
    assert(m1 != 0);

    // Queue rev 2 at t=10 while link refuses send.
    clock.now = 10;
    link.rejectSends = true;
    assert(temp.report(2).accepted());

    // At t=60, rev 2 must retry immediately (not wait until t=5000).
    clock.now = 60;
    link.rejectSends = false;
    device.run();
    assert(link.last.messageId != m1);
    assert(link.last.revision == 2);
  }

  // Pass 2: factory reset command (0x30) is rejected with "maintenance" while paused.
  {
    struct PausedLink : TestLink {
      bool paused = true;
      bool applicationPaused() const override { return paused; }
    } link;
    TestStorage storage;
    TestClock clock;
    TestLogger logger;
    flova::Device device(link, storage, clock, logger);
    static int resets = 0;
    device.setFactoryResetHandler(+[](void*, const char*) {
      ++resets;
      return flova::WriteResult::accept();
    }, nullptr);
    assert(device.begin());
    flova::Message req;
    req.kind = flova::MessageKind::WriteRequest;
    req.datastreamId = FLOVA_FACTORY_RESET_DATASTREAM_ID;
    req.value = flova::Value::from(true);
    flova::Value::copy(req.commandId, "fr-paused");
    link.inject(req);
    assert(resets == 0);
    assert(link.lastResult.kind == flova::MessageKind::Error);
    assert(strcmp(link.lastResult.reason, "maintenance") == 0);
  }

  return 0;
}
