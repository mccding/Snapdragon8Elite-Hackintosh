// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for native AWDL (WifiAwdlIoucRing.h, WifiAwdlCore.h, WifiAwdlEngine.h, WifiApple80211.h):
//   Suite 1: WifiAwdlIoucRing write/read, wrap padding, max payload, over-cap rejection, seq wrap
//   Suite 2: WifiAwdlCore IOCTLs, NAN reject, country defaults, D2D/AWDL TLVs, AirPlay suppression, nodes, sleep/wake
//   Suite 3: WifiAwdlEngine Eth<->802.11 LLC/SNAP, MonitorVdev + HTT 0x0c, SW2WBM rel 0x44, ReinjectDedup, P2pRoc, Election
//   Suite 4: Clean-Room BA Session & Deadline (REO-before-Resp 0/37, 400ms expiry, dedup, backoff, deadline, DELBA)
//   Suite 5: Clean-Room ICMPv6 Wake Protection & Coex (128/129 vs 130..143, 8s coex hold, 4.5s/250ms blind breath)
//   Suite 6: WifiApple80211 en0 Gating (default awdlEnabled=false vs enabled bit 32/72, SET 94 role 6/95/450)
#include "WifiApple80211.h"
#include "WifiAwdlCore.h"
#include "WifiAwdlEngine.h"
#include "WifiAwdlIoucRing.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

using namespace pianowifi;
using namespace pianowifi::awdl;

static int gChecks = 0;
static int gFailures = 0;

#define CHECK(expr)                                                               \
  do {                                                                            \
    ++gChecks;                                                                    \
    if (!(expr)) {                                                                \
      ++gFailures;                                                                \
      std::printf("awdl_host FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
    }                                                                             \
  } while (0)

namespace {

const uint8_t kPrimaryMac[6] = {0x8eu, 0xc7u, 0xdfu, 0xb9u, 0x38u, 0x51u};
const uint8_t kPeerMacA[6] = {0x02u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u};
const uint8_t kPeerMacB[6] = {0x02u, 0x99u, 0x88u, 0x77u, 0x66u, 0x55u};

// Helper to build a valid Apple AWDL PSF Action frame (802.11 + Category 127 + OUI + AWDL).
uint32_t makeAppleAwdlAction(uint8_t *buf, uint32_t cap, const uint8_t *sa, uint8_t subtype)
{
  const uint32_t n = buildAwdlPsfFrame(buf, cap, sa, 7u, 6u, 10u, 1u, 1000u);
  if (n > 30u) buf[30] = subtype;
  return n;
}

void buildIpv6Eth(uint8_t *eth, const uint8_t dst[6], const uint8_t src[6], uint8_t nextHdr,
                  uint16_t payloadLen, uint8_t icmpType, uint16_t srcPort, uint16_t dstPort, uint8_t tcpFlags)
{
  std::memset(eth, 0, 14u + 40u + 24u);
  std::memcpy(eth, dst, 6u);
  std::memcpy(eth + 6u, src, 6u);
  eth[12] = 0x86u;
  eth[13] = 0xddu;
  eth[14] = 0x60u;
  eth[14 + 4] = uint8_t(payloadLen >> 8u);
  eth[14 + 5] = uint8_t(payloadLen & 0xffu);
  eth[14 + 6] = nextHdr;
  eth[14 + 7] = 64u;
  if (nextHdr == 58u) {
    eth[14 + 40] = icmpType;
  } else if (nextHdr == 6u) {
    eth[14 + 40] = uint8_t(srcPort >> 8u);
    eth[14 + 41] = uint8_t(srcPort & 0xffu);
    eth[14 + 42] = uint8_t(dstPort >> 8u);
    eth[14 + 43] = uint8_t(dstPort & 0xffu);
    eth[14 + 40 + 13] = tcpFlags;
  }
}

void writeU32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, 4u); }
void writeU16(uint8_t *p, uint16_t v) { std::memcpy(p, &v, 2u); }
uint32_t readU32(const uint8_t *p)
{
  uint32_t v = 0u;
  std::memcpy(&v, p, 4u);
  return v;
}

// ========================================================================= Suite 1
void testIoucRing()
{
  static_assert(sizeof(piano_awdl_iouc_ring_state) == 8u);
  static_assert(sizeof(piano_awdl_iouc_event_meta) == 0x30u);
  static_assert(PIANO_AWDL_IOUC_RING_BYTES == 65536u);
  static_assert(PIANO_AWDL_IOUC_STATE_BYTES == 16384u);

  std::vector<uint8_t> ring(PIANO_AWDL_IOUC_RING_BYTES, 0u);
  piano_awdl_iouc_ring_state st = {};
  uint16_t seq = 0u;

  uint8_t payload[64];
  for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = uint8_t(i ^ 0x5au);

  CHECK(piano_awdl_iouc_ring_write(ring.data(), uint32_t(ring.size()), &st, &seq, 48u, "awdl0",
                                    payload, sizeof(payload), 1234ULL, 5678ULL) == 1);
  CHECK(seq == 1u);
  CHECK(st.write_offset > 0u && st.read_offset == 0u);

  piano_awdl_iouc_event_meta meta = {};
  std::memcpy(&meta, ring.data(), sizeof(meta));
  CHECK(meta.state == PIANO_AWDL_IOUC_STATE_VALID);
  CHECK(meta.event_code == 48u);
  CHECK(meta.sequence == 1u);
  CHECK(meta.payload_length == sizeof(payload));
  CHECK(std::strcmp(meta.ifname, "awdl0") == 0);
  CHECK(meta.timestamp_sec == 1234ULL && meta.timestamp_usec == 5678ULL);
  CHECK(std::memcmp(ring.data() + sizeof(meta), payload, sizeof(payload)) == 0);

  // Over-cap rejection (> 4080 bytes)
  std::vector<uint8_t> big(PIANO_AWDL_IOUC_MAX_PAYLOAD + 1u, 0x11u);
  CHECK(piano_awdl_iouc_ring_write(ring.data(), uint32_t(ring.size()), &st, &seq, 1u, "awdl0",
                                    big.data(), big.size(), 1ULL, 2ULL) == 0);

  // Full ring rejection when consumer has not moved read_offset
  std::vector<uint8_t> med(2000u, 0x33u);
  int pushed = 0;
  for (int i = 0; i < 64; ++i) {
    if (piano_awdl_iouc_ring_write(ring.data(), uint32_t(ring.size()), &st, &seq, 46u, "awdl0",
                                   med.data(), med.size(), 2ULL, 3ULL)) {
      ++pushed;
    } else {
      break;
    }
  }
  CHECK(pushed > 10 && pushed < 40);
  CHECK(piano_awdl_iouc_ring_write(ring.data(), uint32_t(ring.size()), &st, &seq, 46u, "awdl0",
                                    med.data(), med.size(), 2ULL, 3ULL) == 0);

  // Advance read/write near end and verify wrap-around inserts 'P' padding cleanly
  st.read_offset = 4096u;
  st.write_offset = PIANO_AWDL_IOUC_RING_BYTES - 128u;
  CHECK(piano_awdl_iouc_ring_write(ring.data(), uint32_t(ring.size()), &st, &seq, 55u, "awdl0",
                                    med.data(), 256u, 9ULL, 10ULL) == 1);
  CHECK(readU32(ring.data() + (PIANO_AWDL_IOUC_RING_BYTES - 128u)) == PIANO_AWDL_IOUC_STATE_PAD);
  std::memcpy(&meta, ring.data(), sizeof(meta));
  CHECK(meta.state == PIANO_AWDL_IOUC_STATE_VALID && meta.event_code == 55u && meta.payload_length == 256u);

  // C++ wrapper & corrupted read_offset resilience
  IoucRingState cppSt = {};
  uint16_t cppSeq = 0u;
  CHECK(ioucRingWrite(ring.data(), uint32_t(ring.size()), &cppSt, &cppSeq, 1u, "awdl0", payload, 16u, 5ULL, 6ULL));
  cppSt.read_offset = PIANO_AWDL_IOUC_RING_BYTES + 8u;
  CHECK(!ioucRingWrite(ring.data(), uint32_t(ring.size()), &cppSt, &cppSeq, 1u, "awdl0", payload, 16u, 5ULL, 6ULL));
}

// ========================================================================= Suite 2
struct CoreHarness {
  std::unique_ptr<piano_awdl_ioctl_state> st{new piano_awdl_ioctl_state{}};
  std::unique_ptr<piano_awdl_nodes> nodes{new piano_awdl_nodes{}};
  piano_awdl_status hwStatus = {};
  piano_awdl_core_ops ops = {};
  piano_awdl_errnos err = {EINVAL, EOPNOTSUPP};
  int configures = 0;
  int lastEnable = -1;
  uint32_t lastMode = 0;
  int chanseqCalls = 0;
  int quiesceCalls = 0;
  int linkState = -1;
  int wakeCalls = 0;
  int txActions = 0;
  std::vector<uint8_t> lastSvcTlvs;
  std::vector<uint32_t> events;
  char cc[3] = {'C', 'N', '\0'};

  CoreHarness()
  {
    piano_awdl_state_init(st.get(), kPrimaryMac);
    piano_awdl_nodes_init(nodes.get());
    ops.ctx = this;
    ops.configure = [](void *c, int en, uint32_t mode, const uint8_t *) -> int {
      auto *h = static_cast<CoreHarness *>(c);
      ++h->configures;
      h->lastEnable = en;
      h->lastMode = mode;
      h->hwStatus.enabled = en ? 1u : 0u;
      return 0;
    };
    ops.set_chanseq = [](void *c, const uint16_t *, size_t) -> int {
      ++static_cast<CoreHarness *>(c)->chanseqCalls;
      return 0;
    };
    ops.status_get = [](void *c, piano_awdl_status *out) {
      *out = static_cast<CoreHarness *>(c)->hwStatus;
    };
    ops.country_get = [](void *c, char outCc[3]) {
      std::memcpy(outCc, static_cast<CoreHarness *>(c)->cc, 3u);
    };
    ops.sleep_quiesce = [](void *c) { ++static_cast<CoreHarness *>(c)->quiesceCalls; };
    ops.post_event = [](void *c, uint32_t code, const void *, size_t) {
      static_cast<CoreHarness *>(c)->events.push_back(code);
    };
    ops.set_link = [](void *c, int up) { static_cast<CoreHarness *>(c)->linkState = up; };
    ops.wake_worker = [](void *c) { ++static_cast<CoreHarness *>(c)->wakeCalls; };
    ops.tx_action = [](void *c, const uint8_t *, uint32_t, const uint8_t *, size_t) -> int {
      ++static_cast<CoreHarness *>(c)->txActions;
      return 0;
    };
    ops.set_service_tlvs = [](void *c, const uint8_t *tlvs, size_t len) -> int {
      auto *h = static_cast<CoreHarness *>(c);
      h->lastSvcTlvs.assign(tlvs, tlvs + len);
      return 0;
    };
    ops.presence_done = [](void *c, const uint8_t mac[6]) {
      piano_awdl_nodes_ppp_done(static_cast<CoreHarness *>(c)->nodes.get(), mac);
    };
  }
};

void testCoreIoctlsAndServices()
{
  CoreHarness h;
  uint8_t derived[6] = {};
  piano_awdl_derive_mac(kPrimaryMac, derived);
  CHECK(std::memcmp(derived, h.st->mac, 6u) == 0);
  CHECK(std::memcmp(derived, kPrimaryMac, 6u) != 0);
  CHECK((derived[0] & 0x03u) == 0x02u);

  // Country defaults
  uint32_t mc = 0, sc = 0;
  uint8_t seq[16] = {};
  piano_awdl_country_defaults("CN", &mc, &sc, seq, nullptr);
  CHECK(mc == 149u && sc == 6u && seq[0] == 149u && seq[8] == 6u);
  piano_awdl_country_defaults("DE", &mc, &sc, seq, nullptr);
  CHECK(mc == 44u && sc == 6u && seq[0] == 44u);
  piano_awdl_country_defaults("US", &mc, &sc, seq, nullptr);
  CHECK(mc == 44u && sc == 149u && seq[2] == 149u);

  uint8_t buf[2048] = {};
  int32_t val = 0;
  uint32_t len = sizeof(buf);

  // HARDWARE_VERSION, DRIVER_VERSION, CAPS, VIRTUAL_IF_ROLE
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 0, PIANO_A80211_HARDWARE_VERSION, &val, &len, buf, sizeof(buf)) == 0);
  CHECK(std::strcmp(reinterpret_cast<const char *>(buf), "WCN7860") == 0);

  len = sizeof(buf);
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 0, PIANO_A80211_DRIVER_VERSION, &val, &len, buf, sizeof(buf)) == 0);
  CHECK(std::strcmp(reinterpret_cast<const char *>(buf), "PianoWifi-AWDL 1") == 0);

  len = PIANO_AWDL_CAPS_BYTES;
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 0, PIANO_A80211_CARD_CAPS, &val, &len, buf, sizeof(buf)) == 0);
  CHECK(len == PIANO_AWDL_CAPS_BYTES);
  CHECK((buf[4] & 0x01u) != 0u);  // bit 32: AWDL
  CHECK((buf[9] & 0x01u) == 0u);  // bit 72: NAN off

  len = 0u;
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 0, PIANO_A80211_VIRTUAL_IF_ROLE, &val, &len, nullptr, 0u) == 0);
  CHECK(val == 6);

  // NAN & LLW rejection
  len = 0u;
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 0, 275, &val, &len, nullptr, 0u) == EOPNOTSUPP);
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 1, PIANO_A80211_LLW_IF_CREATE, &val, &len, nullptr, 0u) == EOPNOTSUPP);
  CHECK(h.st->nan_rejects == 1u);

  // Infra AirPlay suppression vs Explicit AirDrop activation
  std::memset(buf, 0, sizeof(buf));
  writeU32(buf, 1u);
  writeU32(buf + 4u, 1u);  // OP_ADD
  writeU32(buf + PIANO_AWDL_PEER_TRAFFIC_UID_LEN_OFF, 16u);
  std::memcpy(buf + PIANO_AWDL_PEER_TRAFFIC_UID_OFF, "AirPlayXPCHelper", 16u);
  writeU32(buf + PIANO_AWDL_PEER_TRAFFIC_ACTIVE_OFF, 1u);
  len = PIANO_AWDL_PEER_TRAFFIC_BYTES;
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 1, PIANO_A80211_AWDL_PEER_TRAFFIC, &val, &len, buf, sizeof(buf)) == 0);
  CHECK(h.st->infra_airplay_active == 1u && h.st->sync_enabled == 0u);

  // Now add explicit AirDrop service params + PEER_SVC_REQ -> should override suppression and emit 0x02 TLV
  std::memset(buf, 0, sizeof(buf));
  writeU32(buf, 1u);
  writeU32(buf + 4u, 2u);   // count/values
  writeU32(buf + 8u, 1u);   // service_params bitmap
  writeU32(buf + 12u, 1u);  // bit 0 value (non-zero = active service param)
  len = 64u;
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 1, PIANO_A80211_AWDL_SERVICE_PARAMS, &val, &len, buf, sizeof(buf)) == 0);

  static const uint8_t kD2dAirDropPtr[] = {
      0x02u, 35u, 0x00u,  // tag=2 (ServiceResponse), record_len=35
      13u, 0x00u,         // kl=13 (11B name + rr + class)
      8u, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0u, 0x0cu,
      PIANO_AWDL_RR_PTR, 0x01u,
      16u, 0x00u,         // vl=16
      0x00u, 0x00u,       // frag=0
      4u, 'h', 'o', 's', 't', 8u, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0u, 0x0cu,
  };
  std::memset(buf, 0, sizeof(buf));
  writeU32(buf, 1u);
  // local MAC stays all-zeros at buf + 4..9, is_delete = 0 at buf + 10
  writeU16(buf + 16u, uint16_t(sizeof(kD2dAirDropPtr)));
  std::memcpy(buf + 20u, kD2dAirDropPtr, sizeof(kD2dAirDropPtr));
  len = 20u + uint32_t(sizeof(kD2dAirDropPtr));
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 1, PIANO_A80211_AWDL_PEER_SVC_REQ, &val, &len, buf, sizeof(buf)) == 0);
  CHECK(h.st->active_service_count == 1u);
  const size_t tlv2Off = (h.lastSvcTlvs.size() >= 3u) ? (3u + size_t(h.lastSvcTlvs[1])) : 0u;
  CHECK(h.lastSvcTlvs.size() >= 15u && h.lastSvcTlvs[0] == 0x06u);
  CHECK(tlv2Off < h.lastSvcTlvs.size() && h.lastSvcTlvs[tlv2Off] == 0x02u);
  CHECK(h.st->sync_enabled == 1u && h.lastEnable == 1 && h.linkState == 1);

  // Peer presence -> nodes_update -> nodes_take_events
  std::memset(buf, 0, sizeof(buf));
  writeU32(buf, 1u);
  std::memcpy(buf + 4u, kPeerMacA, 6u);
  len = PIANO_AWDL_PPP_DONE_BYTES;
  CHECK(piano_awdl_handle_ioctl(h.st.get(), &h.ops, &h.err, 1, PIANO_A80211_AWDL_PEER_PRESENCE, &val, &len, buf, sizeof(buf)) == 0);
  piano_awdl_node_event evs[8] = {};
  uint32_t ne = piano_awdl_nodes_take_events(h.nodes.get(), evs, 8u);
  CHECK(ne == 1u && evs[0].kind == PIANO_AWDL_NODE_PRESENT && std::memcmp(evs[0].mac, kPeerMacA, 6u) == 0);

  // Action frame RX event builder
  uint8_t rawAct[160] = {};
  const uint32_t actLen = makeAppleAwdlAction(rawAct, sizeof(rawAct), kPeerMacA, awdlp2a::kAwdlSubtypePsf);
  CHECK(actLen == kPsfFrameBytes);
  piano_awdl_action_meta meta = {};
  std::memcpy(meta.src_mac, kPeerMacA, 6u);
  std::memcpy(meta.bssid, kPianoAwdlBssid, 6u);
  meta.freq_mhz = 2437u;
  meta.rssi_dbm = -42;
  meta.rx_ts_us = 100000ULL;
  size_t evLen = 0u;
  CHECK(piano_awdl_build_af_rx_event(&meta, rawAct + 24u, actLen - 24u, buf, sizeof(buf), &evLen) == 1);
  CHECK(evLen == PIANO_AWDL_ACT_FRM_HDR_BYTES + actLen - 24u);

  // Sleep quiesce & wake restore
  piano_awdl_handle_sleep(h.st.get(), &h.ops);
  CHECK(h.st->sleeping == 1u && h.st->sync_enabled == 0u && h.quiesceCalls == 1 && h.linkState == 0);
  piano_awdl_handle_wake(h.st.get(), &h.ops);
  CHECK(h.st->sleeping == 0u && h.st->power_on == 1u);
}

// ========================================================================= Suite 3
void testEngineProtocolAndMachines()
{
  // Eth <-> 802.11 LLC/SNAP roundtrip (MTU 1484 TX / 1500 RX)
  uint8_t ethIn[1484] = {};
  buildIpv6Eth(ethIn, kPeerMacA, kPrimaryMac, 17u, 1430u, 0u, 5353u, 5353u, 0u);
  uint8_t dot11[kAwdlFrameMax] = {};
  const uint32_t dlen = encapEthToDot11Data(ethIn, sizeof(ethIn), kPrimaryMac, 0x321u, dot11, sizeof(dot11), true);
  CHECK(dlen == 26u + kAwdlLlcSnapBytes + kAwdlDataHdrBytes + 2u + (sizeof(ethIn) - 14u));
  CHECK(isAwdlDataFrame(dot11, dlen));
  CHECK(dot11[26 + 8] == 0x03u && dot11[26 + 9] == 0x04u);

  uint8_t ethOut[kAwdlEthMax] = {};
  const uint32_t elen = decapDot11DataToEth(dot11, dlen, ethOut, sizeof(ethOut));
  CHECK(elen == sizeof(ethIn));
  CHECK(std::memcmp(ethOut, ethIn, sizeof(ethIn)) == 0);

  // Wrong BSSID must fail decap
  dot11[16] ^= 0xffu;
  CHECK(decapDot11DataToEth(dot11, dlen, ethOut, sizeof(ethOut)) == 0u);

  // Monitor VDEV state machine & fallback to 5745 MHz
  MonitorVdevEngine mon;
  CHECK(mon.configure(kPrimaryMac));
  uint64_t t = 1000u;
  auto a = mon.step(true, false, 5220u, t);
  CHECK(a.kind == MonitorVdevEngine::Action::Kind::kSendVdevCreate);
  mon.onCommandSent(a, t);
  CHECK(mon.step(true, false, 5220u, t + 10u).kind == MonitorVdevEngine::Action::Kind::kNone);
  t += kMonSettleMs;
  a = mon.step(true, false, 5220u, t);
  CHECK(a.kind == MonitorVdevEngine::Action::Kind::kSendVdevStart && a.freqMhz == 5220u);
  mon.onCommandSent(a, t);
  // Simulate firmware failing 5220 -> should fall back to 5745
  CHECK(mon.onVdevStartResp(kMonVdevId, 1u, t + 5u));
  CHECK(mon.fallbacks == 1u && mon.activeFreqMhz == kMonFallbackFreqMhz);
  CHECK(mon.onVdevStartResp(kMonVdevId, kWmiVdevStartOk, t + 10u));
  a = mon.step(true, false, 5220u, t + 15u);
  CHECK(a.kind == MonitorVdevEngine::Action::Kind::kSendVdevUp);
  mon.onCommandSent(a, t + 15u);
  for (int i = 0; i < 4; ++i) {
    a = mon.step(true, false, 5220u, t + 20u + uint64_t(i));
    CHECK(a.kind == MonitorVdevEngine::Action::Kind::kSendHttCfg && a.enableAwdl);
    mon.onCommandSent(a, t + 20u + uint64_t(i));
  }
  CHECK(mon.state == MonState::kActive && mon.ownsErrDst());

  // HTT 0x0c filter bit verification (MO-only default: NEVER set sticky FP_MGMT_ACTION BIT 9)
  uint8_t selHost[kHttRxSelectionWords * 4u] = {};
  uint8_t selMon[kHttRxSelectionWords * 4u] = {};
  CHECK(buildAwdlRxSelectionHostBuf(selHost, sizeof(selHost), 0u, true) == sizeof(selHost));
  CHECK(buildAwdlRxSelectionMonStatus(selMon, sizeof(selMon), 0u, true) == sizeof(selMon));
  CHECK(readU32(selHost + 4u * 3u) == kHttRxSelFlags1ActionMoOnly);
  CHECK((readU32(selHost + 4u * 3u) & (1u << 9u)) == 0u);
  CHECK((readU32(selHost + 4u * 5u) & kHttRxSelFlags3MoData) == kHttRxSelFlags3MoData);
  CHECK(readU32(selMon + 4u * 3u) == kHttRxSelFlags1ActionMoOnly);
  CHECK((readU32(selMon + 4u * 3u) & (1u << 9u)) == 0u);
  CHECK(readU32(selMon + 4u * 5u) == kHttRxSelFlags3MoData);

  // SW2WBM + ReinjectDedup + synthetic drainMonitorErrDst
  std::vector<uint8_t> arenaMem(32u * 1024u * 1024u, 0u);
  Arena arena;
  arena.va = arenaMem.data();
  arena.bus = 0x80000000ULL;
  arena.bytes = uint32_t(arenaMem.size());
  Dp dp;
  HttRx htt;
  ChipIo cio = {};
  // Use simple dummy IO avoiding capture in ChipIo function pointers
  struct RegCap { uint32_t reg; uint32_t val; bool sawR0; uint32_t writes; } regCap = {};
  cio.ctx = &regCap;
  cio.read = [](void *, uint32_t) -> uint32_t { return 0u; };
  cio.write = [](void *c, uint32_t reg, uint32_t val) {
    auto *rc = static_cast<RegCap *>(c);
    rc->reg = reg;
    rc->val = val;
    if (reg == kSw2WbmR0) rc->sawR0 = true;
    ++rc->writes;
  };
  std::unique_ptr<AwdlHwRuntime> rt(new AwdlHwRuntime{});
  rt->resetAll(kPrimaryMac);
  CHECK(httPlan(htt, arena, true));
  CHECK(dpPlan(dp, arena, &htt));
  CHECK(sw2wbmPlan(rt->sw2wbm, arena));
  dp.programmed = true;
  sw2wbmProgram(dp, cio, rt->sw2wbm);
  CHECK(regCap.sawR0 && regCap.writes > 0u);

  // Populate 1 HTT_ERR_DST entry pointing to 1 link descriptor pointing to 1 raw 802.11 AWDL data MSDU
  htt.ring[kHttErrDst].announced = 1u;
  const uint32_t linkIdx = 1u;
  const uint64_t linkBus = dp.linkBus + uint64_t(linkIdx) * kDpLinkDescBytes;
  uint8_t *linkVa = dp.linkVa + uint64_t(linkIdx) * kDpLinkDescBytes;
  const uint32_t bufCookie = 3u;
  const uint64_t bufBus = htt.refillBus[bufCookie];
  uint8_t *bufVa = htt.refillVa[bufCookie];
  std::memset(bufVa, 0, kRxBufferBytes);
  // Raw/NativeWifi decap = 1 (kRxDecapNativeWifi) + MSDU_DONE
  dpdetail::put32(bufVa + kRxDescInfo11, (kRxDecapNativeWifi & kRxDescDecapMask) << kRxDescDecapShift);
  dpdetail::put32(bufVa + kRxDescInfo10, dlen);
  dpdetail::put32(bufVa + kRxDescInfo14, kRxDescMsduDone);
  // Restore valid AWDL BSSID in dot11 frame before copying to RX buffer
  dot11[16] ^= 0xffu;
  std::memcpy(bufVa + kRxDescBytes, dot11, dlen);
  // MSDU info inside link desc
  uint8_t *msdu = linkVa + kDpLinkMsduAt;
  dpdetail::put32(msdu + 0u, uint32_t(bufBus & 0xffffffffu));
  dpdetail::put32(msdu + 4u, uint32_t(bufBus >> 32u) | ((bufCookie & 0xfffffu) << 12u));
  dpdetail::put32(msdu + 8u, (dlen & kDpMsduLenMask) << kDpMsduLenShift);
  // Error ring entry 0
  uint8_t *ent = htt.ring[kHttErrDst].va;
  dpdetail::put32(ent + 0u, uint32_t(linkBus & 0xffffffffu));
  dpdetail::put32(ent + 4u, uint32_t(linkBus >> 32u) | ((linkIdx & 0xfffffu) << 12u));
  dpdetail::put32(ent + 24u, 0x00080001u);  // push_reason = 1 (not overflow/flush), seq = 1
  *htt.ring[kHttErrDst].head = htt.ring[kHttErrDst].entryWords;

  uint32_t rawSeen = 0u, ethReinj = 0u;
  const uint32_t drained = drainMonitorErrDst(
      dp, htt, cio, rt->sw2wbm, rt->mon, rt->dedup, t,
      [&](uint32_t, const uint8_t *, uint32_t) { ++ethReinj; },
      [&](const uint8_t *f, uint32_t l) {
        if (isAwdlDataFrame(f, l)) {
          uint8_t out[kAwdlEthMax];
          if (decapDot11DataToEth(f, l, out, sizeof(out)) == sizeof(ethIn)) ++rawSeen;
        }
      });
  CHECK(drained == 1u && rawSeen == 1u && ethReinj == 0u);
  CHECK(rt->mon.rawToAwdl == 1u && rt->mon.sw2wbmReturned == 1u);
  // Check SW2WBM rel_info0 == 0x44
  CHECK(dpdetail::get32(rt->sw2wbm.va + 8u) == kWbmRelInfo0SwIdleMsduLink);
  CHECK(regCap.reg == kSw2WbmR2);

  // ReinjectDedup 250ms window
  CHECK(!rt->dedup.isDuplicate(5u, 0u, 100u, 1000u));
  CHECK(rt->dedup.isDuplicate(5u, 0u, 100u, 1100u));
  CHECK(!rt->dedup.isDuplicate(5u, 0u, 100u, 1300u));

  // P2pRocEngine lifecycle, PSF TX, profile fallback, urgent sleep teardown, pruneAndElect
  uint8_t derived[6] = {};
  piano_awdl_derive_mac(kPrimaryMac, derived);
  P2pRocEngine roc;
  roc.setDirectMac(derived);
  P2pRocEngine::TickContext ctx;
  ctx.wantedMode = kModeActivePsf;
  ctx.hasTxBuf = true;
  ctx.txSocialMask = kAllSocialMask;
  ctx.nowMs = 2000u;
  auto ra = roc.step(ctx);
  CHECK(ra.kind == P2pRocEngine::Action::Kind::kSendVdevCreate);
  roc.onCommandSent(ra, 2000u);
  ctx.nowMs = 2000u + kVdevSettleMs;
  ra = roc.step(ctx);
  CHECK(ra.kind == P2pRocEngine::Action::Kind::kSendRocStart);
  roc.onCommandSent(ra, ctx.nowMs);
  WmiScanEvent sev = {};
  sev.type = kWmiScanEvForeignChannel;
  sev.scanId = ra.scanId;
  CHECK(roc.onScanEvent(sev, ctx.nowMs + 5u) && roc.state == RocState::kRocOnChannel);
  ctx.nowMs += 10u;
  ra = roc.step(ctx);
  CHECK(ra.kind == P2pRocEngine::Action::Kind::kSendPsfTx && (ra.descId & kTxDescMask) == kTxDescBase);
  roc.onCommandSent(ra, ctx.nowMs);
  MgmtTxComplete mtc = {};
  mtc.descId = ra.descId;
  mtc.status = kWmiMgmtTxStatusOk;
  CHECK(roc.onMgmtTxComplete(mtc) && roc.txAcked == 1u && !roc.txInFlight);

  // Urgent teardown
  ctx.preempt = PreemptReason::kSleepOrStop;
  ctx.nowMs += 10u;
  ra = roc.step(ctx);
  CHECK(ra.kind == P2pRocEngine::Action::Kind::kSendRocStop);
  roc.onCommandSent(ra, ctx.nowMs);
  WmiScanEvent stopEv = {};
  stopEv.type = kWmiScanEvCompleted;
  stopEv.scanId = ra.scanId;
  CHECK(roc.onScanEvent(stopEv, ctx.nowMs + 2u));
  ctx.nowMs += 3u;
  ra = roc.step(ctx);
  CHECK(ra.kind == P2pRocEngine::Action::Kind::kSendVdevDelete);
  roc.onCommandSent(ra, ctx.nowMs);
  CHECK(roc.onVdevDeleteResp(kAwdlVdevId) && !roc.isActive());

  // pruneAndElect clears stale peer + drops BA peer using copied MAC (not cleared buffer)
  rt->resetAll(kPrimaryMac);
  rt->touchPeer(kPeerMacA, -45, 5745u, 0xa2u, 100u, 1000u);
  rt->touchPeer(kPeerMacB, -55, 2437u, 0xa2u, 70u, 5000u);
  CHECK(rt->ba.ensurePeer(kPeerMacA, false, 1u) >= 0);
  rt->pruneAndElect(1000u + kAwdlPeerStaleMs + 10u);
  CHECK(rt->ba.findPeer(kPeerMacA) == -1);
  CHECK(std::memcmp(rt->masterMac, kPeerMacB, 6u) == 0 && rt->isMaster == 0u);
}

// ========================================================================= Suite 4
void testCleanRoomBaSessionAndDeadline()
{
  AwdlBaManager ba;
  uint8_t frame[kBaAddbaFrameBytes] = {};
  uint64_t coexHold = 0u;

  // Build ADDBA Request from peer A on AWDL BSSID
  AwdlBaManager::buildAddbaAction(frame, kPrimaryMac, kPeerMacA, kPianoAwdlBssid,
                                  kBaActReq, 9u, 0u, 0u, 64u, 77u, 1u);
  CHECK(ba.enqueueRxFrame(frame, sizeof(frame), 1000u, coexHold));
  CHECK(coexHold == 1000u + kCoexHoldMs || coexHold == 1000u + kBaReqHoldMs);

  // Non-AWDL BSSID must be rejected cleanly so en0 baEvent handles it
  uint8_t staFrame[kBaAddbaFrameBytes] = {};
  AwdlBaManager::buildAddbaAction(staFrame, kPrimaryMac, kPeerMacA, kPeerMacB, kBaActReq, 2u, 0u, 0u, 64u, 1u, 1u);
  CHECK(!ba.enqueueRxFrame(staFrame, sizeof(staFrame), 1000u, coexHold));

  // Case 1: REO setup fails -> decline with status 37
  uint16_t actionSeq = 1u;
  uint16_t lastRespStatus = 999u;
  uint32_t txCount = 0u;
  ba.drainRxEvents(
      1010u, true, actionSeq, kPrimaryMac,
      [&](const uint8_t *sa) { return ba.ensurePeer(sa, false, 1u); },
      [&](const uint8_t *, uint8_t, uint16_t, uint16_t) { return false; },
      [&](const uint8_t *resp, uint32_t rlen) {
        if (rlen == kBaAddbaFrameBytes) {
          lastRespStatus = getLe16(resp + 27u);
          ++txCount;
        }
        return true;
      });
  CHECK(txCount == 1u && lastRespStatus == kBaStatusDeclined);
  CHECK(ba.reqRx == 1u && ba.respTx == 1u);
  CHECK(!ba.isPeerBaReady(ba.findPeer(kPeerMacA), 1010u));

  // Case 2: REO setup succeeds -> ADDBA Resp status 0 (SUCCESS)
  CHECK(ba.enqueueRxFrame(frame, sizeof(frame), 1100u, coexHold));
  int reoOrderCheck = 0;
  ba.drainRxEvents(
      1110u, true, actionSeq, kPrimaryMac,
      [&](const uint8_t *sa) { return ba.ensurePeer(sa, false, 1u); },
      [&](const uint8_t *, uint8_t tid, uint16_t win, uint16_t ssn) {
        CHECK(tid == 0u && win == 64u && ssn == 77u);
        reoOrderCheck = 1;
        return true;
      },
      [&](const uint8_t *resp, uint32_t) {
        CHECK(reoOrderCheck == 1);
        lastRespStatus = getLe16(resp + 27u);
        ++txCount;
        return true;
      });
  CHECK(txCount == 2u && lastRespStatus == kBaStatusSuccess);
  CHECK(ba.isPeerBaReady(ba.findPeer(kPeerMacA), 1110u));

  // Case 3: Duplicate within 1000ms must NOT tear down REO again (still sends ADDBA Resp 0)
  CHECK(ba.enqueueRxFrame(frame, sizeof(frame), 1500u, coexHold));
  bool reoCalledOnDup = false;
  ba.drainRxEvents(
      1510u, true, actionSeq, kPrimaryMac,
      [&](const uint8_t *sa) { return ba.ensurePeer(sa, false, 1u); },
      [&](const uint8_t *, uint8_t, uint16_t, uint16_t) { reoCalledOnDup = true; return true; },
      [&](const uint8_t *, uint32_t) { ++txCount; return true; });
  CHECK(!reoCalledOnDup && txCount == 3u);

  // Case 4: Stale queue (> 400ms) skipped without sending
  CHECK(ba.enqueueRxFrame(frame, sizeof(frame), 2000u, coexHold));
  uint32_t beforeStale = txCount;
  ba.drainRxEvents(
      2000u + kBaRxExpiryMs + 50u, true, actionSeq, kPrimaryMac,
      [&](const uint8_t *sa) { return ba.ensurePeer(sa, false, 1u); },
      [&](const uint8_t *, uint8_t, uint16_t, uint16_t) { return true; },
      [&](const uint8_t *, uint32_t) { ++txCount; return true; });
  CHECK(txCount == beforeStale);

  // Case 5: Initiator ADDBA backoff + 400ms baTxFirstMs deadline + DELBA reset
  ba.reset();
  const int pIdx = ba.ensurePeer(kPeerMacB, false, 1u);
  CHECK(pIdx >= 0);
  uint32_t reqSent = 0u;
  uint8_t lastToken = 0u;
  auto txInit = [&](const uint8_t *req, uint32_t rlen) -> bool {
    CHECK(rlen == kBaAddbaFrameBytes && req[24] == kBaCategory && req[25] == kBaActReq);
    lastToken = req[26];
    ++reqSent;
    return true;
  };
  CHECK(ba.pollInitiatorAddba(kPeerMacB, 3000u, true, kPrimaryMac, actionSeq, txInit));
  CHECK(reqSent == 1u);
  CHECK(!ba.isPeerBaReady(pIdx, 3200u));
  // Too early for 300ms backoff
  CHECK(!ba.pollInitiatorAddba(kPeerMacB, 3250u, true, kPrimaryMac, actionSeq, txInit));
  // 300ms backoff elapsed -> attempt 2
  CHECK(ba.pollInitiatorAddba(kPeerMacB, 3300u, true, kPrimaryMac, actionSeq, txInit));
  CHECK(reqSent == 2u);
  // 400ms baTxFirstMs deadline expires at 3400ms -> peer unblocks even without ADDBA Resp!
  CHECK(ba.isPeerBaReady(pIdx, 3400u));

  // Matching ADDBA Resp marks baTxOk, DELBA clears it
  AwdlBaManager::buildAddbaAction(frame, kPrimaryMac, kPeerMacB, kPianoAwdlBssid,
                                  kBaActResp, lastToken, kBaStatusSuccess, 0u, 64u, 0u, 2u);
  CHECK(ba.enqueueRxFrame(frame, sizeof(frame), 3420u, coexHold));
  ba.drainRxEvents(
      3430u, true, actionSeq, kPrimaryMac,
      [&](const uint8_t *sa) { return ba.ensurePeer(sa, false, 1u); },
      [&](const uint8_t *, uint8_t, uint16_t, uint16_t) { return true; },
      [&](const uint8_t *, uint32_t) { return true; });
  CHECK(ba.peers[pIdx].baTxOk == 1u);

  uint8_t delba[kBaDelbaFrameBytes] = {};
  AwdlBaManager::buildDelbaAction(delba, kPrimaryMac, kPeerMacB, kPianoAwdlBssid, false, 0u, 37u, 3u);
  CHECK(ba.enqueueRxFrame(delba, sizeof(delba), 3500u, coexHold));
  ba.drainRxEvents(
      3510u, true, actionSeq, kPrimaryMac,
      [&](const uint8_t *sa) { return ba.ensurePeer(sa, false, 1u); },
      [&](const uint8_t *, uint8_t, uint16_t, uint16_t) { return true; },
      [&](const uint8_t *, uint32_t) { return true; });
  CHECK(ba.delbaRx == 1u && ba.peers[pIdx].baTxOk == 0u && ba.peers[pIdx].baTxFirstMs == 0u);
}

// ========================================================================= Suite 5
void testIcmpv6AndBlindBreath()
{
  std::unique_ptr<AwdlHwRuntime> rt(new AwdlHwRuntime{});
  rt->resetAll(kPrimaryMac);

  uint8_t eth[128] = {};
  // NDP Router Advertisement (134) / Neighbor Solicitation (135) / MLD (130..143) MUST NOT trigger wake/coex
  for (uint8_t t = 130u; t <= 143u; ++t) {
    buildIpv6Eth(eth, rt->selfMac, kPeerMacA, 58u, 24u, t, 0u, 0u, 0u);
    CHECK(!AwdlCoexPolicy::isActiveIpv6UnicastSession(eth, sizeof(eth), rt->selfMac, true));
    CHECK(rt->enqueueRxEth(eth, sizeof(eth), 1000u));
  }
  CHECK(rt->icmpv6Ignored == 14u && rt->coexHolds == 0u && rt->hwdpCoexHoldUntilMs == 0u);

  // ICMPv6 Echo Req (128) & Echo Rep (129) DO count as active session
  buildIpv6Eth(eth, rt->selfMac, kPeerMacA, 58u, 16u, 128u, 0u, 0u, 0u);
  CHECK(AwdlCoexPolicy::isActiveIpv6UnicastSession(eth, sizeof(eth), rt->selfMac, true));
  buildIpv6Eth(eth, rt->selfMac, kPeerMacA, 58u, 16u, 129u, 0u, 0u, 0u);
  CHECK(AwdlCoexPolicy::isActiveIpv6UnicastSession(eth, sizeof(eth), rt->selfMac, true));

  // Unicast TCP port 8770 (AirDrop) triggers 8s coex hold
  buildIpv6Eth(eth, rt->selfMac, kPeerMacA, 6u, 32u, 0u, 8770u, 51234u, 0x02u);
  CHECK(AwdlCoexPolicy::isXferTriggerEth(eth, sizeof(eth)));
  CHECK(rt->enqueueRxEth(eth, sizeof(eth), 2000u));
  CHECK(rt->coexHolds == 1u && rt->hwdpCoexHoldUntilMs == 2000u + kCoexHoldMs);

  // Blind-channel 4.5s stall -> 250ms breath pause
  rt->hwdpActive = true;
  rt->hwdpFreqMhz = 5220u;
  rt->lastMgmtRxMs = 1000u;
  rt->ba.ensurePeer(kPeerMacA, false, 1u);
  rt->ba.peers[0].baRxOk = 1u;
  CHECK(!rt->stepBlindChannelBreath(true, 5220u, 8u, 5000u));  // enters xferLock at 5000ms (until 7500ms)
  CHECK(rt->hwdpXferStartMs == 5000u && rt->xferLockUntilMs == 5000u + kXferLockMs);
  CHECK(!rt->stepBlindChannelBreath(true, 5220u, 2u, 7000u));  // renews xferLock at 7000ms (until 9500ms)
  CHECK(!rt->stepBlindChannelBreath(true, 5220u, 2u, 8000u));  // renews xferLock at 8000ms (until 10500ms)
  // At 9500ms (>= 4.5s in blind channel and >= 3.5s without management RX): must breath pause 250ms!
  CHECK(rt->stepBlindChannelBreath(true, 5220u, 0u, 9500u));
  CHECK(rt->xferLockUntilMs == 0u && rt->hwdpXferPauseUntilMs == 9500u + kBlindChanPauseMs);
  // During 250ms pause, xferLock stays unlocked; after 250ms expires, can re-enter
  CHECK(!rt->stepBlindChannelBreath(true, 5220u, 4u, 9600u));
  CHECK(rt->xferLockUntilMs == 0u);
  CHECK(!rt->stepBlindChannelBreath(true, 5220u, 4u, 9760u));
  CHECK(rt->xferLockUntilMs > 9760u);
}

// ========================================================================= Suite 6
void testApple80211En0Gating()
{
  using namespace pianowifi::a80211;
  State st;
  reset(st);
  CHECK(!st.awdlEnabled);
  Identity id = {"PianoWifi 1.0", "WCN7860", "PianoWifi"};
  std::vector<uint8_t> userMem(256u, 0u);
  std::vector<uint8_t> scratch(kScratchBytes, 0u);
  UserIo io = {};
  io.ctx = &userMem;
  io.copyIn = [](void *c, uint64_t from, void *to, uint32_t n) -> int {
    auto *v = static_cast<std::vector<uint8_t> *>(c);
    const size_t off = size_t(from - 0x100000ULL);
    if (off + n > v->size()) return 14;
    std::memcpy(to, v->data() + off, n);
    return 0;
  };
  io.copyOut = [](void *c, const void *from, uint64_t to, uint32_t n) -> int {
    auto *v = static_cast<std::vector<uint8_t> *>(c);
    const size_t off = size_t(to - 0x100000ULL);
    if (off + n > v->size()) return 14;
    std::memcpy(v->data() + off, from, n);
    return 0;
  };

  Req rq = {};
  std::strcpy(rq.name, "en0");
  // Default OFF: bit 32 clear; SET 94/95/450 unsupported
  rq.type = kCardCapabilities;
  rq.length = kCapBytes;
  rq.data = 0x100000ULL;
  Answer a = handle(st, id, false, rq, io, scratch.data());
  CHECK(a.error == 0 && (userMem[4] & 0x01u) == 0u);

  rq = Req{};
  std::strcpy(rq.name, "en0");
  rq.type = kVirtualIfCreate;
  rq.value = 6;
  CHECK(handle(st, id, true, rq, io, scratch.data()).error == kErrUnsupported);
  rq.type = kVirtualIfDelete;
  CHECK(handle(st, id, true, rq, io, scratch.data()).error == kErrUnsupported);
  rq.type = kGatewayAddr;
  CHECK(handle(st, id, true, rq, io, scratch.data()).error == kErrUnsupported);

  // Enabled: bit 32 set, bit 72 clear; SET 94 role 6 allowed, non-6 rejected; 95/450 accepted
  st.awdlEnabled = true;
  std::fill(userMem.begin(), userMem.end(), 0u);
  std::fill(scratch.begin(), scratch.end(), 0u);
  rq.type = kCardCapabilities;
  rq.length = kCapBytes;
  rq.data = 0x100000ULL;
  a = handle(st, id, false, rq, io, scratch.data());
  CHECK(a.error == 0 && (userMem[4] & 0x01u) == 0x01u && (userMem[9] & 0x01u) == 0u);

  // SET kVirtualIfCreate via buffer role=6 at offset +12
  std::fill(userMem.begin(), userMem.end(), 0u);
  writeU32(userMem.data() + 12u, 6u);
  rq = Req{};
  rq.type = kVirtualIfCreate;
  rq.length = 16u;
  rq.data = 0x100000ULL;
  CHECK(handle(st, id, true, rq, io, scratch.data()).error == 0);

  // Role != 6 rejected
  writeU32(userMem.data() + 12u, 2u);
  CHECK(handle(st, id, true, rq, io, scratch.data()).error == kErrUnsupported);

  // Scalar role == 6 fallback
  rq.length = 0u;
  rq.data = 0u;
  rq.value = 6;
  CHECK(handle(st, id, true, rq, io, scratch.data()).error == 0);

  // SET 95 & 450 accepted
  rq.type = kVirtualIfDelete;
  CHECK(handle(st, id, true, rq, io, scratch.data()).error == 0);
  rq.type = kGatewayAddr;
  CHECK(handle(st, id, true, rq, io, scratch.data()).error == 0);

  reset(st);
  CHECK(!st.awdlEnabled);
}

static void testAwdlV2InterfaceAndRoleContract()
{
  using namespace pianowifi::awdl;

  // 1) Initial awdl0 ifnet flags: IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, NO IFF_UP/IFF_RUNNING.
  const uint32_t initFlags = initialAwdlIfFlags();
  CHECK((initFlags & kAwdlIfFlagBroadcast) != 0u);
  CHECK((initFlags & kAwdlIfFlagSimplex) != 0u);
  CHECK((initFlags & kAwdlIfFlagMulticast) != 0u);
  CHECK((initFlags & kAwdlIfFlagUp) == 0u);
  CHECK((initFlags & kAwdlIfFlagRunning) == 0u);

  // 2) SIOCSIFFLAGS IFF_RUNNING sync: edge-triggered only (prevents recursion).
  uint32_t setF = 0u, clrM = 0u;
  CHECK(!syncRunningFlagsOnIoctl(initFlags, setF, clrM));
  CHECK(syncRunningFlagsOnIoctl(initFlags | kAwdlIfFlagUp, setF, clrM));
  CHECK(setF == kAwdlIfFlagRunning && clrM == kAwdlIfFlagRunning);
  CHECK(!syncRunningFlagsOnIoctl(initFlags | kAwdlIfFlagUp | kAwdlIfFlagRunning, setF, clrM));
  CHECK(syncRunningFlagsOnIoctl(initFlags | kAwdlIfFlagRunning, setF, clrM));
  CHECK(setF == 0u && clrM == kAwdlIfFlagRunning);

  // 3) Role & IORegistry contract strings match 27.3 wifip2pd + Snapdragon-Hackintosh X1EEthernet.
  CHECK(std::strcmp(kAwdlVirtRole, "AirLink") == 0);
  CHECK(std::strcmp(kAwdlClassOverride, "IO80211P2PInterface") == 0);
  CHECK(std::strcmp(kEn0ClassOverride, "IO80211Interface") == 0);
  CHECK(std::strcmp(kCtrlClassOverride, "IO80211Controller") == 0);
  CHECK(en0WifiIdentityActive(0u, true));
  CHECK(!en0WifiIdentityActive(0u, false));
}

}  // namespace

int main()
{
  testIoucRing();
  testCoreIoctlsAndServices();
  testEngineProtocolAndMachines();
  testCleanRoomBaSessionAndDeadline();
  testIcmpv6AndBlindBreath();
  testApple80211En0Gating();
  testAwdlV2InterfaceAndRoleContract();

  if (gFailures == 0) {
    std::printf("awdl_host: ALL PASS (%d checks across 7 suites, 0 failures)\n", gChecks);
    return 0;
  }
  std::printf("awdl_host: FAILED (%d/%d checks failed)\n", gFailures, gChecks);
  return 1;
}
