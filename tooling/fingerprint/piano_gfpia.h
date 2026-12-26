// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_GFPIA_H
#define PIANO_GFPIA_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "PianoFingerprintAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { GF_GROUP = 0, GF_MAX_FINGERS = 10, GF_IRQ_BYTES = 0xd134 };
typedef enum {
    GF_OK, GF_IO, GF_PROTOCOL, GF_DEVICE, GF_TIMEOUT, GF_CANCELLED,
    GF_NO_MATCH, GF_STALE, GF_FULL
} GfResult;
typedef enum {
    GF_EVENT_NONE, GF_EVENT_DOWN, GF_EVENT_UP, GF_EVENT_RETRY,
    GF_EVENT_PROGRESS, GF_EVENT_ENROLLED, GF_EVENT_MATCH, GF_EVENT_NO_MATCH
} GfEventKind;
typedef struct { uint32_t gid, fid; } GfFinger;
typedef struct {
    GfEventKind kind;
    uint32_t error, remaining;
    GfFinger finger;
} GfEvent;

// call returns the IOKit status, with fixed input/output sizes from the ABI.
// read_asset returns a malloc-owned buffer. All calls are synchronous.
typedef struct {
    void *ctx;
    int32_t (*call)(void *, uint32_t, const void *, size_t, void *, size_t);
    bool (*read_asset)(void *, const char *, uint32_t, uint8_t **, uint32_t *);
    uint64_t (*monotonic_ms)(void *);
    uint64_t (*local_ms)(void *);
} GfTransport;
typedef struct {
    GfTransport io;
    uint32_t generation, controller, last_command, last_goodix, chip;
    int32_t last_io, last_scm, last_qtee, last_refusal;
    PianoFpIrqStatus irq;
    bool ready, active, suppressed;
    unsigned high_services;
    GfEvent pending;
    uint8_t irq_payload[GF_IRQ_BYTES];
} GfEngine;
typedef bool (*GfContinue)(void *);
typedef void (*GfProgress)(void *, GfEvent);

GfResult gf_info(GfEngine *, PianoFpInfo *);
GfResult gf_init(GfEngine *, GfContinue, void *);
GfResult gf_screen(GfEngine *, bool);
GfResult gf_probe_irq(GfEngine *, uint32_t, PianoFpIrqStatus *);
GfResult gf_cancel(GfEngine *);
GfResult gf_list(GfEngine *, GfFinger [GF_MAX_FINGERS], size_t *);
GfResult gf_delete(GfEngine *, GfFinger);
GfResult gf_delete_all(GfEngine *);
GfResult gf_enroll(GfEngine *, unsigned, GfContinue, GfProgress, void *, GfFinger *);
GfResult gf_verify(GfEngine *, unsigned, uint64_t, GfContinue, GfProgress, void *, GfFinger *);

#ifdef __cplusplus
}
#endif
#endif
