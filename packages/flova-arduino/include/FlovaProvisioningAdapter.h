#pragma once

#include <stddef.h>
#include <stdint.h>

#include <FlovaDevice.h>
#include <FlovaConfiguration.h>
#include <FlovaProvisioningHandoff.h>

enum class FlovaProvisioningResponse : uint8_t {
  Invalid,
  Accepted,
  StorageFailed,
};

typedef FlovaProvisioningResponse (*FlovaProvisioningHandler)(
    void* context, const flova::ProvisioningHandoff& input);

// Temporary setup-channel ownership only. Runtime networking, TLS clock
// readiness, and board identity use separate service contracts.
class FlovaProvisioningAdapter {
 public:
  virtual ~FlovaProvisioningAdapter() {}
  virtual bool linkSecret(const char*, char (&output)[flova::kSecretTextBytes],
                          FlovaEntropySource& entropy) {
    return flova::generateSecret(output, entropy);
  }
  virtual bool begin(FlovaProvisioningHandler, void*) { return true; }
  // Persist invalidation before the reset command can be acknowledged.
  virtual bool invalidateOfflineAccess() { return true; }
  virtual void clearHandler() {}
  virtual void loop() {}
  virtual bool startProvisioning() { return false; }
  virtual bool stopProvisioning() { return true; }
  // SoftAP provisioning keeps its channel alive while the station associates.
  // BLE and application-owned provisioning retain the stop-before-network
  // lifecycle because they may own mutually exclusive board resources.
  virtual bool stopAfterNetworkConnected() const { return false; }
  // Some setup transports release resources that can only be reacquired after
  // a board restart. The board composition, not the adapter, owns that restart.
  virtual bool requiresRestartBeforeProvisioning() const { return false; }
};
