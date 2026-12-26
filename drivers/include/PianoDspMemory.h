/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Low DRAM the audio DSP can address, split once, here (docs/drivers/sensors.md §5, "DSP-addressable memory"). The DSP takes 32-bit
 * addresses (the context bank in bits 32 and up), and every page XNU owns lies above 4 GiB (0x8c0000000 and up), so the buffers the
 * DSP reads and writes through a bypassed SMMU stream must be physical memory below 4 GiB that nobody else uses. Facts:
 *   - cdsp@9d200000, 25 MiB, no-map, in the live DT's reserved-memory (docs/hyp-evidence/memory-map-running-dt.txt);
 *   - its only user is the compute DSP's loader, remoteproc@32300000 (qcom,sm8750-cdsp-pas), which is status = "disabled" on piano:
 *     Ubuntu never started the CDSP, natively nothing does, and nothing in this repository maps the range;
 *   - piano's UEFI keeps it inside PIL_Reserved (0x89e00000 + 0x19700000, pianoPkg MemoryMapLib.c), so neither UEFI nor DarwinBoot
 *     allocates there; its neighbour cvp@9cb00000 (the same kind of carveout) is the native console mailbox, written from XNU.
 * Whether the DSP's accesses through the bypassed stream reach it is shown by the first attach (sensors.md §8, S2).
 * One owner: this header. A driver uses only its own slice and changes the split only here. */
#ifndef PIANO_DSP_MEMORY_H
#define PIANO_DSP_MEMORY_H

/* NPU-001 M1: Relocated out of cdsp@9d200000 (25 MiB, freed for CDSP PAS 18) into
 * DarwinBoot pil-tail (0x9ee00000..0xa3400000, 70 MiB, EfiReserved, < 4 GiB).
 *   0x9ee00000 +  8 MiB -> PianoSensors (FastRPC arena)
 *   0x9f600000 +  2 MiB -> PianoAudio   (128 KiB mapped DMA buffers)
 *   0x9f800000 + 60 MiB -> PianoCdsp    (Phase 1 <4 GiB RPC pool)
 */
#define PIANO_CDSP_FW_BASE              0x9d200000ull  /* freed CDSP firmware carveout (25 MiB) */
#define PIANO_CDSP_FW_BYTES             0x1900000ull
#define PIANO_CDSP_DTB_BASE             0x9eb00000ull  /* q6-cdsp-dtb carveout (512 KiB) */
#define PIANO_CDSP_DTB_BYTES            0x80000ull

#define PIANO_DSP_MEMORY_BASE           0x9ee00000ull  /* pil-tail (70 MiB, below 4 GiB) */
#define PIANO_DSP_MEMORY_BYTES          0x4600000ull

#define PIANO_DSP_MEMORY_SENSORS        0x9ee00000ull  /* PianoSensors: 8 MiB FastRPC arena */
#define PIANO_DSP_MEMORY_SENSORS_BYTES  0x800000ull
#define PIANO_DSP_MEMORY_AUDIO          0x9f600000ull  /* PianoAudio: 1 MiB slice (128 KiB mapped) */
#define PIANO_DSP_MEMORY_AUDIO_BYTES    0x100000ull
/* 1 MiB <4 GiB QTEE SHM slice (0x9f700000..0x9f800000) between PianoAudio and PianoCdsp:
 * Goodix gfpia.mdt reads a 32-bit shared buffer PA (ldr w21, [x19]) in tz_app_cmd_handler,
 * while every XNU-owned page on piano lies above 4 GiB. */
#define PIANO_DSP_MEMORY_FINGERPRINT        0x9f700000ull  /* PianoFingerprint: 1 MiB <4 GiB QTEE SHM */
#define PIANO_DSP_MEMORY_FINGERPRINT_BYTES  0x100000ull
#define PIANO_DSP_MEMORY_CDSP           0x9f800000ull  /* PianoCdsp: 60 MiB <4 GiB RPC pool */
#define PIANO_DSP_MEMORY_CDSP_BYTES     0x3c00000ull
#define PIANO_DSP_MEMORY_SPARE          PIANO_DSP_MEMORY_CDSP
#define PIANO_DSP_MEMORY_SPARE_BYTES    PIANO_DSP_MEMORY_CDSP_BYTES

#if defined(__cplusplus)
static_assert(PIANO_DSP_MEMORY_SENSORS == PIANO_DSP_MEMORY_BASE, "sensors starts pil-tail");
static_assert(PIANO_DSP_MEMORY_SENSORS + PIANO_DSP_MEMORY_SENSORS_BYTES == PIANO_DSP_MEMORY_AUDIO, "sensors|audio contiguous");
static_assert(PIANO_DSP_MEMORY_AUDIO + PIANO_DSP_MEMORY_AUDIO_BYTES == PIANO_DSP_MEMORY_FINGERPRINT, "audio|fingerprint contiguous");
static_assert(PIANO_DSP_MEMORY_FINGERPRINT + PIANO_DSP_MEMORY_FINGERPRINT_BYTES == PIANO_DSP_MEMORY_CDSP, "fingerprint|cdsp contiguous");
static_assert(PIANO_DSP_MEMORY_FINGERPRINT + PIANO_DSP_MEMORY_FINGERPRINT_BYTES <= 0x100000000ull, "fingerprint below 4 GiB");
static_assert(PIANO_DSP_MEMORY_CDSP + PIANO_DSP_MEMORY_CDSP_BYTES == PIANO_DSP_MEMORY_BASE + PIANO_DSP_MEMORY_BYTES, "exact 70 MiB pil-tail");
static_assert(PIANO_DSP_MEMORY_BASE + PIANO_DSP_MEMORY_BYTES <= 0xa3400000ull, "stays below ramoops");
static_assert(PIANO_CDSP_FW_BASE + PIANO_CDSP_FW_BYTES <= PIANO_DSP_MEMORY_BASE, "zero overlap with cdsp@9d200000");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(PIANO_DSP_MEMORY_SENSORS == PIANO_DSP_MEMORY_BASE, "sensors starts pil-tail");
_Static_assert(PIANO_DSP_MEMORY_SENSORS + PIANO_DSP_MEMORY_SENSORS_BYTES == PIANO_DSP_MEMORY_AUDIO, "sensors|audio contiguous");
_Static_assert(PIANO_DSP_MEMORY_AUDIO + PIANO_DSP_MEMORY_AUDIO_BYTES == PIANO_DSP_MEMORY_FINGERPRINT, "audio|fingerprint contiguous");
_Static_assert(PIANO_DSP_MEMORY_FINGERPRINT + PIANO_DSP_MEMORY_FINGERPRINT_BYTES == PIANO_DSP_MEMORY_CDSP, "fingerprint|cdsp contiguous");
_Static_assert(PIANO_DSP_MEMORY_FINGERPRINT + PIANO_DSP_MEMORY_FINGERPRINT_BYTES <= 0x100000000ull, "fingerprint below 4 GiB");
_Static_assert(PIANO_DSP_MEMORY_CDSP + PIANO_DSP_MEMORY_CDSP_BYTES == PIANO_DSP_MEMORY_BASE + PIANO_DSP_MEMORY_BYTES, "exact 70 MiB pil-tail");
_Static_assert(PIANO_DSP_MEMORY_BASE + PIANO_DSP_MEMORY_BYTES <= 0xa3400000ull, "stays below ramoops");
_Static_assert(PIANO_CDSP_FW_BASE + PIANO_CDSP_FW_BYTES <= PIANO_DSP_MEMORY_BASE, "zero overlap with cdsp@9d200000");
#endif

#endif
