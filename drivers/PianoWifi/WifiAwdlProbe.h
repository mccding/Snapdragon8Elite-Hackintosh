// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only Phase 2a AWDL/P2P diagnostics for PianoWifi:
//   1. Accumulates WMI_SERVICE_READY (0x00001, 4 bits/word) and
//      WMI_SERVICE_AVAILABLE (0x00003, 0x22f 32 bits/word + optional ext2) bitmaps.
//   2. Passively classifies IEEE 802.11 Vendor Action (OUI 00:17:F2, type 0x08)
//      PSF/MIF frames on kWmiEvtMgmtRx (0x07001) without TX, extra VDEV, or
//      altering existing STA/BA/scan paths.
// Strictly freestanding C++, zero heap allocation, <= 256 B stack per call.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "WifiHw.h"
#include "WifiWmi.h"

namespace pianowifi {
namespace awdlp2a {

constexpr uint8_t kDot11FcTypeMgmtAction = 0xd0u;
constexpr uint8_t kDot11CategoryVendorSpecific = 0x7fu;
constexpr uint8_t kAppleOui[3] = {0x00u, 0x17u, 0xf2u};
constexpr uint8_t kAwdlHdrType = 0x08u;
constexpr uint8_t kAwdlVersion10 = 0x10u;
constexpr uint8_t kAwdlSubtypePsf = 0x00u;
constexpr uint8_t kAwdlSubtypeMif = 0x03u;

constexpr uint32_t kVendorActionPrefixBytes = 4u;
constexpr uint32_t kAwdlFixedHeaderBytes = 12u;
constexpr uint32_t kAwdlActionFrameHeaderBytes =
    kDot11HeaderBytes + kVendorActionPrefixBytes + kAwdlFixedHeaderBytes;  // 40 B
constexpr uint32_t kMaxAwdlFrameBytes = 1500u;

// Upstream Linux drivers/net/wireless/ath/ath12k/wmi.h enum wmi_tlv_service.
constexpr uint32_t kWmiSvcReadyBitsPerWord = 4u;
constexpr uint32_t kWmiSvcMaxBase = 128u;
constexpr uint32_t kWmiSvcMaxExt = 256u;
constexpr uint32_t kWmiSvcSegWords = 4u;
constexpr uint32_t kWmiSvcPackedWords = 24u;  // 768 bits packed 32 bits/word (base + ext1 + up to 16 ext2 words)

constexpr uint32_t kSvcNan = 52u;
constexpr uint32_t kSvcDbs = 70u;
constexpr uint32_t kSvcMgmtTxWmi = 76u;
constexpr uint32_t kSvcP2pListenOffload = 106u;
constexpr uint32_t kSvcMultiVdevRestart = 120u;
constexpr uint32_t kSvcOffchanTxWmi = 123u;
constexpr uint32_t kSvcVdevLimitOffchan = 130u;
constexpr uint32_t kSvcOffchanDataTid = 144u;
constexpr uint32_t kSvcRxPromiscEnable = 145u;
constexpr uint32_t kSvcSpoofMac = 155u;
constexpr uint32_t kSvcMcc = 159u;

inline uint16_t getLe16(const uint8_t *p)
{
  return uint16_t(uint16_t(p[0]) | (uint16_t(p[1]) << 8u));
}

inline uint32_t getLe32(const uint8_t *p)
{
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8u) | (uint32_t(p[2]) << 16u) |
         (uint32_t(p[3]) << 24u);
}

inline void copyBytes(uint8_t *dst, const uint8_t *src, size_t n)
{
  for (size_t i = 0; i < n; ++i) dst[i] = src[i];
}

struct WmiServiceCaps {
  bool readySeen = false;
  bool availSeen = false;
  uint32_t readyBitmapWords = 0;
  uint32_t availEvents = 0;
  uint32_t availSegOffset = 0;
  uint32_t availExt2Words = 0;
  uint32_t bits[kWmiSvcPackedWords] = {};

  void reset()
  {
    readySeen = false;
    availSeen = false;
    readyBitmapWords = 0;
    availEvents = 0;
    availSegOffset = 0;
    availExt2Words = 0;
    for (uint32_t i = 0; i < kWmiSvcPackedWords; ++i) bits[i] = 0u;
  }
};

struct WmiP2pCaps {
  bool nan = false;
  bool dbs = false;
  bool mgmtTxWmi = false;
  bool p2pListenOffload = false;
  bool multiVdevRestart = false;
  bool offchanTxWmi = false;
  bool vdevLimitOffchan = false;
  bool offchanDataTid = false;
  bool rxPromiscEnable = false;
  bool spoofMac = false;
  bool mcc = false;
};

inline bool testServiceBit(const uint32_t *words, uint32_t wordCount, uint32_t bit)
{
  const uint32_t widx = bit >> 5u;
  if (!words || widx >= wordCount) return false;
  return ((words[widx] >> (bit & 31u)) & 1u) != 0u;
}

inline void mergePackedBits(uint32_t *dst, uint32_t dstWords, uint32_t bitOffset,
                            const uint32_t *src, uint32_t srcWords)
{
  if (!dst || !src || !dstWords || !srcWords) return;
  if (bitOffset >= dstWords * 32u) return;
  const uint32_t wordIdx = bitOffset >> 5u;
  const uint32_t bitShift = bitOffset & 31u;
  for (uint32_t i = 0; i < srcWords; ++i) {
    const uint32_t w = src[i];
    if (wordIdx + i < dstWords) dst[wordIdx + i] |= (w << bitShift);
    if (bitShift != 0u && wordIdx + i + 1u < dstWords) {
      dst[wordIdx + i + 1u] |= (w >> (32u - bitShift));
    }
  }
}

inline bool parseServiceReady(WmiServiceCaps &caps, const uint8_t *payload,
                              uint32_t length)
{
  if (!payload) return false;
  uint32_t evSize = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagServiceReadyEvent, &evSize);
  if (!ev || evSize < 4u * 20u) return false;
  caps.readySeen = true;

  uint32_t bmSize = 0;
  const uint8_t *bm = wmiFind(payload, length, kWmiTagArrayUint32, &bmSize);
  if (bm && bmSize >= 4u) {
    const uint32_t words = bmSize / 4u;
    caps.readyBitmapWords = words;
    for (uint32_t j = 0;
         j < kWmiSvcMaxBase && (j / kWmiSvcReadyBitsPerWord) < words; ++j) {
      const uint32_t w = wmiGet(bm, j / kWmiSvcReadyBitsPerWord);
      if ((w & (1u << (j & (kWmiSvcReadyBitsPerWord - 1u)))) != 0u) {
        caps.bits[j >> 5u] |= (1u << (j & 31u));
      }
    }
  }
  return true;
}

inline bool parseServiceAvailable(WmiServiceCaps &caps, const uint8_t *payload,
                                  uint32_t length)
{
  if (!payload) return false;
  uint32_t evSize = 0;
  const uint8_t *ev =
      wmiFind(payload, length, kWmiTagServiceAvailableEvent, &evSize);
  if (!ev || evSize < 4u * 5u) return false;

  const uint32_t segOff = wmiGet(ev, 0);
  uint32_t seg[kWmiSvcSegWords] = {};
  for (uint32_t i = 0; i < kWmiSvcSegWords; ++i) seg[i] = wmiGet(ev, 1u + i);
  caps.availSeen = true;
  ++caps.availEvents;
  caps.availSegOffset = segOff;
  mergePackedBits(caps.bits, kWmiSvcPackedWords, segOff, seg, kWmiSvcSegWords);

  uint32_t extSize = 0;
  const uint8_t *ext = wmiFind(payload, length, kWmiTagArrayUint32, &extSize);
  if (ext && extSize >= 4u) {
    const uint32_t extCount = extSize / 4u;
    caps.availExt2Words = extCount;
    constexpr uint32_t kMaxExt2 = kWmiSvcPackedWords - (kWmiSvcMaxExt / 32u);
    const uint32_t keep = extCount < kMaxExt2 ? extCount : kMaxExt2;
    uint32_t extWords[kMaxExt2] = {};
    for (uint32_t i = 0; i < keep; ++i) extWords[i] = wmiGet(ext, i);
    mergePackedBits(caps.bits, kWmiSvcPackedWords, kWmiSvcMaxExt, extWords, keep);
  }
  return true;
}

inline WmiP2pCaps decodeP2pCaps(const WmiServiceCaps &caps)
{
  WmiP2pCaps out;
  out.nan = testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcNan);
  out.dbs = testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcDbs);
  out.mgmtTxWmi = testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcMgmtTxWmi);
  out.p2pListenOffload =
      testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcP2pListenOffload);
  out.multiVdevRestart =
      testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcMultiVdevRestart);
  out.offchanTxWmi =
      testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcOffchanTxWmi);
  out.vdevLimitOffchan =
      testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcVdevLimitOffchan);
  out.offchanDataTid =
      testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcOffchanDataTid);
  out.rxPromiscEnable =
      testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcRxPromiscEnable);
  out.spoofMac = testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcSpoofMac);
  out.mcc = testServiceBit(caps.bits, kWmiSvcPackedWords, kSvcMcc);
  return out;
}

enum class RxAwdlClass : uint8_t {
  kOther = 0,
  kAwdlPsf = 1,
  kAwdlMif = 2,
  kMalformed = 3,
};

struct RxAwdlSummary {
  RxAwdlClass kind = RxAwdlClass::kOther;
  uint8_t sa[6] = {};
  uint8_t subtype = 0;
  uint8_t tlvCount = 0;
  uint32_t phyTxTimeUs = 0;
  uint32_t targetTxTimeUs = 0;
};

inline RxAwdlClass classifyMgmtRxAwdlFrame(const uint8_t *frame, uint32_t length,
                                           RxAwdlSummary &out)
{
  out = RxAwdlSummary{};
  if (!frame || length > kMaxAwdlFrameBytes || length < kDot11HeaderBytes) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }
  if ((frame[0] & 0xfcu) != kDot11FcTypeMgmtAction) {
    out.kind = RxAwdlClass::kOther;
    return out.kind;
  }
  if ((frame[1] & 0x40u) != 0u) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }
  if (length < kDot11HeaderBytes + kVendorActionPrefixBytes) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }
  if (frame[24] != kDot11CategoryVendorSpecific ||
      frame[25] != kAppleOui[0] || frame[26] != kAppleOui[1] ||
      frame[27] != kAppleOui[2]) {
    out.kind = RxAwdlClass::kOther;
    return out.kind;
  }
  if (length >= kDot11HeaderBytes + kVendorActionPrefixBytes + 1u &&
      frame[28] != kAwdlHdrType) {
    out.kind = RxAwdlClass::kOther;
    return out.kind;
  }
  if (length < kAwdlActionFrameHeaderBytes) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }

  const uint8_t *sa = frame + 10u;
  if ((sa[0] & 0x01u) != 0u ||
      (sa[0] | sa[1] | sa[2] | sa[3] | sa[4] | sa[5]) == 0u) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }
  const uint8_t version = frame[29];
  const uint8_t subtype = frame[30];
  if (version != kAwdlVersion10 ||
      (subtype != kAwdlSubtypePsf && subtype != kAwdlSubtypeMif)) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }

  uint32_t off = kAwdlActionFrameHeaderBytes;
  uint8_t tlvs = 0;
  while (off < length) {
    if (length - off < 3u) {
      out.kind = RxAwdlClass::kMalformed;
      return out.kind;
    }
    const uint16_t tlvLen = getLe16(frame + off + 1u);
    if (uint32_t(tlvLen) > length - (off + 3u)) {
      out.kind = RxAwdlClass::kMalformed;
      return out.kind;
    }
    off += 3u + uint32_t(tlvLen);
    if (tlvs < 0xffu) ++tlvs;
  }

  copyBytes(out.sa, sa, 6u);
  out.subtype = subtype;
  out.tlvCount = tlvs;
  out.phyTxTimeUs = getLe32(frame + 32u);
  out.targetTxTimeUs = getLe32(frame + 36u);
  out.kind = (subtype == kAwdlSubtypePsf) ? RxAwdlClass::kAwdlPsf
                                          : RxAwdlClass::kAwdlMif;
  return out.kind;
}

struct AwdlRxStats {
  static constexpr uint64_t kLogIntervalMs = 10000u;
  static constexpr uint32_t kLogBurstLimit = 32u;

  uint64_t mgmtRxTotal = 0;
  uint64_t mgmtRxBad = 0;
  uint64_t psfCount = 0;
  uint64_t mifCount = 0;
  uint64_t malformedCount = 0;
  uint32_t ch6Count = 0;
  uint32_t ch44Count = 0;
  uint32_t ch149Count = 0;
  uint32_t chOtherCount = 0;
  uint32_t lastChannel = 0;
  uint32_t lastFreq = 0;
  int32_t lastSignalDbm = 0;
  uint8_t lastSubtype = 0;
  uint8_t lastTlvCount = 0;
  uint8_t lastSa[6] = {};
  uint64_t lastLogMs = 0;
  uint64_t lastLoggedTotal = 0;
  uint32_t logLines = 0;

  void reset()
  {
    mgmtRxTotal = 0;
    mgmtRxBad = 0;
    psfCount = 0;
    mifCount = 0;
    malformedCount = 0;
    ch6Count = 0;
    ch44Count = 0;
    ch149Count = 0;
    chOtherCount = 0;
    lastChannel = 0;
    lastFreq = 0;
    lastSignalDbm = 0;
    lastSubtype = 0;
    lastTlvCount = 0;
    for (unsigned i = 0; i < 6u; ++i) lastSa[i] = 0u;
    lastLogMs = 0;
    lastLoggedTotal = 0;
    logLines = 0;
  }
};

inline bool observeMgmtRx(AwdlRxStats &st, const WmiMgmtRx &rx, uint64_t nowMs)
{
  ++st.mgmtRxTotal;
  if ((rx.status & kWmiRxStatusBad) != 0u) {
    ++st.mgmtRxBad;
    return false;
  }
  if (!rx.frame || rx.bytes < kDot11HeaderBytes) return false;
  if ((rx.frame[0] & 0xfcu) != kDot11FcTypeMgmtAction) return false;

  RxAwdlSummary sum;
  const RxAwdlClass cls = classifyMgmtRxAwdlFrame(rx.frame, rx.bytes, sum);
  if (cls == RxAwdlClass::kOther) return false;
  if (cls == RxAwdlClass::kMalformed) {
    ++st.malformedCount;
    return false;
  }
  if (cls == RxAwdlClass::kAwdlPsf) ++st.psfCount;
  else ++st.mifCount;

  const uint32_t ch = rx.channel ? rx.channel : dot11ChannelOfFreq(rx.freq);
  if (ch == 6u) ++st.ch6Count;
  else if (ch == 44u) ++st.ch44Count;
  else if (ch == 149u) ++st.ch149Count;
  else ++st.chOtherCount;

  st.lastChannel = ch;
  st.lastFreq = rx.freq;
  st.lastSignalDbm = rx.signalDbm;
  st.lastSubtype = sum.subtype;
  st.lastTlvCount = sum.tlvCount;
  copyBytes(st.lastSa, sum.sa, 6u);

  const uint64_t awdlTotal = st.psfCount + st.mifCount;
  const bool first = (st.logLines == 0u);
  const bool due = (nowMs >= st.lastLogMs) &&
                   ((nowMs - st.lastLogMs) >= AwdlRxStats::kLogIntervalMs) &&
                   (awdlTotal != st.lastLoggedTotal);
  if ((first || due) && st.logLines < AwdlRxStats::kLogBurstLimit) {
    st.lastLogMs = nowMs;
    st.lastLoggedTotal = awdlTotal;
    ++st.logLines;
    return true;
  }
  return false;
}

}  // namespace awdlp2a
}  // namespace pianowifi
