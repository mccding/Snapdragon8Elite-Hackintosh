// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan regression suite for Stage 1 HyperOS 3/4 read-only MCA scan and OtgPolicy sink veto.
#include "PianoMca.h"
#include "PianoMcaScan.h"
#include <cstdio>
#include <cstring>
#include <set>
#include <vector>

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond, ...)                                                           \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(cond)) {                                                             \
            ++g_failures;                                                          \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__);                       \
            std::printf(__VA_ARGS__);                                              \
            std::printf("\n");                                                     \
        }                                                                          \
    } while (0)

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static std::vector<uint8_t> make_resp(const uint8_t *req, int32_t retcode, const uint8_t *payload, uint32_t n)
{
    std::vector<uint8_t> r(PIANO_MCA_RESPONSE_BYTES, 0);
    wr32(&r[0], PIANO_MCA_OWNER);
    wr32(&r[4], PIANO_MCA_TYPE_REQUEST);
    wr32(&r[8], rd32(req + 8));
    wr32(&r[12], rd32(req + 12));
    wr32(&r[16], (uint32_t)retcode);
    wr32(&r[20], rd32(req + 16));
    if (payload && n) std::memcpy(&r[24], payload, n < 256u ? n : 256u);
    return r;
}

static void wr_pdo(uint8_t *payload, uint32_t slot, uint32_t lo, uint32_t hi, uint32_t ma)
{
    wr32(payload + slot * 12u + 0u, lo);
    wr32(payload + slot * 12u + 4u, hi);
    wr32(payload + slot * 12u + 8u, ma);
}

struct MockFw {
    int mode = 4;               // 3=OS3, 4=OS4, 5=future (+2 property shift), 6=double-insert anomaly
    bool has_67w_pps = false;
    bool sink = true;
    std::vector<uint32_t> read_props;
    std::vector<uint32_t> write_props;

    std::vector<uint8_t> handle(const uint8_t *req)
    {
        const uint32_t op = rd32(req + 8);
        const uint32_t prop = rd32(req + 12);
        if (op == PIANO_MCA_OP_WRITE) {
            write_props.push_back(prop);
            return make_resp(req, -1, nullptr, 0);
        }
        read_props.push_back(prop);
        uint8_t pl[256] = {};
        if (prop == 0x20002u) { wr32(pl, 4950000u); return make_resp(req, 0, pl, 4); }
        if (prop == 0x20004u) { wr32(pl, 1450000u); return make_resp(req, 0, pl, 4); }
        if (prop == 0x2000cu) { wr32(pl, 10u); return make_resp(req, 0, pl, 4); }
        if (prop == 0x2008u) { wr32(pl, 1500u); return make_resp(req, 0, pl, 4); }
        if (prop == 0x202au) { wr32(pl, 30u); return make_resp(req, 0, pl, 4); }
        if (prop == 0x2003u) { pl[0] = 1u; return make_resp(req, 0, pl, 1); }
        if (prop == 0x2001u) { wr32(pl, 1u); return make_resp(req, 0, pl, 4); }
        if (prop == 0x2007u) { wr32(pl, 5200u); return make_resp(req, 0, pl, 4); }
        if (prop == 0x20001u) { wr32(pl, 1u); return make_resp(req, 0, pl, 4); }

        if (prop == 0x21002u) { wr32(pl, 0u); return make_resp(req, 0, pl, 4); }

        if (mode == 3) {
            if (prop >= 0x21027u) return make_resp(req, -22, nullptr, 0);
            if (prop < 0x2100bu || prop > 0x21026u) return make_resp(req, -22, nullptr, 0);
            switch (prop) {
            case 0x2100cu: wr32(pl, sink ? 1u : 2u); break;
            case 0x2100du: wr32(pl, sink ? 2u : 0u); break;
            case 0x21011u:
                if (sink) {
                    wr_pdo(pl, 0, 5000, 5000, 3000);
                    wr_pdo(pl, 1, 9000, 9000, 3000);
                }
                return make_resp(req, 0, pl, 84);
            case 0x21015u: wr32(pl, 3u); break;
            case 0x21016u: wr32(pl, 1u); break; // CC orientation on OS3
            case 0x21018u: wr32(pl, 5000u); break;
            case 0x21020u: wr32(pl, 0u); break;
            case 0x21022u: wr32(pl, 1u); break;
            default: wr32(pl, 0u); break;
            }
            return make_resp(req, 0, pl, 4);
        }

        // HyperOS 4 (+1 shift at 0x2100b), plus negative variants 5/6
        const uint32_t max_ok = (mode == 5) ? 0x21028u : 0x21027u;
        if (prop < 0x2100bu || prop > max_ok) return make_resp(req, -22, nullptr, 0);
        switch (prop) {
        case 0x2100cu: wr32(pl, 0u); break;              // OS3 0x2100b
        case 0x2100du: wr32(pl, sink ? 1u : 2u); break;  // DATA_ROLE
        case 0x2100eu: wr32(pl, sink ? 2u : 0u); break;  // PD_STATE = SNK_Ready
        case 0x21011u: return make_resp(req, 0, pl, 84); // PD_VERIFIED=0 zero-filled (reproduces McaPDONow=0)
        case 0x21012u:
            if (sink && mode != 5) {
                // Xiaomi single USB-A 67W Fixed PDOs
                wr_pdo(pl, 0, 5000, 5000, 3000);
                wr_pdo(pl, 1, 9000, 9000, 3000);
                wr_pdo(pl, 2, 15000, 15000, 3000);
                wr_pdo(pl, 3, 20000, 20000, 3250);
                if (has_67w_pps) wr_pdo(pl, 4, 3300, 11000, 6100);
            }
            return make_resp(req, 0, pl, 84);
        case 0x21013u:
            if (sink && mode == 5) wr_pdo(pl, 0, 5000, 5000, 3000);
            return make_resp(req, 0, pl, 84);
        case 0x21016u: wr32(pl, mode == 6 ? 0u : 3u); break; // TYPEC_MODE (mode 6 simulates second insert before 0x21016)
        case 0x21017u: wr32(pl, 1u); break;                 // CC_ORI
        case 0x21019u: wr32(pl, 5000u); break;               // PD_FIXED active readback
        case 0x21020u: wr32(pl, 1u); break;                  // neighbouring flag causing OS3 0x21020 OTG flap
        case 0x21021u: wr32(pl, mode == 6 ? 1u : 0u); break; // OTG_PLUGIN
        case 0x21023u: wr32(pl, 1u); break;                  // SNK_SRC
        default: wr32(pl, 0u); break;
        }
        return make_resp(req, 0, pl, 4);
    }
};

static int run_scan_to_end(PianoMca *m, MockFw *fw, PianoMcaScan *scan, int timeout_at_idx = -1, bool send_late_on_to = false)
{
    uint8_t req[PIANO_MCA_REQUEST_BYTES];
    int saw_scan_done = 0;
    for (int guard = 0; guard < 128; ++guard) {
        if (piano_mca_next(m, req) == PIANO_MCA_REQUEST_BYTES) {
            if (m->scan && m->scan->in_flight && (int)m->scan->idx == timeout_at_idx) {
                piano_mca_timeout(m);
                if (send_late_on_to) {
                    auto late = fw->handle(req);
                    CHECK(piano_mca_receive(m, late.data(), (uint32_t)late.size()) == McaIgnored,
                          "late scan reply after timeout must be ignored");
                }
                continue;
            }
            auto resp = fw->handle(req);
            const int res = piano_mca_receive(m, resp.data(), (uint32_t)resp.size());
            if (res == McaScanDone) {
                saw_scan_done = 1;
                break;
            }
        } else {
            break;
        }
    }
    CHECK(scan->done == 1u && scan->active == 0u, "scan finished");
    return saw_scan_done;
}

static void test_sequence_and_os4_67w()
{
    PianoMca m;
    PianoMcaScan scan;
    MockFw fw;
    fw.mode = 4;
    fw.has_67w_pps = true;
    piano_mca_init(&m, 0, 0);
    piano_mca_link(&m, 1);
    piano_mca_allow_scan(&m, &scan);

    // Finish initial cycle first so cursor == NO_CYCLE
    uint8_t req[PIANO_MCA_REQUEST_BYTES];
    int cycle_done = 0;
    for (int i = 0; i < 64 && !cycle_done; ++i) {
        if (piano_mca_next(&m, req) == PIANO_MCA_REQUEST_BYTES) {
            auto resp = fw.handle(req);
            if (piano_mca_receive(&m, resp.data(), (uint32_t)resp.size()) == McaCycleDone) cycle_done = 1;
        }
    }
    CHECK(cycle_done == 1 && m.cursor == 0xffu, "initial cycle completed");
    fw.read_props.clear();
    fw.write_props.clear();

    CHECK(piano_mca_scan_start(&m) == 0, "scan starts cleanly");
    CHECK(piano_mca_scan_start(&m) == -1, "duplicate scan_start while active rejected");
    // Refresh triggered during active scan is deferred until scan finishes
    piano_mca_refresh(&m);
    CHECK(m.refresh_wanted == 1u && m.cursor == 0xffu, "refresh deferred while scan active");

    CHECK(run_scan_to_end(&m, &fw, &scan) == 1, "McaScanDone returned");
    CHECK(m.cursor == 0u && m.refresh_wanted == 0u, "deferred refresh resumes after McaScanDone");

    CHECK(fw.write_props.empty(), "ZERO writes emitted during Stage 1 scan");
    CHECK(fw.read_props.size() == PIANO_MCA_SCAN_COUNT, "exact 31 scan reads issued");
    CHECK(fw.read_props[0] == 0x21002u, "first scan prop is 0x21002 baseline");
    for (size_t i = 1; i < fw.read_props.size(); ++i)
        CHECK(fw.read_props[i] == 0x2100bu + (uint32_t)(i - 1u), "contiguous 0x2100b..0x21028 order");
    for (uint32_t p : fw.read_props) CHECK(!(p >= 0x21003u && p <= 0x2100au), "MiPPS VDM slots 0x21003..0x2100a skipped");

    CHECK(scan.skipped_vdm == 1u && scan.timeouts == 0u, "scan metadata clean");
    CHECK(scan.rc[piano_mca_scan_index(0x21027u)] == 0 && scan.rc[piano_mca_scan_index(0x21028u)] == -22,
          "OS4 cliff 0x21027=0 / 0x21028=-22 captured");
    CHECK(scan.pdo_cand_n[0] == 0u && scan.pdo_cand_n[1] == 5u, "0x21011 empty and 0x21012 has 5 PDOs");
    CHECK(scan.pdo_raw[1][0][0] == 5000u && scan.pdo_raw[1][0][2] == 3000u, "PDO#1 5V/3A");
    CHECK(scan.pdo_raw[1][1][0] == 9000u && scan.pdo_raw[1][1][2] == 3000u, "PDO#2 9V/3A");
    CHECK(scan.pdo_raw[1][2][0] == 15000u && scan.pdo_raw[1][2][2] == 3000u, "PDO#3 15V/3A");
    CHECK(scan.pdo_raw[1][3][0] == 20000u && scan.pdo_raw[1][3][2] == 3250u, "PDO#4 20V/3.25A");
    CHECK(scan.pdo_raw[1][4][0] == 3300u && scan.pdo_raw[1][4][1] == 11000u &&
          scan.pdo_raw[1][4][2] == 6100u && scan.pdo_cand[1][4][2] == 5000u,
          "raw >5A APDO preserved while clamped to 5000mA");

    // Reproduce the post-sleep scalar footprint and two fixed OS4 offers.
    for (int variant = 0; variant < 9; ++variant) {
        PianoMcaScan wake = scan;
        uint8_t flag[256] = {}, list[256] = {}, tail[256] = {};
        flag[0] = variant == 1 ? 2 : 1;
        if (variant == 2) flag[255] = 1;
        if (variant == 3) wr_pdo(flag, 0, 5000, 5000, 3000);
        if (variant != 4) wr_pdo(list, 0, 5000, 5000, 3000);
        wr_pdo(list, 1, 9000, 9000, 3000);
        if (variant == 5) tail[100] = 1;
        piano_mca_scan_record(&wake, piano_mca_scan_index(0x21011u), 0, flag, variant == 6 ? 4u : 256u);
        piano_mca_scan_record(&wake, piano_mca_scan_index(0x21012u), 0, list, 256u);
        piano_mca_scan_record(&wake, piano_mca_scan_index(0x21013u), 0, tail, 256u);
        if (variant == 7) wake.w[piano_mca_scan_index(0x2100du)][0] = 0;
        CHECK(piano_mca_scan_classify_ex(&wake, 1, variant != 8, 1, 2) ==
              (variant ? PIANO_MCA_ABI_UNKNOWN : PIANO_MCA_ABI_OS4), "wake scalar requires intact shifted sink evidence");
    }
    const PianoMcaAbi abi = piano_mca_scan_classify(&scan, 1, 1, 1);
    CHECK(abi == PIANO_MCA_ABI_OS4, "classified as PIANO_MCA_ABI_OS4");
    CHECK(piano_mca_pd_id(abi, 0x21018u) == 0x21019u, "OS4 PD_FIXED mapped to 0x21019");
    CHECK(piano_mca_pd_id(abi, 0x21017u) == 0x21018u, "OS4 PPS mapped to 0x21018");
    CHECK(piano_mca_pd_id(abi, 0x21002u) == 0x21002u, "below 0x2100b unshifted");

    // Re-test Xiaomi single USB-A 67W without APDO (only 4 Fixed PDOs: 5/9/15/20V)
    fw.has_67w_pps = false;
    piano_mca_link(&m, 1);
    while (piano_mca_next(&m, req) == PIANO_MCA_REQUEST_BYTES) {
        auto resp = fw.handle(req);
        if (piano_mca_receive(&m, resp.data(), (uint32_t)resp.size()) == McaCycleDone) break;
    }
    CHECK(piano_mca_scan_start(&m) == 0 && run_scan_to_end(&m, &fw, &scan) == 1, "Fixed-only 67W scan done");
    CHECK(scan.pdo_cand_n[1] == 4u && piano_mca_scan_classify(&scan, 1, 1, 1) == PIANO_MCA_ABI_OS4,
          "4-Fixed-PDO Xiaomi 67W brick still classifies OS4");
}

static void test_os3_and_midcycle()
{
    PianoMca m;
    PianoMcaScan scan;
    MockFw fw;
    fw.mode = 3;
    piano_mca_init(&m, 0, 0);
    piano_mca_allow_scan(&m, &scan);
    piano_mca_link(&m, 1); // sets cursor = 0

    // Request scan mid-cycle; must wait until cycle ends before running scan
    CHECK(piano_mca_scan_start(&m) == 0, "scan queued during active cycle");
    uint8_t req[PIANO_MCA_REQUEST_BYTES];
    int saw_cycle = 0, saw_scan = 0;
    for (int i = 0; i < 96; ++i) {
        if (piano_mca_next(&m, req) != PIANO_MCA_REQUEST_BYTES) break;
        auto resp = fw.handle(req);
        const int res = piano_mca_receive(&m, resp.data(), (uint32_t)resp.size());
        if (res == McaCycleDone) { CHECK(saw_scan == 0, "cycle finishes before scan begins"); saw_cycle = 1; }
        if (res == McaScanDone) { saw_scan = 1; break; }
    }
    CHECK(saw_cycle == 1 && saw_scan == 1, "mid-cycle -> between-cycles scan completes");
    const PianoMcaAbi abi = piano_mca_scan_classify(&scan, 1, 1, 1);
    CHECK(abi == PIANO_MCA_ABI_OS3, "classified as PIANO_MCA_ABI_OS3");
    CHECK(piano_mca_pd_id(abi, 0x21018u) == 0x21018u && piano_mca_pd_id(abi, 0x21017u) == 0x21017u, "OS3 unshifted");
}

static void test_negatives_and_timeouts()
{
    PianoMca m;
    PianoMcaScan scan;
    MockFw fw;
    uint8_t req[PIANO_MCA_REQUEST_BYTES];

    // Fail closed mapping for UNKNOWN
    CHECK(piano_mca_pd_id(PIANO_MCA_ABI_UNKNOWN, 0x21002u) == 0u, "UNKNOWN returns 0 below 0x2100b too");
    CHECK(piano_mca_pd_id(PIANO_MCA_ABI_UNKNOWN, 0x21018u) == 0u, "UNKNOWN blocks PD_FIXED");

    // Hypothetical +2 property shift puts the PDO at 0x21013 -> UNKNOWN
    fw.mode = 5;
    piano_mca_init(&m, 0, 0);
    piano_mca_allow_scan(&m, &scan);
    piano_mca_link(&m, 1);
    while (piano_mca_next(&m, req) == PIANO_MCA_REQUEST_BYTES) {
        auto resp = fw.handle(req);
        if (piano_mca_receive(&m, resp.data(), (uint32_t)resp.size()) == McaCycleDone) break;
    }
    CHECK(piano_mca_scan_start(&m) == 0 && run_scan_to_end(&m, &fw, &scan) == 1, "mode 5 scan completes");
    CHECK(scan.pdo_cand_n[2] == 1u && piano_mca_scan_classify(&scan, 1, 1, 1) == PIANO_MCA_ABI_UNKNOWN,
          "PDO at 0x21013 rejects the hypothetical +2 shift");

    // Double-insertion anomaly (0x21016==0 and 0x21021==1 under active PD sink) -> UNKNOWN
    fw.mode = 6;
    piano_mca_link(&m, 1);
    while (piano_mca_next(&m, req) == PIANO_MCA_REQUEST_BYTES) {
        auto resp = fw.handle(req);
        if (piano_mca_receive(&m, resp.data(), (uint32_t)resp.size()) == McaCycleDone) break;
    }
    CHECK(piano_mca_scan_start(&m) == 0 && run_scan_to_end(&m, &fw, &scan) == 1, "mode 6 scan completes");
    CHECK(piano_mca_scan_classify(&scan, 1, 1, 1) == PIANO_MCA_ABI_UNKNOWN, "double-insert anomaly -> UNKNOWN");

    // Timeout on tail boundary 0x21027 in OS3 -> rc=-60 != 0 MUST NOT masquerade as OOB!
    fw.mode = 3;
    piano_mca_link(&m, 1);
    while (piano_mca_next(&m, req) == PIANO_MCA_REQUEST_BYTES) {
        auto resp = fw.handle(req);
        if (piano_mca_receive(&m, resp.data(), (uint32_t)resp.size()) == McaCycleDone) break;
    }
    CHECK(piano_mca_scan_start(&m) == 0, "timeout scan started");
    (void)run_scan_to_end(&m, &fw, &scan, piano_mca_scan_index(0x21027u), true);
    CHECK(scan.timeouts == 1u && scan.rc[piano_mca_scan_index(0x21027u)] == -60, "boundary timeout recorded as -60");
    CHECK(piano_mca_scan_classify(&scan, 1, 1, 1) == PIANO_MCA_ABI_UNKNOWN, "boundary timeout fails closed to UNKNOWN");

    // Withdraw scan cleanly while in flight
    CHECK(piano_mca_scan_start(&m) == 0, "withdraw scan started");
    CHECK(piano_mca_next(&m, req) == PIANO_MCA_REQUEST_BYTES && scan.in_flight == 1u, "scan in flight");
    piano_mca_allow_scan(&m, nullptr);
    CHECK(m.in_flight == 0u && m.scan == nullptr, "scan withdrawn cleanly");
}

static void test_otg_sink_veto()
{
    // Exact 67W/Mac flapping telemetry on OS4: ucsi_sink=1, mca_online=1, boost=0, data_role=1, pd_state=2
    CHECK(piano_otg_sink_veto(1, 1, 0, 1, 2) == 1, "active PD sink vetoes OTG");
    CHECK(piano_otg_sink_veto(1, 0, 0, 0, 0) == 1, "UCSI sink alone vetoes OTG");
    CHECK(piano_otg_sink_veto(0, 1, 0, 0, 0) == 1, "online without boost vetoes OTG");
    CHECK(piano_otg_sink_veto(0, 0, 0, 1, 0) == 1, "UFP data role vetoes OTG");
    CHECK(piano_otg_sink_veto(0, 0, 0, 0, 2) == 1, "SNK_Ready PD state vetoes OTG");
    // Genuine OTG host (S2): sink=0, online=0 (or boost=1), data_role=2 (DFP), pd_state=0
    CHECK(piano_otg_sink_veto(0, 0, 0, 2, 0) == 0, "real OTG DFP without external VBUS allowed");
    CHECK(piano_otg_sink_veto(0, 1, 1, 2, 0) == 0, "own OTG boost active allowed");
}

int main()
{
    test_sequence_and_os4_67w();
    test_os3_and_midcycle();
    test_negatives_and_timeouts();
    test_otg_sink_veto();
    std::printf("PASS test_mca_os4_scan_host: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
