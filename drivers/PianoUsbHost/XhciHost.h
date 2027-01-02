// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoUsbHost level 5 (docs/drivers/usb-host.md section 8, H5): the DWC3 switched to host mode and our own minimal xHCI probe on
// it: halt, HCRST, a command ring and one event ring, a No-Op command that must complete with the right TRB pointer, the root
// ports' power and connection state, an optional USB 2 port reset; and the way back to device mode. Portable (host tests in
// tests/xhcihost_host.cpp against a register model of the core, the glue and the xHCI): every access goes through the Hal.
// The specification is behaviour only: Linux drivers/usb/dwc3/{core.c,drd.c,host.c,dwc3-qcom.c} and drivers/usb/host/xhci*.c
// (GPL-2.0, read, nothing copied) and the xHCI 1.2 specification's programming model; names and code are ours.
//
// The Hal (the kext's KernelHal, the tests' model):
//   uint32_t rd(uint64_t pa); void wr(uint64_t pa, uint32_t v)   32-bit MMIO; the kernel's wr is followed by a dsb
//   void delayUs(uint32_t us); void sleepMs(uint32_t ms)
//   bool glueClocked()     the USB30 GDSC and its four branch clocks (master, sleep, cfg_noc AXI, aggre AXI) re-read, all on: the
//                          gate of every QSCRATCH store (Ubuntu's K:7dffd78b342d: a VBUS-override store with the glue clocks off
//                          reset the SoC) and of the whole switch
//   uint32_t memRd(uint32_t off); void memWr(uint32_t off, uint32_t v)   the DMA region through its non-cacheable CPU mapping
//   void memBarrier()      TRB stores visible to the controller before a doorbell (dsb st); a cycle bit read before the rest (dmb)
//   uint64_t dmaBus()      the region's bus address (physical: stream 0x40 bypasses the SMMU, or translates through an identity map)
//
// Rules this file keeps (and the tests check): nothing is stored unless glueClocked() read true first; a QSCRATCH store only right
// after glueClocked() read true again; no xHCI register is stored before GCTL.PRTCAPDIR reads host; HCRST only while halted; every
// 64-bit register (DCBAAP, CRCR, ERSTBA, ERDP) high half first (Linux's write-64-hi-lo-quirk for every DWC3 host); a PORTSC store
// never carries PED (write-1-to-clear: it would disable the port) and clears only the change bits it means to; the rings stay inside
// the region, 64-byte aligned, the scratchpad pages page aligned, nothing crosses a 64 KiB boundary; no interrupt is enabled (USBCMD
// INTE and IMAN.IE stay 0, GEVNTSIZ masked: H5 polls, SPI 133 stays quiet).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "UsbHostSurvey.h"

namespace pianousbhost {

// ------------------------------------------------------------------------------------------------------------- helpers
// Poll pa until (value & mask) == want, every stepUs, for at most timeoutUs; *waited gets the time spent. True when it matched.
template <class Hal> bool waitBits(Hal &h, uint64_t pa, uint32_t mask, uint32_t want, uint32_t timeoutUs, uint32_t stepUs, uint32_t *waited)
{
  uint32_t t = 0;
  for (;;) {
    if ((h.rd(pa) & mask) == want) {
      if (waited) *waited = t;
      return true;
    }
    if (t >= timeoutUs) break;
    if (stepUs >= 1000) h.sleepMs(stepUs / 1000);
    else h.delayUs(stepUs);
    t += stepUs;
  }
  if (waited) *waited = t;
  return false;
}
// A 64-bit register as two 32-bit stores, the high half first (Linux's write-64-hi-lo-quirk, which every DWC3 host gets; SUN saw
// the same order in Xiaomi's stock kernel).
template <class Hal> void wr64(Hal &h, uint64_t pa, uint64_t v)
{
  h.wr(pa + 4, uint32_t(v >> 32));
  h.wr(pa, uint32_t(v));
}
template <class Hal> uint64_t rd64(Hal &h, uint64_t pa)
{
  const uint32_t low = h.rd(pa);
  const uint32_t high = h.rd(pa + 4);
  return uint64_t(low) | uint64_t(high) << 32;
}
inline bool utmiAsPipeBits(uint32_t general)
{
  return (general & pianohw::kQsPipeUtmiClkSel) && (general & pianohw::kQsPipe3PhystatusSw);
}

// ---------------------------------------------------------------------------------------------- DWC3: device -> host -> device
struct HostPolicy {
  unsigned coreSoftReset = 2;   // GCTL.CORESOFTRESET on the role change: 0 never, 1 always, 2 as Linux (DWC_usb3, DWC_usb31 < 1.90a)
  bool utmiAsPipe = true;       // QSCRATCH: the UTMI clock as the PIPE clock (high speed only; the QMP PHY stays off: H7)
  bool autoRetry = true;        // GUCTL.HSTINAUTORETRY (SUN's host session, after mainline dwc3's host/OTG init)
};
inline bool needsGctlSoftReset(uint32_t gsnpsid, uint32_t gversion)
{
  const uint32_t ip = gsnpsid >> 16;
  return ip == kIpDwc3 || (ip == kIpDwc31 && gversion < kDwc31Version190a);
}
// GCTL.DSBLCLKGTNG while the core is a host: Linux's rule for DWC_usb31 2.00a (STAR 4846132, UsbHostHw.h).
inline bool needsClockGatingOff(uint32_t gsnpsid, uint32_t gversion)
{
  return gsnpsid >> 16 == kIpDwc31 && gversion == kDwc31Version200a;
}
inline bool knownIp(uint32_t gsnpsid)
{
  const uint32_t ip = gsnpsid >> 16;
  return ip == kIpDwc3 || ip == kIpDwc31 || ip == kIpDwc32;
}

struct CoreWords {
  uint32_t gctl = 0, gsts = 0, guctl = 0, guctl1 = 0, gusb2 = 0, gusb3 = 0, gevntsiz = 0, dctl = 0, dsts = 0, qsGeneral = 0, qsHs = 0, qsSs = 0;
};
template <class Hal> CoreWords readCoreWords(Hal &h)
{
  using namespace pianohw;
  CoreWords w;
  w.gctl = h.rd(kDwc3 + kGctl);
  w.gsts = h.rd(kDwc3 + kGsts);
  w.guctl = h.rd(kDwc3 + kGuctl);
  w.guctl1 = h.rd(kDwc3 + kGuctl1);
  w.gusb2 = h.rd(kDwc3 + kGusb2PhyCfg);
  w.gusb3 = h.rd(kDwc3 + kGusb3PipeCtl);
  w.gevntsiz = h.rd(kDwc3 + kGevntSiz);
  w.dctl = h.rd(kDwc3 + kDctl);
  w.dsts = h.rd(kDwc3 + kDsts);
  w.qsGeneral = h.rd(kQscratch + kQsGeneralCfg);
  w.qsHs = h.rd(kQscratch + kQsHsPhyCtrl);
  w.qsSs = h.rd(kQscratch + kQsSsPhyCtrl);
  return w;
}
constexpr uint32_t kOverrideHs = pianohw::kQsUtmiOtgVbusValid | pianohw::kQsSwSessvldSel, kOverrideSs = pianohw::kQsLane0PwrPresent;

struct SwitchResult {
  bool ok = false;
  const char *why = "";
  uint32_t gsnpsid = 0, gversion = 0;
  CoreWords found, now;
  bool wasRunning = false, devHalted = false, csftrst = false, gctlReset = false, hostMode = false, clockGatingOff = false;
  bool ssOverrideCleared = false, hsOverrideCleared = false, utmiSelected = false, utmiPartial = false;
  bool pipeSelected = false, pipeFallback = false;
  uint32_t haltUs = 0, csftrstUs = 0, curmodUs = 0;
  unsigned stores = 0, glueStores = 0;
};

// A QSCRATCH store behind its gate: the clocks re-read on right before it, or nothing is stored.
template <class Hal> bool glueStore(Hal &h, uint32_t off, uint32_t v, unsigned &stores, unsigned &glueStores)
{
  if (!h.glueClocked()) return false;
  h.wr(pianohw::kQscratch + off, v);
  ++stores;
  ++glueStores;
  return true;
}
// The UTMI clock as the PIPE clock (dwc3-qcom's sequence: the PIPE clock off, both selects, the PIPE clock on, 100 us each).
template <class Hal> bool selectUtmiAsPipe(Hal &h, unsigned &stores, unsigned &glueStores)
{
  using namespace pianohw;
  const uint64_t cfg = kQscratch + kQsGeneralCfg;
  if (!glueStore(h, kQsGeneralCfg, h.rd(cfg) | kQsPipeUtmiClkDis, stores, glueStores)) return false;
  h.delayUs(100);
  if (!glueStore(h, kQsGeneralCfg, h.rd(cfg) | kQsPipeUtmiClkSel | kQsPipe3PhystatusSw, stores, glueStores)) return false;
  h.delayUs(100);
  if (!glueStore(h, kQsGeneralCfg, h.rd(cfg) & ~kQsPipeUtmiClkDis, stores, glueStores)) return false;
  return true;
}
// Real QMP USB3 PIPE clock (dwc3-qcom's glitch-free reverse of selectUtmiAsPipe): PIPE clock off, clear UTMI-as-PIPE and SW
// PHYSTATUS, PIPE clock on, 100 us each. Used when piano-usbhost-utmi=0 and the QMP USB3 PCS reports PHY ready.
template <class Hal> bool selectQmpPipe(Hal &h, unsigned &stores, unsigned &glueStores)
{
  using namespace pianohw;
  const uint64_t cfg = kQscratch + kQsGeneralCfg;
  if (!glueStore(h, kQsGeneralCfg, h.rd(cfg) | kQsPipeUtmiClkDis, stores, glueStores)) return false;
  h.delayUs(100);
  if (!glueStore(h, kQsGeneralCfg, h.rd(cfg) & ~(kQsPipeUtmiClkSel | kQsPipe3PhystatusSw), stores, glueStores)) return false;
  h.delayUs(100);
  if (!glueStore(h, kQsGeneralCfg, h.rd(cfg) & ~kQsPipeUtmiClkDis, stores, glueStores)) return false;
  h.delayUs(100);
  return true;
}

// QMP USB3/DP combo PHY Type-C orientation switch with clean-room live UEFI calibration snapshot-and-restore.
// Because asserting DP_COM USB3 reset clears the QMP USB3 SerDes/TX/RX/PCS registers to 0, PianoUsbHost snapshots
// the live UEFI-calibrated SM8750 v8 register addresses once at boot (while PHY READY) and restores them whenever
// switching DP_COM_TYPEC_CTRL between normal (0x02) and reverse (0x03). Zero hardcoded tuning tables.
struct QmpUsb3Snapshot {
  static constexpr uint16_t kSerdesOffs[48] = {
      0x000, 0x004, 0x010, 0x014, 0x018, 0x01c, 0x020, 0x024, 0x028, 0x02c, 0x030, 0x034, 0x038, 0x03c, 0x048, 0x04c,
      0x050, 0x054, 0x058, 0x05c, 0x060, 0x064, 0x070, 0x074, 0x078, 0x080, 0x084, 0x088, 0x08c, 0x090, 0x094, 0x098,
      0x0a8, 0x0ac, 0x0bc, 0x0c0, 0x0cc, 0x0d0, 0x0e8, 0x110, 0x124, 0x140, 0x170, 0x174, 0x1a4, 0x1a8, 0x1ac, 0x1b4,
  };
  static constexpr uint16_t kTxOffs[10] = {
      0x034, 0x038, 0x03c, 0x040, 0x084, 0x08c, 0x090, 0x094, 0x0a4, 0x0e4,
  };
  static constexpr uint16_t kRxOffs[40] = {
      0x008, 0x014, 0x030, 0x034, 0x03c, 0x040, 0x044, 0x04c, 0x050, 0x054, 0x058, 0x060, 0x0d4, 0x0d8, 0x0dc, 0x0ec,
      0x0f0, 0x0f4, 0x0f8, 0x0fc, 0x110, 0x118, 0x11c, 0x124, 0x15c, 0x160, 0x164, 0x168, 0x16c, 0x170, 0x174, 0x178,
      0x17c, 0x180, 0x1a0, 0x1a4, 0x1a8, 0x1b0, 0x1e4, 0x1f8,
  };
  static constexpr uint16_t kPcsOffs[14] = {
      0x0c4, 0x0c8, 0x0cc, 0x0d8, 0x0dc, 0x188, 0x190, 0x194, 0x1b0, 0x1c0, 0x1c4, 0x1d0, 0x1dc, 0x1ec,
  };
  static constexpr uint16_t kPcsUsbOffs[4] = {
      0x018, 0x03c, 0x040, 0x044,
  };

  bool valid = false;
  unsigned nonZero = 0;
  uint8_t serdes[48] = {};
  uint8_t txa[10] = {}, txb[10] = {};
  uint8_t rxa[40] = {}, rxb[40] = {};
  uint8_t pcs[14] = {};
  uint8_t pcsUsb[4] = {};

  template <class Load> void capture(Load load)
  {
    nonZero = 0;
    auto cap = [&](uint32_t base, const uint16_t *offs, uint8_t *dst, unsigned n) {
      for (unsigned i = 0; i < n; ++i) {
        const uint8_t v = uint8_t(load(kQmp + base + offs[i]) & 0xffu);
        dst[i] = v;
        if (v) ++nonZero;
      }
    };
    cap(kQmpUsb3Serdes, kSerdesOffs, serdes, 48);
    cap(kQmpTxA, kTxOffs, txa, 10);
    cap(kQmpTxB, kTxOffs, txb, 10);
    cap(kQmpRxA, kRxOffs, rxa, 40);
    cap(kQmpRxB, kRxOffs, rxb, 40);
    cap(kPcs, kPcsOffs, pcs, 14);
    cap(kQmpPcsUsb, kPcsUsbOffs, pcsUsb, 4);
    valid = nonZero > 0;
  }

  template <class Hal> void restore(Hal &h, unsigned &stores) const
  {
    auto put = [&](uint32_t base, const uint16_t *offs, const uint8_t *src, unsigned n) {
      for (unsigned i = 0; i < n; ++i) {
        h.wr(kQmp + base + offs[i], src[i]);
        ++stores;
      }
    };
    put(kQmpUsb3Serdes, kSerdesOffs, serdes, 48);
    put(kQmpTxA, kTxOffs, txa, 10);
    put(kQmpTxB, kTxOffs, txb, 10);
    put(kQmpRxA, kRxOffs, rxa, 40);
    put(kQmpRxB, kRxOffs, rxb, 40);
    put(kPcs, kPcsOffs, pcs, 14);
    put(kQmpPcsUsb, kPcsUsbOffs, pcsUsb, 4);
  }
};

struct QmpOrientResult {
  bool ok = false;
  bool switched = false;
  bool skippedDp = false;
  bool usedBcr = false;
  bool restoredSnap = false;
  uint32_t beforeTypec = 0, afterTypec = 0;
  uint32_t beforeMode = 0, afterMode = 0;
  uint32_t pcsStatus1 = 0;
  uint32_t serdesBefore = 0, serdesAfter = 0;
  uint32_t waitUs = 0;
  unsigned stores = 0;
  const char *why = "";
};

template <class Hal>
QmpOrientResult qmpSwitchOrientation(Hal &h, bool reverse, const QmpUsb3Snapshot *snap = nullptr, bool allowBcrRetry = true)
{
  using namespace pianohw;
  QmpOrientResult r;
  auto qrd = [&](uint32_t off) { return h.rd(kQmp + off); };
  auto qwr = [&](uint32_t off, uint32_t v) {
    h.wr(kQmp + off, v);
    ++r.stores;
  };
  constexpr uint32_t kTypecMask = kTypecPortSelectMux | kTypecPortSelectVal;
  constexpr uint32_t kOvrdAll = 0x0fu;    // DP reset+mux (1:0) | USB3 reset+mux (3:2)
  constexpr uint32_t kOvrdUsb3 = 0x0cu;   // USB3 reset+mux (3:2)

  r.beforeMode = qrd(kDpComPhyMode) & 0xffu;
  r.beforeTypec = qrd(kDpComTypec) & 0xffu;
  r.pcsStatus1 = qrd(kPcs + kPcsStatus1) & 0xffu;
  r.serdesBefore = qrd(kQmpUsb3Serdes) & 0xffu;
  if (r.beforeMode & kPhyModeDp) {
    r.skippedDp = true;
    r.afterMode = r.beforeMode;
    r.afterTypec = r.beforeTypec;
    r.serdesAfter = r.serdesBefore;
    r.why = "DP mode active";
    return r;
  }
  const uint32_t wantTypec = kTypecPortSelectMux | (reverse ? kTypecPortSelectVal : 0u);
  if ((r.beforeTypec & kTypecMask) == wantTypec && (r.beforeMode & kPhyModeUsb3) && !(r.pcsStatus1 & kPcsPhyStatus)) {
    r.ok = true;
    r.afterMode = r.beforeMode;
    r.afterTypec = r.beforeTypec;
    r.serdesAfter = r.serdesBefore;
    r.why = "already matching";
    return r;
  }

  // Park DWC3 on UTMI-as-PIPE while QMP PCS is stopped/re-oriented so the core never stalls on a stopped PIPE clock.
  if (!utmiAsPipeBits(h.rd(kQscratch + kQsGeneralCfg))) {
    unsigned gStores = 0;
    if (!selectUtmiAsPipe(h, r.stores, gStores)) {
      r.why = "glue not clocked for UTMI park";
      return r;
    }
  }

  auto attempt = [&](bool pulseBcr, uint32_t timeoutUs) -> bool {
    // 1. Power off QMP USB3 PCS cleanly (SW_RESET assert, stop SERDES/PCS, clear PCS SW_PWRDN).
    qwr(kPcs + kPcsSwReset, (qrd(kPcs + kPcsSwReset) & 0xffu) | 1u);
    qwr(kPcs + kPcsStart, (qrd(kPcs + kPcsStart) & 0xffu) & ~3u);
    qwr(kPcs + kPcsPowerDown, (qrd(kPcs + kPcsPowerDown) & 0xffu) & ~1u);
    h.delayUs(20);

    // Optional GCC BCR reset pulse (mirrors Linux qmp_combo_com_exit + qmp_combo_com_init).
    if (pulseBcr) {
      h.wr(kGcc + kGccUsb3PhyPrimBcr, 1u);
      h.wr(kGcc + kGccUsb3DpPhyPrimBcr, 1u);
      r.stores += 2;
      h.delayUs(20);
      h.wr(kGcc + kGccUsb3PhyPrimBcr, 0u);
      h.wr(kGcc + kGccUsb3DpPhyPrimBcr, 0u);
      r.stores += 2;
      h.delayUs(20);
      r.usedBcr = true;
    }

    // 2. Re-program DP_COM Type-C orientation in USB3-only mode and release USB3 PCS reset override.
    qwr(kDpComPowerDown, (qrd(kDpComPowerDown) & 0xffu) | 1u);
    qwr(kDpComSwReset, (qrd(kDpComSwReset) & 0xffu) | 1u);
    qwr(kDpComResetOvrd, (qrd(kDpComResetOvrd) & 0xffu) | kOvrdAll);
    qwr(kDpComTypec, wantTypec);
    qwr(kDpComPhyMode, kPhyModeUsb3);
    qwr(kDpComResetOvrd, (qrd(kDpComResetOvrd) & 0xffu) & ~kOvrdUsb3);
    qwr(kDpComSwi, (qrd(kDpComSwi) & 0xffu) & ~3u);
    qwr(kDpComSwReset, (qrd(kDpComSwReset) & 0xffu) & ~1u);
    h.delayUs(20);

    // 3. Power QMP USB3 PCS on, restore UEFI-calibrated SerDes/TX/RX/PCS registers, and start PHY.
    qwr(kPcs + kPcsPowerDown, (qrd(kPcs + kPcsPowerDown) & 0xffu) | 1u);
    h.delayUs(20);
    if (snap && snap->valid) {
      snap->restore(h, r.stores);
      r.restoredSnap = true;
    }
    qwr(kPcs + kPcsSwReset, (qrd(kPcs + kPcsSwReset) & 0xffu) & ~1u);
    qwr(kPcs + kPcsStart, (qrd(kPcs + kPcsStart) & 0xffu) | 3u);
    for (uint32_t us = 0; us <= timeoutUs; us += 50) {
      r.pcsStatus1 = qrd(kPcs + kPcsStatus1) & 0xffu;
      r.waitUs = us;
      if (!(r.pcsStatus1 & kPcsPhyStatus)) return true;
      h.delayUs(50);
    }
    return false;
  };

  bool locked = attempt(false, 5000);
  if (!locked && allowBcrRetry && snap && snap->valid) {
    locked = attempt(true, 10000);
  }
  r.afterMode = qrd(kDpComPhyMode) & 0xffu;
  r.afterTypec = qrd(kDpComTypec) & 0xffu;
  r.serdesAfter = qrd(kQmpUsb3Serdes) & 0xffu;
  r.switched = true;
  r.ok = locked && ((r.afterTypec & kTypecMask) == wantTypec) && ((r.afterMode & kPhyModeUsb3) != 0);
  r.why = r.ok ? "ok" : (r.pcsStatus1 & kPcsPhyStatus) ? "pcs status1 timeout" : "dp_com readback mismatch";
  return r;
}

struct QmpPowerDownResult {
  bool ok = false;
  bool skippedDp = false;
  bool unclocked = false;
  uint32_t beforeMode = 0, beforePcs = 0;
  unsigned stores = 0;
  const char *why = "";
};

// Power down QMP USB3 PCS and drop DP_COM keep-alive for system sleep so XO/CX (aosd) is not held.
// Skips cleanly when DP Alt-Mode is active or the USB30 glue clocks are already off.
template <class Hal>
QmpPowerDownResult qmpPowerDown(Hal &h)
{
  using namespace pianohw;
  QmpPowerDownResult r;
  if (!h.glueClocked()) {
    r.unclocked = true;
    r.why = "glue not clocked";
    return r;
  }
  auto qrd = [&](uint32_t off) { return h.rd(kQmp + off); };
  auto qwr = [&](uint32_t off, uint32_t v) {
    h.wr(kQmp + off, v);
    ++r.stores;
  };
  r.beforeMode = qrd(kDpComPhyMode) & 0xffu;
  r.beforePcs = qrd(kPcs + kPcsPowerDown) & 0xffu;
  if (r.beforeMode & kPhyModeDp) {
    r.skippedDp = true;
    r.ok = true;
    r.why = "DP mode active";
    return r;
  }
  if (!utmiAsPipeBits(h.rd(kQscratch + kQsGeneralCfg))) {
    unsigned gStores = 0;
    if (!selectUtmiAsPipe(h, r.stores, gStores)) {
      r.unclocked = true;
      r.why = "glue not clocked for UTMI park";
      return r;
    }
  }
  qwr(kPcs + kPcsSwReset, (qrd(kPcs + kPcsSwReset) & 0xffu) | 1u);
  qwr(kPcs + kPcsStart, (qrd(kPcs + kPcsStart) & 0xffu) & ~3u);
  qwr(kPcs + kPcsPowerDown, (qrd(kPcs + kPcsPowerDown) & 0xffu) & ~1u);
  qwr(kDpComPowerDown, (qrd(kDpComPowerDown) & 0xffu) & ~1u);
  h.delayUs(20);
  r.ok = true;
  r.why = "ok";
  return r;
}

struct QmpPinDJoinResult {
  bool ok = false;
  bool fallbackUtmi = false;
  bool dp2Preserved = false;
  bool orientationConflict = false;
  uint32_t beforeMode = 0, afterMode = 0;
  uint32_t pcsStatus1 = 0;
  uint32_t waitUs = 0;
  unsigned stores = 0;
  const char *why = "";
};

// Phase D Pin D: attach USB3 SuperSpeed alongside an already-live 2-lane DP link (DP_COM_PHY_MODE = 0x2 or 0x3).
// Strictly NEVER pulses DP_COM_SW_RESET, NEVER pulses GCC_USB3_DP_PHY_PRIM_BCR, NEVER modifies DP_COM_TYPEC_CTRL,
// and NEVER writes DP_PHY (+0x3c00). On PCS timeout, parks USB3 PCS and restores mode 0x2 so DP2 stays live.
template <class Hal>
QmpPinDJoinResult qmpJoinPinD(Hal &h, bool reverse, const QmpUsb3Snapshot *snap = nullptr, uint32_t timeoutUs = 5000)
{
  using namespace pianohw;
  QmpPinDJoinResult r;
  auto qrd = [&](uint32_t off) { return h.rd(kQmp + off); };
  auto qwr = [&](uint32_t off, uint32_t v) {
    h.wr(kQmp + off, v);
    ++r.stores;
  };
  constexpr uint32_t kTypecMask = kTypecPortSelectMux | kTypecPortSelectVal;
  constexpr uint32_t kOvrdUsb3 = 0x0cu; // USB3 reset + mux (bits 3:2); NEVER touch DP bits 1:0!

  r.beforeMode = qrd(kDpComPhyMode) & 0x7u;
  const uint32_t typec = qrd(kDpComTypec) & kTypecMask;
  const uint32_t wantTypec = kTypecPortSelectMux | (reverse ? kTypecPortSelectVal : 0u);
  if (!(r.beforeMode & kPhyModeDp)) {
    r.why = "DP not active";
    return r;
  }
  if (typec != wantTypec) {
    r.orientationConflict = true;
    r.dp2Preserved = true;
    r.afterMode = r.beforeMode;
    r.why = "orientation mismatch with live DP2";
    return r;
  }

  // Park DWC3 on UTMI-as-PIPE while starting USB3 PCS.
  if (!utmiAsPipeBits(h.rd(kQscratch + kQsGeneralCfg))) {
    unsigned gStores = 0;
    if (!selectUtmiAsPipe(h, r.stores, gStores)) {
      r.dp2Preserved = true;
      r.why = "glue not clocked for UTMI park";
      return r;
    }
  }

  // Promote DP_COM mode to 0x3 (DP2+USB3) and release ONLY USB3 reset override (zero SW_RESET / BCR writes!).
  qwr(kDpComPhyMode, kPhyModeUsb3 | kPhyModeDp);
  qwr(kDpComResetOvrd, (qrd(kDpComResetOvrd) & 0xffu) & ~kOvrdUsb3);
  h.delayUs(20);

  // Power up USB3 PCS, restore UEFI-calibrated SerDes/TX/RX/PCS tables, start USB3 PCS.
  qwr(kPcs + kPcsSwReset, (qrd(kPcs + kPcsSwReset) & 0xffu) | 1u);
  qwr(kPcs + kPcsPowerDown, (qrd(kPcs + kPcsPowerDown) & 0xffu) | 1u);
  h.delayUs(20);
  if (snap && snap->valid) snap->restore(h, r.stores);
  qwr(kPcs + kPcsSwReset, (qrd(kPcs + kPcsSwReset) & 0xffu) & ~1u);
  qwr(kPcs + kPcsStart, (qrd(kPcs + kPcsStart) & 0xffu) | 3u);

  bool locked = false;
  for (uint32_t us = 0; us <= timeoutUs; us += 50) {
    r.pcsStatus1 = qrd(kPcs + kPcsStatus1) & 0xffu;
    r.waitUs = us;
    if (!(r.pcsStatus1 & kPcsPhyStatus)) {
      locked = true;
      break;
    }
    h.delayUs(50);
  }

  if (!locked) {
    // SS training timed out: park ONLY USB3 PCS & revert mode to 0x2 while keeping DP2 completely alive!
    qwr(kPcs + kPcsSwReset, (qrd(kPcs + kPcsSwReset) & 0xffu) | 1u);
    qwr(kPcs + kPcsStart, (qrd(kPcs + kPcsStart) & 0xffu) & ~3u);
    qwr(kPcs + kPcsPowerDown, (qrd(kPcs + kPcsPowerDown) & 0xffu) & ~1u);
    qwr(kDpComResetOvrd, (qrd(kDpComResetOvrd) & 0xffu) | kOvrdUsb3);
    qwr(kDpComPhyMode, kPhyModeDp);
    r.fallbackUtmi = true;
    r.dp2Preserved = true;
    r.afterMode = qrd(kDpComPhyMode) & 0x7u;
    r.why = "usb3 pcs timeout: fallback UTMI preserving DP2";
    return r;
  }

  r.ok = true;
  r.dp2Preserved = true;
  r.afterMode = qrd(kDpComPhyMode) & 0x7u;
  r.why = "ok (Pin D DP2+USB3)";
  return r;
}

// Phase D Pin D partial teardown: park ONLY USB3 PCS while keeping DP_COM powered & DP2 active.
template <class Hal>
bool qmpParkUsb3KeepDp(Hal &h)
{
  using namespace pianohw;
  if (!h.glueClocked()) return false;
  unsigned stores = 0, gStores = 0;
  if (!utmiAsPipeBits(h.rd(kQscratch + kQsGeneralCfg))) {
    if (!selectUtmiAsPipe(h, stores, gStores)) return false;
  }
  constexpr uint32_t kOvrdUsb3 = 0x0cu;
  auto qrd = [&](uint32_t off) { return h.rd(kQmp + off); };
  auto qwr = [&](uint32_t off, uint32_t v) { h.wr(kQmp + off, v); };
  qwr(kPcs + kPcsSwReset, (qrd(kPcs + kPcsSwReset) & 0xffu) | 1u);
  qwr(kPcs + kPcsStart, (qrd(kPcs + kPcsStart) & 0xffu) & ~3u);
  qwr(kPcs + kPcsPowerDown, (qrd(kPcs + kPcsPowerDown) & 0xffu) & ~1u);
  qwr(kDpComResetOvrd, (qrd(kDpComResetOvrd) & 0xffu) | kOvrdUsb3);
  if ((qrd(kDpComPhyMode) & 0x7u) == (kPhyModeUsb3 | kPhyModeDp)) qwr(kDpComPhyMode, kPhyModeDp);
  h.delayUs(20);
  return true;
}

// Device (the firmware's, or PianoDwc3's before a timed hand-off) -> host. Order: the device controller stopped and its event
// interrupt masked; the glue (VBUS/session override off: the host role; the UTMI clock as PIPE clock, before the soft reset so the
// PIPE domain has a clock); the device-side soft reset (DCTL.CSFTRST, as Linux's core init from a non-host role); GCTL.CORESOFTRESET
// by the policy; the PHY suspend bits off; PRTCAPDIR = host and HSTINAUTORETRY; GSTS.CURMOD read back as host.
template <class Hal> SwitchResult hostSwitch(Hal &h, const HostPolicy &policy)
{
  using namespace pianohw;
  SwitchResult r;
  auto rd = [&](uint32_t off) { return h.rd(kDwc3 + off); };
  auto wr = [&](uint32_t off, uint32_t v) {
    h.wr(kDwc3 + off, v);
    ++r.stores;
  };
  if (!h.glueClocked()) {
    r.why = "the core is not powered/clocked: nothing written";
    return r;
  }
  r.gsnpsid = rd(kGsnpsid);
  r.gversion = rd(kGversion);
  if (!knownIp(r.gsnpsid)) {
    r.why = "GSNPSID is not a DWC_usb3x core's: nothing written";
    return r;
  }
  r.found = readCoreWords(h);
  const uint32_t mode = prtcap(r.found.gctl);
  if (mode != kPrtcapHost) {
    wr(kGevntSiz, r.found.gevntsiz | kGevntSizIntMask);
    const uint32_t dctl = r.found.dctl & ~kDctlUlstChngReqMask;
    r.wasRunning = (dctl & kDctlRunStop) != 0;
    if (r.wasRunning) {
      wr(kDctl, dctl & ~kDctlRunStop);
      r.devHalted = waitBits(h, kDwc3 + kDsts, kDstsDevCtrlHlt, kDstsDevCtrlHlt, 100000, 100, &r.haltUs);   // Linux goes on regardless
    } else {
      r.devHalted = (rd(kDsts) & kDstsDevCtrlHlt) != 0;
    }
  }
  if (mode != kPrtcapHost && !r.devHalted) {
    r.why = "device halt unconfirmed: host switch refused";
    r.now = readCoreWords(h);
    return r;
  }
  auto clearOverride = [&](uint32_t reg, uint32_t mask, uint32_t found, bool &cleared) {
    if (!(found & mask)) return true;
    cleared = glueStore(h, reg, h.rd(kQscratch + reg) & ~mask, r.stores, r.glueStores);
    return cleared;
  };
  if (!clearOverride(kQsSsPhyCtrl, kOverrideSs, r.found.qsSs, r.ssOverrideCleared) ||
      !clearOverride(kQsHsPhyCtrl, kOverrideHs, r.found.qsHs, r.hsOverrideCleared)) {
    r.why = "the glue clocks read off before a QSCRATCH store: not written (K:7dffd78b342d)";
    r.now = readCoreWords(h);
    return r;
  }
  if (policy.utmiAsPipe) {
    if (!utmiAsPipeBits(r.found.qsGeneral) || (r.found.qsGeneral & kQsPipeUtmiClkDis)) {
      const unsigned before = r.glueStores;
      if (!selectUtmiAsPipe(h, r.stores, r.glueStores)) {
        r.utmiPartial = r.glueStores != before;
        r.why = "the glue clocks read off before a QSCRATCH store: not written (K:7dffd78b342d)";
        r.now = readCoreWords(h);
        return r;
      }
      r.utmiSelected = true;
    }
  } else if ((r.found.qsGeneral & (kQsPipeUtmiClkSel | kQsPipe3PhystatusSw | kQsPipeUtmiClkDis)) != 0) {
    const unsigned before = r.glueStores;
    if (!selectQmpPipe(h, r.stores, r.glueStores)) {
      r.utmiPartial = r.glueStores != before;
      r.why = "the glue clocks read off before a QSCRATCH store: not written (K:7dffd78b342d)";
      r.now = readCoreWords(h);
      return r;
    }
    r.pipeSelected = true;
  }
  if (mode != kPrtcapHost) {
    wr(kDctl, (rd(kDctl) & ~(kDctlRunStop | kDctlUlstChngReqMask)) | kDctlCsftrst);
    r.csftrst = waitBits(h, kDwc3 + kDctl, kDctlCsftrst, 0, 250000, 1000, &r.csftrstUs);
    if (!r.csftrst && !policy.utmiAsPipe && r.pipeSelected) {
      // QMP PIPE clock did not tick for CSFTRST: fall back glitch-free to UTMI-as-PIPE so USB 2.0 stays alive.
      const unsigned before = r.glueStores;
      if (selectUtmiAsPipe(h, r.stores, r.glueStores)) {
        r.pipeSelected = false;
        r.pipeFallback = true;
        r.utmiSelected = true;
        r.csftrst = waitBits(h, kDwc3 + kDctl, kDctlCsftrst, 0, 250000, 1000, &r.csftrstUs);
      } else {
        r.utmiPartial = r.glueStores != before;
      }
    }
    if (!r.csftrst) {
      r.why = "DCTL.CSFTRST did not clear within 250 ms (no PIPE clock?)";
      r.now = readCoreWords(h);
      return r;
    }
    h.sleepMs(50);   // the PHY-domain synchronisation DWC_usb31 1.80a and before need after the soft reset; harmless later
  }
  if (policy.coreSoftReset == 1 || (policy.coreSoftReset == 2 && mode != kPrtcapHost && needsGctlSoftReset(r.gsnpsid, r.gversion))) {
    wr(kGctl, rd(kGctl) | kGctlCoreSoftReset);
    h.sleepMs(100);
    wr(kGctl, rd(kGctl) & ~kGctlCoreSoftReset);
    r.gctlReset = true;
  }
  wr(kGusb2PhyCfg, rd(kGusb2PhyCfg) & ~(kGusb2PhySusphy | kGusb2PhyEnblslpm));
  uint32_t gusb3 = rd(kGusb3PipeCtl) & ~kGusb3PipeSusphy;
  if (!policy.utmiAsPipe && !r.pipeFallback) gusb3 |= kGusb3PipeUxExitPx | kGusb3PipeDisRxDetInP3;
  wr(kGusb3PipeCtl, gusb3);
  const uint32_t gating = needsClockGatingOff(r.gsnpsid, r.gversion) ? kGctlDsblClkGtng : 0;
  r.clockGatingOff = gating && !(rd(kGctl) & kGctlDsblClkGtng);
  wr(kGctl, (rd(kGctl) & ~kGctlPrtcapMask) | kPrtcapHost << kGctlPrtcapShift | gating);
  if (policy.autoRetry) wr(kGuctl, rd(kGuctl) | kGuctlHstInAutoRetry);
  uint32_t guctl1 = rd(kGuctl1) | kGuctl1ResumeOpmodeHsHost;
  if (!policy.utmiAsPipe && !r.pipeFallback) guctl1 |= kGuctl1ParkmodeDisableSs;
  wr(kGuctl1, guctl1);
  r.hostMode = waitBits(h, kDwc3 + kGsts, kGstsCurmodMask, 1, 10000, 100, &r.curmodUs);
  r.now = readCoreWords(h);
  if (prtcap(r.now.gctl) != kPrtcapHost) {
    r.why = "GCTL.PRTCAPDIR does not read host";
    return r;
  }
  if (!r.hostMode) {
    r.why = "GSTS.CURMOD does not read host within 10 ms";
    return r;
  }
  r.ok = true;
  return r;
}

struct BackResult {
  bool ok = false;
  const char *why = "";
  bool gctlReset = false, overrideRestored = false;
  CoreWords now;
  unsigned stores = 0, glueStores = 0;
};
// Host -> device, the xHCI halted first (xhciStop): GCTL.CORESOFTRESET by the policy, PRTCAPDIR = device, the PHY and GUCTL words
// and the VBUS/session override as the switch found them (the glue store behind its gate). The UTMI-as-PIPE selection stays
// (PianoDwc3 selects it for its device mode too). PianoDwc3's takeover then resets and programs the device side itself.
template <class Hal> BackResult backToDevice(Hal &h, const SwitchResult &sw, const HostPolicy &policy)
{
  using namespace pianohw;
  BackResult b;
  auto rd = [&](uint32_t off) { return h.rd(kDwc3 + off); };
  auto wr = [&](uint32_t off, uint32_t v) {
    h.wr(kDwc3 + off, v);
    ++b.stores;
  };
  if (!h.glueClocked()) {
    b.why = "the core is not powered/clocked: nothing written";
    return b;
  }
  if (sw.utmiPartial) {
    constexpr uint32_t mask = kQsPipeUtmiClkDis | kQsPipeUtmiClkSel | kQsPipe3PhystatusSw;
    const uint32_t cfg = h.rd(kQscratch + kQsGeneralCfg);
    if (!glueStore(h, kQsGeneralCfg, (cfg & ~mask) | (sw.found.qsGeneral & mask), b.stores, b.glueStores) ||
        ((h.rd(kQscratch + kQsGeneralCfg) ^ sw.found.qsGeneral) & mask)) {
      b.why = "the PIPE clock configuration was not restored";
      return b;
    }
  } else if (sw.pipeSelected && utmiAsPipeBits(sw.found.qsGeneral)) {
    if (!selectUtmiAsPipe(h, b.stores, b.glueStores) || !utmiAsPipeBits(h.rd(kQscratch + kQsGeneralCfg))) {
      b.why = "the UTMI-as-PIPE clock configuration was not restored";
      b.now = readCoreWords(h);
      return b;
    }
  }
  if (policy.coreSoftReset == 1 || (policy.coreSoftReset == 2 && needsGctlSoftReset(sw.gsnpsid, sw.gversion))) {
    wr(kGctl, rd(kGctl) | kGctlCoreSoftReset);
    h.sleepMs(100);
    wr(kGctl, rd(kGctl) & ~kGctlCoreSoftReset);
    b.gctlReset = true;
  }
  wr(kGctl, (rd(kGctl) & ~kGctlPrtcapMask) | kPrtcapDevice << kGctlPrtcapShift);
  wr(kGusb2PhyCfg, sw.found.gusb2);
  wr(kGusb3PipeCtl, sw.found.gusb3);
  wr(kGuctl, sw.found.guctl);
  wr(kGuctl1, sw.found.guctl1);
  if (sw.clockGatingOff) wr(kGctl, rd(kGctl) & ~kGctlDsblClkGtng);
  if (prtcap(rd(kGctl)) != kPrtcapDevice || !waitBits(h, kDwc3 + kGsts, kGstsCurmodMask, 0, 10000, 100, nullptr)) {
    b.why = "GCTL.PRTCAPDIR or GSTS.CURMOD does not read the device role";
    b.now = readCoreWords(h);
    return b;
  }
  auto restoreOverride = [&](uint32_t reg, uint32_t mask, uint32_t found, bool cleared) {
    if (!cleared) return true;
    const uint32_t cfg = h.rd(kQscratch + reg);
    return glueStore(h, reg, (cfg & ~mask) | (found & mask), b.stores, b.glueStores);
  };
  if (!restoreOverride(kQsSsPhyCtrl, kOverrideSs, sw.found.qsSs, sw.ssOverrideCleared) ||
      !restoreOverride(kQsHsPhyCtrl, kOverrideHs, sw.found.qsHs, sw.hsOverrideCleared)) {
    b.why = "the glue clocks read off before a QSCRATCH store: the override is not restored (K:7dffd78b342d)";
    b.now = readCoreWords(h);
    return b;
  }
  b.now = readCoreWords(h);
  if (((b.now.qsSs ^ sw.found.qsSs) & kOverrideSs) || ((b.now.qsHs ^ sw.found.qsHs) & kOverrideHs)) {
    b.why = "the VBUS/session override did not read back";
    return b;
  }
  b.overrideRestored = sw.ssOverrideCleared || sw.hsOverrideCleared;
  b.ok = true;
  return b;
}

// ---------------------------------------------------------------------------------------------------------- the xHCI probe
struct XhciAt {
  uint64_t op = 0, rt = 0, db = 0;
};
inline XhciAt xhciAt(const Xhci &x) { return {kXhci + x.capLength, kXhci + x.rtsOff, kXhci + x.dbOff}; }

// The capability words, loaded and checked (the survey's decoder).
template <class Hal> Xhci readCaps(Hal &h)
{
  Xhci x;
  for (unsigned i = 0; i < 8; ++i) x.cap[i] = h.rd(kXhci + 4 * i);
  x.caps = true;
  decodeCaps(x);
  return x;
}

// The DMA region: DCBAA, command ring, event ring segment, ERST, scratchpad array, scratchpad pages (offsets; 64 KiB aligned
// region, so nothing below 0x10000 crosses a 64 KiB boundary and every scratchpad page is page aligned).
struct RingLayout {
  uint32_t dcbaa = 0x0000, cmd = 0x1000, evt = 0x2000, erst = 0x3000, spArray = 0x3040, spPages = 0x4000;
  uint32_t cmdTrbs = 64, evtTrbs = 256;   // 1 KiB and 4 KiB
  uint32_t slots = 0, scratchpads = 0, bytes = 0;
  const char *error = nullptr;
};
constexpr uint32_t kMaxScratchpads = 256;   // the array's room (0x3040..0x3840)
constexpr uint32_t kRegionAlign = 0x10000;
inline RingLayout ringLayout(const Xhci &x, unsigned wantSlots)
{
  RingLayout l;
  if (!x.sane) {
    l.error = "the capability words are not an xHCI's";
    return l;
  }
  l.slots = x.maxSlots < wantSlots ? x.maxSlots : wantSlots;
  if (!l.slots) {
    l.error = "the xHCI has no device slots";
    return l;
  }
  l.scratchpads = hcsScratchpads(x.cap[2]);
  if (l.scratchpads > kMaxScratchpads) {
    l.error = "the xHCI asks for more scratchpad buffers than the region holds";
    return l;
  }
  l.bytes = l.spPages + l.scratchpads * 0x1000;
  return l;
}

struct Rings {
  RingLayout l;
  uint64_t bus = 0;
  unsigned cmdEnq = 0, evtDeq = 0;
  bool cmdCycle = true, evtCycle = true;
};

struct ResetResult {
  bool ok = false;
  const char *why = "";
  uint32_t usbcmd = 0, usbsts = 0, cnrUs = 0, haltUs = 0, resetUs = 0;
  bool wasRunning = false;
  unsigned stores = 0;
};
// Halt (RS 0, HCHalted within 100 ms; the specification allows 16 ms) and HCRST (the bit and CNR clear within 1 s each).
template <class Hal> ResetResult xhciReset(Hal &h, const Xhci &x)
{
  ResetResult r;
  const XhciAt at = xhciAt(x);
  r.usbcmd = h.rd(at.op + kOpUsbCmd);
  r.usbsts = h.rd(at.op + kOpUsbSts);
  if (!waitBits(h, at.op + kOpUsbSts, kUsbStsCnr, 0, 1000000, 1000, &r.cnrUs)) {
    r.why = "USBSTS.CNR stays set (the controller is not ready)";
    return r;
  }
  if (!(h.rd(at.op + kOpUsbSts) & kUsbStsHalted)) {
    r.wasRunning = true;
    h.wr(at.op + kOpUsbCmd, h.rd(at.op + kOpUsbCmd) & ~(kUsbCmdRun | kUsbCmdInte));
    ++r.stores;
    if (!waitBits(h, at.op + kOpUsbSts, kUsbStsHalted, kUsbStsHalted, 100000, 100, &r.haltUs)) {
      r.why = "the controller does not halt within 100 ms";
      return r;
    }
  }
  h.wr(at.op + kOpUsbCmd, (h.rd(at.op + kOpUsbCmd) & ~(kUsbCmdRun | kUsbCmdInte)) | kUsbCmdHcrst);
  ++r.stores;
  h.delayUs(1000);   // no register load right after HCRST (Linux waits on some controllers; harmless here)
  if (!waitBits(h, at.op + kOpUsbCmd, kUsbCmdHcrst, 0, 1000000, 1000, &r.resetUs)) {
    r.why = "USBCMD.HCRST does not clear within 1 s";
    return r;
  }
  uint32_t cnr = 0;
  if (!waitBits(h, at.op + kOpUsbSts, kUsbStsCnr, 0, 1000000, 1000, &cnr)) {
    r.why = "USBSTS.CNR stays set after HCRST";
    return r;
  }
  r.resetUs += cnr;
  r.usbcmd = h.rd(at.op + kOpUsbCmd);
  r.usbsts = h.rd(at.op + kOpUsbSts);
  r.ok = true;
  return r;
}

struct InitResult {
  bool ok = false;
  const char *why = "";
  uint32_t pageSize = 0, config = 0, usbsts = 0;
  uint64_t dcbaap = 0, crcr = 0, erstba = 0, erdp = 0;   // read back (CRCR's pointer reads as 0 by the specification)
  unsigned stores = 0;
};
// The data structures and the registers that point at them, the controller halted after HCRST. No interrupt is enabled.
template <class Hal> InitResult xhciInit(Hal &h, const Xhci &x, Rings &r)
{
  InitResult res;
  const XhciAt at = xhciAt(x);
  const RingLayout &l = r.l;
  res.pageSize = h.rd(at.op + kOpPageSize);
  if (!(res.pageSize & 1u)) {
    res.why = "the xHCI does not offer 4 KiB pages";
    return res;
  }
  if (l.error || !l.bytes || (r.bus & (kRegionAlign - 1))) {
    res.why = l.error ? l.error : "the DMA region is not 64 KiB aligned";
    return res;
  }
  for (uint32_t off = 0; off < l.spPages; off += 4) h.memWr(off, 0);
  for (uint32_t i = 0; i < l.scratchpads; ++i) {
    const uint64_t page = r.bus + l.spPages + uint64_t(i) * 0x1000;
    h.memWr(l.spArray + 8 * i, uint32_t(page));
    h.memWr(l.spArray + 8 * i + 4, uint32_t(page >> 32));
  }
  if (l.scratchpads) {
    h.memWr(l.dcbaa, uint32_t(r.bus + l.spArray));
    h.memWr(l.dcbaa + 4, uint32_t((r.bus + l.spArray) >> 32));
  }
  // The command ring's link TRB back to its start, toggle cycle; its cycle bit is given when the producer reaches it.
  const uint32_t link = l.cmd + 16 * (l.cmdTrbs - 1);
  h.memWr(link, uint32_t(r.bus + l.cmd));
  h.memWr(link + 4, uint32_t((r.bus + l.cmd) >> 32));
  h.memWr(link + 8, 0);
  h.memWr(link + 12, trbTypeField(kTrbLink) | kTrbToggle);
  // One event ring segment.
  h.memWr(l.erst, uint32_t(r.bus + l.evt));
  h.memWr(l.erst + 4, uint32_t((r.bus + l.evt) >> 32));
  h.memWr(l.erst + 8, l.evtTrbs);
  h.memWr(l.erst + 12, 0);
  h.memBarrier();
  r.cmdEnq = r.evtDeq = 0;
  r.cmdCycle = r.evtCycle = true;
  auto wr = [&](uint64_t pa, uint32_t v) {
    h.wr(pa, v);
    ++res.stores;
  };
  wr(at.op + kOpConfig, (h.rd(at.op + kOpConfig) & ~0xffu) | l.slots);
  wr64(h, at.op + kOpDcbaap, r.bus + l.dcbaa);
  wr64(h, at.op + kOpCrcr, (r.bus + l.cmd) | kCrcrRcs);
  const uint64_t ir = at.rt + kRtIr0;
  wr(ir + kIrIman, kImanIp);   // a pending flag cleared, IE off
  wr(ir + kIrErstsz, 1);
  wr64(h, ir + kIrErdp, r.bus + l.evt);
  wr64(h, ir + kIrErstba, r.bus + l.erst);
  res.stores += 8;   // the four 64-bit registers' halves
  res.config = h.rd(at.op + kOpConfig);
  res.dcbaap = rd64(h, at.op + kOpDcbaap);
  res.crcr = rd64(h, at.op + kOpCrcr);
  res.erstba = rd64(h, ir + kIrErstba);
  res.erdp = rd64(h, ir + kIrErdp);
  res.usbsts = h.rd(at.op + kOpUsbSts);
  if ((res.config & 0xffu) != l.slots || res.dcbaap != r.bus + l.dcbaa || (res.erstba & ~0x3full) != r.bus + l.erst) {
    res.why = "the xHCI does not read back CONFIG/DCBAAP/ERSTBA as written";
    return res;
  }
  res.ok = true;
  return res;
}

struct RunResult {
  bool ok = false;
  const char *why = "";
  uint32_t usbcmd = 0, usbsts = 0, waitedUs = 0;
};
// RS = 1 (no INTE: polled), HCHalted clear within 100 ms, no HSE/HCE.
template <class Hal> RunResult xhciRun(Hal &h, const Xhci &x)
{
  RunResult r;
  const XhciAt at = xhciAt(x);
  h.wr(at.op + kOpUsbCmd, (h.rd(at.op + kOpUsbCmd) & ~kUsbCmdInte) | kUsbCmdRun);
  const bool running = waitBits(h, at.op + kOpUsbSts, kUsbStsHalted, 0, 100000, 100, &r.waitedUs);
  r.usbcmd = h.rd(at.op + kOpUsbCmd);
  r.usbsts = h.rd(at.op + kOpUsbSts);
  if (!running) r.why = "USBSTS.HCHalted stays set after RS";
  else if (r.usbsts & kUsbStsHce) r.why = "USBSTS.HCE: host controller error";
  else if (r.usbsts & kUsbStsHse) r.why = "USBSTS.HSE: host system error (a DMA the bus refused: SMMU?)";
  else r.ok = true;
  return r;
}

// One command TRB on the ring (control word with the cycle bit stored last), then doorbell 0. Returns its offset in the region.
template <class Hal> uint32_t submitCommand(Hal &h, const Xhci &x, Rings &r, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t control)
{
  const RingLayout &l = r.l;
  const uint32_t off = l.cmd + 16 * r.cmdEnq;
  h.memWr(off, d0);
  h.memWr(off + 4, d1);
  h.memWr(off + 8, d2);
  h.memBarrier();
  h.memWr(off + 12, (control & ~kTrbCycle) | (r.cmdCycle ? kTrbCycle : 0));
  if (++r.cmdEnq == l.cmdTrbs - 1) {   // the link: it gets the producer's cycle, the producer toggles
    const uint32_t link = l.cmd + 16 * (l.cmdTrbs - 1) + 12;
    h.memWr(link, trbTypeField(kTrbLink) | kTrbToggle | (r.cmdCycle ? kTrbCycle : 0));
    r.cmdEnq = 0;
    r.cmdCycle = !r.cmdCycle;
  }
  h.memBarrier();
  h.wr(xhciAt(x).db, 0);   // doorbell 0, target 0: the command ring
  return off;
}

struct Event {
  uint32_t d[4] = {};
  uint32_t type() const { return trbType(d[3]); }
  uint32_t code() const { return trbCompletion(d[2]); }
  uint64_t pointer() const { return uint64_t(d[0]) | uint64_t(d[1]) << 32; }
  uint32_t port() const { return d[0] >> 24; }   // port status change
  uint32_t slot() const { return d[3] >> 24; }   // command completion
};
// The next event if the controller has produced one (its cycle bit is the consumer's), advancing the dequeue index.
template <class Hal> bool nextEvent(Hal &h, Rings &r, Event &e)
{
  const RingLayout &l = r.l;
  const uint32_t off = l.evt + 16 * r.evtDeq;
  const uint32_t control = h.memRd(off + 12);
  if (((control & kTrbCycle) != 0) != r.evtCycle) return false;
  h.memBarrier();
  e.d[0] = h.memRd(off);
  e.d[1] = h.memRd(off + 4);
  e.d[2] = h.memRd(off + 8);
  e.d[3] = control;
  if (++r.evtDeq == l.evtTrbs) {
    r.evtDeq = 0;
    r.evtCycle = !r.evtCycle;
  }
  return true;
}
// ERDP to the consumer's position, EHB cleared (write-1).
template <class Hal> void ackEvents(Hal &h, const Xhci &x, const Rings &r)
{
  wr64(h, xhciAt(x).rt + kRtIr0 + kIrErdp, (r.bus + r.l.evt + 16 * r.evtDeq) | kErdpEhb);
}

struct NoopResult {
  bool ok = false;
  const char *why = "";
  uint64_t trb = 0;      // the No-Op TRB's bus address
  Event completion;
  unsigned other = 0;    // other events seen meanwhile (port status changes)
  uint32_t portEvents = 0;   // bit n: a port status change event for port n
  uint32_t waitedUs = 0, usbsts = 0;
};
// SUN's acceptance test: a No-Op command completes with completion code 1 and the No-Op TRB's address.
template <class Hal> NoopResult noop(Hal &h, const Xhci &x, Rings &r, uint32_t timeoutUs = 100000)
{
  NoopResult n;
  n.trb = r.bus + submitCommand(h, x, r, 0, 0, 0, trbTypeField(kTrbNoopCmd));
  bool done = false;
  for (;;) {
    Event e;
    while (!done && nextEvent(h, r, e)) {
      if (e.type() == kTrbCmdCompletion) {
        n.completion = e;
        done = true;
      } else {
        ++n.other;
        if (e.type() == kTrbPortStatusChange && e.port() < 32) n.portEvents |= 1u << e.port();
      }
    }
    if (done || n.waitedUs >= timeoutUs) break;
    h.delayUs(100);
    n.waitedUs += 100;
  }
  ackEvents(h, x, r);
  n.usbsts = h.rd(xhciAt(x).op + kOpUsbSts);
  if (!done) n.why = "no command completion event within the timeout";
  else if (n.completion.pointer() != n.trb) n.why = "the completion points at another TRB";
  else if (n.completion.code() != kCcSuccess) n.why = "the completion code is not 1 (success)";
  else n.ok = true;
  return n;
}
// Events that came in later (port status changes), drained and acknowledged; returns how many, bits of the ports in *ports.
template <class Hal> unsigned drainEvents(Hal &h, const Xhci &x, Rings &r, uint32_t *ports)
{
  unsigned count = 0;
  Event e;
  while (nextEvent(h, r, e)) {
    ++count;
    if (e.type() == kTrbPortStatusChange && e.port() < 32 && ports) *ports |= 1u << e.port();
  }
  if (count) ackEvents(h, x, r);
  return count;
}

// ------------------------------------------------------------------------------------------------------------- root ports
inline uint32_t portNeutral(uint32_t portsc) { return portsc & kPortNeutral; }
inline uint64_t portscAt(const Xhci &x, unsigned port /* 1-based */) { return xhciAt(x).op + kOpPortBase + kOpPortStride * (port - 1); }
// The protocol of a port from the survey's walk (0 unknown, else the major revision).
inline unsigned portMajor(const Xhci &x, unsigned port)
{
  for (unsigned i = 0; i < x.protocolCount; ++i) {
    const Protocol &p = x.protocols[i];
    if (p.portCount && port >= p.portOffset && port < unsigned(p.portOffset) + p.portCount) return p.major;
  }
  return 0;
}
struct PortsResult {
  unsigned count = 0, powered = 0;
  uint32_t before[16] = {}, after[16] = {};
};
// Each root port powered if the controller has port power switches (PPC) and the port is off; 20 ms for the power to settle.
template <class Hal> PortsResult portsUp(Hal &h, const Xhci &x)
{
  PortsResult p;
  p.count = x.maxPorts < 16 ? x.maxPorts : 16;
  for (unsigned i = 1; i <= p.count; ++i) {
    p.before[i - 1] = h.rd(portscAt(x, i));
    if (x.ppc && !(p.before[i - 1] & kPortPp)) {
      h.wr(portscAt(x, i), portNeutral(p.before[i - 1]) | kPortPp);
      ++p.powered;
    }
  }
  if (p.powered) h.sleepMs(20);
  for (unsigned i = 1; i <= p.count; ++i) p.after[i - 1] = h.rd(portscAt(x, i));
  return p;
}
// Acknowledge (clear) the change bits a PORTSC read shows, nothing else.
template <class Hal> void portAck(Hal &h, const Xhci &x, unsigned port, uint32_t portsc)
{
  if (portsc & kPortChangeBits) h.wr(portscAt(x, port), portNeutral(portsc) | (portsc & kPortChangeBits));
}
struct PortResetResult {
  bool ok = false;
  const char *why = "";
  uint32_t before = 0, after = 0, waitedMs = 0;
};
// A USB 2 port's reset (PR; the reset change within timeoutMs: 50 ms nominal), then enabled and its speed. USB 3 ports reset
// themselves on connection (warm reset is not this test's).
template <class Hal> PortResetResult portReset(Hal &h, const Xhci &x, unsigned port, uint32_t timeoutMs = 500)
{
  PortResetResult r;
  r.before = h.rd(portscAt(x, port));
  if (!(r.before & kPortCcs)) {
    r.why = "nothing connected";
    return r;
  }
  if (portMajor(x, port) != 2) {
    r.why = "not a USB 2 port";
    return r;
  }
  h.wr(portscAt(x, port), portNeutral(r.before) | kPortPr);
  for (;;) {
    r.after = h.rd(portscAt(x, port));
    if ((r.after & kPortPrc) && !(r.after & kPortPr)) break;
    if (r.waitedMs >= timeoutMs) {
      r.why = "no port reset change within the timeout";
      return r;
    }
    h.sleepMs(10);
    r.waitedMs += 10;
  }
  portAck(h, x, port, r.after);
  if (!(r.after & kPortPed)) r.why = "the port is not enabled after the reset";
  else r.ok = true;
  return r;
}

struct StopResult {
  bool ok = false;
  const char *why = "";
  uint32_t usbsts = 0;
};
// RS = 0, HCHalted, then HCRST: the controller forgets the rings before the region could be reused.
template <class Hal> StopResult xhciStop(Hal &h, const Xhci &x)
{
  StopResult s;
  const XhciAt at = xhciAt(x);
  if (!h.glueClocked()) {
    s.why = "the core is not powered/clocked";
    return s;
  }
  if (!waitBits(h, at.op + kOpUsbSts, kUsbStsCnr, 0, 1000000, 1000, nullptr)) {
    s.why = "USBSTS.CNR stays set before stop";
    s.usbsts = h.rd(at.op + kOpUsbSts);
    return s;
  }
  h.wr(at.op + kOpUsbCmd, h.rd(at.op + kOpUsbCmd) & ~(kUsbCmdRun | kUsbCmdInte));
  if (!waitBits(h, at.op + kOpUsbSts, kUsbStsHalted | kUsbStsCnr, kUsbStsHalted, 100000, 100, nullptr)) {
    s.why = "the controller does not halt within 100 ms";
    s.usbsts = h.rd(at.op + kOpUsbSts);
    return s;
  }
  h.wr(at.op + kOpUsbCmd, kUsbCmdHcrst);
  h.delayUs(1000);
  if (!waitBits(h, at.op + kOpUsbCmd, kUsbCmdHcrst | kUsbCmdRun, 0, 1000000, 1000, nullptr)) {
    s.why = "USBCMD.HCRST or RUN does not clear within 1 s";
    s.usbsts = h.rd(at.op + kOpUsbSts);
    return s;
  }
  const bool halted = waitBits(h, at.op + kOpUsbSts, kUsbStsHalted | kUsbStsCnr, kUsbStsHalted, 1000000, 1000, nullptr);
  s.usbsts = h.rd(at.op + kOpUsbSts);
  s.ok = halted && (s.usbsts & (kUsbStsHalted | kUsbStsCnr)) == kUsbStsHalted;
  if (!s.ok) s.why = "USBSTS does not read halted and ready after HCRST";
  return s;
}

}  // namespace pianousbhost
