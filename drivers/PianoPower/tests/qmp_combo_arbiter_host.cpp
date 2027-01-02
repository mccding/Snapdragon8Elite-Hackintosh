// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host tests for PianoPower QmpComboArbiter (DP4, Pin D DP2+USB3 both orders,
// orientation mismatch refusal, partial & final teardown, keep-usb2=1/0 DIO4485 policy).
#include "QmpComboArbiter.h"
#include <PianoUsbComboLease.h>
#include <cstdio>
#include <map>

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

struct FakeComHal {
  std::map<uint64_t, uint32_t> regs;
  bool clocked = true;
  unsigned swResetWrites = 0;

  bool clockReady() const { return clocked; }
  uint32_t rd(uint64_t pa) const
  {
    auto it = regs.find(pa);
    return it == regs.end() ? 0u : it->second;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    if (pa == kQmpComBase + kDpComSwReset) ++swResetWrites;
    regs[pa] = v;
  }
};

static void testDp4AndKeepUsb2()
{
  QmpComboArbiter arb;
  FakeComHal hal;
  // Default keep-usb2=1 preserves D+/D- (0xf8 / 0x18 normal, 0x78 reverse).
  QmpEntryPlan p = arb.enterDp4(false, true);
  CHECK(p.admitted && p.comAction == QmpComAction::BringUp && p.phyMode == kQmpPhyModeDp4);
  CHECK(p.dioEnable == 0xf8u && p.dioSelect == 0x18u);
  CHECK(arb.applyComEntry(hal, p));
  CHECK(arb.comResetDone() && arb.refcount() == 1u && arb.dpActive());
  // USB3 refused while DP4 active; USB2HOST via UTMI allowed!
  CHECK(!arb.enterUsb3(false, false).admitted);
  CHECK(arb.enterUsb2Host());
  arb.leaveUsb2Host();
  // Clean teardown
  QmpExitPlan ex = arb.leaveDp4(true);
  CHECK(ex.ok && ex.comAction == QmpTeardownAction::PowerDownCom && arb.refcount() == 0u);
  CHECK(arb.applyComTeardown(hal, QmpEntrant::Dp4, ex));
  CHECK((hal.rd(kQmpComBase + kDpComPowerDownCtrl) & kQmpSwPwrdn) == 0u);

  // Opt-out keep-usb2=0 turns off USB switch on DP4 reverse.
  p = arb.enterDp4(true, false);
  CHECK(p.admitted && p.dioEnable == 0xe0u && p.dioSelect == 0x60u);
  CHECK(arb.leaveDp4(true).ok);
}

static void testPinDBothOrders()
{
  // Order 1: DP2 first -> USB3 joins (no SW_RESET pulse on peer join) -> USB3 leaves (DP2 alive) -> DP2 leaves
  {
    QmpComboArbiter arb;
    FakeComHal hal;
    QmpEntryPlan dp = arb.enterDp2(true, true);
    CHECK(dp.admitted && dp.comAction == QmpComAction::BringUp && dp.phyMode == kQmpPhyModePinD);
    CHECK(arb.applyComEntry(hal, dp));
    const unsigned resetsAfterDp = hal.swResetWrites;
    CHECK(resetsAfterDp == 2u); // assert 1 then deassert 0 once
    // Wrong orientation refused
    CHECK(!arb.enterUsb3(false, true).admitted);
    // Matching reverse orientation joins as peer without SW_RESET
    QmpEntryPlan u3 = arb.enterUsb3(true, true);
    CHECK(u3.admitted && u3.comAction == QmpComAction::AttachPeer && u3.refcount == 2u);
    CHECK(arb.applyComEntry(hal, u3));
    CHECK(hal.swResetWrites == resetsAfterDp);
    // USB3 departs -> DepartKeepCom keeps DP2 live
    QmpExitPlan u3x = arb.leaveUsb3(true, true);
    CHECK(u3x.ok && u3x.peerActive && u3x.comAction == QmpTeardownAction::DepartKeepCom);
    CHECK(arb.applyComTeardown(hal, QmpEntrant::Usb3, u3x));
    CHECK((hal.rd(kQmpComBase + kDpComPowerDownCtrl) & kQmpSwPwrdn) == kQmpSwPwrdn);
    CHECK((hal.rd(kQmpComBase + kDpComResetOvrdCtrl) & kQmpOvrdDpMask) == 0u);
    // DP2 departs -> PowerDownCom
    QmpExitPlan dpx = arb.leaveDp2(true);
    CHECK(dpx.ok && !dpx.peerActive && dpx.comAction == QmpTeardownAction::PowerDownCom);
    CHECK(arb.applyComTeardown(hal, QmpEntrant::Dp2, dpx));
    CHECK(arb.refcount() == 0u);
  }
  // Order 2: USB3 enters first in 0x1 -> DP2 upgrades 0x1 -> 0x3 without SW_RESET
  {
    QmpComboArbiter arb;
    FakeComHal hal;
    QmpEntryPlan u3 = arb.enterUsb3(false, false);
    CHECK(u3.admitted && u3.phyMode == kQmpPhyModeUsb3 && arb.applyComEntry(hal, u3));
    const unsigned resetsAfterU3 = hal.swResetWrites;
    QmpEntryPlan dp = arb.enterDp2(false, true);
    CHECK(dp.admitted && dp.comAction == QmpComAction::UpgradeUsb3ToPinD && dp.refcount == 2u);
    CHECK(arb.applyComEntry(hal, dp));
    CHECK(hal.swResetWrites == resetsAfterU3);
    CHECK((hal.rd(kQmpComBase + kDpComPhyModeCtrl) & kQmpPhyModeMask) == kQmpPhyModePinD);
    CHECK(arb.leaveDp2(true).comAction == QmpTeardownAction::DepartKeepCom);
    CHECK(arb.leaveUsb3(false, true).comAction == QmpTeardownAction::PowerDownCom);
  }
}

int main()
{
  static_assert(PIANO_QMP_LEASE_DP == qmplease::kDp);
  static_assert(PIANO_QMP_LEASE_PIN_D == qmplease::kPinD);
  static_assert(PIANO_QMP_LEASE_COM_USB3 == qmplease::kComUsb3);
  testDp4AndKeepUsb2();
  testPinDBothOrders();
  std::printf("qmp_combo_arbiter_host: %u checks, %u failures\n", gChecks, gFailures);
  return gFailures ? 1 : 0;
}
