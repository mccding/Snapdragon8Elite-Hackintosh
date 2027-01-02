// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host tests for Phase D:
//   - UsbcDrSwapBroker Gate #7 (dpLeaseActive == true refuses DR-Swap cleanly with DrSwapReason::DpActive)
//   - XhciHost qmpJoinPinD (normal & reverse join preserving DP2, zero SW_RESET/BCR/DP_PHY writes,
//     orientation conflict refusal with 0 stores, PCS timeout fallback to UTMI keeping DP2 live,
//     and qmpParkUsb3KeepDp partial teardown keeping DP_COM powered & DP2 untouched).
#include "UsbcDrSwapBroker.h"
#include "XhciHost.h"
#include <cstdio>
#include <map>
#include <utility>
#include <vector>

using namespace pianousbhost;
using namespace pianousbc;

static unsigned gChecks = 0, gFailures = 0;
#define CHECK(expr)                                                                  \
  do {                                                                               \
    ++gChecks;                                                                       \
    if (!(expr)) {                                                                   \
      ++gFailures;                                                                   \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);           \
    }                                                                                \
  } while (0)

struct FakePinDHal {
  std::map<uint64_t, uint32_t> regs;
  std::vector<std::pair<uint64_t, uint32_t>> log;
  bool pcsStuck = false;
  unsigned pcsPolls = 0;

  static FakePinDHal withLiveDp2(bool rev)
  {
    FakePinDHal h;
    h.regs[pianohw::kQscratch + pianohw::kQsGeneralCfg] =
        pianohw::kQsPipeUtmiClkSel | pianohw::kQsPipe3PhystatusSw;
    h.regs[kQmp + kDpComPowerDown] = 1u;
    h.regs[kQmp + kDpComPhyMode] = kPhyModeDp;
    h.regs[kQmp + kDpComTypec] = kTypecPortSelectMux | (rev ? kTypecPortSelectVal : 0u);
    h.regs[kQmp + kDpComResetOvrd] = 0x0cu; // USB3 held in reset, DP active
    h.regs[kQmp + kDpPhy + kDpPhyPdCtl] = 0x7fu;
    h.regs[kQmp + kDpPhy + kDpPhyMode] = rev ? 0x4cu : 0x5cu;
    h.regs[kQmp + kPcs + kPcsStatus1] = kPcsPhyStatus;
    return h;
  }

  bool glueClocked() const { return true; }
  void delayUs(uint32_t) {}
  void sleepMs(uint32_t) {}

  uint32_t rd(uint64_t pa)
  {
    if (pa == kQmp + kPcs + kPcsStatus1) {
      ++pcsPolls;
      if (!pcsStuck && pcsPolls >= 2) return regs[pa] & ~kPcsPhyStatus;
    }
    auto it = regs.find(pa);
    return it == regs.end() ? 0u : it->second;
  }

  void wr(uint64_t pa, uint32_t v)
  {
    log.emplace_back(pa, v);
    regs[pa] = v;
  }

  unsigned storesIn(uint64_t lo, uint64_t hi) const
  {
    unsigned n = 0;
    for (const auto &e : log)
      if (e.first >= lo && e.first < hi) ++n;
    return n;
  }
};

static void testDrSwapGate7()
{
  UsbcDrSwapBroker broker(0);
  DrSwapInputs in{};
  in.nowMs = 1000;
  in.ucsiReady = true;
  in.bootStrict = true;
  in.bootHost = true;
  in.bootDrSwap = true;
  in.plan.epoch = 1;
  in.plan.generation = 1;
  in.plan.valid = 1;
  in.plan.connected = 1;
  in.plan.power = 2;   // sink
  in.plan.partner = 1; // DFP dock
  in.plan.data = 2;    // UFP

  // Gate #7: DP lease active -> MUST refuse DR-Swap!
  in.dpLeaseActive = true;
  DrSwapCommand cmd = broker.step(in);
  CHECK(!cmd.emit && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::DpActive);

  // Once DP lease drops -> eligible to emit SET_UOR.
  in.dpLeaseActive = false;
  in.nowMs = 2000;
  cmd = broker.step(in);
  CHECK(cmd.emit && broker.state() == DrSwapState::InFlight);

  // If DP activates while SET_UOR is in-flight -> immediately cancels!
  in.dpLeaseActive = true;
  in.nowMs = 2100;
  cmd = broker.step(in);
  CHECK(cmd.cancel && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::DpActive);
}

static void testPinDJoinAndPark()
{
  // Normal & reverse Pin D join + park keeping DP2 live
  for (bool rev : {false, true}) {
    FakePinDHal h = FakePinDHal::withLiveDp2(rev);
    const QmpPinDJoinResult r = qmpJoinPinD(h, rev);
    CHECK(r.ok && r.dp2Preserved && !r.orientationConflict && r.afterMode == 3u);
    CHECK(h.storesIn(kQmp + kDpComSwReset, kQmp + kDpComSwReset + 4) == 0);
    CHECK(h.storesIn(kQmp + kDpPhy, kQmp + kDpPhy + 0x100) == 0);
    CHECK(h.storesIn(pianohw::kGcc + kGccUsb3DpPhyPrimBcr, pianohw::kGcc + kGccUsb3DpPhyPrimBcr + 4) == 0);
    CHECK(h.regs[kQmp + kDpPhy + kDpPhyPdCtl] == 0x7fu);

    h.log.clear();
    CHECK(qmpParkUsb3KeepDp(h));
    CHECK(h.regs[kQmp + kDpComPhyMode] == kPhyModeDp);
    CHECK(h.regs[kQmp + kDpComPowerDown] == 1u);
    CHECK((h.regs[kQmp + kDpComResetOvrd] & 0x03u) == 0u); // DP reset NEVER asserted!
    CHECK(h.storesIn(kQmp + kDpPhy, kQmp + kDpPhy + 0x100) == 0);
  }

  // Orientation conflict -> 0 stores, DP2 preserved!
  {
    FakePinDHal h = FakePinDHal::withLiveDp2(false);
    const QmpPinDJoinResult r = qmpJoinPinD(h, true);
    CHECK(!r.ok && r.orientationConflict && r.dp2Preserved && h.log.empty());
  }

  // PCS timeout -> fallback to UTMI keeping DP2 alive (mode 0x2)!
  {
    FakePinDHal h = FakePinDHal::withLiveDp2(true);
    h.pcsStuck = true;
    const QmpPinDJoinResult r = qmpJoinPinD(h, true, nullptr, 150);
    CHECK(!r.ok && r.fallbackUtmi && r.dp2Preserved && r.afterMode == kPhyModeDp);
    CHECK(h.regs[kQmp + kDpComPowerDown] == 1u);
    CHECK(h.storesIn(kQmp + kDpPhy, kQmp + kDpPhy + 0x100) == 0);
  }
}

int main()
{
  testDrSwapGate7();
  testPinDJoinAndPark();
  std::printf("pind_drswap_host: %u checks, %u failures\n", gChecks, gFailures);
  return gFailures ? 1 : 0;
}
