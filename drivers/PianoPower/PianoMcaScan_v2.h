/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Stage 1b/Stage 2 clean-room HyperOS 3 / HyperOS 4 MCA property table scanner,
 * diagnostic formatters, hardened ABI classifier, debounced scan scheduler,
 * OtgPolicy sink veto, and Stage 2 Fixed 9V dual-lock + VBUS watchdog helpers.
 * Zero kernel headers, zero I/O, zero libc stdio dependency, zero heap allocations.
 *
 * Scans 35 read-only IDs: 0x21002 (baseline below 0x2100b) followed by
 * 0x2100b..0x2102c (intentionally skipping 0x21003..0x2100a MiPPS VDM command slots).
 *
 * Verified HyperOS 4 (OS4.0.5.0.XPYCNXM / protocol v2) layout facts:
 *   - One property inserted at 0x2100b shifts OS3 [0x2100b..0x21026] uniformly by +1
 *     to OS4 [0x2100c..0x21027]: DATA_ROLE 0x2100d, PD_STATE 0x2100e, PDOS 0x21012
 *     (12-byte {min_mv, max_mv, max_ma} triplets), TYPEC_MODE 0x21016, CC_ORI 0x21017,
 *     PPS 0x21018, PD_FIXED 0x21019, OTG_PLUGIN 0x21021, CC_TOGGLE 0x21022, SNK_SRC 0x21023.
 *   - HyperOS 4 ADSP GET returns rc=0 with 256 zero bytes across 0x21025..0x2102c;
 *     therefore OOB rc!=0 on 0x21028 MUST NOT be required to classify OS4.
 */
#ifndef PIANO_MCA_SCAN_V2_H
#define PIANO_MCA_SCAN_V2_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_MCA_SCAN_COUNT 35u
#define PIANO_MCA_SCAN_SINGLE 0x21002u
#define PIANO_MCA_SCAN_RANGE_START 0x2100bu
#define PIANO_MCA_SCAN_RANGE_END 0x2102cu
#define PIANO_MCA_SCAN_OS3_SHIFT_MAX 0x21026u
#define PIANO_MCA_SCAN_PDO_FIRST 0x21011u
#define PIANO_MCA_SCAN_PDO_LAST 0x21013u
#define PIANO_MCA_SCAN_RAW_FIRST 0x21010u
#define PIANO_MCA_SCAN_RAW_COUNT 6u /* 0x21010..0x21015 */
#define PIANO_MCA_SCAN_TAIL_FIRST 0x21025u
#define PIANO_MCA_SCAN_TAIL_COUNT 8u /* 0x21025..0x2102c */

typedef enum {
    PIANO_MCA_ABI_UNKNOWN = 0,
    PIANO_MCA_ABI_OS3 = 1,
    PIANO_MCA_ABI_OS4 = 2,
    PIANO_MCA_ABI_OS4_NOPDO = 3, /* OS4 shift verified on 5V Fixed PD / Type-C sink without PDOs; writes stay blocked */
    PIANO_MCA_ABI_PENDING_SETTLE = 4, /* OS4 indicators seen at attach before 0x2100d role settled; triggers settle re-scan */
} PianoMcaAbi;

typedef enum {
    PIANO_MCA_PDO_FMT_NONE = 0,
    PIANO_MCA_PDO_FMT_12B_TRIPLET = 1,
    PIANO_MCA_PDO_FMT_16B_TYPE_QUAD = 2,
} PianoMcaPdoFmt;

typedef struct PianoMcaScan {
    uint8_t active;
    uint8_t in_flight;
    uint8_t done;
    uint8_t idx;
    uint8_t skipped_vdm;
    uint8_t pdo_cand_n[3];          /* valid decoded count for 0x21011, 0x21012, 0x21013 */
    uint8_t pdo_unusable[3];        /* bitmask of invalid non-zero slots in 0x21011..0x21013 */
    uint8_t pdo_fmt[3];             /* PianoMcaPdoFmt detected for 0x21011..0x21013 */
    uint16_t timeouts;
    uint64_t answered_mask;         /* bit i set iff idx i received a response (rc == 0 or != 0) */
    uint64_t rc_ok_mask;            /* bit i set iff idx i received rc == 0 */
    uint64_t nz_mask;               /* bit i set iff idx i received rc == 0 and any payload byte != 0 */
    uint16_t pay_len[PIANO_MCA_SCAN_COUNT];
    int32_t rc[PIANO_MCA_SCAN_COUNT];
    uint32_t nz[PIANO_MCA_SCAN_COUNT];
    uint32_t w[PIANO_MCA_SCAN_COUNT][4];
    uint32_t pdo_probe_w[PIANO_MCA_SCAN_RAW_COUNT][8]; /* first 32B for 0x21010..0x21015 */
    uint32_t pdo_cand[3][7][3];     /* clamped {min_mv, max_mv, max_ma} for 0x21011..0x21013 */
    uint32_t pdo_raw[3][7][3];      /* raw {min_mv, max_mv, max_ma} preserved for logs */
} PianoMcaScan;

static inline uint32_t piano_mca_scan_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t piano_mca_scan_prop(uint32_t idx)
{
    if (idx == 0u) return PIANO_MCA_SCAN_SINGLE;
    if (idx < PIANO_MCA_SCAN_COUNT) return PIANO_MCA_SCAN_RANGE_START + (idx - 1u);
    return 0u;
}

static inline int piano_mca_scan_index(uint32_t prop)
{
    if (prop == PIANO_MCA_SCAN_SINGLE) return 0;
    if (prop >= PIANO_MCA_SCAN_RANGE_START && prop <= PIANO_MCA_SCAN_RANGE_END)
        return (int)(1u + (prop - PIANO_MCA_SCAN_RANGE_START));
    return -1;
}

static inline const char *piano_mca_abi_name(PianoMcaAbi abi)
{
    switch (abi) {
    case PIANO_MCA_ABI_OS3: return "OS3";
    case PIANO_MCA_ABI_OS4: return "OS4";
    case PIANO_MCA_ABI_OS4_NOPDO: return "OS4_NOPDO";
    case PIANO_MCA_ABI_PENDING_SETTLE: return "PENDING_SETTLE";
    default: return "UNKNOWN";
    }
}

static inline const char *piano_mca_pdo_fmt_name(uint8_t fmt)
{
    switch (fmt) {
    case PIANO_MCA_PDO_FMT_12B_TRIPLET: return "12B_TRIPLET";
    case PIANO_MCA_PDO_FMT_16B_TYPE_QUAD: return "16B_TYPE_QUAD";
    default: return "NONE";
    }
}

/* Writes >= 0x2100b are strictly forbidden unless a full PDO-backed ABI is confirmed. */
static inline int piano_mca_abi_allows_writes(PianoMcaAbi abi)
{
    return (abi == PIANO_MCA_ABI_OS3 || abi == PIANO_MCA_ABI_OS4) ? 1 : 0;
}

/* Map an OS3 PD property id for writes: fails closed (0) for UNKNOWN, PENDING_SETTLE, and OS4_NOPDO. */
static inline uint32_t piano_mca_pd_id(PianoMcaAbi abi, uint32_t os3_id)
{
    if (!piano_mca_abi_allows_writes(abi)) return 0u;
    if (os3_id < PIANO_MCA_SCAN_RANGE_START) return os3_id;
    if (os3_id > PIANO_MCA_SCAN_OS3_SHIFT_MAX) return 0u;
    if (abi == PIANO_MCA_ABI_OS3) return os3_id;
    if (abi == PIANO_MCA_ABI_OS4) return os3_id + 1u;
    return 0u;
}

/* Map an OS3 PD property id for read-only polling (also admits OS4_NOPDO +1 reads). */
static inline uint32_t piano_mca_pd_read_id(PianoMcaAbi abi, uint32_t os3_id)
{
    if (abi == PIANO_MCA_ABI_UNKNOWN || abi == PIANO_MCA_ABI_PENDING_SETTLE) return 0u;
    if (os3_id < PIANO_MCA_SCAN_RANGE_START) return os3_id;
    if (os3_id > PIANO_MCA_SCAN_OS3_SHIFT_MAX) return os3_id;
    if (abi == PIANO_MCA_ABI_OS3) return os3_id;
    if (abi == PIANO_MCA_ABI_OS4 || abi == PIANO_MCA_ABI_OS4_NOPDO) return os3_id + 1u;
    return 0u;
}

static inline void piano_mca_scan_reset(PianoMcaScan *s)
{
    uint8_t *b = (uint8_t *)s;
    if (!s) return;
    for (uint32_t i = 0; i < (uint32_t)sizeof(*s); ++i) b[i] = 0u;
    for (uint32_t i = 0; i < PIANO_MCA_SCAN_COUNT; ++i) s->rc[i] = -1;
    s->skipped_vdm = 1u;
}

/* Decode an MCA PDO response payload into 7 {min_mv, max_mv, max_ma} entries.
 * Tries 12B triplets first (verified live on HyperOS 4 0x21012); if forced or slot 0
 * indicates a 16B {type,lo,hi,ma} quad table (type 0 == FIXED at 5000 mV), decodes 16B quads. */
static inline void piano_mca_decode_pdo_payload(
    const uint8_t *payload, uint32_t len, uint8_t force_fmt, uint8_t clamp_on,
    uint32_t out_cand[7][3], uint32_t out_raw[7][3],
    uint8_t *out_n, uint8_t *out_odd, uint8_t *out_fmt)
{
    if (out_n) *out_n = 0u;
    if (out_odd) *out_odd = 0u;
    if (out_fmt) *out_fmt = PIANO_MCA_PDO_FMT_NONE;
    for (uint32_t slot = 0; slot < 7u; ++slot) {
        for (uint32_t k = 0; k < 3u; ++k) {
            if (out_cand) out_cand[slot][k] = 0u;
            if (out_raw) out_raw[slot][k] = 0u;
        }
    }
    if (!payload) return;

    const uint32_t scan_len = len < 256u ? len : 256u;
    uint32_t nz = 0u;
    for (uint32_t i = 0; i < scan_len; ++i)
        if (payload[i] != 0u) nz++;

    if (force_fmt != PIANO_MCA_PDO_FMT_16B_TYPE_QUAD && scan_len >= 7u * 12u) {
        uint8_t n12 = 0u, odd12 = 0u;
        for (uint32_t slot = 0; slot < 7u; ++slot) {
            const uint32_t lo = piano_mca_scan_le32(payload + slot * 12u);
            const uint32_t hi = piano_mca_scan_le32(payload + slot * 12u + 4u);
            const uint32_t raw_ma = piano_mca_scan_le32(payload + slot * 12u + 8u);
            if (out_raw) {
                out_raw[slot][0] = lo;
                out_raw[slot][1] = hi;
                out_raw[slot][2] = raw_ma;
            }
            if (!lo && !hi && !raw_ma) {
                if (slot == 0u) break;
                continue;
            }
            uint32_t clamped_ma = raw_ma;
            if (clamp_on && clamped_ma > 5000u && clamped_ma <= (lo == hi ? 10230u : 6350u)) clamped_ma = 5000u;
            if (lo < 3300u || hi < lo || hi > 21000u || raw_ma == 0u || clamped_ma > 5000u) {
                odd12 |= (uint8_t)(1u << slot);
                if (slot == 0u) { n12 = 0u; break; }
                continue;
            }
            if (out_cand) {
                out_cand[slot][0] = lo;
                out_cand[slot][1] = hi;
                out_cand[slot][2] = clamped_ma;
            }
            n12 = (uint8_t)(slot + 1u);
        }
        if (n12 >= 1u) {
            if (out_n) *out_n = n12;
            if (out_odd) *out_odd = odd12;
            if (out_fmt) *out_fmt = PIANO_MCA_PDO_FMT_12B_TRIPLET;
            return;
        }
        if (out_odd) *out_odd = odd12;
        if (force_fmt == PIANO_MCA_PDO_FMT_12B_TRIPLET) return;
    }

    if (force_fmt != PIANO_MCA_PDO_FMT_12B_TRIPLET && scan_len >= 7u * 16u && nz > 0u) {
        uint8_t n16 = 0u, odd16 = 0u;
        for (uint32_t slot = 0; slot < 7u; ++slot) {
            const uint32_t ptype = piano_mca_scan_le32(payload + slot * 16u + 0u);
            const uint32_t lo = piano_mca_scan_le32(payload + slot * 16u + 4u);
            const uint32_t hi = piano_mca_scan_le32(payload + slot * 16u + 8u);
            const uint32_t raw_ma = piano_mca_scan_le32(payload + slot * 16u + 12u);
            if (!ptype && !lo && !hi && !raw_ma) {
                if (slot == 0u) break;
                continue;
            }
            if (slot == 0u) {
                uint32_t clamped_ma = raw_ma;
                if (clamp_on && clamped_ma > 5000u && clamped_ma <= 10230u) clamped_ma = 5000u;
                if (ptype != 0u || lo != 5000u || hi != 5000u || raw_ma < 500u || clamped_ma > 5000u) {
                    odd16 |= 1u;
                    n16 = 0u;
                    break;
                }
            }
            if (out_raw) {
                out_raw[slot][0] = lo;
                out_raw[slot][1] = hi;
                out_raw[slot][2] = raw_ma;
            }
            uint32_t clamped_ma = raw_ma;
            if (clamp_on && clamped_ma > 5000u && clamped_ma <= (lo == hi ? 10230u : 6350u)) clamped_ma = 5000u;
            const int type_ok = (ptype == 0u && lo == hi) || (ptype == 3u && lo < hi);
            if (!type_ok || lo < 3300u || hi < lo || hi > 21000u || raw_ma == 0u || clamped_ma > 5000u) {
                odd16 |= (uint8_t)(1u << slot);
                continue;
            }
            if (out_cand) {
                out_cand[slot][0] = lo;
                out_cand[slot][1] = hi;
                out_cand[slot][2] = clamped_ma;
            }
            n16 = (uint8_t)(slot + 1u);
        }
        if (n16 >= 1u) {
            if (out_n) *out_n = n16;
            if (out_odd) *out_odd = odd16;
            if (out_fmt) *out_fmt = PIANO_MCA_PDO_FMT_16B_TYPE_QUAD;
            return;
        }
        if (out_odd) *out_odd = odd16;
    }
}

static inline void piano_mca_scan_record(PianoMcaScan *s, uint32_t idx, int32_t retcode, const uint8_t *payload, uint32_t len)
{
    if (!s || idx >= PIANO_MCA_SCAN_COUNT) return;
    const uint64_t bit = 1ULL << idx;
    const uint32_t scan_len = len < 256u ? len : 256u;
    s->answered_mask |= bit;
    s->rc[idx] = retcode;
    s->pay_len[idx] = (uint16_t)scan_len;
    s->nz[idx] = 0u;
    for (uint32_t k = 0; k < 4u; ++k) s->w[idx][k] = 0u;
    if (retcode != 0 || !payload) return;

    s->rc_ok_mask |= bit;
    for (uint32_t i = 0; i < scan_len; ++i)
        if (payload[i] != 0u) s->nz[idx]++;
    if (s->nz[idx] > 0u) s->nz_mask |= bit;
    for (uint32_t k = 0; k < 4u; ++k)
        if ((k + 1u) * 4u <= scan_len) s->w[idx][k] = piano_mca_scan_le32(payload + k * 4u);

    const uint32_t prop = piano_mca_scan_prop(idx);
    if (prop >= PIANO_MCA_SCAN_RAW_FIRST && prop < PIANO_MCA_SCAN_RAW_FIRST + PIANO_MCA_SCAN_RAW_COUNT) {
        const uint32_t ridx = prop - PIANO_MCA_SCAN_RAW_FIRST;
        for (uint32_t k = 0; k < 8u; ++k)
            s->pdo_probe_w[ridx][k] = ((k + 1u) * 4u <= scan_len) ? piano_mca_scan_le32(payload + k * 4u) : 0u;
    }

    if (prop >= PIANO_MCA_SCAN_PDO_FIRST && prop <= PIANO_MCA_SCAN_PDO_LAST) {
        const uint32_t cidx = prop - PIANO_MCA_SCAN_PDO_FIRST;
        piano_mca_decode_pdo_payload(
            payload, scan_len, PIANO_MCA_PDO_FMT_NONE, 1u,
            s->pdo_cand[cidx], s->pdo_raw[cidx],
            &s->pdo_cand_n[cidx], &s->pdo_unusable[cidx], &s->pdo_fmt[cidx]);
    }
}

static inline void piano_mca_scan_timeout(PianoMcaScan *s, uint32_t idx)
{
    if (!s || idx >= PIANO_MCA_SCAN_COUNT) return;
    s->rc[idx] = -60;
    if (s->timeouts < 0xffffu) s->timeouts++;
}

static inline int piano_mca_scan_ok_u32(const PianoMcaScan *s, uint32_t prop, uint32_t *out)
{
    const int idx = piano_mca_scan_index(prop);
    if (idx < 0) return 0;
    if (!((s->answered_mask >> (unsigned)idx) & 1ULL) || s->rc[idx] != 0) return 0;
    if (out) *out = s->w[idx][0];
    return 1;
}

static inline int piano_mca_scan_boundary_oob(const PianoMcaScan *s, uint32_t prop)
{
    const int idx = piano_mca_scan_index(prop);
    if (idx < 0) return 0;
    return ((s->answered_mask >> (unsigned)idx) & 1ULL) && s->rc[idx] != 0;
}

static inline int piano_mca_scan_valid_5v_pdo(const PianoMcaScan *s, uint32_t cand_idx)
{
    if (!s || cand_idx >= 3u) return 0;
    const int idx = piano_mca_scan_index(PIANO_MCA_SCAN_PDO_FIRST + cand_idx);
    if (idx < 0 || s->rc[idx] != 0 || s->pdo_cand_n[cand_idx] < 1u) return 0;
    if (s->pdo_fmt[cand_idx] != PIANO_MCA_PDO_FMT_12B_TRIPLET &&
        s->pdo_fmt[cand_idx] != PIANO_MCA_PDO_FMT_16B_TYPE_QUAD)
        return 0;
    return (s->pdo_cand[cand_idx][0][0] == 5000u && s->pdo_cand[cand_idx][0][1] == 5000u &&
            s->pdo_cand[cand_idx][0][2] >= 500u && s->pdo_cand[cand_idx][0][2] <= 5000u) ? 1 : 0;
}

static inline uint8_t piano_mca_scan_pdo_count_for(const PianoMcaScan *s, PianoMcaAbi abi)
{
    if (!s || !s->done) return 0u;
    if (abi == PIANO_MCA_ABI_OS3) return s->pdo_cand_n[0];
    if (abi == PIANO_MCA_ABI_OS4) return s->pdo_cand_n[1];
    return 0u;
}

static inline uint8_t piano_mca_scan_pdo_fmt_for(const PianoMcaScan *s, PianoMcaAbi abi)
{
    if (!s || !s->done) return PIANO_MCA_PDO_FMT_NONE;
    if (abi == PIANO_MCA_ABI_OS3) return s->pdo_fmt[0];
    if (abi == PIANO_MCA_ABI_OS4) return s->pdo_fmt[1];
    if (s->pdo_fmt[1]) return s->pdo_fmt[1];
    if (s->pdo_fmt[0]) return s->pdo_fmt[0];
    return s->pdo_fmt[2];
}

/* Hardened OS3 vs OS4 vs UNKNOWN classifier (r9.12):
 * - Does NOT require 0x21028 rc!=0 (disproven on live OS4.0.5.0 where 0x21025..0x2102c all
 *   return rc=0, len=256, nz=0).
 * - Rejects OS3 (delta=0) and hypothetical OS5 (delta=+2) via disjoint multi-anchor checks:
 *   OS4 requires 0x2100c==0, 0x2100d in {1,2}, 0x2100e in {1,2}, 0x21011 empty or a verified scalar, 0x21012 valid
 *   5000 mV PDO, 0x21013 no PDO, 0x21016 != 0, 0x21017 in {1,2}, 0x21021 == 0, 0x21023 == 1.
 * - Detached/unplugged boots return UNKNOWN (writes stay fail-closed until PD sink verified). */
static inline PianoMcaAbi piano_mca_scan_classify_ex(
    const PianoMcaScan *s, int ucsi_connected, int ucsi_sink, int ucsi_pd, uint8_t session_scans)
{
    uint32_t v = 0u;
    if (!s || !s->done || !s->skipped_vdm || s->timeouts != 0u) return PIANO_MCA_ABI_UNKNOWN;
    if (!piano_mca_scan_ok_u32(s, 0x21002u, &v) || !piano_mca_scan_ok_u32(s, 0x21026u, &v))
        return PIANO_MCA_ABI_UNKNOWN;

    const int active_pd_sink = ucsi_connected && ucsi_sink && ucsi_pd;
    const int os3_tail = piano_mca_scan_boundary_oob(s, 0x21027u);
    const int i11 = piano_mca_scan_index(0x21011u);
    const int i12 = piano_mca_scan_index(0x21012u);
    const int i13 = piano_mca_scan_index(0x21013u);
    const int valid_pdo11 = piano_mca_scan_valid_5v_pdo(s, 0u);
    const int valid_pdo12 = piano_mca_scan_valid_5v_pdo(s, 1u);
    const int has_pdo13 = (i13 >= 0 && s->rc[i13] == 0 && s->pdo_cand_n[2] != 0u);

    if (os3_tail) {
        if (active_pd_sink) {
            uint32_t role = 0u, pd_state = 0u, typec_mode = 0u, cc_ori = 0u, otg_plug = 1u;
            if (!piano_mca_scan_ok_u32(s, 0x2100cu, &role) || (role != 1u && role != 2u)) return PIANO_MCA_ABI_UNKNOWN;
            if (!piano_mca_scan_ok_u32(s, 0x2100du, &pd_state) || (pd_state != 1u && pd_state != 2u))
                return PIANO_MCA_ABI_UNKNOWN;
            if (!piano_mca_scan_ok_u32(s, 0x21015u, &typec_mode) || typec_mode == 0u) return PIANO_MCA_ABI_UNKNOWN;
            if (!piano_mca_scan_ok_u32(s, 0x21016u, &cc_ori) || (cc_ori != 1u && cc_ori != 2u))
                return PIANO_MCA_ABI_UNKNOWN;
            if (!piano_mca_scan_ok_u32(s, 0x21020u, &otg_plug) || otg_plug != 0u) return PIANO_MCA_ABI_UNKNOWN;
            if (!valid_pdo11 || valid_pdo12) return PIANO_MCA_ABI_UNKNOWN;
        }
        return PIANO_MCA_ABI_OS3;
    }

    if (!piano_mca_scan_ok_u32(s, 0x21027u, &v)) return PIANO_MCA_ABI_UNKNOWN;

    /* Permissive-GET OS3 guard: if an OS3 firmware ever returned rc=0/nz=0 on 0x21027+,
     * still classify OS3 (and never OS4) when all OS3 unshifted anchors match. */
    if (active_pd_sink && valid_pdo11 && !valid_pdo12 && !has_pdo13) {
        uint32_t role = 0u, pd_state = 0u, typec_mode = 0u, cc_ori = 0u, otg_plug = 1u, snk_src = 0u;
        if (piano_mca_scan_ok_u32(s, 0x2100cu, &role) && (role == 1u || role == 2u) &&
            piano_mca_scan_ok_u32(s, 0x2100du, &pd_state) && (pd_state == 1u || pd_state == 2u) &&
            piano_mca_scan_ok_u32(s, 0x21015u, &typec_mode) && typec_mode != 0u &&
            piano_mca_scan_ok_u32(s, 0x21016u, &cc_ori) && (cc_ori == 1u || cc_ori == 2u) &&
            piano_mca_scan_ok_u32(s, 0x21020u, &otg_plug) && otg_plug == 0u &&
            piano_mca_scan_ok_u32(s, 0x21022u, &snk_src) && snk_src == 1u)
            return PIANO_MCA_ABI_OS3;
        return PIANO_MCA_ABI_UNKNOWN;
    }

    if (active_pd_sink) {
        uint32_t pre_role = 1u, role = 0u, pd_state = 0u, typec_mode = 0u, cc_orient = 0u;
        uint32_t otg_plug = 1u, snk_src = 0u;
        if (!piano_mca_scan_ok_u32(s, 0x2100cu, &pre_role) || pre_role != 0u) return PIANO_MCA_ABI_UNKNOWN;
        if (!piano_mca_scan_ok_u32(s, 0x2100du, &role)) return PIANO_MCA_ABI_UNKNOWN;
        if (!piano_mca_scan_ok_u32(s, 0x2100eu, &pd_state) || (pd_state != 1u && pd_state != 2u))
            return PIANO_MCA_ABI_UNKNOWN;
        if (!piano_mca_scan_ok_u32(s, 0x21016u, &typec_mode) || typec_mode == 0u) return PIANO_MCA_ABI_UNKNOWN;
        if (!piano_mca_scan_ok_u32(s, 0x21017u, &cc_orient) || (cc_orient != 1u && cc_orient != 2u))
            return PIANO_MCA_ABI_UNKNOWN;
        if (!piano_mca_scan_ok_u32(s, 0x21021u, &otg_plug) || otg_plug != 0u) return PIANO_MCA_ABI_UNKNOWN;
        if (!piano_mca_scan_ok_u32(s, 0x21023u, &snk_src) || snk_src != 1u) return PIANO_MCA_ABI_UNKNOWN;
        if (s->rc[i11] != 0 || s->pdo_cand_n[0] != 0u) return PIANO_MCA_ABI_UNKNOWN;
        /* OS4 PD_VERIFIED can survive sleep. The old OS3 PDO slot then contains
         * exactly LE32(1) and zero padding. Only accept the observed full reply
         * with shifted, usable PDOs and settled sink anchors. This determines
         * the ABI only: never import authentication or current from a scan. */
        if (s->nz[i11] != 0u &&
            (!(s->answered_mask & (1ULL << i11)) || s->pay_len[i11] != 256u ||
             s->w[i11][0] != 1u || s->nz[i11] != 1u || role != 1u || pd_state != 2u ||
             !valid_pdo12 || s->pay_len[i12] != 256u || s->pdo_fmt[1] != PIANO_MCA_PDO_FMT_12B_TRIPLET ||
             s->pdo_unusable[1] || s->rc[i13] != 0 || s->pay_len[i13] != 256u || s->nz[i13] != 0u))
            return PIANO_MCA_ABI_UNKNOWN;
        if (has_pdo13) return PIANO_MCA_ABI_UNKNOWN; /* rejects OS5 +2 shift */

        if (role == 0u) {
            /* Xiaomi 67W live capture proved 0x2100d can be 0 at attach before settling to 1:
             * trigger a settle re-scan on Scan A; on Scan B/C allow power-only bricks iff PDOs present. */
            if (session_scans < 2u) return PIANO_MCA_ABI_PENDING_SETTLE;
            return valid_pdo12 ? PIANO_MCA_ABI_OS4 : PIANO_MCA_ABI_UNKNOWN;
        }
        if (role != 1u && role != 2u) return PIANO_MCA_ABI_UNKNOWN;
        if (valid_pdo12) return PIANO_MCA_ABI_OS4;
        if (pd_state == 1u && s->rc[i12] == 0 && s->nz[i12] == 0u)
            return PIANO_MCA_ABI_OS4_NOPDO;
        return PIANO_MCA_ABI_UNKNOWN;
    }

    /* Non-PD Type-C sink (e.g. DCP/Rp-only): read-only OS4_NOPDO if shifted sink anchors + 11V ceiling hold.
     * Unplugged boot stays UNKNOWN (never unlocks >= 0x2100b writes from passive zeroes). */
    if (ucsi_connected && ucsi_sink && !ucsi_pd) {
        uint32_t pre_tc = 1u, typec_mode = 0u, cc_orient = 0u, vbus_max = 0u, otg_plug = 1u, snk_src = 0u;
        if (piano_mca_scan_ok_u32(s, 0x21015u, &pre_tc) && pre_tc == 0u &&
            piano_mca_scan_ok_u32(s, 0x21016u, &typec_mode) && typec_mode != 0u &&
            piano_mca_scan_ok_u32(s, 0x21017u, &cc_orient) && (cc_orient == 1u || cc_orient == 2u) &&
            piano_mca_scan_ok_u32(s, 0x2101eu, &vbus_max) && vbus_max == 11000u &&
            piano_mca_scan_ok_u32(s, 0x21021u, &otg_plug) && otg_plug == 0u &&
            piano_mca_scan_ok_u32(s, 0x21023u, &snk_src) && snk_src == 1u &&
            s->rc[i11] == 0 && s->nz[i11] == 0u && !has_pdo13)
            return PIANO_MCA_ABI_OS4_NOPDO;
    }

    return PIANO_MCA_ABI_UNKNOWN;
}

static inline PianoMcaAbi piano_mca_scan_classify(const PianoMcaScan *s, int ucsi_connected, int ucsi_sink, int ucsi_pd)
{
    return piano_mca_scan_classify_ex(s, ucsi_connected, ucsi_sink, ucsi_pd, 1u);
}

#define PIANO_MCA_SCAN_MAX_SESSION 3u
#define PIANO_MCA_SCAN_DETACH_DEBOUNCE_MS 1500u

typedef struct PianoMcaScanSched {
    uint8_t connected;
    uint8_t session_scans;
    uint8_t last_role;
    uint8_t last_pd_state;
    uint8_t last_verify;
    uint8_t last_abi;
    uint64_t attach_ms;
    uint64_t detach_since_ms;
} PianoMcaScanSched;

static inline void piano_mca_scan_sched_reset(PianoMcaScanSched *sc)
{
    uint8_t *b = (uint8_t *)sc;
    if (!sc) return;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*sc); ++i) b[i] = 0u;
}

static inline uint8_t piano_mca_u8_clamp(uint32_t v)
{
    return v > 255u ? 255u : (uint8_t)v;
}

static inline void piano_mca_scan_sched_track(
    PianoMcaScanSched *sc, uint8_t cur_abi, uint32_t role, uint32_t pd_state, uint32_t verify)
{
    sc->last_role = piano_mca_u8_clamp(role);
    sc->last_pd_state = piano_mca_u8_clamp(pd_state);
    sc->last_verify = verify ? 1u : 0u;
    sc->last_abi = cur_abi;
}

/* Bounded per-session attach + post-PD-settle re-scan scheduler (max 3 scans per genuine
 * physical attach; 0 steady-state traffic; immune to mid-scan or transient UCSI stage=7 flickers).
 *
 * Callers MUST pass physical connection evidence (`vbus_mv >= 4000 || pmic_source || ucsi_connected`),
 * never ContractValid or UCSI freshness. */
static inline int piano_mca_scan_sched_step(
    PianoMcaScanSched *sc, uint64_t now_ms, int connected, int scan_active,
    uint8_t cur_abi, uint8_t cur_pdo_n,
    uint32_t role, uint32_t pd_state, uint32_t verify, uint32_t raw_type, uint32_t rdo)
{
    if (!sc) return 0;
    /* In-flight lock: NEVER reset session state while a scan is actively executing. */
    if (scan_active) {
        if (connected) sc->detach_since_ms = 0u;
        piano_mca_scan_sched_track(sc, cur_abi, role, pd_state, verify);
        return 0;
    }
    if (!connected) {
        if (!sc->connected) {
            sc->detach_since_ms = 0u;
            return 0;
        }
        if (!sc->detach_since_ms) {
            sc->detach_since_ms = now_ms ? now_ms : 1u;
            return 0;
        }
        if (now_ms >= sc->detach_since_ms &&
            (now_ms - sc->detach_since_ms) >= PIANO_MCA_SCAN_DETACH_DEBOUNCE_MS) {
            piano_mca_scan_sched_reset(sc);
        }
        return 0;
    }
    sc->detach_since_ms = 0u;
    if (!sc->connected) {
        sc->connected = 1u;
        sc->attach_ms = now_ms;
        sc->session_scans = 1u;
        piano_mca_scan_sched_track(sc, cur_abi, role, pd_state, verify);
        return 1;
    }
    if (sc->session_scans >= PIANO_MCA_SCAN_MAX_SESSION ||
        ((cur_abi == PIANO_MCA_ABI_OS4 || cur_abi == PIANO_MCA_ABI_OS3) && cur_pdo_n >= 1u)) {
        piano_mca_scan_sched_track(sc, cur_abi, role, pd_state, verify);
        return 0;
    }
    if (sc->session_scans == 1u) {
        const int settle_edge = (role != 0u) && (rdo != 0u || raw_type == 10u || raw_type == 11u) &&
                                (sc->last_role == 0u || cur_pdo_n == 0u || cur_abi == PIANO_MCA_ABI_PENDING_SETTLE);
        const int settle_due = (now_ms >= sc->attach_ms && (now_ms - sc->attach_ms) >= 4000u);
        if (settle_edge || settle_due) {
            sc->session_scans = 2u;
            piano_mca_scan_sched_track(sc, cur_abi, role, pd_state, verify);
            return 1;
        }
    } else if (sc->session_scans == 2u) {
        const int pd_promoted = (sc->last_pd_state < 2u && pd_state == 2u);
        const int verify_started = (sc->last_verify == 0u && verify != 0u);
        const int late_role_recover = (cur_abi == PIANO_MCA_ABI_UNKNOWN && role != (uint32_t)sc->last_role &&
                                       now_ms >= sc->attach_ms && (now_ms - sc->attach_ms) >= 10000u);
        if (pd_promoted || verify_started || late_role_recover) {
            sc->session_scans = 3u;
            piano_mca_scan_sched_track(sc, cur_abi, role, pd_state, verify);
            return 1;
        }
    }
    piano_mca_scan_sched_track(sc, cur_abi, role, pd_state, verify);
    return 0;
}

/* ABI-aware downstream PD sink readiness gate fixing the McaPdState == 2 trap on HyperOS 4 Fixed PD. */
static inline int piano_mca_pd_sink_ready(
    PianoMcaAbi abi, int32_t pd_state, int32_t otg_boost,
    int32_t typec_mode, int32_t raw_type, uint32_t rdo)
{
    if (abi == PIANO_MCA_ABI_OS3) return pd_state == 2 ? 1 : 0;
    if (abi == PIANO_MCA_ABI_OS4 || abi == PIANO_MCA_ABI_OS4_NOPDO) {
        const int pd_active = (pd_state == 1 || pd_state == 2);
        const int pd_evidence = (raw_type == 10 || raw_type == 11 || (((rdo >> 28) & 0xfu) >= 1u));
        return (pd_active && otg_boost == 0 && typec_mode != 0 && pd_evidence) ? 1 : 0;
    }
    return 0;
}

/* Bounded pure-C formatting helpers (no libc stdio required, always NUL-terminated). */
typedef struct {
    char *dst;
    uint32_t cap;
    uint32_t pos;
} PianoMcaFmtBuf;

static inline void piano_mca_fmt_ch(PianoMcaFmtBuf *b, char c)
{
    if (b->cap > 1u && b->pos < b->cap - 1u) b->dst[b->pos] = c;
    b->pos++;
}

static inline void piano_mca_fmt_str(PianoMcaFmtBuf *b, const char *s)
{
    if (!s) return;
    while (*s) piano_mca_fmt_ch(b, *s++);
}

static inline void piano_mca_fmt_u32(PianoMcaFmtBuf *b, uint32_t v)
{
    char rev[16];
    uint32_t n = 0u;
    do {
        rev[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v && n < 16u);
    while (n--) piano_mca_fmt_ch(b, rev[n]);
}

static inline void piano_mca_fmt_i32(PianoMcaFmtBuf *b, int32_t v)
{
    if (v < 0) {
        piano_mca_fmt_ch(b, '-');
        uint32_t u = (uint32_t)(-(v + 1)) + 1u;
        piano_mca_fmt_u32(b, u);
    } else {
        piano_mca_fmt_u32(b, (uint32_t)v);
    }
}

static inline void piano_mca_fmt_hex(PianoMcaFmtBuf *b, uint32_t v)
{
    static const char hx[] = "0123456789abcdef";
    char rev[16];
    uint32_t n = 0u;
    do {
        rev[n++] = hx[v & 0xfu];
        v >>= 4;
    } while (v && n < 16u);
    while (n--) piano_mca_fmt_ch(b, rev[n]);
}

static inline void piano_mca_fmt_end(PianoMcaFmtBuf *b)
{
    if (!b->dst || !b->cap) return;
    const uint32_t nul = b->pos < b->cap ? b->pos : (b->cap - 1u);
    b->dst[nul] = '\0';
}

static inline uint32_t piano_mca_scan_fmt_props(const PianoMcaScan *s, char *buf, uint32_t cap)
{
    PianoMcaFmtBuf b = {buf, cap, 0u};
    if (!buf || !cap) return 0u;
    if (!s || !s->done) { piano_mca_fmt_str(&b, "none"); piano_mca_fmt_end(&b); return b.pos; }
    uint32_t printed = 0u;
    for (uint32_t i = 0u; i < PIANO_MCA_SCAN_COUNT; ++i) {
        if (((s->rc_ok_mask >> i) & 1ULL) && s->w[i][0] != 0u) {
            if (printed++) piano_mca_fmt_ch(&b, ' ');
            piano_mca_fmt_hex(&b, piano_mca_scan_prop(i));
            piano_mca_fmt_ch(&b, ':');
            piano_mca_fmt_hex(&b, s->w[i][0]);
        }
    }
    if (!printed) piano_mca_fmt_str(&b, "none");
    piano_mca_fmt_end(&b);
    return b.pos;
}

static inline uint32_t piano_mca_scan_fmt_tail_rc(const PianoMcaScan *s, char *buf, uint32_t cap)
{
    PianoMcaFmtBuf b = {buf, cap, 0u};
    if (!buf || !cap) return 0u;
    if (!s || !s->done) { piano_mca_fmt_str(&b, "none"); piano_mca_fmt_end(&b); return b.pos; }
    for (uint32_t off = 0u; off < PIANO_MCA_SCAN_TAIL_COUNT; ++off) {
        const uint32_t prop = PIANO_MCA_SCAN_TAIL_FIRST + off;
        const int idx = piano_mca_scan_index(prop);
        if (idx < 0) continue;
        if (off) piano_mca_fmt_ch(&b, ' ');
        piano_mca_fmt_hex(&b, prop);
        piano_mca_fmt_ch(&b, ':');
        piano_mca_fmt_i32(&b, s->rc[idx]);
        piano_mca_fmt_ch(&b, '/');
        piano_mca_fmt_u32(&b, s->pay_len[idx]);
    }
    piano_mca_fmt_end(&b);
    return b.pos;
}

static inline uint32_t piano_mca_scan_fmt_pdo_raw(const PianoMcaScan *s, char *buf, uint32_t cap)
{
    PianoMcaFmtBuf b = {buf, cap, 0u};
    if (!buf || !cap) return 0u;
    if (!s || !s->done) { piano_mca_fmt_str(&b, "none"); piano_mca_fmt_end(&b); return b.pos; }
    for (uint32_t off = 0u; off < PIANO_MCA_SCAN_RAW_COUNT; ++off) {
        const uint32_t prop = PIANO_MCA_SCAN_RAW_FIRST + off;
        const int idx = piano_mca_scan_index(prop);
        if (idx < 0) continue;
        if (off) piano_mca_fmt_str(&b, " | ");
        piano_mca_fmt_hex(&b, prop);
        piano_mca_fmt_str(&b, ":rc=");
        piano_mca_fmt_i32(&b, s->rc[idx]);
        piano_mca_fmt_str(&b, ",len=");
        piano_mca_fmt_u32(&b, s->pay_len[idx]);
        piano_mca_fmt_str(&b, ",nz=");
        piano_mca_fmt_u32(&b, s->nz[idx]);
        piano_mca_fmt_ch(&b, '[');
        for (uint32_t k = 0u; k < 8u; ++k) {
            if (k) piano_mca_fmt_ch(&b, ',');
            piano_mca_fmt_hex(&b, s->pdo_probe_w[off][k]);
        }
        piano_mca_fmt_ch(&b, ']');
    }
    piano_mca_fmt_end(&b);
    return b.pos;
}

static inline uint32_t piano_mca_scan_fmt_pdos(const PianoMcaScan *s, char *buf, uint32_t cap)
{
    PianoMcaFmtBuf b = {buf, cap, 0u};
    if (!buf || !cap) return 0u;
    if (!s || !s->done) { piano_mca_fmt_str(&b, "none"); piano_mca_fmt_end(&b); return b.pos; }
    uint32_t lists = 0u;
    for (uint32_t c = 0u; c < 3u; ++c) {
        if (!s->pdo_cand_n[c]) continue;
        if (lists++) piano_mca_fmt_str(&b, " | ");
        piano_mca_fmt_hex(&b, PIANO_MCA_SCAN_PDO_FIRST + c);
        piano_mca_fmt_ch(&b, '(');
        piano_mca_fmt_str(&b, piano_mca_pdo_fmt_name(s->pdo_fmt[c]));
        piano_mca_fmt_str(&b, "):");
        for (uint32_t slot = 0u; slot < s->pdo_cand_n[c] && slot < 7u; ++slot) {
            if (slot) piano_mca_fmt_ch(&b, ',');
            piano_mca_fmt_ch(&b, '#');
            piano_mca_fmt_u32(&b, slot + 1u);
            piano_mca_fmt_ch(&b, ':');
            if (!s->pdo_cand[c][slot][0]) {
                piano_mca_fmt_str(&b, "empty");
            } else {
                piano_mca_fmt_u32(&b, s->pdo_cand[c][slot][0]);
                if (s->pdo_cand[c][slot][1] != s->pdo_cand[c][slot][0]) {
                    piano_mca_fmt_ch(&b, '-');
                    piano_mca_fmt_u32(&b, s->pdo_cand[c][slot][1]);
                }
                piano_mca_fmt_ch(&b, '@');
                piano_mca_fmt_u32(&b, s->pdo_cand[c][slot][2]);
            }
        }
    }
    if (!lists) piano_mca_fmt_str(&b, "none");
    piano_mca_fmt_end(&b);
    return b.pos;
}

/* Clean-room OtgPolicy sink veto: any verified sink indicator vetoes OTG active transitions
 * and keeps cpAllow = 1. Handles both OS4 pd_state == 1 (Fixed PD) and pd_state == 2 (SNK_Ready)
 * while permitting genuine OTG DFP host (ucsi_sink=0, data_role=2, mca_online=0 or boost=1). */
static inline int piano_otg_sink_veto(int ucsi_sink, int mca_online, int mca_otg_boost, int data_role, int pd_state)
{
    if (ucsi_sink) return 1;
    if (mca_online && !mca_otg_boost) return 1;
    if (data_role == 1) return 1;
    if (!mca_otg_boost && data_role != 2 && (pd_state == 1 || pd_state == 2)) return 1;
    return 0;
}

/* Clean-room Stage 2 Dual-Lock write guard for PD_FIXED (0x21018 OS3 / 0x21019 OS4)
 * and PPS (0x21017 OS3 / 0x21018 OS4). Fails closed unless static ABI, 4-point attach
 * state, and advertised PDO/APDO match strictly. Safe vSafe5V (5000 mV) withdrawal is
 * always allowed once ABI is verified. */
static inline int piano_mca_stage2_write_allowed(
    PianoMcaAbi abi, uint32_t os3_prop, uint32_t value, uint8_t bytes,
    int hv_allowed, int pps_allowed,
    const uint32_t verified_pdos[7][3], uint32_t verified_pdo_n,
    int ucsi_connected, int ucsi_sink, int ucsi_pd,
    uint32_t data_role, uint32_t pd_state, uint32_t otg_plugin)
{
    if (bytes != 4u || !piano_mca_abi_allows_writes(abi)) return 0;
    if (os3_prop == 0x21018u) {
        if (value == 5000u) return 1;
        if (value != 9000u || !hv_allowed) return 0;
        if (!ucsi_connected || !ucsi_sink || !ucsi_pd) return 0;
        if ((data_role != 1u && data_role != 2u) || (pd_state != 1u && pd_state != 2u) || otg_plugin != 0u) return 0;
        if (!verified_pdos || verified_pdo_n < 2u || verified_pdo_n > 7u) return 0;
        if (verified_pdos[0][0] != 5000u || verified_pdos[0][1] != 5000u || verified_pdos[0][2] < 500u) return 0;
        for (uint32_t i = 1u; i < verified_pdo_n; ++i)
            if (verified_pdos[i][0] == 9000u && verified_pdos[i][1] == 9000u && verified_pdos[i][2] >= 500u) return 1;
        return 0;
    }
    if (os3_prop == 0x21017u) {
        if (!hv_allowed || !pps_allowed) return 0;
        if (!ucsi_connected || !ucsi_sink || !ucsi_pd) return 0;
        if ((data_role != 1u && data_role != 2u) || pd_state != 2u || otg_plugin != 0u) return 0;
        const uint32_t mv = (value >> 16) * 20u;
        const uint32_t ma = (value & 0xffffu) * 50u;
        if (mv != 9000u || ma < 500u || ma > 2500u) return 0;
        if (!verified_pdos || verified_pdo_n < 2u || verified_pdo_n > 7u) return 0;
        if (verified_pdos[0][0] != 5000u || verified_pdos[0][1] != 5000u || verified_pdos[0][2] < 500u) return 0;
        for (uint32_t i = 1u; i < verified_pdo_n; ++i)
            if (verified_pdos[i][0] < verified_pdos[i][1] &&
                verified_pdos[i][0] <= 9000u && verified_pdos[i][1] >= 9000u && verified_pdos[i][2] >= ma)
                return 1;
        return 0;
    }
    return 0;
}

/* Stage 2 Fixed 9V VBUS closed-loop watchdog with HV_ASKED arming-race fix:
 * - WD_OFF (0): idle at 5V.
 * - WD_ASKED (1): OVP (> 10500 mV) active immediately; UVP (< 7800 mV) disarmed until first
 *   sample in [8000..10500] mV transitions to WD_ARMED_9V (avoids false UVP while PD ramps 5V->9V).
 * - WD_ARMED_9V (2): OVP (> 10500 mV) instant trip; UVP (< 7800 mV) > 800 ms trip with 200 mV
 *   recovery hysteresis (>= 8000 mV clears UVP timer).
 * - WD_TRIPPED (3): forces 5000 mV + ICL <= 1500 mA until debounced physical detach (>= 1500 ms). */
enum {
    PIANO_HV_WD_OFF = 0,
    PIANO_HV_WD_ASKED = 1,
    PIANO_HV_WD_ARMED_9V = 2,
    PIANO_HV_WD_TRIPPED = 3,
};

#define PIANO_HV_WD_OVP_MV 10500u
#define PIANO_HV_WD_UVP_MV 7800u
#define PIANO_HV_WD_ARM_MV 8000u
#define PIANO_HV_WD_UVP_MS 800u
#define PIANO_HV_WD_DETACH_MS 1500u

typedef struct {
    uint8_t state;
    uint8_t attached;
    uint8_t hv_active;
    uint8_t uvp_armed;
    uint8_t hv_session_fault;
    uint8_t fault_kind; /* 0 none, 1 OVP, 2 UVP */
    uint64_t hv_requested_ms;
    uint64_t low_vbus_since_ms;
    uint64_t detach_since_ms;
} PianoMcaHvWatchdog;

typedef struct {
    uint8_t fault_tripped;
    uint8_t force_5v;
    uint32_t icl_cap_ma;
} PianoMcaHvWatchdogOut;

static inline void piano_mca_hv_watchdog_reset(PianoMcaHvWatchdog *w)
{
    uint8_t *b = (uint8_t *)w;
    if (!w) return;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*w); ++i) b[i] = 0u;
}

static inline void piano_mca_hv_watchdog_arm(PianoMcaHvWatchdog *w, uint64_t now_ms)
{
    if (!w) return;
    w->attached = 1u;
    w->detach_since_ms = 0u;
    if (!w->hv_session_fault && w->state == PIANO_HV_WD_OFF) {
        w->state = PIANO_HV_WD_ASKED;
        w->hv_active = 1u;
        w->uvp_armed = 0u;
        w->hv_requested_ms = now_ms;
        w->low_vbus_since_ms = 0u;
    }
}

/* Host-initiated intentional step-down (9V -> 5V for thermal/SOC/sleep/mode 0):
 * disarms UVP BEFORE writing PD_FIXED=5000 so normal withdrawal never false-latches fault. */
static inline void piano_mca_hv_watchdog_disarm_intentional_5v(PianoMcaHvWatchdog *w)
{
    if (!w || w->hv_session_fault) return;
    w->state = PIANO_HV_WD_OFF;
    w->hv_active = 0u;
    w->uvp_armed = 0u;
    w->low_vbus_since_ms = 0u;
}

static inline PianoMcaHvWatchdogOut piano_mca_hv_watchdog_step(
    PianoMcaHvWatchdog *w, uint64_t now_ms, int attached, int vbus_valid, uint32_t vbus_mv)
{
    PianoMcaHvWatchdogOut out = {0u, 0u, 2500u};
    if (!w) return out;
    if (!attached) {
        if (!w->attached && !w->hv_session_fault) {
            w->detach_since_ms = 0u;
            return out;
        }
        if (!w->detach_since_ms) {
            w->detach_since_ms = now_ms ? now_ms : 1u;
        } else if (now_ms >= w->detach_since_ms && (now_ms - w->detach_since_ms) >= PIANO_HV_WD_DETACH_MS) {
            piano_mca_hv_watchdog_reset(w);
            return out;
        }
        if (w->hv_session_fault) {
            out.fault_tripped = 1u;
            out.force_5v = 1u;
            out.icl_cap_ma = 1500u;
        }
        return out;
    }
    w->attached = 1u;
    w->detach_since_ms = 0u;
    if (w->hv_session_fault) {
        out.fault_tripped = 1u;
        out.force_5v = 1u;
        out.icl_cap_ma = 1500u;
        return out;
    }
    /* OVP (> 10500 mV) is active immediately during ASKED and ARMED_9V (and anytime VBUS spikes). */
    if (vbus_valid && vbus_mv > PIANO_HV_WD_OVP_MV) {
        w->state = PIANO_HV_WD_TRIPPED;
        w->hv_session_fault = 1u;
        w->fault_kind = 1u;
        w->hv_active = 0u;
        w->uvp_armed = 0u;
        out.fault_tripped = 1u;
        out.force_5v = 1u;
        out.icl_cap_ma = 1500u;
        return out;
    }
    if (w->state == PIANO_HV_WD_ASKED && vbus_valid && vbus_mv >= PIANO_HV_WD_ARM_MV) {
        w->state = PIANO_HV_WD_ARMED_9V;
        w->uvp_armed = 1u;
        w->low_vbus_since_ms = 0u;
        return out;
    }
    if (w->state == PIANO_HV_WD_ARMED_9V && w->uvp_armed && vbus_valid) {
        if (vbus_mv < PIANO_HV_WD_UVP_MV) {
            if (!w->low_vbus_since_ms) w->low_vbus_since_ms = now_ms ? now_ms : 1u;
            const uint64_t since = w->low_vbus_since_ms;
            if (now_ms >= since && (now_ms - since) > PIANO_HV_WD_UVP_MS) {
                w->state = PIANO_HV_WD_TRIPPED;
                w->hv_session_fault = 1u;
                w->fault_kind = 2u;
                w->hv_active = 0u;
                w->uvp_armed = 0u;
                out.fault_tripped = 1u;
                out.force_5v = 1u;
                out.icl_cap_ma = 1500u;
                return out;
            }
        } else if (vbus_mv >= PIANO_HV_WD_ARM_MV) {
            w->low_vbus_since_ms = 0u;
        }
    }
    return out;
}

/* Clean-room 9V Fixed ICL gate aligned with ChargePolicy.c (hv >= 1 && hv_caps) and
 * live VirtualSkinValid == 0: raises 1600 mA up to 2500 mA (22.5 W) when hv_level >= 1,
 * hv_caps != 0, source >= 2500 mA, connector < 50 C (required) with no chgr/skin hot holds,
 * and any published chgr (< 75 C) or skin (< 42 C) reading within thermal thresholds. */
static inline uint32_t piano_charge_icl_9v_fixed_opt(
    uint32_t source_ma, uint32_t hv_level, int hv_caps,
    int skin_valid, int skin_hot, int32_t skin_dc,
    int conn_valid, int conn_hot, int32_t conn_dc,
    int chgr_valid, int chgr_hot, int32_t chgr_dc)
{
    if (source_ma < 100u) return 0u;
    uint32_t cap = 1600u;
    const int conn_ok = conn_valid && !conn_hot && conn_dc > -400 && conn_dc < 500;
    const int chgr_ok = !chgr_hot && (!chgr_valid || (chgr_dc > -400 && chgr_dc < 750));
    const int skin_ok = !skin_hot && (!skin_valid || (skin_dc > -400 && skin_dc < 420));
    if (hv_level >= 1u && hv_caps && source_ma >= 2500u && conn_ok && chgr_ok && skin_ok) cap = 2500u;
    return source_ma < cap ? source_ma : cap;
}

#ifdef __cplusplus
}
#endif
#endif
