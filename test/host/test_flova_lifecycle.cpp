#define FLOVA_FIRMWARE_TARGET "build-target"
#define F(value) value
#define print println
#include <FlovaArduino.h>
#include <FlovaDatastreamHelpers.h>
#undef print
#undef F

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <vector>
#include "phase_allocations.h"

HardwareSerial Serial;
static uint32_t testNow = 1;
uint32_t millis() { return testNow; }
unsigned long micros() { return 1; }
void delay(unsigned long) {}
void pinMode(uint8_t, uint8_t) {}
void digitalWrite(uint8_t, uint8_t) {}
int digitalRead(uint8_t) { return 0; }
int analogRead(uint8_t) { return 0; }
void analogWrite(uint8_t, int) {}

namespace {

#define CHECK(condition) do { if (!(condition)) { \
  fprintf(stderr, "line %d: %s\n", __LINE__, #condition); abort(); \
} } while (false)

class TestStorage final : public flova::Storage {
 public:
  size_t recordSize(const char* key) override { return records.count(key) ? records.at(key).size() : 0; }
  bool read(const char* key, void* output, size_t length) override {
    if (failedReadKey && strcmp(key, failedReadKey) == 0) return false;
    if (strstr(key, "_r_")) ++recordReads;
    auto found = records.find(key);
    if (found == records.end() || found->second.size() != length) return false;
    memcpy(output, found->second.data(), length);
    return true;
  }
  bool write(const char* key, const void* input, size_t length) override {
    if (failWrites || (failedWriteKey && strcmp(key, failedWriteKey) == 0)) return false;
    const auto* bytes = static_cast<const uint8_t*>(input);
    records[key] = std::vector<uint8_t>(bytes, bytes + length);
    return true;
  }
  flova::StorageInfo info() const override {
    flova::StorageInfo info;
    info.persistent = true;
    return info;
  }
  bool remove(const char* key) override { records.erase(key); return true; }
  bool clear() override { records.clear(); return true; }
  std::map<std::string, std::vector<uint8_t>> records;
  unsigned recordReads = 0;
  bool failWrites = false;
  const char* failedWriteKey = nullptr;
  const char* failedReadKey = nullptr;
};

class TestClock final : public flova::Clock {
 public:
  uint64_t milliseconds() const override { return testNow; }
};

class TestLogger final : public flova::Logger {
 public:
  void log(const char*) override {}
};

class TestEntropy final : public FlovaEntropySource {
 public:
  uint8_t byte() override { return 1; }
};

class TestIdentity final : public FlovaBoardIdentity {
 public:
  bool hardwareId(char* output, size_t capacity) const override {
    static const char id[] = "test-board";
    if (capacity < sizeof(id)) return false;
    memcpy(output, id, sizeof(id));
    return true;
  }
  const char* firmwareTarget() const override { return "test-target"; }
};

class TestNetwork final : public FlovaNetworkRuntime {
 public:
  void recoverStation(bool reset) { ++(reset ? resets : rejoins); }
  unsigned resets = 0, rejoins = 0;
  bool connected() const override { return online; }
  bool online = false;
};

class TestTlsClock final : public FlovaTlsClockBootstrap {
 public:
  bool ready() const override { return clockReady; }
  bool clockReady = false;
};

class TestProvisioning final : public FlovaProvisioningAdapter {
 public:
  bool begin(FlovaProvisioningHandler handler, void* context) override {
    handler_ = handler;
    context_ = context;
    return true;
  }
  void clearHandler() override { handler_ = nullptr; context_ = nullptr; }
  bool startProvisioning() override { started = true; return true; }
  flova::detail::ManagedClaim::Submission submit(TestStorage& storage) {
    const flova::WifiRuntimeData wifi = {"test-network", "test-password"};
    const flova::ProvisioningHandoff handoff("tls://device.test", "claim-token");
    return flova::detail::ManagedClaim::submit(storage, wifi, handoff, handler_, context_);
  }
  bool stopAfterNetworkConnected() const override { return keepProvisioningDuringNetworkStart; }
  bool keepProvisioningDuringNetworkStart = false;
  bool started = false;
 private:
  FlovaProvisioningHandler handler_ = nullptr;
  void* context_ = nullptr;
};

class TestHardware final : public flova::Hardware {
 public:
  void attach(flova::Device&) override {}
  void failSafe() override { ++safeCalls; }
  void run() override {}
  void setConnected(bool value) override { connected = value; }
  bool connected = false;
  unsigned safeCalls = 0;
};

class TestLink : public FlovaClientLink {
 public:
  uint32_t failures = 0;
  bool memoryFailure = false, confirmed = false;
  uint32_t connectionFailures() const override { return failures; }
  const char* connectionError() const override {
    if (customError) return customError;
    return failures ? "link_dns_failed" : "";
  }
  const char* customError = nullptr;
  uint64_t lastSentMessageId = 0;
  unsigned resetReplies = 0;
  std::vector<uint64_t> sentStates;
  uint8_t uuid[16] = {42};
  const uint8_t* deviceUuid() const override { return uuid; }
  std::string bootstrapTarget, heartbeatTarget;
  void inject(const flova::Message& message) {
    if (receiver_) receiver_(context_, message);
  }
  bool resourceRecoveryRequired() const override { return memoryFailure; }
  bool heartbeatConfirmed() const override { return confirmed; }
  bool begin() override { return beginAllowed; }
  bool connected() const override { return online; }
  bool applicationPaused() const override { return maintenance || handshakePaused; }
  bool maintenanceActive() const override { return maintenance; }
  bool send(const flova::Message& message) override {
    if (online && !maintenance) {
      lastSentMessageId = message.messageId;
      if (message.datastreamId == FLOVA_FACTORY_RESET_DATASTREAM_ID) ++resetReplies;
      if (message.kind == flova::MessageKind::StateUpdate)
        sentStates.push_back(message.messageId);
      return true;
    }
    return false;
  }
  void poll() override {}
  void setReceiver(flova::MessageReceiver receiver, void* context) override {
    receiver_ = receiver;
    context_ = context;
  }
  void streamKeys(flova::DatastreamKeyReader reader, void*) override { hasKeys = reader != nullptr; }
  bool callbacksDetached() const { return !receiver_ && !context_ && !hasKeys; }
  uint32_t messageNonce() const override { return 1; }
  bool configure(const char*, const char*, const char*) override { return true; }
  bool beginBootstrap(const char*, const char*, const char*, const char* target,
                      const char*) override {
    bootstrapTarget = target;
    return true;
  }
  void pollBootstrap() override {}
  bool identityReady = false;
  bool takeBootstrapCommitted(FlovaLinkBootstrapCommitted& committed) override {
    if (!identityReady) return false;
    identityReady = false;
    committed.deviceId.present = true;
    committed.deviceId.bytes[0] = 1;
    committed.generation = 0;
    return true;
  }
  bool takeBootstrapError(char* output, size_t capacity) override {
    if (!bootstrapError || strlen(bootstrapError) >= capacity) return false;
    strcpy(output, bootstrapError);
    bootstrapError = nullptr;
    return true;
  }
  const char* bootstrapError = nullptr;
  SettingsHandler settings = nullptr;
  void* owner = nullptr;
  void setSettingsHandler(SettingsHandler handler, void* context) override {
    settings = handler;
    owner = context;
  }
  FlovaLinkId runningRelease = {}, lastInstall = {};
  bool publishHeartbeat(const FlovaLinkHeartbeat& heartbeat) override {
    runningRelease = heartbeat.runningReleaseId;
    lastInstall = heartbeat.lastInstallId;
    heartbeatTarget = heartbeat.firmwareTarget;
    return true;
  }
  bool lifecycleLogsSupported() const override { return logSupport; }
  bool publishLifecycle(const FlovaLinkLifecycleReport& report) override {
    logReports.push_back(report);
    return true;
  }
  bool takeLifecycleAck(uint64_t id) override {
    if (!id || id != logAck) return false;
    logAck = 0;
    return true;
  }
  bool publishLogEvent(const FlovaLinkLogEvent& event) override {
    customReports.push_back(event);
    return true;
  }
  bool takeLogEventCompletion(uint64_t id) override {
    if (!id || id != customAck) return false;
    customAck = 0;
    return true;
  }
  bool hasOtaOffer() const override { return forceOtaOffer || otaOffer.installId.present; }
  bool takeOtaOffer(FlovaLinkOtaOffer& offer) override {
    if (!forceOtaOffer && !otaOffer.installId.present) return false;
    offer = otaOffer;
    otaOffer = {};
    forceOtaOffer = false;
    return true;
  }
  FlovaOtaBootState otaBootState() const override { return bootState; }
  bool rollbackOtaBoot() override { ++otaRollbacks; return true; }
  bool publishOtaReport(const FlovaLinkOtaReport& report) override {
    if (rejectOtaReports > 0) {
      rejectedOtaId = report.messageId;
      --rejectOtaReports;
      return false;
    }
    otaReports.push_back(report);
    return true;
  }
  unsigned rejectOtaReports = 0;
  uint64_t rejectedOtaId = 0;
  uint32_t otaMaxImageBytes() const override { return 1024; }
  flova::OtaInstallResult installOta(const FlovaLinkOtaOffer&) override {
    ++otaSyncInstalls;
    return otaResult;
  }
  bool beginOtaInstall(const FlovaLinkOtaOffer&) override {
    ++otaAsyncStarts;
    return otaAsync;
  }
  bool otaInstallInProgress() const override { return otaWorkerRunning; }
  bool takeOtaInstallResult(flova::OtaInstallResult& result) override {
    ++otaResultsTaken;
    if (!otaResultAvailable) return false;
    result = otaResult;
    return true;
  }
  void disconnect() override { online = false; ++disconnects; }
  void beginMaintenance() override {
    ++maintenanceBegins;
    maintenance = true;
  }
  bool maintenanceReady() override {
    ++maintenancePolls;
    return maintenanceReadyNow;
  }
  bool maintenanceFailed() const override { return maintenanceFailedNow; }
  void endMaintenance() override {
    ++maintenanceEnds;
    maintenance = false;
  }

  bool online = false;
  bool beginAllowed = true;
  bool hasKeys = false;
  bool logSupport = false;
  uint64_t logAck = 0;
  uint64_t customAck = 0;
  std::vector<FlovaLinkLogEvent> customReports;
  std::vector<FlovaLinkLifecycleReport> logReports;
  FlovaLinkOtaOffer otaOffer = {};
  bool forceOtaOffer = false;
  bool otaResultAvailable = true;
  FlovaOtaBootState bootState = FlovaOtaBootState::Stable;
  unsigned otaRollbacks = 0;
  std::vector<FlovaLinkOtaReport> otaReports;
  flova::OtaInstallResult otaResult = flova::OtaInstallResult::DownloadFailed;
  bool otaAsync = false;
  bool otaWorkerRunning = false;
  unsigned otaAsyncStarts = 0;
  unsigned otaSyncInstalls = 0;
  unsigned otaResultsTaken = 0;
  bool maintenance = false;
  bool handshakePaused = false;
  bool maintenanceReadyNow = false;
  bool maintenanceFailedNow = false;
  unsigned maintenanceBegins = 0;
  unsigned maintenancePolls = 0;
  unsigned maintenanceEnds = 0;
  unsigned states = 0, disconnects = 0, reportsAtState = 0;

 private:
  flova::MessageReceiver receiver_ = nullptr;
  void* context_ = nullptr;
};

struct Observer {
  unsigned count = 0;
  FlovaStatusEventKind kinds[8] = {};
  FlovaStatusSnapshot last = {};
};

void observe(void* context, const FlovaStatusEvent& event) {
  Observer& observer = *static_cast<Observer*>(context);
  assert(observer.count < sizeof(observer.kinds) / sizeof(observer.kinds[0]));
  observer.kinds[observer.count++] = event.kind;
  observer.last = event.current;
}

void seedRuntimeConfiguration(TestStorage& storage) {
  flova::DeviceConfiguration configuration = {};
  CHECK(flova::copyBounded("device-1", configuration.deviceId, true));
  CHECK(flova::copyBounded("tls://device.example:9444",
                            configuration.linkUrl, true));
  CHECK(flova::copyBounded("secret", configuration.linkSecret, true));
  configuration.generation = 1;

  flova::ConfigurationImage image = {};
  flova::makeConfigurationImage(configuration, image);
  storage.records["config"] = std::vector<uint8_t>(
      reinterpret_cast<const uint8_t*>(&image),
      reinterpret_cast<const uint8_t*>(&image) + sizeof(image));

}

void verifyManagedRecovery() {
  const uint32_t savedNow = testNow;
  TestStorage storage; seedRuntimeConfiguration(storage);
  TestClock clock; TestLogger logger; TestEntropy entropy;
  TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
  TestProvisioning provisioning; TestHardware hardware;
  network.online = tlsClock.clockReady = true;
  testNow = UINT32_MAX - 90000;
  for (int boot = 0; boot < 2; ++boot) {
    TestLink link;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin());
    auto fail = [&]() {
      ++link.failures;
      client.recoverManaged(network);
      testNow += 60000;
      client.recoverManaged(network);  // polling again is not a new failure
    };
    if (!boot) {
      fail(); fail();
      CHECK(!network.rejoins);
      fail(); fail(); fail();
      CHECK(network.rejoins == 1 && !network.resets);
      fail();
      CHECK(network.resets == 1 && !client.restartRequired());
    }
    link.memoryFailure = true;
    fail(); fail(); fail();
    CHECK(storage.records.count("recovery_lock") == 1);
    if (!boot) {
      CHECK(client.restartReason() == FlovaRestartReason::ResourceRecovery);
      continue;
    }
    CHECK(!client.restartRequired());
    link.online = true;
    link.memoryFailure = false;
    client.recoverManaged(network);
    testNow += 60000;
    link.confirmed = true;
    client.recoverManaged(network);
    CHECK(storage.records.count("recovery_lock") == 1);
    testNow += 60000;
    client.recoverManaged(network);
    CHECK(!storage.records.count("recovery_lock"));
  }
  testNow = savedNow;
}

void verifyLegacyTextSettings() {
  // Pre-upgrade ESP8266 record with a 48-byte inline scalar union.
  struct Entry {
    char key[49];
    struct {
      flova::ValueType type;
      union { int64_t integer; char text[48]; };
    } value;
  };
  struct Record {
    uint32_t revision;
    struct { Entry entries[4]; uint8_t count; } values;
    uint32_t checksum;
  } record = {};
  static_assert(sizeof(Record) == 472, "legacy record layout changed");
  record.revision = 13;
  record.values.count = 2;
  auto& label = record.values.entries[0];
  strcpy(label.key, "label");
  label.value.type = flova::ValueType::Text;
  strcpy(label.value.text, "retained");
  auto& dry = record.values.entries[1];
  strcpy(dry.key, "dry");
  dry.value.type = flova::ValueType::Int64;
  dry.value.integer = 114;
  for (bool corrupt : {false, true}) {
    if (corrupt) memset(label.value.text, 'x', sizeof(label.value.text));
    record.checksum = 2166136261u;
    for (size_t i = 0; i < offsetof(Record, checksum); ++i)
      record.checksum = (record.checksum ^ reinterpret_cast<const uint8_t*>(&record)[i]) * 16777619u;
    TestStorage storage;
    CHECK(storage.write("settings", &record, sizeof(record)));
    TestLink link; TestClock clock; TestLogger logger;
    flova::Device device(link, storage, clock, logger);
    auto caption = device.setting<flova::Text>("label", "default");
    auto number = device.setting<int64_t>("dry", 0);
    FlovaSettingsStore::ErrorHandler handler = nullptr;
    FlovaSettingsStore store(device, storage, handler);
    store.attach(link);
    CHECK(store.revision() == (corrupt ? 0u : 13u));
    CHECK(!strcmp(caption.value().c_str(), corrupt ? "default" : "retained"));
    CHECK(number.value() == (corrupt ? 0 : 114));
  }
}

void verifyLiveSettings() {
  TestStorage storage; seedRuntimeConfiguration(storage);
  TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
  TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
  TestProvisioning provisioning; TestHardware hardware;
  network.online = tlsClock.clockReady = link.online = true;
  const uint32_t last = 5;
  const size_t extra = 80;
  const std::string label(621, 'x');
  auto registerExtra = [&](FlovaClient& client) {
    for (size_t n = 0; n < extra; ++n) {
      char key[24]; snprintf(key, sizeof(key), "key%zu", n);
      CHECK(client.setting<int64_t>(key, 0).valid());
    }
  };
  {
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    auto dry = client.setting<int64_t>("dry", 0);
    auto wet = client.setting<int64_t>("wet", 0);
    auto caption = client.setting<flova::Text>("label", "default");
    registerExtra(client);
    CHECK(client.begin() && link.settings);
    const uint8_t first[] = {0, 20, 0, 1, 2};
    const uint8_t gap[] = {0, 20, 3, 4};
    const uint8_t continuation[] = {0, 20, 2, 4};
    CHECK(link.settings(link.owner, {0x31, 1, first, sizeof(first)}) == FlovaSettingsResult::Pending);
    CHECK(link.settings(link.owner, {0x31, 1, gap, sizeof(gap)}) == FlovaSettingsResult::Rejected);
    CHECK(link.settings(link.owner, {0x31, 1, continuation, sizeof(continuation)}) == FlovaSettingsResult::Rejected);
    CHECK(dry.value() == 0 && !storage.records.count("settings"));
    auto update = [&](uint32_t revision, bool wrongType = false) {
      uint8_t bytes[2048];
      flova::link::Writer w(bytes, sizeof(bytes));
      CHECK(w.number(1) && w.number(3 + extra));
      CHECK(w.number(4) && w.text("label") && w.number(4));
      CHECK(w.bytes(reinterpret_cast<const uint8_t*>(label.data()), label.size()) && w.number(revision));
      for (size_t n = 0; n < 2 + extra; ++n) {
        char key[24];
        if (n < 2) strcpy(key, n ? "wet" : "dry");
        else snprintf(key, sizeof(key), "key%zu", n - 2);
        CHECK(w.number(4) && w.text(key));
        if (wrongType && n == 1) CHECK(w.number(0) && w.number(1));
        else CHECK(w.number(1) && w.number(2 * (n ? 42 : revision)));
        CHECK(w.number(revision));
      }
      using Result = FlovaSettingsResult;
      CHECK(w.size() > 500);
      const auto before = dry.value();
      size_t offset = 0;
      while (offset < w.size()) {
        uint8_t chunk[500];
        flova::link::Writer header(chunk, sizeof(chunk));
        CHECK(header.number(0) && header.number(w.size()) && header.number(offset));
        const size_t size = std::min(w.size() - offset, sizeof(chunk) - header.size());
        memcpy(chunk + header.size(), bytes + offset, size);
        const auto result = link.settings(link.owner, {0x31, revision, chunk, uint16_t(header.size() + size)});
        offset += size;
        if (result == Result::Rejected) return false;
        if (offset == w.size()) return result == Result::Applied;
        CHECK(result == Result::Pending && dry.value() == before);
      }
      return false;
    };
    CHECK(!update(1, true) && dry.value() == 0);
    storage.failWrites = true;
    CHECK(!update(1) && wet.value() == 0);
    CHECK(!strcmp(caption.value().c_str(), "default"));
    client.run();
    CHECK(client.ready() && !link.disconnects);
    storage.failWrites = false;
    for (uint32_t i = 1; i <= last; ++i) {
      CHECK(update(i));
      storage.failWrites = true;
      CHECK(update(i)); // idempotent, no flash
      storage.failWrites = false;
      CHECK(!update(i - 1));
      CHECK(dry.value() == i && wet.value() == 42);
    }
  }
  FlovaClient reboot(link, provisioning, network, tlsClock, identity, storage,
                     clock, logger, entropy, hardware);
  auto dry = reboot.setting<int64_t>("dry", 0);
  auto wet = reboot.setting<int64_t>("wet", 0);
  auto restoredLabel = reboot.setting<flova::Text>("label", "default");
  registerExtra(reboot);
  auto finalKey = reboot.setting<int64_t>("key79", 0);
  CHECK(reboot.begin() && dry.value() == last && wet.value() == 42);
  CHECK(finalKey.value() == 42 && restoredLabel.value().c_str() == label);

  // A small snapshot arrives without a fragment header.
  const uint8_t single[] = {1, 1, 4, 3, 'd', 'r', 'y', 1, 20, 6};
  CHECK(link.settings(link.owner, {0x31, 6, single, sizeof(single)}) == FlovaSettingsResult::Applied);
  CHECK(dry.value() == 10);

  // A damaged checksum must leave the registered default intact on reboot.
  CHECK(storage.recordSize("settings") > 0);
  storage.records["settings"].back() ^= 1;
  TestLink freshLink;
  FlovaClient corrupt(freshLink, provisioning, network, tlsClock, identity, storage,
                      clock, logger, entropy, hardware);
  auto fallback = corrupt.setting<int64_t>("dry", 7);
  CHECK(corrupt.begin() && fallback.value() == 7);
}

void verifyManagedStreams() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  flova::Device device(link, storage, clock, logger);
  FlovaManagedRegistry registry(device);
  auto first = device.datastream<bool>("first");
  for (size_t i = 1; i < flova::kMaxDatastreams; ++i) {
    char key[24]; snprintf(key, sizeof(key), "key%zu", i);
    CHECK(device.datastream<bool>(key).valid());
  }
  auto extra = device.datastream<int64_t>("extra");
  extra.onWrite(+[](int64_t) {});
  for (int i = 0; i < 10; ++i) {
    char key[24]; snprintf(key, sizeof(key), "more%d", i);
    CHECK(device.datastream<bool>(key).valid());
  }
  link.online = true;
  CHECK(device.begin() && device.datastreamCapacity() == flova::kMaxDatastreams + 11);
  CHECK(!device.datastream<bool>("extra").valid());
  CHECK(first.report(true).accepted());
  CHECK(device.write(flova::kMaxDatastreams + 1, flova::Value::from(int64_t(48))).accepted());
  CHECK(first.value() && extra.value() == 48 && device.datastream<int64_t>("extra").value() == 48);
  CHECK(!device.datastream<bool>("late_overflow").valid());
  // Start in the last partial page, then retry across the wrap to the
  // static reserve and the first overflow page.
  const uint32_t savedNow = testNow;
  auto last = device.stream<bool>("more9");
  auto middle = device.stream<bool>("more5");
  CHECK(last.report(true).accepted() && middle.report(true).accepted());
  CHECK(link.sentStates.size() == 4);
  testNow += 5000;
  device.run();
  CHECK(link.sentStates.size() == 8);
  CHECK(link.sentStates[4] == link.sentStates[2]);
  CHECK(link.sentStates[5] == link.sentStates[0]);
  CHECK(link.sentStates[6] == link.sentStates[1]);
  CHECK(link.sentStates[7] == link.sentStates[3]);
  flova::Message ack;
  ack.kind = flova::MessageKind::Acknowledgement;
  for (uint64_t id : link.sentStates) {
    ack.messageId = id;
    link.inject(ack);
  }
  CHECK(!first.snapshot().dirty && !extra.snapshot().dirty);
  CHECK(!last.snapshot().dirty && !middle.snapshot().dirty);
  testNow += 5000;
  device.run();
  CHECK(link.sentStates.size() == 8);
  CHECK(extra.report(49).accepted());
  device.run();
  link.online = false;
  device.run();
  CHECK(!extra.snapshot().dirty && !first.snapshot().dirty);
  testNow = savedNow;
}

void verifyLinkReuse() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger;
  {
    flova::Device first(link, storage, clock, logger);
    assert(first.datastream<bool>("relay").valid());
    link.beginAllowed = false;
    assert(!first.begin());
    assert(link.callbacksDetached());
    link.beginAllowed = true;
    assert(first.begin());
    assert(!link.callbacksDetached());
  }
  assert(link.callbacksDetached());
  {
    flova::Device replacement(link, storage, clock, logger);
    assert(replacement.begin());
    assert(!link.callbacksDetached());
  }
  assert(link.callbacksDetached());
}

void verifyCredentialOnlyBoot() {
  TestStorage storage;
  TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
  TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
  TestProvisioning provisioning; TestHardware hardware;
  network.online = tlsClock.clockReady = true;
  {
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    CHECK(!client.deviceUuid());
    CHECK(client.provision(flova::ProvisioningHandoff("tls://device.test", "token")) ==
          FlovaProvisioningResponse::Accepted);
    client.run();
    client.run();
    CHECK(link.bootstrapTarget == FLOVA_FIRMWARE_TARGET);
    link.identityReady = true;
    client.run();
    CHECK(client.lifecycle() == FlovaLifecycle::Runtime);
    CHECK(client.deviceUuid() == link.uuid);
    link.online = true;
    client.run();
    CHECK(link.heartbeatTarget == FLOVA_FIRMWARE_TARGET);
    CHECK(!storage.records.count("prov_pending"));
    CHECK(storage.records.count("config") == 1);
  }
  FlovaClient reboot(link, provisioning, network, tlsClock, identity, storage,
                     clock, logger, entropy, hardware);
  CHECK(reboot.setFirmwareTarget("explicit-target"));
  CHECK(reboot.begin(false));
  CHECK(reboot.lifecycle() == FlovaLifecycle::Runtime);
  reboot.run();
  CHECK(link.heartbeatTarget == "explicit-target");
  CHECK(reboot.startProvisioning());
  CHECK(!reboot.deviceUuid());
}

void verifyPendingClaimMemoryFailure() {
  TestStorage storage; TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
  TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
  TestProvisioning provisioning; TestHardware hardware;
  {
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    CHECK(provisioning.submit(storage) == flova::detail::ManagedClaim::Submission::Accepted);
  }
  provisioning.started = false;
  const auto before = storage.records;
  {
    FlovaClient reboot(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    // Losing the claim workspace must not enter setup and erase stored Wi-Fi.
    failAllocation = phaseAllocations + 2;
    CHECK(!reboot.begin(true));
    failAllocation = 0;
    CHECK(reboot.lifecycle() == FlovaLifecycle::Failed && !provisioning.started);
    CHECK(!strcmp(reboot.lastError(), "handoff_memory_unavailable"));
    CHECK(before == storage.records);
  }
  FlovaClient retry(link, provisioning, network, tlsClock, identity, storage,
                    clock, logger, entropy, hardware);
  CHECK(retry.begin(true) && retry.lifecycle() == FlovaLifecycle::WaitingForNetwork);
}

void verifyFreshSetup() {
  TestStorage storage;
  TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
  TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
  TestProvisioning provisioning; TestHardware hardware;
  FlovaClient passive(link, provisioning, network, tlsClock, identity, storage,
                      clock, logger, entropy, hardware);
  assert(passive.begin(false));
  assert(passive.lifecycle() == FlovaLifecycle::AwaitingProvisioning);
  assert(!provisioning.started);
  TestStorage managedStorage;
  FlovaClient managed(link, provisioning, network, tlsClock, identity, managedStorage,
                      clock, logger, entropy, hardware);
  assert(managed.begin(true));
  assert(managed.lifecycle() == FlovaLifecycle::Setup);
  assert(provisioning.started);
  assert(!managed.beginNetworkSetup());
}

bool verifyBootstrapRecovery() {
  for (bool rejected : {false, true}) {
    TestStorage storage;
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    network.online = true;
    tlsClock.clockReady = true;
    if (!client.begin(true) ||
        client.provision(flova::ProvisioningHandoff("tls://device.test", "old-token")) !=
            FlovaProvisioningResponse::Accepted)
      return false;

    client.run();  // Accept the staged handoff from setup.
    client.run();  // Start bootstrap once network and clock are ready.
    if (client.lifecycle() != FlovaLifecycle::Bootstrapping) return false;
    link.bootstrapError = rejected ? "mqtt_bootstrap_not_authorized" : "mqtt_handshake_failed";
    client.run();
    if (!rejected) {
      if (client.lifecycle() != FlovaLifecycle::Backoff || !storage.records.count("prov_pending"))
        return false;
      continue;
    }

    if (client.lifecycle() != FlovaLifecycle::Setup || storage.records.count("prov_pending"))
      return false;
    if (client.provision(flova::ProvisioningHandoff("tls://device.test", "new-token")) !=
        FlovaProvisioningResponse::Accepted)
      return false;
    client.run();  // Accept the staged handoff from setup.
    client.run();  // Start bootstrap once network and clock are ready.
    if (client.lifecycle() != FlovaLifecycle::Bootstrapping) return false;
  }
  return true;
}

bool verifyManagedClaimAfterReset() {
  using Submission = flova::detail::ManagedClaim::Submission;
  for (int stage = 0; stage < 4; ++stage) {
    TestStorage storage;
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    {
      FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                         clock, logger, entropy, hardware);
      if (!client.begin(true) || client.lifecycle() != FlovaLifecycle::Setup) return false;
      if (stage == 0) storage.failedWriteKey = "wifi";
      if (stage == 1) storage.failedWriteKey = "prov_pending";
      if (stage == 2) storage.failedReadKey = "prov_pending";
      const auto result = provisioning.submit(storage);
      const auto expected = stage == 0 ? Submission::WifiWriteFailed :
                            stage < 3 ? Submission::HandoffWriteFailed : Submission::Accepted;
      if (result != expected || (storage.records.count("wifi") != 0) != (stage > 0) ||
          (storage.records.count("prov_pending") != 0) != (stage >= 2)) return false;
      // Power loss before run() starts network association.
    }
    storage.failedWriteKey = storage.failedReadKey = nullptr;
    FlovaClient reboot(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    const auto expected = stage >= 2 ? FlovaLifecycle::WaitingForNetwork : FlovaLifecycle::Setup;
    if (!reboot.begin(true) || reboot.lifecycle() != expected) return false;
  }
  return true;
}

void verifyNetworkSetup() {
  TestStorage storage;
  seedRuntimeConfiguration(storage);
  TestLink link;
  TestClock clock; TestLogger logger; TestEntropy entropy; TestIdentity identity;
  TestNetwork network; TestTlsClock tlsClock; TestProvisioning provisioning;
  TestHardware hardware;
  network.online = tlsClock.clockReady = link.online = true;
  FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                     clock, logger, entropy, hardware);
  assert(!client.beginNetworkSetup());
  assert(client.begin(true));
  for (unsigned i = 0; i < 128 && !client.runtimeReady(); ++i) client.run();
  assert(client.runtimeReady());
  const auto original = storage.records;
  assert(client.beginNetworkSetup());
  assert(!client.beginNetworkSetup());
  assert(!client.startProvisioning());
  assert(client.prepareForPowerDown() == FlovaPowerDownStatus::Busy);
  client.run();
  assert(!client.networkSetupReady());
  link.maintenanceReadyNow = true;
  client.run();
  assert(client.networkSetupReady());
  assert(!link.maintenance);
  assert(storage.records == original);
  client.endNetworkSetup();
  assert(!client.networkSetupActive());
  // Offline devices can still enter local recovery; no cloud-ready prerequisite.
  network.online = link.online = false;
  assert(client.beginNetworkSetup());
  link.maintenanceFailedNow = true;
  client.run();
  assert(!client.networkSetupActive());
  assert(!strcmp(client.lastError(), "network_setup_drain_failed"));
  assert(storage.records == original);
}

void verifyOtaInstall(bool async, bool drainFailed, flova::OtaInstallResult result) {
  TestStorage storage;
  seedRuntimeConfiguration(storage);
  TestLink link;
  TestClock clock; TestLogger logger; TestEntropy entropy; TestIdentity identity;
  TestNetwork network; TestTlsClock tlsClock; TestProvisioning provisioning;
  TestHardware hardware;
  network.online = tlsClock.clockReady = link.online = true;
  FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                     clock, logger, entropy, hardware);
  client.setOtaEnabled(true);
  CHECK(client.begin(true));
  for (unsigned i = 0; i < 128 && !client.runtimeReady(); ++i) client.run();
  CHECK(client.runtimeReady());

  link.otaAsync = async;
  link.otaWorkerRunning = async;
  link.otaResult = result;
  link.otaOffer.installId.present = link.otaOffer.releaseId.present = true;
  link.otaOffer.sizeBytes = 512;
  strcpy(link.otaOffer.url, "https://example.test/firmware.bin");
  strcpy(link.otaOffer.version, "0.0.1-test");
  client.run();
  CHECK(link.maintenanceBegins == 1 && link.otaReports.size() == 1);
  CHECK(link.otaReports.front().status == FlovaLinkResultStatus::Accepted);
  CHECK(!client.factoryReset());
  CHECK(storage.records.count("ota_pending") == 1);

  client.run();
  CHECK(link.otaAsyncStarts == 0);
  link.maintenanceReadyNow = true;
  link.maintenanceFailedNow = drainFailed;
  client.run();
  CHECK(link.otaAsyncStarts == (drainFailed ? 0u : 1u));

  if (async && !drainFailed) {
    CHECK(client.prepareForPowerDown() == FlovaPowerDownStatus::Busy);
    client.run();
    CHECK(link.otaResultsTaken == 0 && link.maintenanceEnds == 0);
    link.otaWorkerRunning = false;
    client.run();
  }
  CHECK(link.maintenanceEnds == 1);
  CHECK(link.otaResultsTaken == (async && !drainFailed ? 1u : 0u));
  CHECK(link.otaSyncInstalls == (!async && !drainFailed ? 1u : 0u));

  const bool installed = !drainFailed && result == flova::OtaInstallResult::Installed;
  CHECK(storage.records.count("ota_pending") == (installed ? 1u : 0u));
  if (installed) {
    CHECK(client.restartReason() == FlovaRestartReason::OtaActivation);
    CHECK(client.lifecycle() == FlovaLifecycle::RestartRequired);
  } else {
    client.run();
    CHECK(link.otaReports.size() == 2);
    CHECK(link.otaReports.back().status == FlovaLinkResultStatus::Error);
  }
  client.run();
  CHECK(link.maintenanceEnds == 1);
}

void seedRunningRelease(TestStorage& storage) {
  FlovaOtaPendingRecord running = {};
  running.magic = 0x4f544131UL;
  running.installId.present = running.releaseId.present = true;
  running.installId.bytes[0] = 11;
  running.releaseId.bytes[0] = 22;
  strcpy(running.version, FLOVA_FIRMWARE_VERSION);
  CHECK(storage.write("ota_pending", &running, sizeof(running)));
}

void offerUpdate(TestLink& link) {
  link.otaOffer.installId.present = link.otaOffer.releaseId.present = true;
  link.otaOffer.installId.bytes[0] = 33;
  link.otaOffer.releaseId.bytes[0] = 44;
  link.otaOffer.sizeBytes = 512;
  strcpy(link.otaOffer.url, "https://example.test/firmware.bin");
  strcpy(link.otaOffer.version, "next-version");
}

void verifySameVersionOta() {
  for (bool known : {false, true}) {
    TestStorage storage; seedRuntimeConfiguration(storage);
    if (known) seedRunningRelease(storage);
    TestClock clock; TestLogger logger; TestEntropy entropy; TestIdentity identity;
    TestNetwork network; TestTlsClock tlsClock; TestProvisioning provisioning;
    TestHardware hardware; TestLink link;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    client.setOtaEnabled(true);
    CHECK(client.begin());
    offerUpdate(link);
    strcpy(link.otaOffer.version, FLOVA_FIRMWARE_VERSION);
    client.run();
    client.run();
    CHECK(link.maintenanceBegins == 0 && link.otaReports.size() == 1);
    CHECK(link.otaReports.front().status == FlovaLinkResultStatus::Error);
    CHECK(!strcmp(link.otaReports.front().errorCode, "ota_offer_invalid"));
    CHECK(!storage.records.count("ota_previous"));
    CHECK(storage.records.count("ota_pending") == (known ? 1u : 0u));
    flova::detail::OtaInstallation reboot(storage);
    reboot.boot(FLOVA_FIRMWARE_VERSION);
    FlovaLinkHeartbeat heartbeat = {};
    reboot.describe(heartbeat);
    CHECK(heartbeat.runningReleaseId.present == known);
    if (known) CHECK(heartbeat.runningReleaseId.bytes[0] == 22 && heartbeat.lastInstallId.bytes[0] == 11);
  }
}

void verifyInterruptedOta() {
  // Stop immediately after the fallback write, or after staging the candidate.
  enum class Cut { Backup, Candidate, RestoreFailure };
  for (Cut cut : {Cut::Backup, Cut::Candidate, Cut::RestoreFailure}) {
    TestStorage storage; seedRuntimeConfiguration(storage);
    seedRunningRelease(storage);
    TestClock clock; TestLogger logger; TestEntropy entropy; TestIdentity identity;
    TestNetwork network; TestTlsClock tlsClock; TestProvisioning provisioning;
    TestHardware hardware;
    network.online = tlsClock.clockReady = true;
    {
      TestLink link; link.online = true;
      FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                         clock, logger, entropy, hardware);
      client.setOtaEnabled(true);
      CHECK(client.begin());
      if (cut == Cut::Backup) storage.failedReadKey = "ota_previous";
      offerUpdate(link);
      client.run();
      CHECK(storage.records.count("ota_previous"));
      CHECK(link.maintenanceBegins == (cut == Cut::Backup ? 0u : 1u));
    }
    storage.failedReadKey = nullptr;
    if (cut == Cut::Candidate) {
      // The same disk state boots into the candidate when activation succeeds.
      flova::detail::OtaInstallation staged(storage);
      staged.boot("next-version");
      FlovaLinkHeartbeat heartbeat = {};
      staged.describe(heartbeat);
      CHECK(!staged.activationFailed());
      CHECK(heartbeat.lastInstallId.bytes[0] == 33 && heartbeat.runningReleaseId.bytes[0] == 44);
    }
    TestLink link; link.online = true;
    FlovaClient reboot(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    reboot.setOtaEnabled(true);
    CHECK(reboot.begin());
    if (cut == Cut::RestoreFailure) storage.failedWriteKey = "ota_pending";
    reboot.run();
    reboot.run();
    CHECK(link.otaReports.size() == (cut == Cut::Backup ? 0u : 1u));
    if (cut != Cut::Backup) {
      CHECK(link.otaReports.front().installId.bytes[0] == 33);
      CHECK(!strcmp(link.otaReports.front().errorCode, "ota_activation_failed"));
    }
    CHECK(link.runningRelease.present && link.runningRelease.bytes[0] == 22);
    CHECK(link.lastInstall.present && link.lastInstall.bytes[0] == 11);
    if (cut == Cut::RestoreFailure) CHECK(!strcmp(reboot.lastError(), "ota_restore_failed"));
    CHECK(reboot.startProvisioning());
    CHECK(!storage.records.count("ota_pending") && !storage.records.count("ota_previous"));
  }
}

void verifyOtaAcceptanceDeadline() {
  const uint32_t savedNow = testNow;
  struct TimedLink final : TestLink {
    uint32_t sendMs = 0;
    bool publishOtaReport(const FlovaLinkOtaReport& report) override {
      testNow += sendMs;
      return TestLink::publishOtaReport(report);
    }
  };
  struct Attempt { uint32_t retryAt, sendMs; };
  const Attempt attempts[] = {{4999, 0}, {5000, 0}, {6000, 0}, {4999, 1}, {4999, 2}};
  for (const auto& attempt : attempts) {
    testNow = UINT32_MAX - 1000;
    TestStorage storage; seedRuntimeConfiguration(storage);
    seedRunningRelease(storage);
    const auto running = storage.records.at("ota_pending");
    TimedLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    client.setOtaEnabled(true);
    CHECK(client.begin());
    offerUpdate(link);
    link.rejectOtaReports = 1;
    client.run();
    CHECK(link.rejectedOtaId && link.otaReports.empty());
    CHECK(storage.records.at("ota_pending") != running);
    testNow += attempt.retryAt;
    link.sendMs = attempt.sendMs;
    client.run();
    if (attempt.retryAt + attempt.sendMs < 5000) {
      CHECK(link.maintenanceBegins == 1 && link.otaReports.size() == 1);
      CHECK(link.otaReports.front().status == FlovaLinkResultStatus::Accepted);
      CHECK(link.otaReports.front().messageId == link.rejectedOtaId);
      continue;
    }
    CHECK(storage.records.at("ota_pending") == running);
    client.run();
    if (attempt.retryAt < 5000) {
      // The transport already took the acceptance. Close it with a distinct error.
      CHECK(link.otaReports.size() == 2);
      CHECK(link.otaReports.front().status == FlovaLinkResultStatus::Accepted);
      CHECK(link.otaReports.back().status == FlovaLinkResultStatus::Error);
      CHECK(link.otaReports.back().messageId != link.otaReports.front().messageId);
      CHECK(link.otaReports.back().installId.bytes[0] == 33);
      CHECK(!strcmp(link.otaReports.back().errorCode, "ota_accept_timeout"));
    } else {
      CHECK(link.otaReports.empty());
    }
    CHECK(!link.maintenanceBegins);
    CHECK(!link.otaAsyncStarts && !link.otaSyncInstalls && !client.restartRequired());
    CHECK(link.runningRelease.present && link.runningRelease.bytes[0] == 22);
  }
  testNow = savedNow;
}

void verifyRunningReleaseAfterFailedOffer() {
  const uint32_t savedNow = testNow;
  enum class Failure { Disconnect, Download, Verification };
  for (Failure failure : {Failure::Disconnect, Failure::Download, Failure::Verification}) {
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    seedRunningRelease(storage);
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    client.setOtaEnabled(true);
    CHECK(client.begin());
    offerUpdate(link);
    if (failure == Failure::Disconnect) link.rejectOtaReports = 1;
    if (failure == Failure::Download) link.maintenanceReadyNow = true;
    if (failure == Failure::Verification) storage.failedReadKey = "ota_pending";
    client.run();
    storage.failedReadKey = nullptr;
    if (failure == Failure::Disconnect) link.online = false;
    client.run();
    link.online = true;
    testNow += 30000;
    client.run();
    FlovaOtaPendingRecord restored = {};
    CHECK(storage.read("ota_pending", &restored, sizeof(restored)));
    CHECK(restored.installId.bytes[0] == 11 && restored.releaseId.bytes[0] == 22);
    CHECK(!strcmp(restored.version, FLOVA_FIRMWARE_VERSION));
    CHECK(link.runningRelease.present && link.runningRelease.bytes[0] == 22);
    CHECK(link.lastInstall.present && link.lastInstall.bytes[0] == 11);
  }
  testNow = savedNow;
}

void verifyOtaActivationReportOrdering() {
  TestStorage storage; seedRuntimeConfiguration(storage);
  TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
  TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
  TestProvisioning provisioning; TestHardware hardware;
  network.online = tlsClock.clockReady = link.online = true;
  FlovaOtaPendingRecord previous = {};
  previous.magic = 0x4f544131UL;
  previous.installId.present = previous.releaseId.present = true;
  previous.installId.bytes[0] = 1;
  strcpy(previous.version, "failed-version");
  CHECK(storage.write("ota_pending", &previous, sizeof(previous)));

  FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                     clock, logger, entropy, hardware);
  client.setOtaEnabled(true);
  CHECK(client.begin());
  link.rejectOtaReports = 1;
  link.otaOffer.installId.present = link.otaOffer.releaseId.present = true;
  link.otaOffer.installId.bytes[0] = 2;
  link.otaOffer.sizeBytes = 512;
  strcpy(link.otaOffer.url, "https://example.test/firmware.bin");
  strcpy(link.otaOffer.version, "next-version");
  client.run();
  CHECK(link.otaReports.empty() && link.hasOtaOffer());
  client.run();
  CHECK(link.otaReports.size() == 1 && link.hasOtaOffer());
  CHECK(link.otaReports.front().messageId == link.rejectedOtaId);
  CHECK(link.otaReports.front().installId.bytes[0] == 1);
  CHECK(!strcmp(link.otaReports.front().errorCode, "ota_activation_failed"));
  client.run();
  CHECK(link.otaReports.size() == 2 && !link.hasOtaOffer());
  CHECK(link.otaReports.back().installId.bytes[0] == 2);
  CHECK(link.otaReports.back().status == FlovaLinkResultStatus::Accepted);
}

void verifyPowerDownPreparation() {
  TestStorage storage;
  seedRuntimeConfiguration(storage);
  TestLink link;
  TestClock clock;
  TestLogger logger;
  TestEntropy entropy;
  TestIdentity identity;
  TestNetwork network;
  TestTlsClock tlsClock;
  TestProvisioning provisioning;
  TestHardware hardware;
  network.online = true;
  tlsClock.clockReady = true;
  link.online = true;
  FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                     clock, logger, entropy, hardware);
  auto deferred = client.stream<int64_t>("deferred");
  assert(client.begin(false));
  for (unsigned i = 0; i < 128 && !client.runtimeReady(); ++i) client.run();
  assert(client.ready());

  assert(deferred.report(42).accepted());
  assert(storage.records.count("dsid:1") == 0);

  assert(client.prepareForPowerDown() == FlovaPowerDownStatus::Draining);
  assert(link.maintenanceBegins == 1 && link.maintenancePolls == 1);
  assert(client.prepareForPowerDown() == FlovaPowerDownStatus::Draining);
  assert(link.maintenanceBegins == 1);
  link.maintenanceReadyNow = true;
  assert(client.prepareForPowerDown() == FlovaPowerDownStatus::Ready);
  assert(client.prepareForPowerDown() == FlovaPowerDownStatus::Ready);
  assert(link.maintenanceBegins == 1 && link.maintenanceEnds == 0);

  TestStorage failedStorage;
  seedRuntimeConfiguration(failedStorage);
  TestLink failedLink;
  TestNetwork failedNetwork;
  TestTlsClock failedTlsClock;
  TestProvisioning failedProvisioning;
  TestHardware failedHardware;
  failedNetwork.online = true;
  failedTlsClock.clockReady = true;
  failedLink.online = true;
  FlovaClient failedClient(failedLink, failedProvisioning, failedNetwork,
                           failedTlsClock, identity, failedStorage, clock,
                           logger, entropy, failedHardware);
  assert(failedClient.begin(false));
  for (unsigned i = 0; i < 128 && !failedClient.runtimeReady(); ++i)
    failedClient.run();
  assert(failedClient.ready());
  assert(failedClient.prepareForPowerDown() == FlovaPowerDownStatus::Draining);
  failedLink.maintenanceReadyNow = true;
  failedLink.maintenanceFailedNow = true;
  assert(failedClient.prepareForPowerDown() == FlovaPowerDownStatus::Failed);
  assert(failedLink.maintenanceEnds == 1 && !failedLink.maintenance);
}

void verifyOfflineLifecycleReplay() {
  TestStorage storage;
  TestLink link;
  TestClock clock;
  TestLogger logger;
  TestEntropy entropy;
  TestIdentity identity;
  TestNetwork network;
  TestTlsClock tlsClock;
  TestProvisioning provisioning;
  TestHardware hardware;
  FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                     clock, logger, entropy, hardware);
  assert(!client.logEvent("before_begin"));
  client.run();
  assert(!client.logEvent("still_before_begin"));
  assert(client.begin());
  assert(!client.logEvent("Not_a_code"));
  assert(!client.logEvent("bad_utf8", "\xC3"));
  assert(!client.logEvent("too_long", std::string(97, 'x').c_str()));
  char message[] = "Above 80 C";
  assert(FLOVA_LOG_EVENT(client, "temperature_high", message));
  message[0] = 'x';
  assert(!FLOVA_LOG_EVENT(client, "another_event"));
  client.run(); // no listener, network, clock, or server required for capture
  assert(link.logReports.empty());
  assert(link.customReports.empty());
  link.online = true;
  client.run(); // Peer did not advertise capabilities.
  assert(link.logReports.empty());
  assert(link.customReports.size() == 1);
  const auto custom = link.customReports[0];
  assert(strcmp(custom.code, "temperature_high") == 0);
  assert(strcmp(custom.message, "Above 80 C") == 0);
  link.logSupport = true;
  client.run();
  assert(link.logReports.size() == 1 && link.logReports[0].code == 0);
  const auto boot = link.logReports[0];
  assert(boot.sequence == 1 && boot.uptimeMs == 1 && boot.messageId);
  assert(custom.bootId == boot.bootId && custom.sequence == 2 && custom.messageId != boot.messageId);
  testNow += 4999;
  client.run();
  assert(link.logReports.size() == 1);
  assert(link.customReports.size() == 1);
  testNow += 1;
  link.online = false;
  client.run();
  assert(link.customReports.size() == 1);
  link.online = true;
  client.run();
  assert(link.logReports.size() == 2 && link.logReports.back().messageId == boot.messageId);
  assert(link.logReports.back().sequence == boot.sequence);
  assert(link.customReports.size() == 2 && link.customReports.back().messageId == custom.messageId);
  link.logAck = boot.messageId;
  link.customAck = custom.messageId;
  client.run();
  client.run();
  // Internal stage/ready/link transitions do not create operational noise.
  assert(link.logReports.size() == 2);
  assert(FLOVA_LOG_EVENT(client, "another_event"));
  client.run();
  assert(link.customReports.size() == 3 && link.customReports.back().message[0] == '\0');
  testNow = 1;
}

void verifyLifecycleRegressions() {
  const uint32_t savedNow = testNow;
  // 1. beginNetworkSetup() clears stale lastError() to "".
  {
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    for (unsigned i = 0; i < 128 && !client.runtimeReady(); ++i) client.run();
    CHECK(client.beginNetworkSetup());
    link.maintenanceReadyNow = true;
    link.maintenanceFailedNow = true;
    client.run();
    CHECK(strcmp(client.lastError(), "network_setup_drain_failed") == 0);
    link.maintenanceFailedNow = false;
    CHECK(client.beginNetworkSetup());
    CHECK(strcmp(client.lastError(), "") == 0);
  }
  // 2. Reboot with both valid "config" and leftover "prov_pending" discards "prov_pending".
  {
    TestStorage storage; seedRuntimeConfiguration(storage);
    flova::ProvisioningHandoffImage pending = {};
    flova::ProvisioningState handoff = {};
    CHECK(flova::copyBounded("tls://device.test", handoff.linkUrl, true));
    CHECK(flova::copyBounded("stale-token", handoff.token, true));
    CHECK(flova::copyBounded("stale-secret", handoff.linkSecret, true));
    flova::makeProvisioningImage(handoff, pending);
    CHECK(flova::verifyProvisioningImage(pending));
    storage.records["prov_pending"] = std::vector<uint8_t>(
        reinterpret_cast<const uint8_t*>(&pending),
        reinterpret_cast<const uint8_t*>(&pending) + sizeof(pending));
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    CHECK(client.lifecycle() == FlovaLifecycle::Runtime);
    CHECK(!client.provisioning());
    CHECK(!storage.records.count("prov_pending"));
  }
  // 3. Invalid 2nd SoftAP handoff during provisioningDuringNetworkStart_ keeps pending_.
  {
    TestStorage storage;
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    provisioning.keepProvisioningDuringNetworkStart = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    CHECK(client.provision(flova::ProvisioningHandoff("tls://device.test", "good-token")) ==
          FlovaProvisioningResponse::Accepted);
    client.run(); // enters WaitingForNetwork with provisioningDuringNetworkStart_ = true
    CHECK(client.lifecycle() == FlovaLifecycle::WaitingForNetwork);
    CHECK(client.provisioning());
    const auto savedPending = storage.records.at("prov_pending");
    CHECK(client.provision(flova::ProvisioningHandoff("", "")) ==
          FlovaProvisioningResponse::Invalid);
    CHECK(client.provisioning());
    CHECK(storage.records.at("prov_pending") == savedPending);
    network.online = tlsClock.clockReady = true;
    client.run(); // stops provisioning
    client.run(); // starts bootstrap using original pending_
    CHECK(client.lifecycle() == FlovaLifecycle::Bootstrapping);
  }
  // 4. serviceOtaBoot() in Candidate at testNow == 0 does not roll back early,
  //    and rolls back after 120000 ms even while disconnected.
  {
    testNow = 0;
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    link.bootState = FlovaOtaBootState::Candidate;
    network.online = tlsClock.clockReady = true;
    link.online = false;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    client.run();
    CHECK(link.otaRollbacks == 0);
    testNow = 119999;
    client.run();
    CHECK(link.otaRollbacks == 0);
    testNow = 120000;
    client.run();
    CHECK(link.otaRollbacks == 1);
  }
  // 5. serviceOtaInstall() finishes cleanly if takeOtaInstallResult() returns false.
  {
    testNow = 1;
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    client.setOtaEnabled(true);
    CHECK(client.begin(true));
    for (unsigned i = 0; i < 128 && !client.runtimeReady(); ++i) client.run();
    link.otaAsync = true;
    link.otaWorkerRunning = false;
    link.otaResultAvailable = false;
    link.otaOffer.installId.present = link.otaOffer.releaseId.present = true;
    link.otaOffer.sizeBytes = 512;
    strcpy(link.otaOffer.url, "https://example.test/firmware.bin");
    strcpy(link.otaOffer.version, "0.0.1-test");
    client.run();
    link.maintenanceReadyNow = true;
    client.run(); // enters Installing
    client.run(); // takeOtaInstallResult returns false -> DownloadFailed
    client.run(); // publishes pending OTA error report
    CHECK(link.otaResultsTaken == 1);
    CHECK(link.maintenanceEnds == 1);
    CHECK(!storage.records.count("ota_pending"));
    CHECK(link.otaReports.size() == 2);
    CHECK(link.otaReports.back().status == FlovaLinkResultStatus::Error);
    CHECK(strcmp(link.otaReports.back().errorCode, "ota_download_failed") == 0);
  }
  // 6. OTA offer with !offer.installId.present is ignored without reporting error.
  {
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    client.setOtaEnabled(true);
    CHECK(client.begin(true));
    for (unsigned i = 0; i < 128 && !client.runtimeReady(); ++i) client.run();
    link.forceOtaOffer = true;
    link.otaOffer = {};
    link.otaOffer.installId.present = false;
    link.otaOffer.sizeBytes = 512;
    strcpy(link.otaOffer.url, "https://example.test/firmware.bin");
    client.run();
    client.run();
    CHECK(link.otaReports.empty());
    CHECK(link.maintenanceBegins == 0);
    CHECK(!storage.records.count("ota_pending"));
  }
  // 7. Pass 2: in-place startProvisioning() from Runtime cleanly detaches/resets
  //    Device and FlovaSettingsStore so re-provisioning succeeds.
  {
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    auto mode = client.setting<int64_t>("mode", 0);
    CHECK(client.begin(true));
    for (unsigned i = 0; i < 128 && !client.runtimeReady(); ++i) client.run();
    CHECK(client.runtimeReady());
    CHECK(client.startProvisioning());
    CHECK(client.lifecycle() == FlovaLifecycle::Setup);
    CHECK(client.provision(flova::ProvisioningHandoff("tls://device.test", "new-token")) ==
          FlovaProvisioningResponse::Accepted);
    client.run();
    client.run();
    link.identityReady = true;
    client.run();
    CHECK(client.lifecycle() == FlovaLifecycle::Runtime);
    CHECK(mode.valid());
  }
  // 8. Pass 2: OTA offer survives transient publishOtaReport(Accepted) backpressure.
  {
    testNow = 1;
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    client.setOtaEnabled(true);
    CHECK(client.begin(true));
    for (unsigned i = 0; i < 128 && !client.runtimeReady(); ++i) client.run();
    link.rejectOtaReports = 1;
    link.otaOffer.installId.present = link.otaOffer.releaseId.present = true;
    link.otaOffer.sizeBytes = 512;
    strcpy(link.otaOffer.url, "https://example.test/firmware.bin");
    strcpy(link.otaOffer.version, "0.0.2-test");
    client.run(); // enters Accepting (ota_pending kept)
    CHECK(storage.records.count("ota_pending") == 1);
    CHECK(link.otaReports.empty());
    CHECK(link.maintenanceBegins == 0);
    client.run(); // retries Accepted -> enters Draining
    CHECK(link.otaReports.size() == 1);
    CHECK(link.otaReports.front().status == FlovaLinkResultStatus::Accepted);
    CHECK(link.maintenanceBegins == 1);
    link.maintenanceReadyNow = true;
    client.run(); // Synchronous installer returns DownloadFailed.
    client.run();
    CHECK(link.otaReports.size() == 2);
    CHECK(link.otaReports.back().status == FlovaLinkResultStatus::Error);
    CHECK(link.otaReports.front().messageId != link.otaReports.back().messageId);
  }
  testNow = savedNow;
}

void verifyFactoryResetConfirmation() {
  const uint32_t savedNow = testNow;
  auto makeResetCommand = [](const char* id) {
    flova::Message req;
    req.kind = flova::MessageKind::WriteRequest;
    req.datastreamId = FLOVA_FACTORY_RESET_DATASTREAM_ID;
    req.value = flova::Value::from(true);
    flova::Value::copy(req.commandId, id);
    return req;
  };
  // The poll starts before expiry. The decision must use the time of the
  // frame, even when the board loop consumes a timely ACK after expiry.
  enum class Action { Ack, DuplicateThenAck, AuthRejected, Idle };
  struct TimedLink final : TestLink {
    Action action = Action::Idle;
    uint32_t delayMs = 0;
    uint32_t errorReadMs = 0;
    flova::Message request;
    const char* connectionError() const override {
      if (customError) testNow += errorReadMs;
      return TestLink::connectionError();
    }
    void poll() override {
      if (!delayMs) return;
      testNow += delayMs;
      delayMs = 0;
      if (action == Action::AuthRejected) {
        online = false;
        customError = "link_auth_rejected";
      } else if (action != Action::Idle) {
        flova::Message ack;
        ack.kind = flova::MessageKind::Acknowledgement;
        ack.messageId = lastSentMessageId;
        if (action == Action::DuplicateThenAck) inject(request);
        inject(ack);
        testNow += 2;
      }
    }
  };
  struct Scenario { Action action; uint32_t elapsed, errorReadMs; };
  const Scenario scenarios[] = {
    {Action::Ack, 59999, 0}, {Action::Ack, 60000, 0}, {Action::Ack, 60001, 0},
    {Action::DuplicateThenAck, 60001, 0}, {Action::Idle, 60001, 0},
    {Action::AuthRejected, 59999, 0}, {Action::AuthRejected, 59999, 1},
    {Action::AuthRejected, 60001, 0}
  };
  for (const auto& scenario : scenarios) {
    testNow = 100;
    TestStorage storage; seedRuntimeConfiguration(storage);
    TimedLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin());
    link.request = makeResetCommand("fr-during-poll");
    link.inject(link.request);
    testNow += 59998;
    link.action = scenario.action;
    link.delayMs = scenario.elapsed - 59998;
    link.errorReadMs = scenario.errorReadMs;
    client.run();
    CHECK(link.resetReplies == 1);
    if (scenario.elapsed + scenario.errorReadMs < 60000) {
      CHECK(client.restartReason() == FlovaRestartReason::FactoryReset);
      CHECK(storage.records.empty());
    } else {
      CHECK(!client.restartRequired() && storage.records.count("config"));
      CHECK(client.device().factoryResetStatus() == flova::CommandResultStatus::Unknown);
      client.run();
      CHECK(!client.restartRequired() && storage.records.count("config"));
      CHECK(client.device().commandResultStatus(link.request.commandId) ==
            flova::CommandResultStatus::Expired);
    }
  }
  // 1. Does NOT wipe after 5000ms without ack; wipes once Acknowledgement arrives.
  {
    testNow = 100;
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    for (unsigned i = 0; i < 64 && !client.runtimeReady(); ++i) client.run();
    CHECK(client.runtimeReady());
    client.setOtaEnabled(true);
    link.inject(makeResetCommand("fr-ack-1"));
    link.otaOffer.installId.present = link.otaOffer.releaseId.present = true;
    link.otaOffer.sizeBytes = 512;
    strcpy(link.otaOffer.url, "https://example.test/firmware.bin");
    strcpy(link.otaOffer.version, "0.0.3-test");
    const uint64_t replyId = link.lastSentMessageId;
    CHECK(replyId != 0);
    testNow += 5500;
    client.run();
    CHECK(link.otaReports.empty() && !storage.records.count("ota_pending"));
    CHECK(!client.restartRequired());
    CHECK(storage.records.count("config") == 1);
    flova::Message ack;
    ack.kind = flova::MessageKind::Acknowledgement;
    ack.messageId = replyId;
    link.inject(ack);
    client.run();
    CHECK(client.restartRequired());
    CHECK(client.restartReason() == FlovaRestartReason::FactoryReset);
    CHECK(storage.records.empty());
  }
  // 2. Rejection aborts factoryResetPending_ without wiping storage or restarting.
  {
    testNow = 100;
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    for (unsigned i = 0; i < 64 && !client.runtimeReady(); ++i) client.run();
    link.inject(makeResetCommand("fr-rej-1"));
    const uint64_t replyId = link.lastSentMessageId;
    CHECK(replyId != 0);
    flova::Message rej;
    rej.kind = flova::MessageKind::Rejection;
    rej.messageId = replyId;
    link.inject(rej);
    // An explicit rejection wins over an authentication error in the same poll.
    link.online = false;
    link.customError = "link_auth_rejected";
    client.run();
    CHECK(!client.restartRequired());
    CHECK(storage.records.count("config") == 1);
    testNow += 65000;
    client.run();
    CHECK(!client.restartRequired());
    CHECK(storage.records.count("config") == 1);
  }
  // 3. link_auth_rejected while waiting for ack triggers factoryReset().
  {
    testNow = 100;
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    for (unsigned i = 0; i < 64 && !client.runtimeReady(); ++i) client.run();
    link.inject(makeResetCommand("fr-auth-rej-1"));
    link.online = false;
    link.customError = "link_auth_rejected";
    client.run();
    CHECK(client.restartRequired());
    CHECK(client.restartReason() == FlovaRestartReason::FactoryReset);
    CHECK(storage.records.empty());
  }
  // 4. The confirmation deadline survives millis() rollover.
  {
    testNow = UINT32_MAX - 1000;
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    for (unsigned i = 0; i < 64 && !client.runtimeReady(); ++i) client.run();
    link.inject(makeResetCommand("fr-timeout-1"));
    const uint64_t replyId = link.lastSentMessageId;
    testNow += 60000;
    client.run();
    CHECK(!client.restartRequired());
    CHECK(storage.records.count("config") == 1);
    CHECK(!client.device().commandResultsPending());
    CHECK(client.device().commandResultStatus("fr-timeout-1") == flova::CommandResultStatus::Expired);
    CHECK(link.resetReplies == 1);
    link.online = false;
    client.run();
    CHECK(client.beginNetworkSetup());
    client.endNetworkSetup();
    link.online = true;
    testNow += 2000;
    client.run();
    link.inject(makeResetCommand("fr-timeout-1"));
    flova::Message late;
    late.kind = flova::MessageKind::Acknowledgement;
    late.messageId = replyId;
    link.inject(late);
    client.run();
    CHECK(link.resetReplies == 1 && !client.restartRequired());
    CHECK(storage.records.count("config") == 1);
  }
  // 5. A single Link poll can settle the reset and immediately reuse its slot.
  {
    TestStorage storage; seedRuntimeConfiguration(storage);
    TestLink link; TestClock clock; TestLogger logger; TestEntropy entropy;
    TestIdentity identity; TestNetwork network; TestTlsClock tlsClock;
    TestProvisioning provisioning; TestHardware hardware;
    network.online = tlsClock.clockReady = link.online = true;
    FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                       clock, logger, entropy, hardware);
    CHECK(client.begin(true));
    link.inject(makeResetCommand("fr-burst"));
    flova::Message ack;
    ack.kind = flova::MessageKind::Acknowledgement;
    ack.messageId = link.lastSentMessageId;
    flova::Message other;
    other.kind = flova::MessageKind::WriteRequest;
    for (unsigned i = 1; i < FLOVA_COMMAND_DEDUP_CAPACITY; ++i) {
      snprintf(other.commandId, sizeof(other.commandId), "other-%u", i);
      link.inject(other);
    }
    link.inject(ack);
    flova::Value::copy(other.commandId, "next");
    link.inject(other);
    client.run();
    CHECK(client.restartReason() == FlovaRestartReason::FactoryReset);
    CHECK(storage.records.empty());
  }
  testNow = savedNow;
}

}  // namespace

int main() {
  verifyLegacyTextSettings();
  verifyLiveSettings();
  assert(verifyManagedClaimAfterReset());
  verifyOtaInstall(true, false, flova::OtaInstallResult::Installed);
  verifyOtaInstall(true, false, flova::OtaInstallResult::HashMismatch);
  verifyOtaInstall(false, false, flova::OtaInstallResult::Installed);
  verifyOtaInstall(true, true, flova::OtaInstallResult::Installed);
  verifyManagedRecovery();
  verifyManagedStreams();
  verifyLinkReuse();
  verifyOfflineLifecycleReplay();
  TestLink link;
  TestStorage storage;
  TestClock clock;
  TestLogger logger;
  TestEntropy entropy;
  TestIdentity identity;
  TestNetwork network;
  TestTlsClock tlsClock;
  TestProvisioning provisioning;
  TestHardware hardware;
  FlovaClient client(link, provisioning, network, tlsClock, identity, storage,
                     clock, logger, entropy, hardware);
  Observer observer;

  client.setStatusListener(observe, &observer);
  assert(client.begin(false));
  client.run();
  assert(observer.count == 1);
  assert(observer.kinds[0] == FlovaStatusEventKind::LifecycleChanged);
  assert(observer.last.lifecycle == FlovaLifecycle::AwaitingProvisioning);
  assert(!observer.last.linkConnected);
  assert(!observer.last.ready);

  network.online = true;
  tlsClock.clockReady = true;
  link.online = true;
  client.run();
  assert(observer.count == 3);
  assert(observer.kinds[1] == FlovaStatusEventKind::NetworkChanged);
  assert(observer.kinds[2] == FlovaStatusEventKind::LinkChanged);
  assert(observer.last.linkConnected);
  assert(!observer.last.ready);

  link.handshakePaused = true;
  client.run();
  link.handshakePaused = false;
  client.run();
  assert(observer.count == 3);

  link.online = false;
  client.run();
  assert(observer.count == 4);
  assert(observer.kinds[3] == FlovaStatusEventKind::LinkChanged);
  assert(!observer.last.linkConnected);

  assert(!client.setFirmwareTarget("invalid target"));
  client.run();
  assert(observer.count == 5);
  assert(observer.kinds[4] == FlovaStatusEventKind::ErrorChanged);
  assert(strcmp(observer.last.errorCode, "invalid_firmware_target") == 0);

  FlovaStatusSnapshot snapshot = {};
  client.status(snapshot);
  assert(snapshot.lifecycle == FlovaLifecycle::AwaitingProvisioning);
  assert(strcmp(snapshot.errorCode, "invalid_firmware_target") == 0);
  link.beginMaintenance();
  client.run();
  CHECK(observer.count == 6);
  CHECK(observer.kinds[5] == FlovaStatusEventKind::MaintenanceChanged);
  CHECK(observer.last.maintenance);
  link.endMaintenance();
  client.run();
  CHECK(observer.count == 7);
  CHECK(observer.kinds[6] == FlovaStatusEventKind::MaintenanceChanged);
  CHECK(!observer.last.maintenance);
  verifySameVersionOta();
  verifyInterruptedOta();
  verifyOtaAcceptanceDeadline();
  verifyRunningReleaseAfterFailedOffer();
  verifyOtaActivationReportOrdering();
  verifyPowerDownPreparation();
  verifyCredentialOnlyBoot();
  verifyFreshSetup();
  verifyPendingClaimMemoryFailure();
  if (!verifyBootstrapRecovery()) return 1;
  verifyNetworkSetup();
  verifyLifecycleRegressions();
  verifyFactoryResetConfirmation();
  return 0;
}
