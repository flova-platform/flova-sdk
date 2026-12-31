#include "FlovaConfiguration.h"
#include "FlovaEsp32StorageKey.h"
#include "FlovaLinkParsing.h"

#include <assert.h>
#include <string.h>

int main() {
  const uint8_t uuid[16] = {
      0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
      0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
  char text[37] = {};

  assert(flova::formatUuidText(uuid, text, sizeof(text)));
  assert(strcmp(text, "00112233-4455-6677-8899-aabbccddeeff") == 0);
  assert(!flova::formatUuidText(uuid, text, sizeof(text) - 1));

  // Pre-Link-v3 MQTT credential image. The storage version is independent
  // of the wire version. Pin the old checksum instead of regenerating it.
  static_assert(sizeof(flova::ConfigurationImage) == 472, "credential layout changed");
  flova::ConfigurationImage stored;
  memset(&stored, 0, sizeof(stored));
  stored.version = 3;
  strcpy(stored.configuration.deviceId, "00112233-4455-6677-8899-aabbccddeeff");
  strcpy(stored.configuration.linkUrl, "mqtts://mqtt.example:8883");
  strcpy(stored.configuration.linkSecret, "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
  stored.configuration.generation = 7;
  stored.checksum = 0x135d6437u;
  assert(stored.checksum == flova::configurationChecksum(stored.configuration));
  assert(!flova::verifyConfigurationImage(stored));  // unknown self-hosted mapping
  strcpy(stored.configuration.linkUrl, "mqtts://mqtt.flova.ir:8883");
  stored.checksum = flova::configurationChecksum(stored.configuration);
  assert(flova::verifyConfigurationImage(stored));
  assert(!strcmp(flova::nativeLinkUrl(stored.configuration.linkUrl), "tls://device.flova-cloud.xyz:9444"));
  assert(!strcmp(flova::nativeLinkUrl("tls://device.flova.ir:9444"), "tls://device.flova-cloud.xyz:9444"));
  assert(!strcmp(flova::nativeLinkUrl("tls://device.flova.ir.example:9444"), "tls://device.flova.ir.example:9444"));
  assert(!strcmp(flova::nativeLinkUrl("mqtts://mqtt.flova-cloud.xyz:8883"),
                 "tls://device.flova-cloud.xyz:9444"));
  stored.configuration.generation++;
  assert(!flova::verifyConfigurationImage(stored));
  strcpy(stored.configuration.linkUrl, "wss://device.example");
  stored.checksum = flova::configurationChecksum(stored.configuration);
  assert(!flova::verifyConfigurationImage(stored));

  flova::ProvisioningHandoff handoff("tls://device.example:9444",
                                     "short-lived-token");
  assert(strcmp(handoff.token, "short-lived-token") == 0);

  flova::ProvisioningState state = {};
  assert(flova::copyBounded(handoff.linkUrl, state.linkUrl, true));
  assert(flova::copyBounded(handoff.token, state.token, true));
  assert(flova::copyBounded("generated-secret", state.linkSecret, true));
  flova::ProvisioningHandoffImage image = {};
  flova::makeProvisioningImage(state, image);
  assert(flova::verifyProvisioningImage(image));
  image.handoff.token[0] = 'x';
  assert(!flova::verifyProvisioningImage(image));

  assert(flova::provisioningBootMode(false, true, true) ==
         flova::ProvisioningBootMode::InterruptedBootstrap);
  assert(flova::provisioningBootMode(true, true, true) ==
         flova::ProvisioningBootMode::Runtime);
  assert(flova::terminalProvisioningError("invalid_provision_token"));
  assert(flova::terminalProvisioningError("provision_token_expired"));
  assert(flova::terminalProvisioningError(
      "provision_token_attempts_exceeded"));
  assert(flova::terminalProvisioningError("provisioning_secret_mismatch"));
  assert(!flova::terminalProvisioningError("bootstrap_timeout"));
  assert(!flova::provisioningFailureNeedsSetup("bootstrap_timeout"));
  assert(!flova::provisioningFailureNeedsSetup("network_timeout"));
  assert(flova::provisioningFailureNeedsSetup("provision_token_expired"));
  assert(flova::provisioningFailureNeedsSetup("invalid_provision_token"));

  char storageKey[16] = {};
  assert(flova::makeNvsStorageKey("config", storageKey, sizeof(storageKey)) && !strcmp(storageKey, "cfg"));
  assert(flova::makeNvsStorageKey("settings", storageKey, sizeof(storageKey)) && !strcmp(storageKey, "st"));
  assert(flova::makeNvsStorageKey("recovery_lock", storageKey, sizeof(storageKey)) && !strcmp(storageKey, "rl"));
  assert(flova::makeNvsStorageKey("prov_pending", storageKey, sizeof(storageKey)) && !strcmp(storageKey, "pp"));
  assert(flova::makeNvsStorageKey("prov_error", storageKey, sizeof(storageKey)) && !strcmp(storageKey, "pe"));
  assert(flova::makeNvsStorageKey("ota_pending", storageKey, sizeof(storageKey)) && !strcmp(storageKey, "op"));
  assert(flova::makeNvsStorageKey("ota_previous", storageKey, sizeof(storageKey)) && !strcmp(storageKey, "ov"));
  assert(flova::makeNvsStorageKey("wifi", storageKey, sizeof(storageKey)) && !strcmp(storageKey, "wf"));
  assert(flova::makeNvsStorageKey("wifi_trial", storageKey, sizeof(storageKey)) && !strcmp(storageKey, "wt"));
  // Legacy/removed keys must no longer map.
  assert(!flova::makeNvsStorageKey("cfg_rejected", storageKey, sizeof(storageKey)));
  assert(!flova::makeNvsStorageKey("history.meta", storageKey, sizeof(storageKey)));
  assert(!flova::makeNvsStorageKey("history:0", storageKey, sizeof(storageKey)));
  assert(!flova::makeNvsStorageKey("cmd:0", storageKey, sizeof(storageKey)));
  assert(!flova::makeNvsStorageKey("dsid:0", storageKey, sizeof(storageKey)));
  assert(!flova::makeNvsStorageKey("flova_l_1_r_127", storageKey, sizeof(storageKey)));
  assert(!flova::makeNvsStorageKey("session", storageKey, sizeof(storageKey)));
  assert(!flova::makeNvsStorageKey("session.pending", storageKey, sizeof(storageKey)));
  assert(!flova::makeNvsStorageKey("unknown", storageKey, sizeof(storageKey)));

  // Regression: strict UUID hyphen positions, null URL, small sanitize buffer,
  // and unterminated ProvisioningHandoffImage::lastError.
  uint8_t parsedUuid[16] = {};
  assert(flova::detail::parseUuid("00112233-4455-6677-8899-aabbccddeeff", parsedUuid));
  assert(!flova::detail::parseUuid("----00112233445566778899aabbccddeeff", parsedUuid));
  assert(strcmp(flova::nativeLinkUrl(nullptr), "") == 0);
  char smallError[8] = {};
  flova::sanitizeProvisioningError("", smallError);
  assert(strcmp(smallError, "bootstr") == 0);
  memset(image.lastError, 'e', sizeof(image.lastError));
  assert(!flova::verifyProvisioningImage(image));

  return 0;
}
