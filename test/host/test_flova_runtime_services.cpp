#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include <FlovaProvisioningAdapter.h>
#include <FlovaRuntimeServices.h>
#include <FlovaConfigurationActivation.h>

static_assert(sizeof(flova::ConfigurationActivation) <= sizeof(FlovaLinkConfigurationReport) + 8,
              "configuration activation exceeded its fixed state budget");

namespace {

struct ActivationLink {
  bool accept = false;
  bool ready = false;
  bool failed = false;
  unsigned reports = 0;
  unsigned drains = 0;
  unsigned disconnects = 0;
  void pollBootstrap() {}
  bool publishConfigurationReport(const FlovaLinkConfigurationReport& report) {
    if (report.generation != 2 || report.messageId != 42) abort();
    ++reports;
    return accept;
  }
  void beginMaintenance() { ++drains; }
  bool maintenanceReady() { return ready; }
  bool maintenanceFailed() const { return failed; }
  void disconnect() { ++disconnects; }
};

void verifyConfigurationActivation() {
  using Result = flova::ConfigurationActivation::RestartResult;
  flova::ConfigurationActivation activation;
  ActivationLink link;
  activation.report().generation = 2;
  activation.report().messageId = 42;
  if (activation.serviceRestart(link, 0) != Result::Pending) abort();

  activation.submitReply(link);
  if (!activation.replyPending() || link.reports != 1) abort();
  link.accept = true;
  activation.retryReply(link);
  activation.retryReply(link);
  if (activation.pending() || link.reports != 2) abort();

  link = ActivationLink();
  activation.beginRestart(100);
  if (activation.serviceRestart(link, 101) != Result::Pending ||
      link.drains != 0 || link.disconnects != 0) abort();
  link.accept = true;
  if (activation.serviceRestart(link, 102) != Result::Pending ||
      link.drains != 1 || link.reports != 2) abort();
  // Never enqueue the accepted ACK twice while waiting for the drain.
  if (activation.serviceRestart(link, 103) != Result::Pending || link.reports != 2) abort();
  link.ready = true;
  if (activation.serviceRestart(link, 104) != Result::Drained || activation.pending()) abort();

  link = ActivationLink();
  activation.beginRestart(UINT32_MAX - 1000);
  if (activation.serviceRestart(link, 3998) != Result::Pending ||
      activation.serviceRestart(link, 3999) != Result::DrainFailed ||
      link.disconnects != 1 || link.drains != 0) abort();

  link = ActivationLink();
  link.accept = link.ready = link.failed = true;
  activation.beginRestart(0);
  if (activation.serviceRestart(link, 1) != Result::DrainFailed || activation.pending()) abort();
}

class TestProvisioning final : public FlovaProvisioningAdapter {
 public:
  TestProvisioning() : started(false), stopped(false) {}
  bool startProvisioning() override { started = true; return true; }
  bool stopProvisioning() override { stopped = true; return true; }
  bool stopAfterNetworkConnected() const override { return true; }
  bool started;
  bool stopped;
};

class TestNetwork final : public FlovaNetworkRuntime {
 public:
  TestNetwork() : began(false), online(false) {}
  bool begin() override { began = true; online = true; return true; }
  bool connected() const override { return online; }
  bool began;
  bool online;
};

class TestTlsClock final : public FlovaTlsClockBootstrap {
 public:
  TestTlsClock() : polled(false), networkWasConnected(false) {}
  void loop(bool connected) override { polled = true; networkWasConnected = connected; }
  bool ready() const override { return networkWasConnected; }
  bool polled;
  bool networkWasConnected;
};

class TestIdentity final : public FlovaBoardIdentity {
 public:
  bool hardwareId(char* output, size_t capacity) const override {
    static const char kId[] = "test-board";
    if (capacity < sizeof(kId)) return false;
    memcpy(output, kId, sizeof(kId));
    return true;
  }
  const char* firmwareTarget() const override { return "test-target"; }
};

}  // namespace

int main() {
  verifyConfigurationActivation();
  FlovaProvisioningAdapter passiveProvisioning;
  assert(!passiveProvisioning.stopAfterNetworkConnected());

  TestProvisioning provisioning;
  TestNetwork network;
  TestTlsClock tlsClock;
  TestIdentity identity;

  assert(provisioning.startProvisioning());
  assert(provisioning.started);
  assert(provisioning.stopAfterNetworkConnected());
  assert(!network.began);

  assert(network.begin());
  tlsClock.loop(network.connected());
  assert(provisioning.stopProvisioning());

  assert(provisioning.stopped);
  assert(network.connected());
  assert(tlsClock.polled);
  assert(tlsClock.ready());

  char hardwareId[16] = {};
  assert(identity.hardwareId(hardwareId, sizeof(hardwareId)));
  assert(strcmp(hardwareId, "test-board") == 0);
  assert(strcmp(identity.firmwareTarget(), "test-target") == 0);
  return 0;
}
