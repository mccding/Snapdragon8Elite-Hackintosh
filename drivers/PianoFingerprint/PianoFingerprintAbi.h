// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_FINGERPRINT_ABI_H
#define PIANO_FINGERPRINT_ABI_H

#include <stdint.h>

#define PIANO_FP_SERVICE "PianoFingerprint"
#define PIANO_FP_ABI_VERSION 1u
#define PIANO_FP_OPEN_TYPE 0u
#define PIANO_FP_STORAGE_BASE "/private/var/piano/fingerprint/"
#define PIANO_FP_STORAGE_DEFAULT PIANO_FP_STORAGE_BASE "qtee-storage"
#define PIANO_FP_PATH_BYTES 256u
#define PIANO_FP_IMAGE_MAX 0x04000000u
#define PIANO_FP_PAYLOAD_MAX 0x0007d014u
#define PIANO_FP_IRQ_WAIT_MAX_MS 1000u

// All methods use IOConnectCallStructMethod. Address fields are 64-bit addresses
// in the calling task. Keep the buffers mapped until the synchronous call returns.
enum PianoFpSelector {
    PianoFpGetInfo = 0,
    PianoFpReset,
    PianoFpIrqRearm,
    PianoFpIrqWait,
    PianoFpQteeProbe,
    PianoFpQteeInit,
    PianoFpLoadTa,
    PianoFpSendRequest,
    PianoFpConfigureStorage,
    PianoFpSelectorCount
};

enum PianoFpState {
    PianoFpPowered = 1u << 0,
    PianoFpSensorReady = 1u << 1,
    PianoFpQteeReady = 1u << 2,
    PianoFpControllerReady = 1u << 3,
    PianoFpTransportFaulted = 1u << 4,
    PianoFpPollingIrq = 1u << 5
};

enum PianoFpListener {
    PianoFpListenerFs = 1u << 0,
    PianoFpListenerGpfs = 1u << 1,
    PianoFpListenerTime = 1u << 2
};

enum PianoFpResetAction {
    PianoFpResetPulse = 0,
    PianoFpResetAssert = 1,
    PianoFpResetRelease = 2
};

enum PianoFpIrqFlag {
    PianoFpIrqArmed = 1u << 0,
    PianoFpIrqChanged = 1u << 1,
    PianoFpIrqTimedOut = 1u << 2
};

typedef struct PianoFpInfo {
    uint32_t abiVersion, bootMode, state, listenerMask;
    uint32_t generation, irqCount, irqLevel, controller;
    uint32_t maxImageBytes, maxPayloadBytes;
    int32_t lastScm, lastQtee;
    uint32_t callbackCount, lastStorageError;
    int32_t lastPowerError;
    uint32_t reserved;
} PianoFpInfo;

// Reset and rearm return PianoFpIrqStatus. Rearm has no input. Wait with
// timeoutMs=0 polls. Timeouts return a status with PianoFpIrqTimedOut set.
// After a generation change, look up the controller again, replay the Goodix
// sensor initialization, and rearm even if the existing TA was reused.
typedef struct PianoFpResetRequest { uint32_t action, reserved; } PianoFpResetRequest;
typedef struct PianoFpIrqWaitRequest { uint32_t lastCount, timeoutMs; } PianoFpIrqWaitRequest;
typedef struct PianoFpIrqStatus { uint32_t count, level, flags, generation; } PianoFpIrqStatus;

// Probe/init take no input. Probe queries SMCInvoke availability. Init opens
// ClientEnv/AppLoader and registers the configured listeners. A nonzero
// scmStatus/qteeResult or the absent ready/available flag reports failure.
typedef struct PianoFpQteeStatus {
    int32_t scmStatus, qteeResult;
    uint32_t invokeAvailable, listenerMask, ready, callbackCount;
} PianoFpQteeStatus;

// The name is fixed to "gfpia". A zero address/length requests lookup only.
// The TA signature and image authorization are checked by secure AppLoader.
typedef struct PianoFpLoadRequest { uint64_t imageAddress; uint32_t imageBytes, reserved; } PianoFpLoadRequest;
typedef struct PianoFpLoadResponse {
    PianoFpQteeStatus qtee;
    uint32_t controller, newlyLoaded;
} PianoFpLoadResponse;

// The driver constructs the Goodix 0x80-byte request in namespace 1. On a
// complete response with refusalStatus=0, the mutable payload is copied back
// even when commandStatus reports a biometric error. Pass distinct input/output
// addresses or use the same address for an in-place transaction.
typedef struct PianoFpSendRequestData {
    uint64_t payloadInAddress, payloadOutAddress, localTimeMs;
    uint32_t command, payloadBytes;
} PianoFpSendRequestData;
typedef struct PianoFpSendResponse {
    PianoFpQteeStatus qtee;
    uint32_t responseBytes, payloadBytes;
    uint32_t commandStatus;
    int32_t refusalStatus;
    uint8_t remaining[0x38];
} PianoFpSendResponse;

// Both FS and GPFS are required. Time is optional. Empty root selects the
// default. Provision the root as root-owned 0700, including data/vendor_de/0/fpdata
// and persist/data beneath it. The kext resolves listener paths from this root.
// Configuration is fixed once listener registration starts. Returns PianoFpQteeStatus.
typedef struct PianoFpStorageConfig {
    uint32_t listenerMask, reserved;
    char root[PIANO_FP_PATH_BYTES];
} PianoFpStorageConfig;

#endif
