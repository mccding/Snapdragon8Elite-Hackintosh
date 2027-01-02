// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu Phase C: Orthogonal DPU 12.0 external DisplayPort pipe (SM8750):
//   CTL1 (0x16000) + DMA2 [single LM2 <= 2560] or DMA2+DMA3 [dual LM2+LM3 + MERGE_3D_1 <= 4096]
//   + INTF0 (0x34000, widebus_en=1 / 2ppc) + TOP DP_PHY_INTF_SEL (0x460).
//
// Strictly orthogonal to the internal panel path (CTL0 / VIG0+VIG1 / DMA4 cursor / LM0+LM1 / INTF1+INTF2):
// zero writes ever touch panel registers. Portable and ASan/UBSan host-tested (tests/dpu_external_pipe_host.cpp).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "DpuHw.h"
#include "DpuSmmu.h"
#include <PianoDpScanout.h>

namespace pianodpu {
namespace extpipe {

// Orthogonal external-pipe SMMU IOVA region in L1[0]->L2 (below 1 GiB, completely separate from panel 0x10000000..0x1fffffff
// and cursor 0x08000000..0x081fffff). Allocated on demand only when external DP scanout activates!
constexpr uint32_t kExtIovaBase = 0x20000000u;
constexpr uint32_t kExtSlotBytes = smmu::kSlotBytes; // 64 MiB per slot (fits up to 4096x2160x4 = 35.4 MiB)
constexpr unsigned kExtSlots = 2;
constexpr unsigned kExtL3PerSlot = smmu::kL3PerSlot; // 32 L3 pages per 64 MiB slot
constexpr uint32_t extSlotIova(unsigned slot) { return kExtIovaBase + kExtSlotBytes * slot; }
static_assert(kExtIovaBase >= smmu::slotIova(smmu::kSlots), "external IOVA sits cleanly above panel slots");
static_assert(extSlotIova(kExtSlots) <= 0x40000000u, "external IOVA stays inside L1[0] (0..1 GiB)");

// DPU 12.0 orthogonal resource assignments for external DP0:
// Use DSPP-free LM4/LM5 + MERGE_3D_2 (PINGPONG4 -> INTF0) so no uninitialized DSPP sits in the DP path.
constexpr unsigned kExtCtl = 1;       // CTL1 (panel owns CTL0)
constexpr unsigned kExtPipeL = 6;     // kPipes[6] = DMA2 (base 0x28000, flushBit 24, activeBit 2)
constexpr unsigned kExtPipeR = 7;     // kPipes[7] = DMA3 (base 0x2a000, flushBit 25, activeBit 3)
constexpr unsigned kExtLmL = 4;       // LM4 (0x48000, flushBit 10, DSPP-free)
constexpr unsigned kExtLmR = 5;       // LM5 (0x49000, flushBit 20, DSPP-free)
constexpr unsigned kExtMerge3d = 2;   // MERGE_3D_2 (0x50000, merges PINGPONG4+5 -> INTF0)
constexpr unsigned kExtIntf = 0;      // INTF0 (0x34000, DP0)
constexpr uint32_t kSingleLmMaxWidth = 2560u;
constexpr uint32_t kDualLmMaxWidth = 4096u;

// Linear BGRA8888 SSPP encoding (matches DpuSurvey.h decodeFormat -> flippableBgra):
//   G=8(3), B=8(3), R=8(3), A=8(3), alpha=0(opaque XRGB/BGRX for base), bpp=4(3<<9),
//   unpackCount=4(3<<12), tight=1(1<<17), fetchType=0(linear interleaved), frameFormat=0(linear).
constexpr uint32_t kSsppFmtBgrx8888 = 0x000236ffu;
// Unpack order: byte0=B(1), byte1=G(0), byte2=R(2), byte3=A(3) -> 0x03020001.
constexpr uint32_t kSsppUnpackBgra = 0x03020001u;
constexpr uint32_t kSsppOpPeOverride = 1u << 31; // PE_OVERRIDE (required for SW_PIX_EXT on DPU12)
constexpr uint32_t kSsppUbwcErrClear = 1u << 31;

// LM v12 blend stage 0: opaque foreground (FG_ALPHA_FG_CONST=0 | BG_ALPHA_BG_CONST=1<<8 = 0x100),
// constant fg_alpha=0x3ff, bg_alpha=0. Matches SM8750 DPU 12.0 opaque primary stage setup.
constexpr uint32_t kLmBlendOpaqueFg = 0x00000100u;
constexpr uint32_t kLmConstAlphaOpaque = 0x03ff0000u;
constexpr uint32_t kLmSrcNone = 0x0000c0c0u;
constexpr uint32_t lmSrcSelectDma(unsigned dmaId) { return 0x0000c000u | (dmaId & 0x0fu); }
constexpr uint32_t kMerge3dModeHRowInt = 3u; // BLEND_3D_H_ROW_INT for dual-LM side-by-side merge

// INTF0 DP bits (SM8750 DPU 12.0):
constexpr uint32_t kIntfCfgActiveH = 1u << 29;
constexpr uint32_t kIntfCfgActiveV = 1u << 30;
constexpr uint32_t kIntfCfgProgFetch = 1u << 31;
constexpr uint32_t kIntfCfg2Widebus = 1u << 0;
constexpr uint32_t kIntfCfg2DataHctl = 1u << 4;
constexpr uint32_t kIntfActDataHctl = 0x068u;
constexpr uint32_t kIntfPanelFmtRgb8 = 0x213fu; // 8bpc G/B/R + 0x21 << 8
constexpr uint32_t kExtFetchConfig = 0x00000087u; // matches DpuFlip.h kCursorDefaultFetchCfg
constexpr uint32_t kTopIntrClearOff = 0x018u;

// SSPP QoS LUTs for SM8750 DPU12 linear RGB scanout (prevents INTF0 underrun under dual-display DDR load).
constexpr uint32_t kQosDangerLutLinear = 0x0003ffffu;
constexpr uint32_t kQosSafeLutLinear = 0x0000fe00u;
constexpr uint32_t kQosCreqLut0Linear = 0x44332211u;
constexpr uint32_t kQosCreqLut1Linear = 0x00006655u;
constexpr uint32_t kQosCtrlEnable = 0x00000001u;

// Dual-display bandwidth estimator (panel 3200x2136@120 + external WxH@Hz, 4 Bpp, 1.2x overhead) in KB/s.
constexpr uint64_t estimateDualDisplayKBps(uint32_t extW, uint32_t extH, uint32_t extHz)
{
  const uint64_t panelKBps = (uint64_t(kPanelWidth) * kPanelHeight * 4ull * 120ull * 120ull) / 100000ull;
  const uint64_t extKBps = (uint64_t(extW) * extH * 4ull * extHz * 120ull) / 100000ull;
  return panelKBps + extKBps;
}
// Above 2560px wide external display, dual-screen traffic exceeds ~4.8 GB/s (up to 5.27 GB/s at 4K60) -> request DDR/MDP floor.
constexpr bool needsBandwidthFloorBoost(uint32_t extW, uint32_t extH, uint32_t extHz)
{
  return extW > kSingleLmMaxWidth || estimateDualDisplayKBps(extW, extH, extHz) >= 4800000ull;
}

struct ExtPipeState {
  bool configured = false;
  bool dualLm = false;
  bool widebus = true;
  bool bwFloorRequested = false;
  uint32_t width = 0, height = 0, hz = 0;
  uint32_t leftW = 0, rightW = 0;
  uint32_t activeIova = 0;
  uint32_t activeRowBytes = 0;
  uint32_t flips = 0;
  uint32_t underruns = 0;
  uint32_t lastLatchUs = 0;
};

// Pitfall 6 safety helper: wait until panel CTL0_FLUSH == 0 (VSYNC fence) before any cross-CTL cursor migration.
template <class Io>
bool waitCtl0VsyncFence(Io &io, unsigned timeoutUs = 20000)
{
  const uint64_t ctl0Flush = kMdp + kCtlBase + kCtlFlush;
  for (unsigned us = 0; us <= timeoutUs; us += 100) {
    if (io.rd(ctl0Flush) == 0u) return true;
    io.delayUs(100);
  }
  return io.rd(ctl0Flush) == 0u;
}

template <class Io>
class ExternalPipe {
 public:
  explicit ExternalPipe(Io &io) : io_(io) {}

  const ExtPipeState &state() const { return st_; }

  bool configure(const PianoDpHotplugEvent &ev, uint32_t initialIova, uint32_t initialRowBytes)
  {
    if (!ev.connected || !ev.width || !ev.height || ev.width > kDualLmMaxWidth || (ev.width & 1u))
      return false;
    if (!ev.hTotal || !ev.vTotal || ev.hTotal <= ev.width || ev.vTotal <= ev.height) return false;
    if (!initialIova || initialRowBytes < ev.width * 4u || (initialRowBytes & 63u)) return false;

    const bool dual = ev.width > kSingleLmMaxWidth;
    const bool wide = ev.widebus != 0;
    const uint32_t leftW = dual ? (ev.width / 2u) : ev.width;
    const uint32_t rightW = dual ? (ev.width - leftW) : 0u;

    // 1. Optional bandwidth floor check when dual-display exceeds 2560px / 4.8 GB/s.
    st_.bwFloorRequested = needsBandwidthFloorBoost(ev.width, ev.height, ev.hz ? ev.hz : 60u);
    if (st_.bwFloorRequested) io_.requestBandwidthFloor(estimateDualDisplayKBps(ev.width, ev.height, ev.hz ? ev.hz : 60u));

    // 2. Program SSPP DMA2 (and DMA3 if dual-LM) with linear BGRA8888, SW_PIX_EXT, & VIG0-cloned QoS.
    programSspp(kExtPipeL, initialIova, initialRowBytes, leftW, ev.height, ev.width, ev.height);
    if (dual) programSspp(kExtPipeR, initialIova + leftW * 4u, initialRowBytes, rightW, ev.height, ev.width, ev.height);

    // 3. Program DSPP-free Layer Mixer LM4 (and LM5 + MERGE_3D_2 if dual-LM).
    programLm(kExtLmL, leftW, ev.height, kPipes[kExtPipeL].id, false);
    if (dual) {
      programLm(kExtLmR, rightW, ev.height, kPipes[kExtPipeR].id, true);
      io_.wr(kMdp + kMerge3dBase[kExtMerge3d], 0u);
      io_.wr(kMdp + kMerge3dBase[kExtMerge3d] + 4u, kMerge3dModeHRowInt);
    } else {
      io_.wr(kMdp + kMerge3dBase[kExtMerge3d], 0u);
      io_.wr(kMdp + kMerge3dBase[kExtMerge3d] + 4u, 0u);
    }

    // 4. Program INTF0 timing engine (with widebus_en=1 + bottom-right porch alignment).
    // On SM8750, INTF0 -> DP0 routing is static; leave TOP MDP_DP_PHY_INTF_SEL untouched.
    programIntf0(ev, dual, wide);

    // 5. Program CTL1 topology & atomic flush (NEVER touching CTL0!).
    const uint64_t ctl1 = kMdp + kCtlBase + kCtlStride * kExtCtl;
    const uint32_t pipeActive = (1u << kPipes[kExtPipeL].activeBit) | (dual ? (1u << kPipes[kExtPipeR].activeBit) : 0u);
    const uint32_t lmActive = (1u << kExtLmL) | (dual ? (1u << kExtLmR) : 0u);
    const uint32_t mergeActive = dual ? (1u << kExtMerge3d) : 0u;
    const uint32_t intfActive = 1u << kExtIntf;

    io_.wr(ctl1 + kCtlTop, 0xf0000000u); // video mode (bit 17 = 0), VM group 0xf
    io_.wr(ctl1 + kCtlFetchActive, pipeActive);
    io_.wr(ctl1 + kCtlPipeActive, pipeActive);
    io_.wr(ctl1 + kCtlLayerActive, lmActive);
    io_.wr(ctl1 + kCtlMerge3dActive, mergeActive);
    io_.wr(ctl1 + kCtlIntfActive, intfActive);
    io_.wr(ctl1 + kCtlIntfMaster, intfActive); // INTF_0 is master timing source for CTL1!

    // Sub-flush registers (including MERGE_3D_2 + CTL_PERIPH_FLUSH for mdss_dp0) + master CTL1_FLUSH.
    io_.wr(ctl1 + kCtlMerge3dFlush, 1u << kExtMerge3d);
    io_.wr(ctl1 + kCtlIntfFlush, 1u << kExtIntf);
    io_.wr(ctl1 + kCtlPeriphFlush, 1u << kExtIntf);
    uint32_t flush = (1u << kPipes[kExtPipeL].flushBit) | (1u << kLmFlushBit[kExtLmL]) |
                     (1u << 17) | (1u << 23) | (1u << 30) | (1u << 31); // CTL + MERGE_3D + PERIPH + INTF
    if (dual) flush |= (1u << kPipes[kExtPipeR].flushBit) | (1u << kLmFlushBit[kExtLmR]);
    io_.wr(ctl1 + kCtlFlush, flush);

    // Clear stale INTF0 underrun bit before enabling timing engine, then enable INTF0.
    io_.wr(kMdp + kTopIntrClearOff, 1u << kIntrIntfUnderrun[kExtIntf]);
    io_.wr(kMdp + kIntfBase + kIntfStride * kExtIntf + kIntfEn, 1u);

    st_.configured = true;
    st_.dualLm = dual;
    st_.widebus = wide;
    st_.width = ev.width;
    st_.height = ev.height;
    st_.hz = ev.hz;
    st_.leftW = leftW;
    st_.rightW = rightW;
    st_.activeIova = initialIova;
    st_.activeRowBytes = initialRowBytes;
    st_.flips = 0;
    st_.underruns = 0;
    st_.lastLatchUs = 0;
    return true;
  }

  bool flip(uint32_t iova, uint32_t rowBytes, uint32_t *latchUsOut = nullptr)
  {
    if (!st_.configured || !iova || rowBytes < st_.width * 4u || (rowBytes & 63u)) return false;

    const uint64_t pipeL = kMdp + kPipes[kExtPipeL].base;
    io_.wr(pipeL + kSrc0Addr, iova);
    io_.wr(pipeL + kYStride0, rowBytes);
    uint32_t flush = (1u << 17) | (1u << kPipes[kExtPipeL].flushBit);
    if (st_.dualLm) {
      const uint64_t pipeR = kMdp + kPipes[kExtPipeR].base;
      io_.wr(pipeR + kSrc0Addr, iova + st_.leftW * 4u);
      io_.wr(pipeR + kYStride0, rowBytes);
      flush |= 1u << kPipes[kExtPipeR].flushBit;
    }

    const uint64_t ctl1 = kMdp + kCtlBase + kCtlStride * kExtCtl;
    io_.wr(ctl1 + kCtlFlush, flush);

    uint32_t waitedUs = 0;
    bool latched = false;
    for (; waitedUs <= 25000; waitedUs += 100) {
      if ((io_.rd(ctl1 + kCtlFlush) & flush) == 0u) {
        latched = true;
        break;
      }
      io_.delayUs(100);
    }
    if (latchUsOut) *latchUsOut = waitedUs;
    st_.lastLatchUs = waitedUs;

    // Observe and clear TOP INTF0 underrun sticky bit (bit 24) without touching INTF1/2.
    const uint32_t urBit = 1u << kIntrIntfUnderrun[kExtIntf];
    const uint32_t intr = io_.rd(kMdp + kTopIntrStatus);
    if (intr != 0xffffffffu && (intr & urBit)) {
      ++st_.underruns;
      io_.wr(kMdp + kTopIntrClearOff, urBit);
    }

    if (!latched) return false;
    st_.activeIova = iova;
    st_.activeRowBytes = rowBytes;
    ++st_.flips;
    return true;
  }

  void teardown()
  {
    if (!st_.configured) return;
    const uint64_t intf0 = kMdp + kIntfBase + kIntfStride * kExtIntf;
    const uint64_t ctl1 = kMdp + kCtlBase + kCtlStride * kExtCtl;

    // 1. Stop INTF0 timing engine and WAIT for active frame to finish (INTF_STATUS bit 0 == 0, <=120 ms)
    //    while PIXEL0 clock is still ticking! Cutting PIXEL0 before frame end wedges INTF0/DP0!
    io_.wr(intf0 + kIntfEn, 0u);
    for (unsigned ms = 0; ms < 120u; ++ms) {
      const uint32_t st = io_.rd(intf0 + kIntfStatus);
      if (st != 0xffffffffu && (st & 1u) == 0u) break;
      io_.delayUs(1000);
    }

    // 2. Pulse CTL1_SW_RESET once INTF0 timing/fetch is idle so no stale flush bits remain.
    io_.wr(ctl1 + kCtlSwReset, 1u);
    for (unsigned us = 0; us <= 20000; us += 100) {
      if ((io_.rd(ctl1 + kCtlSwReset) & 1u) == 0u) break;
      io_.delayUs(100);
    }

    // 3. Disconnect CTL1, MERGE_3D_2, INTF0_MUX (0xf = none), LM4/LM5 blend stages, and DMA2/DMA3 addresses.
    io_.wr(kMdp + kMerge3dBase[kExtMerge3d], 0u);
    io_.wr(kMdp + kMerge3dBase[kExtMerge3d] + 4u, 0u);
    const uint32_t mux = io_.rd(intf0 + kIntfMux);
    if (mux != 0xffffffffu) io_.wr(intf0 + kIntfMux, (mux & ~0xfu) | 0xfu);
    io_.wr(ctl1 + kCtlTop, 0u);
    io_.wr(ctl1 + kCtlFetchActive, 0u);
    io_.wr(ctl1 + kCtlPipeActive, 0u);
    io_.wr(ctl1 + kCtlLayerActive, 0u);
    io_.wr(ctl1 + kCtlMerge3dActive, 0u);
    io_.wr(ctl1 + kCtlIntfActive, 0u);
    io_.wr(ctl1 + kCtlIntfMaster, 0u);
    const unsigned lmCount = st_.dualLm ? 2u : 1u;
    for (unsigned i = 0; i < lmCount; ++i) {
      const uint64_t lm = kMdp + kLmBase + kLmStride * (kExtLmL + i);
      io_.wr(lm + kLmBgSrcSel, kLmSrcNone);
      io_.wr(lm + lmStage(0) + kLmFgSrcSel, kLmSrcNone);
    }
    io_.wr(kMdp + kPipes[kExtPipeL].base + kSrc0Addr, 0u);
    if (st_.dualLm) io_.wr(kMdp + kPipes[kExtPipeR].base + kSrc0Addr, 0u);

    if (st_.bwFloorRequested) io_.releaseBandwidthFloor();
    st_.configured = false;
    st_.dualLm = false;
    st_.bwFloorRequested = false;
    st_.activeIova = 0;
  }

 private:
  void programSspp(unsigned pipeIdx, uint32_t iova, uint32_t rowBytes, uint32_t w, uint32_t h,
                   uint32_t fullW, uint32_t fullH)
  {
    const uint64_t b = kMdp + kPipes[pipeIdx].base;
    const uint64_t vig0 = kMdp + kPipes[0].base; // read-only firmware QoS/CDP/CLK source
    const uint32_t sz = (h << 16) | w;
    const uint32_t imgSz = (fullH << 16) | fullW;

    // Clone live firmware-tuned SM8750 fetch/QoS/CDP/CLK defaults from VIG0 (read-only),
    // clearing UBWC HBB bits [20:18] for linear fetch and falling back to safe defaults if unread.
    auto rdVig = [&](uint32_t off) -> uint32_t {
      const uint32_t v = io_.rd(vig0 + off);
      return v == 0xffffffffu ? 0u : v;
    };
    const uint32_t vigFetch = rdVig(kFetchConfig) & ~(7u << 18);
    const uint32_t fetchCfg = vigFetch ? vigFetch : kExtFetchConfig;
    const uint32_t dangerLut = rdVig(kDangerLut) ? rdVig(kDangerLut) : kQosDangerLutLinear;
    const uint32_t safeLut = rdVig(kSafeLut) ? rdVig(kSafeLut) : kQosSafeLutLinear;
    const uint32_t qosCtrl = rdVig(kQosCtrl) ? rdVig(kQosCtrl) : kQosCtrlEnable;
    const uint32_t creq0 = rdVig(kCreqLut0) ? rdVig(kCreqLut0) : kQosCreqLut0Linear;
    const uint32_t creq1 = rdVig(kCreqLut1) ? rdVig(kCreqLut1) : kQosCreqLut1Linear;
    const uint32_t cdpCntl = rdVig(kCdpCntl);
    const uint32_t clkCtrl = rdVig(kSsppClkCtrl);

    io_.wr(b + kMultirect, 0u);
    io_.wr(b + kSrcSize, sz);
    io_.wr(b + kSrcImgSize, imgSz);
    io_.wr(b + kSrcXy, 0u);
    io_.wr(b + kOutSize, sz);
    io_.wr(b + kOutXy, 0u);
    io_.wr(b + kSrc0Addr, iova);
    io_.wr(b + kSrc1Addr, 0u);
    io_.wr(b + kSrc2Addr, 0u);
    io_.wr(b + kSrc3Addr, 0u);
    io_.wr(b + kYStride0, rowBytes);
    io_.wr(b + kYStride1, 0u);
    io_.wr(b + kSrcFormat, kSsppFmtBgrx8888);
    io_.wr(b + kUnpack, kSsppUnpackBgra);
    io_.wr(b + kConstColor, 0u);
    io_.wr(b + kUbwcStatic, 0u);
    io_.wr(b + kUbwcError, kSsppUbwcErrClear);
    io_.wr(b + kFetchConfig, fetchCfg);
    // Program SW pixel extension windows (LR=0, TB=0, REQ=size) + PE_OVERRIDE bit 31 in SRC_OP_MODE!
    static constexpr uint32_t kPixExt[3] = {kSwPixExtC0, kSwPixExtC1, kSwPixExtC3};
    for (uint32_t ext : kPixExt) {
      io_.wr(b + ext + 0u, 0u);
      io_.wr(b + ext + 4u, 0u);
      io_.wr(b + ext + 8u, sz);
    }
    io_.wr(b + kOpMode, kSsppOpPeOverride);
    io_.wr(b + kDangerLut, dangerLut);
    io_.wr(b + kSafeLut, safeLut);
    io_.wr(b + kCreqLut0, creq0);
    io_.wr(b + kCreqLut1, creq1);
    io_.wr(b + kQosCtrl, qosCtrl);
    io_.wr(b + kCdpCntl, cdpCntl);
    io_.wr(b + kSsppClkCtrl, clkCtrl);
  }

  void programLm(unsigned lmIdx, uint32_t w, uint32_t h, unsigned dmaId, bool rightHalf)
  {
    const uint64_t b = kMdp + kLmBase + kLmStride * lmIdx;
    io_.wr(b + kLmOpMode, rightHalf ? (1u << 31) : 0u);
    io_.wr(b + kLmOutSize, (h << 16) | w);
    io_.wr(b + kLmBgSrcSel, kLmSrcNone);
    for (unsigned st = 0; st < kLmStages; ++st) {
      io_.wr(b + lmStage(st) + kLmConstAlpha, st == 0 ? kLmConstAlphaOpaque : 0u);
      io_.wr(b + lmStage(st) + kLmBlendOp, st == 0 ? kLmBlendOpaqueFg : 0u);
      io_.wr(b + lmStage(st) + kLmFgSrcSel, st == 0 ? lmSrcSelectDma(dmaId) : kLmSrcNone);
    }
  }

  void programIntf0(const PianoDpHotplugEvent &ev, bool dual, bool widebus)
  {
    const uint64_t b = kMdp + kIntfBase + kIntfStride * kExtIntf;
    // Widebus DP hardware requires bottom-right porch alignment (fold front porches into back porches)
    // before halving horizontal timing parameters to half-rate pixel clocks.
    uint32_t xres = ev.width;
    uint32_t hsw = ev.hSyncWidth;
    uint32_t hbp = ev.hBackPorch;
    uint32_t hfp = ev.hFrontPorch;
    uint32_t vbp = ev.vBackPorch;
    uint32_t vfp = ev.vFrontPorch;
    if (widebus) {
      hbp += hfp;
      hfp = 0u;
      vbp += vfp;
      vfp = 0u;
      xres >>= 1;
      hsw >>= 1;
      hbp >>= 1;
    }
    const uint32_t hsyncPeriod = hsw + hbp + xres + hfp;
    const uint32_t vsyncPeriod = ev.vSyncWidth + vbp + ev.height + vfp;

    const uint32_t hStart = hsw + hbp;
    const uint32_t hEnd = hStart + xres - 1u;
    const uint32_t dispVStart = (ev.vSyncWidth + vbp) * hsyncPeriod + hStart;
    const uint32_t dispVEnd = (vsyncPeriod - vfp) * hsyncPeriod - 1u - hfp;
    const uint32_t actVStart = dispVStart;
    const uint32_t actVEnd = actVStart + ev.height * hsyncPeriod - 1u;

    const uint32_t hctl = (hEnd << 16) | hStart;
    const uint32_t pol = (ev.vSyncPositive ? 0u : 2u) | (ev.hSyncPositive ? 0u : 1u);

    uint32_t intfCfg = io_.rd(b + kIntfConfig);
    if (intfCfg == 0xffffffffu) intfCfg = 0u;
    intfCfg = (intfCfg & ~kIntfCfgProgFetch) | kIntfCfgActiveH | kIntfCfgActiveV;

    io_.wr(b + kIntfEn, 0u);
    io_.wr(b + kIntfHsyncCtl, (hsyncPeriod << 16) | hsw);
    io_.wr(b + kIntfVsyncPeriod, vsyncPeriod * hsyncPeriod);
    io_.wr(b + kIntfVsyncWidth, ev.vSyncWidth * hsyncPeriod);
    io_.wr(b + kIntfDispVStart, dispVStart);
    io_.wr(b + kIntfDispVEnd, dispVEnd);
    io_.wr(b + kIntfActVStart, actVStart);
    io_.wr(b + kIntfActVEnd, actVEnd);
    io_.wr(b + kIntfDispHctl, hctl);
    io_.wr(b + kIntfActHctl, hctl);
    io_.wr(b + kIntfBorder, 0u);
    io_.wr(b + kIntfUnderflowColor, 0xffu);
    io_.wr(b + kIntfHsyncSkew, 0u);
    io_.wr(b + kIntfPolarity, pol);
    io_.wr(b + kIntfPanelFormat, kIntfPanelFmtRgb8);
    io_.wr(b + kIntfConfig, intfCfg);
    io_.wr(b + kIntfConfig2, (widebus ? kIntfCfg2Widebus : 0u) | kIntfCfg2DataHctl);
    io_.wr(b + kIntfDataHctl, hctl);
    io_.wr(b + kIntfActDataHctl, 0u);
    // INTF_MUX[3:0]: PINGPONG4 (index 4, covers single LM4 and dual LM4+LM5 via MERGE_3D_2).
    (void)dual;
    uint32_t mux = io_.rd(b + kIntfMux);
    if (mux == 0xffffffffu) mux = 0u;
    io_.wr(b + kIntfMux, (mux & ~0xfu) | kExtLmL);
    io_.wr(b + kIntfCountEn, 3u); // enable frame & line counters
  }

  Io &io_;
  ExtPipeState st_{};
};

} // namespace extpipe
} // namespace pianodpu
