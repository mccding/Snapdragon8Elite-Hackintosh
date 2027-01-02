// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDp Phase B/C runtime MMIO bringup & link-training adapter for SM8750 (piano).
//
// Intentionally outside the pure-model store-free list (Pitfall 4 dual-track isolation):
// all hardware writes to DISPCC DP clocks (0x0af00000), QMP DP PHY (0x088e8000+0x3000..0x3fff,
// under PianoPower QmpComboArbiter lease), and mdss_dp0 (0x0af54000..0x0af56fff) are concentrated
// here and gated at runtime by piano-dp >= 2. Portable against a host register model (tests/dp_mmio_bringup_host.cpp).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "DpHw.h"
#include "DpLinkTrain.h"
#include "DpExternalModes.h"
#include "DpQmpPhy.h"
#include "DpEdidQuirks.h"
#include "DpHdmiBranch.h"
#include "DpAudioSdp.h"
#include "DpuHw.h"
#include "UsbHostHw.h"
#include "PianoUsbComboLease.h"

namespace pianodp {

// ------------------------------------------------------------------------------------------------ SM8750 hardware register bits
namespace mmio_regs {

// DISPCC (0x0af00000) branch & RCG bits
constexpr uint32_t kCbcrEnable = 1u << 0;
constexpr uint32_t kCbcrClkOff = 1u << 31;
constexpr uint32_t kRcgCmdUpdate = 1u << 0;
constexpr uint32_t kRcgCmdRootEn = 1u << 1;
constexpr uint32_t kRcgCfgHidDiv1 = 1u; // half-integer divider /1 (matches clk-rcg2.c / dispcc-sm8750)
constexpr uint32_t kRcgCfgSrcShift = 8;
constexpr uint32_t kRcgCfgModeDualEdge = 2u << 12;

// DISPCC SM8750 parent_map selectors (verified against dispcc-sm8750.c):
//   AUX    parent_map_0 -> BI_TCXO = 0
//   LINK   parent_map_8 -> DP0_PHY_PLL_LINK_CLK = 1
//   PIXEL0 parent_map_5 -> DP0_PHY_PLL_VCO_DIV_CLK = 2
constexpr uint32_t kAuxSrcTcxo = 0u;
constexpr uint32_t kLinkSrcPhyLink = 1u;
constexpr uint32_t kPixel0SrcVcoDiv = 2u;

// QMP v8 DP SERDES / TX / DP_PHY offsets (verified against sm8750_usb3dpphy_cfg)
constexpr uint32_t kComBiasEnClkbuf = 0x0dc;
constexpr uint32_t kComResetsmCntrl = 0x118;
constexpr uint32_t kTxEmpPost1Lvl = 0x00c;
constexpr uint32_t kTxDrvLvl = 0x014;
constexpr uint32_t kTxTransceiverBiasEn = 0x054;
constexpr uint32_t kTxHighzDrvrEn = 0x058;
constexpr uint32_t kTxPolInv = 0x05c;
constexpr uint32_t kTxMuxEn = 0x20u;

constexpr uint32_t kDpPhyAuxIntMask = 0x054;
constexpr uint32_t kDpPhyTx0Tx1LaneCtl = 0x078;
constexpr uint32_t kDpPhyTx2Tx3LaneCtl = 0x09c;
constexpr uint32_t kDpPhyModeNormal = 0x5cu;
constexpr uint32_t kDpPhyModeReverse = 0x4cu;

// mdss_dp0 AHB (0x0af54000) PHY_CTRL & interrupt bits (status = bit 3*k, ack = bit 3*k+1, mask = bit 3*k+2)
constexpr uint32_t kPhyCtrlSwResetPll = 1u << 0;
constexpr uint32_t kPhyCtrlSwReset = 1u << 2;
constexpr uint32_t kIntrAuxXferDone = 1u << 3;
constexpr uint32_t kIntrWrongAddr = 1u << 6;
constexpr uint32_t kIntrTimeout = 1u << 9;
constexpr uint32_t kIntrNackDefer = 1u << 12;
constexpr uint32_t kIntrWrongDataCnt = 1u << 15;
constexpr uint32_t kIntrI2cNack = 1u << 18;
constexpr uint32_t kIntrI2cDefer = 1u << 21;
constexpr uint32_t kIntrAuxError = 1u << 27;
constexpr uint32_t kIntrAuxAll = kIntrAuxXferDone | kIntrWrongAddr | kIntrTimeout | kIntrNackDefer |
                                 kIntrWrongDataCnt | kIntrI2cNack | kIntrI2cDefer | kIntrAuxError;
constexpr uint32_t kIntr2ReadyForVideo = 1u << 0;
constexpr uint32_t kIntr2IdlePatternSent = 1u << 3;

// mdss_dp0 AUX (0x0af54200)
constexpr uint32_t kAuxCtrlEnable = 1u << 0;
constexpr uint32_t kAuxCtrlReset = 1u << 1;
constexpr uint32_t kAuxDataReg = 0x34;
constexpr uint32_t kAuxDataRead = 1u << 0;
constexpr uint32_t kAuxDataIndexWrite = 1u << 31;
constexpr uint32_t kAuxTransI2c = 1u << 8;
constexpr uint32_t kAuxTransGo = 1u << 9;
constexpr uint32_t kAuxTransNoSendAddr = 1u << 10;
constexpr uint32_t kAuxTransNoSendStop = 1u << 11;
constexpr uint32_t kAuxHpdEventTime0Val = 0x03e800fau;
constexpr uint32_t kAuxHpdEventTime1Val = 0x01f407d0u;
constexpr uint32_t kAuxHpdRefTimerEn = 1u << 16;

// mdss_dp0 LINK (0x0af55000)
constexpr uint32_t kLinkMainlinkEn = 1u << 0;
constexpr uint32_t kLinkMainlinkReset = 1u << 1;
constexpr uint32_t kLinkSwBypassScrambler = 1u << 4;
constexpr uint32_t kLinkFlushModeSdePeriph = 3u << 23; // DP_MAINLINK_FLUSH_MODE_SDE_PERIPH_UPDATE (hw >= 1.2)
constexpr uint32_t kLinkFbBoundarySel = 1u << 25;      // DP_MAINLINK_FB_BOUNDARY_SEL
constexpr uint32_t kLinkMainlinkReadyTrainShift = 3u;  // DP_MAINLINK_READY_LINK_TRAINING_SHIFT
constexpr uint32_t kLinkConfigSyncClk = 1u << 0;
constexpr uint32_t kLinkConfigStaticCn = 1u << 1;
constexpr uint32_t kLinkConfigProgressive = 1u << 2;
constexpr uint32_t kLinkConfigEnhanced = 1u << 6;
constexpr uint32_t kLinkConfigBpc8 = 1u << 8;
constexpr uint32_t kLinkConfigLsclkDiv4 = 2u << 13; // LSCLK DIV: 1/4 LCLK
constexpr uint32_t kLinkStateTps1 = 1u << 0;
constexpr uint32_t kLinkStateTps2 = 1u << 1;
constexpr uint32_t kLinkStateTps3 = 1u << 2;
constexpr uint32_t kLinkStateTps4 = 1u << 3;
constexpr uint32_t kLinkStateSendVideo = 1u << 7;
constexpr uint32_t kLinkStatePushIdle = 1u << 8;
constexpr uint32_t kLinkSwMvid = 0x10;
constexpr uint32_t kLinkSwNvid = 0x18;
constexpr uint32_t kLinkStartHorVer = 0x20;
constexpr uint32_t kLinkHsyncVsyncWidthPol = 0x24;
constexpr uint32_t kLinkValidBoundary = 0x30;
constexpr uint32_t kLinkValidBoundary2 = 0x34;
constexpr uint32_t kLinkHbr2ScramblerReset = 0x54;
constexpr uint32_t kLinkMisrCtrl = 0x0d0;
constexpr uint32_t kLinkMisrR = 0x0d4;
constexpr uint32_t kLinkMisrG = 0x0d8;
constexpr uint32_t kLinkMisrB = 0x0dc;
constexpr uint32_t kLinkSrcCrcRg = 0x154;
constexpr uint32_t kLinkSrcCrcB = 0x158;
constexpr uint32_t kLinkSrcCrcCtrl = 0x15c;
constexpr uint32_t kLinkCompModeCtrl = 0x180;
constexpr uint32_t kLinkAudioCfg = 0x200;
constexpr uint32_t kLinkAudioAcrCtrl = 0x210;
constexpr uint32_t kLinkSdpCfg = 0x228;
constexpr uint32_t kLinkSdpCfg2 = 0x22c;
constexpr uint32_t kLinkAudioTimestamp0 = 0x230;
constexpr uint32_t kLinkAudioTimestamp1 = 0x234;
constexpr uint32_t kLinkAudioStream0 = 0x240;
constexpr uint32_t kLinkAudioStream1 = 0x244;
constexpr uint32_t kLinkSdpCfg3 = 0x24c;
constexpr uint32_t kLinkAudioInfoFrame0 = 0x2a8;
constexpr uint32_t kLinkAudioInfoFrame1 = 0x2ac;
constexpr uint32_t kLinkAudioInfoFrame2 = 0x2b0;

// mdss_dp0 P0 (0x0af56000)
constexpr uint32_t kP0IntfConfigWidebus = 1u << 4; // DP_INTF_CONFIG_DATABUS_WIDEN
constexpr uint32_t kP0VsyncPeriodF1 = 0x20;
constexpr uint32_t kP0VsyncPulseWidthF0 = 0x24;
constexpr uint32_t kP0VsyncPulseWidthF1 = 0x28;
constexpr uint32_t kP0DispVStartF0 = 0x2c;
constexpr uint32_t kP0DispVStartF1 = 0x30;
constexpr uint32_t kP0DispVEndF0 = 0x34;
constexpr uint32_t kP0DispVEndF1 = 0x38;
constexpr uint32_t kP0ActVStartF0 = 0x3c;
constexpr uint32_t kP0ActVStartF1 = 0x40;
constexpr uint32_t kP0ActVEndF0 = 0x44;
constexpr uint32_t kP0ActVEndF1 = 0x48;
constexpr uint32_t kP0ActiveHctl = 0x50;
constexpr uint32_t kP0PolarityCtl = 0x58;
constexpr uint32_t kP0TpgVideoCfg = 0x64;
constexpr uint32_t kP0DscDto = 0x7c; // MMSS_DP_DSC_DTO (0 when uncompressed)
constexpr uint32_t kP0StreamCfg = 0x88;

inline uint32_t safeToExitLevelForLanes(unsigned lanes)
{
  return lanes >= 4u ? 5u : (lanes == 2u ? 8u : 14u);
}

} // namespace mmio_regs

// Exact M/N/D computation for DISPCC PIXEL0 RCG (dual-edge 16-bit MND counter).
struct Pixel0Mnd {
  uint16_t m = 1, n = 1, d = 1;
  uint32_t actualKhz = 0;
  bool valid = false;
};

inline uint64_t gcd64(uint64_t a, uint64_t b)
{
  while (b) {
    const uint64_t t = a % b;
    a = b;
    b = t;
  }
  return a ? a : 1;
}

inline Pixel0Mnd computePixel0Mnd(uint32_t pixelKhz, uint32_t vcoDivClkHz, bool widebus)
{
  Pixel0Mnd out{};
  if (!pixelKhz || !vcoDivClkHz) return out;
  // In widebus mode (2 pixels per clock), DPU INTF0 and DP P0 run at half the pixel clock.
  const uint64_t targetHz = uint64_t(widebus ? ((pixelKhz + 1u) / 2u) : pixelKhz) * 1000ull;
  if (targetHz >= vcoDivClkHz) {
    out.m = 1;
    out.n = 1;
    out.d = 1;
    out.actualKhz = vcoDivClkHz / 1000u;
    out.valid = true;
    return out;
  }
  uint64_t g = gcd64(targetHz, vcoDivClkHz);
  uint64_t m = targetHz / g;
  uint64_t n = vcoDivClkHz / g;
  while (n > 0xffffull) {
    m = (m + 1) >> 1;
    n = (n + 1) >> 1;
  }
  if (!m) m = 1;
  if (n < m) n = m;
  uint64_t d2 = n;
  const uint64_t maxD2 = (n - m) * 2ull;
  if (d2 < m) d2 = m;
  if (maxD2 && d2 > maxD2) d2 = maxD2;
  out.m = uint16_t(m);
  out.n = uint16_t(n);
  out.d = uint16_t(d2); // 50% duty cycle clamped to [M, 2*(N-M)]; register stores ~d2
  out.actualKhz = uint32_t((uint64_t(vcoDivClkHz) * m) / (n * 1000ull));
  out.valid = true;
  return out;
}

// Exact synchronous SW_MVID / SW_NVID pair matching the QMP VCO_DIV -> DISPCC pixel0 clock tree.
struct DpSwMvidNvid {
  uint32_t mvid = 0;
  uint32_t nvid = kDpNvid;
};

inline DpSwMvidNvid computeDpSwMvidNvid(uint32_t linkRateKhz, uint32_t pixelKhz)
{
  DpSwMvidNvid out{};
  if (!linkRateKhz || !pixelKhz) return out;
  uint32_t pixelDiv = 2u;
  if (linkRateKhz == kDpHbr2Khz) pixelDiv = 4u;
  else if (linkRateKhz == kDpHbr3Khz) pixelDiv = 6u;
  const uint64_t dispccInputKhz = (uint64_t(linkRateKhz) * 10ull) / pixelDiv;
  const uint64_t g = gcd64(pixelKhz, dispccInputKhz);
  uint64_t num = pixelKhz / g;
  uint64_t den = dispccInputKhz / g;
  while (den > 0xffffull) {
    num = (num + 1ull) >> 1;
    den = (den + 1ull) >> 1;
  }
  if (!num) num = 1;
  if (den < num) den = num;
  uint64_t mvid = num * 5ull;
  uint64_t nvid = den;
  if (nvid < kDpNvid) {
    const uint64_t scale = kDpNvid / nvid;
    mvid *= scale;
    nvid *= scale;
  }
  if (linkRateKhz == kDpHbr2Khz) nvid *= 2ull;
  else if (linkRateKhz == kDpHbr3Khz) nvid *= 3ull;
  out.mvid = uint32_t(mvid);
  out.nvid = uint32_t(nvid);
  return out;
}

// Clean-room exact Transfer Unit + boundary moderation + delay_start_link solver for SM8750 mdss_dp0.
struct DpTuConfig {
  uint8_t tuSizeMinus1 = 63;
  uint8_t validBoundary = 32;
  uint16_t delayStartLink = 16;
  bool moderationEn = false;
  uint8_t validLowerBoundary = 0;
  uint8_t upperCount = 0;
  uint8_t lowerCount = 0;
};

inline DpTuConfig computeDpTuConfig(const DpTiming &timing, DpLink link)
{
  DpTuConfig best{};
  const uint64_t pclk = timing.pixelKhz ? timing.pixelKhz : 1u;
  const uint64_t lclk = link.rateKhz ? link.rateKhz : kDpHbr2Khz;
  const uint64_t lanes = link.lanes ? link.lanes : 1u;
  constexpr uint64_t kBytesPerPixel = 3ull; // 24 bpp RGB 8 bpc
  const uint64_t g = gcd64(pclk * kBytesPerPixel, lclk * lanes);
  const uint64_t rNum = (pclk * kBytesPerPixel) / g;
  const uint64_t rDen = (lclk * lanes) / g;
  const uint64_t totalLineBytes = uint64_t(timing.hActive) * kBytesPerPixel;
  const uint64_t hBlankLink = timing.hBlank > 4u ? ((uint64_t(timing.hBlank - 4u) * lclk) / pclk) : 16u;
  const uint64_t extraMargin = (4ull * lclk + pclk - 1ull) / pclk;

  // Evaluate candidate (tuSize, upper, moderationEn, uCnt, lCnt): exact rational avg = avgNum / avgDen >= exact.
  bool haveBest = false;
  bool bestEven = false;
  uint64_t bestErrNum = 1, bestErrDen = 1; // fractional symbols-per-TU error (lower is better)
  uint8_t bestTu = 0;

  auto consider = [&](uint32_t tuSize, uint32_t upper, bool modEn, uint32_t uCnt, uint32_t lCnt) {
    const uint64_t period = modEn ? (uCnt + lCnt) : 1ull;
    const uint64_t avgNum = modEn ? (uint64_t(uCnt) * upper + uint64_t(lCnt) * (upper - 1u)) : uint64_t(upper);
    // Require avgNum / period >= (tuSize * rNum) / rDen so TU rate never under-drains pixel rate.
    const uint64_t lhs = avgNum * rDen;
    const uint64_t rhs = uint64_t(tuSize) * rNum * period;
    if (lhs < rhs) return;
    const uint64_t errNum = lhs - rhs;
    const uint64_t errDen = rDen * period;

    // Count full TUs and verify even distribution across lanes.
    const uint64_t nTus = (totalLineBytes * period) / avgNum;
    const bool even = (nTus % lanes) == 0;

    // Worst-case accumulated extra bytes drained ahead of pixel arrival:
    //   cumulative drift over line + burst across uCnt upper TUs on all lanes.
    const uint64_t nTusCeil = (totalLineBytes * period + avgNum - 1ull) / avgNum;
    const uint64_t driftBytes = (nTusCeil * errNum + errDen - 1ull) / errDen;
    uint64_t burstBytes = 0;
    if (modEn) {
      const uint64_t upperOverNum = uint64_t(upper) * rDen - uint64_t(tuSize) * rNum;
      burstBytes = (uint64_t(uCnt) * lanes * upperOverNum + rDen - 1ull) / rDen;
    }
    const uint64_t extraBytes = driftBytes + burstBytes;
    const uint64_t extraPclk = (extraBytes + kBytesPerPixel - 1ull) / kBytesPerPixel;
    const uint64_t extraLink = (extraPclk * lclk + pclk - 1ull) / pclk;
    const uint64_t filler = uint64_t(tuSize - upper) + (modEn ? 1ull : 0ull);
    const uint64_t delayStart = extraLink + filler + extraMargin;
    if (delayStart > 1023ull || delayStart > hBlankLink) return;

    bool better = false;
    if (!haveBest) {
      better = true;
    } else if (even != bestEven) {
      better = even;
    } else {
      // Compare errNum/errDen < bestErrNum/bestErrDen using 128-bit arithmetic to avoid overflow.
      const __uint128_t cur = __uint128_t(errNum) * __uint128_t(bestErrDen);
      const __uint128_t prev = __uint128_t(bestErrNum) * __uint128_t(errDen);
      if (cur < prev) better = true;
      else if (cur == prev && tuSize > bestTu) better = true;
    }
    if (better) {
      haveBest = true;
      bestEven = even;
      bestErrNum = errNum;
      bestErrDen = errDen;
      bestTu = uint8_t(tuSize);
      best.tuSizeMinus1 = uint8_t(tuSize - 1u);
      best.validBoundary = uint8_t(upper);
      best.delayStartLink = uint16_t(delayStart);
      best.moderationEn = modEn;
      best.validLowerBoundary = modEn ? uint8_t(upper - 1u) : 0u;
      best.upperCount = modEn ? uint8_t(uCnt) : 0u;
      best.lowerCount = modEn ? uint8_t(lCnt) : 0u;
    }
  };

  for (uint32_t tuSize = 32u; tuSize <= 64u; ++tuSize) {
    const uint64_t num = uint64_t(tuSize) * rNum;
    const uint32_t upper = uint32_t((num + rDen - 1ull) / rDen);
    if (upper < 1u || upper > tuSize) continue;
    if ((num % rDen) == 0ull) {
      consider(tuSize, upper, false, 0u, 0u);
    } else {
      consider(tuSize, upper, false, 0u, 0u);
      if (upper > 1u) {
        for (uint32_t uCnt = 1u; uCnt <= 15u; ++uCnt) {
          for (uint32_t lCnt = 1u; lCnt <= 15u; ++lCnt) {
            consider(tuSize, upper, true, uCnt, lCnt);
          }
        }
      }
    }
  }

  if (!haveBest) {
    const uint32_t upper = uint32_t((64ull * rNum + rDen - 1ull) / rDen);
    best.tuSizeMinus1 = 63u;
    best.validBoundary = uint8_t(upper ? upper : 1u);
    best.delayStartLink = uint16_t(hBlankLink < 64u ? hBlankLink : 64u);
    best.moderationEn = false;
  }
  return best;
}

struct DpBringupPolicy {
  bool allowHbr3 = false;     // piano-dp-hbr3=1 (default 0 -> HBR2 540 MHz board cap)
  bool allowY420 = false;     // piano-dp-y420=1
  bool allowAudio = false;    // piano-dp-audio=1
  bool keepUsb2 = true;       // piano-dp-mux-keep-usb2=1 (Pitfall 5 default!)
  bool widebus = true;        // SM8750 DPU12 + DP P0 2ppc widebus (piano-dp-widebus=0 for 1ppc)
  bool dpMux = true;          // piano-dp-mux=1
  bool deferSendVideo = false; // true when PianoDp configures DPU INTF0 BEFORE SEND_VIDEO
  bool enableTpg = false;     // piano-dp-tpg=1 (built-in DP P0 color-bar TPG diagnostic)
  unsigned maxLms = 2;        // LM4+LM5 + MERGE_3D_2 (up to 4096 px)
};

struct DpBringupState {
  bool leaseHeld = false;
  bool pinD = false;
  bool reversed = false;
  unsigned pinLanes = 0;
  bool auxClocked = false;
  bool auxReady = false;
  bool phyConfigured = false;
  bool linkClocked = false;
  bool pixelClocked = false;
  bool streamActive = false;
  uint32_t curRateKhz = 0;
  unsigned curLanes = 0;
  uint32_t curVcoDivClkHz = 0;
  uint32_t auxErrors = 0;
  uint32_t auxDefers = 0;
  uint32_t auxTimeouts = 0;
  uint32_t hwVersion = 0;
  uint32_t comWordAfter = 0;
  uint32_t comModeRd = 0;
  uint32_t comSwRstRd = 0;
  uint32_t comPwrdnRd = 0;
  uint32_t comTypecRd = 0;
  uint32_t comOvrdRd = 0;
  uint32_t lastMlReady = 0;
  uint32_t lastIntr2 = 0;
  uint32_t lastClkActive = 0;
  uint32_t lastPx0Cbcr = 0;
  uint32_t lastTuReg = 0;
  uint32_t lastVb1Reg = 0;
  uint32_t lastVb2Reg = 0;
  uint32_t lastMvidReg = 0;
  uint32_t lastNvidReg = 0;
  uint32_t lastP0CfgReg = 0;
  uint32_t lastMisrR = 0;
  uint32_t lastMisrG = 0;
  uint32_t lastMisrB = 0;
  uint32_t lastCrcRg = 0;
  uint32_t lastCrcB = 0;
  uint32_t lastAttemptRateKhz = 0;
  uint32_t lastLnkCbcr = 0;
  uint32_t lastLnkIfCbcr = 0;
  uint32_t lastMlCtrl = 0;
  uint32_t lastStCtrl = 0;
  uint8_t lastAttemptLanes = 0;
  uint8_t lastPhyFail = 0;
  uint8_t lastPatReadyOk = 0;
  uint8_t lastIdleOk = 0;
  uint8_t d0WakeOk = 0;
  uint8_t videoReadyOk = 0;
  uint8_t postDpcdOk = 0;
  uint8_t lastLs[6]{};
  uint8_t postDpcd[8]{}; // DPCD 0x200..0x207 read back after SEND_VIDEO
  PianoQmpComboPlan comPlan{};
};

template <class Hal>
class DpMmioIo {
 public:
  DpMmioIo() = default;
  DpMmioIo(Hal &hal, const DpBringupPolicy &policy) : hal_(&hal), policy_(policy) {}
  void init(Hal *hal, const DpBringupPolicy &policy) { hal_ = hal; policy_ = policy; st_ = {}; }

  const DpBringupState &state() const { return st_; }
  const DpBringupPolicy &policy() const { return policy_; }
  uint32_t policyMaxRateKhz() const { return policy_.allowHbr3 ? kDpHbr3Khz : kPianoDpMaxRateKhz; }

  // ----------------------------------------------------------------------------------------------- DISPCC DP clock helpers
  bool enableBranch(uint32_t cbcrOff)
  {
    const uint64_t pa = pianodpu::kDispCc + cbcrOff;
    uint32_t v = hal_->rd(pa);
    if (v == 0xffffffffu) return false;
    if (!(v & mmio_regs::kCbcrEnable)) hal_->wr(pa, v | mmio_regs::kCbcrEnable);
    for (unsigned us = 0; us <= 500; us += 10) {
      if (!(hal_->rd(pa) & mmio_regs::kCbcrClkOff)) return true;
      hal_->delayUs(10);
    }
    return !(hal_->rd(pa) & mmio_regs::kCbcrClkOff);
  }

  bool disableBranch(uint32_t cbcrOff)
  {
    const uint64_t pa = pianodpu::kDispCc + cbcrOff;
    const uint32_t v = hal_->rd(pa);
    if (v == 0xffffffffu) return false;
    if (v & mmio_regs::kCbcrEnable) hal_->wr(pa, v & ~mmio_regs::kCbcrEnable);
    for (unsigned us = 0; us <= 500; us += 10) {
      if (hal_->rd(pa) & mmio_regs::kCbcrClkOff) return true;
      hal_->delayUs(10);
    }
    return (hal_->rd(pa) & mmio_regs::kCbcrClkOff) != 0u;
  }

  void parkRcgToXo(uint32_t rcgOff)
  {
    const uint64_t base = pianodpu::kDispCc + rcgOff;
    hal_->wr(base + kRcgCfg,
             (mmio_regs::kAuxSrcTcxo << mmio_regs::kRcgCfgSrcShift) | mmio_regs::kRcgCfgHidDiv1);
    (void)rcgUpdate(rcgOff);
  }

  bool rcgUpdate(uint32_t rcgOff)
  {
    const uint64_t cmd = pianodpu::kDispCc + rcgOff + kRcgCmd;
    hal_->wr(cmd, hal_->rd(cmd) | mmio_regs::kRcgCmdUpdate);
    for (unsigned us = 0; us <= 500; us += 10) {
      if (!(hal_->rd(cmd) & mmio_regs::kRcgCmdUpdate)) return true;
      hal_->delayUs(10);
    }
    return !(hal_->rd(cmd) & mmio_regs::kRcgCmdUpdate);
  }

  bool enableAuxClock()
  {
    hal_->wr(pianodpu::kDispCc + kCcDpAuxRcg + kRcgCfg,
             (mmio_regs::kAuxSrcTcxo << mmio_regs::kRcgCfgSrcShift) | mmio_regs::kRcgCfgHidDiv1);
    if (!rcgUpdate(kCcDpAuxRcg)) return false;
    if (!enableBranch(kCcDpAux)) return false;
    st_.auxClocked = true;
    return true;
  }

  bool enableLinkClocks(bool /*widebus*/)
  {
    hal_->wr(pianodpu::kDispCc + kCcDpLinkRcg + kRcgCfg,
             (mmio_regs::kLinkSrcPhyLink << mmio_regs::kRcgCfgSrcShift) | mmio_regs::kRcgCfgHidDiv1);
    if (!rcgUpdate(kCcDpLinkRcg)) return false;
    // SM8750 disp_cc_mdss_dptx0_link_div_clk_src (0x8200) is read-only (clk_regmap_div_ro_ops): never write it!
    if (!enableBranch(kCcDpLink)) return false;
    if (!enableBranch(kCcDpLinkIntf)) return false;
    st_.linkClocked = true;
    return true;
  }

  bool enablePixel0Clock(uint32_t pixelKhz, bool widebus)
  {
    const Pixel0Mnd mnd = computePixel0Mnd(pixelKhz, st_.curVcoDivClkHz, widebus);
    if (!mnd.valid) return false;
    const uint64_t base = pianodpu::kDispCc + kCcDpPixel0Rcg;
    if (mnd.m == mnd.n) {
      hal_->wr(base + kRcgCfg,
               (mmio_regs::kPixel0SrcVcoDiv << mmio_regs::kRcgCfgSrcShift) | mmio_regs::kRcgCfgHidDiv1);
    } else {
      hal_->wr(base + kRcgM, uint32_t(mnd.m) & 0xffffu);
      hal_->wr(base + kRcgN, uint32_t(~(mnd.n - mnd.m)) & 0xffffu);
      hal_->wr(base + kRcgD, uint32_t(~mnd.d) & 0xffffu);
      hal_->wr(base + kRcgCfg,
               (mmio_regs::kPixel0SrcVcoDiv << mmio_regs::kRcgCfgSrcShift) |
               mmio_regs::kRcgCfgModeDualEdge | mmio_regs::kRcgCfgHidDiv1);
    }
    if (!rcgUpdate(kCcDpPixel0Rcg)) return false;
    if (!enableBranch(kCcDpPixel0)) return false;
    st_.pixelClocked = true;
    return true;
  }

  // --------------------------------------------------------------------------------------- QMP DP PHY + DP_COM arbitration
  bool prepareAux(unsigned pinLanes, bool reversed)
  {
    if (!validDpLaneCount(pinLanes)) return false;
    const bool pinD = (pinLanes <= 2);
    st_.pinLanes = pinLanes;
    st_.pinD = pinD;
    st_.reversed = reversed;
    st_.d0WakeOk = 0;
    st_.lastPhyFail = 0;
    st_.lastPatReadyOk = 0;

    // 1. Acquire QMP combo PHY lease from PianoPower (sole owner, IOLock-serialized).
    bool newlyLeased = false;
    PianoQmpComboPlan plan = st_.comPlan;
    if (!st_.leaseHeld) {
      plan = {};
      if (!hal_->acquireDpLease(pinD, reversed, policy_.keepUsb2, plan)) return false;
      st_.leaseHeld = true;
      st_.comPlan = plan;
      st_.comWordAfter = plan.word_after;
      newlyLeased = true;
    }

    // 2. Clock & reset mdss_dp0 core/AUX + pulse DP_PHY_CTRL reset BEFORE programming DP_COM / QMP AUX!
    // On Qualcomm QMP combo PHYs, pulsing DP_PHY_CTRL (SW_RESET | SW_RESET_PLL) after releasing DP_COM
    // reset override can disturb DP_COM state; doing it first matches SM8750 bringup ordering.
    if (!enableAuxClock()) {
      teardown();
      return false;
    }
    hal_->wr(kDpAhb + kAhbSwReset, 1u);
    hal_->delayUs(1000);
    hal_->wr(kDpAhb + kAhbSwReset, 0u);
    st_.hwVersion = hal_->rd(kDpAhb + kAhbHwVersion);
    hal_->wr(kDpAhb + kAhbPhyCtrl, mmio_regs::kPhyCtrlSwReset | mmio_regs::kPhyCtrlSwResetPll);
    hal_->delayUs(1000);
    hal_->wr(kDpAhb + kAhbPhyCtrl, 0u);

    // 3. Apply DP_COM transition strictly following PianoPower's arbiter plan (after DP_PHY_CTRL pulse).
    if (newlyLeased && !applyDpComEntry(plan)) {
      teardown();
      return false;
    }

    // 4. Route DIO4485 SBU1/SBU2 (and preserve USB2 D+/D- by default per Pitfall 5).
    if (policy_.dpMux) {
      const bool usbOn = pinD || policy_.keepUsb2;
      const uint8_t ori = reversed ? 2u : 1u;
      if (!hal_->setDioMode(true, usbOn, ori)) {
        teardown();
        return false;
      }
    }

    // 5. Program QMP DP PHY AUX init (matches sm8750_usb3dpphy_cfg -> qmp_v4_dp_aux_init + DpQmpTables.h).
    const uint64_t dpPhy = pianousbhost::kQmp + kQmpDpPhy;
    const uint64_t serdes = pianousbhost::kQmp + kQmpDpSerdes;
    hal_->wr(dpPhy + kDpPhyPdCtl, kPdPwrdn | kPdPsr | kPdAux | kPdPll | kPdClamp);
    hal_->wr(dpPhy + kDpPhyMode, reversed ? mmio_regs::kDpPhyModeReverse : mmio_regs::kDpPhyModeNormal);
    hal_->wr(serdes + mmio_regs::kComBiasEnClkbuf, 0x17u);
    for (const auto &w : piano_dp_qmp_aux_dp_phy) hal_->wr(dpPhy + w.offset, w.value);
    hal_->wr(dpPhy + mmio_regs::kDpPhyAuxIntMask, 0x1fu);

    // 6. Configure HPD & AUX engines (polled, interrupts masked to avoid spurious GIC storms).
    hal_->wr(kDpAux + kAuxHpdRefTimer, mmio_regs::kAuxHpdRefTimerEn | 0x13u);
    hal_->wr(kDpAux + kAuxHpdEventTime0, mmio_regs::kAuxHpdEventTime0Val);
    hal_->wr(kDpAux + kAuxHpdEventTime1, mmio_regs::kAuxHpdEventTime1Val);
    hal_->wr(kDpAux + kAuxHpdCtrl, 1u);
    hal_->wr(kDpAux + kAuxCtrl, mmio_regs::kAuxCtrlReset);
    hal_->delayUs(20);
    hal_->wr(kDpAux + kAuxCtrl, 0u);
    hal_->wr(kDpAux + kAuxTimeoutCount, 0xffffu);
    hal_->wr(kDpAux + kAuxLimits, 0xffffu);
    hal_->wr(kDpAux + kAuxCtrl, mmio_regs::kAuxCtrlEnable);
    hal_->wr(kDpAhb + kAhbIntrStatus, mmio_regs::kIntrAuxAll << 1);

    st_.auxReady = true;
    return true;
  }

  // --------------------------------------------------------------------------------------- DpHotplug / trainDpLink Io API
  void delayUs(unsigned us) { hal_->delayUs(us); }

  DpAuxStatus auxRead(uint32_t addr, uint8_t *buf, size_t len)
  {
    const DpAuxStatus st = auxTransfer(true, true, false, false, addr, buf, len);
    if (st == DpAuxStatus::Ack && addr == 0x202u && buf && len >= 6u) {
      for (size_t i = 0; i < 6u; ++i) st_.lastLs[i] = buf[i];
    }
    return st;
  }

  DpAuxStatus auxWrite(uint32_t addr, const uint8_t *buf, size_t len)
  {
    // SM8750 QMP SerDes tables run with SSC disabled: never tell the sink SSC is active on DPCD 0x107.
    if (addr == 0x107u && buf && len >= 1u && len <= 16u && (buf[0] & 0x10u)) {
      uint8_t tmp[16];
      for (size_t i = 0; i < len; ++i) tmp[i] = buf[i];
      tmp[0] &= uint8_t(~0x10u);
      return auxTransfer(true, false, false, false, addr, tmp, len);
    }
    return auxTransfer(true, false, false, false, addr, const_cast<uint8_t *>(buf), len);
  }

  DpAuxStatus readEdid(size_t offset, uint8_t *buf, size_t len)
  {
    if (!buf || !len || len > 16 || offset + len > kEdidMaxBytes) return DpAuxStatus::IoError;
    const uint8_t segment = uint8_t(offset / 256u);
    const uint8_t reg = uint8_t(offset & 0xffu);
    // Qualcomm mdss_dp0 I2C-over-AUX requires NO_SEND_ADDR=1 on both write (NO_SEND_STOP=1) and read (NO_SEND_STOP=0).
    if (segment > 0) {
      uint8_t segByte = segment;
      const DpAuxStatus s = auxTransfer(false, false, true, true, 0x30u, &segByte, 1u);
      if (s != DpAuxStatus::Ack) return s;
    }
    uint8_t offByte = reg;
    const DpAuxStatus w = auxTransfer(false, false, true, true, 0x50u, &offByte, 1u);
    if (w != DpAuxStatus::Ack) return w;
    return auxTransfer(false, true, true, false, 0x50u, buf, len);
  }

  bool setPhy(uint32_t rateKhz, unsigned lanes, unsigned swing, unsigned preemphasis)
  {
    if (!st_.auxReady || !validDpLaneCount(lanes)) return false;
    DpQmpPhySettings phyCfg{};
    if (!lookupDpQmpPhy(rateKhz, clampDpDrive(swing, preemphasis), phyCfg, policyMaxRateKhz())) return false;

    const uint64_t serdes = pianousbhost::kQmp + kQmpDpSerdes;
    const uint64_t txa = pianousbhost::kQmp + kQmpDpTxA;
    const uint64_t txb = pianousbhost::kQmp + kQmpDpTxB;
    const uint64_t dpPhy = pianousbhost::kQmp + kQmpDpPhy;

    const bool needRelock = !st_.phyConfigured || st_.curRateKhz != rateKhz || st_.curLanes != lanes;
    if (needRelock) {
      st_.lastAttemptRateKhz = rateKhz;
      st_.lastAttemptLanes = uint8_t(lanes);
      // Wake DP sink / HDMI PCON into D0 (DPCD 0x600 = 0x01) before link training (dp_link.c: msm_dp_aux_link_power_up).
      if (!st_.d0WakeOk) {
        uint8_t pwr = 0x01u;
        if (auxRead(0x600u, &pwr, 1u) == DpAuxStatus::Ack) pwr = uint8_t((pwr & ~0x07u) | 0x01u);
        else pwr = 0x01u;
        for (unsigned tries = 0; tries < 3; ++tries) {
          if (auxWrite(0x600u, &pwr, 1u) == DpAuxStatus::Ack) {
            st_.d0WakeOk = 1u;
            break;
          }
          hal_->delayUs(1000);
        }
      }
      // Disable LINK clocks cleanly (wait CLK_OFF + park LINK RCG to TCXO) & park DP TX/PLL before reprogramming.
      if (st_.linkClocked) {
        hal_->wr(kDpLink + kLinkStateCtrl, 0u);
        const uint32_t mlCur = hal_->rd(kDpLink + kLinkMainlinkCtrl);
        hal_->wr(kDpLink + kLinkMainlinkCtrl, (mlCur == 0xffffffffu ? 0u : mlCur) & ~mmio_regs::kLinkMainlinkEn);
        (void)disableBranch(kCcDpLinkIntf);
        (void)disableBranch(kCcDpLink);
        parkRcgToXo(kCcDpLinkRcg);
        st_.linkClocked = false;
      }
      if (st_.phyConfigured) {
        hal_->wr(txa + mmio_regs::kTxDrvLvl, 0u);
        hal_->wr(txa + mmio_regs::kTxEmpPost1Lvl, 0u);
        hal_->wr(txb + mmio_regs::kTxDrvLvl, 0u);
        hal_->wr(txb + mmio_regs::kTxEmpPost1Lvl, 0u);
        hal_->wr(dpPhy + kDpPhyCfg, 0u);
        hal_->wr(dpPhy + kDpPhyPdCtl, kPdPoweredOff);
        hal_->delayUs(20);
        st_.phyConfigured = false;
      }

      // 1. Power active lane pair & configure DP_PHY_MODE / CFG_1 / LANE_CTL / VCO_DIV BEFORE SerDes/TX (SM8750 order).
      uint32_t pd = kPdPwrdn | kPdAux | kPdPll | kPdClamp;
      if (lanes == 4 || st_.reversed) pd |= kPdLane01;
      if (lanes == 4 || !st_.reversed) pd |= kPdLane23;
      hal_->wr(dpPhy + kDpPhyPdCtl, pd);
      hal_->wr(dpPhy + kDpPhyMode, st_.reversed ? mmio_regs::kDpPhyModeReverse : mmio_regs::kDpPhyModeNormal);
      hal_->wr(dpPhy + kDpPhyCfg1, 0x0fu);
      hal_->wr(dpPhy + kDpPhyAuxCfg0 + 4, 0x13u);
      hal_->wr(dpPhy + kDpPhyAuxCfg0 + 8, 0xa4u);
      hal_->wr(dpPhy + mmio_regs::kDpPhyTx0Tx1LaneCtl, 0x05u);
      hal_->wr(dpPhy + mmio_regs::kDpPhyTx2Tx3LaneCtl, 0x05u);
      hal_->wr(dpPhy + kDpPhyVcoDiv, phyCfg.rate->vco_div);

      // 2. Program SerDes common + rate table + TX shared table (from deterministic DpQmpTables.h).
      for (const auto &w : piano_dp_qmp_serdes_common) hal_->wr(serdes + w.offset, w.value);
      for (uint16_t i = 0; i < phyCfg.rate->serdes_count; ++i)
        hal_->wr(serdes + phyCfg.rate->serdes[i].offset, phyCfg.rate->serdes[i].value);
      for (const auto &w : piano_dp_qmp_tx_shared) {
        hal_->wr(txa + w.offset, w.value);
        hal_->wr(txb + w.offset, w.value);
      }

      // 3. Start PLL state machine & poll C_READY / CMN_STATUS / DP_PHY_STATUS (qmp_v456_configure_dp_phy).
      hal_->wr(dpPhy + kDpPhyCfg, 0x01u);
      hal_->wr(dpPhy + kDpPhyCfg, 0x05u);
      hal_->wr(dpPhy + kDpPhyCfg, 0x01u);
      hal_->wr(dpPhy + kDpPhyCfg, 0x09u);
      hal_->wr(serdes + mmio_regs::kComResetsmCntrl, 0x20u);

      if (!pollBit(serdes + kSerdesCReadyStatus, kCReady, 10000)) { st_.lastPhyFail = 1; return false; }
      if (!pollBit(serdes + kSerdesCmnStatus, kCmnFreqDone, 10000)) { st_.lastPhyFail = 2; return false; }
      if (!pollBit(serdes + kSerdesCmnStatus, kCmnPllLocked, 10000)) { st_.lastPhyFail = 3; return false; }

      hal_->wr(dpPhy + kDpPhyCfg, 0x19u);
      if (!pollBit(dpPhy + kDpPhyStatus, kPhyTsyncDone, 10000)) { st_.lastPhyFail = 4; return false; }
      if (!pollBit(dpPhy + kDpPhyStatus, kPhyReady, 10000)) { st_.lastPhyFail = 5; return false; }

      // 4. Configure TX transceiver bias & High-Z drivers + CFG 0x18->0x19 settle BEFORE enabling DISPCC LINK clocks!
      uint32_t bias0 = 0x3fu, bias1 = 0x3fu, drvr0 = 0x10u, drvr1 = 0x10u;
      if (lanes == 1) {
        bias0 = st_.reversed ? 0x3eu : 0x15u;
        bias1 = st_.reversed ? 0x15u : 0x3eu;
        drvr0 = st_.reversed ? 0x13u : 0x10u;
        drvr1 = st_.reversed ? 0x10u : 0x13u;
      } else if (lanes == 2) {
        bias0 = st_.reversed ? 0x3fu : 0x15u;
        bias1 = st_.reversed ? 0x15u : 0x3fu;
      }
      hal_->wr(txa + mmio_regs::kTxHighzDrvrEn, drvr0);
      hal_->wr(txa + mmio_regs::kTxTransceiverBiasEn, bias0);
      hal_->wr(txb + mmio_regs::kTxHighzDrvrEn, drvr1);
      hal_->wr(txb + mmio_regs::kTxTransceiverBiasEn, bias1);

      hal_->wr(dpPhy + kDpPhyCfg, 0x18u);
      hal_->delayUs(2000);
      hal_->wr(dpPhy + kDpPhyCfg, 0x19u);
      if (!pollBit(dpPhy + kDpPhyStatus, kPhyReady, 10000)) { st_.lastPhyFail = 7; return false; }

      hal_->wr(txa + mmio_regs::kTxPolInv, 0x0au);
      hal_->wr(txb + mmio_regs::kTxPolInv, 0x0au);
      // Default TX drive before swing/pre-emphasis programming (matches sm8750 qmp_v4_configure_dp_phy).
      hal_->wr(txa + mmio_regs::kTxDrvLvl, 0x27u);
      hal_->wr(txb + mmio_regs::kTxDrvLvl, 0x27u);
      hal_->wr(txa + mmio_regs::kTxEmpPost1Lvl, 0x20u);
      hal_->wr(txb + mmio_regs::kTxEmpPost1Lvl, 0x20u);

      // 5. Enable DISPCC LINK & LINK_INTF clocks now that QMP link clock & TX lanes are fully settled.
      st_.curRateKhz = rateKhz;
      st_.curLanes = lanes;
      st_.curVcoDivClkHz = phyCfg.rate->vco_div_clk_hz;
      if (!enableLinkClocks(policy_.widebus)) { st_.lastPhyFail = 6; return false; }

      // Program controller lane mapping, HBR2 scrambler reset default, safe-to-exit level, & mainlink (FLUSH_MODE=0).
      hal_->wr(kDpLink + kLinkLaneMap, 0xe4u); // logical 0..3 -> physical 0..3 (QMP handles polarity/flip)
      hal_->wr(kDpLink + mmio_regs::kLinkHbr2ScramblerReset, 0x00002000u);
      hal_->wr(kDpLink + mmio_regs::kLinkCompModeCtrl, 0u);
      const uint32_t oldLevels = hal_->rd(kDpLink + kLinkLevels);
      const uint32_t safeLevel = mmio_regs::safeToExitLevelForLanes(lanes);
      hal_->wr(kDpLink + kLinkLevels, ((oldLevels == 0xffffffffu ? 0u : oldLevels) & 0xfe0u) | safeLevel);
      hal_->wr(kDpLink + kLinkStateCtrl, 0u);
      uint32_t ml = hal_->rd(kDpLink + kLinkMainlinkCtrl);
      if (ml == 0xffffffffu) ml = 0u;
      const uint32_t stopped = ml & ~(mmio_regs::kLinkMainlinkEn | mmio_regs::kLinkMainlinkReset |
                                      (1u << 8) | mmio_regs::kLinkFlushModeSdePeriph);
      hal_->wr(kDpLink + kLinkMainlinkCtrl, stopped);
      hal_->wr(kDpLink + kLinkMainlinkCtrl, stopped | mmio_regs::kLinkMainlinkReset);
      hal_->delayUs(100);
      hal_->wr(kDpLink + kLinkMainlinkCtrl, stopped);
      const uint32_t cfgCtrl = mmio_regs::kLinkConfigLsclkDiv4 | mmio_regs::kLinkConfigBpc8 |
                               mmio_regs::kLinkConfigEnhanced | ((lanes - 1u) << 4) |
                               mmio_regs::kLinkConfigProgressive | mmio_regs::kLinkConfigStaticCn |
                               mmio_regs::kLinkConfigSyncClk;
      hal_->wr(kDpLink + kLinkConfigCtrl, cfgCtrl);
      // Keep FLUSH_MODE[24:23]=0 (immediate MSA/TU latch on SEND_VIDEO, matching working Qualcomm DP drivers).
      hal_->wr(kDpLink + kLinkMainlinkCtrl, stopped | mmio_regs::kLinkMainlinkEn | mmio_regs::kLinkFbBoundarySel);
      st_.lastLnkCbcr = hal_->rd(pianodpu::kDispCc + kCcDpLink);
      st_.lastLnkIfCbcr = hal_->rd(pianodpu::kDispCc + kCcDpLinkIntf);
      st_.lastClkActive = hal_->rd(kDpAhb + kAhbClkActive);
      st_.lastMlCtrl = hal_->rd(kDpLink + kLinkMainlinkCtrl);
      st_.phyConfigured = true;
    }

    // 6. Apply requested voltage swing & pre-emphasis with MUX_EN set (qmp_v4_configure_dp_tx defaults first).
    const uint32_t swVal = uint32_t(phyCfg.swing) | mmio_regs::kTxMuxEn;
    const uint32_t peVal = uint32_t(phyCfg.preemphasis) | mmio_regs::kTxMuxEn;
    hal_->wr(txa + mmio_regs::kTxDrvLvl, swVal);
    hal_->wr(txa + mmio_regs::kTxEmpPost1Lvl, peVal);
    hal_->wr(txb + mmio_regs::kTxDrvLvl, swVal);
    hal_->wr(txb + mmio_regs::kTxEmpPost1Lvl, peVal);
    return true;
  }

  void setPattern(DpTrainingPattern pat)
  {
    if (!st_.linkClocked) return;
    uint32_t state = 0;
    switch (pat) {
      case DpTrainingPattern::Tps1: state = mmio_regs::kLinkStateTps1; break;
      case DpTrainingPattern::Tps2: state = mmio_regs::kLinkStateTps2; break;
      case DpTrainingPattern::Tps3: state = mmio_regs::kLinkStateTps3; break;
      case DpTrainingPattern::Tps4: state = mmio_regs::kLinkStateTps4; break;
      case DpTrainingPattern::Disabled: state = 0; break;
    }
    hal_->wr(kDpLink + kLinkStateCtrl, 0u);
    if (state) {
      hal_->wr(kDpLink + kLinkStateCtrl, state);
      // Poll DP_MAINLINK_READY training pattern ready bit (state << 3) before sending DPCD 0x102 (dp_ctrl.c).
      const uint32_t readyBit = state << mmio_regs::kLinkMainlinkReadyTrainShift;
      st_.lastPatReadyOk = pollBit(kDpLink + kLinkMainlinkReady, readyBit, 20000) ? 1u : 0u;
      st_.lastMlReady = hal_->rd(kDpLink + kLinkMainlinkReady);
      st_.lastStCtrl = hal_->rd(kDpLink + kLinkStateCtrl);
      st_.lastMlCtrl = hal_->rd(kDpLink + kLinkMainlinkCtrl);
      st_.lastClkActive = hal_->rd(kDpAhb + kAhbClkActive);
    }
  }

  bool pushIdle()
  {
    if (!st_.linkClocked) return false;
    // Clear any stale IDLE_PATTERN_SENT interrupt before issuing PUSH_IDLE (matching msm_dp_ctrl_push_idle).
    hal_->wr(kDpAhb + kAhbIntrStatus2, (mmio_regs::kIntr2IdlePatternSent << 1));
    hal_->wr(kDpLink + kLinkStateCtrl, mmio_regs::kLinkStatePushIdle);
    const bool ok = pollBit(kDpAhb + kAhbIntrStatus2, mmio_regs::kIntr2IdlePatternSent, 20000);
    // Acknowledge IDLE_PATTERN_SENT (bit 4) and clear PUSH_IDLE state bit.
    hal_->wr(kDpAhb + kAhbIntrStatus2, (mmio_regs::kIntr2IdlePatternSent << 1));
    st_.lastIdleOk = ok ? 1u : 0u;
    return ok;
  }

  static DpTiming toDpTiming(const DpExternalTiming &et)
  {
    DpTiming t{};
    t.pixelKhz = et.pixelHz / 1000u;
    t.hActive = et.horizontal.active;
    t.hBlank = uint16_t(et.horizontal.total - et.horizontal.active);
    t.hSyncOffset = et.horizontal.frontPorch;
    t.hSyncWidth = et.horizontal.syncWidth;
    t.vActive = et.vertical.active;
    t.vBlank = uint16_t(et.vertical.total - et.vertical.active);
    t.vSyncOffset = et.vertical.frontPorch;
    t.vSyncWidth = et.vertical.syncWidth;
    t.hSyncPositive = et.horizontal.positiveSync;
    t.vSyncPositive = et.vertical.positiveSync;
    t.separateSync = true;
    t.interlaced = false;
    return t;
  }

  bool startStream(DpLink link, const DpExternalTiming &et)
  {
    return startStream(link, toDpTiming(et));
  }

  bool startStream(DpLink link, const DpTiming &timing)
  {
    DpMsaTu msa{};
    if (!computeDpMsaTu(timing, link, msa)) return false;
    if (!st_.phyConfigured || !st_.linkClocked) return false;
    if (!enablePixel0Clock(timing.pixelKhz, policy_.widebus)) return false;

    // 1. Push idle pattern before switching mainlink to active video.
    (void)pushIdle();

    // 2. Program DP LINK MSA, exact SW MVID/NVID, exact TU + boundary moderation, timing & polarity.
    const DpSwMvidNvid mn = computeDpSwMvidNvid(link.rateKhz, timing.pixelKhz);
    const DpTuConfig tu = computeDpTuConfig(timing, link);
    const uint32_t vb1 = uint32_t(tu.validBoundary) | (uint32_t(tu.delayStartLink) << 16);
    uint32_t vb2 = 0u;
    if (tu.moderationEn) {
      vb2 = 1u | (uint32_t(tu.validLowerBoundary) << 1) |
            (uint32_t(tu.upperCount) << 16) | (uint32_t(tu.lowerCount) << 20);
    }

    hal_->wr(kDpLink + mmio_regs::kLinkSwMvid, mn.mvid);
    hal_->wr(kDpLink + mmio_regs::kLinkSwNvid, mn.nvid);
    hal_->wr(kDpLink + kLinkTotalHorVer, (uint32_t(msa.vTotal) << 16) | uint32_t(msa.hTotal));
    hal_->wr(kDpLink + mmio_regs::kLinkStartHorVer, (uint32_t(msa.vStart) << 16) | uint32_t(msa.hStart));
    const uint32_t widthPol = (uint32_t(msa.vSyncWidth) << 16) |
                              (msa.vSyncPositive ? 0u : (1u << 31)) |
                              uint32_t(msa.hSyncWidth) |
                              (msa.hSyncPositive ? 0u : (1u << 15));
    hal_->wr(kDpLink + mmio_regs::kLinkHsyncVsyncWidthPol, widthPol);
    hal_->wr(kDpLink + kLinkActiveHorVer, (uint32_t(msa.vActive) << 16) | uint32_t(msa.hActive));
    hal_->wr(kDpLink + kLinkMisc, uint32_t(msa.misc0 | 1u) | (uint32_t(msa.misc1) << 8)); // MISC0 bit 0 = synchronous clock
    hal_->wr(kDpLink + mmio_regs::kLinkValidBoundary, vb1);
    hal_->wr(kDpLink + kLinkTu, uint32_t(tu.tuSizeMinus1));
    hal_->wr(kDpLink + mmio_regs::kLinkValidBoundary2, vb2);
    const uint32_t oldLevels = hal_->rd(kDpLink + kLinkLevels);
    hal_->wr(kDpLink + kLinkLevels,
             ((oldLevels == 0xffffffffu ? 0u : oldLevels) & 0xfe0u) | mmio_regs::safeToExitLevelForLanes(link.lanes));
    hal_->wr(kDpLink + mmio_regs::kLinkHbr2ScramblerReset, 0x00002000u);
    hal_->wr(kDpLink + mmio_regs::kLinkCompModeCtrl, 0u);
    // Ensure FLUSH_MODE[24:23]=0 so MSA/MVID/NVID/TU latch immediately on SEND_VIDEO.
    const uint32_t ml = hal_->rd(kDpLink + kLinkMainlinkCtrl);
    hal_->wr(kDpLink + kLinkMainlinkCtrl,
             (((ml == 0xffffffffu ? 0u : ml) & ~mmio_regs::kLinkFlushModeSdePeriph) |
              mmio_regs::kLinkMainlinkEn | mmio_regs::kLinkFbBoundarySel));

    // 3. Configure DP P0 stream interface (widebus DATABUS_WIDEN = BIT(4) matching DPU INTF0 widebus, DSC_DTO = 0).
    hal_->wr(kDpP0 + mmio_regs::kP0StreamCfg, 0u);
    uint32_t p0Cfg = hal_->rd(kDpP0 + kP0IntfConfig);
    if (p0Cfg == 0xffffffffu) p0Cfg = 0;
    if (policy_.widebus) p0Cfg |= mmio_regs::kP0IntfConfigWidebus;
    else p0Cfg &= ~mmio_regs::kP0IntfConfigWidebus;
    hal_->wr(kDpP0 + kP0IntfConfig, p0Cfg);
    hal_->wr(kDpP0 + mmio_regs::kP0DscDto, 0u);

    if (policy_.enableTpg) {
      // Built-in DP P0 checkered color-bar TPG diagnostic (piano-dp-tpg=1).
      const uint32_t hbp = (timing.hBlank > timing.hSyncOffset + timing.hSyncWidth)
                               ? (uint32_t(timing.hBlank) - timing.hSyncOffset - timing.hSyncWidth) : 16u;
      const uint32_t vbp = (timing.vBlank > timing.vSyncOffset + timing.vSyncWidth)
                               ? (uint32_t(timing.vBlank) - timing.vSyncOffset - timing.vSyncWidth) : 4u;
      const uint32_t tpgHAct = policy_.widebus ? (timing.hActive / 2u) : timing.hActive;
      const uint32_t tpgHTot = tpgHAct + hbp + timing.hSyncWidth + timing.hSyncOffset;
      const uint32_t hStart = timing.hSyncWidth + hbp;
      const uint32_t hEnd = tpgHTot - timing.hSyncOffset - 1u;
      const uint32_t vTotal = uint32_t(timing.vActive) + timing.vBlank;
      const uint32_t vStart = timing.vSyncWidth + vbp;
      const uint32_t dispVStart = vStart * tpgHTot + hStart;
      const uint32_t dispVEnd = (vStart + timing.vActive) * tpgHTot - timing.hSyncOffset - 1u;

      hal_->wr(kDpP0 + kP0HsyncCtl, (tpgHTot << 16) | timing.hSyncWidth);
      hal_->wr(kDpP0 + kP0VsyncPeriodF0, vTotal * tpgHTot);
      hal_->wr(kDpP0 + mmio_regs::kP0VsyncPeriodF1, 0u);
      hal_->wr(kDpP0 + mmio_regs::kP0VsyncPulseWidthF0, timing.vSyncWidth * tpgHTot);
      hal_->wr(kDpP0 + mmio_regs::kP0VsyncPulseWidthF1, 0u);
      hal_->wr(kDpP0 + kP0DisplayHctl, (hEnd << 16) | hStart);
      hal_->wr(kDpP0 + mmio_regs::kP0ActiveHctl, 0u);
      hal_->wr(kDpP0 + mmio_regs::kP0DispVStartF0, dispVStart);
      hal_->wr(kDpP0 + mmio_regs::kP0DispVStartF1, 0u);
      hal_->wr(kDpP0 + mmio_regs::kP0DispVEndF0, dispVEnd);
      hal_->wr(kDpP0 + mmio_regs::kP0DispVEndF1, 0u);
      hal_->wr(kDpP0 + mmio_regs::kP0ActVStartF0, 0u);
      hal_->wr(kDpP0 + mmio_regs::kP0ActVStartF1, 0u);
      hal_->wr(kDpP0 + mmio_regs::kP0ActVEndF0, 0u);
      hal_->wr(kDpP0 + mmio_regs::kP0ActVEndF1, 0u);
      hal_->wr(kDpP0 + mmio_regs::kP0PolarityCtl, 0u);
      hal_->wr(kDpP0 + kP0TpgMain, 0x100u); // checkered rectangles
      hal_->wr(kDpP0 + mmio_regs::kP0TpgVideoCfg, 0x05u); // 8-bit RGB
      hal_->wr(kDpP0 + kP0BistEnable, 1u);
      hal_->wr(kDpP0 + kP0TimingEngineEn, 1u);
    } else {
      hal_->wr(kDpP0 + kP0TpgMain, 0u);
      hal_->wr(kDpP0 + kP0BistEnable, 0u);
      hal_->wr(kDpP0 + kP0TimingEngineEn, 0u);
    }

    // 4. Enable hardware MISR & source CRC so live telemetry proves non-zero pixels enter mdss_dp0.
    hal_->wr(kDpLink + mmio_regs::kLinkMisrCtrl, 0x501u);
    hal_->wr(kDpLink + mmio_regs::kLinkSrcCrcCtrl, 0x101u);

    // 5. Optional DP Audio SDP/ACR (when piano-dp-audio=1).
    if (policy_.allowAudio) configureAudio(link.rateKhz);

    st_.streamActive = true;
    // 6. In level 3 DPU mode (deferSendVideo=1, TPG off), wait for DPU INTF0 to start before SEND_VIDEO!
    if (policy_.deferSendVideo && !policy_.enableTpg) {
      hal_->wr(kDpLink + kLinkStateCtrl, 0u);
      snapshotStreamRegs();
      return true;
    }
    (void)engageVideoStream();
    return true;
  }

  // Engage SEND_VIDEO once DPU INTF0 (or P0 TPG) is emitting active pixel & sync pulses.
  bool engageVideoStream()
  {
    if (!st_.streamActive || !st_.linkClocked || !st_.pixelClocked) return false;
    hal_->wr(kDpLink + kLinkStateCtrl, 0u);
    hal_->delayUs(200);
    hal_->wr(kDpAhb + kAhbIntrStatus2, (mmio_regs::kIntr2ReadyForVideo | mmio_regs::kIntr2IdlePatternSent) << 1);
    hal_->wr(kDpLink + kLinkStateCtrl, mmio_regs::kLinkStateSendVideo);
    st_.videoReadyOk = pollBit(kDpLink + kLinkMainlinkReady, 1u, 100000) ? 1u : 0u;
    snapshotStreamRegs();
    return st_.videoReadyOk != 0u;
  }

  // Re-arm SEND_VIDEO cleanly (idle -> SEND_VIDEO).
  bool rearmVideoStream()
  {
    if (!st_.streamActive || !st_.linkClocked || !st_.pixelClocked) return false;
    (void)pushIdle();
    return engageVideoStream();
  }

  // Sample live MISR/CRC pixel checksums and post-stream DPCD 0x200..0x207 sink lock status.
  void samplePostStreamDiag()
  {
    if (!st_.streamActive || !st_.linkClocked) return;
    snapshotStreamRegs();
    st_.lastMisrR = hal_->rd(kDpLink + mmio_regs::kLinkMisrR);
    st_.lastMisrG = hal_->rd(kDpLink + mmio_regs::kLinkMisrG);
    st_.lastMisrB = hal_->rd(kDpLink + mmio_regs::kLinkMisrB);
    st_.lastCrcRg = hal_->rd(kDpLink + mmio_regs::kLinkSrcCrcRg);
    st_.lastCrcB = hal_->rd(kDpLink + mmio_regs::kLinkSrcCrcB);
    if (st_.auxReady) {
      uint8_t buf[8]{};
      if (auxRead(0x200u, buf, sizeof buf) == DpAuxStatus::Ack) {
        st_.postDpcdOk = 1u;
        for (size_t i = 0; i < 8u; ++i) st_.postDpcd[i] = buf[i];
      } else {
        st_.postDpcdOk = 0u;
      }
    }
  }

  void snapshotStreamRegs()
  {
    st_.lastMlReady = hal_->rd(kDpLink + kLinkMainlinkReady);
    st_.lastIntr2 = hal_->rd(kDpAhb + kAhbIntrStatus2);
    st_.lastClkActive = hal_->rd(kDpAhb + kAhbClkActive);
    st_.lastPx0Cbcr = hal_->rd(pianodpu::kDispCc + kCcDpPixel0);
    st_.lastTuReg = hal_->rd(kDpLink + kLinkTu);
    st_.lastVb1Reg = hal_->rd(kDpLink + mmio_regs::kLinkValidBoundary);
    st_.lastVb2Reg = hal_->rd(kDpLink + mmio_regs::kLinkValidBoundary2);
    st_.lastMvidReg = hal_->rd(kDpLink + mmio_regs::kLinkSwMvid);
    st_.lastNvidReg = hal_->rd(kDpLink + mmio_regs::kLinkSwNvid);
    st_.lastP0CfgReg = hal_->rd(kDpP0 + kP0IntfConfig);
  }

  void configureAudio(uint32_t linkRateKhz)
  {
    const audio::AcrParams acr = audio::computeAcr(linkRateKhz, 48000u);
    if (!acr.valid) return;
    const audio::SdpHeader ts = audio::encodeSdpHeader(
        0x00u, audio::kSdpTypeAudioTimestamp,
        uint8_t(acr.maud & 0xffu), uint8_t((acr.maud >> 8) & 0xffu));
    const audio::AudioInfoFrame info = audio::buildAudioInfoFrame({48000u, 2u, 16u});
    if (!info.valid) return;
    auto pack4 = [](const uint8_t *p) -> uint32_t {
      return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    };
    hal_->wr(kDpLink + mmio_regs::kLinkAudioTimestamp0, pack4(ts.hb));
    hal_->wr(kDpLink + mmio_regs::kLinkAudioTimestamp1, pack4(ts.pb));
    hal_->wr(kDpLink + mmio_regs::kLinkAudioInfoFrame0, pack4(info.header.hb));
    hal_->wr(kDpLink + mmio_regs::kLinkAudioInfoFrame1, pack4(info.db));
    hal_->wr(kDpLink + mmio_regs::kLinkAudioInfoFrame2, pack4(info.db + 4));
    hal_->wr(kDpLink + mmio_regs::kLinkSdpCfg, 0x00000003u); // enable timestamp + audio infoframe SDP
    hal_->wr(kDpLink + mmio_regs::kLinkSdpCfg2, 0x00000001u);
    hal_->wr(kDpLink + mmio_regs::kLinkAudioCfg, 1u);
    hal_->wr(kDpLink + mmio_regs::kLinkSdpCfg3, 1u); // UPDATE_SDP
  }

  // Exit SEND_VIDEO cleanly via PUSH_IDLE while INTF0, PIXEL0, and LINK clocks are still active.
  bool quiesceVideo()
  {
    if (!st_.streamActive || !st_.linkClocked) return true;
    const bool ok = pushIdle();
    st_.streamActive = false;
    return ok;
  }

  void teardown()
  {
    // Exact SM8750 clean teardown order (matching msm dp_ctrl_off + DpuDpScanout/DpAuxEngine/DpSm8750):
    //   1. PUSH_IDLE while video/link clocks are still active (so mdss_dp0 exits SEND_VIDEO cleanly!)
    //   2. Clear P0 & LINK_STATE_CTRL, disable MAINLINK_CTRL enable bit
    //   3. Halt PIXEL0 CBCR (wait CLK_OFF) & park PIXEL0 RCG back to TCXO
    //   4. Halt LINK_INTF & LINK CBCRs (wait CLK_OFF) & park LINK RCG back to TCXO
    //   5. ONLY AFTER link clocks are halted: zero TX swing/pre-emphasis + DP_PHY_CFG=0 + PD_CTL=0x02
    //   6. Release QMP combo lease (DEPART_KEEP_COM -> assert kOvrdDp & restore MODE=1; POWER_DOWN_COM -> off)
    //   7. Disable AUX engine & halt AUX CBCR (wait CLK_OFF) -> restore DIO4485.
    if (st_.streamActive && st_.linkClocked) {
      (void)pushIdle();
    }
    if (st_.pixelClocked) {
      hal_->wr(kDpP0 + kP0TpgMain, 0u);
      hal_->wr(kDpP0 + kP0BistEnable, 0u);
      hal_->wr(kDpP0 + kP0TimingEngineEn, 0u);
      const uint32_t p0 = hal_->rd(kDpP0 + kP0IntfConfig);
      if (p0 != 0xffffffffu) hal_->wr(kDpP0 + kP0IntfConfig, p0 & ~mmio_regs::kP0IntfConfigWidebus);
    }
    if (st_.linkClocked) {
      hal_->wr(kDpLink + mmio_regs::kLinkMisrCtrl, 0u);
      hal_->wr(kDpLink + mmio_regs::kLinkSrcCrcCtrl, 0u);
      hal_->wr(kDpLink + kLinkStateCtrl, 0u);
      const uint32_t ml = hal_->rd(kDpLink + kLinkMainlinkCtrl);
      if (ml != 0xffffffffu) hal_->wr(kDpLink + kLinkMainlinkCtrl, ml & ~mmio_regs::kLinkMainlinkEn);
    }
    if (st_.pixelClocked) {
      (void)disableBranch(kCcDpPixel0);
      parkRcgToXo(kCcDpPixel0Rcg);
      st_.pixelClocked = false;
    }
    if (st_.linkClocked) {
      (void)disableBranch(kCcDpLinkIntf);
      (void)disableBranch(kCcDpLink);
      parkRcgToXo(kCcDpLinkRcg);
      st_.linkClocked = false;
    }
    // Power down DP PHY half cleanly AFTER all PLL-parented DISPCC branches are halted & parked!
    if (st_.leaseHeld) {
      const uint64_t txa = pianousbhost::kQmp + kQmpDpTxA;
      const uint64_t txb = pianousbhost::kQmp + kQmpDpTxB;
      const uint64_t dpPhy = pianousbhost::kQmp + kQmpDpPhy;
      hal_->wr(txa + mmio_regs::kTxDrvLvl, 0u);
      hal_->wr(txa + mmio_regs::kTxEmpPost1Lvl, 0u);
      hal_->wr(txb + mmio_regs::kTxDrvLvl, 0u);
      hal_->wr(txb + mmio_regs::kTxEmpPost1Lvl, 0u);
      hal_->wr(dpPhy + kDpPhyCfg, 0u);
      hal_->wr(dpPhy + kDpPhyPdCtl, kPdPoweredOff);
      PianoQmpComboExit ex{};
      if (hal_->releaseDpLease(st_.pinD, true, &ex)) {
        applyDpComExit(ex);
        st_.comWordAfter = ex.word_after;
      }
      st_.leaseHeld = false;
    }
    if (st_.auxReady) {
      hal_->wr(kDpAux + kAuxCtrl, 0u);
      hal_->wr(kDpAux + kAuxHpdCtrl, 0u);
      st_.auxReady = false;
    }
    if (st_.auxClocked) {
      (void)disableBranch(kCcDpAux);
      st_.auxClocked = false;
    }
    if (policy_.dpMux) {
      (void)hal_->setDioMode(false, true, 0u);
    }
    st_.phyConfigured = false;
    st_.streamActive = false;
    st_.curRateKhz = 0;
    st_.curLanes = 0;
    st_.curVcoDivClkHz = 0;
  }

 private:
  bool pollBit(uint64_t pa, uint32_t mask, unsigned timeoutUs)
  {
    for (unsigned us = 0; us <= timeoutUs; us += 100) {
      const uint32_t v = hal_->rd(pa);
      if (v != 0xffffffffu && (v & mask) == mask) return true;
      hal_->delayUs(100);
    }
    const uint32_t v = hal_->rd(pa);
    return v != 0xffffffffu && (v & mask) == mask;
  }

  void snapshotDpCom()
  {
    const uint64_t com = pianousbhost::kQmp;
    st_.comModeRd = hal_->rd(com + pianousbhost::kDpComPhyMode);
    st_.comSwRstRd = hal_->rd(com + pianousbhost::kDpComSwReset);
    st_.comPwrdnRd = hal_->rd(com + pianousbhost::kDpComPowerDown);
    st_.comTypecRd = hal_->rd(com + pianousbhost::kDpComTypec);
    st_.comOvrdRd = hal_->rd(com + pianousbhost::kDpComResetOvrd);
  }

  bool applyDpComEntry(const PianoQmpComboPlan &plan)
  {
    const uint64_t com = pianousbhost::kQmp;
    auto mod = [&](uint32_t off, uint32_t mask, uint32_t val) {
      const uint32_t cur = hal_->rd(com + off);
      if (cur == 0xffffffffu) return false;
      hal_->wr(com + off, (cur & ~mask) | (val & mask));
      return true;
    };
    constexpr uint32_t kOvrdDp = kOvrdDpReset | kOvrdDpResetMux;
    constexpr uint32_t kOvrdUsb = kOvrdUsbReset | kOvrdUsbResetMux;

    if (plan.com_action == PIANO_QMP_ACTION_BRING_UP) {
      if (!mod(pianousbhost::kDpComPowerDown, 1u, 1u)) return false;
      uint32_t ovrd = hal_->rd(com + pianousbhost::kDpComResetOvrd);
      if (ovrd == 0xffffffffu) return false;
      ovrd |= kOvrdDp | kOvrdUsb;
      hal_->wr(com + pianousbhost::kDpComResetOvrd, ovrd);
      hal_->wr(com + pianousbhost::kDpComTypec, plan.typec_ctrl & 3u);
      if (!mod(pianousbhost::kDpComPhyMode, 7u, plan.phy_mode)) return false;
      if (plan.clear_dp_reset) ovrd &= ~kOvrdDp;
      if (plan.clear_usb3_reset) ovrd &= ~kOvrdUsb;
      hal_->wr(com + pianousbhost::kDpComResetOvrd, ovrd);
      if (!mod(pianousbhost::kDpComSwi, 3u, 0u)) return false;
      if (plan.pulse_sw_reset) {
        if (!mod(pianousbhost::kDpComSwReset, 1u, 1u) || !mod(pianousbhost::kDpComSwReset, 1u, 0u)) return false;
        hal_->markResetDone();
      }
      hal_->delayUs(20);
      snapshotDpCom();
      return true;
    }
    if (plan.com_action == PIANO_QMP_ACTION_UPGRADE_TO_PIN_D ||
        plan.com_action == PIANO_QMP_ACTION_ATTACH_PEER) {
      // Pin D join/re-join alongside live USB3: assert ONLY DP reset override while programming
      // TYPEC orientation and PHY_MODE=0x3, then release DP reset — NEVER pulsing DP_COM_SW_RESET
      // or touching USB3 reset bits (3:2).
      const uint32_t pwrdn = hal_->rd(com + pianousbhost::kDpComPowerDown);
      if (pwrdn == 0xffffffffu) return false;
      if (!(pwrdn & 1u) && !mod(pianousbhost::kDpComPowerDown, 1u, 1u)) return false;
      if (!mod(pianousbhost::kDpComResetOvrd, kOvrdDp, kOvrdDp)) return false;
      if (!mod(pianousbhost::kDpComTypec, 3u, plan.typec_ctrl & 3u)) return false;
      if (!mod(pianousbhost::kDpComPhyMode, 7u, plan.phy_mode)) return false;
      if (plan.clear_dp_reset && !mod(pianousbhost::kDpComResetOvrd, kOvrdDp, 0u)) return false;
      const uint32_t swr = hal_->rd(com + pianousbhost::kDpComSwReset);
      if (swr != 0xffffffffu && (swr & 1u)) {
        if (!mod(pianousbhost::kDpComSwReset, 1u, 0u)) return false;
      }
      hal_->delayUs(20);
      snapshotDpCom();
      return true;
    }
    return false;
  }

  void applyDpComExit(const PianoQmpComboExit &ex)
  {
    const uint64_t com = pianousbhost::kQmp;
    auto mod = [&](uint32_t off, uint32_t mask, uint32_t val) {
      const uint32_t cur = hal_->rd(com + off);
      if (cur != 0xffffffffu) hal_->wr(com + off, (cur & ~mask) | (val & mask));
    };
    constexpr uint32_t kOvrdDp = kOvrdDpReset | kOvrdDpResetMux;
    constexpr uint32_t kOvrdUsb = kOvrdUsbReset | kOvrdUsbResetMux;

    if (ex.com_action == PIANO_QMP_TEARDOWN_DEPART_KEEP_COM) {
      // Hold DP half in reset and restore PHY_MODE=0x1 (USB3-only) while leaving USB3 peer untouched.
      mod(pianousbhost::kDpComResetOvrd, kOvrdDp, kOvrdDp);
      mod(pianousbhost::kDpComPhyMode, 7u, 1u);
      return;
    }
    if (ex.com_action == PIANO_QMP_TEARDOWN_POWER_DOWN_COM) {
      mod(pianousbhost::kDpComResetOvrd, kOvrdDp | kOvrdUsb, kOvrdDp | kOvrdUsb);
      mod(pianousbhost::kDpComPhyMode, 7u, 0u);
      mod(pianousbhost::kDpComTypec, 3u, 0u);
      mod(pianousbhost::kDpComSwi, 3u, 0u);
      mod(pianousbhost::kDpComSwReset, 1u, 1u);
      mod(pianousbhost::kDpComPowerDown, 1u, 0u);
    }
  }

  DpAuxStatus auxTransfer(bool native, bool isRead, bool noSendAddr, bool noSendStop,
                          uint32_t addr, uint8_t *buf, size_t len)
  {
    if (!st_.auxReady || !buf || !len || len > 16) return DpAuxStatus::IoError;
    uint8_t hdr[4] = {
        uint8_t(((addr >> 16) & 0x0fu) | (isRead ? 0x10u : 0x00u)),
        uint8_t((addr >> 8) & 0xffu),
        uint8_t(addr & 0xffu),
        uint8_t((len - 1u) & 0xffu),
    };
    const size_t txBytes = isRead ? 4u : (4u + len);
    for (size_t i = 0; i < txBytes; ++i) {
      const uint8_t b = (i < 4u) ? hdr[i] : buf[i - 4u];
      uint32_t reg = (uint32_t(b) << 8) & 0xff00u;
      if (i == 0) reg |= mmio_regs::kAuxDataIndexWrite;
      hal_->wr(kDpAux + mmio_regs::kAuxDataReg, reg);
    }

    // Clear stale AUX interrupts before GO.
    hal_->wr(kDpAux + kAuxTransCtrl, 0u);
    hal_->wr(kDpAhb + kAhbIntrStatus, mmio_regs::kIntrAuxAll << 1);

    uint32_t trans = mmio_regs::kAuxTransGo;
    if (!native) {
      trans |= mmio_regs::kAuxTransI2c;
      if (noSendAddr) trans |= mmio_regs::kAuxTransNoSendAddr;
      if (noSendStop) trans |= mmio_regs::kAuxTransNoSendStop;
    }
    hal_->wr(kDpAux + kAuxTransCtrl, trans);

    uint32_t intr = 0;
    bool done = false;
    for (unsigned us = 0; us <= 50000; us += 50) {
      intr = hal_->rd(kDpAhb + kAhbIntrStatus) & mmio_regs::kIntrAuxAll;
      if (intr) {
        done = true;
        break;
      }
      hal_->delayUs(50);
    }
    // Acknowledge whatever fired.
    if (intr) hal_->wr(kDpAhb + kAhbIntrStatus, intr << 1);
    hal_->wr(kDpAux + kAuxTransCtrl, 0u);

    if (!done || (intr & mmio_regs::kIntrTimeout)) {
      ++st_.auxTimeouts;
      return DpAuxStatus::Timeout;
    }
    if (intr & (mmio_regs::kIntrNackDefer | mmio_regs::kIntrI2cDefer)) {
      ++st_.auxDefers;
      return DpAuxStatus::Defer;
    }
    if (intr & (mmio_regs::kIntrI2cNack | mmio_regs::kIntrWrongAddr)) {
      ++st_.auxErrors;
      return DpAuxStatus::Nack;
    }
    if (intr & (mmio_regs::kIntrAuxError | mmio_regs::kIntrWrongDataCnt)) {
      ++st_.auxErrors;
      return DpAuxStatus::IoError;
    }
    if (!(intr & mmio_regs::kIntrAuxXferDone)) {
      ++st_.auxErrors;
      return DpAuxStatus::IoError;
    }

    if (isRead) {
      hal_->wr(kDpAux + mmio_regs::kAuxDataReg, mmio_regs::kAuxDataIndexWrite | mmio_regs::kAuxDataRead);
      (void)hal_->rd(kDpAux + mmio_regs::kAuxDataReg); // dummy first read per Qualcomm AUX FIFO spec
      for (size_t i = 0; i < len; ++i) {
        const uint32_t word = hal_->rd(kDpAux + mmio_regs::kAuxDataReg);
        buf[i] = uint8_t((word >> 8) & 0xffu);
      }
    }
    return DpAuxStatus::Ack;
  }

  Hal *hal_ = nullptr;
  DpBringupPolicy policy_{};
  DpBringupState st_{};
};

} // namespace pianodp
