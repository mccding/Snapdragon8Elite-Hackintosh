// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room EDID quirks, CTA-861 / CVT-RB / YCbCr 4:2:0 bandwidth math, and dynamic
// link-budget + DPU Layer-Mixer (single-LM <= 2560, dual-LM <= 4096) mode filtering.
// Pure freestanding C++20: zero MMIO, zero stores, zero allocation.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "DpEdid.h"
#include "DpExternalModes.h"

namespace pianodp {
namespace quirks {

constexpr uint32_t kDpSiliconMaxRateKhz = kDpHbr3Khz;   // 810000 kHz (SM8750 QMP v8 silicon ceiling)
constexpr uint32_t kDpBoardDefaultMaxRateKhz = kDpHbr2Khz; // 540000 kHz (board DTS cap without retimer)
constexpr uint32_t kSingleLmMaxWidthPx = 2560u;
constexpr uint32_t kDualLmMaxWidthPx = 4096u;
constexpr uint32_t kLinkBudgetPct = 97u; // 3% headroom for TU stuffing & audio/MSA SDP overhead

enum class EdidQuirkFlags : uint32_t {
  None = 0,
  PreferCvtRbOnTightLink = 1u << 0,
  AllowYcbcr420 = 1u << 1,
  Force8BpcOnly = 1u << 2,
  SkipAudioSdp = 1u << 3,
};

constexpr uint32_t operator|(EdidQuirkFlags a, EdidQuirkFlags b) { return uint32_t(a) | uint32_t(b); }

struct LinkPolicy {
  uint32_t maxRateKhz = kDpBoardDefaultMaxRateKhz;
  unsigned maxLms = 2u;         // 1 (<=2560 px) or 2 (<=4096 px)
  bool allowYcbcr420 = false;   // opt-in via piano-dp-y420=1
  bool allowRgb10 = false;
};

constexpr unsigned bitsPerPixel(DpPixelFormat fmt)
{
  switch (fmt) {
    case DpPixelFormat::Rgb8: return 24u;
    case DpPixelFormat::Rgb10: return 30u;
    case DpPixelFormat::Ycbcr420: return 12u; // 4:2:0 8bpc halves chroma bandwidth (12 bpp effective)
  }
  return 24u;
}

constexpr uint64_t requiredKbps(const DpTiming &timing, DpPixelFormat fmt)
{
  return uint64_t(timing.pixelKhz) * bitsPerPixel(fmt);
}

constexpr uint64_t usableLinkPayloadKbps(DpLink link)
{
  return (uint64_t(dpLinkPayloadKbps(link)) * kLinkBudgetPct) / 100u;
}

constexpr uint32_t maxWidthForLms(unsigned maxLms)
{
  return maxLms >= 2u ? kDualLmMaxWidthPx : kSingleLmMaxWidthPx;
}

// Dynamic admission: replaces static 594000 kHz cap with true trained link budget (97%)
// and available DPU Layer-Mixer width cap (2560 single-LM, 4096 dual-LM).
constexpr bool modeAdmitted(const DpTiming &timing, DpLink trainedLink, DpPixelFormat fmt, const LinkPolicy &policy)
{
  if (!validDpTiming(timing) || !validDpLink(trainedLink)) return false;
  if (timing.interlaced || !timing.separateSync) return false;
  if (trainedLink.rateKhz > policy.maxRateKhz || trainedLink.rateKhz > kDpSiliconMaxRateKhz) return false;
  if (timing.hActive > maxWidthForLms(policy.maxLms)) return false;
  if (fmt == DpPixelFormat::Ycbcr420 && (!policy.allowYcbcr420 || (timing.hActive & 1u) || (timing.vActive & 1u)))
    return false;
  if (fmt == DpPixelFormat::Rgb10 && !policy.allowRgb10) return false;
  if (requiredKbps(timing, fmt) > usableLinkPayloadKbps(trainedLink)) return false;
  // Also validate TU feasibility for RGB8; Y420 halves effective pixel rate in the DP stream.
  const uint64_t tuNum = requiredKbps(timing, fmt) * kDpTuSize;
  const uint64_t tuDen = dpLinkPayloadKbps(trainedLink);
  return tuDen != 0 && tuNum <= tuDen * kDpTuMaxValidSymbols;
}

// Look up conservative manufacturer quirks from 3-letter PNP ID.
inline uint32_t lookupQuirks(const char manufacturer[4], uint16_t productCode)
{
  (void)productCode;
  if (!manufacturer || !manufacturer[0]) return uint32_t(EdidQuirkFlags::Force8BpcOnly);
  // Known HDMI-bridge / TV sinks that expose CTA 594 MHz 4K60 alongside 4:2:0 fallback.
  if (manufacturer[0] == 'S' && manufacturer[1] == 'A' && manufacturer[2] == 'M')
    return EdidQuirkFlags::AllowYcbcr420 | EdidQuirkFlags::Force8BpcOnly;
  if (manufacturer[0] == 'G' && manufacturer[1] == 'S' && manufacturer[2] == 'M')
    return EdidQuirkFlags::AllowYcbcr420 | EdidQuirkFlags::Force8BpcOnly;
  return uint32_t(EdidQuirkFlags::Force8BpcOnly);
}

// Build external modes dynamically pruned against actual trained link payload and DPU LM count.
inline DpExternalModes buildDynamicExternalModes(const EdidInfo &edid, DpLink trainedLink,
                                                 DpPixelFormat fmt, const LinkPolicy &policy)
{
  DpExternalModes table;
  if (!validDpLink(trainedLink) || edid.modeCount > EdidInfo::kMaxModes || edid.tile.multiTile()) return table;

  for (unsigned source = 0; source < 2; ++source) {
    for (size_t i = 0; i < edid.modeCount; ++i) {
      const EdidMode &mode = edid.modes[i];
      const DpTiming &t = mode.timing;
      if (unsigned(mode.vic != 0) != source) continue;
      if (fmt != DpPixelFormat::Ycbcr420 && !mode.rgb) continue;
      if (!validFakeRaster(t.hActive, t.vActive)) continue;
      if (!modeAdmitted(t, trainedLink, fmt, policy)) continue;

      const uint16_t hTotal = uint16_t(t.hActive + t.hBlank);
      const uint16_t vTotal = uint16_t(t.vActive + t.vBlank);
      const uint16_t hStart = uint16_t(t.hBlank - t.hSyncOffset);
      const uint16_t vStart = uint16_t(t.vBlank - t.vSyncOffset);
      const uint64_t pixelHz64 = uint64_t(t.pixelKhz) * 1000ull;
      const uint64_t framePixels = uint64_t(hTotal) * vTotal;
      if (!framePixels || pixelHz64 > UINT32_MAX) continue;
      if (pixelHz64 < framePixels * kFakeMinRefreshHz || pixelHz64 > framePixels * kFakeMaxRefreshHz) continue;
      const uint32_t refresh = uint32_t(((pixelHz64 << 16) + framePixels / 2) / framePixels);
      const DpExternalTiming timing{
        {hTotal, t.hActive, t.hSyncWidth, uint16_t(hStart - t.hSyncWidth), t.hSyncOffset, t.hSyncPositive},
        {vTotal, t.vActive, t.vSyncWidth, uint16_t(vStart - t.vSyncWidth), t.vSyncOffset, t.vSyncPositive},
        uint32_t(pixelHz64), refresh,
      };
      size_t idx = 0;
      while (idx < table.count && table.modes[idx] != timing) ++idx;
      if (idx != table.count) continue;
      table.modes[table.count++] = timing;
      if (table.count == DpExternalModes::kMaxModes) return table;
    }
  }
  return table;
}

}  // namespace quirks
}  // namespace pianodp
