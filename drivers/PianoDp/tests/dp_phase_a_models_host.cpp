// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Phase A clean-room DP models:
//   - DpEdidQuirks.h (dynamic 97% link payload + dual/single LM width pruning + Y420)
//   - DpHdmiBranch.h (DFP/HDMI branch decode + short-pulse IRQ_HPD decision engine)
//   - DpAudioSdp.h   (Maud/Naud ACR + SDP parity + CTA-861 Audio InfoFrame)
#include "DpEdidQuirks.h"
#include "DpHdmiBranch.h"
#include "DpAudioSdp.h"
#include <cstdio>

static int gFail = 0;
#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
      ++gFail;                                                           \
    }                                                                    \
  } while (0)

int main()
{
  using namespace pianodp;

  // 1. Dynamic bandwidth & LM pruning (Pitfall 7 verification)
  {
    // CTA 4K60 (594 MHz, 14.26 Gbps @ 8bpc)
    const DpTiming uhd60Cta{594000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true, true, false};
    // CVT-RB 4K60 (533.25 MHz, 12.80 Gbps @ 8bpc)
    const DpTiming uhd60Cvt{533250, 3840, 160, 48, 32, 2160, 62, 3, 5, true, false, true, false};
    // 2K60 (241.5 MHz, 5.80 Gbps @ 8bpc)
    const DpTiming qhd60{241500, 2560, 160, 48, 32, 1440, 41, 3, 5, true, false, true, false};
    // 2K144 (~580 MHz, 13.92 Gbps @ 8bpc)
    const DpTiming qhd144{580000, 2560, 160, 48, 32, 1440, 79, 3, 5, true, false, true, false};

    quirks::LinkPolicy def{}; // HBR2 max, 2 LMs, Y420 off
    // 4-lane HBR2 (17.28G, 97% = 16.76G) fits CTA 4K60, CVT 4K60, 2K144
    CHECK(quirks::modeAdmitted(uhd60Cta, {kDpHbr2Khz, 4}, DpPixelFormat::Rgb8, def));
    CHECK(quirks::modeAdmitted(uhd60Cvt, {kDpHbr2Khz, 4}, DpPixelFormat::Rgb8, def));
    CHECK(quirks::modeAdmitted(qhd144, {kDpHbr2Khz, 4}, DpPixelFormat::Rgb8, def));
    // 2-lane HBR2 (8.64G, 97% = 8.38G) MUST reject 4K60 RGB8, MUST admit 2K60 RGB8
    CHECK(!quirks::modeAdmitted(uhd60Cta, {kDpHbr2Khz, 2}, DpPixelFormat::Rgb8, def));
    CHECK(!quirks::modeAdmitted(uhd60Cvt, {kDpHbr2Khz, 2}, DpPixelFormat::Rgb8, def));
    CHECK(quirks::modeAdmitted(qhd60, {kDpHbr2Khz, 2}, DpPixelFormat::Rgb8, def));
    // Single-LM (max 2560px) MUST reject 3840px even on 4-lane HBR2, MUST admit 2560px
    quirks::LinkPolicy oneLm{};
    oneLm.maxLms = 1u;
    CHECK(!quirks::modeAdmitted(uhd60Cta, {kDpHbr2Khz, 4}, DpPixelFormat::Rgb8, oneLm));
    CHECK(quirks::modeAdmitted(qhd144, {kDpHbr2Khz, 4}, DpPixelFormat::Rgb8, oneLm));
    // 2-lane HBR2 WITH opt-in YCbCr 4:2:0 (12 bpp -> 7.13G <= 8.38G) admits 4K60!
    quirks::LinkPolicy y420{};
    y420.allowYcbcr420 = true;
    CHECK(quirks::modeAdmitted(uhd60Cta, {kDpHbr2Khz, 2}, DpPixelFormat::Ycbcr420, y420));
    // HBR3 rejected unless policy allows it
    CHECK(!quirks::modeAdmitted(qhd60, {kDpHbr3Khz, 4}, DpPixelFormat::Rgb8, def));
    quirks::LinkPolicy hbr3{};
    hbr3.maxRateKhz = quirks::kDpSiliconMaxRateKhz;
    CHECK(quirks::modeAdmitted(uhd60Cta, {kDpHbr3Khz, 4}, DpPixelFormat::Rgb8, hbr3));
  }

  // 2. Branch / HDMI dongle & short-pulse IRQ_HPD decision engine
  {
    DpReceiverCaps caps{};
    caps.revision = 0x14;
    caps.downstream = DpDownstreamPort::Tmds;
    caps.downstreamPorts = 1;
    caps.detailedPortCaps = true;
    const uint8_t dfp[4] = {branch::kDfpTypeHdmi, 240u, 0x01u, 0x00u}; // 600 MHz TMDS, 10bpc
    const auto b = branch::decodeBranch(caps, dfp, sizeof dfp);
    CHECK(b.present && b.isHdmiConverter && b.maxTmdsClockKhz == 600000u && b.maxBpc == 10u);

    // Healthy 4-lane link, sink_count=1, no IRQ
    const uint8_t ok[6] = {0x01, 0x00, 0x77, 0x77, 0x01, 0x00};
    auto r = branch::decideIrqHpd(ok, 4, true, 1);
    CHECK(r.linkHealthy && r.action == branch::IrqHpdAction::None);

    // Lost lane 2 symbol lock -> RetrainLink
    const uint8_t lost[6] = {0x01, 0x00, 0x77, 0x73, 0x01, 0x00};
    r = branch::decideIrqHpd(lost, 4, true, 1);
    CHECK(!r.linkHealthy && r.action == branch::IrqHpdAction::RetrainLink);

    // Branch downstream HDMI unplugged (sinkCount 1 -> 0) -> Disconnect
    const uint8_t disc[6] = {0x00, 0x00, 0x77, 0x77, 0x01, 0x00};
    r = branch::decideIrqHpd(disc, 4, true, 1);
    CHECK(r.action == branch::IrqHpdAction::Disconnect);

    // Branch downstream HDMI plugged (sinkCount 0 -> 1) -> ReprobeDownstream
    r = branch::decideIrqHpd(ok, 4, true, 0);
    CHECK(r.action == branch::IrqHpdAction::ReprobeDownstream);
  }

  // 3. Audio SDP ACR + Parity + CTA-861 InfoFrame
  {
    const auto acr = audio::computeAcr(kDpHbr2Khz, 48000u);
    CHECK(acr.valid && acr.naud == 32768u && acr.maud == 1491u); // round(512*48000*32768/540e6) = 1491
    const auto acrRbr = audio::computeAcr(kDpRbrKhz, 48000u);
    CHECK(acrRbr.valid && acrRbr.maud == 4971u);
    CHECK(!audio::computeAcr(999999u, 48000u).valid);

    const auto info = audio::buildAudioInfoFrame({48000u, 2u, 16u});
    CHECK(info.valid && info.header.hb[1] == 0x84u && info.db[0] == 0x01u && info.db[3] == 0x00u);
    CHECK(info.header.pb[0] == 0x00u && info.header.pb[1] == audio::sdpParityByte(0x84u));
  }

  if (gFail) return 1;
  std::printf("dp_phase_a_models_host: all checks passed\n");
  return 0;
}
