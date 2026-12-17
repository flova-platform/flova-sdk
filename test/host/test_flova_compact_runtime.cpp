#include <FlovaDatastreamHelpers.h>
#include <cassert>
#include <vector>

struct Storage : flova::Storage {
  unsigned writes = 0;
  bool read(const char*, void*, size_t) override { return false; }
  bool write(const char*, const void*, size_t) override { ++writes; return true; }
  bool remove(const char*) override { return true; }
};

struct Clock : flova::Clock {
  uint64_t now = 1;
  uint64_t milliseconds() const override { return now; }
};
struct Logger : flova::Logger { void log(const char*) override {} };
struct Link : flova::Link {
  flova::MessageReceiver receiver = nullptr;
  void* context = nullptr;
  std::vector<flova::Message> sent;
  bool paused = false;
  bool applicationPaused() const override { return paused; }
  bool begin() override { return true; }
  bool connected() const override { return true; }
  void poll() override {}
  uint32_t messageNonce() const override { return 123; }
  void setReceiver(flova::MessageReceiver r, void* c) override { receiver = r; context = c; }
  bool send(const flova::Message& message) override {
    if (message.kind == flova::MessageKind::StateUpdate) sent.push_back(message);
    return true;
  }
  void ack(uint64_t id) {
    flova::Message message;
    message.kind = flova::MessageKind::Acknowledgement;
    message.messageId = id;
    receiver(context, message);
  }
};
static unsigned hardwareWrites;
static flova::WriteResult writeText(flova::Text) { ++hardwareWrites; return flova::accept(); }
static void keyFor(unsigned i, char (&key)[49]) {
  memset(key, 'k', 48); key[48] = 0; key[0] = 'a' + i / 26; key[1] = 'a' + i % 26;
}
int main() {
  Storage storage; Link link; Clock clock; Logger logger;
  flova::Device device(link, storage, clock, logger);
  assert(device.begin());
  char key[49]; char text[257]; memset(text, 'v', sizeof(text)); text[sizeof(text) - 1] = 0;
  for (unsigned i = 0; i < 64; ++i) {
    keyFor(i, key);
    auto stream = device.datastream<flova::Text>(key);
    assert(stream.valid()); stream.onWrite(writeText);
    assert(stream.write(flova::Text(text)).accepted());
  }
  assert(device.datastreamCount() == 64 && hardwareWrites == 64);
  assert(!device.datastream<bool>("overflow").valid());
  device.run();
  assert(link.sent.size() == 4); // Window size, independent of stream count.
  const unsigned registrationWrites = storage.writes;
  keyFor(0, key);
  auto first = device.datastream<flova::Text>(key);
  const auto old = link.sent.front();
  assert(first.write(flova::Text("newer")).accepted());
  link.ack(old.messageId);
  assert(first.snapshot().dirty); // Old revision cannot acknowledge the new one.
  size_t acknowledged = 1;
  bool observed[65] = {}; observed[1] = true;
  for (unsigned turn = 0; turn < 100 && acknowledged < 65; ++turn) {
    while (acknowledged < link.sent.size()) {
      const auto message = link.sent[acknowledged++];
      observed[message.datastreamId] = true;
      link.ack(message.messageId);
    }
    device.run();
  }
  for (unsigned i = 1; i <= 64; ++i) assert(observed[i]);
  assert(!first.snapshot().dirty);
  link.paused = true;
  const unsigned pausedWrites = hardwareWrites;
  assert(!first.write(flova::Text("paused")).accepted());
  assert(hardwareWrites == pausedWrites && strcmp(first.value().c_str(), "newer") == 0);
  link.paused = false;
  assert(storage.writes == registrationWrites); // No flash writes per live sample.
  // Reopening an existing stream works even when flash reads fail.
  keyFor(32, key);
  assert(device.datastream<flova::Text>(key).valid());
  assert(device.datastreamCount() == 64);
  assert(strcmp(first.value().c_str(), "newer") == 0);
}
