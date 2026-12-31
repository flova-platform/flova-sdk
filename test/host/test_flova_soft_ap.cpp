#define PROGMEM
#define F(text) text
#define PSTR(text) text
#include <FlovaSoftApProvisioning.h>
#undef PSTR
#undef F
#undef PROGMEM

#include <cassert>
#include <functional>
#include <map>
#include <string>

namespace {
struct Storage : flova::Storage {
  flova::WifiRuntimeData saved = {};
  bool failWrite = false;
  unsigned writes = 0;

  bool read(const char* key, void* out, size_t size) override {
    if (!strcmp(key, "prov_error")) {
      assert(size == flova::kProvisioningErrorBytes);
      strcpy(static_cast<char*>(out), "network_timeout");
      return true;
    }
    if (strcmp(key, "wifi") || size != sizeof(saved) || !saved.ssid[0]) return false;
    memcpy(out, &saved, size);
    return true;
  }
  bool write(const char* key, const void* input, size_t size) override {
    assert(!strcmp(key, "wifi") && size == sizeof(saved));
    ++writes;
    if (failWrite) return false;
    memcpy(&saved, input, size);
    return true;
  }
  bool remove(const char* key) override {
    if (!strcmp(key, "wifi")) saved = {};
    return true;
  }
};

struct Network : FlovaWifiNetworkRuntime {
  bool connected() const override { return true; }
  bool connectWifi(const flova::WifiRuntimeData&) override { return true; }
};

struct Server {
  static Server* active;
  std::map<std::string, std::function<void()>> routes;
  std::string body, response;
  int status = 0;
  bool local = true;

  explicit Server(int port) { assert(port == 80); }
  void begin() { active = this; }
  void stop() { active = nullptr; }
  void handleClient() {}
  void on(const char* path, int method, std::function<void()> handler) {
    routes[std::to_string(method) + path] = handler;
  }
  const std::string& arg(const char*) const { assert(local); return body; }
  void sendHeader(const char*, const char*) {}
  void send(int code, const char* = nullptr, const char* text = "") {
    status = code;
    response = text;
  }
  void send_P(int code, const char* type, const char* text) { send(code, type, text); }

  int request(const char* route, const std::string& input = "") {
    body = input;
    status = 0;
    routes.at(route)();
    return status;
  }
};
Server* Server::active = nullptr;

struct Board {
  using Storage = ::Storage;
  using Session = flova::detail::SoftApSession<Server>;
  enum { get = 1, post = 2 };
  static bool allowedClient(Server& server) { return server.local; }
  static bool start(const char*) { return true; }
  static bool stop(FlovaPhaseStorage<Session>& session) { session.reset(); return true; }
  static void reportFailure(Storage&, flova::detail::ManagedClaim::Submission) {}
};

FlovaProvisioningResponse submit(void* ctx, const flova::ProvisioningHandoff& input) {
  assert(!strcmp(input.token, "test-claim"));
  return *static_cast<FlovaProvisioningResponse*>(ctx);
}
const char* claim = R"({"wifi_ssid":"one","link_url":"tls://example.test","token":"test-claim"})";
const char* wifi = R"({"wifi_ssid":"two"})";

template <bool Recovery>
void verifySetup() {
  Storage storage;
  flova::detail::SoftApProvisioning<Board, Recovery> portal(storage);
  auto reply = FlovaProvisioningResponse::Accepted;
  assert(portal.begin(submit, &reply) && portal.startProvisioning());
  auto& server = *Server::active;
  assert(server.routes.size() == (Recovery ? 6 : 4));
  server.local = false;
  for (const auto& route : server.routes)
    assert(server.request(route.first.c_str(), claim) == 403);
  assert(!storage.writes);
  server.local = true;
  if (Recovery) {
    assert(server.request("2/wifi/cancel") == 409);
    assert(server.response == R"({"error":"wifi_cancel_unavailable"})");
  }
  assert(server.request("1/setup") == 200 && server.response == flova::kSoftApSetupPage);
  assert(server.request("1/status") == 200 && server.response.find("network_timeout") != std::string::npos);
  assert(server.request("2/provision", wifi) == 400 && !storage.writes);
  if (Recovery) assert(server.request("2/wifi", wifi) == 400);
  storage.failWrite = true;
  assert(server.request("2/provision", claim) == 500);
  storage.failWrite = false;
  reply = FlovaProvisioningResponse::StorageFailed;
  assert(server.request("2/provision", claim) == 500 && storage.saved.ssid[0]);
  reply = FlovaProvisioningResponse::Invalid;
  assert(server.request("2/provision", claim) == 400 && !storage.saved.ssid[0]);
  reply = FlovaProvisioningResponse::Accepted;
  assert(server.request("2/provision", claim) == 202 && !strcmp(storage.saved.ssid, "one"));
  assert(server.response == R"({"ok":true,"status":"accepted"})");
  portal.clearHandler();
  assert(server.request("2/provision", claim) == 400 && storage.writes == 4);

  Network network;
  FlovaWifiRecovery recovery(storage, network);
  assert(recovery.begin());
  assert(portal.startWifiSetup(recovery) == Recovery);
  if (Recovery) {
    auto& recoveryServer = *Server::active;
    assert(recoveryServer.request("1/") == 200 && recoveryServer.response == flova::kWifiRecoveryPage);
    assert(recoveryServer.request("2/provision", claim) == 409);
    assert(recoveryServer.request("2/wifi", claim) == 400);
    assert(recoveryServer.request("2/wifi", std::string(256, ' ')) == 400);
    assert(recoveryServer.request("2/wifi", wifi) == 202);
    assert(recoveryServer.request("2/wifi", wifi) == 400);
    assert(recoveryServer.request("1/status") == 200);
    assert(recoveryServer.response == R"({"status":"wifi_setup","testing":true,"error":""})");
    assert(recoveryServer.request("2/wifi/cancel") == 202);
    assert(recovery.state() == FlovaWifiRecovery::State::Cancelled);
    recovery.reset();
    assert(recoveryServer.request("2/wifi/cancel") == 409);
    assert(recovery.state() == FlovaWifiRecovery::State::Idle);
    assert(recovery.begin());
    assert(recoveryServer.request("2/wifi", R"({"wifi_ssid":"one"})") == 202);
    recovery.run(1);
    recovery.run(2);
    assert(recovery.state() == FlovaWifiRecovery::State::Committed);
    assert(recoveryServer.request("2/wifi/cancel") == 409);
    assert(recovery.state() == FlovaWifiRecovery::State::Committed);
    assert(!strcmp(storage.saved.ssid, "one") && storage.writes == 4);
  }
  assert(portal.stopProvisioning() && !Server::active);
}
}  // namespace

int main() {
  verifySetup<true>();
  verifySetup<false>();
}
