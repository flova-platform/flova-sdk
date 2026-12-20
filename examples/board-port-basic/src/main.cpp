#include <FlovaDatastreamHelpers.h>

// Replace these four stubs with your transport, storage, clock and logger.
class BoardLink : public flova::Link {
 public:
  explicit BoardLink(uint32_t bootNonce) : bootNonce_(bootNonce) {}
  bool begin() override { return true; }
  bool connected() const override { return online_; }
  bool send(const flova::Message&) override { return online_; }
  void poll() override {}
  void setReceiver(flova::MessageReceiver receiver, void* context) override { receiver_ = receiver; context_ = context; }
  uint32_t messageNonce() const override { return bootNonce_; }
 private:
  bool online_ = true;
  flova::MessageReceiver receiver_ = 0;
  void* context_ = 0;
  uint32_t bootNonce_;
};

class BoardStorage : public flova::Storage {
 public:
  bool read(const char*, void*, size_t) override { return false; }
  bool write(const char*, const void*, size_t) override { return true; }
  bool remove(const char*) override { return true; }
  flova::StorageInfo capabilities() const override {
    flova::StorageInfo value;
    value.usableBytes = 32 * 1024;  // Excludes credentials and filesystem reserve.
    value.availableBytes = value.usableBytes;
    value.maxRecordBytes = 1024;
    value.eraseBlockBytes = 4096;
    value.writeGranularity = 4;
    value.persistent = true;
    value.wearSensitive = true;
    return value;
  }
};

class BoardClock : public flova::Clock { public: uint64_t milliseconds() const override { return 0; } };
class BoardLogger : public flova::Logger { public: void log(const char*) override {} };

// Generate a fresh, nonzero random nonce on each boot in production.
BoardLink link(0x43555354UL);
BoardStorage storage;
BoardClock clockSource;
BoardLogger logger;
flova::Device flovaDevice(link, storage, clockSource, logger);
auto relay = FLOVA_DATASTREAM(flovaDevice, bool, "relay");

static flova::WriteResult setRelay(void* context, bool enabled) {
  // Apply the output here and reject the write if the hardware fails.
  (void)context;
  (void)enabled;
  return flova::WriteResult::accept();
}

int main() {
  FLOVA_ON_WRITE(relay, setRelay, nullptr);
  if (!flovaDevice.begin()) return 1;

  // Local and remote writes use the same handler.
  FLOVA_WRITE(relay, true);
  for (;;) flovaDevice.run();
}
