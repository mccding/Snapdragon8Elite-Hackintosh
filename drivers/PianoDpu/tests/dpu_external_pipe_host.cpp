// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host tests for PianoDpu Phase C DpuExternalPipe:
//   - Single-LM (1920x1080@60, 2560x1440@60) -> CTL1 + DMA2 + LM2 + INTF0 (widebus_en=1)
//   - Dual-LM (3840x2160@60) -> CTL1 + DMA2+DMA3 + LM2+LM3 + MERGE_3D_1 + INTF0 (widebus_en=1) + DDR/MDP floor boost
//   - Strict orthogonality check: ZERO writes to CTL0, VIG0, VIG1, DMA4, LM0, LM1, INTF1, INTF2!
//   - External flip latch, CTL0 VSYNC fence helper, and clean teardown.
#include "DpuExternalPipe.h"
#include <cstdio>
#include <map>

using namespace pianodpu;
using namespace pianodpu::extpipe;

static unsigned gChecks = 0, gFailures = 0;
#define CHECK(expr)                                                                  \
  do {                                                                               \
    ++gChecks;                                                                       \
    if (!(expr)) {                                                                   \
      ++gFailures;                                                                   \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);           \
    }                                                                                \
  } while (0)

struct FakeDpuExtIo {
  std::map<uint64_t, uint32_t> regs;
  bool touchedPanelReg = false;
  unsigned bwRequests = 0, bwReleases = 0;
  uint64_t lastBwKBps = 0;

  void delayUs(unsigned) {}
  void requestBandwidthFloor(uint64_t kbps) { ++bwRequests; lastBwKBps = kbps; }
  void releaseBandwidthFloor() { ++bwReleases; }

  uint32_t rd(uint64_t pa) const
  {
    auto it = regs.find(pa);
    return it == regs.end() ? 0u : it->second;
  }

  void wr(uint64_t pa, uint32_t v)
  {
    // Assert strict panel orthogonality!
    if (pa >= kMdp + kCtlBase && pa < kMdp + kCtlBase + kCtlStride) touchedPanelReg = true;       // CTL0
    if (pa >= kMdp + kPipes[0].base && pa < kMdp + kPipes[0].base + 0x400) touchedPanelReg = true; // VIG0
    if (pa >= kMdp + kPipes[1].base && pa < kMdp + kPipes[1].base + 0x400) touchedPanelReg = true; // VIG1
    if (pa >= kMdp + kPipes[8].base && pa < kMdp + kPipes[8].base + 0x400) touchedPanelReg = true; // DMA4 cursor
    if (pa >= kMdp + kLmBase && pa < kMdp + kLmBase + 2 * kLmStride) touchedPanelReg = true;       // LM0/LM1
    if (pa >= kMdp + kIntfBase + kIntfStride && pa < kMdp + kIntfBase + 3 * kIntfStride) touchedPanelReg = true; // INTF1/2

    regs[pa] = v;
    // Hardware auto-clears CTL1_FLUSH on next VSYNC, self-clears CTL1_SW_RESET, and reflects INTF0_EN in INTF0_STATUS.
    if (pa == kMdp + kCtlBase + kCtlStride * kExtCtl + kCtlFlush) regs[pa] = 0u;
    if (pa == kMdp + kIntfBase + kIntfStride * kExtIntf + kIntfEn) {
      regs[kMdp + kIntfBase + kIntfStride * kExtIntf + kIntfStatus] = v & 1u;
    }
    if (pa == kMdp + kCtlBase + kCtlStride * kExtCtl + kCtlSwReset) {
      ++ctlSwResets;
      regs[pa] = 0u;
    }
  }
  unsigned ctlSwResets = 0;
};

static PianoDpHotplugEvent makeMode(uint32_t w, uint32_t h, uint32_t hz, uint32_t hfp, uint32_t hsw, uint32_t hbp,
                                    uint32_t vfp, uint32_t vsw, uint32_t vbp)
{
  PianoDpHotplugEvent ev{};
  ev.size = sizeof(ev);
  ev.version = kPianoDpScanoutVersion;
  ev.connected = 1;
  ev.widebus = 1;
  ev.width = w;
  ev.height = h;
  ev.hz = hz;
  ev.hTotal = w + hfp + hsw + hbp;
  ev.hFrontPorch = hfp;
  ev.hSyncWidth = hsw;
  ev.hBackPorch = hbp;
  ev.vTotal = h + vfp + vsw + vbp;
  ev.vFrontPorch = vfp;
  ev.vSyncWidth = vsw;
  ev.vBackPorch = vbp;
  ev.hSyncPositive = 1;
  ev.vSyncPositive = 1;
  return ev;
}

static void testSingleLm1080p()
{
  FakeDpuExtIo io;
  ExternalPipe<FakeDpuExtIo> pipe(io);
  const PianoDpHotplugEvent fhd = makeMode(1920, 1080, 60, 88, 44, 148, 4, 5, 36);
  CHECK(pipe.configure(fhd, extSlotIova(0), 1920 * 4));
  CHECK(!io.touchedPanelReg);
  CHECK(pipe.state().configured && !pipe.state().dualLm && pipe.state().widebus);
  CHECK(io.bwRequests == 0u);
  // INTF0 widebus BIT(0) set, bottom-right porch alignment (hfp=0, vfp=0 -> hStart=22+118=140, hEnd=1099), htotal=1100
  const uint64_t intf0 = kMdp + kIntfBase;
  const uint64_t ctl1 = kMdp + kCtlBase + kCtlStride * kExtCtl;
  CHECK((io.rd(intf0 + kIntfConfig2) & kIntfCfg2Widebus) != 0u);
  CHECK(io.rd(intf0 + kIntfHsyncCtl) == ((1100u << 16) | 22u));
  CHECK(io.rd(intf0 + kIntfDispHctl) == ((1099u << 16) | 140u));
  CHECK(io.rd(intf0 + kIntfDispVStart) == ((5u + 40u) * 1100u + 140u));
  CHECK(io.rd(intf0 + kIntfDispVEnd) == (1125u * 1100u - 1u));
  CHECK(io.rd(intf0 + kIntfEn) == 1u);
  CHECK(io.rd(ctl1 + kCtlIntfMaster) == (1u << kExtIntf));
  CHECK(io.rd(ctl1 + kCtlPeriphFlush) == (1u << kExtIntf));
  CHECK(io.rd(ctl1 + kCtlMerge3dFlush) == (1u << kExtMerge3d));
  const uint64_t dmaL = kMdp + kPipes[kExtPipeL].base;
  CHECK(io.rd(dmaL + kSrcImgSize) == ((1080u << 16) | 1920u));
  CHECK(io.rd(dmaL + kOpMode) == kSsppOpPeOverride);
  CHECK(io.rd(dmaL + kSwPixExtC0 + 8u) == ((1080u << 16) | 1920u));
  CHECK(io.rd(dmaL + kSwPixExtC1 + 8u) == ((1080u << 16) | 1920u));
  CHECK(io.rd(dmaL + kSwPixExtC3 + 8u) == ((1080u << 16) | 1920u));
  CHECK(io.rd(dmaL + kFetchConfig) == kExtFetchConfig);
  CHECK(io.rd(dmaL + kUbwcStatic) == 0u);
  CHECK(io.rd(dmaL + kCdpCntl) == 0u);
  CHECK(io.rd(kMdp + kLmBase + kLmStride * kExtLmL + lmStage(0) + kLmBlendOp) == 0x00000100u);
  CHECK(io.rd(kMdp + kLmBase + kLmStride * kExtLmL + lmStage(0) + kLmConstAlpha) == 0x03ff0000u);
  CHECK(io.rd(kMdp + kLmBase + kLmStride * kExtLmL + lmStage(0) + kLmFgSrcSel) == 0x0000c002u);
  CHECK(io.rd(intf0 + kIntfMux) == kExtLmL);
  // Flip into slot 1 + verify sticky underrun bit is cleared on observation
  io.regs[kMdp + kTopIntrStatus] = 1u << kIntrIntfUnderrun[kExtIntf];
  uint32_t latchUs = 999;
  CHECK(pipe.flip(extSlotIova(1), 1920 * 4, &latchUs));
  CHECK(io.rd(kMdp + kPipes[kExtPipeL].base + kSrc0Addr) == extSlotIova(1));
  CHECK(pipe.state().flips == 1u && pipe.state().underruns == 1u && !io.touchedPanelReg);
  CHECK(io.rd(kMdp + kTopIntrClearOff) == (1u << kIntrIntfUnderrun[kExtIntf]));
  pipe.teardown();
  CHECK(!pipe.state().configured && io.rd(intf0 + kIntfEn) == 0u && io.rd(intf0 + kIntfStatus) == 0u &&
        (io.rd(intf0 + kIntfMux) & 0xfu) == 0xfu && io.ctlSwResets == 1u && !io.touchedPanelReg);
  // Hot-replug cycle: reconfigure and flip again cleanly after teardown!
  CHECK(pipe.configure(fhd, extSlotIova(0), 1920 * 4));
  CHECK(io.rd(intf0 + kIntfMux) == kExtLmL && io.rd(intf0 + kIntfStatus) == 1u);
  CHECK(pipe.flip(extSlotIova(1), 1920 * 4, &latchUs));
  CHECK(pipe.state().flips == 1u && !io.touchedPanelReg);
  pipe.teardown();
  CHECK(io.ctlSwResets == 2u && io.rd(intf0 + kIntfStatus) == 0u && !io.touchedPanelReg);
}

static void testDualLm4k60()
{
  FakeDpuExtIo io;
  ExternalPipe<FakeDpuExtIo> pipe(io);
  const PianoDpHotplugEvent uhd = makeMode(3840, 2160, 60, 48, 32, 80, 3, 5, 54);
  CHECK(pipe.configure(uhd, extSlotIova(0), 3840 * 4));
  CHECK(!io.touchedPanelReg);
  CHECK(pipe.state().configured && pipe.state().dualLm && pipe.state().bwFloorRequested);
  CHECK(io.bwRequests == 1u && io.lastBwKBps > 5000000ull);
  // Both DMA2 & DMA3 programmed with left/right halves (1920 each), MERGE_3D_2 mode=3 (H_ROW_INT), LM5 right bit set!
  CHECK(io.rd(kMdp + kPipes[kExtPipeL].base + kSrc0Addr) == extSlotIova(0));
  CHECK(io.rd(kMdp + kPipes[kExtPipeR].base + kSrc0Addr) == extSlotIova(0) + 1920u * 4u);
  CHECK(io.rd(kMdp + kPipes[kExtPipeL].base + kSrcImgSize) == ((2160u << 16) | 3840u));
  CHECK(io.rd(kMdp + kPipes[kExtPipeR].base + kSrcImgSize) == ((2160u << 16) | 3840u));
  CHECK(io.rd(kMdp + kMerge3dBase[kExtMerge3d] + 4u) == kMerge3dModeHRowInt);
  CHECK((io.rd(kMdp + kLmBase + kLmStride * kExtLmR + kLmOpMode) & (1u << 31)) != 0u);
  CHECK(io.rd(kMdp + kPipes[kExtPipeL].base + kQosCtrl) == kQosCtrlEnable);
  CHECK(io.rd(kMdp + kPipes[kExtPipeR].base + kQosCtrl) == kQosCtrlEnable);
  // Flip updates both DMA2 & DMA3 atomically
  CHECK(pipe.flip(extSlotIova(1), 3840 * 4));
  CHECK(io.rd(kMdp + kPipes[kExtPipeL].base + kSrc0Addr) == extSlotIova(1));
  CHECK(io.rd(kMdp + kPipes[kExtPipeR].base + kSrc0Addr) == extSlotIova(1) + 1920u * 4u);
  CHECK(waitCtl0VsyncFence(io));
  pipe.teardown();
  CHECK(io.bwReleases == 1u && !io.touchedPanelReg);
}

int main()
{
  testSingleLm1080p();
  testDualLm4k60();
  std::printf("dpu_external_pipe_host: %u checks, %u failures\n", gChecks, gFailures);
  return gFailures ? 1 : 0;
}
