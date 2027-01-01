// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room WCN7860 / QCC2072 software AWDL engine for PianoWifi:
//   - P2P Device VDEV (vdev 1) + Time-Sliced ROC state machine (compact 9-bit descId 0x180..0x1ff)
//   - Monitor VDEV (vdev 2) + HTT 0x0c filter (flags1=0x7e00, flags3=(1<<20)|(1<<23) MO data only)
//   - SW2WBM release ring (kUnitWbm+0x37c/+0x3010, rel info0 0x44) + kHttErrDst drain + ReinjectDedup
//   - Ethernet <-> 802.11 LLC/SNAP codec (aa:aa:03:00:17:f2:08:00 + 0x0304, MTU 1484 TX / 1500 RX)
//   - PSF/MIF frame parser/builder with synced service TLVs (0x06/0x10/0x02) & 16-peer table
//   - Clean-room 802.11 Block-Ack (ADDBA Req/Resp + DELBA) & REO-before-Resp state machine
//   - Clean-room ICMPv6 wake protection (128/129 only, ignoring 130..143 NDP/MLD) & 8s on-demand coex
//   - Blind-channel 4.5 s breath-sync (250 ms social channel refresh pause) & < 45 ms sleep quiesce
//
// Freestanding C++20, zero STL, zero heap allocation inside this header, no static SYSCTL_* macros.
// Hardware register/WMI/HTT facts: WifiHw.h, WifiWmi.h, WifiAssoc.h, WifiDp.h, WifiHtt.h.
// Behavioral clean-room BA & ICMPv6 wake specs: Snapdragon-Hackintosh design specs (BSD-2-Clause-Patent).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "NwAwdlProto.h"
#include "PianoWifiNet.h"
#include "WifiAwdlCore.h"
#include "WifiAwdlProbe.h"
#include "WifiAssoc.h"
#include "WifiDp.h"
#include "WifiHtt.h"
#include "WifiHw.h"
#include "WifiWmi.h"

namespace pianowifi {
namespace awdl {

#if defined(__clang__)
#define PIANO_AWDL_ENG_NOINLINE __attribute__((noinline, minsize))
#elif defined(__GNUC__)
#define PIANO_AWDL_ENG_NOINLINE __attribute__((noinline))
#else
#define PIANO_AWDL_ENG_NOINLINE
#endif

// ---- WCN7860 / QCC2072 AWDL VDEV, Monitor, WBM & ROC Constants ----
constexpr uint32_t kAwdlVdevId = 1u;
constexpr uint32_t kVdevSubtypeP2pDevice = 1u;
constexpr uint32_t kMonVdevId = 2u;
constexpr uint32_t kAwdlHwdpVdevId = 3u;
constexpr uint32_t kAwdlHwdpMaxInFlightMgmt = 8u;
constexpr uint32_t kAwdlHwdpIdleTimeoutMs = 3000u;
constexpr uint32_t kAwdlHwdpStaBusyIdleTimeoutMs = 1000u;
constexpr uint32_t kAwdlHwdpPeerStickyMs = 2000u;
constexpr uint32_t kAwdlHwdpBringupCooldownMs = 2000u;
constexpr uint32_t kAwdlBulkPeersMax = 4u;
constexpr uint32_t kAwdlBulkWindowMs = 2000u;
constexpr uint32_t kAwdlBulkMinFrames = 6u;
constexpr uint32_t kAwdlBulkMinBytes = 8192u;
constexpr uint32_t kAwdlHwdpCmdTimeoutMs = 300u;
constexpr uint32_t kAwdlHwdpDrainTimeoutMs = 150u;
constexpr uint32_t kAwdlHwdpBmissMax = 65535u;
constexpr uint32_t kWmiVdevTypeMonitor = 4u;
constexpr uint32_t kWmiVdevSubtypeMonitor = 0u;
constexpr uint32_t kMonFallbackFreqMhz = 5745u;
constexpr uint32_t kMonSettleMs = 25u;
constexpr uint32_t kMonCmdTimeoutMs = 250u;
constexpr uint32_t kMonUrgentTimeoutMs = 15u;
constexpr uint32_t kMonMaxErrDrain = 64u;
constexpr uint32_t kMonMaxLinkChain = 4u;
constexpr uint32_t kReinjectDedupSlots = 64u;
constexpr uint32_t kReinjectDedupWindowMs = 250u;

constexpr uint32_t kSw2WbmR0 = kUnitWbm + 0x37cu;
constexpr uint32_t kSw2WbmR2 = kUnitWbm + 0x3010u;
constexpr uint32_t kSw2WbmEntries = 128u;
constexpr uint32_t kSw2WbmEntryWords = 8u;
constexpr uint32_t kWbmRelInfo0SwIdleMsduLink = 0x44u;

constexpr uint32_t kHttSelWordInfo2 = 11u;
constexpr uint32_t kHttSelWordInfo3 = 16u;
constexpr uint32_t kHttRxSelFlags1ActionAll = 0x7e00u;
constexpr uint32_t kHttRxSelFlags1ActionMoOnly = 0x4800u;  // MO_ACTION(BIT11)|MO_ACTION_NOACK(BIT14) only; never steals FP ADDBA_RESP!
constexpr uint32_t kHttRxSelFlags3MoData = (1u << 20) | (1u << 23);
constexpr uint32_t kHttRxSelMonStatusTlvs =
    (1u << 0) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12);
constexpr uint32_t kHttRxSelInfo1MgmtLen = (7u << 16);
constexpr uint32_t kHttRxSelInfo1MgmtDataLen = (7u << 16) | (7u << 22);
constexpr uint32_t kHttRxSelInfo2LogMgmt = (1u << 17);
constexpr uint32_t kHttRxSelInfo2LogMgmtData = (1u << 17) | (1u << 19);
constexpr uint32_t kHttRxSelInfo3PktTlvOff1 = 1u | (1u << 1);

constexpr uint32_t kMonRxFlag = 0x80000000u;
constexpr uint32_t kRxDescFcsErrBit = 1u << 31;
constexpr uint32_t kRxdmaEcodeOverflow = 0u;
constexpr uint32_t kRxdmaEcodeMpduLen = 1u;
constexpr uint32_t kRxdmaEcodeFlushReq = 13u;

constexpr uint32_t kRocScanIdBase = 0xa030u;
constexpr uint32_t kTxDescBase = 0x180u;
constexpr uint32_t kTxDescMask = 0x380u;
constexpr uint32_t kTxDescSeqMask = 0x7fu;

constexpr uint32_t kWmiScanFlagPromisc = 0x0100u;
constexpr uint32_t kWmiScanFlagOffchanMgmtTx = 0x2000u;
constexpr uint32_t kWmiScanFlagOffchanDataTx = 0x4000u;

constexpr uint32_t kMinDwellMs = 16u;
constexpr uint32_t kMaxDwellMs = 5000u;
constexpr uint32_t kDefaultDwellMs = 150u;
constexpr uint32_t kRocFwGraceMs = 100u;
constexpr uint32_t kVdevSettleMs = 40u;
constexpr uint32_t kRocGapAssocMs = 200u;
constexpr uint32_t kRocGapIdleMs = 150u;
constexpr uint32_t kPreemptCooldownMs = 80u;
constexpr uint32_t kPreemptStaDataCooldownMs = 1500u;
constexpr uint32_t kRocStartTimeoutMs = 500u;
constexpr uint32_t kRocStopTimeoutMs = 200u;
constexpr uint32_t kVdevDeleteTimeoutMs = 300u;
constexpr uint32_t kUrgentStopTimeoutMs = 20u;
constexpr uint32_t kUrgentDeleteTimeoutMs = 20u;
constexpr uint32_t kQuiesceBudgetMs = 45u;
constexpr uint32_t kPsfMinIntervalMs = 110u;
constexpr uint32_t kTxTimeoutMs = 500u;
constexpr uint32_t kMaxPrefTtlMs = 10000u;
constexpr uint32_t kWmiOutCap = 256u;
constexpr uint32_t kPsfFrameBytes = 120u;
constexpr uint32_t kLogIntervalMs = 10000u;
constexpr uint32_t kLogBurstLimit = 32u;

// ---- Protocol, BA, Coex & Runtime Ring Sizes ----
constexpr uint32_t kAwdlFrameMax = 1600u;
constexpr uint32_t kAwdlTxMtuDefault = 1484u;
constexpr uint32_t kAwdlTxMtuMax = 1500u;
constexpr uint32_t kAwdlEthMax = 1514u;
constexpr uint32_t kAwdlDataHdrBytes = 6u;   // {0x03, 0x04, seq_le16[2], 0x00, 0x00} + 2B ethertype = 8B Apple subheader
constexpr uint32_t kAwdlLlcSnapBytes = 8u;
constexpr uint32_t kAwdlActionDedupSlots = 16u;
constexpr uint64_t kAwdlActionDedupWindowMs = 50u;
constexpr uint32_t kAwdlTxRingSlots = 2048u;
constexpr uint32_t kAwdlRxRingSlots = 512u;
constexpr uint32_t kAwdlAfTxSlots = 16u;
constexpr uint32_t kAwdlPeerStaleMs = 20000u;

constexpr uint8_t kBaCategory = 3u;
constexpr uint8_t kBaActReq = 0u;
constexpr uint8_t kBaActResp = 1u;
constexpr uint8_t kBaActDelba = 2u;
constexpr uint32_t kBaAddbaFrameBytes = 33u;
constexpr uint32_t kBaDelbaFrameBytes = 30u;
constexpr uint32_t kBaRxQueueSlots = 16u;
constexpr uint32_t kBaRxExpiryMs = 800u;
constexpr uint32_t kBaGateDeadlineMs = 400u;
constexpr uint32_t kBaDedupWindowMs = 1000u;
constexpr uint32_t kBaBackoffFastMs = 300u;
constexpr uint32_t kBaBackoffMedMs = 1500u;
constexpr uint32_t kBaBackoffSlowMs = 4000u;
constexpr uint16_t kBaStatusSuccess = 0u;
constexpr uint16_t kBaStatusDeclined = 37u;

constexpr uint32_t kCoexHoldMs = 8000u;
constexpr uint32_t kBaReqHoldMs = 4000u;
constexpr uint32_t kActivePeerBoostMs = 6000u;
constexpr uint32_t kXferLockMs = 2500u;
constexpr uint32_t kBlindChanStallMs = 4500u;
constexpr uint32_t kBlindChanNoMgmtMs = 3500u;
constexpr uint32_t kBlindChanPauseMs = 250u;
constexpr uint32_t kStaleTxDropMs = 2500u;

enum HwdpMode : uint32_t {
  kHwdpModeOff = 0u,
  kHwdpModeActive = 1u,
  kHwdpModeMcsTest = 2u,
  kHwdpModeCoex = 4u,
};

constexpr uint32_t kSocialFreqs[3] = {2437u, 5220u, 5745u};
constexpr uint8_t kSocialChans[3] = {6u, 44u, 149u};
constexpr uint8_t kAllSocialMask = 0x07u;
constexpr uint8_t kAwdlLlcSnap[8] = {0xaau, 0xaau, 0x03u, 0x00u, 0x17u, 0xf2u, 0x08u, 0x00u};

enum Mode : uint32_t {
  kModeOff = 0u,
  kModePassiveRx = 1u,
  kModeActivePsf = 2u,
  kModeUserBridge = 3u,
};

enum RocFlagProfile : uint8_t {
  kRocProfileFull = 0u,
  kRocProfileOffchan = 1u,
  kRocProfileLegacy = 2u,
};

enum class RocState : uint8_t {
  kDisabled = 0,
  kCreatePending = 1,
  kVdevSettle = 2,
  kReadyIdle = 3,
  kRocStarting = 4,
  kRocOnChannel = 5,
  kRocStopping = 6,
  kDeletePending = 7,
  kDeletingVdev = 8,
};

enum class PreemptReason : uint8_t {
  kNone = 0,
  kStaData = 1,
  kStaScan = 2,
  kStaJoin = 3,
  kSleepOrStop = 4,
  kModeOff = 5,
};

enum class MonState : uint8_t {
  kOff = 0,
  kCreatePending = 1,
  kVdevSettle = 2,
  kStartPending = 3,
  kUpPending = 4,
  kHttCfgHost0 = 5,
  kHttCfgHost1 = 6,
  kHttCfgMon0 = 7,
  kHttCfgMon1 = 8,
  kActive = 9,
  kHttRestoreHost0 = 10,
  kHttRestoreHost1 = 11,
  kHttRestoreMon0 = 12,
  kHttRestoreMon1 = 13,
  kStopPending = 14,
  kDownPending = 15,
  kDeletePending = 16,
  kDeleting = 17,
  kFailed = 18,
};

inline void putLe16(uint8_t *p, uint16_t v)
{
  p[0] = uint8_t(v & 0xffu);
  p[1] = uint8_t((v >> 8u) & 0xffu);
}

inline void putLe32(uint8_t *p, uint32_t v)
{
  p[0] = uint8_t(v & 0xffu);
  p[1] = uint8_t((v >> 8u) & 0xffu);
  p[2] = uint8_t((v >> 16u) & 0xffu);
  p[3] = uint8_t((v >> 24u) & 0xffu);
}

inline uint16_t getLe16(const uint8_t *p)
{
  return uint16_t(uint16_t(p[0]) | (uint16_t(p[1]) << 8u));
}

inline bool bytesEqual(const uint8_t *a, const uint8_t *b, uint32_t n)
{
  if (!a || !b) return false;
  for (uint32_t i = 0u; i < n; ++i) {
    if (a[i] != b[i]) return false;
  }
  return true;
}

inline bool isSocialFreq(uint32_t freqMhz)
{
  return freqMhz == kSocialFreqs[0] || freqMhz == kSocialFreqs[1] || freqMhz == kSocialFreqs[2];
}

inline uint8_t socialIndexOfFreq(uint32_t freqMhz)
{
  for (uint8_t i = 0u; i < 3u; ++i) {
    if (kSocialFreqs[i] == freqMhz) return i;
  }
  return 0xffu;
}

inline uint8_t socialIndexOfChannel(uint8_t ch)
{
  for (uint8_t i = 0u; i < 3u; ++i) {
    if (kSocialChans[i] == ch) return i;
  }
  return 0xffu;
}

inline uint8_t opClassOfSocialChannel(uint8_t ch)
{
  if (ch >= 1u && ch <= 13u) return 81u;
  if (ch >= 36u && ch <= 48u) return 115u;
  if (ch >= 149u && ch <= 165u) return 125u;
  return 0u;
}

// Toggle locally-administered unicast bits so secondary VDEV MACs never collide with en0.
inline bool deriveP2pMac(const uint8_t primaryMac[6], uint8_t slotId, uint8_t outMac[6])
{
  if (!primaryMac || !outMac || slotId < 1u || slotId > 3u) return false;
  if (!wmiMacUsable(primaryMac)) return false;
  for (uint32_t i = 0u; i < 6u; ++i) outMac[i] = primaryMac[i];
  outMac[0] = uint8_t(((outMac[0] | 0x02u) & ~0x01u) ^ uint8_t(slotId << 2u));
  return true;
}

// ---- Clean-Room ICMPv6 Wake Protection & Coex Predicates ----
struct AwdlCoexPolicy {
  // Returns true for background ICMPv6 NDP/MLD traffic (types != 128/129, e.g. RS/RA/NS/NA/MLD
  // 130..143, unicast or multicast) so idle neighbor probes never arm discoveryBoost or HWDP coex.
  static PIANO_AWDL_ENG_NOINLINE bool isBackgroundIcmpv6NdpMld(const uint8_t *eth, uint32_t ethLen)
  {
    if (!eth || ethLen < 14u + 40u + 4u) return false;
    if (eth[12] != 0x86u || eth[13] != 0xddu) return false;
    const uint8_t *ip6 = eth + 14u;
    if ((ip6[0] >> 4u) != 6u || ip6[6] != 58u) return false;
    const uint8_t icmpType = ip6[40];
    return icmpType != 128u && icmpType != 129u;
  }

  // Returns true only for unicast IPv6 TCP/UDP (with payload) or ICMPv6 Echo Req/Rep (128/129).
  // Strictly ignores background NDP/MLD (types 130..143) so neighbor probes never wake/extend timers.
  static PIANO_AWDL_ENG_NOINLINE bool isActiveIpv6UnicastSession(const uint8_t *eth, uint32_t ethLen,
                                                                 const uint8_t selfMac[6], bool checkDa)
  {
    if (!eth || ethLen < 14u + 40u) return false;
    if ((eth[0] & 0x01u) != 0u) return false;
    if (checkDa && selfMac && !bytesEqual(eth, selfMac, 6u)) return false;
    if (eth[12] != 0x86u || eth[13] != 0xddu) return false;
    const uint8_t *ip6 = eth + 14u;
    if ((ip6[0] >> 4u) != 6u) return false;
    const uint16_t ip6Plen = uint16_t((uint16_t(ip6[4]) << 8u) | ip6[5]);
    const uint8_t nh = ip6[6];
    if (nh == 58u) {
      if (ethLen < 14u + 40u + 4u || ip6Plen < 4u) return false;
      const uint8_t icmpType = ip6[40];
      return icmpType == 128u || icmpType == 129u;
    }
    return ip6Plen > 0u && (nh == 6u || nh == 17u);
  }

  static PIANO_AWDL_ENG_NOINLINE bool isFastHandshakeEth(const uint8_t *eth, uint32_t len)
  {
    if (!eth || len < 14u + 40u) return true;
    if (eth[12] != 0x86u || eth[13] != 0xddu) return len <= 128u;
    const uint8_t *ip6 = eth + 14u;
    if ((ip6[0] >> 4u) != 6u) return len <= 128u;
    const uint8_t nh = ip6[6];
    if (nh == 58u) return true;
    if (nh == 6u && len >= 14u + 40u + 20u) {
      const uint8_t *tcp = ip6 + 40u;
      const uint16_t sport = uint16_t((uint16_t(tcp[0]) << 8u) | tcp[1]);
      const uint16_t dport = uint16_t((uint16_t(tcp[2]) << 8u) | tcp[3]);
      const uint8_t flags = tcp[13];
      if ((flags & 0x07u) != 0u || sport == 8770u || dport == 8770u) return true;
    }
    return len <= 128u;
  }

  // Coex hold predicate: AirDrop TCP port 8770 or bulk TCP/UDP payload (> 512 B).
  // NEVER matches arbitrary ephemeral TCP SYN (background rapportd/sharingd probes across nearby
  // Apple devices) and NEVER directly triggers HWDP vdev 3 bringup (gated strictly by hasBulkPeer).
  static PIANO_AWDL_ENG_NOINLINE bool isXferTriggerEth(const uint8_t *eth, uint32_t len)
  {
    if (!eth || len < 14u + 40u || (eth[0] & 0x01u) != 0u) return false;
    if (eth[12] != 0x86u || eth[13] != 0xddu) return false;
    const uint8_t *ip6 = eth + 14u;
    if ((ip6[0] >> 4u) != 6u) return false;
    if (ip6[6] == 6u && len >= 14u + 40u + 20u) {
      const uint8_t *tcp = ip6 + 40u;
      const uint16_t sport = uint16_t((uint16_t(tcp[0]) << 8u) | tcp[1]);
      const uint16_t dport = uint16_t((uint16_t(tcp[2]) << 8u) | tcp[3]);
      if (sport == 8770u || dport == 8770u || len > 512u) return true;
    } else if (ip6[6] == 17u && len > 512u) {
      return true;
    }
    return false;
  }
};

// ---- Ethernet <-> 802.11 AWDL Data Frame Encap/Decap ----
inline bool isAwdlDataFrame(const uint8_t *frame, uint32_t length)
{
  if (!frame || length < 32u || length > kAwdlFrameMax) return false;
  if ((frame[0] & 0x0cu) != 0x08u) return false;
  const uint8_t sub = frame[0] & 0xf0u;
  if (sub != 0x00u && sub != 0x80u) return false;
  if ((frame[1] & 0x43u) != 0u) return false;
  if (!bytesEqual(frame + 16u, kPianoAwdlBssid, 6u)) return false;
  uint32_t hdrBytes = (sub == 0x80u) ? 26u : 24u;
  if (sub == 0x80u && (frame[1] & 0x80u) != 0u) hdrBytes += 4u;  // +HTC Control
  if (length < hdrBytes + kAwdlLlcSnapBytes) return false;
  if (bytesEqual(frame + hdrBytes, kAwdlLlcSnap, kAwdlLlcSnapBytes)) {
    return length >= hdrBytes + kAwdlLlcSnapBytes + NW_AWDL_DATA_SUBHDR_LEN;
  }
  const uint8_t *llc = frame + hdrBytes;
  return llc[0] == 0xaau && llc[1] == 0xaau && llc[2] == 0x03u &&
         llc[3] == 0x00u && llc[4] == 0x00u && llc[5] == 0x00u;
}

inline PIANO_AWDL_ENG_NOINLINE uint32_t encapEthToDot11Data(const uint8_t *eth,
                                                             uint32_t ethLen,
                                                             const uint8_t selfMac[6],
                                                             uint16_t seq12,
                                                             uint8_t *out,
                                                             uint32_t cap,
                                                             bool qos = true)
{
  if (!eth || !selfMac || !out || ethLen < 14u || ethLen > kAwdlEthMax) return 0u;
  const uint32_t hdrBytes = qos ? 26u : 24u;
  const uint32_t payloadLen = ethLen - 14u;
  const uint32_t total = hdrBytes + kAwdlLlcSnapBytes + kAwdlDataHdrBytes + 2u + payloadLen;
  if (total > cap) return 0u;

  piano_awdl_memset(out, 0, hdrBytes);
  out[0] = qos ? 0x88u : 0x08u;
  out[1] = 0x00u;
  piano_awdl_memcpy(out + 4u, eth, 6u);
  piano_awdl_memcpy(out + 10u, selfMac, 6u);
  piano_awdl_memcpy(out + 16u, kPianoAwdlBssid, 6u);
  putLe16(out + 22u, uint16_t((seq12 & 0x0fffu) << 4u));
  if (qos) {
    out[24] = 0x00u;
    out[25] = 0x00u;
  }

  uint8_t *p = out + hdrBytes;
  piano_awdl_memcpy(p, kAwdlLlcSnap, kAwdlLlcSnapBytes);
  p += kAwdlLlcSnapBytes;
  // Apple 8-byte AWDL Data Subheader: {0x03, 0x04, seq_le16[2], 0x00, 0x00, ethertype_be16[2]}
  p[0] = 0x03u;
  p[1] = 0x04u;
  putLe16(p + 2u, seq12);
  p[4] = 0x00u;
  p[5] = 0x00u;
  p[6] = eth[12];
  p[7] = eth[13];
  if (payloadLen > 0u) piano_awdl_memcpy(p + 8u, eth + 14u, payloadLen);
  return total;
}

// IEEE 802.3 length-framed Apple AWDL encapsulation for HAL_TCL_ENCAP_TYPE_ETHERNET (2):
//   [DA 6B][SA 6B][len_be16 <= 1500][AA AA 03 00 17 F2 08 00][03 04 seq_le16 00 00 ethertype_be16][payload]
// Because awdl0 MTU is 1484 B, 8B SNAP + 8B AWDL subheader + payload <= 1500 (0x05dc), so IEEE 802.3 / TCL
// hardware preserves the Apple LLC/SNAP payload verbatim while engaging the full ETHERNET TQM A-MPDU/A-MSDU path.
inline PIANO_AWDL_ENG_NOINLINE uint32_t encapEthToAwdl8023(const uint8_t *eth,
                                                           uint32_t ethLen,
                                                           const uint8_t selfMac[6],
                                                           uint16_t seq12,
                                                           uint8_t *out,
                                                           uint32_t cap)
{
  if (!eth || !selfMac || !out || ethLen < 14u || ethLen > kAwdlEthMax) return 0u;
  const uint32_t payloadLen = ethLen - 14u;
  const uint32_t llcLen = kAwdlLlcSnapBytes + kAwdlDataHdrBytes + 2u + payloadLen;
  if (llcLen > 1500u) return 0u;
  const uint32_t total = 14u + llcLen;
  if (total > cap) return 0u;

  piano_awdl_memcpy(out + 0u, eth, 6u);
  piano_awdl_memcpy(out + 6u, selfMac, 6u);
  out[12] = uint8_t((llcLen >> 8u) & 0xffu);
  out[13] = uint8_t(llcLen & 0xffu);
  uint8_t *p = out + 14u;
  piano_awdl_memcpy(p, kAwdlLlcSnap, kAwdlLlcSnapBytes);
  p += kAwdlLlcSnapBytes;
  p[0] = 0x03u;
  p[1] = 0x04u;
  putLe16(p + 2u, seq12);
  p[4] = 0x00u;
  p[5] = 0x00u;
  p[6] = eth[12];
  p[7] = eth[13];
  if (payloadLen > 0u) piano_awdl_memcpy(p + 8u, eth + 14u, payloadLen);
  return total;
}

inline PIANO_AWDL_ENG_NOINLINE uint32_t decapDot11DataToEth(const uint8_t *frame,
                                                             uint32_t length,
                                                             uint8_t *ethOut,
                                                             uint32_t cap)
{
  if (!frame || !ethOut || length < 32u || length > kAwdlFrameMax) return 0u;
  size_t outLen = 0u;
  if (nw_awdl_data_decap(frame, length, ethOut, cap, &outLen) != 0) return 0u;
  return uint32_t(outLen);
}

// ---- Clean-Room 802.11 Block-Ack (ADDBA / DELBA) & Deadline State Machine ----
struct AwdlBaPeer {
  uint8_t used = 0;
  uint8_t isVht80 = 0;
  uint8_t nss = 1;
  uint8_t baTxSent = 0;
  uint8_t baTxOk = 0;
  uint8_t baRxOk = 0;
  uint8_t baTxToken = 0;
  uint8_t baAttempts = 0;
  uint8_t baRxToken = 0;
  uint8_t baRxTid = 0;
  uint8_t kickoutPending = 0;
  uint8_t mac[6] = {};
  uint16_t baRxSsn = 0;
  uint16_t baRxWin = 0;
  uint64_t baTxFirstMs = 0;
  uint64_t baTxLastMs = 0;
  uint64_t baAttemptMs = 0;
  uint64_t baRxMs = 0;
};

struct AwdlBaRxEvent {
  uint8_t action = 0;
  uint8_t token = 0;
  uint8_t tid = 0;
  uint8_t immediate = 0;
  uint8_t initiator = 0;
  uint8_t counted = 0;
  uint8_t reoDone = 0;
  uint16_t status = 0;
  uint16_t winSz = 0;
  uint16_t ssn = 0;
  uint8_t sa[6] = {};
  uint8_t bssid[6] = {};
  uint64_t receivedMs = 0;
};

struct AwdlBaManager {
  AwdlBaPeer peers[PIANO_WIFI_AWDL_MAX_PEERS];
  AwdlBaRxEvent rxQ[kBaRxQueueSlots];
  uint32_t rxHead = 0;
  uint32_t rxTail = 0;
  uint32_t rxCount = 0;
  uint8_t nextToken = 0;

  uint32_t reqRx = 0;
  uint32_t respTx = 0;
  uint32_t reqTx = 0;
  uint32_t respRx = 0;
  uint32_t delbaRx = 0;
  uint16_t lastRespStatus = 0xffffu;
  uint16_t lastRespWin = 0u;
  uint8_t lastRespTid = 0xffu;
  uint8_t lastRespImmed = 0u;
  uint8_t lastRespToken = 0u;
  uint64_t baListenUntilMs = 0;
  uint64_t baListenAfterMs = 0;

  void reset() { *this = AwdlBaManager{}; }

  void resetPeersOnly()
  {
    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) peers[i] = AwdlBaPeer{};
    baListenUntilMs = 0u;
    baListenAfterMs = 0u;
  }

  static bool isBaActionFrame(const uint8_t *frame, uint32_t len)
  {
    return frame && len >= kBaDelbaFrameBytes && (frame[0] & 0xfcu) == 0xd0u && frame[24] == kBaCategory;
  }

  uint32_t baTxOkCount() const
  {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
      if (peers[i].used && peers[i].baTxOk) ++cnt;
    }
    return cnt;
  }

  uint32_t baRxOkCount() const
  {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
      if (peers[i].used && peers[i].baRxOk) ++cnt;
    }
    return cnt;
  }

  int findPeer(const uint8_t mac[6]) const
  {
    if (!mac) return -1;
    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
      if (peers[i].used && bytesEqual(peers[i].mac, mac, 6u)) return int(i);
    }
    return -1;
  }

  uint32_t activePeerCount() const
  {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
      if (peers[i].used) ++cnt;
    }
    return cnt;
  }

  int ensurePeer(const uint8_t mac[6], bool isVht80, uint8_t nss)
  {
    if (!mac || (mac[0] & 0x01u) != 0u) return -22;
    const int idx = findPeer(mac);
    const uint8_t wantVht = isVht80 ? 1u : 0u;
    const uint8_t wantNss = nss >= 2u ? 2u : 1u;
    if (idx >= 0) {
      if (peers[idx].isVht80 == wantVht && peers[idx].nss >= wantNss) {
        return peers[idx].kickoutPending ? -35 : idx;
      }
      peers[idx].isVht80 = wantVht;
      peers[idx].nss = wantNss;
      return peers[idx].kickoutPending ? -35 : idx;
    }
    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
      if (!peers[i].used) {
        peers[i] = AwdlBaPeer{};
        peers[i].used = 1u;
        peers[i].isVht80 = wantVht;
        peers[i].nss = wantNss;
        piano_awdl_memcpy(peers[i].mac, mac, 6u);
        return int(i);
      }
    }
    return -28;
  }

  void dropPeer(const uint8_t mac[6])
  {
    const int idx = findPeer(mac);
    if (idx >= 0) peers[idx] = AwdlBaPeer{};
  }

  static PIANO_AWDL_ENG_NOINLINE uint32_t buildAddbaAction(uint8_t out[kBaAddbaFrameBytes],
                                                           const uint8_t da[6],
                                                           const uint8_t sa[6],
                                                           const uint8_t bssid[6],
                                                           uint8_t action,
                                                           uint8_t token,
                                                           uint16_t status,
                                                           uint8_t tid,
                                                           uint16_t winSz,
                                                           uint16_t ssn,
                                                           uint16_t mgmtSeq)
  {
    piano_awdl_memset(out, 0, kBaAddbaFrameBytes);
    out[0] = 0xd0u;
    out[1] = 0x00u;
    piano_awdl_memcpy(out + 4u, da, 6u);
    piano_awdl_memcpy(out + 10u, sa, 6u);
    piano_awdl_memcpy(out + 16u, bssid, 6u);
    putLe16(out + 22u, uint16_t((mgmtSeq & 0x0fffu) << 4u));
    out[24] = kBaCategory;
    out[25] = action;
    out[26] = token;
    const uint16_t bap = uint16_t(0x0003u | ((uint16_t(tid) & 0x0fu) << 2u) | ((winSz & 0x3ffu) << 6u));
    if (action == kBaActReq) {
      putLe16(out + 27u, bap);
      putLe16(out + 29u, 0u);
      putLe16(out + 31u, uint16_t((ssn & 0x0fffu) << 4u));
    } else {
      putLe16(out + 27u, status);
      putLe16(out + 29u, bap);
      putLe16(out + 31u, 0u);
    }
    return kBaAddbaFrameBytes;
  }

  static PIANO_AWDL_ENG_NOINLINE uint32_t buildDelbaAction(uint8_t out[kBaDelbaFrameBytes],
                                                           const uint8_t da[6],
                                                           const uint8_t sa[6],
                                                           const uint8_t bssid[6],
                                                           bool initiator,
                                                           uint8_t tid,
                                                           uint16_t reason,
                                                           uint16_t mgmtSeq)
  {
    piano_awdl_memset(out, 0, kBaDelbaFrameBytes);
    out[0] = 0xd0u;
    out[1] = 0x00u;
    piano_awdl_memcpy(out + 4u, da, 6u);
    piano_awdl_memcpy(out + 10u, sa, 6u);
    piano_awdl_memcpy(out + 16u, bssid, 6u);
    putLe16(out + 22u, uint16_t((mgmtSeq & 0x0fffu) << 4u));
    out[24] = kBaCategory;
    out[25] = kBaActDelba;
    const uint16_t param = uint16_t(((initiator ? 1u : 0u) << 11u) | ((uint16_t(tid) & 0x0fu) << 12u));
    putLe16(out + 26u, param);
    putLe16(out + 28u, reason);
    return kBaDelbaFrameBytes;
  }

  // Enqueues valid AWDL Category-3 BA frames; expires entries older than 400 ms.
  // Sets holdExtendMsOut (+4000 ms) on ADDBA Req so coex remains held during transfer setup.
  bool enqueueRxFrame(const uint8_t *frame, uint32_t len, uint64_t nowMs, uint64_t &holdUntilMsOut)
  {
    if (!frame || len < kBaDelbaFrameBytes) return false;
    if ((frame[0] & 0xfcu) != 0xd0u || frame[24] != kBaCategory) return false;
    if (!bytesEqual(frame + 16u, kPianoAwdlBssid, 6u)) return false;

    while (rxCount > 0u && nowMs >= rxQ[rxHead].receivedMs &&
           (nowMs - rxQ[rxHead].receivedMs) > kBaRxExpiryMs) {
      rxHead = (rxHead + 1u) % kBaRxQueueSlots;
      --rxCount;
    }

    const uint8_t act = frame[25];
    if (act != kBaActReq && act != kBaActResp && act != kBaActDelba) return true;
    if ((act == kBaActReq || act == kBaActResp) && len < kBaAddbaFrameBytes) return true;
    if (rxCount >= kBaRxQueueSlots) return true;

    AwdlBaRxEvent &ev = rxQ[rxTail];
    ev = AwdlBaRxEvent{};
    ev.action = act;
    ev.receivedMs = nowMs;
    piano_awdl_memcpy(ev.sa, frame + 10u, 6u);
    piano_awdl_memcpy(ev.bssid, frame + 16u, 6u);
    if (act == kBaActDelba) {
      const uint16_t param = getLe16(frame + 26u);
      ev.status = getLe16(frame + 28u);
      ev.initiator = ((param >> 11u) & 1u) != 0u ? 1u : 0u;
      ev.tid = uint8_t((param >> 12u) & 0x0fu);
    } else {
      ev.token = frame[26];
      const uint32_t paramOff = (act == kBaActReq) ? 27u : 29u;
      const uint16_t bap = getLe16(frame + paramOff);
      ev.immediate = (bap & 2u) != 0u ? 1u : 0u;
      if (act == kBaActResp) ev.status = getLe16(frame + 27u);
      ev.tid = uint8_t((bap >> 2u) & 0x0fu);
      ev.winSz = uint16_t((bap >> 6u) & 0x3ffu);
      if (act == kBaActReq) {
        const uint16_t ssc = getLe16(frame + 31u);
        ev.ssn = uint16_t(ssc >> 4u);
        const uint64_t reqHold = nowMs + kBaReqHoldMs;
        if (holdUntilMsOut < reqHold) holdUntilMsOut = reqHold;
      }
    }
    rxTail = (rxTail + 1u) % kBaRxQueueSlots;
    ++rxCount;
    return true;
  }

  template <class EnsurePeerFn, class SetupReoFn, class TxMgmtFn>
  void drainRxEvents(uint64_t nowMs, bool protoEnabled, uint16_t &actionSeq, const uint8_t selfMac[6],
                     EnsurePeerFn ensurePeerHook, SetupReoFn setupReo, TxMgmtFn txMgmt)
  {
    while (rxCount > 0u) {
      AwdlBaRxEvent &headRef = rxQ[rxHead];
      const uint32_t headIdx = rxHead;
      if (!protoEnabled || nowMs < headRef.receivedMs || (nowMs - headRef.receivedMs) > kBaRxExpiryMs) {
        rxHead = (rxHead + 1u) % kBaRxQueueSlots;
        --rxCount;
        continue;
      }
      if (headRef.action != kBaActReq) {
        const AwdlBaRxEvent ev = headRef;
        rxHead = (rxHead + 1u) % kBaRxQueueSlots;
        --rxCount;
        if (ev.action == kBaActResp) {
          ++respRx;
          lastRespStatus = ev.status;
          lastRespWin = ev.winSz;
          lastRespTid = ev.tid;
          lastRespImmed = ev.immediate;
          lastRespToken = ev.token;
          const int pidx = findPeer(ev.sa);
          if (pidx >= 0 && ev.tid == 0u && ev.immediate && ev.winSz > 0u && ev.winSz <= 64u &&
              ev.status == kBaStatusSuccess) {
            AwdlBaPeer &peer = peers[pidx];
            if (!peer.kickoutPending && peer.baTxSent && ev.token == peer.baTxToken &&
                ev.receivedMs >= peer.baTxLastMs && (ev.receivedMs - peer.baTxLastMs) <= kBaRxExpiryMs) {
              peer.baTxOk = 1u;
            }
          }
          continue;
        }
        if (ev.action == kBaActDelba) {
          ++delbaRx;
          const int pidx = findPeer(ev.sa);
          if (pidx >= 0) {
            AwdlBaPeer &peer = peers[pidx];
            if (ev.initiator) {
              peer.baRxOk = 0u;
            } else {
              peer.baTxOk = 0u;
              peer.baTxSent = 0u;
              peer.baAttempts = 0u;
              peer.baTxFirstMs = 0u;
            }
          }
          continue;
        }
        continue;
      }
      // ADDBA Request: verify unicast/immediate/REO setup BEFORE building ADDBA Response.
      // Preserve head entry on transient txMgmt failure so the next 250us turn retries instead of losing BA64.
      if (!headRef.counted) {
        headRef.counted = 1u;
        ++reqRx;
      }
      const AwdlBaRxEvent ev = headRef;
      if ((ev.sa[0] & 0x01u) != 0u) {
        rxHead = (rxHead + 1u) % kBaRxQueueSlots;
        --rxCount;
        continue;
      }
      const uint16_t win = (ev.winSz > 0u && ev.winSz < 64u) ? ev.winSz : 64u;
      const int pidx = ensurePeerHook(ev.sa);
      bool ready = (ev.immediate != 0u) && (pidx >= 0) && !peers[pidx].kickoutPending;
      bool duplicate = false;
      if (pidx >= 0) {
        const AwdlBaPeer &peer = peers[pidx];
        duplicate = peer.baRxOk && peer.baRxTid == ev.tid && peer.baRxToken == ev.token &&
                    peer.baRxSsn == ev.ssn && peer.baRxWin == win &&
                    nowMs >= peer.baRxMs && (nowMs - peer.baRxMs) < kBaDedupWindowMs;
      }
      if (ready && !duplicate && !ev.reoDone) {
        ready = setupReo(ev.sa, ev.tid, win, ev.ssn);
        if (ready && rxCount > 0u && rxHead == headIdx) rxQ[headIdx].reoDone = 1u;
      }
      const int pidxCheck = findPeer(ev.sa);
      ready = ready && (pidxCheck >= 0) && (pidxCheck == pidx) && !peers[pidxCheck].kickoutPending;
      uint8_t resp[kBaAddbaFrameBytes];
      const uint16_t seq = actionSeq & 0x0fffu;
      actionSeq = uint16_t((actionSeq + 1u) & 0x0fffu);
      const uint16_t status = ready ? kBaStatusSuccess : kBaStatusDeclined;
      const uint32_t rlen = buildAddbaAction(resp, ev.sa, selfMac, ev.bssid, kBaActResp,
                                             ev.token, status, ev.tid, win, 0u, seq);
      if (txMgmt(resp, rlen)) {
        if (rxCount > 0u && rxHead == headIdx) {
          rxHead = (rxHead + 1u) % kBaRxQueueSlots;
          --rxCount;
        }
        ++respTx;
        if (ready && findPeer(ev.sa) == pidx && !peers[pidx].kickoutPending) {
          AwdlBaPeer &peer = peers[pidx];
          peer.baRxOk = 1u;
          peer.baRxToken = ev.token;
          peer.baRxTid = ev.tid;
          peer.baRxSsn = ev.ssn;
          peer.baRxWin = win;
          peer.baRxMs = nowMs;
        }
      } else {
        break;  // keep ADDBA Request queued for immediate retry on next turn
      }
    }
  }

  template <class TxMgmtFn>
  bool pollInitiatorAddba(const uint8_t da[6], uint64_t nowMs, bool onActionOkChan,
                          const uint8_t selfMac[6], uint16_t &actionSeq, TxMgmtFn txMgmt)
  {
    const int pidx = findPeer(da);
    if (pidx < 0) return false;
    AwdlBaPeer &peer = peers[pidx];
    if (peer.kickoutPending || peer.baTxOk) return false;
    const uint32_t backoffMs = (peer.baAttempts < 3u) ? kBaBackoffFastMs
                             : (peer.baAttempts < 6u ? kBaBackoffMedMs : kBaBackoffSlowMs);
    const bool due = (peer.baAttempts == 0u) ||
                     (onActionOkChan && nowMs >= peer.baAttemptMs && (nowMs - peer.baAttemptMs) >= backoffMs);
    if (!due) return false;

    if (peer.baAttempts < 250u) ++peer.baAttempts;
    peer.baAttemptMs = nowMs;
    if (++nextToken == 0u) ++nextToken;
    const uint8_t token = nextToken;
    const uint8_t sentBefore = peer.baTxSent;
    uint8_t daCopy[6];
    piano_awdl_memcpy(daCopy, da, 6u);
    const uint16_t seq = actionSeq & 0x0fffu;
    actionSeq = uint16_t((actionSeq + 1u) & 0x0fffu);
    peer.baTxToken = token;
    peer.baTxLastMs = nowMs;

    uint8_t req[kBaAddbaFrameBytes];
    const uint32_t rlen = buildAddbaAction(req, daCopy, selfMac, kPianoAwdlBssid, kBaActReq,
                                           token, 0u, 0u, 64u, 0u, seq);
    if (!txMgmt(req, rlen)) return false;

    // Re-validate peer identity after txMgmt() (which may drop/reacquire gAwdlLock around WMI send),
    // matching Snapdragon-Hackintosh Ath12kWifi-awdl-ba-deadline.patch:46-52.
    if (findPeer(daCopy) == pidx && !peers[pidx].kickoutPending && peers[pidx].baTxSent == sentBefore) {
      AwdlBaPeer &p2 = peers[pidx];
      if (sentBefore == 0u) p2.baTxFirstMs = nowMs;
      p2.baTxSent = (sentBefore < 250u) ? uint8_t(sentBefore + 1u) : 1u;
      p2.baTxLastMs = nowMs;
      p2.baTxToken = token;
    }
    baListenAfterMs = nowMs;
    const uint64_t listenEnd = nowMs + kBaRxExpiryMs;
    if (baListenUntilMs < listenEnd) baListenUntilMs = listenEnd;
    ++reqTx;
    return true;
  }

  bool isPeerBaReady(int pidx, uint64_t nowMs) const
  {
    if (pidx < 0 || uint32_t(pidx) >= PIANO_WIFI_AWDL_MAX_PEERS) return false;
    const AwdlBaPeer &p = peers[pidx];
    if (!p.used) return false;
    if (p.baTxOk || p.baRxOk) return true;
    return p.baTxSent && p.baTxFirstMs > 0u && nowMs >= p.baTxFirstMs &&
           (nowMs - p.baTxFirstMs) >= kBaGateDeadlineMs;
  }

  bool isAnyPeerBaReady(uint64_t nowMs) const
  {
    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
      if (isPeerBaReady(int(i), nowMs)) return true;
    }
    return false;
  }
};

// ---- WMI P2P / Monitor VDEV & HTT 0x0c Builders ----
inline uint32_t buildP2pVdevCreate(WmiWriter &w, uint8_t *buf, uint32_t cap, uint32_t vdevId,
                                    const uint8_t mac[6], uint32_t pdevId, uint32_t chains)
{
  if (!mac || !wmiMacUsable(mac)) return 0u;
  wmiBegin(w, buf, cap, kWmiCmdVdevCreate);
  uint8_t *cmd = wmiStruct(w, kWmiTagVdevCreateCmd, 11u);
  if (cmd) {
    wmiPut(cmd, 0u, vdevId);
    wmiPut(cmd, 1u, kWmiVdevTypeStation);
    wmiPut(cmd, 2u, kVdevSubtypeP2pDevice);
    for (uint32_t i = 0u; i < 6u; ++i) cmd[3u * 4u + i] = mac[i];
    wmiPut(cmd, 5u, kWmiBandCount);
    wmiPut(cmd, 6u, pdevId);
    wmiPut(cmd, 9u, 0u);
    wmiPut(cmd, 10u, kWmiVdevStatsIdInvalid);
  }
  uint8_t *arr = wmiTlv(w, kWmiTagArrayStruct, kWmiBandCount * 16u);
  if (arr) {
    const uint32_t nss = chains ? chains : 1u;
    for (uint32_t band = 0u; band < kWmiBandCount; ++band) {
      uint8_t *entry = arr + band * 16u;
      const uint32_t hdr = (3u * 4u) | ((uint32_t(kWmiTagVdevTxrxStreams) & 0xffffu) << kWmiTlvTagShift);
      putLe32(entry, hdr);
      wmiPut(entry + 4u, 0u, band);
      wmiPut(entry + 4u, 1u, nss);
      wmiPut(entry + 4u, 2u, nss);
    }
  }
  return wmiEnd(w);
}

inline uint32_t buildP2pVdevDelete(WmiWriter &w, uint8_t *buf, uint32_t cap, uint32_t vdevId)
{
  return wmiBuildVdevDelete(w, buf, cap, vdevId);
}

inline uint32_t buildRocStartScan(WmiWriter &w, uint8_t *buf, uint32_t cap, uint32_t scanId,
                                  uint32_t vdevId, uint32_t freqMhz, uint32_t dwellMs,
                                  uint8_t flagProfile = kRocProfileFull)
{
  if (!isSocialFreq(freqMhz) || dwellMs < kMinDwellMs || dwellMs > kMaxDwellMs) return 0u;
  const bool useFull = (flagProfile == kRocProfileFull);
  const bool useOffchan = (flagProfile <= kRocProfileOffchan);
  const uint32_t numBssids = useFull ? 2u : 1u;
  wmiBegin(w, buf, cap, kWmiCmdStartScan);
  uint8_t *cmd = wmiStruct(w, kWmiTagStartScanCmd, kWmiStartScanWords);
  if (cmd) {
    constexpr uint32_t kEvents = kWmiScanEvStarted | kWmiScanEvCompleted | kWmiScanEvBssChannel |
                                 kWmiScanEvForeignChannel | kWmiScanEvDequeued | kWmiScanEvPreempted |
                                 kWmiScanEvStartFailed | kWmiScanEvForeignChannelExit;
    uint32_t flags = kWmiScanFlagPassive | kWmiScanFlagChanStatEvent;
    if (useOffchan) flags |= kWmiScanFlagOffchanMgmtTx;
    if (useFull) flags |= kWmiScanFlagPromisc | kWmiScanFlagOffchanDataTx;
    wmiPut(cmd, 0u, scanId);
    wmiPut(cmd, 1u, kWmiScanRequestorId);
    wmiPut(cmd, 2u, vdevId);
    wmiPut(cmd, 3u, kWmiScanPriorityZero);
    wmiPut(cmd, 4u, kEvents);
    wmiPut(cmd, 5u, dwellMs);
    wmiPut(cmd, 6u, dwellMs);
    wmiPut(cmd, 7u, 0u);
    wmiPut(cmd, 8u, 0u);
    wmiPut(cmd, 12u, dwellMs + 250u);
    wmiPut(cmd, 13u, 0u);
    wmiPut(cmd, 14u, flags);
    wmiPut(cmd, 16u, 1u);
    wmiPut(cmd, 17u, numBssids);
    wmiPut(cmd, 18u, 0u);
    wmiPut(cmd, 19u, 0u);
    wmiPut(cmd, 20u, 0u);
    wmiPut(cmd, 34u, 0u);
    wmiPut(cmd, 35u, kWmiScanDwellActive2GhzMs);
    wmiPut(cmd, 36u, kWmiScanDwell6GhzMs);
    wmiPut(cmd, 37u, kWmiScanDwell6GhzMs);
  }
  uint8_t *chans = wmiTlv(w, kWmiTagArrayUint32, 4u);
  if (chans) wmiPut(chans, 0u, freqMhz);
  (void)wmiTlv(w, kWmiTagArrayFixedStruct, 0u);
  uint8_t *bssid = wmiTlv(w, kWmiTagArrayFixedStruct, numBssids * 8u);
  if (bssid) {
    for (uint32_t i = 0u; i < 6u; ++i) bssid[i] = 0xffu;
    if (useFull) {
      for (uint32_t i = 0u; i < 6u; ++i) bssid[8u + i] = kPianoAwdlBssid[i];
    }
  }
  (void)wmiTlv(w, kWmiTagArrayByte, 0u);
  return wmiEnd(w);
}

inline uint32_t buildRocStopScan(WmiWriter &w, uint8_t *buf, uint32_t cap, uint32_t scanId)
{
  if (!scanId) return 0u;
  wmiBegin(w, buf, cap, kWmiCmdStopScan);
  uint8_t *cmd = wmiStruct(w, kWmiTagStopScanCmd, 5u);
  if (cmd) {
    wmiPut(cmd, 0u, 0u);
    wmiPut(cmd, 1u, scanId);
    wmiPut(cmd, 2u, kWmiStopScanOne);
    wmiPut(cmd, 3u, 0u);
    wmiPut(cmd, 4u, kWmiPdevIdSoc);
  }
  return wmiEnd(w);
}

inline bool parseVdevDeleteResp(uint32_t &vdevIdOut, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0u;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagVdevDeleteRespEvent, &size);
  if (!ev || size < 4u) return false;
  vdevIdOut = wmiGet(ev, 0u);
  return true;
}

inline uint32_t buildAwdlPsfFrame(uint8_t *buf, uint32_t cap, const uint8_t sa[6], uint16_t dot11Seq,
                                  uint8_t channel, uint16_t txCounter, uint16_t awSeq,
                                  uint32_t phyTxTimeUs,
                                  const uint8_t *extraTlvs = nullptr, uint32_t extraLen = 0u)
{
  const uint32_t need = kPsfFrameBytes + extraLen;
  if (!buf || cap < need || !sa || !wmiMacUsable(sa)) return 0u;
  static constexpr uint8_t kSocialSeq[16] = {6u, 6u, 44u, 44u, 149u, 149u, 44u, 44u,
                                             6u, 6u, 149u, 149u, 44u, 44u, 149u, 6u};
  piano_awdl_memset(buf, 0, kPsfFrameBytes);

  buf[0] = awdlp2a::kDot11FcTypeMgmtAction;
  buf[1] = 0x00u;
  for (uint32_t i = 0u; i < 6u; ++i) {
    buf[4u + i] = 0xffu;
    buf[10u + i] = sa[i];
    buf[16u + i] = kPianoAwdlBssid[i];
  }
  putLe16(buf + 22u, uint16_t((dot11Seq & 0x0fffu) << 4u));

  buf[24] = awdlp2a::kDot11CategoryVendorSpecific;
  buf[25] = awdlp2a::kAppleOui[0];
  buf[26] = awdlp2a::kAppleOui[1];
  buf[27] = awdlp2a::kAppleOui[2];
  buf[28] = awdlp2a::kAwdlHdrType;
  buf[29] = awdlp2a::kAwdlVersion10;
  buf[30] = awdlp2a::kAwdlSubtypePsf;
  buf[31] = 0x00u;
  putLe32(buf + 32u, phyTxTimeUs);
  putLe32(buf + 36u, phyTxTimeUs);

  // SyncParams (type 0x04, len 31)
  buf[40] = 0x04u;
  putLe16(buf + 41u, 31u);
  uint8_t *sp = buf + 43u;
  sp[0] = channel;
  putLe16(sp + 1u, txCounter);
  sp[3] = channel;
  putLe16(sp + 5u, 16u);
  putLe16(sp + 7u, 110u);
  putLe16(sp + 9u, 0x1800u);
  putLe16(sp + 11u, 16u);
  putLe16(sp + 13u, 16u);
  sp[17] = 3u;
  sp[18] = 3u;
  sp[19] = 3u;
  sp[20] = 3u;
  piano_awdl_memcpy(sp + 21u, sa, 6u);
  sp[27] = 4u;
  putLe16(sp + 29u, awSeq);

  // ChannelSeq (type 0x12, len 38)
  buf[74] = 0x12u;
  putLe16(buf + 75u, 38u);
  uint8_t *cs = buf + 77u;
  cs[0] = 15u;
  cs[1] = 3u;
  cs[2] = 0u;
  cs[3] = 3u;
  putLe16(cs + 4u, 0xffffu);
  for (uint32_t i = 0u; i < 16u; ++i) {
    cs[6u + i * 2u] = kSocialSeq[i];
    cs[6u + i * 2u + 1u] = opClassOfSocialChannel(kSocialSeq[i]);
  }

  // Version (type 0x15, len 2 -> AWDL v10.2 macOS)
  buf[115] = 0x15u;
  putLe16(buf + 116u, 2u);
  buf[118] = 0xa2u;
  buf[119] = 0x01u;
  if (extraTlvs && extraLen > 0u) {
    piano_awdl_memcpy(buf + kPsfFrameBytes, extraTlvs, extraLen);
  }
  return need;
}

inline uint32_t buildMonVdevCreate(WmiWriter &w, uint8_t *buf, uint32_t cap, uint32_t vdevId,
                                   const uint8_t mac[6], uint32_t pdevId, uint32_t chains)
{
  if (!mac || !wmiMacUsable(mac)) return 0u;
  wmiBegin(w, buf, cap, kWmiCmdVdevCreate);
  uint8_t *cmd = wmiStruct(w, kWmiTagVdevCreateCmd, 11u);
  if (cmd) {
    wmiPut(cmd, 0u, vdevId);
    wmiPut(cmd, 1u, kWmiVdevTypeMonitor);
    wmiPut(cmd, 2u, kWmiVdevSubtypeMonitor);
    for (uint32_t i = 0u; i < 6u; ++i) cmd[3u * 4u + i] = mac[i];
    wmiPut(cmd, 5u, kWmiBandCount);
    wmiPut(cmd, 6u, pdevId);
    wmiPut(cmd, 9u, kWmiMbssidNonMbssidAp);
    wmiPut(cmd, 10u, kWmiVdevStatsIdInvalid);
  }
  uint8_t *arr = wmiTlv(w, kWmiTagArrayStruct, kWmiBandCount * 16u);
  if (arr) {
    const uint32_t nss = chains ? chains : 1u;
    for (uint32_t band = 0u; band < kWmiBandCount; ++band) {
      uint8_t *entry = arr + band * 16u;
      const uint32_t hdr = (3u * 4u) | ((uint32_t(kWmiTagVdevTxrxStreams) & 0xffffu) << kWmiTlvTagShift);
      putLe32(entry, hdr);
      wmiPut(entry + 4u, 0u, band);
      wmiPut(entry + 4u, 1u, nss);
      wmiPut(entry + 4u, 2u, nss);
    }
  }
  return wmiEnd(w);
}

inline uint32_t buildMonVdevStart(WmiWriter &w, uint8_t *buf, uint32_t cap, uint32_t vdevId,
                                  uint32_t freqMhz, uint32_t chains, bool passive = false, bool radar = false)
{
  if (!freqMhz) return 0u;
  VdevStart s;
  s.vdevId = vdevId;
  s.freq = freqMhz;
  s.centerFreq = freqMhz;
  s.mode = (freqMhz >= 5000u) ? kWmiModeHt20 : kWmiModeHt20G;
  s.allowHt = true;
  s.allowVht = (freqMhz >= 5000u);
  s.txStreams = chains ? chains : 1u;
  s.rxStreams = chains ? chains : 1u;
  s.maxPowerDbm = 20;
  s.passive = passive;
  s.radar = radar;
  return assocBuildVdevStart(w, buf, cap, s);
}

inline uint32_t buildAwdlRxSelectionHostBuf(uint8_t *at, uint32_t cap, uint32_t radio, bool enableAwdl,
                                            bool actionOnly = false, bool moOnly = true)
{
  const uint32_t n = httBuildRxSelection(at, cap, radio);
  if (!n || !enableAwdl) return n;
  dpdetail::put32(at + 4u, dpdetail::get32(at + 4u) | (actionOnly ? kHttRxSelInfo1MgmtLen : kHttRxSelInfo1MgmtDataLen));
  dpdetail::put32(at + 4u * 3u, moOnly ? kHttRxSelFlags1ActionMoOnly : kHttRxSelFlags1ActionAll);
  if (!actionOnly) {
    dpdetail::put32(at + 4u * 5u, dpdetail::get32(at + 4u * 5u) | kHttRxSelFlags3MoData);
  }
  dpdetail::put32(at + 4u * kHttSelWordInfo2, actionOnly ? kHttRxSelInfo2LogMgmt : kHttRxSelInfo2LogMgmtData);
  return n;
}

inline uint32_t buildAwdlRxSelectionMonStatus(uint8_t *at, uint32_t cap, uint32_t radio, bool enableAwdl,
                                              bool actionOnly = false, bool moOnly = true,
                                              bool keepRxMonOnReset = true)
{
  const uint32_t bytes = kHttRxSelectionWords * 4u;
  if (!at || cap < bytes) return 0u;
  piano_awdl_memset(at, 0, bytes);
  dpdetail::put32(at + 0u,
                  kHttMsgRxRingSelectionCfg | ((radio + 1u) & 0xffu) << 8u |
                      kHttRingRxdmaMonitorStatus << 16u |
                      ((enableAwdl || keepRxMonOnReset) ? kHttRxSelRxMon : 0u));
  dpdetail::put32(at + 4u,
                  (kRxBufferBytes & 0xffffu) |
                      (enableAwdl ? (actionOnly ? kHttRxSelInfo1MgmtLen : kHttRxSelInfo1MgmtDataLen) : 0u));
  dpdetail::put32(at + 4u * 3u, enableAwdl ? (moOnly ? kHttRxSelFlags1ActionMoOnly : kHttRxSelFlags1ActionAll) : 0u);
  dpdetail::put32(at + 4u * 5u, (enableAwdl && !actionOnly) ? kHttRxSelFlags3MoData : 0u);
  dpdetail::put32(at + 4u * 6u, enableAwdl ? kHttRxSelMonStatusTlvs : 0u);
  dpdetail::put32(at + 4u * kHttSelWordInfo2,
                  enableAwdl ? (actionOnly ? kHttRxSelInfo2LogMgmt : kHttRxSelInfo2LogMgmtData) : 0u);
  dpdetail::put32(at + 4u * kHttSelWordInfo3, enableAwdl ? kHttRxSelInfo3PktTlvOff1 : 0u);
  return bytes;
}

struct ReinjectDedup {
  struct Slot {
    uint64_t tsMs = 0;
    uint16_t peerId = 0;
    uint16_t seq = 0;
    uint8_t tid = 0;
    uint8_t valid = 0;
  };
  Slot slots[kReinjectDedupSlots];
  uint32_t cursor = 0;

  void reset() { *this = ReinjectDedup{}; }

  bool isDuplicate(uint16_t peerId, uint8_t tid, uint16_t seq, uint64_t nowMs)
  {
    for (uint32_t i = 0u; i < kReinjectDedupSlots; ++i) {
      const Slot &e = slots[i];
      if (e.valid && e.peerId == peerId && e.tid == tid && e.seq == seq &&
          nowMs >= e.tsMs && (nowMs - e.tsMs) < kReinjectDedupWindowMs) {
        return true;
      }
    }
    Slot &w = slots[cursor % kReinjectDedupSlots];
    ++cursor;
    w.tsMs = nowMs;
    w.peerId = peerId;
    w.tid = tid;
    w.seq = seq;
    w.valid = 1u;
    return false;
  }
};

struct MonitorVdevEngine {
  struct Action {
    enum class Kind : uint8_t {
      kNone = 0,
      kSendVdevCreate = 1,
      kSendVdevStart = 2,
      kSendVdevUp = 3,
      kSendHttCfg = 4,
      kSendVdevStop = 5,
      kSendVdevDown = 6,
      kSendVdevDelete = 7,
    };
    Kind kind = Kind::kNone;
    uint32_t freqMhz = 0;
    uint8_t radio = 0;
    bool isMonStatus = false;
    bool enableAwdl = false;
    bool actionOnly = false;
  };

  MonState state = MonState::kOff;
  uint8_t monMac[6] = {};
  bool macReady = false;
  bool skipVdev = false;  // WCN7860 HTT-only RX filter mode (no HT20 WMI_VDEV_TYPE_MONITOR that throttles en0)
  bool actionOnly = false; // When true, enables HTT 0x0c flags1=0x7e00 ACTION-only (no MO_DATA) during HWDP vdev 3
  bool vdevCreated = false;
  bool vdevStarted = false;
  bool vdevUp = false;
  bool httEnabled = false;
  bool cmdInFlight = false;
  bool triedFallback = false;
  bool teardownToFail = false;

  uint32_t activeFreqMhz = 0;
  uint64_t settleUntilMs = 0;
  uint64_t cmdSentAtMs = 0;

  uint32_t creates = 0;
  uint32_t starts = 0;
  uint32_t startFails = 0;
  uint32_t fallbacks = 0;
  uint32_t deletes = 0;
  uint32_t lastStartStatus = 0;
  uint32_t httCfgSent = 0;
  uint32_t httRestoreSent = 0;
  uint32_t errEntries = 0;
  uint32_t errLinks = 0;
  uint32_t errBufs = 0;
  uint32_t errDrops = 0;
  uint32_t reinjectOk = 0;
  uint32_t reinjectDup = 0;
  uint32_t rawToAwdl = 0;
  uint32_t sw2wbmReturned = 0;
  uint32_t sw2wbmFull = 0;

  void reset() { *this = MonitorVdevEngine{}; }

  bool configure(const uint8_t primaryMac[6])
  {
    if (!deriveP2pMac(primaryMac, 2u, monMac)) {
      macReady = false;
      return false;
    }
    macReady = true;
    return true;
  }

  bool isActive() const { return state != MonState::kOff && state != MonState::kFailed; }
  bool ownsErrDst() const { return (vdevCreated && (vdevUp || httEnabled)) || (skipVdev && httEnabled); }

  void forceOff()
  {
    state = MonState::kOff;
    vdevCreated = false;
    vdevStarted = false;
    vdevUp = false;
    httEnabled = false;
    actionOnly = false;
    cmdInFlight = false;
    triedFallback = false;
    teardownToFail = false;
    activeFreqMhz = 0u;
    settleUntilMs = 0u;
    cmdSentAtMs = 0u;
  }

  bool onVdevStartResp(uint32_t vdevId, uint32_t status, uint64_t nowMs)
  {
    if (vdevId != kMonVdevId) return false;
    if (state != MonState::kStartPending) return true;
    cmdInFlight = false;
    lastStartStatus = status;
    if (status == kWmiVdevStartOk) {
      vdevStarted = true;
      state = MonState::kUpPending;
      return true;
    }
    ++startFails;
    if (!triedFallback && activeFreqMhz != kMonFallbackFreqMhz) {
      triedFallback = true;
      ++fallbacks;
      activeFreqMhz = kMonFallbackFreqMhz;
      cmdSentAtMs = nowMs;
      state = MonState::kStartPending;
      return true;
    }
    teardownToFail = true;
    state = MonState::kDeletePending;
    return true;
  }

  bool onVdevStopped(uint32_t vdevId)
  {
    if (vdevId != kMonVdevId) return false;
    if (state == MonState::kStopPending) {
      cmdInFlight = false;
      vdevStarted = false;
      state = vdevUp ? MonState::kDownPending : MonState::kDeletePending;
    }
    return true;
  }

  bool onVdevDeleteResp(uint32_t vdevId)
  {
    if (vdevId != kMonVdevId) return false;
    const bool toFail = teardownToFail;
    forceOff();
    if (toFail) state = MonState::kFailed;
    return true;
  }

  PIANO_AWDL_ENG_NOINLINE Action step(bool wantEnable, bool urgentTeardown, uint32_t prefFreqMhz, uint64_t nowMs,
                                      bool wantActionOnly = false)
  {
    Action act;
    if (state == MonState::kFailed) {
      if (!wantEnable) state = MonState::kOff;
      return act;
    }
    if (!wantEnable || urgentTeardown) {
      if (state == MonState::kOff) return act;
      if (httEnabled && state < MonState::kHttRestoreHost0) {
        cmdInFlight = false;
        state = MonState::kHttRestoreHost0;
      } else if (!httEnabled && state < MonState::kStopPending) {
        cmdInFlight = false;
        if (vdevStarted) state = MonState::kStopPending;
        else if (vdevUp) state = MonState::kDownPending;
        else if (vdevCreated) state = MonState::kDeletePending;
        else {
          forceOff();
          return act;
        }
      }
    }

    const uint32_t timeoutMs = urgentTeardown ? kMonUrgentTimeoutMs : kMonCmdTimeoutMs;
    switch (state) {
    case MonState::kOff:
      if (!wantEnable || urgentTeardown || (!skipVdev && !macReady)) return act;
      triedFallback = false;
      teardownToFail = false;
      actionOnly = wantActionOnly;
      activeFreqMhz = prefFreqMhz ? prefFreqMhz : kMonFallbackFreqMhz;
      if (skipVdev) {
        state = MonState::kHttCfgHost0;
        act = {Action::Kind::kSendHttCfg, 0u, 0u, false, true, actionOnly};
        return act;
      }
      state = MonState::kCreatePending;
      act.kind = Action::Kind::kSendVdevCreate;
      return act;
    case MonState::kCreatePending:
      act.kind = Action::Kind::kSendVdevCreate;
      return act;
    case MonState::kVdevSettle:
      if (nowMs < settleUntilMs) return act;
      state = MonState::kStartPending;
      cmdInFlight = false;
      act.kind = Action::Kind::kSendVdevStart;
      act.freqMhz = activeFreqMhz ? activeFreqMhz : kMonFallbackFreqMhz;
      return act;
    case MonState::kStartPending:
      if (!cmdInFlight) {
        act.kind = Action::Kind::kSendVdevStart;
        act.freqMhz = activeFreqMhz ? activeFreqMhz : kMonFallbackFreqMhz;
        return act;
      }
      if (nowMs >= cmdSentAtMs + kMonCmdTimeoutMs) {
        cmdInFlight = false;
        ++startFails;
        if (!triedFallback && activeFreqMhz != kMonFallbackFreqMhz) {
          triedFallback = true;
          ++fallbacks;
          activeFreqMhz = kMonFallbackFreqMhz;
          act.kind = Action::Kind::kSendVdevStart;
          act.freqMhz = activeFreqMhz;
          return act;
        }
        teardownToFail = true;
        state = MonState::kDeletePending;
        act.kind = Action::Kind::kSendVdevDelete;
      }
      return act;
    case MonState::kUpPending:
      act.kind = Action::Kind::kSendVdevUp;
      return act;
    case MonState::kHttCfgHost0:
      act = {Action::Kind::kSendHttCfg, 0u, 0u, false, true, actionOnly};
      return act;
    case MonState::kHttCfgHost1:
      act = {Action::Kind::kSendHttCfg, 0u, 1u, false, true, actionOnly};
      return act;
    case MonState::kHttCfgMon0:
      act = {Action::Kind::kSendHttCfg, 0u, 0u, true, true, actionOnly};
      return act;
    case MonState::kHttCfgMon1:
      act = {Action::Kind::kSendHttCfg, 0u, 1u, true, true, actionOnly};
      return act;
    case MonState::kActive:
      if (skipVdev && wantEnable && !urgentTeardown && actionOnly != wantActionOnly) {
        actionOnly = wantActionOnly;
        state = MonState::kHttCfgHost0;
        act = {Action::Kind::kSendHttCfg, 0u, 0u, false, true, actionOnly};
      }
      return act;
    case MonState::kHttRestoreHost0:
      act = {Action::Kind::kSendHttCfg, 0u, 0u, false, false, false};
      return act;
    case MonState::kHttRestoreHost1:
      act = {Action::Kind::kSendHttCfg, 0u, 1u, false, false, false};
      return act;
    case MonState::kHttRestoreMon0:
      act = {Action::Kind::kSendHttCfg, 0u, 0u, true, false, false};
      return act;
    case MonState::kHttRestoreMon1:
      act = {Action::Kind::kSendHttCfg, 0u, 1u, true, false, false};
      return act;
    case MonState::kStopPending:
      if (!vdevStarted) {
        state = vdevUp ? MonState::kDownPending : MonState::kDeletePending;
        act.kind = vdevUp ? Action::Kind::kSendVdevDown : Action::Kind::kSendVdevDelete;
        return act;
      }
      if (!cmdInFlight) {
        act.kind = Action::Kind::kSendVdevStop;
        return act;
      }
      if (nowMs >= cmdSentAtMs + timeoutMs) {
        cmdInFlight = false;
        vdevStarted = false;
        state = vdevUp ? MonState::kDownPending : MonState::kDeletePending;
        act.kind = vdevUp ? Action::Kind::kSendVdevDown : Action::Kind::kSendVdevDelete;
      }
      return act;
    case MonState::kDownPending:
      if (!vdevUp) {
        state = vdevCreated ? MonState::kDeletePending : MonState::kOff;
        if (state == MonState::kDeletePending) act.kind = Action::Kind::kSendVdevDelete;
        return act;
      }
      act.kind = Action::Kind::kSendVdevDown;
      return act;
    case MonState::kDeletePending:
      if (!vdevCreated) {
        const bool toFail = teardownToFail;
        forceOff();
        if (toFail) state = MonState::kFailed;
        return act;
      }
      act.kind = Action::Kind::kSendVdevDelete;
      return act;
    case MonState::kDeleting:
      if (nowMs >= cmdSentAtMs + timeoutMs) {
        const bool toFail = teardownToFail;
        forceOff();
        if (toFail) state = MonState::kFailed;
      }
      return act;
    case MonState::kFailed:
    default:
      return act;
    }
  }

  void onCommandSent(const Action &act, uint64_t nowMs)
  {
    switch (act.kind) {
    case Action::Kind::kSendVdevCreate:
      vdevCreated = true;
      ++creates;
      settleUntilMs = nowMs + kMonSettleMs;
      state = MonState::kVdevSettle;
      break;
    case Action::Kind::kSendVdevStart:
      cmdInFlight = true;
      cmdSentAtMs = nowMs;
      ++starts;
      break;
    case Action::Kind::kSendVdevUp:
      vdevUp = true;
      state = MonState::kHttCfgHost0;
      break;
    case Action::Kind::kSendHttCfg:
      if (act.enableAwdl) {
        httEnabled = true;
        ++httCfgSent;
        if (state == MonState::kHttCfgHost0) state = MonState::kHttCfgHost1;
        else if (state == MonState::kHttCfgHost1) state = MonState::kHttCfgMon0;
        else if (state == MonState::kHttCfgMon0) state = MonState::kHttCfgMon1;
        else if (state == MonState::kHttCfgMon1) state = MonState::kActive;
      } else {
        ++httRestoreSent;
        if (state == MonState::kHttRestoreHost0) state = MonState::kHttRestoreHost1;
        else if (state == MonState::kHttRestoreHost1) state = MonState::kHttRestoreMon0;
        else if (state == MonState::kHttRestoreMon0) state = MonState::kHttRestoreMon1;
        else if (state == MonState::kHttRestoreMon1) {
          httEnabled = false;
          state = vdevStarted ? MonState::kStopPending
                              : (vdevUp ? MonState::kDownPending
                                        : (vdevCreated ? MonState::kDeletePending : MonState::kOff));
        }
      }
      break;
    case Action::Kind::kSendVdevStop:
      cmdInFlight = true;
      cmdSentAtMs = nowMs;
      break;
    case Action::Kind::kSendVdevDown:
      vdevUp = false;
      state = MonState::kDeletePending;
      break;
    case Action::Kind::kSendVdevDelete:
      cmdInFlight = true;
      cmdSentAtMs = nowMs;
      ++deletes;
      state = MonState::kDeleting;
      break;
    case Action::Kind::kNone:
    default:
      break;
    }
  }

  void onCommandFailed(const Action &act, uint64_t nowMs)
  {
    cmdInFlight = false;
    (void)nowMs;
    if (act.kind == Action::Kind::kSendVdevCreate || act.kind == Action::Kind::kSendVdevStart ||
        act.kind == Action::Kind::kSendVdevUp) {
      teardownToFail = true;
      if (vdevUp) state = MonState::kDownPending;
      else if (vdevCreated) state = MonState::kDeletePending;
      else state = MonState::kFailed;
      return;
    }
    if (act.kind == Action::Kind::kSendHttCfg) {
      if (act.enableAwdl) {
        teardownToFail = true;
        state = httEnabled ? MonState::kHttRestoreHost0
                           : (vdevStarted ? MonState::kStopPending : MonState::kDeletePending);
      } else {
        if (state == MonState::kHttRestoreHost0) state = MonState::kHttRestoreHost1;
        else if (state == MonState::kHttRestoreHost1) state = MonState::kHttRestoreMon0;
        else if (state == MonState::kHttRestoreMon0) state = MonState::kHttRestoreMon1;
        else {
          httEnabled = false;
          state = vdevStarted ? MonState::kStopPending : (vdevUp ? MonState::kDownPending : MonState::kDeletePending);
        }
      }
      return;
    }
    if (act.kind == Action::Kind::kSendVdevStop) {
      vdevStarted = false;
      state = vdevUp ? MonState::kDownPending : MonState::kDeletePending;
    } else if (act.kind == Action::Kind::kSendVdevDown) {
      vdevUp = false;
      state = MonState::kDeletePending;
    } else if (act.kind == Action::Kind::kSendVdevDelete) {
      const bool toFail = teardownToFail;
      forceOff();
      if (toFail) state = MonState::kFailed;
    }
  }
};

inline bool sw2wbmPlan(CeRing &r, Arena &arena)
{
  uint64_t tpBus = 0u;
  uint8_t *tp = arenaAlloc(arena, 4u, &tpBus);
  if (!tp) return false;
  uint32_t index = 0u;
  return dpdetail::plan(r, arena, kSw2WbmEntries, kSw2WbmEntryWords, kSw2WbmR0, kSw2WbmR2, 0u,
                        tp, tpBus, index);
}

inline void sw2wbmProgram(Dp &dp, const ChipIo &io, CeRing &r)
{
  dpdetail::program(dp, io, r, true, false);
}

inline bool sw2wbmReturnLinkDesc(Dp &dp, const ChipIo &io, CeRing &r, uint64_t paddr, uint32_t cookie)
{
  if (!r.va || !r.entries || !paddr) return false;
  const uint32_t theirs = dpdetail::slotOf(r, dpdetail::load(r.theirs));
  const uint32_t next = (r.ours + 1u) % r.entries;
  if (next == theirs) return false;
  uint8_t *e = r.va + r.ours * r.words * 4u;
  dpdetail::put32(e + 0u, uint32_t(paddr & 0xffffffffu));
  dpdetail::put32(e + 4u, uint32_t((paddr >> 32u) & 0xffu) | (kDpRbmIdleDescDev0 << 8u) |
                              ((cookie & 0xfffffu) << 12u));
  dpdetail::put32(e + 8u, kWbmRelInfo0SwIdleMsduLink);
  for (uint32_t w = 3u; w < 8u; ++w) dpdetail::put32(e + w * 4u, 0u);
  r.ours = next;
  dmaWmb();
  dpdetail::write(dp, io, r.r2, r.ours * r.words);
  return true;
}

template <class DeliverEth, class OnRaw>
inline PIANO_AWDL_ENG_NOINLINE uint32_t drainMonitorErrDst(Dp &dp, HttRx &rx, const ChipIo &io,
                                                            CeRing &sw2wbm, MonitorVdevEngine &mon,
                                                            ReinjectDedup &dedup, uint64_t nowMs,
                                                            DeliverEth deliverEth, OnRaw onRaw)
{
  HttRing &errors = rx.ring[kHttErrDst];
  if (!errors.announced || !errors.va || !errors.entries || !dp.linkVa) return 0u;
  const uint32_t head = httdetail::slotOf(errors, dpdetail::load(errors.head));
  uint32_t processed = 0u;
  bool moved = false;

  while (errors.ours != head && processed < kMonMaxErrDrain) {
    const uint8_t *ent = errors.va + errors.ours * errors.entryWords * 4u;
    uint64_t curPaddr = dpdetail::addrOf(ent);
    uint32_t curCookie = dpdetail::cookieOf(ent);
    const uint32_t info1 = dpdetail::get32(ent + 24u);
    const uint32_t pushReason = info1 & 0x3u;
    const uint32_t rxdmaErr = (info1 >> 2u) & 0x1fu;
    const uint16_t mpduSeq = uint16_t((info1 >> 19u) & 0xfffu);
    const bool dropMpdu = (pushReason == 0u) &&
                          (rxdmaErr == kRxdmaEcodeOverflow || rxdmaErr == kRxdmaEcodeMpduLen ||
                           rxdmaErr == kRxdmaEcodeFlushReq);

    errors.ours = (errors.ours + 1u) % errors.entries;
    moved = true;
    ++processed;
    ++mon.errEntries;
    ++rx.errorsSeen;
    if (dropMpdu) ++mon.errDrops;

    uint32_t hops = 0u;
    while (curPaddr && curCookie < dp.linkDescs &&
           curPaddr == dp.linkBus + uint64_t(curCookie) * kDpLinkDescBytes &&
           hops < kMonMaxLinkChain) {
      ++hops;
      ++mon.errLinks;
      const uint8_t *link = dp.linkVa + uint64_t(curCookie) * kDpLinkDescBytes;
      const uint64_t nextPaddr = dpdetail::addrOf(link + 4u);
      const uint32_t nextCookie = dpdetail::cookieOf(link + 4u);

      for (uint32_t m = 0u; m < kDpMsdusPerLink; ++m) {
        const uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
        const uint64_t bufBus = dpdetail::addrOf(info);
        if (!bufBus) break;
        const uint32_t bufCookie = dpdetail::cookieOf(info);
        const uint32_t msduInfo0 = dpdetail::get32(info + 8u);
        ++mon.errBufs;
        if (bufCookie + 1u >= kRxRefillEntries || bufBus != rx.refillBus[bufCookie] || !rx.refillVa[bufCookie]) {
          continue;
        }
        if (!dropMpdu) {
          const uint8_t *va = rx.refillVa[bufCookie];
          const uint32_t info5 = dpdetail::get16(va + kRxDescInfo5);
          const uint32_t info10 = dpdetail::get32(va + kRxDescInfo10);
          const uint32_t info11 = dpdetail::get32(va + kRxDescInfo11);
          const uint32_t info13 = dpdetail::get32(va + kRxDescInfo13);
          const uint32_t info14 = dpdetail::get32(va + kRxDescInfo14);
          const uint32_t decap = (info11 >> kRxDescDecapShift) & kRxDescDecapMask;

          if (decap == kRxDecapEthernet && (info14 & kRxDescMsduDone)) {
            bool dup = false;
            if (!(info13 & kRxDescMcbc)) {
              const uint16_t peerId = uint16_t(dpdetail::get16(va + kRxDescPeerId));
              const uint8_t tid = uint8_t((dpdetail::get32(va + kRxDescMpduInfo2) >> kRxDescTidShift) & kRxDescTidMask);
              dup = dedup.isDuplicate(peerId, tid, mpduSeq, nowMs);
            }
            if (dup) {
              ++mon.reinjectDup;
            } else if (dpdetail::deliverBuffer(dp, va, (info5 & kRxDescFirstMsdu) != 0u,
                                               (info5 & kRxDescLastMsdu) != 0u, false, deliverEth)) {
              ++mon.reinjectOk;
            }
          } else if ((decap == kRxDecapRaw || decap == kRxDecapNativeWifi) && !(info13 & kRxDescFcsErrBit)) {
            const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
            uint32_t len = info10 & kRxDescMsduLenMask;
            if (!len) len = (msduInfo0 >> kDpMsduLenShift) & kDpMsduLenMask;
            if (len >= kDot11HeaderBytes && kRxDescBytes + pad + len <= kRxBufferBytes) {
              if (decap == kRxDecapRaw && len > 4u) len -= 4u;
              if (len >= kDot11HeaderBytes) {
                const uint8_t *rf = va + kRxDescBytes + pad;
                onRaw(rf, len);
                ++mon.rawToAwdl;
              }
            }
          }
        }
        (void)httRefillReturn(rx, bufCookie, bufBus);
      }

      if (sw2wbmReturnLinkDesc(dp, io, sw2wbm, curPaddr, curCookie)) ++mon.sw2wbmReturned;
      else ++mon.sw2wbmFull;

      curPaddr = nextPaddr;
      curCookie = nextCookie;
    }
  }

  if (rx.returnCount) (void)httRefillFlush(rx);
  if (moved) {
    dmaMb();
    httdetail::store(errors.tail, errors.ours * errors.entryWords);
  }
  return processed;
}

inline uint32_t buildAwdlMgmtTx(WmiWriter &w, uint8_t *buf, uint32_t cap, uint32_t vdevId,
                                uint32_t descId, uint32_t freqMhz, uint64_t busAddr,
                                const uint8_t *frame, uint32_t frameBytes)
{
  if (!frame || frameBytes < 30u || !busAddr) return 0u;
  MgmtTx tx;
  tx.vdevId = vdevId;
  tx.descId = descId;
  tx.freq = freqMhz;
  tx.bus = busAddr;
  tx.frame = frame;
  tx.bytes = frameBytes;
  return assocBuildMgmtTx(w, buf, cap, tx);
}

// ---- P2P Time-Sliced ROC Engine (vdev 1) ----
struct P2pRocEngine {
  struct Action {
    enum class Kind : uint8_t {
      kNone = 0,
      kSendVdevCreate = 1,
      kSendRocStart = 2,
      kSendRocStop = 3,
      kSendPsfTx = 4,
      kSendVdevDelete = 5,
      kSendUserTx = 6,
      kSendMifTx = 7,
    };
    Kind kind = Kind::kNone;
    uint32_t freqMhz = 0;
    uint32_t dwellMs = 0;
    uint32_t scanId = 0;
    uint32_t descId = 0;
    uint32_t userSeq = 0;
    uint16_t dot11Seq = 0;
    uint16_t txCounter = 0;
    uint16_t awSeq = 0;
    uint8_t channel = 0;
    uint8_t socialIdx = 0;
    uint8_t flagProfile = kRocProfileFull;
    PreemptReason stopReason = PreemptReason::kNone;
    bool stopIsTimeout = false;
  };

  struct TickContext {
    uint32_t wantedMode = kModeOff;
    bool staAssociated = false;
    bool hasTxBuf = false;
    bool hasUserTx = false;
    bool discoveryBoost = false;
    bool hasActivePeers = false;
    bool escalated = false;
    bool staHighThroughput = false;
    bool staBulkTransfer = false;
    uint8_t rxSocialMask = kAllSocialMask;
    uint8_t txSocialMask = 0u;
    uint8_t staSocialIdx = 0xffu;
    uint8_t syncDueKind = NW_AWDL_SYNC_NONE;
    PreemptReason preempt = PreemptReason::kNone;
    uint32_t userTxFreq = 0u;
    uint32_t userTxSeq = 0u;
    uint32_t protoSlotFreqMhz = 0u;
    uint32_t slotDwellMs = 0u;
    uint64_t nowMs = 0;
  };

  RocState state = RocState::kDisabled;
  bool macReady = false;
  bool teardownWanted = false;
  bool urgentTeardown = false;
  bool psfSentThisRoc = false;
  bool txInFlight = false;
  bool lastStaAssoc = false;

  uint8_t p2pMac[6] = {};
  uint8_t socialCursor = 0;
  uint8_t activeSocialIdx = 0;
  uint8_t preferredSocialIdx = 0xffu;
  uint8_t rocFlagProfile = kRocProfileFull;
  uint8_t consecStartFails = 0;
  uint8_t lastSubtype = 0;
  uint8_t lastTlvCount = 0;
  uint8_t lastSa[6] = {};

  uint16_t dot11Seq = 1u;
  uint16_t txCounter = 1u;
  uint16_t awSeq = 0u;

  uint32_t dwellMs = kDefaultDwellMs;
  uint32_t activeDwellMs = kDefaultDwellMs;
  uint32_t lastPacingGapMs = NW_AWDL_ROC_DISCOVERY_GAP_MS;
  uint32_t activeFreqMhz = 0;
  uint32_t currentScanId = 0;
  uint32_t scanSeq = 0;
  uint32_t txSeq = 0;
  uint32_t lastTxDescId = 0;
  uint32_t activeUserTxDescId = 0;
  uint32_t activeUserTxSeq = 0;

  uint64_t vdevSettleUntilMs = 0;
  uint64_t nextRocAtMs = 0;
  uint64_t rocDeadlineMs = 0;
  uint64_t stopSentAtMs = 0;
  uint64_t deleteSentAtMs = 0;
  uint64_t lastPsfTxMs = 0;
  uint64_t lastMifTxMs = 0;
  uint64_t lastCh6RocMs = 0;
  uint64_t txSentAtMs = 0;
  uint32_t maxTxInFlight = 1u;
  uint32_t txInFlightCount = 0u;
  uint64_t preferredUntilMs = 0;

  uint32_t vdevCreates = 0;
  uint32_t vdevDeletes = 0;
  uint32_t vdevDeleteResp = 0;
  uint32_t vdevDeleteTimeouts = 0;
  uint32_t rocStarts = 0;
  uint32_t rocOnChan = 0;
  uint32_t rocCompleted = 0;
  uint32_t rocStopsSent = 0;
  uint32_t rocPreempted = 0;
  uint32_t rocFwPreempted = 0;
  uint32_t rocStartFailed = 0;
  uint32_t rocProfileFallbacks = 0;
  uint32_t rocTimeouts = 0;
  uint32_t staleScanEvents = 0;
  uint32_t cmdFailures = 0;
  uint32_t quiesceTimeouts = 0;
  uint32_t ch6Throttled = 0;
  uint32_t txSent = 0;
  uint32_t txAcked = 0;
  uint32_t txFailed = 0;
  uint32_t txTimeouts = 0;

  void reset() { *this = P2pRocEngine{}; }

  bool configure(const uint8_t primaryMac[6], uint32_t reqDwellMs = kDefaultDwellMs)
  {
    if (!deriveP2pMac(primaryMac, 1u, p2pMac)) {
      macReady = false;
      return false;
    }
    dwellMs = (reqDwellMs < kMinDwellMs) ? kMinDwellMs : (reqDwellMs > kMaxDwellMs ? kMaxDwellMs : reqDwellMs);
    macReady = true;
    return true;
  }

  void setDirectMac(const uint8_t mac[6], uint32_t reqDwellMs = kDefaultDwellMs)
  {
    if (!mac || !wmiMacUsable(mac)) return;
    piano_awdl_memcpy(p2pMac, mac, 6u);
    dwellMs = (reqDwellMs < kMinDwellMs) ? kMinDwellMs : (reqDwellMs > kMaxDwellMs ? kMaxDwellMs : reqDwellMs);
    macReady = true;
  }

  bool isActive() const { return state != RocState::kDisabled; }
  bool isRocActive() const
  {
    return state == RocState::kRocStarting || state == RocState::kRocOnChannel || state == RocState::kRocStopping;
  }

  uint32_t nextDescId() const { return kTxDescBase | ((txSeq + 1u) & kTxDescSeqMask); }

  void clearRocState()
  {
    currentScanId = 0u;
    activeFreqMhz = 0u;
    psfSentThisRoc = false;
  }

  void forceDisabled()
  {
    state = RocState::kDisabled;
    teardownWanted = false;
    urgentTeardown = false;
    txInFlight = false;
    txInFlightCount = 0u;
    lastTxDescId = 0u;
    activeUserTxDescId = 0u;
    activeUserTxSeq = 0u;
    clearRocState();
  }

  uint8_t peekSocialIndex(uint8_t mask, uint8_t staIdx, uint8_t txNeedIdx, uint8_t protoSlotIdx,
                          uint64_t nowMs, bool *throttledCh6 = nullptr) const
  {
    const uint8_t avail = mask & kAllSocialMask;
    if (avail == 0u) return 0xffu;
    if (txNeedIdx < 3u && (avail & uint8_t(1u << txNeedIdx)) != 0u) return txNeedIdx;

    const bool has5g = (avail & 0x06u) != 0u;
    const bool ch6Cooling = has5g && lastCh6RocMs > 0u && nowMs >= lastCh6RocMs &&
                            (nowMs - lastCh6RocMs) < NW_AWDL_ROC_CH6_MIN_GAP_MS;
    const uint8_t effMask = ch6Cooling ? uint8_t(avail & ~0x01u) : avail;
    if (ch6Cooling && (avail & 0x01u) != 0u && throttledCh6) *throttledCh6 = true;

    if (protoSlotIdx < 3u && (effMask & uint8_t(1u << protoSlotIdx)) != 0u) return protoSlotIdx;
    if (preferredSocialIdx < 3u && nowMs < preferredUntilMs &&
        (effMask & uint8_t(1u << preferredSocialIdx)) != 0u) {
      return preferredSocialIdx;
    }
    if (scanSeq == 0u && staIdx < 3u && (effMask & uint8_t(1u << staIdx)) != 0u) return staIdx;
    for (uint8_t step = 0u; step < 3u; ++step) {
      const uint8_t idx = uint8_t((socialCursor + step) % 3u);
      if ((effMask & uint8_t(1u << idx)) != 0u) return idx;
    }
    return 0xffu;
  }

  uint32_t computeGapMs(const TickContext &ctx, uint8_t socialIdx) const
  {
    nw_awdl_roc_pacing_input in = {};
    in.sta_associated = ctx.staAssociated;
    in.sta_high_throughput = ctx.staHighThroughput;
    in.sta_bulk_transfer = ctx.staBulkTransfer;
    in.discovery_boost = ctx.discoveryBoost;
    in.has_pending_tx = ctx.hasUserTx;
    in.has_active_peers = ctx.hasActivePeers;
    in.escalated = ctx.escalated;
    in.same_channel_as_sta = (socialIdx < 3u && ctx.staSocialIdx == socialIdx);
    in.slot_dwell_ms = ctx.slotDwellMs;
    return nw_awdl_compute_roc_pacing(&in).gap_ms;
  }

  Action makeStopAction(PreemptReason why, bool timedOut) const
  {
    Action a;
    a.kind = Action::Kind::kSendRocStop;
    a.scanId = currentScanId;
    a.stopReason = why;
    a.stopIsTimeout = timedOut;
    return a;
  }

  PIANO_AWDL_ENG_NOINLINE Action step(const TickContext &ctx)
  {
    lastStaAssoc = ctx.staAssociated;
    if (!macReady) return Action{};
    if (txInFlight && ctx.nowMs >= txSentAtMs + kTxTimeoutMs) {
      txInFlight = false;
      txInFlightCount = 0u;
      activeUserTxDescId = 0u;
      activeUserTxSeq = 0u;
      ++txTimeouts;
    }

    const bool wantStop = (ctx.wantedMode == kModeOff) || (ctx.preempt == PreemptReason::kSleepOrStop);
    if (wantStop) {
      if (state == RocState::kDisabled) return Action{};
      teardownWanted = true;
      if (ctx.preempt == PreemptReason::kSleepOrStop) urgentTeardown = true;
      if (state == RocState::kCreatePending) {
        forceDisabled();
        return Action{};
      }
      if (state == RocState::kVdevSettle || state == RocState::kReadyIdle) {
        state = RocState::kDeletePending;
      } else if (state == RocState::kRocStarting || state == RocState::kRocOnChannel) {
        return makeStopAction(urgentTeardown ? PreemptReason::kSleepOrStop : PreemptReason::kModeOff, false);
      } else if (state == RocState::kRocStopping) {
        const uint32_t limit = urgentTeardown ? kUrgentStopTimeoutMs : kRocStopTimeoutMs;
        if (ctx.nowMs < stopSentAtMs + limit) return Action{};
        ++rocTimeouts;
        clearRocState();
        state = RocState::kDeletePending;
      }
      if (state == RocState::kDeletePending) {
        Action a;
        a.kind = Action::Kind::kSendVdevDelete;
        return a;
      }
      if (state == RocState::kDeletingVdev) {
        const uint32_t dlimit = urgentTeardown ? kUrgentDeleteTimeoutMs : kVdevDeleteTimeoutMs;
        if (ctx.nowMs >= deleteSentAtMs + dlimit) {
          ++vdevDeleteTimeouts;
          if (urgentTeardown) ++quiesceTimeouts;
          forceDisabled();
        }
      }
      return Action{};
    }

    if (state == RocState::kDeletePending) {
      Action a;
      a.kind = Action::Kind::kSendVdevDelete;
      return a;
    }
    if (state == RocState::kDeletingVdev) {
      if (ctx.nowMs >= deleteSentAtMs + kVdevDeleteTimeoutMs) {
        ++vdevDeleteTimeouts;
        forceDisabled();
      }
      return Action{};
    }
    if (state == RocState::kRocStopping) {
      if (ctx.nowMs >= stopSentAtMs + kRocStopTimeoutMs) {
        ++rocTimeouts;
        clearRocState();
        if (teardownWanted) {
          state = RocState::kDeletePending;
          Action a;
          a.kind = Action::Kind::kSendVdevDelete;
          return a;
        }
        state = RocState::kReadyIdle;
        nextRocAtMs = ctx.nowMs + (lastPacingGapMs ? lastPacingGapMs : (ctx.staAssociated ? kRocGapAssocMs : kRocGapIdleMs));
      }
      return Action{};
    }

    if (state == RocState::kDisabled) state = RocState::kCreatePending;
    if (state == RocState::kCreatePending) {
      Action a;
      a.kind = Action::Kind::kSendVdevCreate;
      return a;
    }
    if (state == RocState::kVdevSettle) {
      if (ctx.nowMs < vdevSettleUntilMs) return Action{};
      state = RocState::kReadyIdle;
    }
    if (state == RocState::kReadyIdle) {
      if (ctx.preempt != PreemptReason::kNone) {
        const uint32_t cd = (ctx.preempt == PreemptReason::kStaData) ? kPreemptStaDataCooldownMs : kPreemptCooldownMs;
        const uint64_t hold = ctx.nowMs + cd;
        if (hold > nextRocAtMs) nextRocAtMs = hold;
        return Action{};
      }
      if (ctx.nowMs < nextRocAtMs) return Action{};
      const uint8_t txNeedIdx = (ctx.wantedMode == kModeUserBridge && ctx.hasUserTx)
                                    ? socialIndexOfFreq(ctx.userTxFreq)
                                    : 0xffu;
      const uint8_t protoSlotIdx = ctx.protoSlotFreqMhz ? socialIndexOfFreq(ctx.protoSlotFreqMhz) : 0xffu;
      bool throttledCh6 = false;
      const uint8_t idx = peekSocialIndex(ctx.rxSocialMask, ctx.staSocialIdx, txNeedIdx, protoSlotIdx,
                                          ctx.nowMs, &throttledCh6);
      if (throttledCh6) ++ch6Throttled;
      if (idx >= 3u) return Action{};

      nw_awdl_roc_pacing_input pin = {};
      pin.sta_associated = ctx.staAssociated;
      pin.sta_high_throughput = ctx.staHighThroughput;
      pin.sta_bulk_transfer = ctx.staBulkTransfer;
      pin.discovery_boost = ctx.discoveryBoost;
      pin.has_pending_tx = ctx.hasUserTx;
      pin.has_active_peers = ctx.hasActivePeers;
      pin.escalated = ctx.escalated;
      pin.same_channel_as_sta = (ctx.staSocialIdx == idx);
      pin.slot_dwell_ms = ctx.slotDwellMs;
      const nw_awdl_roc_pacing_plan plan = nw_awdl_compute_roc_pacing(&pin);
      lastPacingGapMs = plan.gap_ms;

      Action a;
      a.kind = Action::Kind::kSendRocStart;
      a.freqMhz = kSocialFreqs[idx];
      a.channel = kSocialChans[idx];
      a.socialIdx = idx;
      a.dwellMs = (ctx.slotDwellMs > 0u || ctx.wantedMode == kModeUserBridge) ? plan.dwell_ms : dwellMs;
      a.scanId = kRocScanIdBase + (scanSeq & 1u);
      a.flagProfile = rocFlagProfile;
      return a;
    }
    if (state == RocState::kRocStarting || state == RocState::kRocOnChannel) {
      if (ctx.preempt != PreemptReason::kNone) return makeStopAction(ctx.preempt, false);
      if (ctx.nowMs >= rocDeadlineMs) return makeStopAction(PreemptReason::kNone, true);
      const uint32_t cap = maxTxInFlight ? maxTxInFlight : 1u;
      if (state == RocState::kRocOnChannel && ctx.hasTxBuf && txInFlightCount < cap && activeSocialIdx < 3u &&
          (ctx.txSocialMask & uint8_t(1u << activeSocialIdx)) != 0u) {
        if (ctx.wantedMode == kModeUserBridge && ctx.hasUserTx && ctx.userTxFreq == activeFreqMhz) {
          Action a;
          a.kind = Action::Kind::kSendUserTx;
          a.freqMhz = activeFreqMhz;
          a.channel = kSocialChans[activeSocialIdx];
          a.descId = nextDescId();
          a.userSeq = ctx.userTxSeq;
          return a;
        }
        if (ctx.wantedMode == kModeUserBridge || ctx.wantedMode == kModeActivePsf) {
          if (ctx.syncDueKind == NW_AWDL_SYNC_PSF) {
            Action a;
            a.kind = Action::Kind::kSendPsfTx;
            a.freqMhz = activeFreqMhz;
            a.channel = kSocialChans[activeSocialIdx];
            a.descId = nextDescId();
            a.dot11Seq = dot11Seq;
            a.txCounter = txCounter;
            a.awSeq = awSeq;
            return a;
          }
          if (ctx.syncDueKind == NW_AWDL_SYNC_MIF) {
            Action a;
            a.kind = Action::Kind::kSendMifTx;
            a.freqMhz = activeFreqMhz;
            a.channel = kSocialChans[activeSocialIdx];
            a.descId = nextDescId();
            a.dot11Seq = dot11Seq;
            a.txCounter = txCounter;
            a.awSeq = awSeq;
            return a;
          }
          if (ctx.wantedMode == kModeActivePsf && !psfSentThisRoc &&
              (lastPsfTxMs == 0u || ctx.nowMs >= lastPsfTxMs + kPsfMinIntervalMs)) {
            Action a;
            a.kind = Action::Kind::kSendPsfTx;
            a.freqMhz = activeFreqMhz;
            a.channel = kSocialChans[activeSocialIdx];
            a.descId = nextDescId();
            a.dot11Seq = dot11Seq;
            a.txCounter = txCounter;
            a.awSeq = awSeq;
            return a;
          }
        }
      }
    }
    return Action{};
  }

  void onCommandSent(const Action &act, uint64_t nowMs)
  {
    switch (act.kind) {
    case Action::Kind::kSendVdevCreate:
      state = RocState::kVdevSettle;
      vdevSettleUntilMs = nowMs + kVdevSettleMs;
      nextRocAtMs = vdevSettleUntilMs;
      teardownWanted = false;
      urgentTeardown = false;
      ++vdevCreates;
      return;
    case Action::Kind::kSendRocStart:
      state = RocState::kRocStarting;
      currentScanId = act.scanId;
      activeSocialIdx = act.socialIdx;
      socialCursor = uint8_t((act.socialIdx + 1u) % 3u);
      activeFreqMhz = act.freqMhz;
      activeDwellMs = act.dwellMs ? act.dwellMs : dwellMs;
      rocDeadlineMs = nowMs + kRocStartTimeoutMs;
      psfSentThisRoc = false;
      if (act.socialIdx == 0u) lastCh6RocMs = nowMs;
      ++scanSeq;
      ++rocStarts;
      return;
    case Action::Kind::kSendRocStop:
      state = RocState::kRocStopping;
      stopSentAtMs = nowMs;
      ++rocStopsSent;
      if (act.stopIsTimeout) ++rocTimeouts;
      if (act.stopReason != PreemptReason::kNone) ++rocPreempted;
      return;
    case Action::Kind::kSendPsfTx:
      ++txInFlightCount;
      txInFlight = true;
      lastTxDescId = act.descId;
      txSentAtMs = nowMs;
      lastPsfTxMs = nowMs;
      psfSentThisRoc = true;
      ++txSeq;
      ++txSent;
      ++dot11Seq;
      ++txCounter;
      ++awSeq;
      return;
    case Action::Kind::kSendMifTx:
      ++txInFlightCount;
      txInFlight = true;
      lastTxDescId = act.descId;
      txSentAtMs = nowMs;
      lastMifTxMs = nowMs;
      ++txSeq;
      ++txSent;
      ++dot11Seq;
      return;
    case Action::Kind::kSendUserTx:
      ++txInFlightCount;
      txInFlight = true;
      lastTxDescId = act.descId;
      activeUserTxDescId = act.descId;
      activeUserTxSeq = act.userSeq;
      txSentAtMs = nowMs;
      ++txSeq;
      ++txSent;
      return;
    case Action::Kind::kSendVdevDelete:
      state = RocState::kDeletingVdev;
      deleteSentAtMs = nowMs;
      ++vdevDeletes;
      return;
    case Action::Kind::kNone:
    default:
      return;
    }
  }

  void onCommandFailed(const Action &act, uint64_t nowMs)
  {
    ++cmdFailures;
    switch (act.kind) {
    case Action::Kind::kSendVdevCreate:
      state = RocState::kDisabled;
      return;
    case Action::Kind::kSendRocStart:
      clearRocState();
      state = RocState::kReadyIdle;
      nextRocAtMs = nowMs + (lastPacingGapMs ? lastPacingGapMs : (lastStaAssoc ? kRocGapAssocMs : kRocGapIdleMs));
      return;
    case Action::Kind::kSendRocStop:
      clearRocState();
      state = teardownWanted ? RocState::kDeletePending : RocState::kReadyIdle;
      nextRocAtMs = nowMs + kRocGapIdleMs;
      return;
    case Action::Kind::kSendPsfTx:
    case Action::Kind::kSendMifTx:
    case Action::Kind::kSendUserTx:
      ++txFailed;
      if (act.kind == Action::Kind::kSendPsfTx) psfSentThisRoc = true;
      return;
    case Action::Kind::kSendVdevDelete:
      if (urgentTeardown) ++quiesceTimeouts;
      forceDisabled();
      return;
    case Action::Kind::kNone:
    default:
      return;
    }
  }

  bool onScanEvent(const WmiScanEvent &ev, uint64_t nowMs)
  {
    if (!isActive() || (ev.scanId != kRocScanIdBase && ev.scanId != kRocScanIdBase + 1u)) return false;
    if (!isRocActive() || ev.scanId != currentScanId) {
      ++staleScanEvents;
      return true;
    }
    if ((ev.type & kWmiScanEvForeignChannel) != 0u && state == RocState::kRocStarting) {
      state = RocState::kRocOnChannel;
      rocDeadlineMs = nowMs + (activeDwellMs ? activeDwellMs : dwellMs) + kRocFwGraceMs;
      consecStartFails = 0u;
      ++rocOnChan;
    }
    if ((ev.type & (kWmiScanEvCompleted | kWmiScanEvDequeued | kWmiScanEvStartFailed | kWmiScanEvPreempted)) != 0u) {
      if ((ev.type & kWmiScanEvPreempted) != 0u || ev.reason == kWmiScanReasonPreempted) {
        ++rocFwPreempted;
        consecStartFails = 0u;
      } else if ((ev.type & kWmiScanEvStartFailed) != 0u) {
        ++rocStartFailed;
        if (++consecStartFails >= 2u && rocFlagProfile < kRocProfileLegacy) {
          ++rocFlagProfile;
          ++rocProfileFallbacks;
          consecStartFails = 0u;
        }
      } else {
        ++rocCompleted;
        consecStartFails = 0u;
      }
      clearRocState();
      if (teardownWanted) {
        state = RocState::kDeletePending;
      } else {
        state = RocState::kReadyIdle;
        nextRocAtMs = nowMs + (lastPacingGapMs ? lastPacingGapMs : (lastStaAssoc ? kRocGapAssocMs : kRocGapIdleMs));
      }
    }
    return true;
  }

  bool onVdevDeleteResp(uint32_t vdevId)
  {
    if (!isActive() || vdevId != kAwdlVdevId) return false;
    ++vdevDeleteResp;
    if (state == RocState::kDeletingVdev || state == RocState::kDeletePending) forceDisabled();
    return true;
  }

  bool onMgmtTxComplete(const MgmtTxComplete &c)
  {
    if (!isActive() || (c.descId & kTxDescMask) != kTxDescBase) return false;
    if (c.status == kWmiMgmtTxStatusOk) ++txAcked;
    else ++txFailed;
    if (txInFlightCount > 0u) --txInFlightCount;
    if (c.descId == lastTxDescId && txInFlightCount == 0u) txInFlight = false;
    else txInFlight = (txInFlightCount > 0u);
    return true;
  }
};

// ---- Phase 2B: WCN7860 Native TCL/REO HWDP VHT80 2x2 State Machine (Clean-Room) ----
enum class AwdlTxRoute : uint8_t {
  kMgmtTx = 0,
  kHwdpTclBank1 = 1,
};

// Pitfall 3 guard: multicast/broadcast (including IPv6 mDNS multicast) MUST bypass TCL ADDRX_EN
// and take WMI_MGMT_TX so discovery/AirDrop handshake never hits an AST lookup black hole.
inline AwdlTxRoute awdlRouteTxFrame(const uint8_t *eth, uint32_t len, bool hwdpActive, bool peerReady)
{
  if (!eth || len < 14u) return AwdlTxRoute::kMgmtTx;
  if ((eth[0] & 0x01u) != 0u) return AwdlTxRoute::kMgmtTx;
  if (!hwdpActive || !peerReady) return AwdlTxRoute::kMgmtTx;
  return AwdlTxRoute::kHwdpTclBank1;
}

inline bool awdlIsVht80Freq(uint32_t freqMhz)
{
  return freqMhz == 5180u || freqMhz == 5200u || freqMhz == 5220u || freqMhz == 5240u ||
         freqMhz == 5745u || freqMhz == 5765u || freqMhz == 5785u || freqMhz == 5805u;
}

inline uint32_t awdlVht80CenterFreq(uint32_t freqMhz, uint8_t bwMhz)
{
  if (bwMhz < 80u) return freqMhz;
  if (freqMhz == 5745u || freqMhz == 5765u || freqMhz == 5785u || freqMhz == 5805u) {
    return 5775u;  // UNII-3 ch 149..161 (center ch 155, Opclass 128)
  }
  if (freqMhz == 5180u || freqMhz == 5200u || freqMhz == 5220u || freqMhz == 5240u) {
    return 5210u;  // UNII-1 ch 36..48  (center ch 42, Opclass 128)
  }
  return freqMhz;
}

// VDEV_CREATE for HWDP vdev 3 with NON_MBSSID_AP flag (supports STA=2, AP=1, IBSS=3).
inline uint32_t buildHwdpVdevCreate(WmiWriter &w, uint8_t *buf, uint32_t cap, uint32_t vdevId,
                                    const uint8_t mac[6], uint32_t pdevId, uint32_t chains,
                                    uint32_t vdevType = kWmiVdevTypeStation,
                                    uint32_t vdevSubtype = kWmiVdevSubtypeNone)
{
  if (!mac || !wmiMacUsable(mac)) return 0u;
  wmiBegin(w, buf, cap, kWmiCmdVdevCreate);
  uint8_t *cmd = wmiStruct(w, kWmiTagVdevCreateCmd, 11u);
  if (cmd) {
    wmiPut(cmd, 0u, vdevId);
    wmiPut(cmd, 1u, vdevType);
    wmiPut(cmd, 2u, vdevSubtype);
    for (uint32_t i = 0u; i < 6u; ++i) cmd[3u * 4u + i] = mac[i];
    wmiPut(cmd, 5u, kWmiBandCount);
    wmiPut(cmd, 6u, pdevId);
    wmiPut(cmd, 9u, kWmiMbssidNonMbssidAp);
    wmiPut(cmd, 10u, kWmiVdevStatsIdInvalid);
  }
  uint8_t *arr = wmiTlv(w, kWmiTagArrayStruct, kWmiBandCount * 16u);
  if (arr) {
    const uint32_t nss = chains ? chains : 1u;
    for (uint32_t band = 0u; band < kWmiBandCount; ++band) {
      uint8_t *entry = arr + band * 16u;
      const uint32_t hdr = (3u * 4u) | ((uint32_t(kWmiTagVdevTxrxStreams) & 0xffffu) << kWmiTlvTagShift);
      putLe32(entry, hdr);
      wmiPut(entry + 4u, 0u, band);
      wmiPut(entry + 4u, 1u, nss);
      wmiPut(entry + 4u, 2u, nss);
    }
  }
  return wmiEnd(w);
}

enum class HwdpState : uint8_t {
  kIdle = 0,
  kCreateVdev,
  kVdevSettle,
  kSetTxEncap,
  kSetRxDecap,
  kSetNss,
  kSetPsRxWake,
  kSetPsTxWake,
  kSetPsPoll,
  kSetPsOff,
  kSetRoamOff,
  kSetBmissMax,
  kSetBmissFirst,
  kSetBmissFinal,
  kSetEarlyRxBmiss,
  kSetBaMode,
  kSetAmpduPerAc,
  kSetRxFilter,
  kSetSlotTime,
  kSetProtMode,
  kSetDynBwRts,
  // Dual-peer WCN7860 vdev_start_delay bringup (STA vdev 3 + Anchor BSS peer + TDLS data peer):
  //   1. Anchor BSS peer (anchorMac(), DEFAULT) -> wait HTT PEER_MAP -> ROUTING -> VDEV_START (bcn100) -> ANCHOR_ASSOC -> VDEV_UP
  //   2. Data peer (peerMac, TDLS) -> wait PEER_MAP -> ROUTING -> 17x REO -> PEER_ASSOC -> AMPDU/CHWIDTH/NSS/PHYMODE -> AUTHORIZE -> ACTIVE
  kCreateAnchorPeer,
  kWaitAnchorMap,
  kSetAnchorRouting,
  kStartVdev,
  kWaitStartResp,
  kAssocAnchor,
  kWaitAnchorAssocConf,
  kVdevUp,
  kCreatePeer,
  kWaitPeerMap,
  kSetPeerRouting,
  kSetupReo,
  kAssocPeer,
  kWaitPeerAssocConf,
  kSetPeerAmpdu,
  kSetPeerChwidth,
  kSetPeerNss,
  kSetPeerPhymode,
  kAuthorizePeer,
  kActive,
  // Strict teardown barrier:
  //   DrainTx -> ReoLocal -> [DelbaWait] -> VDEV_DOWN -> PEER_DELETE(data) -> WaitPeerDel(RESP + HTT_UNMAP) ->
  //   PEER_DELETE(anchor) -> WaitAnchorDel(RESP + HTT_UNMAP) -> VDEV_STOP -> WaitStopped -> VDEV_DELETE -> WaitVdevDel
  kTeardownDrainTx,
  kTeardownReo,
  kTeardownDelbaWait,
  kTeardownVdevDown,
  kTeardownPeerDelete,
  kTeardownWaitPeerDel,
  kTeardownAnchorDelete,
  kTeardownWaitAnchorDel,
  kTeardownVdevStop,
  kTeardownWaitStopped,
  kTeardownVdevDelete,
  kTeardownWaitVdevDel,
};

enum class HwdpOp : uint8_t {
  kNone = 0,
  kSendVdevCreate,
  kSendSetTxEncapNative,
  kSendSetRxDecapNative,
  kSendSetNss,
  kSendSetPsRxWake,
  kSendSetPsTxWake,
  kSendSetPsPoll,
  kSendSetPsOff,
  kSendSetRoamOff,
  kSendSetBmissMax,
  kSendSetBmissFirst,
  kSendSetBmissFinal,
  kSendSetEarlyRxBmiss,
  kSendSetBaMode,
  kSendSetAmpduPerAc,
  kSendSetRxFilter,
  kSendSetSlotTime,
  kSendSetProtMode,
  kSendSetDynBwRts,
  kSendAnchorPeerCreate,
  kSendAnchorRouting,
  kSendVdevStart,
  kSendAnchorAssoc,
  kSendVdevUp,
  kSendPeerCreateTdls,
  kSendPeerRouting,
  kSendSetupReo,
  kSendPeerAssoc,
  kSendSetPeerAmpdu,
  kSendSetPeerChwidth,
  kSendSetPeerNss,
  kSendSetPeerPhymode,
  kSendPeerAuthorize,
  kTeardownReoLocal,
  kSendVdevDown,
  kSendPeerDelete,
  kSendAnchorDelete,
  kSendVdevStop,
  kSendVdevDelete,
};

struct AwdlHwdpEngine {
  HwdpState state = HwdpState::kIdle;
  bool enabled = true;
  bool vdevCreated = false;
  bool vdevStarted = false;
  bool vdevUp = false;
  bool anchorCreated = false;
  bool peerCreated = false;
  bool peerAssociated = false;
  bool delbaWaitPending = false;
  bool peerDelRespSeen = false;
  bool staPsSuspended = false;
  bool peerSupportsVht80 = false;
  uint8_t reqBwMhz = 80u;
  uint8_t activeBwMhz = 0u;
  uint8_t peerNss = 2u;
  uint8_t reoTid = 0u;
  uint32_t activeFreqMhz = 0u;
  uint32_t activeCenterFreqMhz = 0u;
  uint8_t selfMac[6] = {};
  uint8_t peerMac[6] = {};
  uint64_t stateEnteredMs = 0u;
  uint64_t activeEnteredMs = 0u;
  uint64_t lastChSwitchMs = 0u;
  uint64_t lastActivityMs = 0u;
  uint32_t bringups = 0u;
  uint32_t teardowns = 0u;
  uint32_t urgentTeardowns = 0u;
  uint32_t chSwitches = 0u;
  uint32_t staPsSuspendCount = 0u;
  uint32_t staPsRestoreCount = 0u;
  uint32_t cmdTimeouts = 0u;
  uint64_t lastTeardownMs = 0u;
  bool lastTeardownWasChSwitch = false;
  uint32_t bringupCooldownMs = kAwdlHwdpBringupCooldownMs;

  struct StepContext {
    bool wantActive = false;
    bool urgentStop = false;       // S2Idle sleep, en0 re-assoc, mode off, peer lost
    bool staBusy = false;          // en0 scanning or in 4-way handshake (Pitfall 6)
    bool staBulkIdleRelease = false; // en0 bulk transfer wants the radio back quickly once AWDL is idle
    bool radioReady = true;        // true only once Monitor (vdev 2) & P2P ROC (vdev 1) are fully torn down
    bool peerMapped = false;       // true once HTT_T2H PEER_MAP has arrived for current anchor or data peer
    bool peerUnmapped = true;      // true once HTT_T2H PEER_UNMAP has arrived after WMI_PEER_DELETE
    bool delbaDone = false;        // true once DELBA WMI_MGMT_TX completion returned during kTeardownDelbaWait
    bool peerSupportsVht80 = true;
    uint8_t peerNss = 2u;
    uint32_t targetFreqMhz = 5745u;
    uint32_t inFlightTcl = 0u;
    const uint8_t *peerMac = nullptr;
    uint64_t nowMs = 0u;
  };

  void reset() { *this = AwdlHwdpEngine{}; }

  bool isIdle() const { return state == HwdpState::kIdle; }
  bool isActive() const { return state == HwdpState::kActive; }
  bool isTearingDown() const { return state >= HwdpState::kTeardownDrainTx; }
  uint32_t vdevType() const { return kWmiVdevTypeStation; }
  uint32_t vdevSubtype() const { return kWmiVdevSubtypeNone; }
  uint32_t dataPeerType() const { return kWmiPeerTypeTdls; }
  uint32_t wmiTxEncapType() const { return kWmiTxRxNativeWifi; }
  uint32_t beaconIntervalTu() const { return 100u; }
  const uint8_t *anchorMac() const { return kPianoAwdlBssid; }
  const uint8_t *vdevUpBssid() const { return kPianoAwdlBssid; }
  uint32_t bankConfig() const { return kDpBankAwdlNativeIdx; }
  bool isPeerReady(const uint8_t mac[6]) const
  {
    return state == HwdpState::kActive && peerAssociated && mac && bytesEqual(mac, peerMac, 6u);
  }
  // Pitfall 2: never advertise TLV 0x11 + Opclass 128 unless 80 MHz HWDP is active.
  bool shouldAdvertiseVht80() const { return state == HwdpState::kActive && activeBwMhz >= 80u; }

  void beginTeardown(bool urgent, uint64_t nowMs, bool isChSwitch = false)
  {
    if (state == HwdpState::kIdle || isTearingDown()) return;
    if (urgent) ++urgentTeardowns;
    ++teardowns;
    lastTeardownWasChSwitch = isChSwitch;
    stateEnteredMs = nowMs;
    if (peerCreated || peerAssociated || anchorCreated || vdevUp) {
      state = HwdpState::kTeardownDrainTx;
    } else if (vdevStarted) {
      state = HwdpState::kTeardownVdevStop;
    } else if (vdevCreated) {
      state = HwdpState::kTeardownVdevDelete;
    } else {
      finishIdle(nowMs);
    }
  }

  void finishIdle(uint64_t nowMs = 0u)
  {
    if (staPsSuspended) {
      staPsSuspended = false;
      ++staPsRestoreCount;
    }
    state = HwdpState::kIdle;
    vdevCreated = false;
    vdevStarted = false;
    vdevUp = false;
    anchorCreated = false;
    peerCreated = false;
    peerAssociated = false;
    delbaWaitPending = false;
    peerDelRespSeen = false;
    reoTid = 0u;
    activeBwMhz = 0u;
    activeFreqMhz = 0u;
    activeCenterFreqMhz = 0u;
    activeEnteredMs = 0u;
    lastChSwitchMs = 0u;
    if (nowMs > 0u) lastTeardownMs = nowMs;
    piano_awdl_memset(peerMac, 0, 6u);
  }

  // Hard reset on chip power-down / ladderReset() so rebooted firmware never sees stale vdev 3 state.
  void forceIdle()
  {
    finishIdle(0u);
    lastTeardownMs = 0u;
    lastTeardownWasChSwitch = false;
    stateEnteredMs = 0u;
    lastActivityMs = 0u;
  }

  PIANO_AWDL_ENG_NOINLINE HwdpOp step(const StepContext &ctx)
  {
    if (!enabled) {
      if (!isIdle()) beginTeardown(true, ctx.nowMs);
    }
    if (ctx.urgentStop && !isIdle() && !isTearingDown()) {
      beginTeardown(true, ctx.nowMs);
    }

    switch (state) {
    case HwdpState::kIdle:
      if (!enabled || !ctx.wantActive || ctx.urgentStop || ctx.staBusy || !ctx.radioReady) return HwdpOp::kNone;
      if (!lastTeardownWasChSwitch && lastTeardownMs > 0u && bringupCooldownMs > 0u &&
          ctx.nowMs < lastTeardownMs + bringupCooldownMs) {
        return HwdpOp::kNone;
      }
      if (!ctx.peerMac || !wmiMacUsable(ctx.peerMac) || !wmiMacUsable(selfMac)) return HwdpOp::kNone;
      if (ctx.targetFreqMhz < 5000u) return HwdpOp::kNone;
      lastTeardownWasChSwitch = false;
      piano_awdl_memcpy(peerMac, ctx.peerMac, 6u);
      activeFreqMhz = ctx.targetFreqMhz;
      peerSupportsVht80 = ctx.peerSupportsVht80;
      peerNss = (ctx.peerNss >= 2u) ? 2u : 1u;
      activeBwMhz = (reqBwMhz >= 80u && peerSupportsVht80 && awdlIsVht80Freq(activeFreqMhz)) ? 80u : 20u;
      activeCenterFreqMhz = awdlVht80CenterFreq(activeFreqMhz, activeBwMhz);
      if (!staPsSuspended) {
        staPsSuspended = true;
        ++staPsSuspendCount;
      }
      state = HwdpState::kCreateVdev;
      reoTid = 0u;
      stateEnteredMs = ctx.nowMs;
      lastActivityMs = ctx.nowMs;
      ++bringups;
      return HwdpOp::kSendVdevCreate;

    case HwdpState::kCreateVdev: return HwdpOp::kSendVdevCreate;
    case HwdpState::kVdevSettle:
      if (ctx.nowMs < stateEnteredMs + 25u) return HwdpOp::kNone;
      state = HwdpState::kSetTxEncap;
      stateEnteredMs = ctx.nowMs;
      return HwdpOp::kSendSetTxEncapNative;
    case HwdpState::kSetTxEncap:      return HwdpOp::kSendSetTxEncapNative;
    case HwdpState::kSetRxDecap:      return HwdpOp::kSendSetRxDecapNative;
    case HwdpState::kSetNss:          return HwdpOp::kSendSetNss;
    case HwdpState::kSetPsRxWake:     return HwdpOp::kSendSetPsRxWake;
    case HwdpState::kSetPsTxWake:     return HwdpOp::kSendSetPsTxWake;
    case HwdpState::kSetPsPoll:       return HwdpOp::kSendSetPsPoll;
    case HwdpState::kSetPsOff:        return HwdpOp::kSendSetPsOff;
    case HwdpState::kSetRoamOff:      return HwdpOp::kSendSetRoamOff;
    case HwdpState::kSetBmissMax:     return HwdpOp::kSendSetBmissMax;
    case HwdpState::kSetBmissFirst:   return HwdpOp::kSendSetBmissFirst;
    case HwdpState::kSetBmissFinal:   return HwdpOp::kSendSetBmissFinal;
    case HwdpState::kSetEarlyRxBmiss: return HwdpOp::kSendSetEarlyRxBmiss;
    case HwdpState::kSetBaMode:       return HwdpOp::kSendSetBaMode;
    case HwdpState::kSetAmpduPerAc:   return HwdpOp::kSendSetAmpduPerAc;
    case HwdpState::kSetRxFilter:     return HwdpOp::kSendSetRxFilter;
    case HwdpState::kSetSlotTime:     return HwdpOp::kSendSetSlotTime;
    case HwdpState::kSetProtMode:     return HwdpOp::kSendSetProtMode;
    case HwdpState::kSetDynBwRts:     return HwdpOp::kSendSetDynBwRts;
    case HwdpState::kCreateAnchorPeer: return HwdpOp::kSendAnchorPeerCreate;
    case HwdpState::kWaitAnchorMap:
      if (ctx.peerMapped || ctx.nowMs >= stateEnteredMs + kAwdlHwdpCmdTimeoutMs) {
        if (!ctx.peerMapped) ++cmdTimeouts;
        state = HwdpState::kSetAnchorRouting;
        stateEnteredMs = ctx.nowMs;
        return HwdpOp::kSendAnchorRouting;
      }
      return HwdpOp::kNone;
    case HwdpState::kSetAnchorRouting: return HwdpOp::kSendAnchorRouting;
    case HwdpState::kStartVdev: return HwdpOp::kSendVdevStart;
    case HwdpState::kWaitStartResp:
      if (ctx.nowMs >= stateEnteredMs + kAwdlHwdpCmdTimeoutMs) {
        ++cmdTimeouts;
        beginTeardown(true, ctx.nowMs);
      }
      return HwdpOp::kNone;
    case HwdpState::kAssocAnchor: return HwdpOp::kSendAnchorAssoc;
    case HwdpState::kWaitAnchorAssocConf:
      if (ctx.nowMs >= stateEnteredMs + kAwdlHwdpCmdTimeoutMs) {
        ++cmdTimeouts;
        state = HwdpState::kVdevUp;
        stateEnteredMs = ctx.nowMs;
        return HwdpOp::kSendVdevUp;
      }
      return HwdpOp::kNone;
    case HwdpState::kVdevUp:     return HwdpOp::kSendVdevUp;
    case HwdpState::kCreatePeer: return HwdpOp::kSendPeerCreateTdls;
    case HwdpState::kWaitPeerMap:
      if (ctx.peerMapped || ctx.nowMs >= stateEnteredMs + kAwdlHwdpCmdTimeoutMs) {
        if (!ctx.peerMapped) ++cmdTimeouts;
        state = HwdpState::kSetPeerRouting;
        stateEnteredMs = ctx.nowMs;
        return HwdpOp::kSendPeerRouting;
      }
      return HwdpOp::kNone;
    case HwdpState::kSetPeerRouting: return HwdpOp::kSendPeerRouting;
    case HwdpState::kSetupReo:       return HwdpOp::kSendSetupReo;
    case HwdpState::kAssocPeer:      return HwdpOp::kSendPeerAssoc;
    case HwdpState::kWaitPeerAssocConf:
      if (ctx.nowMs >= stateEnteredMs + kAwdlHwdpCmdTimeoutMs) {
        ++cmdTimeouts;
        state = HwdpState::kSetPeerChwidth;
        stateEnteredMs = ctx.nowMs;
        return HwdpOp::kSendSetPeerChwidth;
      }
      return HwdpOp::kNone;
    case HwdpState::kSetPeerAmpdu:   return HwdpOp::kSendSetPeerAmpdu;
    case HwdpState::kSetPeerChwidth: return HwdpOp::kSendSetPeerChwidth;
    case HwdpState::kSetPeerNss:     return HwdpOp::kSendSetPeerNss;
    case HwdpState::kSetPeerPhymode: return HwdpOp::kSendSetPeerPhymode;
    case HwdpState::kAuthorizePeer:  return HwdpOp::kSendPeerAuthorize;

    case HwdpState::kActive: {
      const bool peerChanged = ctx.wantActive && ctx.peerMac && wmiMacUsable(ctx.peerMac) &&
                               !bytesEqual(ctx.peerMac, peerMac, 6u) &&
                               ctx.nowMs >= lastActivityMs + kAwdlHwdpPeerStickyMs;
      const bool freqChanged = ctx.wantActive && ctx.targetFreqMhz >= 5000u && ctx.targetFreqMhz != activeFreqMhz;
      const uint32_t idleLimitMs = ctx.staBulkIdleRelease ? kAwdlHwdpStaBusyIdleTimeoutMs : kAwdlHwdpIdleTimeoutMs;
      if (!ctx.wantActive && ctx.nowMs >= lastActivityMs + idleLimitMs) {
        beginTeardown(false, ctx.nowMs, false);
      } else if (peerChanged) {
        beginTeardown(false, ctx.nowMs, false);
      } else if (freqChanged && ctx.nowMs >= lastChSwitchMs + 500u) {
        // Safe Pitfall #1 channel switch: WCN7860 asserts on VDEV_START if TDLS/anchor peers remain attached
        // across VDEV_STOP. Tear down cleanly (DrainTx -> Reo -> VdevDown -> PeerDel -> AnchorDel -> VdevStop -> VdevDel)
        // and let the next tick bring vdev 3 cleanly up on targetFreqMhz.
        lastChSwitchMs = ctx.nowMs;
        ++chSwitches;
        beginTeardown(false, ctx.nowMs, true);
        return HwdpOp::kNone;
      }
      return HwdpOp::kNone;
    }

    // Strict teardown barrier:
    case HwdpState::kTeardownDrainTx:
      if (ctx.inFlightTcl == 0u || ctx.nowMs >= stateEnteredMs + kAwdlHwdpDrainTimeoutMs) {
        state = HwdpState::kTeardownReo;
        stateEnteredMs = ctx.nowMs;
        return HwdpOp::kTeardownReoLocal;
      }
      return HwdpOp::kNone;
    case HwdpState::kTeardownReo:
      return HwdpOp::kTeardownReoLocal;
    case HwdpState::kTeardownDelbaWait:
      if (ctx.delbaDone || ctx.nowMs >= stateEnteredMs + 30u) {
        delbaWaitPending = false;
        state = vdevUp ? HwdpState::kTeardownVdevDown
                       : (peerCreated ? HwdpState::kTeardownPeerDelete
                                      : (anchorCreated ? HwdpState::kTeardownAnchorDelete
                                                       : (vdevStarted ? HwdpState::kTeardownVdevStop
                                                                      : HwdpState::kTeardownVdevDelete)));
        stateEnteredMs = ctx.nowMs;
        if (state == HwdpState::kTeardownVdevDown) return HwdpOp::kSendVdevDown;
        if (state == HwdpState::kTeardownPeerDelete) return HwdpOp::kSendPeerDelete;
        if (state == HwdpState::kTeardownAnchorDelete) return HwdpOp::kSendAnchorDelete;
        if (state == HwdpState::kTeardownVdevStop) return HwdpOp::kSendVdevStop;
        return HwdpOp::kSendVdevDelete;
      }
      return HwdpOp::kNone;
    case HwdpState::kTeardownVdevDown:
      return HwdpOp::kSendVdevDown;
    case HwdpState::kTeardownPeerDelete:
      return HwdpOp::kSendPeerDelete;
    case HwdpState::kTeardownWaitPeerDel:
      if ((peerDelRespSeen && ctx.peerUnmapped) || ctx.nowMs >= stateEnteredMs + kAwdlHwdpCmdTimeoutMs) {
        if (!(peerDelRespSeen && ctx.peerUnmapped)) ++cmdTimeouts;
        peerDelRespSeen = false;
        state = anchorCreated ? HwdpState::kTeardownAnchorDelete
                              : (vdevStarted ? HwdpState::kTeardownVdevStop : HwdpState::kTeardownVdevDelete);
        stateEnteredMs = ctx.nowMs;
        return anchorCreated ? HwdpOp::kSendAnchorDelete
                             : (vdevStarted ? HwdpOp::kSendVdevStop : HwdpOp::kSendVdevDelete);
      }
      return HwdpOp::kNone;
    case HwdpState::kTeardownAnchorDelete:
      return HwdpOp::kSendAnchorDelete;
    case HwdpState::kTeardownWaitAnchorDel:
      if ((peerDelRespSeen && ctx.peerUnmapped) || ctx.nowMs >= stateEnteredMs + kAwdlHwdpCmdTimeoutMs) {
        if (!(peerDelRespSeen && ctx.peerUnmapped)) ++cmdTimeouts;
        peerDelRespSeen = false;
        state = vdevStarted ? HwdpState::kTeardownVdevStop : HwdpState::kTeardownVdevDelete;
        stateEnteredMs = ctx.nowMs;
        return vdevStarted ? HwdpOp::kSendVdevStop : HwdpOp::kSendVdevDelete;
      }
      return HwdpOp::kNone;
    case HwdpState::kTeardownVdevStop:
      return HwdpOp::kSendVdevStop;
    case HwdpState::kTeardownWaitStopped:
      if (ctx.nowMs >= stateEnteredMs + kAwdlHwdpCmdTimeoutMs) {
        ++cmdTimeouts;
        state = HwdpState::kTeardownVdevDelete;
        stateEnteredMs = ctx.nowMs;
        return HwdpOp::kSendVdevDelete;
      }
      return HwdpOp::kNone;
    case HwdpState::kTeardownVdevDelete:
      return HwdpOp::kSendVdevDelete;
    case HwdpState::kTeardownWaitVdevDel:
      if (ctx.nowMs >= stateEnteredMs + kAwdlHwdpCmdTimeoutMs) {
        ++cmdTimeouts;
        finishIdle(ctx.nowMs);
      }
      return HwdpOp::kNone;
    }
    return HwdpOp::kNone;
  }

  void onOpDone(HwdpOp op, bool ok, uint64_t nowMs)
  {
    stateEnteredMs = nowMs;
    if (!ok && !isTearingDown()) {
      beginTeardown(true, nowMs);
      return;
    }
    switch (op) {
    case HwdpOp::kSendVdevCreate:
      vdevCreated = true;
      state = HwdpState::kVdevSettle;
      return;
    case HwdpOp::kSendSetTxEncapNative: state = HwdpState::kSetRxDecap; return;
    case HwdpOp::kSendSetRxDecapNative: state = HwdpState::kSetNss; return;
    case HwdpOp::kSendSetNss:           state = HwdpState::kSetPsRxWake; return;
    case HwdpOp::kSendSetPsRxWake:      state = HwdpState::kSetPsTxWake; return;
    case HwdpOp::kSendSetPsTxWake:      state = HwdpState::kSetPsPoll; return;
    case HwdpOp::kSendSetPsPoll:        state = HwdpState::kSetPsOff; return;
    case HwdpOp::kSendSetPsOff:         state = HwdpState::kSetRoamOff; return;
    case HwdpOp::kSendSetRoamOff:       state = HwdpState::kSetBmissMax; return;
    case HwdpOp::kSendSetBmissMax:      state = HwdpState::kSetBmissFirst; return;
    case HwdpOp::kSendSetBmissFirst:    state = HwdpState::kSetBmissFinal; return;
    case HwdpOp::kSendSetBmissFinal:    state = HwdpState::kSetEarlyRxBmiss; return;
    case HwdpOp::kSendSetEarlyRxBmiss:  state = HwdpState::kSetBaMode; return;
    case HwdpOp::kSendSetBaMode:        state = HwdpState::kSetRxFilter; return;
    case HwdpOp::kSendSetAmpduPerAc:    state = HwdpState::kSetRxFilter; return;
    case HwdpOp::kSendSetRxFilter:      state = HwdpState::kSetSlotTime; return;
    case HwdpOp::kSendSetSlotTime:      state = HwdpState::kSetProtMode; return;
    case HwdpOp::kSendSetProtMode:      state = HwdpState::kSetDynBwRts; return;
    case HwdpOp::kSendSetDynBwRts:      state = HwdpState::kCreateAnchorPeer; return;
    case HwdpOp::kSendAnchorPeerCreate:
      anchorCreated = true;
      state = HwdpState::kWaitAnchorMap;
      return;
    case HwdpOp::kSendAnchorRouting:
      state = HwdpState::kStartVdev;
      return;
    case HwdpOp::kSendVdevStart:
      vdevStarted = true;
      state = HwdpState::kWaitStartResp;
      return;
    case HwdpOp::kSendAnchorAssoc:
      state = HwdpState::kWaitAnchorAssocConf;
      return;
    case HwdpOp::kSendVdevUp:
      vdevUp = true;
      state = HwdpState::kCreatePeer;
      return;
    case HwdpOp::kSendPeerCreateTdls:
      peerCreated = true;
      state = HwdpState::kWaitPeerMap;
      return;
    case HwdpOp::kSendPeerRouting:
      reoTid = 0u;
      state = HwdpState::kSetupReo;
      return;
    case HwdpOp::kSendSetupReo:
      ++reoTid;
      if (reoTid >= kStaTids) state = HwdpState::kAssocPeer;
      return;
    case HwdpOp::kSendPeerAssoc:
      peerAssociated = true;
      state = HwdpState::kWaitPeerAssocConf;
      return;
    case HwdpOp::kSendSetPeerAmpdu:     state = HwdpState::kSetPeerChwidth; return;
    case HwdpOp::kSendSetPeerChwidth:   state = HwdpState::kSetPeerNss; return;
    case HwdpOp::kSendSetPeerNss:       state = HwdpState::kSetPeerPhymode; return;
    case HwdpOp::kSendSetPeerPhymode:   state = HwdpState::kAuthorizePeer; return;
    case HwdpOp::kSendPeerAuthorize:
      state = HwdpState::kActive;
      if (!activeEnteredMs) activeEnteredMs = nowMs;
      lastActivityMs = nowMs;
      return;
    case HwdpOp::kTeardownReoLocal:
      if (delbaWaitPending) {
        state = HwdpState::kTeardownDelbaWait;
        return;
      }
      state = vdevUp ? HwdpState::kTeardownVdevDown
                     : (peerCreated ? HwdpState::kTeardownPeerDelete
                                    : (anchorCreated ? HwdpState::kTeardownAnchorDelete
                                                     : (vdevStarted ? HwdpState::kTeardownVdevStop
                                                                    : HwdpState::kTeardownVdevDelete)));
      return;
    case HwdpOp::kSendVdevDown:
      vdevUp = false;
      state = peerCreated ? HwdpState::kTeardownPeerDelete
                          : (anchorCreated ? HwdpState::kTeardownAnchorDelete
                                           : (vdevStarted ? HwdpState::kTeardownVdevStop
                                                          : HwdpState::kTeardownVdevDelete));
      return;
    case HwdpOp::kSendPeerDelete:
      peerCreated = false;
      peerAssociated = false;
      peerDelRespSeen = false;
      state = ok ? HwdpState::kTeardownWaitPeerDel
                 : (anchorCreated ? HwdpState::kTeardownAnchorDelete
                                  : (vdevStarted ? HwdpState::kTeardownVdevStop : HwdpState::kTeardownVdevDelete));
      return;
    case HwdpOp::kSendAnchorDelete:
      anchorCreated = false;
      peerDelRespSeen = false;
      state = ok ? HwdpState::kTeardownWaitAnchorDel
                 : (vdevStarted ? HwdpState::kTeardownVdevStop : HwdpState::kTeardownVdevDelete);
      return;
    case HwdpOp::kSendVdevStop:
      if (!ok) {
        vdevStarted = false;
        state = HwdpState::kTeardownVdevDelete;
      } else {
        state = HwdpState::kTeardownWaitStopped;
      }
      return;
    case HwdpOp::kSendVdevDelete:
      if (!ok) finishIdle(nowMs);
      else state = HwdpState::kTeardownWaitVdevDel;
      return;
    case HwdpOp::kNone:
      return;
    }
  }

  bool onVdevStartResp(uint32_t vdevId, uint32_t status, uint64_t nowMs)
  {
    if (vdevId != kAwdlHwdpVdevId || state != HwdpState::kWaitStartResp) return false;
    stateEnteredMs = nowMs;
    if (status == kWmiVdevStartOk) state = HwdpState::kAssocAnchor;
    else beginTeardown(true, nowMs);
    return true;
  }

  bool onPeerAssocConf(uint32_t vdevId, uint64_t nowMs)
  {
    if (vdevId != kAwdlHwdpVdevId) return false;
    if (state == HwdpState::kWaitAnchorAssocConf || state == HwdpState::kAssocAnchor) {
      state = HwdpState::kVdevUp;
      stateEnteredMs = nowMs;
    } else if (state == HwdpState::kWaitPeerAssocConf || state == HwdpState::kAssocPeer) {
      state = HwdpState::kSetPeerChwidth;
      stateEnteredMs = nowMs;
    }
    return true;
  }

  bool onPeerDeleteResp(uint32_t vdevId, uint64_t nowMs)
  {
    if (vdevId != kAwdlHwdpVdevId) return false;
    if (state == HwdpState::kTeardownWaitPeerDel || state == HwdpState::kTeardownPeerDelete) {
      peerCreated = false;
      peerAssociated = false;
      peerDelRespSeen = true;
      state = HwdpState::kTeardownWaitPeerDel;
      stateEnteredMs = nowMs;
    } else if (state == HwdpState::kTeardownWaitAnchorDel || state == HwdpState::kTeardownAnchorDelete) {
      anchorCreated = false;
      peerDelRespSeen = true;
      state = HwdpState::kTeardownWaitAnchorDel;
      stateEnteredMs = nowMs;
    }
    return true;
  }

  bool onVdevStopped(uint32_t vdevId, uint64_t nowMs)
  {
    if (vdevId != kAwdlHwdpVdevId) return false;
    vdevStarted = false;
    if (state == HwdpState::kTeardownWaitStopped || state == HwdpState::kTeardownVdevStop) {
      state = HwdpState::kTeardownVdevDelete;
      stateEnteredMs = nowMs;
    }
    return true;
  }

  bool onVdevDeleteResp(uint32_t vdevId, uint64_t nowMs)
  {
    if (vdevId != kAwdlHwdpVdevId) return false;
    finishIdle(nowMs);
    return true;
  }

  // Build the exact WCN7860 WMI command for an op (reusing WifiAssoc.h builders; zero GPL code).
  PIANO_AWDL_ENG_NOINLINE uint32_t buildWmi(HwdpOp op, WmiWriter &w, uint8_t *buf, uint32_t cap,
                                            uint32_t pdevId, uint32_t chains, uint64_t reoQueueBus) const
  {
    switch (op) {
    case HwdpOp::kSendVdevCreate:
      return buildHwdpVdevCreate(w, buf, cap, kAwdlHwdpVdevId, selfMac, pdevId, chains, vdevType(), vdevSubtype());
    case HwdpOp::kSendSetTxEncapNative:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamTxEncapType, wmiTxEncapType());
    case HwdpOp::kSendSetRxDecapNative:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamRxDecapType, kWmiTxRxNativeWifi);
    case HwdpOp::kSendSetNss:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamNss, peerNss);
    case HwdpOp::kSendSetPsRxWake:
      return assocBuildStaPsParam(w, buf, cap, kAwdlHwdpVdevId, kWmiStaPsParamRxWakePolicy, kWmiStaPsRxWakePolicyWake);
    case HwdpOp::kSendSetPsTxWake:
      return assocBuildStaPsParam(w, buf, cap, kAwdlHwdpVdevId, kWmiStaPsParamTxWakeThreshold, kWmiStaPsTxWakeThresholdAlways);
    case HwdpOp::kSendSetPsPoll:
      return assocBuildStaPsParam(w, buf, cap, kAwdlHwdpVdevId, kWmiStaPsParamPspollCount, kWmiStaPsPspollCountNoMax);
    case HwdpOp::kSendSetPsOff:
      return assocBuildPowersaveOff(w, buf, cap, kAwdlHwdpVdevId);
    case HwdpOp::kSendSetRoamOff:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamRoamFwOffload, 0u);
    case HwdpOp::kSendSetBmissMax:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamBmissCountMax, kAwdlHwdpBmissMax);
    case HwdpOp::kSendSetBmissFirst:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamBmissFirstBcnt, kAwdlHwdpBmissMax);
    case HwdpOp::kSendSetBmissFinal:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamBmissFinalBcnt, kAwdlHwdpBmissMax);
    case HwdpOp::kSendSetEarlyRxBmiss:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamEarlyRxTgtBmissNum, kAwdlHwdpBmissMax);
    case HwdpOp::kSendSetBaMode:
      // Match WifiSta.h (vdev 0) & upstream ath12k: Auto BA mode with AggrTrig=0 and NO AMPDU_PER_AC/PEER_AMPDU
      // overrides so WCN7860 wal_ba automatically negotiates full 64-MPDU TX A-MPDU (txst=4) on vdev 3.
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamBaMode, kWmiBaModeAuto);
    case HwdpOp::kSendSetAmpduPerAc:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamAmpduPerAc, 0xfu);
    case HwdpOp::kSendSetRxFilter:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamRejectAddba, 0u);
    case HwdpOp::kSendSetSlotTime:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamAggrTrigEventEnable, 0u);
    case HwdpOp::kSendSetProtMode:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamSgi, 1u);
    case HwdpOp::kSendSetDynBwRts:
      return assocBuildVdevSetParam(w, buf, cap, kAwdlHwdpVdevId, kWmiVdevParamLdpc, 1u);
    case HwdpOp::kSendAnchorPeerCreate:
      return assocBuildPeerCreateTyped(w, buf, cap, kAwdlHwdpVdevId, anchorMac(), kWmiPeerTypeDefault);
    case HwdpOp::kSendAnchorRouting:
      return assocBuildPeerSetParam(w, buf, cap, kAwdlHwdpVdevId, anchorMac(), kWmiPeerParamDefaultRouting,
                                    kDpRxHashEnable | (kDpReoDestRing << 1));
    case HwdpOp::kSendVdevStart: {
      VdevStart vs;
      vs.vdevId = kAwdlHwdpVdevId;
      vs.freq = activeFreqMhz;
      vs.centerFreq = activeCenterFreqMhz;
      vs.mode = (activeBwMhz >= 80u) ? kWmiModeVht80 : kWmiModeHt20;
      vs.allowHt = true;
      vs.allowVht = (activeBwMhz >= 80u);
      vs.allowHe = false;
      vs.beaconIntervalTu = beaconIntervalTu();
      vs.dtimPeriod = 1u;
      vs.txStreams = peerNss;
      vs.rxStreams = peerNss;
      return assocBuildVdevStart(w, buf, cap, vs);
    }
    case HwdpOp::kSendVdevUp:
      return assocBuildVdevUp(w, buf, cap, kAwdlHwdpVdevId, 1u, vdevUpBssid());
    case HwdpOp::kSendPeerCreateTdls:
      return assocBuildPeerCreateTyped(w, buf, cap, kAwdlHwdpVdevId, peerMac, dataPeerType());
    case HwdpOp::kSendPeerRouting:
      return assocBuildPeerSetParam(w, buf, cap, kAwdlHwdpVdevId, peerMac, kWmiPeerParamDefaultRouting,
                                    kDpRxHashEnable | (kDpReoDestRing << 1));
    case HwdpOp::kSendSetupReo:
      // All 17 TIDs MUST start with window=1 (matching WifiSta.h & ath12k_dp_peer_setup); setting win=64, ssn=0
      // before an ADDBA Request stalls REO for 100 ms (kDpReoAgingBeUs) on every non-zero SN or single drop.
      // ADDBA Request upgrades the agreed TID to win=64 with the peer's real ev.ssn via ba.drainRxEvents().
      return reoQueueBus ? assocBuildReorderQueueSetup(w, buf, cap, kAwdlHwdpVdevId, peerMac, reoTid, reoQueueBus, 1u)
                         : 0u;
    case HwdpOp::kSendAnchorAssoc:
    case HwdpOp::kSendPeerAssoc: {
      const bool isAnchor = (op == HwdpOp::kSendAnchorAssoc);
      PeerAssoc pa;
      pa.vdevId = kAwdlHwdpVdevId;
      pa.aid = isAnchor ? 1u : 2u;
      piano_awdl_memcpy(pa.peer, isAnchor ? anchorMac() : peerMac, 6u);
      pa.capability = 0x0421u;
      pa.listenInterval = 1u;
      static constexpr uint8_t kRates5g[8] = {12, 18, 24, 36, 48, 72, 96, 108};
      for (uint32_t i = 0u; i < 8u; ++i) pa.legacyRates[i] = kRates5g[i];
      pa.legacyRateCount = 8u;
      pa.qos = true;
      pa.phyMode = (activeBwMhz >= 80u) ? kWmiModeVht80 : kWmiModeHt20;
      pa.nss = peerNss;
      pa.htFlags = kWmiPeerFlagQos | kWmiPeerFlagAuth | kWmiPeerFlagHt | kWmiPeerFlagLdpc | kWmiPeerFlagStbc |
                   ((peerNss >= 2u) ? kWmiPeerFlagSpatialMux : 0u) |
                   (activeBwMhz >= 80u ? (kWmiPeerFlag40 | kWmiPeerFlagVht | kWmiPeerFlag80) : 0u);
      pa.htCaps = NW_AWDL_HT_CAPS_2SS | kDot11HtCapLdpc;
      pa.maxMpdu = (activeBwMhz >= 80u) ? 1048575u : 65535u;
      pa.mpduDensity = 0u;
      pa.rateCaps = kWmiRcHt | kWmiRcSgi | kWmiRcCw40 | kWmiRcTxStbc | (1u << kWmiRcRxStbcShift) |
                    ((peerNss >= 2u) ? kWmiRcDs : 0u);
      const uint32_t nHt = (peerNss >= 2u) ? 16u : 8u;
      for (uint32_t i = 0u; i < nHt; ++i) pa.htRates[i] = uint8_t(i);
      pa.htRateCount = nHt;
      if (activeBwMhz >= 80u) {
        pa.vht = true;
        pa.vhtCaps = 0x038001b2u;
        pa.vhtRxMcs = (peerNss >= 2u) ? NW_AWDL_VHT_MCS_MAP_2SS_MCS9 : 0xfffeu;
        pa.vhtTxMcs = pa.vhtRxMcs;
        pa.vhtRxMaxRate = (peerNss >= 2u) ? NW_AWDL_VHT_MAX_RATE_867 : 433u;
        pa.vhtTxMaxRate = pa.vhtRxMaxRate;
        pa.vhtTxMaxMcsNss = 0u;
      }
      pa.needPtk4Way = false;
      pa.needGtk2Way = false;
      pa.pmf = false;
      pa.newAssoc = true;
      return assocBuildPeerAssoc(w, buf, cap, pa);
    }
    case HwdpOp::kSendSetPeerAmpdu:
      return assocBuildPeerSetParam(w, buf, cap, kAwdlHwdpVdevId, peerMac, kWmiPeerParamAmpdu, 1u);
    case HwdpOp::kSendSetPeerChwidth:
      return assocBuildPeerSetParam(w, buf, cap, kAwdlHwdpVdevId, peerMac, kWmiPeerParamChwidth,
                                    (activeBwMhz >= 80u) ? kWmiPeerChwidth80 : kWmiPeerChwidth20);
    case HwdpOp::kSendSetPeerNss:
      return assocBuildPeerSetParam(w, buf, cap, kAwdlHwdpVdevId, peerMac, kWmiPeerParamNss, peerNss);
    case HwdpOp::kSendSetPeerPhymode:
      return assocBuildPeerSetParam(w, buf, cap, kAwdlHwdpVdevId, peerMac, kWmiPeerParamPhymode,
                                    (activeBwMhz >= 80u) ? kWmiModeVht80 : kWmiModeHt20);
    case HwdpOp::kSendPeerAuthorize:
      return assocBuildPeerSetParam(w, buf, cap, kAwdlHwdpVdevId, peerMac, kWmiPeerParamAuthorize, 1u);
    case HwdpOp::kSendPeerDelete:
      return assocBuildPeerDelete(w, buf, cap, kAwdlHwdpVdevId, peerMac);
    case HwdpOp::kSendAnchorDelete:
      return assocBuildPeerDelete(w, buf, cap, kAwdlHwdpVdevId, anchorMac());
    case HwdpOp::kSendVdevDown:
      return assocBuildVdevDown(w, buf, cap, kAwdlHwdpVdevId);
    case HwdpOp::kSendVdevStop:
      return assocBuildVdevStop(w, buf, cap, kAwdlHwdpVdevId);
    case HwdpOp::kSendVdevDelete:
      return buildP2pVdevDelete(w, buf, cap, kAwdlHwdpVdevId);
    case HwdpOp::kTeardownReoLocal:
    case HwdpOp::kNone:
      return 0u;
    }
    return 0u;
  }
};

// ---- Heap-Allocated Kernel Runtime Container for PianoWifi.cpp ----
constexpr uint32_t kAwdlRetryRingSlots = 64u;
constexpr uint8_t kAwdlMaxSwRetries = 5u;

struct AwdlRetrySlot {
  uint16_t len = 0;
  uint8_t retries = 0;
  uint8_t frame[kAwdlFrameMax];
};

struct AwdlEthSlot {
  uint16_t len = 0;
  uint8_t ackCoalesced = 0;
  uint8_t isPureAck = 0;
  uint8_t isMgmtRoute = 0;
  uint64_t queuedMs = 0;
  uint64_t queuedUs = 0;
  uint8_t frame[kAwdlEthMax];
};

struct AwdlAfTxSlot {
  uint32_t freqMhz = 0;
  uint16_t len = 0;
  uint8_t dstMac[6] = {};
  uint8_t body[PIANO_WIFI_AWDL_SERVICE_TLVS_MAX];
};

struct AwdlHwPeer {
  uint8_t inUse = 0;
  uint8_t version = 0;
  int8_t rssiDbm = -60;
  uint8_t mac[6] = {};
  uint32_t lastFreqMhz = 0;
  uint32_t metric = 60u;
  uint64_t lastSeenMs = 0;
};

struct AwdlActionDedupSlot {
  uint8_t valid = 0;
  uint8_t subtype = 0;
  uint16_t seqNum = 0;
  uint32_t phyTxUs = 0;
  uint64_t seenMs = 0;
  uint8_t sa[6] = {};
};

struct AwdlUcTcpKey {
  uint8_t da[6] = {};
  uint16_t sport = 0;
  uint16_t dport = 0;
  uint32_t seq = 0;
  uint8_t flags = 0;
  uint16_t payloadLen = 0;
};

inline bool extractUcTcpKey(const uint8_t *eth, uint32_t len, AwdlUcTcpKey &out)
{
  if (!eth || len < 14u + 40u + 20u) return false;
  if ((eth[0] & 0x01u) != 0u) return false;
  if (eth[12] != 0x86u || eth[13] != 0xddu) return false;
  const uint8_t *ip6 = eth + 14u;
  if ((ip6[0] >> 4u) != 6u || ip6[6] != 6u) return false;
  const uint8_t *tcp = ip6 + 40u;
  const uint32_t tcpHlen = uint32_t((tcp[12] >> 4u) & 0x0fu) * 4u;
  if (tcpHlen < 20u || len < 14u + 40u + tcpHlen) return false;
  const uint16_t ip6Plen = uint16_t((uint16_t(ip6[4]) << 8u) | ip6[5]);
  const uint32_t plen = (ip6Plen >= tcpHlen) ? uint32_t(ip6Plen - tcpHlen) : (len - (14u + 40u + tcpHlen));
  piano_awdl_memcpy(out.da, eth, 6u);
  out.sport = uint16_t((uint16_t(tcp[0]) << 8u) | tcp[1]);
  out.dport = uint16_t((uint16_t(tcp[2]) << 8u) | tcp[3]);
  out.seq = (uint32_t(tcp[4]) << 24u) | (uint32_t(tcp[5]) << 16u) | (uint32_t(tcp[6]) << 8u) | tcp[7];
  out.flags = tcp[13];
  out.payloadLen = uint16_t(plen);
  return true;
}

inline bool ucTcpKeysEqual(const AwdlUcTcpKey &a, const AwdlUcTcpKey &b)
{
  return bytesEqual(a.da, b.da, 6u) && a.sport == b.sport && a.dport == b.dport &&
         a.seq == b.seq && a.flags == b.flags && a.payloadLen == b.payloadLen;
}

// RFC-safe pure cumulative IPv6 TCP ACK key: zero payload, ACK-only (0x10), no SACK/MSS/WScale options.
struct AwdlPureTcpAckKey {
  uint8_t da[6] = {};
  uint8_t sa[6] = {};
  uint8_t src6[16] = {};
  uint8_t dst6[16] = {};
  uint16_t sport = 0;
  uint16_t dport = 0;
  uint32_t seq = 0;
  uint32_t ack = 0;
};

inline bool extractPureTcpAck(const uint8_t *eth, uint32_t len, AwdlPureTcpAckKey &out)
{
  if (!eth || len < 14u + 40u + 20u) return false;
  if ((eth[0] & 0x01u) != 0u) return false;
  if (eth[12] != 0x86u || eth[13] != 0xddu) return false;
  const uint8_t *ip6 = eth + 14u;
  if ((ip6[0] >> 4u) != 6u || ip6[6] != 6u) return false;
  const uint16_t ip6Plen = uint16_t((uint16_t(ip6[4]) << 8u) | ip6[5]);
  const uint8_t *tcp = ip6 + 40u;
  const uint32_t tcpHlen = uint32_t((tcp[12] >> 4u) & 0x0fu) * 4u;
  if (tcpHlen < 20u || ip6Plen != tcpHlen || len < 14u + 40u + tcpHlen) return false;
  // Pure ACK only: never touch SYN, FIN, RST, PSH, URG, ECE, or CWR.
  if (tcp[13] != 0x10u) return false;
  // Walk TCP options: allow ONLY EOL(0), NOP(1), and Timestamps(8, len 10); never coalesce SACK(5).
  uint32_t off = 20u;
  while (off < tcpHlen) {
    const uint8_t kind = tcp[off];
    if (kind == 0u) break;
    if (kind == 1u) {
      ++off;
      continue;
    }
    if (kind == 8u && off + 10u <= tcpHlen && tcp[off + 1u] == 10u) {
      off += 10u;
      continue;
    }
    return false;
  }
  piano_awdl_memcpy(out.da, eth, 6u);
  piano_awdl_memcpy(out.sa, eth + 6u, 6u);
  piano_awdl_memcpy(out.src6, ip6 + 8u, 16u);
  piano_awdl_memcpy(out.dst6, ip6 + 24u, 16u);
  out.sport = uint16_t((uint16_t(tcp[0]) << 8u) | tcp[1]);
  out.dport = uint16_t((uint16_t(tcp[2]) << 8u) | tcp[3]);
  out.seq = (uint32_t(tcp[4]) << 24u) | (uint32_t(tcp[5]) << 16u) | (uint32_t(tcp[6]) << 8u) | tcp[7];
  out.ack = (uint32_t(tcp[8]) << 24u) | (uint32_t(tcp[9]) << 16u) | (uint32_t(tcp[10]) << 8u) | tcp[11];
  return true;
}

inline bool pureTcpAckSameFlow(const AwdlPureTcpAckKey &a, const AwdlPureTcpAckKey &b)
{
  return a.sport == b.sport && a.dport == b.dport && a.seq == b.seq &&
         bytesEqual(a.da, b.da, 6u) && bytesEqual(a.sa, b.sa, 6u) &&
         bytesEqual(a.src6, b.src6, 16u) && bytesEqual(a.dst6, b.dst6, 16u);
}

struct AwdlHwRuntime {
  bool configuredEnabled = false;
  uint32_t operMode = 0;
  uint32_t dpMode = kHwdpModeCoex;
  bool quiescing = false;
  bool macValid = false;
  bool protoInited = false;
  bool hwdpActive = false;
  uint32_t hwdpFreqMhz = 0;
  uint8_t hwdpBwMhz = 0;
  uint8_t selfMac[6] = {};
  uint8_t masterMac[6] = {};
  uint8_t isMaster = 1;
  uint8_t distToMaster = 0;
  uint32_t masterCounter = 0;
  uint32_t selfMetric = 60u;
  uint32_t masterMetric = 60u;
  uint8_t chanseq[16] = {149u, 0u, 149u, 0u, 0u, 0u, 0u, 0u, 6u, 0u, 149u, 0u, 0u, 0u, 0u, 0u};

  uint16_t actionSeq = 0;
  uint64_t hwdpCoexHoldUntilMs = 0;
  uint64_t hwdpXferStartMs = 0;
  uint64_t hwdpXferPauseUntilMs = 0;
  uint64_t xferLockUntilMs = 0;
  uint64_t activePeerBoostUntilMs = 0;
  uint64_t discoveryBoostUntilMs = 0;
  uint64_t lastMgmtRxMs = 0;

  uint32_t txPsf = 0, txMif = 0, rxPsf = 0, rxMif = 0, txData = 0, rxData = 0, rxDropped = 0;
  uint32_t rxActionDedupDrops = 0, rxRawActions = 0;
  uint32_t txUcCount = 0, txGroupCount = 0, txUcPeerOnCount = 0, txTcpDedupDrops = 0, txAckCoalesced = 0;
  uint32_t rxSelfEchoDrops = 0, rxThirdPartyDrops = 0;
  uint32_t bulkUcCount = 0;
  uint64_t bulkUcLastMs = 0;
  uint8_t bulkUcPeer[6] = {};
  uint32_t hwdpLockedFreqMhz = 0;
  uint32_t hwdpPendingFreqMhz = 0;
  uint64_t hwdpPendingFreqAtMs = 0;
  uint64_t hwdpBaSettledMs = 0;
  uint32_t hwdpPeerMapSeq = 0;
  uint32_t hwdpReoRemoved = 0;
  bool hwdpReoRemoveSent = false;
  bool hwdpLowLatApplied = false;
  uint8_t hwdpStaDozeApplied = 0;
  uint8_t hwdpRateLevel = 0;
  uint8_t hwdpRateApplied = 0xffu;
  uint8_t hwdpRateBadStreak = 0;
  uint8_t hwdpRateGoodStreak = 0;
  uint64_t hwdpRateCheckMs = 0;
  uint32_t hwdpRateLastAcked = 0, hwdpRateLastNotAcked = 0;
  bool hwdpOnlyHeldAck = false;
  uint32_t hwdpDelbaSent = 0;
  uint32_t hwdpDelbaComplSeq = 0;
  uint32_t hwdpTxAddbaEvt = 0, hwdpTxDelbaEvt = 0, hwdpTxAddbaLastSt = 0;
  uint32_t hwdpFwTxRate = 0, hwdpFwTxFrames = 0, hwdpFwRetries = 0, hwdpFwFailures = 0;
  uint32_t hwdpMgmtTxOk = 0, hwdpMgmtTxFail = 0, hwdpMgmtLastSt = 0;
  uint32_t baTxComplOk = 0, baTxComplFail = 0, baTxLastSt = 0;
  uint32_t hwdpMgmtRxAct = 0, hwdpMgmtRxBa = 0, hwdpDpRxAct = 0, hwdpDpRxBa = 0;
  uint32_t rxMalformedActions = 0;
  uint32_t hwdpKickouts = 0, hwdpRoamBmiss = 0;
  bool hwdpKickoutPending = false;
  uint16_t hwdpAnchorPeerId = 0xffffu;
  uint16_t hwdpDataPeerId = 0xffffu;

  struct BulkPeerSlot {
    uint8_t mac[6] = {};
    uint32_t frames = 0u;
    uint32_t bytes = 0u;
    uint64_t lastMs = 0u;
    bool used = false;
    bool qualified = false;
  };
  BulkPeerSlot bulkPeers[kAwdlBulkPeersMax];

  void clearBulkPeers()
  {
    for (uint32_t i = 0u; i < kAwdlBulkPeersMax; ++i) bulkPeers[i] = BulkPeerSlot{};
    bulkUcCount = 0u;
    bulkUcLastMs = 0u;
    piano_awdl_memset(bulkUcPeer, 0, 6u);
  }

  bool hasXferPeer(uint64_t nowMs, uint8_t outMac[6]) const
  {
    return hasBulkPeer(nowMs, outMac);
  }

  void noteBulkUc(const uint8_t peer[6], uint32_t len, uint64_t nowMs)
  {
    if (!peer || len <= 512u || (peer[0] & 0x01u) != 0u || !wmiMacUsable(peer)) return;
    if (hwdp.isActive() && bytesEqual(peer, hwdp.peerMac, 6u)) {
      hwdp.lastActivityMs = nowMs;
    }
    int slot = -1;
    int freeSlot = -1;
    int oldestSlot = -1;
    uint64_t oldestMs = ~0ull;
    for (uint32_t i = 0u; i < kAwdlBulkPeersMax; ++i) {
      if (bulkPeers[i].used && bytesEqual(bulkPeers[i].mac, peer, 6u)) {
        slot = int(i);
        break;
      }
      if (!bulkPeers[i].used) {
        if (freeSlot < 0) freeSlot = int(i);
        continue;
      }
      if (hwdp.isActive() && bytesEqual(bulkPeers[i].mac, hwdp.peerMac, 6u)) continue;
      if (bulkPeers[i].lastMs < oldestMs) {
        oldestMs = bulkPeers[i].lastMs;
        oldestSlot = int(i);
      }
    }
    if (slot < 0) {
      slot = freeSlot >= 0 ? freeSlot : (oldestSlot >= 0 ? oldestSlot : 0);
      bulkPeers[slot] = BulkPeerSlot{};
      piano_awdl_memcpy(bulkPeers[slot].mac, peer, 6u);
      bulkPeers[slot].used = true;
    }
    BulkPeerSlot &s = bulkPeers[slot];
    if (s.lastMs && nowMs > s.lastMs + kAwdlBulkWindowMs) {
      s.frames = 0u;
      s.bytes = 0u;
      s.qualified = false;
    }
    ++s.frames;
    s.bytes += len;
    s.lastMs = nowMs;
    if (s.frames >= kAwdlBulkMinFrames && s.bytes >= kAwdlBulkMinBytes) {
      s.qualified = true;
      piano_awdl_memcpy(bulkUcPeer, peer, 6u);
      bulkUcCount = s.frames;
      bulkUcLastMs = nowMs;
    }
  }

  // Select the qualified bulk peer for HWDP vdev 3:
  //   1. While HWDP is active, stay sticky on hwdp.peerMac while it has bulk activity within
  //      kAwdlHwdpPeerStickyMs so background probes from a second Apple device can NEVER trigger peerChanged.
  //   2. Otherwise, pick the freshest peer that has transferred >= kAwdlBulkMinFrames (>512 B) AND
  //      >= kAwdlBulkMinBytes within kAwdlBulkWindowMs.
  bool hasBulkPeer(uint64_t nowMs, uint8_t outMac[6]) const
  {
    auto peerLive = [&](const uint8_t mac[6]) -> bool {
      return wmiMacUsable(mac) && (!protoInited || nw_awdl_proto_find_peer(&proto, mac) != nullptr);
    };
    if (hwdp.isActive() && wmiMacUsable(hwdp.peerMac) && peerLive(hwdp.peerMac)) {
      for (uint32_t i = 0u; i < kAwdlBulkPeersMax; ++i) {
        const BulkPeerSlot &s = bulkPeers[i];
        if (s.used && bytesEqual(s.mac, hwdp.peerMac, 6u) && s.lastMs && nowMs <= s.lastMs + kAwdlHwdpPeerStickyMs) {
          if (outMac) piano_awdl_memcpy(outMac, hwdp.peerMac, 6u);
          return true;
        }
      }
      if (nowMs < hwdp.lastActivityMs + kAwdlHwdpPeerStickyMs) {
        if (outMac) piano_awdl_memcpy(outMac, hwdp.peerMac, 6u);
        return true;
      }
    }
    int best = -1;
    uint64_t bestMs = 0u;
    for (uint32_t i = 0u; i < kAwdlBulkPeersMax; ++i) {
      const BulkPeerSlot &s = bulkPeers[i];
      if (!s.used || !s.qualified || !s.lastMs || nowMs > s.lastMs + kAwdlBulkWindowMs) continue;
      if (!peerLive(s.mac)) continue;
      if (best < 0 || s.lastMs > bestMs) {
        best = int(i);
        bestMs = s.lastMs;
      }
    }
    if (best < 0) return false;
    if (outMac) piano_awdl_memcpy(outMac, bulkPeers[best].mac, 6u);
    return true;
  }
  uint64_t tclTxOk = 0, tclTxErr = 0, tclComplOk = 0, tclComplFail = 0;
  uint32_t coexHolds = 0, icmpv6Ignored = 0;

  uint16_t serviceTlvsLen = 0;
  uint8_t serviceTlvs[PIANO_WIFI_AWDL_SERVICE_TLVS_MAX];

  struct nw_awdl_proto proto;
  AwdlActionDedupSlot rxActionDedup[kAwdlActionDedupSlots];
  uint8_t rxActionDedupNext = 0;

  AwdlHwPeer peers[PIANO_WIFI_AWDL_MAX_PEERS];
  AwdlBaManager ba;
  MonitorVdevEngine mon;
  P2pRocEngine roc;
  AwdlHwdpEngine hwdp;
  ReinjectDedup dedup;
  CeRing sw2wbm;

  uint32_t hwdpTxRequeued = 0, hwdpTxRetryDrop = 0;
  uint64_t hwdpRetryBackoffUntilMs = 0;
  AwdlRetrySlot retryRing[kAwdlRetryRingSlots];
  uint32_t retryHead = 0, retryTail = 0, retryCount = 0;

  void clearRetryRing()
  {
    retryHead = 0u;
    retryTail = 0u;
    retryCount = 0u;
    hwdpRetryBackoffUntilMs = 0u;
  }

  bool enqueueRetryFrame(const uint8_t *dot11, uint32_t len, uint8_t prevRetries, uint64_t nowMs)
  {
    if (!dot11 || len < 30u || len > kAwdlFrameMax || prevRetries >= kAwdlMaxSwRetries ||
        retryCount >= kAwdlRetryRingSlots) {
      ++hwdpTxRetryDrop;
      return false;
    }
    AwdlRetrySlot &s = retryRing[retryTail];
    s.len = uint16_t(len);
    s.retries = uint8_t(prevRetries + 1u);
    piano_awdl_memcpy(s.frame, dot11, len);
    s.frame[1] |= 0x08u;  // IEEE 802.11 FC Retry bit so peer RX dedup ignores duplicates if ACK was lost
    retryTail = (retryTail + 1u) % kAwdlRetryRingSlots;
    ++retryCount;
    ++hwdpTxRequeued;
    const uint64_t until = nowMs + 10u;
    if (until > hwdpRetryBackoffUntilMs) hwdpRetryBackoffUntilMs = until;
    return true;
  }

  AwdlEthSlot txRing[kAwdlTxRingSlots];
  uint32_t txHead = 0, txTail = 0, txCount = 0, heldPureAckCount = 0, txMgmtRouteCount = 0;

  AwdlEthSlot rxRing[kAwdlRxRingSlots];
  uint32_t rxHead = 0, rxTail = 0, rxCount = 0;

  AwdlAfTxSlot afTxRing[kAwdlAfTxSlots];
  uint32_t afHead = 0, afTail = 0, afCount = 0;

  uint8_t dot11Scratch[kAwdlFrameMax];
  uint8_t rxDeliverScratch[kAwdlEthMax];
  uint8_t ethDecapScratch[kAwdlEthMax];

  void resetAll(const uint8_t primaryMac[6])
  {
    piano_awdl_memset(this, 0, sizeof(*this));
    hwdpRateApplied = 0xffu;
    hwdpAnchorPeerId = 0xffffu;
    hwdpDataPeerId = 0xffffu;
    hwdp.bringupCooldownMs = kAwdlHwdpBringupCooldownMs;
    dpMode = kHwdpModeCoex;
    isMaster = 1u;
    selfMetric = 60u;
    masterMetric = 60u;
    chanseq[0] = 149u; chanseq[2] = 149u; chanseq[8] = 6u; chanseq[10] = 149u;
    if (primaryMac) {
      piano_awdl_derive_mac(primaryMac, selfMac);
      piano_awdl_memcpy(masterMac, selfMac, 6u);
      macValid = wmiMacUsable(selfMac);
      mon.configure(primaryMac);
      roc.setDirectMac(selfMac);
      piano_awdl_memcpy(hwdp.selfMac, selfMac, 6u);
      if (macValid) {
        protoInited = (nw_awdl_proto_init(&proto, selfMac, 0u) == 0);
      }
    }
  }

  void ensureProtoInit(uint64_t nowMs)
  {
    if (!macValid) return;
    if (!protoInited) {
      protoInited = (nw_awdl_proto_init(&proto, selfMac, nowMs) == 0);
    } else if (piano_awdl_memcmp(proto.self_mac, selfMac, 6u) != 0) {
      nw_awdl_proto_set_mac(&proto, selfMac);
    }
  }

  void armDiscoveryBoost(uint64_t nowMs)
  {
    const uint64_t until = nowMs + NW_AWDL_ROC_BOOST_MS;
    if (until > discoveryBoostUntilMs) discoveryBoostUntilMs = until;
  }

  void configureProto(bool enable, uint32_t mode, uint64_t nowMs)
  {
    ensureProtoInit(nowMs);
    if (!protoInited) return;
    nw_awdl_proto_set_enabled(&proto, enable, mode, nowMs);
    if (enable) armDiscoveryBoost(nowMs);
    syncFromProto();
  }

  void setCountryHint(const char cc[2])
  {
    if (!protoInited || !cc) return;
    nw_awdl_proto_set_country(&proto, cc);
    syncFromProto();
  }

  void setChanseqFreqs(const uint16_t *freqsMhz, uint32_t count)
  {
    piano_awdl_memset(chanseq, 0, sizeof(chanseq));
    const uint32_t limit = count > 16u ? 16u : count;
    for (uint32_t i = 0u; i < limit; ++i) {
      const uint32_t f = freqsMhz[i];
      const uint32_t ch = f <= 200u ? f : nw_awdl_freq_to_chan(f);
      chanseq[i] = uint8_t(ch & 0xffu);
    }
    if (protoInited && count > 0u) {
      (void)nw_awdl_proto_set_chanseq_mhz(&proto, freqsMhz, limit);
      syncFromProto();
    }
  }

  void setServiceTlvs(const uint8_t *tlvs, uint32_t length, uint64_t nowMs)
  {
    serviceTlvsLen = uint16_t(length);
    if (length > 0u && tlvs) piano_awdl_memcpy(serviceTlvs, tlvs, length);
    if (protoInited) {
      (void)nw_awdl_proto_set_service_tlvs(&proto, tlvs, length);
      if (length > 0u) armDiscoveryBoost(nowMs);
    }
  }

  void syncFromProto()
  {
    if (!protoInited) return;
    isMaster = nw_awdl_proto_is_master(&proto) ? 1u : 0u;
    distToMaster = uint8_t(proto.election.dist_to_master & 0xffu);
    masterCounter = proto.election.master_counter;
    selfMetric = proto.election.self_metric;
    masterMetric = proto.election.master_metric;
    piano_awdl_memcpy(masterMac, proto.election.master_addr, 6u);
    const uint8_t *seq = proto.active_chanseq[0] ? proto.active_chanseq : proto.idle_chanseq;
    if (seq[0] != 0u) piano_awdl_memcpy(chanseq, seq, sizeof(chanseq));
  }

  uint32_t activePeerCount() const
  {
    if (protoInited && proto.peer_count > 0u) return proto.peer_count;
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
      if (peers[i].inUse) ++cnt;
    }
    return cnt;
  }

  bool isDuplicateAction(const nw_awdl_rx_meta &meta, uint64_t nowMs)
  {
    for (uint32_t i = 0u; i < kAwdlActionDedupSlots; ++i) {
      const AwdlActionDedupSlot &e = rxActionDedup[i];
      if (!e.valid) continue;
      if (e.seqNum == meta.seq_num && e.subtype == meta.awdl_subtype && e.phyTxUs == meta.phy_tx_time_us &&
          bytesEqual(e.sa, meta.sa, 6u) && nowMs >= e.seenMs && (nowMs - e.seenMs) < kAwdlActionDedupWindowMs) {
        ++rxActionDedupDrops;
        return true;
      }
    }
    AwdlActionDedupSlot &dst = rxActionDedup[rxActionDedupNext];
    dst.valid = 1u;
    dst.subtype = meta.awdl_subtype;
    dst.seqNum = meta.seq_num;
    dst.phyTxUs = meta.phy_tx_time_us;
    dst.seenMs = nowMs;
    piano_awdl_memcpy(dst.sa, meta.sa, 6u);
    rxActionDedupNext = uint8_t((rxActionDedupNext + 1u) % kAwdlActionDedupSlots);
    return false;
  }

  PIANO_AWDL_ENG_NOINLINE bool ingestActionFrame(const uint8_t *dot11, uint32_t len, uint32_t freqMhz, int8_t rssiDbm,
                                                 uint64_t nowMs, bool fromMonitorRaw,
                                                 piano_awdl_action_meta &outMeta, uint8_t *outBody,
                                                 uint32_t outBodyCap, uint32_t &outBodyLen)
  {
    outBodyLen = 0u;
    if (!dot11 || len < NW_AWDL_MIN_ACTION_FRAME_LEN || len > NW_AWDL_MAX_FRAME_LEN) return false;
    nw_awdl_rx_meta rxMeta = {};
    const enum nw_mgmt_rx_class cls =
        nw_awdl_classify_rx_frame(dot11, len, freqMhz, rssiDbm, nowMs * 1000ULL, &rxMeta);
    if (cls == NW_MGMT_RX_MALFORMED) {
      if (nw_awdl_is_action_frame(dot11, len)) ++rxMalformedActions;
      return false;
    }
    if (cls != NW_MGMT_RX_AWDL_PSF && cls != NW_MGMT_RX_AWDL_MIF && cls != NW_MGMT_RX_AWDL_ACTION) return false;
    if (macValid && bytesEqual(rxMeta.sa, selfMac, 6u)) return false;
    if (isDuplicateAction(rxMeta, nowMs)) return false;

    if (fromMonitorRaw) ++rxRawActions;
    if (cls == NW_MGMT_RX_AWDL_PSF) ++rxPsf;
    else if (cls == NW_MGMT_RX_AWDL_MIF) ++rxMif;
    lastMgmtRxMs = nowMs;

    ensureProtoInit(nowMs);
    if (protoInited) {
      if (configuredEnabled && !proto.enabled) {
        nw_awdl_proto_set_enabled(&proto, true, operMode ? operMode : kModeUserBridge, nowMs);
      }
      if (nw_awdl_proto_ingest_rx(&proto, &rxMeta, dot11, len, nowMs) == 0) {
        syncFromProto();
      }
    }
    touchPeer(rxMeta.sa, rssiDbm, freqMhz, rxMeta.awdl_version, 60u, nowMs);

    const uint8_t sidx = socialIndexOfFreq(freqMhz);
    if (sidx < 3u) {
      roc.preferredSocialIdx = sidx;
      roc.preferredUntilMs = nowMs + kMaxPrefTtlMs;
    }

    if (outBody && len > 24u && (len - 24u) <= outBodyCap) {
      outBodyLen = len - 24u;
      piano_awdl_memcpy(outBody, dot11 + 24u, outBodyLen);
      piano_awdl_memset(&outMeta, 0, sizeof(outMeta));
      piano_awdl_memcpy(outMeta.src_mac, rxMeta.sa, 6u);
      piano_awdl_memcpy(outMeta.bssid, rxMeta.bssid, 6u);
      outMeta.freq_mhz = freqMhz;
      outMeta.rssi_dbm = rssiDbm;
      outMeta.rx_ts_us = nowMs * 1000ULL;
    }
    return true;
  }

  PIANO_AWDL_ENG_NOINLINE uint32_t buildSyncActionFrame(bool isMif, uint64_t nowMs, uint8_t *outBuf, uint32_t outCap)
  {
    ensureProtoInit(nowMs);
    if (!protoInited || !outBuf || outCap < NW_AWDL_MIN_ACTION_FRAME_LEN) return 0u;
    if (configuredEnabled && !proto.enabled) {
      nw_awdl_proto_set_enabled(&proto, true, operMode ? operMode : kModeUserBridge, nowMs);
    }
    size_t flen = 0u;
    const uint64_t nowUs = nowMs * 1000ULL;
    const int rc = isMif ? nw_awdl_proto_build_mif(&proto, nowUs, outBuf, outCap, &flen)
                         : nw_awdl_proto_build_psf(&proto, nowUs, outBuf, outCap, &flen);
    return (rc == 0) ? uint32_t(flen) : 0u;
  }

  // Lock-free wake hints read by waitForTx() / main loop while piano_wifi_net_awdl_tx_mbuf() updates txCount.
  bool hasPendingTxAtomic() const { return __atomic_load_n(&txCount, __ATOMIC_ACQUIRE) > 0u; }
  bool hasPendingRxAtomic() const { return __atomic_load_n(&rxCount, __ATOMIC_ACQUIRE) > 0u; }
  bool onlyHeldAckAtomic() const { return __atomic_load_n(&hwdpOnlyHeldAck, __ATOMIC_ACQUIRE); }
  bool hwdpActiveAtomic() const
  {
    return __atomic_load_n(reinterpret_cast<const uint8_t *>(&hwdp.state), __ATOMIC_ACQUIRE) ==
           uint8_t(HwdpState::kActive);
  }
  bool hwdpNotIdleAtomic() const
  {
    return __atomic_load_n(reinterpret_cast<const uint8_t *>(&hwdp.state), __ATOMIC_ACQUIRE) !=
           uint8_t(HwdpState::kIdle);
  }

  // Zero-scratch bulk TX commit: caller already copied len (>128 B, cannot be a pure TCP ACK or
  // background ICMPv6 NDP/MLD <= 128 B) directly into txRing[txTail].frame while holding gAwdlLock.
  PIANO_AWDL_ENG_NOINLINE bool commitDirectBulkTx(uint32_t len, uint64_t nowMs, uint64_t nowUs = 0u)
  {
    if (len <= 128u || len > kAwdlEthMax || txCount >= kAwdlTxRingSlots) return false;
    AwdlEthSlot &s = txRing[txTail];
    const uint8_t *eth = s.frame;
    noteBulkUc(eth, len, nowMs);
    if (protoInited) (void)nw_awdl_proto_note_tx_eth(&proto, eth, len, nowMs);
    armDiscoveryBoost(nowMs);
    if (AwdlCoexPolicy::isActiveIpv6UnicastSession(eth, len, selfMac, false)) {
      activePeerBoostUntilMs = nowMs + kActivePeerBoostMs;
    }
    if (AwdlCoexPolicy::isXferTriggerEth(eth, len)) {
      if (hwdpActive || dpMode == kHwdpModeCoex) {
        hwdpCoexHoldUntilMs = nowMs + kCoexHoldMs;
        ++coexHolds;
      }
    }
    if (heldPureAckCount > 0u && txCount > 0u) {
      for (uint32_t i = 0u; i < txCount; ++i) {
        txRing[(txHead + i) % kAwdlTxRingSlots].isPureAck = 0u;
      }
      heldPureAckCount = 0u;
      __atomic_store_n(&hwdpOnlyHeldAck, false, __ATOMIC_RELEASE);
    }
    s.len = uint16_t(len);
    s.ackCoalesced = 0u;
    s.isPureAck = 0u;
    const bool mgmtRoute = ((eth[0] & 0x01u) != 0u) || !hwdp.isPeerReady(eth);
    s.isMgmtRoute = mgmtRoute ? 1u : 0u;
    if (mgmtRoute) ++txMgmtRouteCount;
    s.queuedMs = nowMs;
    s.queuedUs = nowUs ? nowUs : (nowMs * 1000ULL);
    txTail = (txTail + 1u) % kAwdlTxRingSlots;
    __atomic_store_n(&txCount, txCount + 1u, __ATOMIC_RELEASE);
    return true;
  }

  PIANO_AWDL_ENG_NOINLINE bool enqueueTxEth(const uint8_t *eth, uint32_t len, uint64_t nowMs, uint64_t nowUs = 0u)
  {
    if (!eth || len < 14u || len > kAwdlEthMax) return false;
    noteBulkUc(eth, len, nowMs);
    if (protoInited) (void)nw_awdl_proto_note_tx_eth(&proto, eth, len, nowMs);
    if (AwdlCoexPolicy::isBackgroundIcmpv6NdpMld(eth, len)) {
      // Background NDP/MLD (RS/RA/NS/NA/MLD types 130..143): transmit normally when on-channel
      // without waking AWDL discoveryBoost or extending HWDP coex timers.
      ++icmpv6Ignored;
    } else {
      armDiscoveryBoost(nowMs);
      if (AwdlCoexPolicy::isActiveIpv6UnicastSession(eth, len, selfMac, false)) {
        activePeerBoostUntilMs = nowMs + kActivePeerBoostMs;
      }
      if (AwdlCoexPolicy::isXferTriggerEth(eth, len)) {
        if (hwdpActive || dpMode == kHwdpModeCoex) {
          hwdpCoexHoldUntilMs = nowMs + kCoexHoldMs;
          ++coexHolds;
        }
      }
    }
    // On active HWDP, coalesce strictly-advancing pure cumulative TCP ACKs in-place (preserving the
    // initial queuedUs so the 250 us hold-off deadline cannot starve) to eliminate half-duplex ACK
    // queue bufferbloat (never merges DupACKs, SACKs, SYN/FIN/RST, or data frames).
    bool incomingPureAck = false;
    if (hwdp.isActive()) {
      AwdlPureTcpAckKey newAck;
      incomingPureAck = extractPureTcpAck(eth, len, newAck);
      bool flushHeld = !incomingPureAck;
      if (incomingPureAck && heldPureAckCount > 0u && txCount > 0u) {
        constexpr uint32_t ackCap = 12u;
        for (uint32_t i = 0u; i < txCount; ++i) {
          const uint32_t idx = (txHead + i) % kAwdlTxRingSlots;
          AwdlEthSlot &existing = txRing[idx];
          if (!existing.isPureAck) continue;
          AwdlPureTcpAckKey oldAck;
          if (extractPureTcpAck(existing.frame, existing.len, oldAck) && pureTcpAckSameFlow(newAck, oldAck)) {
            if (int32_t(newAck.ack - oldAck.ack) > 0) {
              existing.len = uint16_t(len);
              if (existing.ackCoalesced < 255u) ++existing.ackCoalesced;
              if (existing.ackCoalesced >= ackCap) __atomic_store_n(&hwdpOnlyHeldAck, false, __ATOMIC_RELEASE);
              piano_awdl_memcpy(existing.frame, eth, len);
              ++txAckCoalesced;
              return true;
            }
            // DupACK or non-advancing ACK on same flow: release held ACKs and transmit immediately (strict FIFO).
            incomingPureAck = false;
            flushHeld = true;
            break;
          }
        }
      }
      if (flushHeld && heldPureAckCount > 0u && txCount > 0u) {
        for (uint32_t i = 0u; i < txCount; ++i) {
          txRing[(txHead + i) % kAwdlTxRingSlots].isPureAck = 0u;
        }
        heldPureAckCount = 0u;
        __atomic_store_n(&hwdpOnlyHeldAck, false, __ATOMIC_RELEASE);
      }
    } else {
      AwdlUcTcpKey newKey;
      if (extractUcTcpKey(eth, len, newKey)) {
        for (uint32_t i = 0u; i < txCount; ++i) {
          const uint32_t idx = (txHead + i) % kAwdlTxRingSlots;
          AwdlEthSlot &existing = txRing[idx];
          AwdlUcTcpKey oldKey;
          if (extractUcTcpKey(existing.frame, existing.len, oldKey) && ucTcpKeysEqual(newKey, oldKey)) {
            existing.len = uint16_t(len);
            existing.queuedMs = nowMs;
            existing.queuedUs = nowUs ? nowUs : (nowMs * 1000ULL);
            piano_awdl_memcpy(existing.frame, eth, len);
            ++txTcpDedupDrops;
            return true;
          }
        }
      }
    }
    if (txCount >= kAwdlTxRingSlots) return false;
    AwdlEthSlot &s = txRing[txTail];
    s.len = uint16_t(len);
    s.ackCoalesced = 0u;
    s.isPureAck = incomingPureAck ? 1u : 0u;
    if (incomingPureAck) ++heldPureAckCount;
    const bool mgmtRoute = ((eth[0] & 0x01u) != 0u) || !hwdp.isPeerReady(eth);
    s.isMgmtRoute = mgmtRoute ? 1u : 0u;
    if (mgmtRoute) ++txMgmtRouteCount;
    s.queuedMs = nowMs;
    s.queuedUs = nowUs ? nowUs : (nowMs * 1000ULL);
    piano_awdl_memcpy(s.frame, eth, len);
    txTail = (txTail + 1u) % kAwdlTxRingSlots;
    __atomic_store_n(&txCount, txCount + 1u, __ATOMIC_RELEASE);
    return true;
  }

  bool isRxDataAddressedToUs(const uint8_t *eth, uint32_t len)
  {
    if (!eth || len < 14u) return false;
    if (macValid && bytesEqual(eth + 6u, selfMac, 6u)) {
      ++rxSelfEchoDrops;
      return false;
    }
    if ((eth[0] & 0x01u) == 0u && macValid && !bytesEqual(eth, selfMac, 6u)) {
      ++rxThirdPartyDrops;
      return false;
    }
    return true;
  }

  void removeTxAt(uint32_t pick)
  {
    if (pick >= txCount) return;
    const AwdlEthSlot &victim = txRing[(txHead + pick) % kAwdlTxRingSlots];
    if (victim.isPureAck && heldPureAckCount > 0u) --heldPureAckCount;
    if (victim.isMgmtRoute && txMgmtRouteCount > 0u) --txMgmtRouteCount;
    if (pick == 0u) {
      txHead = (txHead + 1u) % kAwdlTxRingSlots;
    } else {
      for (uint32_t i = pick; i + 1u < txCount; ++i) {
        const uint32_t dst = (txHead + i) % kAwdlTxRingSlots;
        const uint32_t src = (txHead + i + 1u) % kAwdlTxRingSlots;
        txRing[dst] = txRing[src];
      }
      txTail = (txTail + kAwdlTxRingSlots - 1u) % kAwdlTxRingSlots;
    }
    __atomic_store_n(&txCount, txCount - 1u, __ATOMIC_RELEASE);
  }

  bool isTxSlotReadyOnFreq(const AwdlEthSlot &slot, uint32_t targetFreq, uint64_t nowUs) const
  {
    if (slot.len < 14u) return true;
    if ((slot.frame[0] & 0x01u) != 0u) return true;
    if (!protoInited) return true;
    // Relax the 8 ms slot-tail guard for handshake / TCP SYN / port 8770 / non-xfer-lock frames
    // (Snapdragon-Hackintosh Ath12kWifi-awdl-no-icmpv6-wake.patch).
    const bool strictNext8ms =
        (xferLockUntilMs > (nowUs / 1000ULL)) && !AwdlCoexPolicy::isFastHandshakeEth(slot.frame, slot.len);
    return nw_awdl_proto_peer_ready_on_chan_ex(&proto, slot.frame, targetFreq, nowUs, strictNext8ms);
  }

  // Non-blocking initiator ADDBA negotiation for active unicast TX peers:
  // registers BA peers and initiates ADDBA on non-blind social channels WITHOUT ever blocking
  // unicast TX (no needInitiatorBaWait deadlock). Returns true if an ADDBA Request was sent.
  template <class TxMgmtFn>
  bool pollUnicastBaInitiator(uint64_t nowMs, bool baChanOk, bool staAssoc, uint32_t staFreqMhz,
                              uint32_t baFreqMhz, bool txInFlight, TxMgmtFn txMgmt, bool hwdpActive = false)
  {
    if (txCount == 0u) return false;
    const bool onActionOkChan = hwdpActive || !(staAssoc && staFreqMhz >= 5180u && baFreqMhz == staFreqMhz);
    const uint32_t scanN = txCount < 4u ? txCount : 4u;
    for (uint32_t i = 0u; i < scanN; ++i) {
      const uint32_t idx = (txHead + i) % kAwdlTxRingSlots;
      const AwdlEthSlot &slot = txRing[idx];
      if (slot.len < 14u || (slot.frame[0] & 0x01u) != 0u) continue;
      uint8_t daCopy[6];
      piano_awdl_memcpy(daCopy, slot.frame, 6u);
      const int pidx = ba.ensurePeer(daCopy, hwdpBwMhz >= 80u, 2u);
      if (pidx >= 0 && baChanOk && !txInFlight) {
        if (ba.pollInitiatorAddba(daCopy, nowMs, onActionOkChan, selfMac, actionSeq, txMgmt)) {
          return true;
        }
      }
    }
    return false;
  }

  uint32_t pickReadyTxIndex(uint32_t targetFreq, uint64_t nowUs) const
  {
    for (uint32_t i = 0u; i < txCount; ++i) {
      const uint32_t idx = (txHead + i) % kAwdlTxRingSlots;
      if (isTxSlotReadyOnFreq(txRing[idx], targetFreq, nowUs)) return i;
    }
    return txCount;
  }

  void dropStaleTx(uint32_t targetFreq, uint64_t nowMs, uint64_t nowUs)
  {
    uint32_t i = 0u;
    while (i < txCount) {
      const uint32_t idx = (txHead + i) % kAwdlTxRingSlots;
      const AwdlEthSlot &slot = txRing[idx];
      const bool stale = nowMs >= slot.queuedMs && (nowMs - slot.queuedMs) >= kStaleTxDropMs;
      const bool readyNow = (targetFreq != 0u) && isTxSlotReadyOnFreq(slot, targetFreq, nowUs);
      if (stale && !readyNow) {
        removeTxAt(i);
        continue;
      }
      ++i;
    }
  }

  uint32_t preferredTxFreqForHead(uint64_t nowUs, uint8_t staSocialIdx) const
  {
    if (txCount > 0u && protoInited) {
      const AwdlEthSlot &front = txRing[txHead];
      const uint32_t f = nw_awdl_proto_preferred_tx_freq_mhz(&proto, front.frame, nowUs);
      if (isSocialFreq(f)) return f;
    }
    if (roc.isRocActive() && isSocialFreq(roc.activeFreqMhz)) return roc.activeFreqMhz;
    if (roc.preferredSocialIdx < 3u && (nowUs / 1000ULL) < roc.preferredUntilMs) {
      return kSocialFreqs[roc.preferredSocialIdx];
    }
    if (staSocialIdx < 3u) return kSocialFreqs[staSocialIdx];
    return kSocialFreqs[2];
  }

  uint32_t effectiveStatusFreqMhz(uint64_t nowMs) const
  {
    if (!configuredEnabled) return 0u;
    if (roc.activeFreqMhz != 0u) return roc.activeFreqMhz;
    if (hwdpActive && hwdpFreqMhz != 0u) return hwdpFreqMhz;
    if (protoInited) {
      const uint32_t cur = nw_awdl_proto_current_freq_mhz(&proto, nowMs);
      if (cur != 0u) return cur;
      if (proto.preferred_5g_freq_mhz != 0u) return proto.preferred_5g_freq_mhz;
    }
    if (hwdpFreqMhz != 0u) return hwdpFreqMhz;
    return kSocialFreqs[2];
  }

  PIANO_AWDL_ENG_NOINLINE bool enqueueRxEth(const uint8_t *eth, uint32_t len, uint64_t nowMs)
  {
    if (!eth || len < 14u || len > kAwdlEthMax) return false;
    noteBulkUc(eth + 6u, len, nowMs);
    if (protoInited) (void)nw_awdl_proto_note_rx_eth(&proto, eth, len, nowMs);
    touchPeer(eth + 6u, -50, hwdpFreqMhz, 0xa2u, 60u, nowMs);
    if (AwdlCoexPolicy::isBackgroundIcmpv6NdpMld(eth, len)) {
      ++icmpv6Ignored;
    } else if (AwdlCoexPolicy::isActiveIpv6UnicastSession(eth, len, selfMac, true)) {
      activePeerBoostUntilMs = nowMs + kActivePeerBoostMs;
      if (AwdlCoexPolicy::isXferTriggerEth(eth, len)) {
        if (hwdpActive || dpMode == kHwdpModeCoex) {
          hwdpCoexHoldUntilMs = nowMs + kCoexHoldMs;
          ++coexHolds;
        }
      }
    }
    if (rxCount >= kAwdlRxRingSlots) {
      ++rxDropped;
      return false;
    }
    AwdlEthSlot &s = rxRing[rxTail];
    s.len = uint16_t(len);
    s.queuedMs = nowMs;
    piano_awdl_memcpy(s.frame, eth, len);
    rxTail = (rxTail + 1u) % kAwdlRxRingSlots;
    __atomic_store_n(&rxCount, rxCount + 1u, __ATOMIC_RELEASE);
    return true;
  }

  bool enqueueAfTx(const uint8_t dstMac[6], uint32_t freqMhz, const uint8_t *body, uint32_t len, uint64_t nowMs = 0u)
  {
    if (!dstMac || !body || len < 16u || len > PIANO_WIFI_AWDL_SERVICE_TLVS_MAX) return false;
    if (afCount >= kAwdlAfTxSlots) return false;
    AwdlAfTxSlot &s = afTxRing[afTail];
    s.freqMhz = freqMhz;
    s.len = uint16_t(len);
    piano_awdl_memcpy(s.dstMac, dstMac, 6u);
    piano_awdl_memcpy(s.body, body, len);
    afTail = (afTail + 1u) % kAwdlAfTxSlots;
    ++afCount;
    if (nowMs) armDiscoveryBoost(nowMs);
    return true;
  }

  void touchPeer(const uint8_t mac[6], int8_t rssi, uint32_t freqMhz, uint8_t ver, uint32_t metric, uint64_t nowMs)
  {
    if (!mac || (mac[0] & 0x01u) != 0u || bytesEqual(mac, selfMac, 6u)) return;
    int freeIdx = -1;
    int oldestIdx = 0;
    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
      if (peers[i].inUse && bytesEqual(peers[i].mac, mac, 6u)) {
        peers[i].rssiDbm = rssi;
        if (freqMhz) peers[i].lastFreqMhz = freqMhz;
        if (ver) peers[i].version = ver;
        if (metric) peers[i].metric = metric;
        peers[i].lastSeenMs = nowMs;
        return;
      }
      if (!peers[i].inUse && freeIdx < 0) freeIdx = int(i);
      if (peers[i].inUse && peers[i].lastSeenMs < peers[oldestIdx].lastSeenMs) oldestIdx = int(i);
    }
    const uint32_t slot = (freeIdx >= 0) ? uint32_t(freeIdx) : uint32_t(oldestIdx);
    AwdlHwPeer &p = peers[slot];
    p.inUse = 1u;
    piano_awdl_memcpy(p.mac, mac, 6u);
    p.rssiDbm = rssi;
    p.lastFreqMhz = freqMhz;
    p.version = ver;
    p.metric = metric ? metric : 60u;
    p.lastSeenMs = nowMs;
  }

  PIANO_AWDL_ENG_NOINLINE void pruneAndElect(uint64_t nowMs)
  {
    if (protoInited && proto.enabled) {
      (void)nw_awdl_proto_expire_peers(&proto, nowMs);
      syncFromProto();
    }

    uint8_t legacyMaster[6];
    piano_awdl_memcpy(legacyMaster, selfMac, 6u);
    uint32_t legacyMetric = selfMetric;
    uint8_t legacyIsMaster = 1u;
    uint8_t legacyDist = 0u;

    for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
      AwdlHwPeer &p = peers[i];
      if (!p.inUse) continue;
      if (nowMs >= p.lastSeenMs + kAwdlPeerStaleMs) {
        uint8_t staleMac[6];
        piano_awdl_memcpy(staleMac, p.mac, 6u);
        p = AwdlHwPeer{};
        ba.dropPeer(staleMac);
        continue;
      }
      const int cmp = piano_awdl_memcmp(p.mac, legacyMaster, 6u);
      if (p.metric > legacyMetric || (p.metric == legacyMetric && cmp > 0)) {
        legacyMetric = p.metric;
        piano_awdl_memcpy(legacyMaster, p.mac, 6u);
        legacyIsMaster = 0u;
        legacyDist = 1u;
      }
    }

    // Use nw_awdl_proto election when protocol peers exist; fall back to legacy table otherwise.
    if (!(protoInited && proto.peer_count > 0u)) {
      piano_awdl_memcpy(masterMac, legacyMaster, 6u);
      masterMetric = legacyMetric;
      isMaster = legacyIsMaster;
      distToMaster = legacyDist;
    }
  }

  // Returns true if in STA blind channel > 4.5s without MIF/PSF and pauses xfer_lock for 250ms.
  // Bypassed under active HWDP so high-throughput transfers do not suffer periodic 250ms stalls.
  bool stepBlindChannelBreath(bool staConnected, uint32_t staFreqMhz, uint32_t drainedRx, uint64_t nowMs)
  {
    if (hwdp.isActive()) return false;
    const bool inBlindChan = staConnected && staFreqMhz >= 5180u && hwdpActive && hwdpFreqMhz == staFreqMhz;
    bool xferLockedNow = xferLockUntilMs > nowMs;
    if (xferLockedNow && inBlindChan && hwdpXferStartMs > 0u &&
        nowMs >= hwdpXferStartMs && (nowMs - hwdpXferStartMs) >= kBlindChanStallMs &&
        nowMs >= lastMgmtRxMs && (nowMs - lastMgmtRxMs) >= kBlindChanNoMgmtMs) {
      xferLockUntilMs = 0u;
      hwdpXferStartMs = 0u;
      hwdpXferPauseUntilMs = nowMs + kBlindChanPauseMs;
      return true;
    }
    if (nowMs >= hwdpXferPauseUntilMs) {
      const bool anyBaReady = ba.isAnyPeerBaReady(nowMs);
      const bool wantEnter = (drainedRx >= 4u || txCount >= 4u) && anyBaReady;
      const bool wantRenew = xferLockedNow && (drainedRx > 0u || txCount > 0u);
      if (wantEnter || wantRenew) {
        if (!xferLockedNow) hwdpXferStartMs = nowMs;
        xferLockUntilMs = nowMs + kXferLockMs;
        if (dpMode == kHwdpModeCoex && staConnected) {
          hwdpCoexHoldUntilMs = nowMs + kCoexHoldMs;
        }
      }
    }
    return false;
  }

  void fillStatus(piano_awdl_status &out, uint64_t nowMs) const
  {
    piano_awdl_memset(&out, 0, sizeof(out));
    out.enabled = configuredEnabled ? 1u : 0u;
    out.is_master = isMaster;
    out.dist_to_master = distToMaster;
    out.ch6_active = (roc.activeFreqMhz > 0u && roc.activeFreqMhz < 4000u) ? 1u : 0u;
    out.master_counter = masterCounter;
    out.self_metric = selfMetric;
    out.master_metric = masterMetric;
    piano_awdl_memcpy(out.master_mac, masterMac, 6u);
    const uint32_t effFreq = effectiveStatusFreqMhz(nowMs);
    out.current_freq_mhz = uint16_t(effFreq);
    piano_awdl_memcpy(out.chanseq, chanseq, sizeof(out.chanseq));
    uint32_t cnt = 0u;
    if (protoInited && proto.peer_count > 0u) {
      for (uint32_t i = 0u; i < NW_AWDL_MAX_PEERS && cnt < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
        const nw_awdl_peer &pp = proto.peers[i];
        if (!pp.in_use) continue;
        piano_awdl_peer_info &dst = out.peers[cnt++];
        piano_awdl_memcpy(dst.mac, pp.mac, 6u);
        dst.rssi_dbm = pp.rssi_dbm;
        dst.version = pp.version ? pp.version : NW_AWDL_TLV_VERSION_VALUE;
        dst.last_freq_mhz = pp.last_freq_mhz;
        dst.age_ms = nowMs >= pp.last_seen_ms ? uint32_t(nowMs - pp.last_seen_ms) : 0u;
        dst.metric = pp.election.self_metric ? pp.election.self_metric : NW_AWDL_DEFAULT_METRIC;
      }
    } else {
      for (uint32_t i = 0u; i < PIANO_WIFI_AWDL_MAX_PEERS && cnt < PIANO_WIFI_AWDL_MAX_PEERS; ++i) {
        if (!peers[i].inUse) continue;
        piano_awdl_peer_info &dst = out.peers[cnt++];
        piano_awdl_memcpy(dst.mac, peers[i].mac, 6u);
        dst.rssi_dbm = peers[i].rssiDbm;
        dst.version = peers[i].version;
        dst.last_freq_mhz = peers[i].lastFreqMhz;
        dst.age_ms = nowMs >= peers[i].lastSeenMs ? uint32_t(nowMs - peers[i].lastSeenMs) : 0u;
        dst.metric = peers[i].metric;
      }
    }
    out.peer_count = cnt;
    out.tx_psf = txPsf;
    out.tx_mif = txMif;
    out.rx_psf = rxPsf;
    out.rx_mif = rxMif;
    out.tx_data = txData;
    out.rx_data = rxData;
    out.rx_dropped = rxDropped;

    out.dp.dp_mode = dpMode;
    out.dp.vdev_active = hwdpActive ? 1u : (roc.isRocActive() ? 1u : 0u);
    out.dp.vdev_freq_mhz = effFreq;
    out.dp.vdev_bw_mhz = hwdpActive ? hwdpBwMhz : (effFreq ? 20u : 0u);
    out.dp.peers = ba.activePeerCount();
    out.dp.tcl_tx_ok = tclTxOk;
    out.dp.tcl_tx_err = tclTxErr;
    out.dp.tcl_compl_ok = tclComplOk;
    out.dp.tcl_compl_fail = tclComplFail;
    out.dp.ba_req_rx = ba.reqRx;
    out.dp.ba_resp_tx = ba.respTx;
    out.dp.ba_req_tx = ba.reqTx;
    out.dp.ba_resp_rx = ba.respRx;
    out.dp.ba_delba_rx = ba.delbaRx;
    out.dp.mon_err_entries = mon.errEntries;
    out.dp.mon_reinject_ok = mon.reinjectOk;
    out.dp.mon_reinject_dup = mon.reinjectDup;
    out.dp.mon_raw_awdl = mon.rawToAwdl;
    out.dp.sw2wbm_returned = mon.sw2wbmReturned;
    out.dp.sw2wbm_full = mon.sw2wbmFull;
    out.dp.coex_holds = coexHolds;
    out.dp.icmpv6_ignored = icmpv6Ignored;
  }
};

}  // namespace awdl
}  // namespace pianowifi
