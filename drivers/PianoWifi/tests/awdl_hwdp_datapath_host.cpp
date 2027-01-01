// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for AWDL Phase 2B HWDP data path & en0 isolation (WifiDp.h + WifiAwdlEngine.h):
//   1. 26B QoS Data (FC=0x0088) + 8B LLC/SNAP + 8B Apple AWDL subheader encap/decap round-trip
//   2. Pitfall 3 hard routing: IPv6 mDNS multicast (kMdnsMac) & all multicast/broadcast/non-ready peers -> kMgmtTx;
//      ready TDLS unicast -> kHwdpTclBank1
//   3. TCL Bank 1 setup: RAW | ADDRX_EN | VDEV_CHECK, INDEX_LOOKUP_EN=0, TX CSUM permanently OFF, batched flush
//   4. REO2SW1 hard demux + cross-dpPoll A-MSDU rx_mpdu_start persistence (4 subframes across kDpRxBudget boundary)
//   5. en0 Ethernet hardware-decapped A-MSDU delivery with ZERO cross-interface leakage
#include "WifiAwdlEngine.h"
#include "WifiDp.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

using namespace pianowifi;
using namespace pianowifi::awdl;

static int gChecks = 0;
static int gFailures = 0;

#define CHECK(expr)                                                                      \
  do {                                                                                   \
    ++gChecks;                                                                           \
    if (!(expr)) {                                                                       \
      ++gFailures;                                                                       \
      std::printf("awdl_hwdp_datapath_host FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);\
    }                                                                                    \
  } while (0)

struct FakeChip {
  std::map<uint32_t, uint32_t> regs;
  uint32_t tclDoorbellWrites = 0;
};

static uint32_t chipRd(void *ctx, uint32_t addr)
{
  auto &c = *static_cast<FakeChip *>(ctx);
  auto it = c.regs.find(addr);
  return it == c.regs.end() ? 0u : it->second;
}

static void chipWr(void *ctx, uint32_t addr, uint32_t val)
{
  auto &c = *static_cast<FakeChip *>(ctx);
  c.regs[addr] = val;
  if (addr == kDpTcl1R2) ++c.tclDoorbellWrites;
}

static void put32(uint8_t *p, uint32_t v)
{
  for (unsigned i = 0u; i < 4u; ++i) p[i] = uint8_t(v >> (8u * i));
}

static uint32_t get32(const uint8_t *p)
{
  uint32_t v = 0u;
  for (unsigned i = 0u; i < 4u; ++i) v |= uint32_t(p[i]) << (8u * i);
  return v;
}

static const uint8_t kSelfMac[6] = {0x02u, 0x50u, 0x49u, 0x41u, 0x4eu, 0x04u};
static const uint8_t kPeerMac[6] = {0x02u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u};
static const uint8_t kApMac[6]   = {0x3cu, 0x52u, 0xa1u, 0x10u, 0x20u, 0x30u};
static const uint8_t kMdnsMac[6] = {0x33u, 0x33u, 0x00u, 0x00u, 0x00u, 0xfbu};
static const uint8_t kBcast[6]   = {0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu};

static std::vector<uint8_t> makeIpv6Eth(const uint8_t dst[6], const uint8_t src[6], uint8_t tag, uint32_t payloadLen)
{
  std::vector<uint8_t> f(14u + payloadLen, tag);
  std::memcpy(f.data(), dst, 6u);
  std::memcpy(f.data() + 6u, src, 6u);
  f[12] = 0x86u;
  f[13] = 0xddu;
  if (payloadLen >= 4u) {
    f[14] = 0x60u;
    f[15] = tag;
  }
  if (payloadLen >= 40u) {
    const uint16_t ip6Pl = uint16_t(payloadLen - 40u);
    f[18] = uint8_t(ip6Pl >> 8u);
    f[19] = uint8_t(ip6Pl & 0xffu);
  }
  return f;
}

static void fillRxBuf(HttRx &rx, uint32_t cookie, const uint8_t *data, uint32_t len, uint32_t decap,
                      bool firstMsdu, bool lastMsdu, uint32_t pad = 0u, uint16_t peerId = 0u, uint8_t tid = 0u)
{
  uint8_t *va = rx.refillVa[cookie];
  std::memset(va, 0, kRxBufferBytes);
  put32(va + kRxDescInfo14, kRxDescMsduDone);
  uint32_t info5 = (pad & kRxDescL3PadMask) << kRxDescL3PadShift;
  if (firstMsdu) info5 |= kRxDescFirstMsdu;
  if (lastMsdu) info5 |= kRxDescLastMsdu;
  va[kRxDescInfo5] = uint8_t(info5 & 0xffu);
  va[kRxDescInfo5 + 1u] = uint8_t((info5 >> 8u) & 0xffu);
  put32(va + kRxDescInfo10, len & kRxDescMsduLenMask);
  put32(va + kRxDescInfo11, decap << kRxDescDecapShift);
  va[kRxDescPeerId] = uint8_t(peerId & 0xffu);
  va[kRxDescPeerId + 1u] = uint8_t((peerId >> 8u) & 0xffu);
  put32(va + kRxDescMpduInfo2, (uint32_t(tid) & kRxDescTidMask) << kRxDescTidShift);
  std::memcpy(va + kRxDescBytes + pad, data, len);
}

static void postReo(Dp &dp, uint32_t slot, uint32_t cookie, uint32_t len, bool first, bool last)
{
  uint8_t *e = dp.reo.va + (slot % dp.reo.entries) * dp.reo.words * 4u;
  std::memset(e, 0, dp.reo.words * 4u);
  const uint64_t bus = dp.rx->refillBus[cookie];
  put32(e, uint32_t(bus));
  put32(e + 4u, (uint32_t(bus >> 32u) & 0xffu) | (kDpRbmSw1 << 8u) | (cookie << 12u));
  uint32_t flags = (len & kDpMsduLenMask) << kDpMsduLenShift;
  if (first) flags |= kDpMsduFirst;
  if (last) flags |= kDpMsduLast;
  put32(e + 16u, flags);
  put32(e + 28u, 0u);
}

static void testQosEncapDecapAndRouting()
{
  // 1. 26B QoS Data (FC=0x0088) + 8B LLC/SNAP + 8B Apple subheader round-trip
  const auto eth = makeIpv6Eth(kPeerMac, kSelfMac, 0x5au, 120u);
  uint8_t dot11[2048];
  const uint32_t dlen = encapEthToDot11Data(eth.data(), uint32_t(eth.size()), kSelfMac, 0x123u,
                                            dot11, sizeof(dot11), true);
  CHECK(dlen == 26u + 8u + 8u + 120u);
  CHECK(dot11[0] == 0x88u && dot11[1] == 0x00u);  // QoS Data FC=0x0088
  CHECK(std::memcmp(dot11 + 4u, kPeerMac, 6u) == 0);
  CHECK(std::memcmp(dot11 + 10u, kSelfMac, 6u) == 0);
  CHECK(std::memcmp(dot11 + 16u, kPianoAwdlBssid, 6u) == 0);

  uint8_t outEth[2048];
  const uint32_t elen = decapDot11DataToEth(dot11, dlen, outEth, sizeof(outEth));
  CHECK(elen == eth.size());
  CHECK(std::memcmp(outEth, eth.data(), eth.size()) == 0);

  // 2. Pitfall 3 hard routing guarantees
  const auto mdns = makeIpv6Eth(kMdnsMac, kSelfMac, 0x11u, 64u);
  const auto bcast = makeIpv6Eth(kBcast, kSelfMac, 0x22u, 64u);
  CHECK(awdlRouteTxFrame(mdns.data(), uint32_t(mdns.size()), true, true) == AwdlTxRoute::kMgmtTx);
  CHECK(awdlRouteTxFrame(bcast.data(), uint32_t(bcast.size()), true, true) == AwdlTxRoute::kMgmtTx);
  CHECK(awdlRouteTxFrame(eth.data(), uint32_t(eth.size()), true, false) == AwdlTxRoute::kMgmtTx);
  CHECK(awdlRouteTxFrame(eth.data(), uint32_t(eth.size()), false, true) == AwdlTxRoute::kMgmtTx);
  CHECK(awdlRouteTxFrame(eth.data(), uint32_t(eth.size()), true, true) == AwdlTxRoute::kHwdpTclBank1);
}

static void testTclBank1AndCrossPollAmsdu()
{
  const uint32_t bytes = 32u << 20;
  uint8_t *window = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, bytes));
  CHECK(window != nullptr);
  Arena arena;
  arenaInit(arena, window, 0x1'4000'0000ull, bytes);
  HttRx rx;
  CHECK(httPlan(rx, arena, true));
  httFill(rx);
  Dp dp;
  CHECK(dpPlan(dp, arena, &rx));

  FakeChip chip;
  ChipIo io{&chip, chipRd, chipWr};
  dpProgram(dp, io);
  dpTxSetup(dp, io, 0u, kDpPdevSingle, 0u, 0u);

  // Verify TCL Bank 1 bitmask invariants (WCN7860 NATIVE_WIFI + HAL_ENCRYPT_TYPE_OPEN + ADDRX_EN + VDEV_CHECK, INDEX_LOOKUP=0, TX CSUM off)
  CHECK(kDpBankAwdlRaw == (kDpBankEncapNativeWifi | kDpBankEncryptOpen | kDpBankAddrX | kDpBankVdevCheck));
  CHECK(((kDpBankAwdlRaw >> 1u) & 0x3u) == 1u);  // NATIVE_WIFI encap
  CHECK(((kDpBankAwdlRaw >> 3u) & 0xfu) == 7u);  // HAL_ENCRYPT_TYPE_OPEN
  CHECK((kDpBankAwdlRaw & kDpBankIndexLookup) == 0u);

  dpAwdlTxSetup(dp, io, kAwdlHwdpVdevId, kDpPdevSingle, 0u, 0u);
  CHECK(dp.awdlTxReady && dp.awdlRxEnabled);
  CHECK(dp.awdlBank == 1u);
  CHECK(chip.regs[kDpTclBankConfig + 4u * dp.awdlBank] == kDpBankAwdlRaw);

  // Batch 4 Native Wi-Fi AWDL frames (24B 802.11 header, FC=0x0008; hardware inserts QoS Ctl from TCL tid)
  const auto eth = makeIpv6Eth(kPeerMac, kSelfMac, 0x77u, 100u);
  uint8_t dot11[2048];
  const uint32_t dlen = encapEthToDot11Data(eth.data(), uint32_t(eth.size()), kSelfMac, 7u, dot11, sizeof(dot11), false);
  CHECK(dot11[0] == 0x08u && dlen == 24u + 8u + 8u + 100u);
  const uint32_t bellsBefore = chip.tclDoorbellWrites;
  for (int i = 0; i < 4; ++i) {
    CHECK(dpSendAwdlRawDeferred(dp, io, dot11, dlen, 0u));
  }
  CHECK(chip.tclDoorbellWrites == bellsBefore);
  dpFlushTcl(dp, io);
  CHECK(chip.tclDoorbellWrites == bellsBefore + 1u);
  CHECK(dp.st.awdlTxFrames == 4u);
  CHECK(dpInFlightTxCount(dp) == 4u);

  // Inspect first TCL Bank 1 descriptor: bankId=1 in info0, len in info2, vdevId=3 in info3, info4=0 (ADDRX_EN)
  const uint8_t *desc0 = dp.tcl.va;
  const uint32_t info0 = get32(desc0 + 8u);
  const uint32_t info2 = get32(desc0 + 16u);
  const uint32_t info3 = get32(desc0 + 20u);
  const uint32_t info4 = get32(desc0 + 24u);
  CHECK(((info0 >> kDpTclBankShift) & 0x3fu) == dp.awdlBank);
  CHECK((info2 & 0xffffu) == dlen);
  CHECK(((info3 >> kDpTclVdevShift) & 0xffu) == kAwdlHwdpVdevId);
  CHECK(info4 == 0u);

  // Verify zero-copy dpSendAwdlRawDirect writes identical 802.11 bytes directly into the DMA buffer
  const bool directOk = dpSendAwdlRawDirect(dp, io, 0u, 0u, [&](uint8_t *dst, uint32_t cap) -> uint32_t {
    return encapEthToDot11Data(eth.data(), uint32_t(eth.size()), kSelfMac, 7u, dst, cap, false);
  });
  CHECK(directOk);
  CHECK(dp.st.awdlTxFrames == 5u && dpInFlightTxCount(dp) == 5u);
  CHECK(std::memcmp(dp.tx[4].va, dot11, dlen) == 0);
  // Zero-length encap must fail cleanly without leaking the TX buffer or advancing TCL ring
  const bool badDirect = dpSendAwdlRawDirect(dp, io, 0u, 0u, [](uint8_t *, uint32_t) -> uint32_t { return 0u; });
  CHECK(!badDirect && dp.st.awdlTxFrames == 5u && dpInFlightTxCount(dp) == 5u);

  // ---- REO2SW1 cross-dpPoll A-MSDU persistence + en0 Ethernet A-MSDU isolation ----
  // Build 4 distinct IEEE 802.11 RAW A-MSDU subframes: [14B A-MSDU subframe hdr (DA,SA,be16 len)] + [LLC/SNAP + Apple AWDL + IPv6].
  // Subframe 0 is preceded by the 26B QoS Data header (FC=0x0088, QoS A-MSDU Present=0x80).
  std::vector<std::vector<uint8_t>> awdlSubPayloads;
  for (uint8_t s = 0u; s < 4u; ++s) {
    auto e = makeIpv6Eth(kSelfMac, kPeerMac, uint8_t(0x90u + s), 80u);
    uint8_t full[512];
    const uint32_t fl = encapEthToDot11Data(e.data(), uint32_t(e.size()), kPeerMac, uint16_t(100u + s),
                                            full, sizeof(full), true);
    const uint32_t msduLen = fl - 26u;  // 8B LLC/SNAP + 8B Apple AWDL + 80B IPv6
    std::vector<uint8_t> buf;
    if (s == 0u) {
      full[24] |= 0x80u;  // A-MSDU Present bit in QoS Control
      buf.insert(buf.end(), full, full + 26u);
    }
    // 14B IEEE 802.11 A-MSDU subframe header: DA(6), SA(6), Length(2 BE)
    buf.insert(buf.end(), kSelfMac, kSelfMac + 6u);
    buf.insert(buf.end(), kPeerMac, kPeerMac + 6u);
    buf.push_back(uint8_t(msduLen >> 8u));
    buf.push_back(uint8_t(msduLen & 0xffu));
    buf.insert(buf.end(), full + 26u, full + fl);
    awdlSubPayloads.push_back(std::move(buf));
  }

  // Queue (kDpRxBudget - 2) = 254 en0 Ethernet frames (including a 2-subframe Ethernet A-MSDU!) BEFORE
  // the 4-subframe AWDL Raw A-MSDU so subframes 0 & 1 are processed in dpPoll #1 and subframes 2 & 3 in dpPoll #2!
  uint32_t slot = 0u;
  const uint32_t en0Count = kDpRxBudget - 2u;
  for (uint32_t i = 0u; i < en0Count; ++i) {
    // Use tag 0x10..0x4f for en0 frames so AWDL tags 0x90..0x93 are strictly disjoint
    auto ef = makeIpv6Eth(kSelfMac, kApMac, uint8_t(0x10u + (i & 0x3fu)), 60u);
    // Test en0 hardware-decapped Ethernet A-MSDU on slots 0 & 1 (first=1,last=0 then first=0,last=1)
    const bool f = (i == 1u) ? false : true;
    const bool l = (i == 0u) ? false : true;
    fillRxBuf(rx, slot, ef.data(), uint32_t(ef.size()), kRxDecapEthernet, f, l);
    postReo(dp, slot, slot, uint32_t(ef.size()), f, l);
    ++slot;
  }
  for (uint32_t s = 0u; s < 4u; ++s) {
    const bool f = (s == 0u);
    const bool l = (s == 3u);
    fillRxBuf(rx, slot, awdlSubPayloads[s].data(), uint32_t(awdlSubPayloads[s].size()), kRxDecapRaw, f, l);
    postReo(dp, slot, slot, uint32_t(awdlSubPayloads[s].size()), f, l);
    ++slot;
  }
  *dp.reo.theirs = slot * dp.reo.words;

  uint32_t gotEn0 = 0u;
  std::vector<uint8_t> gotAwdlTags;
  auto deliver = [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
    if (kind == kDpRxEthernet) {
      ++gotEn0;
      // Ensure NO AWDL tag leaked onto en0
      CHECK(length >= 16u && !(frame[15] >= 0x90u && frame[15] <= 0x93u));
    } else if (kind == kDpRxAwdlRaw) {
      uint8_t dec[2048];
      const uint32_t dl = decapDot11DataToEth(frame, length, dec, sizeof(dec));
      CHECK(dl == 14u + 80u);
      if (dl >= 16u) gotAwdlTags.push_back(dec[15]);
    } else {
      CHECK(false);
    }
  };

  // Poll #1 hits kDpRxBudget (256): 254 en0 + first 2 AWDL A-MSDU subframes -> saves rx_mpdu_start across poll!
  dpPoll(dp, io, deliver);
  CHECK(gotEn0 == en0Count);
  CHECK(gotAwdlTags.size() == 2u);
  CHECK(dp.awdlAmsdu.active);

  // Poll #2 processes remaining 2 AWDL A-MSDU subframes using persisted rx_mpdu_start!
  dpPoll(dp, io, deliver);
  CHECK(gotEn0 == en0Count);
  CHECK(gotAwdlTags.size() == 4u);
  CHECK(!dp.awdlAmsdu.active);
  CHECK(dp.st.awdlRxAmsduCrossPoll >= 1u);
  CHECK(dp.st.awdlRxFrames == 4u);
  for (uint8_t s = 0u; s < 4u && s < gotAwdlTags.size(); ++s) {
    CHECK(gotAwdlTags[s] == uint8_t(0x90u + s));
  }

  // Also test hardware-decapped Native Wi-Fi (kRxDecapNativeWifi, 24B non-QoS hdr + 4B trailing FCS) on REO2SW1
  auto nwEth = makeIpv6Eth(kSelfMac, kPeerMac, 0xa5u, 80u);
  uint8_t nwDot11[512];
  const uint32_t nwLen = encapEthToDot11Data(nwEth.data(), uint32_t(nwEth.size()), kPeerMac, 200u,
                                             nwDot11, sizeof(nwDot11), false);
  nwDot11[nwLen] = 0xdeu;
  nwDot11[nwLen + 1u] = 0xadu;
  nwDot11[nwLen + 2u] = 0xbeu;
  nwDot11[nwLen + 3u] = 0xefu;
  fillRxBuf(rx, slot, nwDot11, nwLen + 4u, kRxDecapNativeWifi, true, true);
  postReo(dp, slot, slot, nwLen + 4u, true, true);
  ++slot;
  *dp.reo.theirs = slot * dp.reo.words;
  dpPoll(dp, io, deliver);
  CHECK(gotAwdlTags.size() == 5u && gotAwdlTags.back() == 0xa5u);
  CHECK(dp.st.awdlRxFrames == 5u);

  // Verify cross-peer / cross-TID RAW A-MSDU continuation buffers cannot splice onto peer 7 / TID 0's header.
  fillRxBuf(rx, slot, awdlSubPayloads[0].data(), uint32_t(awdlSubPayloads[0].size()), kRxDecapRaw, true, false, 0u, 7u, 0u);
  postReo(dp, slot, slot, uint32_t(awdlSubPayloads[0].size()), true, false);
  ++slot;
  fillRxBuf(rx, slot, awdlSubPayloads[1].data(), uint32_t(awdlSubPayloads[1].size()), kRxDecapRaw, false, false, 0u, 9u, 0u);
  postReo(dp, slot, slot, uint32_t(awdlSubPayloads[1].size()), false, false);
  ++slot;
  fillRxBuf(rx, slot, awdlSubPayloads[2].data(), uint32_t(awdlSubPayloads[2].size()), kRxDecapRaw, false, false, 0u, 7u, 3u);
  postReo(dp, slot, slot, uint32_t(awdlSubPayloads[2].size()), false, false);
  ++slot;
  fillRxBuf(rx, slot, awdlSubPayloads[3].data(), uint32_t(awdlSubPayloads[3].size()), kRxDecapRaw, false, true, 0u, 7u, 0u);
  postReo(dp, slot, slot, uint32_t(awdlSubPayloads[3].size()), false, true);
  ++slot;
  *dp.reo.theirs = slot * dp.reo.words;
  gotAwdlTags.clear();
  dpPoll(dp, io, deliver);
  CHECK(gotAwdlTags.size() == 2u && gotAwdlTags[0] == 0x90u && gotAwdlTags[1] == 0x93u);
  CHECK(!dp.awdlAmsdu.active);

  // Test WBM2SW3 (dp.rel3 RXDMA) & REO2SW0 (dp.reoExc) delivery of ADDBA Request (Category 3) while dropping FCS errors
  uint8_t addbaReq[kBaAddbaFrameBytes + 4u] = {};
  (void)AwdlBaManager::buildAddbaAction(addbaReq, kSelfMac, kPeerMac, kPianoAwdlBssid, kBaActReq,
                                        7u, 0u, 0u, 64u, 42u, 11u);
  addbaReq[kBaAddbaFrameBytes + 0u] = 0x11u;
  addbaReq[kBaAddbaFrameBytes + 1u] = 0x22u;
  addbaReq[kBaAddbaFrameBytes + 2u] = 0x33u;
  addbaReq[kBaAddbaFrameBytes + 3u] = 0x44u;
  const uint32_t relCookie = slot++;
  fillRxBuf(rx, relCookie, addbaReq, kBaAddbaFrameBytes + 4u, kRxDecapRaw, true, true);
  {
    uint8_t *e = dp.rel3.va + 0u;
    std::memset(e, 0, dp.rel3.words * 4u);
    const uint64_t bus = rx.refillBus[relCookie];
    put32(e, uint32_t(bus));
    put32(e + 4u, (uint32_t(bus >> 32u) & 0xffu) | (kDpRbmSw1 << 8u) | (relCookie << 12u));
    put32(e + 8u, kDpRelSrcRxdma);  // RXDMA error release (non-REO)
    *dp.rel3.theirs = 1u * dp.rel3.words;
  }
  const uint32_t excCookie = slot++;
  fillRxBuf(rx, excCookie, addbaReq, kBaAddbaFrameBytes, kRxDecapNativeWifi, true, true);
  const uint32_t fcsCookie = slot++;
  fillRxBuf(rx, fcsCookie, addbaReq, kBaAddbaFrameBytes, kRxDecapNativeWifi, true, true);
  put32(rx.refillVa[fcsCookie] + kRxDescInfo13, 1u << 31u);  // FCS error -> MUST be dropped
  {
    uint8_t *e0 = dp.reoExc.va + 0u;
    std::memset(e0, 0, dp.reoExc.words * 4u);
    const uint64_t bus0 = rx.refillBus[excCookie];
    put32(e0, uint32_t(bus0));
    put32(e0 + 4u, (uint32_t(bus0 >> 32u) & 0xffu) | (kDpRbmSw1 << 8u) | (excCookie << 12u));
    put32(e0 + 28u, 0u);  // single MSDU (not link desc)
    uint8_t *e1 = dp.reoExc.va + 1u * dp.reoExc.words * 4u;
    std::memset(e1, 0, dp.reoExc.words * 4u);
    const uint64_t bus1 = rx.refillBus[fcsCookie];
    put32(e1, uint32_t(bus1));
    put32(e1 + 4u, (uint32_t(bus1 >> 32u) & 0xffu) | (kDpRbmSw1 << 8u) | (fcsCookie << 12u));
    put32(e1 + 28u, 0u);
    *dp.reoExc.theirs = 2u * dp.reoExc.words;
  }
  uint32_t gotBaFromErrRings = 0u;
  dpPoll(dp, io, [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
    if (kind == kDpRxAwdlRaw && AwdlBaManager::isBaActionFrame(frame, length) && length == kBaAddbaFrameBytes) {
      ++gotBaFromErrRings;
    }
  });
  CHECK(gotBaFromErrRings == 2u);
  CHECK(dp.st.awdlErrRxFrames == 2u);

  // Test AWDL-specific TQM ack/nack separation in dpReapTx()
  {
    uint8_t *c0 = dp.txComp.va + 0u;
    std::memset(c0, 0, dp.txComp.words * 4u);
    put32(c0, uint32_t(dp.tx[0].bus));
    put32(c0 + 4u, (uint32_t(dp.tx[0].bus >> 32u) & 0xffu) | (kDpRbmSw0 << 8u) | (0u << 12u));
    put32(c0 + 8u, kDpRelSrcTqm | (0u << kDpTqmReasonShift));
    uint8_t *c1 = dp.txComp.va + 1u * dp.txComp.words * 4u;
    std::memset(c1, 0, dp.txComp.words * 4u);
    put32(c1, uint32_t(dp.tx[1].bus));
    put32(c1 + 4u, (uint32_t(dp.tx[1].bus >> 32u) & 0xffu) | (kDpRbmSw0 << 8u) | (1u << 12u));
    put32(c1 + 8u, kDpRelSrcTqm | (3u << kDpTqmReasonShift));
    *dp.txComp.theirs = 2u * dp.txComp.words;
    dpReapTx(dp, io);
    CHECK(dp.st.awdlTxAcked == 1u);
    CHECK(dp.st.awdlTxNotAcked == 1u);
    CHECK(dp.st.awdlTxLastReason == 3u);
  }

  // Test all 4 Bank 1 profiles + peer search index programming
  HttPeerMap pm = {};
  pm.hasSearch = true;
  pm.hwPeerId = 0x123u;
  pm.astHash = 0x9u;
  dpAwdlTxSetupPeer(dp, io, 3u, 0u, &pm, kDpBankAwdlNativeIdx);
  CHECK(chip.regs[kDpTclBankConfig + 4u] == kDpBankAwdlNativeIdx);
  CHECK(dp.awdlSearchIndex == 0x123u && dp.awdlCacheSet == 0x9u);
  dpAwdlTxSetup(dp, io, 3u, 0u, 0u, 0u, kDpBankAwdlRawAddrX);
  CHECK(chip.regs[kDpTclBankConfig + 4u] == kDpBankAwdlRawAddrX);
  dpAwdlTxSetupPeer(dp, io, 3u, 0u, &pm, kDpBankAwdlRawIdx);
  CHECK(chip.regs[kDpTclBankConfig + 4u] == kDpBankAwdlRawIdx);

  // Stop AWDL HWDP cleanly
  dpAwdlTxStop(dp);
  CHECK(!dp.awdlTxReady && !dp.awdlRxEnabled && !dp.awdlAmsdu.active);

  std::free(window);
}

static std::vector<uint8_t> makeIpv6TcpEth(const uint8_t da[6], const uint8_t sa[6], uint16_t sport, uint16_t dport,
                                           uint32_t seq, uint32_t ack, uint8_t flags, const std::vector<uint8_t> &opts,
                                           uint32_t payloadLen)
{
  const uint32_t tcpHlen = 20u + uint32_t(opts.size());
  const uint32_t ip6Plen = tcpHlen + payloadLen;
  std::vector<uint8_t> f(14u + 40u + ip6Plen, 0u);
  std::memcpy(f.data(), da, 6u);
  std::memcpy(f.data() + 6u, sa, 6u);
  f[12] = 0x86u;
  f[13] = 0xddu;
  uint8_t *ip6 = f.data() + 14u;
  ip6[0] = 0x60u;
  ip6[4] = uint8_t(ip6Plen >> 8u);
  ip6[5] = uint8_t(ip6Plen & 0xffu);
  ip6[6] = 6u;
  ip6[8] = 0xfeu;
  ip6[9] = 0x80u;
  ip6[23] = 0x01u;
  ip6[24] = 0xfeu;
  ip6[25] = 0x80u;
  ip6[39] = 0x02u;
  uint8_t *tcp = ip6 + 40u;
  tcp[0] = uint8_t(sport >> 8u);
  tcp[1] = uint8_t(sport & 0xffu);
  tcp[2] = uint8_t(dport >> 8u);
  tcp[3] = uint8_t(dport & 0xffu);
  tcp[4] = uint8_t(seq >> 24u);
  tcp[5] = uint8_t(seq >> 16u);
  tcp[6] = uint8_t(seq >> 8u);
  tcp[7] = uint8_t(seq & 0xffu);
  tcp[8] = uint8_t(ack >> 24u);
  tcp[9] = uint8_t(ack >> 16u);
  tcp[10] = uint8_t(ack >> 8u);
  tcp[11] = uint8_t(ack & 0xffu);
  tcp[12] = uint8_t((tcpHlen / 4u) << 4u);
  tcp[13] = flags;
  if (!opts.empty()) std::memcpy(tcp + 20u, opts.data(), opts.size());
  return f;
}

static void testPureTcpAckCoalescing()
{
  auto *rt = new AwdlHwRuntime{};
  std::memcpy(rt->selfMac, kSelfMac, 6u);
  rt->hwdp.state = HwdpState::kActive;

  // NOP, NOP, TS(kind=8, len=10) = 12 bytes
  const std::vector<uint8_t> tsOpts = {1u, 1u, 8u, 10u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u};
  // SACK option (kind=5, len=10) + NOP, NOP = 12 bytes -> MUST NOT coalesce
  const std::vector<uint8_t> sackOpts = {1u, 1u, 5u, 10u, 0u, 0u, 0u, 10u, 0u, 0u, 0u, 20u};

  auto ack1 = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 1413u, 0x10u, tsOpts, 0u);
  auto ack2 = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 2825u, 0x10u, tsOpts, 0u);
  auto ack3 = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 12709u, 0x10u, tsOpts, 0u);
  auto dupAck = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 12709u, 0x10u, tsOpts, 0u);
  auto sackAck = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 14121u, 0x10u, sackOpts, 0u);
  auto finAck = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 15533u, 0x11u, tsOpts, 0u);
  auto dataPkt = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 16945u, 0x10u, tsOpts, 100u);

  CHECK(rt->enqueueTxEth(ack1.data(), uint32_t(ack1.size()), 1000u));
  CHECK(rt->txCount == 1u && rt->txAckCoalesced == 0u);
  CHECK(rt->txRing[rt->txHead].isPureAck == 1u && rt->txRing[rt->txHead].ackCoalesced == 0u &&
        rt->txRing[rt->txHead].queuedMs == 1000u);
  // Strictly advancing pure cumulative ACKs coalesce in-place while preserving initial queuedMs
  CHECK(rt->enqueueTxEth(ack2.data(), uint32_t(ack2.size()), 1001u));
  CHECK(rt->enqueueTxEth(ack3.data(), uint32_t(ack3.size()), 1001u));
  CHECK(rt->txCount == 1u && rt->txAckCoalesced == 2u);
  CHECK(rt->txRing[rt->txHead].isPureAck == 1u && rt->txRing[rt->txHead].ackCoalesced == 2u &&
        rt->txRing[rt->txHead].queuedMs == 1000u);
  AwdlPureTcpAckKey k;
  CHECK(extractPureTcpAck(rt->txRing[rt->txHead].frame, rt->txRing[rt->txHead].len, k) && k.ack == 12709u);

  // DupACK (same ack==12709), SACK, FIN-ACK, and payload packets MUST NOT coalesce and MUST clear prior isPureAck (FIFO)
  CHECK(rt->enqueueTxEth(dupAck.data(), uint32_t(dupAck.size()), 1001u));
  CHECK(rt->txCount == 2u && rt->txAckCoalesced == 2u);
  CHECK(rt->txRing[rt->txHead].isPureAck == 0u);
  CHECK(rt->enqueueTxEth(sackAck.data(), uint32_t(sackAck.size()), 1001u));
  CHECK(rt->txCount == 3u && rt->txAckCoalesced == 2u);
  CHECK(rt->enqueueTxEth(finAck.data(), uint32_t(finAck.size()), 1001u));
  CHECK(rt->txCount == 4u && rt->txAckCoalesced == 2u);
  CHECK(rt->enqueueTxEth(dataPkt.data(), uint32_t(dataPkt.size()), 1001u));
  CHECK(rt->txCount == 5u && rt->txAckCoalesced == 2u);

  // Subsequent advancing ACKs after a data packet continue to coalesce cleanly
  auto ack4 = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 19999u, 0x10u, tsOpts, 0u);
  CHECK(rt->enqueueTxEth(ack4.data(), uint32_t(ack4.size()), 1002u));
  CHECK(rt->txCount == 6u && rt->txAckCoalesced == 2u);
  auto ack5 = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 21411u, 0x10u, tsOpts, 0u);
  auto ack6 = makeIpv6TcpEth(kPeerMac, kSelfMac, 19892u, 58068u, 1u, 22823u, 0x10u, tsOpts, 0u);
  CHECK(rt->enqueueTxEth(ack5.data(), uint32_t(ack5.size()), 1003u));
  CHECK(rt->enqueueTxEth(ack6.data(), uint32_t(ack6.size()), 1003u));
  CHECK(rt->txCount == 6u && rt->txAckCoalesced == 4u);

  // Lossless MAX_RETRY re-queue: sets 802.11 FC Retry bit (0x08), enforces backoff and kAwdlMaxSwRetries cap
  uint8_t dot11[64] = {};
  dot11[0] = 0x08u;
  dot11[1] = 0x00u;
  CHECK(rt->enqueueRetryFrame(dot11, 64u, 0u, 5000u));
  CHECK(rt->retryCount == 1u && rt->hwdpTxRequeued == 1u && rt->hwdpRetryBackoffUntilMs == 5010u);
  CHECK(rt->retryRing[rt->retryHead].retries == 1u && (rt->retryRing[rt->retryHead].frame[1] & 0x08u) != 0u);
  CHECK(!rt->enqueueRetryFrame(dot11, 64u, kAwdlMaxSwRetries, 5000u));
  CHECK(rt->hwdpTxRetryDrop == 1u);
  rt->clearRetryRing();
  CHECK(rt->retryCount == 0u && rt->hwdpRetryBackoffUntilMs == 0u);

  delete rt;
}

int main()
{
  testQosEncapDecapAndRouting();
  testTclBank1AndCrossPollAmsdu();
  testPureTcpAckCoalescing();
  if (gFailures) {
    std::printf("awdl_hwdp_datapath_host: %d FAILURES (%d checks)\n", gFailures, gChecks);
    return 1;
  }
  std::printf("awdl_hwdp_datapath_host: ALL PASS (%d checks, 0 failures)\n", gChecks);
  return 0;
}
