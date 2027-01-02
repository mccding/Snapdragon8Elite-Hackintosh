/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room cross-kext DisplayPort external scanout & DPU12 second-pipe contracts.
 *
 * Zero kext link dependencies:
 *   - NativeGopDisplayExternal -> PianoDp  via callPlatformFunction("PianoDpScanout", ...)
 *   - PianoDp / NativeGopDisplay -> PianoDpu via callPlatformFunction("PianoDpuExternal", ...)
 */
#ifndef PIANO_DP_SCANOUT_H
#define PIANO_DP_SCANOUT_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define kPianoDpServiceClass        "PianoDp"
#define kPianoDpScanoutFunction     "PianoDpScanout"
#define kPianoDpScanoutVersion      1u

#define kPianoDpuExternalFunction   "PianoDpuExternal"
#define kPianoDpuExternalVersion    1u

/* Hotplug / mode notification delivered by PianoDp to NativeGopDisplayExternal. */
typedef struct {
    uint32_t size;
    uint32_t version;
    uint32_t connected;     /* 1 = DP link active & stream ready; 0 = disconnected */
    uint32_t widebus;       /* 1 = SM8750 2ppc widebus enabled */
    uint32_t width;         /* active horizontal pixels (e.g. 1920, 2560, 3840) */
    uint32_t height;        /* active vertical pixels (e.g. 1080, 1440, 2160) */
    uint32_t hz;            /* nominal integer refresh rate (e.g. 60) */
    uint32_t widthMm;       /* physical display width in mm (0 if unspecified) */
    uint32_t heightMm;      /* physical display height in mm (0 if unspecified) */
    uint32_t pixelKhz;      /* full-rate pixel clock in kHz */
    uint32_t hTotal;
    uint32_t hSyncWidth;
    uint32_t hBackPorch;
    uint32_t hFrontPorch;
    uint32_t vTotal;
    uint32_t vSyncWidth;
    uint32_t vBackPorch;
    uint32_t vFrontPorch;
    uint32_t hSyncPositive;
    uint32_t vSyncPositive;
    uint32_t linkRateKhz;   /* 162000 / 270000 / 540000 / 810000 */
    uint32_t lanes;         /* 1, 2, or 4 */
    uint32_t legacyManufacturerId; /* 16-bit big-endian EDID PNP ID (bytes 8..9) */
    uint32_t productCode;          /* 16-bit EDID product code (bytes 10..11) */
    char manufacturer[4];          /* 3-letter PNP ID + NUL (e.g. "HPN") */
    char productName[32];          /* EDID 0xFC monitor name or "<MFG> <XXXX>" */
} PianoDpHotplugEvent;

typedef void (*PianoDpHotplugCallback)(void *context, const PianoDpHotplugEvent *event);

enum {
    kPianoDpScanoutRegister   = 0,
    kPianoDpScanoutUnregister = 1,
    kPianoDpScanoutQuery      = 2,
};

typedef struct {
    uint32_t size;
    uint32_t version;
    uint32_t op;            /* kPianoDpScanout* */
    PianoDpHotplugCallback callback;
    void *context;
    PianoDpHotplugEvent current; /* out: latest state snapshot */
} PianoDpScanoutRequest;

/* PianoDpu external-pipe (CTL1 / DMA2+DMA3 / LM2+LM3 / MERGE_3D_1 / INTF0) contract. */
enum {
    kPianoDpuExtConfigure = 0,
    kPianoDpuExtFlip      = 1,
    kPianoDpuExtTeardown  = 2,
    kPianoDpuExtQuery     = 3,
};

enum {
    kPianoDpuExtOk          = 0,
    kPianoDpuExtOff         = 1,
    kPianoDpuExtBusy        = 2,
    kPianoDpuExtInvalid     = 3,
    kPianoDpuExtMemory      = 4,
    kPianoDpuExtLatch       = 5,
    kPianoDpuExtFault       = 6,
    kPianoDpuExtVersion     = 7,
};

typedef struct {
    uint32_t size;
    uint32_t version;
    uint32_t op;            /* kPianoDpuExt* */
    /* Configure parameters (op == kPianoDpuExtConfigure) */
    PianoDpHotplugEvent timing;
    /* Flip parameters (op == kPianoDpuExtFlip) */
    void *surface;          /* IOSurface* (opaque OSObject*) */
    void *memory;           /* IOMemoryDescriptor* */
    uint64_t offset;
    uint64_t rowBytes;
    uint32_t width;
    uint32_t height;
    uint32_t format;        /* 'BGRA' */
    uint32_t planes;        /* 0 or 1 */
    /* Out */
    uint32_t result;        /* kPianoDpuExt* */
    uint32_t dualLm;        /* 1 if LM2+LM3 + MERGE_3D_1 active, 0 if LM2 only */
    uint32_t widebus;       /* 1 if INTF0 widebus active */
    uint32_t latchUs;
    uint32_t configured;    /* 1 if CTL1/INTF0 active */
    uint32_t flips;         /* total external flips latched */
    uint32_t underruns;     /* INTF0 underrun count observed */
} PianoDpuExternalRequest;

#ifdef __cplusplus
}
#endif

#endif /* PIANO_DP_SCANOUT_H */
