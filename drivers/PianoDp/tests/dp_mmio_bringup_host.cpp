// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan register-model host tests for Phase B DpMmioIo:
//   - DISPCC DP AUX / LINK / LINK_INTF / PIXEL0 MND (widebus 2ppc -> pixel_khz/2)
//   - QMP DP PHY bringup via PianoPower QmpComboArbiter (DP4 & Pin D shared-COM preservation)
//   - mdss_dp0 AUX FIFO native DPCD + I2C-over-AUX 2-block EDID read
//   - TPS1..TPS4 link training (HBR2 default + HBR3 opt-in with automatic fallback to HBR2 on TPS4 loss)
//   - Idle Pattern lock + SEND_VIDEO + P0 widebus BIT(4) + Audio SDP/ACR + clean teardown
#include "DpMmioIo.h"
#include "DpHotplug.h"
#include "../PianoPower/QmpComboArbiter.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

using namespace pianodp;

static unsigned gChecks = 0, gFailures = 0;
#define CHECK(expr)                                                                  \
  do {                                                                               \
    ++gChecks;                                                                       \
    if (!(expr)) {                                                                   \
      ++gFailures;                                                                   \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);           \
    }                                                                                \
  } while (0)

struct FakeDpSiliconHal {
  std::map<uint64_t, uint32_t> regs;
  std::map<uint32_t, uint8_t> dpcd;
  std::vector<uint8_t> edid;
  pianousbc::QmpComboArbiter arbiter;

  // AUX FIFO emulation
  std::vector<uint8_t> txFifo;
  std::vector<uint8_t> rxFifo;
  size_t rxIdx = 0;
  bool rxDummyDone = false;
  uint8_t i2cSegment = 0;
  uint8_t i2cOffset = 0;

  bool failHbr3Tps4 = false;
  uint32_t trainedRateCode = 0;
  uint8_t lastPattern = 0;
  unsigned dioCalls = 0;
  bool lastDioDp = false, lastDioUsb = false;
  uint8_t lastDioOri = 0;
  unsigned swResetWrites = 0;

  FakeDpSiliconHal()
  {
    regs[kDpAhb + kAhbHwVersion] = 0x10020000u; // DP 1.2+
    // Default HBR3-capable 4-lane DP 1.4 sink
    dpcd[0x000] = 0x14; // DP 1.4
    dpcd[0x001] = 0x1e; // HBR3
    dpcd[0x002] = 0x84; // 4 lanes + enhanced framing
    dpcd[0x003] = 0x81; // TPS4 + downspread
    dpcd[0x006] = 0x01; // 8b/10b
    dpcd[0x00e] = 0x00; // no extended caps
    // Build valid 128-byte EDID 1.4 with 3840x2160@60 CVT-RB (533.25 MHz) & 1920x1080@60
    edid.assign(128, 0);
    const uint8_t hdr[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    std::memcpy(edid.data(), hdr, 8);
    edid[8] = 0x52; edid[9] = 0x74; // TST
    edid[18] = 1; edid[19] = 4; edid[20] = 0xa5;
    edid[21] = 60; edid[22] = 34;
    for (size_t i = 38; i < 54; ++i) edid[i] = 1;
    // DTD 0: 3840x2160@60 RB (533250 kHz -> 53325 = 0xd04d)
    auto putDtd = [&](size_t off, uint32_t pxKhz, uint16_t ha, uint16_t hb, uint16_t hso, uint16_t hsw,
                      uint16_t va, uint16_t vb, uint16_t vso, uint16_t vsw) {
      const uint16_t c = uint16_t(pxKhz / 10);
      edid[off + 0] = uint8_t(c); edid[off + 1] = uint8_t(c >> 8);
      edid[off + 2] = uint8_t(ha); edid[off + 3] = uint8_t(hb);
      edid[off + 4] = uint8_t(((ha >> 8) << 4) | (hb >> 8));
      edid[off + 5] = uint8_t(va); edid[off + 6] = uint8_t(vb);
      edid[off + 7] = uint8_t(((va >> 8) << 4) | (vb >> 8));
      edid[off + 8] = uint8_t(hso); edid[off + 9] = uint8_t(hsw);
      edid[off + 10] = uint8_t(((vso & 15) << 4) | (vsw & 15));
      edid[off + 11] = uint8_t(((hso >> 8) << 6) | ((hsw >> 8) << 4) | ((vso >> 4) << 2) | (vsw >> 4));
      edid[off + 17] = 0x1e;
    };
    putDtd(54, 533250, 3840, 160, 48, 32, 2160, 62, 3, 5);
    putDtd(72, 148500, 1920, 280, 88, 44, 1080, 45, 4, 5);
    edid[90 + 3] = 0x10;
    edid[108 + 3] = 0x10;
    uint8_t sum = 0;
    for (size_t i = 0; i < 127; ++i) sum = uint8_t(sum + edid[i]);
    edid[127] = uint8_t(0 - sum);
  }

  void delayUs(unsigned) {}
  void sleepMs(unsigned) {}

  bool acquireDpLease(bool pinD, bool reversed, bool keepUsb2, PianoQmpComboPlan &out)
  {
    const pianousbc::QmpEntryPlan p = pinD ? arbiter.enterDp2(reversed, keepUsb2)
                                          : arbiter.enterDp4(reversed, keepUsb2);
    std::memset(&out, 0, sizeof(out));
    out.admitted = p.admitted ? 1u : 0u;
    out.com_action = uint8_t(p.comAction);
    out.pulse_sw_reset = p.pulseSwReset ? 1u : 0u;
    out.clear_dp_reset = p.clearDpReset ? 1u : 0u;
    out.clear_usb3_reset = p.clearUsb3Reset ? 1u : 0u;
    out.phy_mode = p.phyMode;
    out.typec_ctrl = p.typecCtrl;
    out.word_after = p.wordAfter;
    out.refcount = uint8_t(p.refcount);
    return p.admitted;
  }

  bool releaseDpLease(bool pinD, bool verified, PianoQmpComboExit *out)
  {
    const pianousbc::QmpExitPlan p = pinD ? arbiter.leaveDp2(verified) : arbiter.leaveDp4(verified);
    if (out) {
      std::memset(out, 0, sizeof(*out));
      out->ok = p.ok ? 1u : 0u;
      out->com_action = uint8_t(p.comAction);
      out->peer_active = p.peerActive ? 1u : 0u;
      out->word_after = p.wordAfter;
    }
    return p.ok;
  }

  void markResetDone() { arbiter.markComResetDone(); }

  bool setDioMode(bool dp, bool usb, uint8_t ori)
  {
    ++dioCalls;
    lastDioDp = dp;
    lastDioUsb = usb;
    lastDioOri = ori;
    return true;
  }

  uint32_t rd(uint64_t pa)
  {
    if (pa == kDpAux + mmio_regs::kAuxDataReg) {
      if (!rxDummyDone) {
        rxDummyDone = true;
        return 0;
      }
      if (rxIdx < rxFifo.size()) return uint32_t(rxFifo[rxIdx++]) << 8;
      return 0;
    }
    auto it = regs.find(pa);
    return it == regs.end() ? 0u : it->second;
  }

  void wr(uint64_t pa, uint32_t v)
  {
    if (pa == pianousbhost::kQmp + pianousbhost::kDpComSwReset) ++swResetWrites;
    regs[pa] = v;

    // DISPCC CBCR enable clears CLK_OFF immediately
    if (pa >= pianodpu::kDispCc && pa < pianodpu::kDispCc + 0x10000) {
      const uint32_t off = uint32_t(pa - pianodpu::kDispCc);
      if (off == kCcDpAux || off == kCcDpLink || off == kCcDpLinkIntf || off == kCcDpPixel0) {
        regs[pa] = (v & 1u) ? (v & ~mmio_regs::kCbcrClkOff) : (v | mmio_regs::kCbcrClkOff);
      }
      if (off == kCcDpAuxRcg || off == kCcDpLinkRcg || off == kCcDpPixel0Rcg) {
        regs[pa] = v & ~mmio_regs::kRcgCmdUpdate;
      }
      return;
    }

    // QMP DP PHY PLL/TSYNC readiness on RESETSM_CNTRL & DP_PHY_CFG=0x19
    if (pa == pianousbhost::kQmp + kQmpDpSerdes + mmio_regs::kComResetsmCntrl && v == 0x20u) {
      regs[pianousbhost::kQmp + kQmpDpSerdes + kSerdesCReadyStatus] = kCReady;
      regs[pianousbhost::kQmp + kQmpDpSerdes + kSerdesCmnStatus] = kCmnFreqDone | kCmnPllLocked;
    }
    if (pa == pianousbhost::kQmp + kQmpDpPhy + kDpPhyCfg && v == 0x19u) {
      regs[pianousbhost::kQmp + kQmpDpPhy + kDpPhyStatus] = kPhyTsyncDone | kPhyReady;
    }

    // DP STATE_CTRL -> TPS1..4 ready bits / PUSH_IDLE / SEND_VIDEO readiness
    if (pa == kDpLink + kLinkStateCtrl) {
      if (v & 0x0fu) regs[kDpLink + kLinkMainlinkReady] = (v & 0x0fu) << mmio_regs::kLinkMainlinkReadyTrainShift;
      if (v == mmio_regs::kLinkStatePushIdle) regs[kDpAhb + kAhbIntrStatus2] |= mmio_regs::kIntr2IdlePatternSent;
      if (v == mmio_regs::kLinkStateSendVideo) regs[kDpLink + kLinkMainlinkReady] = 1u;
    }

    // AUX FIFO & Transaction execution
    if (pa == kDpAux + mmio_regs::kAuxDataReg) {
      if (v & mmio_regs::kAuxDataRead) {
        rxIdx = 0;
        rxDummyDone = false;
      } else {
        if (v & mmio_regs::kAuxDataIndexWrite) txFifo.clear();
        txFifo.push_back(uint8_t((v >> 8) & 0xffu));
      }
      return;
    }
    if (pa == kDpAux + kAuxTransCtrl && (v & mmio_regs::kAuxTransGo)) {
      executeAux(v);
      return;
    }
    if (pa == kDpAhb + kAhbIntrStatus) {
      // Ack bits are at bit (3*k+1) -> clear status bit (3*k)
      regs[pa] &= ~(v >> 1);
    }
    if (pa == kDpAhb + kAhbIntrStatus2) {
      regs[pa] &= ~(v >> 1);
    }
  }

  void executeAux(uint32_t trans)
  {
    if (txFifo.size() < 4) {
      regs[kDpAhb + kAhbIntrStatus] |= mmio_regs::kIntrAuxError;
      return;
    }
    const bool isI2c = (trans & mmio_regs::kAuxTransI2c) != 0;
    const bool isRead = (txFifo[0] & 0x10u) != 0;
    const uint32_t addr = (uint32_t(txFifo[0] & 0x0fu) << 16) | (uint32_t(txFifo[1]) << 8) | txFifo[2];
    const size_t len = size_t(txFifo[3]) + 1u;
    rxFifo.clear();

    if (!isI2c) {
      if (isRead) {
        for (size_t i = 0; i < len; ++i) {
          const uint32_t a = addr + uint32_t(i);
          if (a >= 0x202 && a <= 0x207) rxFifo.push_back(linkStatusByte(a - 0x202));
          else rxFifo.push_back(dpcd[a]);
        }
      } else {
        for (size_t i = 0; i < len && 4 + i < txFifo.size(); ++i) {
          const uint32_t a = addr + uint32_t(i);
          dpcd[a] = txFifo[4 + i];
          if (a == 0x100) trainedRateCode = txFifo[4 + i];
          if (a == 0x102) lastPattern = txFifo[4 + i];
        }
      }
    } else {
      // SM8750 mdss_dp0 I2C-over-AUX requires NO_SEND_ADDR=1 on both write and read!
      if (!(trans & mmio_regs::kAuxTransNoSendAddr)) {
        regs[kDpAhb + kAhbIntrStatus] |= mmio_regs::kIntrAuxError;
        return;
      }
      if (addr == 0x30u && !isRead && txFifo.size() >= 5) {
        i2cSegment = txFifo[4];
      } else if (addr == 0x50u && !isRead && txFifo.size() >= 5) {
        i2cOffset = txFifo[4];
      } else if (addr == 0x50u && isRead) {
        const size_t base = size_t(i2cSegment) * 256u + size_t(i2cOffset);
        for (size_t i = 0; i < len; ++i)
          rxFifo.push_back(base + i < edid.size() ? edid[base + i] : 0u);
        i2cOffset = uint8_t(i2cOffset + len);
      }
    }
    regs[kDpAhb + kAhbIntrStatus] |= mmio_regs::kIntrAuxXferDone;
  }

  uint8_t linkStatusByte(uint32_t idx) const
  {
    const bool tps1 = (lastPattern & 0x0fu) == 1u;
    const bool tps4 = (lastPattern & 0x0fu) == 7u;
    if (tps1) {
      if (idx == 0 || idx == 1) return 0x11u; // CR done on all 4 lanes
      return 0;
    }
    if (failHbr3Tps4 && trainedRateCode == 0x1eu && tps4) {
      // Simulate HBR3 TPS4 EQ failure -> forces downgrade to HBR2!
      if (idx == 0 || idx == 1) return 0x11u; // CR still up, EQ not locked
      return 0;
    }
    if (idx == 0 || idx == 1) return 0x77u; // CR + EQ + Symbol Lock
    if (idx == 2) return 0x01u;             // interlane align done
    return 0;
  }
};

static void testFullDp4BringupAndHbr3Fallback()
{
  // 1. Default HBR2 policy + 4-lane DP4 + widebus + Audio + teardown
  {
    FakeDpSiliconHal hal;
    DpBringupPolicy pol{};
    pol.allowHbr3 = false;
    pol.allowAudio = true;
    pol.keepUsb2 = true;
    pol.widebus = true;
    DpMmioIo<FakeDpSiliconHal> io(hal, pol);

    CHECK(io.prepareAux(4, false));
    CHECK(io.state().auxReady && io.state().leaseHeld && !io.state().pinD);
    CHECK(hal.lastDioDp && hal.lastDioUsb && hal.lastDioOri == 1u); // keep-usb2=1!

    DpHotplug hp;
    const DpHotplugStatus st = hp.hpd(io, true, false, 4);
    CHECK(st == DpHotplugStatus::Active);
    CHECK(hp.link().rateKhz == kDpHbr2Khz && hp.link().lanes == 4u);
    CHECK(hp.modes().count >= 2 && hp.modes().modes[0].horizontal.active == 3840 && hp.modes().modes[0].vertical.active == 2160);
    // Verify widebus BIT(4) on DP P0 INTF_CONFIG, HID_DIV=1 on DISPCC RCGs, FLUSH_MODE=0, & safe-to-exit level=5 (4L)
    CHECK((hal.regs[kDpP0 + kP0IntfConfig] & mmio_regs::kP0IntfConfigWidebus) != 0u);
    CHECK((hal.regs[pianodpu::kDispCc + kCcDpLinkRcg + kRcgCfg] & 0x1fu) == mmio_regs::kRcgCfgHidDiv1);
    CHECK((hal.regs[pianodpu::kDispCc + kCcDpPixel0Rcg + kRcgCfg] & 0x1fu) == mmio_regs::kRcgCfgHidDiv1);
    CHECK((hal.regs[kDpLink + kLinkMainlinkCtrl] & mmio_regs::kLinkFlushModeSdePeriph) == 0u);
    CHECK((hal.regs[kDpLink + kLinkLevels] & 0x1fu) == 5u);
    CHECK(hal.regs[kDpLink + mmio_regs::kLinkHbr2ScramblerReset] == 0x2000u);
    CHECK((hal.dpcd[0x107] & 0x10u) == 0u); // QMP PHY SSC off -> never advertise spread amp to sink
    CHECK((hal.regs[kDpLink + kLinkStateCtrl] == mmio_regs::kLinkStateSendVideo));
    CHECK((hal.regs[kDpLink + mmio_regs::kLinkAudioCfg] == 1u));

    // Teardown pushes IDLE, halts/parks PIXEL0/LINK/AUX clocks to TCXO, restores DIO4485, and releases QMP lease cleanly.
    CHECK(hp.hpd(io, false, false, 4) == DpHotplugStatus::Disconnected);
    CHECK(!io.state().leaseHeld && !io.state().auxReady && !io.state().streamActive);
    CHECK(io.state().lastIdleOk == 1u);
    CHECK((hal.regs[pianodpu::kDispCc + kCcDpPixel0Rcg + kRcgCfg] & 0x700u) == 0u); // parked to TCXO
    CHECK((hal.regs[pianodpu::kDispCc + kCcDpLinkRcg + kRcgCfg] & 0x700u) == 0u);   // parked to TCXO
    CHECK((hal.regs[pianodpu::kDispCc + kCcDpPixel0] & mmio_regs::kCbcrClkOff) != 0u);
    CHECK((hal.regs[pianodpu::kDispCc + kCcDpLink] & mmio_regs::kCbcrClkOff) != 0u);
    CHECK(!hal.lastDioDp && hal.lastDioUsb && hal.arbiter.refcount() == 0u);
  }

  // 2. Opt-in HBR3 with TPS4 loss -> automatic fallback to HBR2!
  {
    FakeDpSiliconHal hal;
    hal.failHbr3Tps4 = true;
    DpBringupPolicy pol{};
    pol.allowHbr3 = true;
    DpMmioIo<FakeDpSiliconHal> io(hal, pol);
    CHECK(io.prepareAux(4, true));
    const DpTrainResult tr = trainDpLink(io, 4, io.policyMaxRateKhz());
    CHECK(tr.status == DpTrainStatus::Trained);
    CHECK(tr.link.rateKhz == kDpHbr2Khz && tr.link.lanes == 4u && tr.attempts >= 2u);
    CHECK(hal.regs[pianousbhost::kQmp + kQmpDpPhy + kDpPhyMode] == mmio_regs::kDpPhyModeReverse);
    io.teardown();
  }

  // 3. Pin D: USB3 already active in 0x1 -> DP2 upgrades 0x1 -> 0x3 WITHOUT pulsing DP_COM_SW_RESET!
  {
    FakeDpSiliconHal hal;
    const auto u3 = hal.arbiter.enterUsb3(false, false);
    CHECK(u3.admitted && u3.phyMode == 1u);
    hal.regs[pianousbhost::kQmp + pianousbhost::kDpComPowerDown] = 1u;
    hal.regs[pianousbhost::kQmp + pianousbhost::kDpComPhyMode] = 1u;
    hal.regs[pianousbhost::kQmp + pianousbhost::kDpComTypec] = 2u;
    hal.swResetWrites = 0;

    DpBringupPolicy pol{};
    DpMmioIo<FakeDpSiliconHal> io(hal, pol);
    CHECK(io.prepareAux(2, false));
    CHECK(hal.swResetWrites == 0u); // NEVER pulsed DP_COM_SW_RESET while USB3 is live!
    CHECK((hal.regs[pianousbhost::kQmp + pianousbhost::kDpComPhyMode] & 7u) == 3u);
    CHECK((hal.regs[pianousbhost::kQmp + pianousbhost::kDpComResetOvrd] & 3u) == 0u);
    io.teardown();
    // DP2 departed, USB3 peer stays alive and PHY_MODE cleanly reverts to USB3-only (0x1)!
    CHECK((hal.regs[pianousbhost::kQmp + pianousbhost::kDpComPowerDown] & 1u) == 1u);
    CHECK((hal.regs[pianousbhost::kQmp + pianousbhost::kDpComPhyMode] & 7u) == 1u);
    CHECK((hal.regs[pianousbhost::kQmp + pianousbhost::kDpComResetOvrd] & 3u) == 3u);
    CHECK(hal.arbiter.refcount() == 1u);

    // Hot-replug on Pin D while USB3 still holds COM (ATTACH_PEER path): must re-assert MODE=3 & clear DP reset!
    CHECK(io.prepareAux(2, false));
    CHECK(hal.swResetWrites == 0u);
    CHECK((hal.regs[pianousbhost::kQmp + pianousbhost::kDpComPhyMode] & 7u) == 3u);
    CHECK((hal.regs[pianousbhost::kQmp + pianousbhost::kDpComResetOvrd] & 3u) == 0u);
    CHECK((io.state().comModeRd & 7u) == 3u && (io.state().comOvrdRd & 3u) == 0u);
    const DpTrainResult tr2 = trainDpLink(io, 2, io.policyMaxRateKhz());
    CHECK(tr2.status == DpTrainStatus::Trained && tr2.link.lanes == 2u);
    io.teardown();
    CHECK((hal.regs[pianousbhost::kQmp + pianousbhost::kDpComPhyMode] & 7u) == 1u);
    CHECK(hal.arbiter.refcount() == 1u);
  }

  // 4. Real-world HDMI PCON with EDID 1.3 + CTA-861 extension (non-zero tail quirk) on Pin D (2 lanes HBR2)
  {
    FakeDpSiliconHal hal;
    hal.dpcd[0x001] = 0x14; // HBR2
    hal.dpcd[0x002] = 0x82; // 2 lanes + enhanced framing
    hal.dpcd[0x005] = 0x01; // DFP present
    hal.dpcd[0x200] = 0x01; // sink_count = 1
    // Mutate base EDID to EDID 1.3 (bytes[18]=1, bytes[19]=3) with 1 CTA-861 extension block
    hal.edid.resize(256, 0);
    hal.edid[19] = 3; // EDID 1.3
    hal.edid[126] = 1; // 1 extension
    uint8_t sum0 = 0;
    for (size_t i = 0; i < 127; ++i) sum0 = uint8_t(sum0 + hal.edid[i]);
    hal.edid[127] = uint8_t(0 - sum0);
    // CTA-861 rev 3 extension with SVD VIC 16 (1080p60) + non-zero vendor tail byte (strict rejects, tolerant accepts)
    hal.edid[128] = 0x02;
    hal.edid[129] = 0x03;
    hal.edid[130] = 0x06; // dtdStart = 6
    hal.edid[131] = 0x00;
    hal.edid[132] = 0x41; // Video Data Block len=1
    hal.edid[133] = 0x90; // VIC 16 native
    hal.edid[250] = 0x55; // non-zero trailing vendor quirk byte
    uint8_t sum1 = 0;
    for (size_t i = 128; i < 255; ++i) sum1 = uint8_t(sum1 + hal.edid[i]);
    hal.edid[255] = uint8_t(0 - sum1);

    DpBringupPolicy pol{};
    pol.deferSendVideo = true;
    DpMmioIo<FakeDpSiliconHal> io(hal, pol);
    DpHotplug hpStrict, hpTolerant;
    CHECK(io.prepareAux(2, false));
    // Strict mode rejects EDID 1.3; tolerant runtime mode accepts and trains 2-lane HBR2!
    CHECK(hpStrict.hpd(io, true, false, 2, io.policyMaxRateKhz(), false) == DpHotplugStatus::BadEdid);
    CHECK(io.prepareAux(2, false));
    CHECK(hpTolerant.hpd(io, true, false, 2, io.policyMaxRateKhz(), true) == DpHotplugStatus::Active);
    CHECK(hpTolerant.link().lanes == 2u && hpTolerant.link().rateKhz <= kDpHbr2Khz && hpTolerant.modes().count >= 1u);
    CHECK(hal.regs[kDpLink + kLinkTu] == 63u);
    CHECK((hal.regs[kDpLink + mmio_regs::kLinkValidBoundary] & 0xffffu) == 27u);
    CHECK((hal.regs[kDpLink + mmio_regs::kLinkValidBoundary] >> 16) >= 40u);
    // 1920x1080@60 @ HBR2 2L -> 26.4 valid symbols/TU -> boundary moderation enabled (2x27 + 3x26)/5 = 26.4!
    CHECK((hal.regs[kDpLink + mmio_regs::kLinkValidBoundary2] & 1u) == 1u);
    CHECK(((hal.regs[kDpLink + mmio_regs::kLinkValidBoundary2] >> 1) & 0x7fffu) == 26u);
    CHECK((hal.regs[kDpLink + kLinkLevels] & 0x1fu) == 8u); // 2-lane safe-to-exit level = 8!
    CHECK(hal.regs[kDpLink + mmio_regs::kLinkSwMvid] == 17985u);
    CHECK(hal.regs[kDpLink + mmio_regs::kLinkSwNvid] == 65400u);
    // With deferSendVideo=true, STATE_CTRL stays 0 until DPU INTF0 starts and engageVideoStream() is called!
    CHECK(hal.regs[kDpLink + kLinkStateCtrl] == 0u);
    CHECK(io.engageVideoStream());
    CHECK(hal.regs[kDpLink + kLinkStateCtrl] == mmio_regs::kLinkStateSendVideo);
    io.samplePostStreamDiag();
    CHECK(io.state().postDpcdOk == 1u && io.state().postDpcd[2] == 0x77u && io.state().postDpcd[4] == 0x01u);
    CHECK(io.rearmVideoStream());
    CHECK(io.state().videoReadyOk == 1u && (io.state().lastMlReady & 1u) == 1u);
    CHECK(hal.dpcd[0x600] == 0x01u); // sink woken to D0 before training!
    CHECK(io.state().d0WakeOk == 1u && io.state().lastPatReadyOk == 1u);
    io.teardown();
  }
}

static void testPixel0MndMath()
{
  // 4K60 RB (533250 kHz) widebus -> 266625 kHz from HBR2 VCO_DIV 1350 MHz
  const Pixel0Mnd m = computePixel0Mnd(533250u, 1350000000u, true);
  CHECK(m.valid && m.actualKhz >= 266600u && m.actualKhz <= 266650u);
  // 1080p60 (148500 kHz) widebus -> 74250 kHz from HBR2 VCO_DIV 1350 MHz
  const Pixel0Mnd fhd = computePixel0Mnd(148500u, 1350000000u, true);
  CHECK(fhd.valid && fhd.actualKhz >= 74240u && fhd.actualKhz <= 74260u);
}

int main()
{
  testPixel0MndMath();
  testFullDp4BringupAndHbr3Fallback();
  std::printf("dp_mmio_bringup_host: %u checks, %u failures\n", gChecks, gFailures);
  return gFailures ? 1 : 0;
}
