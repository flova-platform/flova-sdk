#pragma once

#include <stdint.h>

#include <FlovaLinkMessages.h>

enum class FlovaLifecycle : uint8_t {
  Idle,
  AwaitingProvisioning,
  Setup,
  WaitingForNetwork,
  Backoff,
  Bootstrapping,
  RestartRequired,
  RestartScheduled,
  Runtime,
  Failed,
};

// Board code owns the actual power state. This status only reports whether
// Flova has safely quiesced its Link work before that board shuts down.
enum class FlovaPowerDownStatus : uint8_t {
  Busy,
  Draining,
  Ready,
  Failed,
};

enum class FlovaRestartReason : uint8_t {
  None,
  OtaActivation,
  ResourceRecovery,
  ProvisioningRecovery,
  FactoryReset,
};

typedef void (*FlovaRestartHandler)(void* context, FlovaRestartReason reason);

enum class FlovaStatusEventKind : uint8_t {
  LifecycleChanged,
  NetworkChanged,
  LinkChanged,
  ReadyChanged,
  ConfigurationChanged,
  ErrorChanged,
  MaintenanceChanged,
};

struct FlovaStatusSnapshot {
  FlovaLifecycle lifecycle;
  bool networkConnected;
  bool tlsReady;
  bool linkConnected;
  bool runtimeReady;
  bool ready;
  bool maintenance;
  FlovaRestartReason restartReason;
  uint32_t configurationGeneration;
  char errorCode[FLOVA_LINK_CODE_BYTES];
};

struct FlovaStatusEvent {
  FlovaStatusEventKind kind;
  FlovaStatusSnapshot previous;
  FlovaStatusSnapshot current;
};

typedef void (*FlovaStatusListener)(void* context,
                                    const FlovaStatusEvent& event);
