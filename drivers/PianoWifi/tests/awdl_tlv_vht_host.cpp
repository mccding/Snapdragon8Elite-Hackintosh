// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for AWDL Phase 2A/2B HT 2SS + VHT80 TLV codec (NwAwdlProto.h / NwAwdlProto.c):
//   1. TLV 0x07 2SS HT (0x006e, AMPDU 0x1b, MCS 0..15) encode/decode round-trip
//   2. TLV 0x11 VHT80 2SS (14B, MCS0-9 0xfffa, 867 Mbps) & Opclass 128 emit ONLY when advertise_vht80=true (Pitfall 2)
//   3. Malformed/truncated TLV 0x07 & 0x11 boundary resilience (ASan/UBSan clean)
//   4. Unknown high-numbered TLVs (0x19..0xff) captured into telemetry without OOB
//   5. Fast-mode consecutive same-channel slot dwell merge (up to 260 ms) & active 5G ch 6 suppression
#include "NwAwdlProto.h"
#include <cstdio>
#include <cstring>

static int gChecks = 0;
static int gFailures = 0;

#define CHECK(expr)                                                                  \
  do {                                                                               \
    ++gChecks;                                                                       \
    if (!(expr)) {                                                                   \
      ++gFailures;                                                                   \
      std::printf("awdl_tlv_vht_host FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);  \
    }                                                                                \
  } while (0)

static const uint8_t kSelfMac[6] = {0x02u, 0xaau, 0xbbu, 0xccu, 0xddu, 0x01u};
static const uint8_t kPeerMac[6] = {0x02u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u};

static bool findTlvInFrame(const uint8_t *frame, size_t len, uint8_t type,
                           const uint8_t **outVal, uint16_t *outLen)
{
  if (!frame || len < NW_AWDL_MIN_ACTION_FRAME_LEN) return false;
  size_t off = NW_AWDL_MIN_ACTION_FRAME_LEN;
  while (off + NW_AWDL_TLV_HDR_LEN <= len) {
    const uint8_t t = frame[off];
    const uint16_t l = uint16_t(frame[off + 1u]) | (uint16_t(frame[off + 2u]) << 8u);
    if (off + NW_AWDL_TLV_HDR_LEN + l > len) return false;
    if (t == type) {
      if (outVal) *outVal = frame + off + NW_AWDL_TLV_HDR_LEN;
      if (outLen) *outLen = l;
      return true;
    }
    off += NW_AWDL_TLV_HDR_LEN + l;
  }
  return false;
}

static enum nw_mgmt_rx_class feedRxAction(nw_awdl_proto *rxp, const uint8_t *frame, size_t len,
                                          uint32_t freqMhz, int8_t rssi, uint64_t nowMs)
{
  nw_awdl_rx_meta meta = {};
  const enum nw_mgmt_rx_class cls =
      nw_awdl_classify_rx_frame(frame, len, freqMhz, rssi, nowMs * 1000ULL, &meta);
  if (cls == NW_MGMT_RX_AWDL_PSF || cls == NW_MGMT_RX_AWDL_MIF || cls == NW_MGMT_RX_AWDL_ACTION) {
    (void)nw_awdl_proto_ingest_rx(rxp, &meta, frame, len, nowMs);
  }
  return cls;
}

static void testPitfall2AndVhtRoundTrip()
{
  nw_awdl_proto txp;
  nw_awdl_proto_init(&txp, kSelfMac, 1000u);
  nw_awdl_proto_set_enabled(&txp, true, NW_AWDL_OPER_MODE_USER_BRIDGE, 1000u);

  // Default: advertise_vht80 is false -> MUST NOT emit TLV 0x11 or Opclass 128 (Pitfall 2)
  uint8_t frame20[NW_AWDL_MAX_FRAME_LEN];
  size_t n20 = 0u;
  CHECK(nw_awdl_proto_build_psf(&txp, 1100000ULL, frame20, sizeof(frame20), &n20) == 0);
  CHECK(n20 >= NW_AWDL_MIN_ACTION_FRAME_LEN);
  const uint8_t *val = nullptr;
  uint16_t vlen = 0u;
  CHECK(!findTlvInFrame(frame20, n20, NW_AWDL_TLV_VHT_CAPS, &val, &vlen));

  // TLV 0x07 must advertise 2SS HT (0x006e, AMPDU 0x1b, MCS 0..15 = 0xff 0xff)
  CHECK(findTlvInFrame(frame20, n20, NW_AWDL_TLV_ENH_DATA_RATE_CAPS, &val, &vlen));
  CHECK(vlen == 20u);
  if (val && vlen == 20u) {
    const uint16_t ht = uint16_t(val[2]) | (uint16_t(val[3]) << 8u);
    CHECK(ht == NW_AWDL_HT_CAPS_2SS);
    CHECK(val[4] == 0x1bu);
    CHECK(val[5] == 0xffu && val[6] == 0xffu);
  }

  // ChanSeq in 20 MHz mode must NEVER emit opclass 128
  CHECK(findTlvInFrame(frame20, n20, NW_AWDL_TLV_CHANSEQ, &val, &vlen));
  CHECK(vlen == 38u);
  if (val && vlen == 38u) {
    for (unsigned i = 0u; i < 16u; ++i) {
      CHECK(val[6u + i * 2u + 1u] != NW_AWDL_OPCLASS_80MHZ);
    }
  }

  // Even after airportd installs a sparse 4-slot custom_chanseq, advertise_vht80 MUST override
  // all 16 ChanSeq slots to hwdp_chan with Opclass 128 so peers see 100% VHT80 duty cycle.
  const uint16_t sparse[16] = {5745u, 0u, 5745u, 0u, 0u, 0u, 0u, 0u, 2437u, 0u, 5745u, 0u, 0u, 0u, 0u, 0u};
  CHECK(nw_awdl_proto_set_chanseq_mhz(&txp, sparse, 16u) == 0);
  CHECK(txp.custom_chanseq);
  nw_awdl_proto_set_vht80(&txp, true);
  nw_awdl_proto_set_hwdp_chan(&txp, 36u);
  uint8_t frame80[NW_AWDL_MAX_FRAME_LEN];
  size_t n80 = 0u;
  CHECK(nw_awdl_proto_build_psf(&txp, 1250000ULL, frame80, sizeof(frame80), &n80) == 0);
  CHECK(n80 > n20);
  CHECK(findTlvInFrame(frame80, n80, NW_AWDL_TLV_VHT_CAPS, &val, &vlen));
  CHECK(vlen == NW_AWDL_VHT_CAPS_LEN);
  if (val && vlen == NW_AWDL_VHT_CAPS_LEN) {
    CHECK(val[0] == 0xbfu && val[1] == 0x0cu);  // IEEE 802.11 VHT Capabilities IE EID=191, Len=12
    const uint32_t vhtCaps = uint32_t(val[2]) | (uint32_t(val[3]) << 8u) |
                             (uint32_t(val[4]) << 16u) | (uint32_t(val[5]) << 24u);
    const uint16_t rxMcs = uint16_t(val[6]) | (uint16_t(val[7]) << 8u);
    const uint16_t rxMax = uint16_t(val[8]) | (uint16_t(val[9]) << 8u);
    const uint16_t txMcs = uint16_t(val[10]) | (uint16_t(val[11]) << 8u);
    const uint16_t txMax = uint16_t(val[12]) | (uint16_t(val[13]) << 8u);
    CHECK(vhtCaps == NW_AWDL_VHT_CAPS_INFO_2SS);
    CHECK(rxMcs == NW_AWDL_VHT_MCS_MAP_2SS_MCS9);
    CHECK(txMcs == NW_AWDL_VHT_MCS_MAP_2SS_MCS9);
    CHECK(rxMax == NW_AWDL_VHT_MAX_RATE_867);
    CHECK(txMax == NW_AWDL_VHT_MAX_RATE_867);
  }
  CHECK(findTlvInFrame(frame80, n80, NW_AWDL_TLV_CHANSEQ, &val, &vlen));
  unsigned op128Ch36Slots = 0u;
  if (val && vlen == 38u) {
    for (unsigned i = 0u; i < 16u; ++i) {
      if (val[6u + i * 2u] == 36u && val[6u + i * 2u + 1u] == NW_AWDL_OPCLASS_80MHZ) ++op128Ch36Slots;
    }
  }
  CHECK(op128Ch36Slots == 16u);

  // Feed the VHT80 PSF into a receiver peer parser and verify peer capability extraction
  nw_awdl_proto rxp;
  nw_awdl_proto_init(&rxp, kPeerMac, 1000u);
  nw_awdl_proto_set_enabled(&rxp, true, NW_AWDL_OPER_MODE_USER_BRIDGE, 1000u);
  CHECK(feedRxAction(&rxp, frame80, n80, NW_AWDL_SOCIAL_CH_149_MHZ, -42, 1300u) == NW_MGMT_RX_AWDL_PSF);
  const nw_awdl_peer *peer = nw_awdl_proto_find_peer(&rxp, kSelfMac);
  CHECK(peer != nullptr);
  if (peer) {
    CHECK(peer->has_ht_caps);
    CHECK(peer->has_vht_caps);
    CHECK(peer->supports_80mhz);
    CHECK(peer->max_nss == 2u);
    CHECK(peer->ht_caps == NW_AWDL_HT_CAPS_2SS);
    CHECK(peer->vht_caps == NW_AWDL_VHT_CAPS_INFO_2SS);
    CHECK(peer->vht_rx_mcs == NW_AWDL_VHT_MCS_MAP_2SS_MCS9);
    CHECK(peer->vht_tx_mcs == NW_AWDL_VHT_MCS_MAP_2SS_MCS9);
  }

  // Standalone VHT caps payload builder
  uint8_t vhtVal[NW_AWDL_VHT_CAPS_LEN] = {};
  CHECK(nw_awdl_build_vht_caps_tlv(vhtVal) == 0);
  CHECK(nw_awdl_build_vht_caps_tlv(nullptr) < 0);
}

static void testMalformedAndUnknownTlvs()
{
  nw_awdl_proto txp;
  nw_awdl_proto_init(&txp, kSelfMac, 2000u);
  nw_awdl_proto_set_enabled(&txp, true, NW_AWDL_OPER_MODE_USER_BRIDGE, 2000u);
  uint8_t base[NW_AWDL_MAX_FRAME_LEN];
  size_t baseLen = 0u;
  CHECK(nw_awdl_proto_build_psf(&txp, 2100000ULL, base, sizeof(base), &baseLen) == 0);
  CHECK(baseLen >= NW_AWDL_MIN_ACTION_FRAME_LEN);

  // Append truncated TLV 0x11 (lengths 0..13): must not crash or set has_vht_caps
  for (uint16_t badLen = 0u; badLen < NW_AWDL_VHT_CAPS_LEN; ++badLen) {
    uint8_t buf[NW_AWDL_MAX_FRAME_LEN];
    std::memcpy(buf, base, baseLen);
    buf[baseLen] = NW_AWDL_TLV_VHT_CAPS;
    buf[baseLen + 1u] = uint8_t(badLen & 0xffu);
    buf[baseLen + 2u] = uint8_t(badLen >> 8u);
    std::memset(buf + baseLen + 3u, 0xa5, badLen);

    nw_awdl_proto rxp;
    nw_awdl_proto_init(&rxp, kPeerMac, 2000u);
    nw_awdl_proto_set_enabled(&rxp, true, NW_AWDL_OPER_MODE_USER_BRIDGE, 2000u);
    CHECK(feedRxAction(&rxp, buf, baseLen + 3u + badLen, NW_AWDL_SOCIAL_CH_149_MHZ, -50, 2200u) ==
          NW_MGMT_RX_AWDL_PSF);
    const nw_awdl_peer *peer = nw_awdl_proto_find_peer(&rxp, kSelfMac);
    CHECK(peer != nullptr);
    if (peer) CHECK(!peer->has_vht_caps);
  }

  // Unknown high-numbered TLVs (0x19..0x24): captured safely into telemetry
  nw_awdl_proto rxp;
  nw_awdl_proto_init(&rxp, kPeerMac, 3000u);
  nw_awdl_proto_set_enabled(&rxp, true, NW_AWDL_OPER_MODE_USER_BRIDGE, 3000u);
  uint8_t unkFrame[NW_AWDL_MAX_FRAME_LEN];
  std::memcpy(unkFrame, base, baseLen);
  const uint8_t samplePayload[6] = {0xde, 0xad, 0xbe, 0xef, 0x26, 0x03};
  size_t off = baseLen;
  for (uint8_t t = 0x19u; t < 0x25u; ++t) {
    unkFrame[off] = t;
    unkFrame[off + 1u] = sizeof(samplePayload);
    unkFrame[off + 2u] = 0u;
    std::memcpy(unkFrame + off + 3u, samplePayload, sizeof(samplePayload));
    off += 3u + sizeof(samplePayload);
  }
  // Truncated trailing TLV whose claimed length exceeds buffer -> cleanly classified as malformed
  uint8_t truncFrame[NW_AWDL_MAX_FRAME_LEN];
  std::memcpy(truncFrame, unkFrame, off);
  truncFrame[off] = 0x7fu;
  truncFrame[off + 1u] = 0xffu;
  truncFrame[off + 2u] = 0x00u;
  CHECK(feedRxAction(&rxp, truncFrame, off + 5u, NW_AWDL_SOCIAL_CH_149_MHZ, -48, 3100u) == NW_MGMT_RX_MALFORMED);

  CHECK(feedRxAction(&rxp, unkFrame, off, NW_AWDL_SOCIAL_CH_149_MHZ, -48, 3200u) == NW_MGMT_RX_AWDL_PSF);
  CHECK(rxp.stats.unknown_tlv_count == 12u);
  CHECK(rxp.stats.last_unknown_tlv_type == 0x24u);
  CHECK(rxp.stats.last_unknown_tlv_len == sizeof(samplePayload));
  CHECK(std::memcmp(rxp.stats.last_unknown_tlv_sample, samplePayload, sizeof(samplePayload)) == 0);

  // Apple PSF/MIF trailing 0x00 alignment padding (2B, 4B, 8B) and 4-byte trailing 802.11 FCS must be accepted
  static constexpr size_t kPads[3] = {2u, 4u, 8u};
  for (size_t pi = 0u; pi < 3u; ++pi) {
    const size_t pad = kPads[pi];
    uint8_t padded[NW_AWDL_MAX_FRAME_LEN];
    std::memcpy(padded, base, baseLen);
    std::memset(padded + baseLen, 0, pad);
    nw_awdl_rx_meta meta = {};
    CHECK(nw_awdl_classify_rx_frame(padded, baseLen + pad, NW_AWDL_SOCIAL_CH_149_MHZ, -45, 3300000ULL, &meta) ==
          NW_MGMT_RX_AWDL_PSF);
    CHECK(meta.tlv_len == baseLen - NW_AWDL_MIN_ACTION_FRAME_LEN);
  }
  {
    uint8_t withFcs[NW_AWDL_MAX_FRAME_LEN];
    std::memcpy(withFcs, base, baseLen);
    withFcs[baseLen + 0u] = 0xa1u;
    withFcs[baseLen + 1u] = 0xb2u;
    withFcs[baseLen + 2u] = 0xc3u;
    withFcs[baseLen + 3u] = 0xd4u;
    nw_awdl_rx_meta meta = {};
    CHECK(nw_awdl_classify_rx_frame(withFcs, baseLen + 4u, NW_AWDL_SOCIAL_CH_149_MHZ, -45, 3400000ULL, &meta) ==
          NW_MGMT_RX_AWDL_PSF);
    CHECK(meta.tlv_len == baseLen - NW_AWDL_MIN_ACTION_FRAME_LEN);
  }
  {
    uint8_t padAndFcs[NW_AWDL_MAX_FRAME_LEN];
    std::memcpy(padAndFcs, base, baseLen);
    padAndFcs[baseLen + 0u] = 0x00u;
    padAndFcs[baseLen + 1u] = 0x00u;
    padAndFcs[baseLen + 2u] = 0xdeu;
    padAndFcs[baseLen + 3u] = 0xadu;
    padAndFcs[baseLen + 4u] = 0xbeu;
    padAndFcs[baseLen + 5u] = 0xefu;
    nw_awdl_rx_meta meta = {};
    CHECK(nw_awdl_classify_rx_frame(padAndFcs, baseLen + 6u, NW_AWDL_SOCIAL_CH_149_MHZ, -45, 3500000ULL, &meta) ==
          NW_MGMT_RX_AWDL_PSF);
    CHECK(meta.tlv_len == baseLen - NW_AWDL_MIN_ACTION_FRAME_LEN);
  }
}

static void testFastModeDwellAndCh6Suppression()
{
  nw_awdl_proto p;
  nw_awdl_proto_init(&p, kSelfMac, 1000u);
  nw_awdl_proto_set_enabled(&p, true, NW_AWDL_OPER_MODE_USER_BRIDGE, 1000u);
  nw_awdl_proto_set_fast_mode(&p, true, true);

  // Fast mode + suppress_ch6_active rebuilds active_chanseq to 5 GHz only (zero ch 6 slots)
  uint8_t bigEth[1200] = {};
  std::memcpy(bigEth, kPeerMac, 6u);
  std::memcpy(bigEth + 6u, kSelfMac, 6u);
  bigEth[12] = 0x86u;
  bigEth[13] = 0xddu;
  bigEth[14] = 0x60u;          // IPv6
  bigEth[14 + 6] = 6u;         // TCP
  bigEth[14 + 40 + 2] = 0x22u; // dport 8770 (AirDrop)
  bigEth[14 + 40 + 3] = 0x42u;
  bigEth[14 + 40 + 12] = 0x50u;
  CHECK(nw_awdl_proto_note_tx_eth(&p, bigEth, sizeof(bigEth), 1100u));
  CHECK(nw_awdl_proto_is_escalated(&p, 1100u));
  CHECK(!nw_awdl_proto_ch6_active(&p, 1100u));

  // Consecutive same-channel slots merge dwell up to NW_AWDL_ROC_FAST_MAX_DWELL_MS (260 ms)
  for (unsigned i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) p.active_chanseq[i] = 149u;
  const uint32_t fastDwell = nw_awdl_proto_consecutive_slot_dwell_ms(&p, 1100u);
  CHECK(fastDwell > NW_AWDL_ROC_MAX_DWELL_MS && fastDwell <= NW_AWDL_ROC_FAST_MAX_DWELL_MS);

  // Disable fast mode -> dwell returns to single-slot cap (<= 66 ms) and ch 6 returns in default active_chanseq
  nw_awdl_proto_set_fast_mode(&p, false, false);
  CHECK(nw_awdl_proto_ch6_active(&p, 1100u));
  for (unsigned i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) p.active_chanseq[i] = 149u;
  const uint32_t normDwell = nw_awdl_proto_consecutive_slot_dwell_ms(&p, 1100u);
  CHECK(normDwell >= 20u && normDwell <= NW_AWDL_ROC_MAX_DWELL_MS);
}

int main()
{
  testPitfall2AndVhtRoundTrip();
  testMalformedAndUnknownTlvs();
  testFastModeDwellAndCh6Suppression();
  if (gFailures) {
    std::printf("awdl_tlv_vht_host: %d FAILURES (%d checks)\n", gFailures, gChecks);
    return 1;
  }
  std::printf("awdl_tlv_vht_host: ALL PASS (%d checks, 0 failures)\n", gChecks);
  return 0;
}
