// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for AWDL Phase 2B HWDP dual-peer (Anchor BSS + TDLS) NATIVE_WIFI lifecycle (WifiAwdlEngine.h):
//   1. Full WCN7860 vdev_start_delay dual-peer bringup (ch 149 -> 5775 MHz, ch 44 -> 5210 MHz):
//        VDEV_CREATE -> settle -> TX/RX_NATIVE_WIFI -> NSS -> PS params + PS_OFF -> ROAM_OFF -> BMISS_MAX ->
//        ANCHOR_PEER_CREATE(kPianoAwdlBssid) -> wait PEER_MAP -> VDEV_START -> wait START_RESP -> VDEV_UP ->
//        TDLS_PEER_CREATE(peerMac) -> wait PEER_MAP -> DEFAULT_ROUTING -> 17x REO_SETUP -> PEER_ASSOC -> wait CONF -> AUTHORIZE -> ACTIVE
//   2. Pitfall 2 guard: shouldAdvertiseVht80() true ONLY while kActive && activeBwMhz >= 80
//   3. radioReady==false & staBusy==true strictly defer vdev 3 creation
//   4. Strict dual-peer teardown barrier order:
//        DrainTx (inFlightTcl==0) -> ReoLocal -> VDEV_DOWN -> PEER_DELETE(data) -> WaitPeerDel ->
//        PEER_DELETE(anchor) -> WaitAnchorDel -> VDEV_STOP -> WaitStopped -> VDEV_DELETE -> WaitVdevDel -> Idle
//   5. Symmetric staPsSuspendCount == staPsRestoreCount across 5 S2Idle / peer-loss cycles
#include "WifiAwdlEngine.h"
#include "WifiBa.h"
#include "WifiSta.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

using namespace pianowifi;
using namespace pianowifi::awdl;

static int gChecks = 0;
static int gFailures = 0;

#define CHECK(expr)                                                                       \
  do {                                                                                    \
    ++gChecks;                                                                            \
    if (!(expr)) {                                                                        \
      ++gFailures;                                                                        \
      std::printf("awdl_hwdp_lifecycle_host FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);\
    }                                                                                     \
  } while (0)

static const uint8_t kSelfMac[6] = {0x02u, 0xaau, 0xbbu, 0xccu, 0xddu, 0x01u};
static const uint8_t kPeerMac[6] = {0x02u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u};

static uint32_t driveBringup(AwdlHwdpEngine &eng, uint32_t freqMhz, uint64_t &nowMs,
                             std::vector<HwdpOp> &opsOut)
{
  uint8_t wmiBuf[2048];
  uint32_t builtCount = 0u;
  for (int iter = 0; iter < 100 && !eng.isActive(); ++iter) {
    AwdlHwdpEngine::StepContext ctx;
    ctx.wantActive = true;
    ctx.radioReady = true;
    ctx.peerMapped = (eng.state == HwdpState::kWaitAnchorMap || eng.state == HwdpState::kWaitPeerMap);
    ctx.peerMac = kPeerMac;
    ctx.peerSupportsVht80 = true;
    ctx.peerNss = 2u;
    ctx.targetFreqMhz = freqMhz;
    ctx.nowMs = nowMs;

    CHECK(!eng.shouldAdvertiseVht80());  // Pitfall 2: never advertise before kActive
    const HwdpOp op = eng.step(ctx);
    if (op != HwdpOp::kNone) {
      opsOut.push_back(op);
      WmiWriter w;
      const uint32_t wn = eng.buildWmi(op, w, wmiBuf, sizeof(wmiBuf), kWmiPdevIdSoc, 2u, 0x20000000ull);
      CHECK(wn > 0u);
      ++builtCount;
      eng.onOpDone(op, true, nowMs);
    } else if (eng.state == HwdpState::kWaitStartResp) {
      CHECK(eng.onVdevStartResp(kAwdlHwdpVdevId, kWmiVdevStartOk, nowMs));
    } else if (eng.state == HwdpState::kWaitAnchorAssocConf || eng.state == HwdpState::kWaitPeerAssocConf) {
      CHECK(eng.onPeerAssocConf(kAwdlHwdpVdevId, nowMs));
    }
    nowMs += 10u;
  }
  return builtCount;
}

static void driveTeardown(AwdlHwdpEngine &eng, uint64_t &nowMs, bool simulateInFlightTx,
                          std::vector<HwdpOp> &opsOut)
{
  uint8_t wmiBuf[2048];
  uint32_t inFlight = simulateInFlightTx ? 3u : 0u;
  for (int iter = 0; iter < 80 && !eng.isIdle(); ++iter) {
    AwdlHwdpEngine::StepContext ctx;
    ctx.wantActive = false;
    ctx.urgentStop = true;
    ctx.inFlightTcl = inFlight;
    ctx.nowMs = nowMs;

    const HwdpOp op = eng.step(ctx);
    if (inFlight > 0u) {
      CHECK(eng.state == HwdpState::kTeardownDrainTx);
      CHECK(op == HwdpOp::kNone);
      --inFlight;
      nowMs += 2u;
      continue;
    }
    if (op != HwdpOp::kNone) {
      opsOut.push_back(op);
      if (op != HwdpOp::kTeardownReoLocal) {
        WmiWriter w;
        const uint32_t wn = eng.buildWmi(op, w, wmiBuf, sizeof(wmiBuf), kWmiPdevIdSoc, 2u, 0u);
        CHECK(wn > 0u);
      }
      eng.onOpDone(op, true, nowMs);
    } else if (eng.state == HwdpState::kTeardownWaitPeerDel || eng.state == HwdpState::kTeardownWaitAnchorDel) {
      CHECK(eng.onPeerDeleteResp(kAwdlHwdpVdevId, nowMs));
    } else if (eng.state == HwdpState::kTeardownWaitStopped) {
      CHECK(eng.onVdevStopped(kAwdlHwdpVdevId, nowMs));
    } else if (eng.state == HwdpState::kTeardownWaitVdevDel) {
      CHECK(eng.onVdevDeleteResp(kAwdlHwdpVdevId, nowMs));
    }
    nowMs += 5u;
  }
}

static void testBringupAndStrictTeardownOrder()
{
  CHECK(awdlVht80CenterFreq(5745u, 80u) == 5775u);
  CHECK(awdlVht80CenterFreq(5220u, 80u) == 5210u);
  CHECK(awdlVht80CenterFreq(5745u, 20u) == 5745u);

  AwdlHwdpEngine eng;
  eng.reset();
  std::memcpy(eng.selfMac, kSelfMac, 6u);
  eng.enabled = true;
  eng.reqBwMhz = 80u;

  uint64_t nowMs = 1000u;

  // staBusy deferral
  {
    AwdlHwdpEngine::StepContext ctx;
    ctx.wantActive = true;
    ctx.staBusy = true;
    ctx.peerMac = kPeerMac;
    ctx.targetFreqMhz = 5745u;
    ctx.nowMs = nowMs;
    CHECK(eng.step(ctx) == HwdpOp::kNone);
    CHECK(eng.isIdle());
    CHECK(!eng.staPsSuspended);
  }

  // radioReady==false deferral
  {
    AwdlHwdpEngine::StepContext ctx;
    ctx.wantActive = true;
    ctx.radioReady = false;
    ctx.peerMac = kPeerMac;
    ctx.targetFreqMhz = 5745u;
    ctx.nowMs = nowMs;
    CHECK(eng.step(ctx) == HwdpOp::kNone);
    CHECK(eng.isIdle());
    CHECK(!eng.staPsSuspended);
  }

  // Full dual-peer NATIVE_WIFI bringup on ch 149 (5745 MHz -> center 5775 MHz)
  std::vector<HwdpOp> upOps;
  const uint32_t nBuilt = driveBringup(eng, 5745u, nowMs, upOps);
  CHECK(eng.isActive());
  CHECK(nBuilt == 30u + kStaTids);  // 22 base + BA_MODE(Auto) + 4 VDEV tuning + 3 PEER VHT80 tuning + 17 TID REO = 47 WMI cmds (no AMPDU_PER_AC/PEER_AMPDU)
  CHECK(eng.activeFreqMhz == 5745u && eng.activeCenterFreqMhz == 5775u && eng.activeBwMhz == 80u);
  CHECK(eng.beaconIntervalTu() == 100u);
  CHECK(eng.shouldAdvertiseVht80());
  CHECK(eng.isPeerReady(kPeerMac));
  CHECK(eng.staPsSuspended && eng.staPsSuspendCount == 1u && eng.staPsRestoreCount == 0u);

  // Verify BA_MODE builds kWmiBaModeAuto (0) and AggrTrigEventEnable builds 0 (matching WifiSta.h)
  {
    WmiWriter w;
    uint8_t wb[128] = {};
    const uint32_t baLen = eng.buildWmi(HwdpOp::kSendSetBaMode, w, wb, sizeof(wb), kWmiPdevIdSoc, 2u, 0u);
    CHECK(baLen > 0u);
    uint32_t sz = 0u;
    const uint8_t *tlv = wmiFind(wb + 4u, baLen - 4u, kWmiTagVdevSetParamCmd, &sz);
    CHECK(tlv && sz >= 12u && wmiGet(tlv, 0u) == kAwdlHwdpVdevId &&
          wmiGet(tlv, 1u) == kWmiVdevParamBaMode && wmiGet(tlv, 2u) == kWmiBaModeAuto);
    const uint32_t agLen = eng.buildWmi(HwdpOp::kSendSetSlotTime, w, wb, sizeof(wb), kWmiPdevIdSoc, 2u, 0u);
    CHECK(agLen > 0u);
    tlv = wmiFind(wb + 4u, agLen - 4u, kWmiTagVdevSetParamCmd, &sz);
    CHECK(tlv && sz >= 12u && wmiGet(tlv, 0u) == kAwdlHwdpVdevId &&
          wmiGet(tlv, 1u) == kWmiVdevParamAggrTrigEventEnable && wmiGet(tlv, 2u) == 0u);
  }

  // Verify exact dual-peer NATIVE_WIFI ordering (and ensure AMPDU_PER_AC / PEER_AMPDU are NEVER sent):
  //   PS_OFF -> BMISS(4x) -> BA_MODE -> VDEV_TUNING -> ANCHOR_CREATE -> ANCHOR_ROUTING -> VDEV_START -> VDEV_UP ->
  //   TDLS_CREATE -> ROUTING -> 17x REO -> ASSOC -> PEER_CHWIDTH -> AUTHORIZE
  int idxPs = -1, idxBmissEarly = -1, idxBaMode = -1, idxAnchor = -1, idxAnchorRoute = -1, idxStart = -1, idxUp = -1;
  int idxTdls = -1, idxRoute = -1, idxReoFirst = -1, idxReoLast = -1, idxAssoc = -1, idxPeerChw = -1, idxAuth = -1;
  bool sawBadAmpdu = false;
  int reoCount = 0;
  for (int i = 0; i < int(upOps.size()); ++i) {
    if (upOps[i] == HwdpOp::kSendSetPsOff) idxPs = i;
    if (upOps[i] == HwdpOp::kSendSetEarlyRxBmiss) idxBmissEarly = i;
    if (upOps[i] == HwdpOp::kSendSetBaMode) idxBaMode = i;
    if (upOps[i] == HwdpOp::kSendSetAmpduPerAc || upOps[i] == HwdpOp::kSendSetPeerAmpdu) sawBadAmpdu = true;
    if (upOps[i] == HwdpOp::kSendAnchorPeerCreate) idxAnchor = i;
    if (upOps[i] == HwdpOp::kSendAnchorRouting) idxAnchorRoute = i;
    if (upOps[i] == HwdpOp::kSendVdevStart) idxStart = i;
    if (upOps[i] == HwdpOp::kSendVdevUp) idxUp = i;
    if (upOps[i] == HwdpOp::kSendPeerCreateTdls) idxTdls = i;
    if (upOps[i] == HwdpOp::kSendPeerRouting) idxRoute = i;
    if (upOps[i] == HwdpOp::kSendSetupReo) {
      if (idxReoFirst < 0) idxReoFirst = i;
      idxReoLast = i;
      ++reoCount;
    }
    if (upOps[i] == HwdpOp::kSendPeerAssoc) idxAssoc = i;
    if (upOps[i] == HwdpOp::kSendSetPeerChwidth) idxPeerChw = i;
    if (upOps[i] == HwdpOp::kSendPeerAuthorize) idxAuth = i;
  }
  CHECK(!sawBadAmpdu);
  CHECK(reoCount == int(kStaTids));
  CHECK(idxPs >= 0 && idxBmissEarly > idxPs && idxBaMode > idxBmissEarly && idxAnchor > idxBaMode &&
        idxAnchorRoute > idxAnchor && idxStart > idxAnchorRoute && idxUp > idxStart && idxTdls > idxUp &&
        idxRoute > idxTdls && idxReoFirst > idxRoute && idxAssoc > idxReoLast && idxPeerChw > idxAssoc &&
        idxAuth > idxPeerChw);

  // Strict dual-peer teardown barrier order with active in-flight TCL frames
  std::vector<HwdpOp> downOps;
  driveTeardown(eng, nowMs, true, downOps);
  CHECK(eng.isIdle());
  CHECK(!eng.shouldAdvertiseVht80());
  CHECK(!eng.staPsSuspended && eng.staPsSuspendCount == 1u && eng.staPsRestoreCount == 1u);

  const std::vector<HwdpOp> expectedDown = {
      HwdpOp::kTeardownReoLocal,
      HwdpOp::kSendVdevDown,
      HwdpOp::kSendPeerDelete,
      HwdpOp::kSendAnchorDelete,
      HwdpOp::kSendVdevStop,
      HwdpOp::kSendVdevDelete,
  };
  CHECK(downOps == expectedDown);
}

static void testFiveSleepWakeCyclesAndCh44()
{
  AwdlHwdpEngine eng;
  eng.reset();
  std::memcpy(eng.selfMac, kSelfMac, 6u);
  eng.enabled = true;
  eng.reqBwMhz = 80u;

  uint64_t nowMs = 5000u;
  for (uint32_t cycle = 0u; cycle < 5u; ++cycle) {
    const uint32_t freq = (cycle % 2u == 0u) ? 5745u : 5220u;
    std::vector<HwdpOp> upOps;
    driveBringup(eng, freq, nowMs, upOps);
    CHECK(eng.isActive());
    CHECK(eng.activeCenterFreqMhz == ((freq == 5745u) ? 5775u : 5210u));
    CHECK(eng.staPsSuspended);

    std::vector<HwdpOp> downOps;
    driveTeardown(eng, nowMs, false, downOps);
    CHECK(eng.isIdle());
    CHECK(!eng.staPsSuspended);
    CHECK(eng.staPsSuspendCount == cycle + 1u);
    CHECK(eng.staPsRestoreCount == cycle + 1u);
    nowMs += kAwdlHwdpBringupCooldownMs;
  }
}

static void testInPlaceChannelSwitchToCh36()
{
  AwdlHwdpEngine eng;
  eng.reset();
  std::memcpy(eng.selfMac, kSelfMac, 6u);
  eng.enabled = true;
  eng.reqBwMhz = 80u;

  uint64_t nowMs = 10000u;
  std::vector<HwdpOp> upOps;
  driveBringup(eng, 5745u, nowMs, upOps);
  CHECK(eng.isActive() && eng.activeFreqMhz == 5745u && eng.activeCenterFreqMhz == 5775u && eng.activeBwMhz == 80u);

  // Switch from social ch 149 (5745) -> peer data ch 36 (5180, VHT80 center 5210) via safe Pitfall #1 full teardown
  // (PEER_DELETE -> ANCHOR_DELETE -> VDEV_STOP -> VDEV_DELETE) followed by fresh bringup (zero FW assert).
  nowMs += 600u;
  std::vector<HwdpOp> swOps;
  for (int guard = 0; guard < 120 && !eng.isIdle(); ++guard) {
    AwdlHwdpEngine::StepContext ctx;
    ctx.wantActive = true;
    ctx.peerMac = kPeerMac;
    ctx.targetFreqMhz = 5180u;
    ctx.nowMs = nowMs;
    const HwdpOp op = eng.step(ctx);
    if (op != HwdpOp::kNone) {
      swOps.push_back(op);
      eng.onOpDone(op, true, nowMs);
      if (op == HwdpOp::kSendPeerDelete || op == HwdpOp::kSendAnchorDelete) eng.onPeerDeleteResp(kAwdlHwdpVdevId, nowMs);
      if (op == HwdpOp::kSendVdevStop) eng.onVdevStopped(kAwdlHwdpVdevId, nowMs);
      if (op == HwdpOp::kSendVdevDelete) eng.onVdevDeleteResp(kAwdlHwdpVdevId, nowMs);
    }
    nowMs += 5u;
  }
  CHECK(eng.isIdle());
  CHECK(eng.chSwitches == 1u);
  const std::vector<HwdpOp> expectedSwDown = {
      HwdpOp::kTeardownReoLocal,
      HwdpOp::kSendVdevDown,
      HwdpOp::kSendPeerDelete,
      HwdpOp::kSendAnchorDelete,
      HwdpOp::kSendVdevStop,
      HwdpOp::kSendVdevDelete,
  };
  CHECK(swOps == expectedSwDown);

  std::vector<HwdpOp> up5180;
  driveBringup(eng, 5180u, nowMs, up5180);
  CHECK(eng.isActive());
  CHECK(eng.activeFreqMhz == 5180u && eng.activeCenterFreqMhz == 5210u && eng.activeBwMhz == 80u);
  CHECK(eng.chSwitches == 1u);

  std::vector<HwdpOp> downOps;
  driveTeardown(eng, nowMs, false, downOps);
  CHECK(eng.isIdle());
}

static void testBaDrainRetryPreservesAddbaRequest()
{
  AwdlBaManager ba;
  ba.reset();
  uint8_t req[kBaAddbaFrameBytes] = {};
  (void)AwdlBaManager::buildAddbaAction(req, kSelfMac, kPeerMac, kPianoAwdlBssid, kBaActReq,
                                        5u, 0u, 0u, 64u, 100u, 9u);
  uint64_t holdUntil = 0u;
  CHECK(ba.enqueueRxFrame(req, sizeof(req), 20000u, holdUntil));
  CHECK(ba.rxCount == 1u);

  uint16_t seq = 1u;
  uint32_t reoCalls = 0u;
  uint32_t txAttempts = 0u;
  // Turn 1: setupReo succeeds, txMgmt transiently fails (WMI credit busy) -> ADDBA Request MUST stay queued
  ba.drainRxEvents(
      20010u, true, seq, kSelfMac,
      [&](const uint8_t *sa) { return ba.ensurePeer(sa, true, 2u); },
      [&](const uint8_t *, uint8_t, uint16_t, uint16_t) { ++reoCalls; return true; },
      [&](const uint8_t *, uint32_t) { ++txAttempts; return false; });
  CHECK(ba.reqRx == 1u && ba.respTx == 0u && ba.baRxOkCount() == 0u);
  CHECK(ba.rxCount == 1u && reoCalls == 1u && txAttempts == 1u);

  // Turn 2: txMgmt succeeds -> does NOT duplicate setupReo or reqRx, pops queue, marks baRxOk=1
  ba.drainRxEvents(
      20011u, true, seq, kSelfMac,
      [&](const uint8_t *sa) { return ba.ensurePeer(sa, true, 2u); },
      [&](const uint8_t *, uint8_t, uint16_t, uint16_t) { ++reoCalls; return true; },
      [&](const uint8_t *, uint32_t) { ++txAttempts; return true; });
  CHECK(ba.reqRx == 1u && ba.respTx == 1u && ba.baRxOkCount() == 1u);
  CHECK(ba.rxCount == 0u && reoCalls == 1u && txAttempts == 2u);

  // Teardown must reset peer BA state so subsequent vdev 3 bringups never keep stale baRxOk=1.
  ba.resetPeersOnly();
  CHECK(ba.baRxOkCount() == 0u && ba.baTxOkCount() == 0u && ba.activePeerCount() == 0u);
  CHECK(ba.reqRx == 1u && ba.respTx == 1u);
}

static void testHttActionOnlyModeAndMonitorTransitions()
{
  uint8_t stockBuf[kHttRxSelectionWords * 4u] = {};
  uint8_t actBuf[kHttRxSelectionWords * 4u] = {};
  uint8_t fullBuf[kHttRxSelectionWords * 4u] = {};
  const uint32_t nStock = httBuildRxSelection(stockBuf, sizeof(stockBuf), 0u);
  const uint32_t nAct = buildAwdlRxSelectionHostBuf(actBuf, sizeof(actBuf), 0u, true, true);
  const uint32_t nFull = buildAwdlRxSelectionHostBuf(fullBuf, sizeof(fullBuf), 0u, true, false);
  CHECK(nStock == kHttRxSelectionWords * 4u && nAct == nStock && nFull == nStock);
  // ACTION-ONLY (default MO-only): flags1=0x4800 (NEVER BIT 9 FP_MGMT_ACTION), info2=LogMgmt only, flags3 == stock
  CHECK(dpdetail::get32(actBuf + 4u * 3u) == kHttRxSelFlags1ActionMoOnly);
  CHECK((dpdetail::get32(actBuf + 4u * 3u) & (1u << 9u)) == 0u);
  CHECK(dpdetail::get32(actBuf + 4u * 5u) == dpdetail::get32(stockBuf + 4u * 5u));
  CHECK((dpdetail::get32(actBuf + 4u * 5u) & kHttRxSelFlags3MoData) == 0u);
  CHECK(dpdetail::get32(actBuf + 4u * kHttSelWordInfo2) == kHttRxSelInfo2LogMgmt);
  // FULL AWDL (ROC): flags1=0x4800 (MO-only), flags3 includes MO_DATA and info2 includes LogMgmtData
  CHECK(dpdetail::get32(fullBuf + 4u * 3u) == kHttRxSelFlags1ActionMoOnly);
  CHECK((dpdetail::get32(fullBuf + 4u * 3u) & (1u << 9u)) == 0u);
  CHECK((dpdetail::get32(fullBuf + 4u * 5u) & kHttRxSelFlags3MoData) == kHttRxSelFlags3MoData);
  CHECK(dpdetail::get32(fullBuf + 4u * kHttSelWordInfo2) == kHttRxSelInfo2LogMgmtData);

  // MonStatus ACTION-ONLY also excludes MO_DATA and never sets BIT 9; reset keeps kHttRxSelRxMon cleanly
  uint8_t monAct[kHttRxSelectionWords * 4u] = {};
  uint8_t monOff[kHttRxSelectionWords * 4u] = {};
  CHECK(buildAwdlRxSelectionMonStatus(monAct, sizeof(monAct), 0u, true, true) == sizeof(monAct));
  CHECK(dpdetail::get32(monAct + 4u * 3u) == kHttRxSelFlags1ActionMoOnly);
  CHECK((dpdetail::get32(monAct + 4u * 3u) & (1u << 9u)) == 0u);
  CHECK(dpdetail::get32(monAct + 4u * 5u) == 0u);
  CHECK(dpdetail::get32(monAct + 4u * kHttSelWordInfo2) == kHttRxSelInfo2LogMgmt);
  CHECK(buildAwdlRxSelectionMonStatus(monOff, sizeof(monOff), 0u, false, false) == sizeof(monOff));
  CHECK((dpdetail::get32(monOff + 0u) & kHttRxSelRxMon) == kHttRxSelRxMon);
  CHECK(dpdetail::get32(monOff + 4u * 3u) == 0u && dpdetail::get32(monOff + 4u * 5u) == 0u);

  // MonitorVdevEngine skipVdev transitions: kOff -> kActive(actionOnly=true) -> kActive(actionOnly=false) -> kOff
  MonitorVdevEngine mon;
  mon.reset();
  mon.skipVdev = true;
  uint64_t nowMs = 30000u;
  for (int i = 0; i < 10 && mon.state != MonState::kActive; ++i) {
    const auto act = mon.step(true, false, 5745u, nowMs, true);
    CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendHttCfg);
    CHECK(act.enableAwdl && act.actionOnly);
    mon.onCommandSent(act, nowMs);
    nowMs += 1u;
  }
  CHECK(mon.state == MonState::kActive && mon.actionOnly && mon.ownsErrDst());

  // Switching from actionOnly=true to actionOnly=false reconfigures in place without teardown
  const auto swAct = mon.step(true, false, 5745u, nowMs, false);
  CHECK(swAct.kind == MonitorVdevEngine::Action::Kind::kSendHttCfg && swAct.enableAwdl && !swAct.actionOnly);
  mon.onCommandSent(swAct, nowMs);
  for (int i = 0; i < 10 && mon.state != MonState::kActive; ++i) {
    const auto a = mon.step(true, false, 5745u, nowMs, false);
    if (a.kind != MonitorVdevEngine::Action::Kind::kNone) {
      CHECK(a.enableAwdl && !a.actionOnly);
      mon.onCommandSent(a, nowMs);
    }
    nowMs += 1u;
  }
  CHECK(mon.state == MonState::kActive && !mon.actionOnly && mon.ownsErrDst());

  // Restoring to kOff clears actionOnly and errDst ownership
  for (int i = 0; i < 10 && mon.state != MonState::kOff; ++i) {
    const auto a = mon.step(false, true, 5745u, nowMs, false);
    if (a.kind != MonitorVdevEngine::Action::Kind::kNone) {
      CHECK(!a.enableAwdl && !a.actionOnly);
      mon.onCommandSent(a, nowMs);
    }
    nowMs += 1u;
  }
  CHECK(mon.state == MonState::kOff && !mon.ownsErrDst());
}

static void testAddbaTeardownBarriersAndUnmapRecovery()
{
  uint8_t wmiBuf[256] = {};

  // Verify assocBuildAddbaSend (WMI_ADDBA_SEND_CMDID 0x08002, tag 0x0a1, 5 words)
  {
    WmiWriter w;
    const uint32_t len = assocBuildAddbaSend(w, wmiBuf, sizeof(wmiBuf), kAwdlHwdpVdevId, kPeerMac, 0u, 64u);
    CHECK(len == 4u + 4u + 5u * 4u);
    CHECK(wmiGet(wmiBuf, 0u) == kWmiCmdAddbaSend);
    uint32_t sz = 0u;
    const uint8_t *cmd = wmiFind(wmiBuf + 4u, len - 4u, kWmiTagAddbaSendCmd, &sz);
    CHECK(cmd && sz == 5u * 4u && wmiGet(cmd, 0u) == kAwdlHwdpVdevId && wmiGet(cmd, 4u) == 64u);
  }

  // Verify IEEE 802.3 length-framed AWDL encap (len <= 1500 = 0x05dc for awdl0 MTU 1484).
  {
    uint8_t eth[14u + 1484u] = {};
    std::memcpy(eth + 0u, kPeerMac, 6u);
    std::memcpy(eth + 6u, kSelfMac, 6u);
    eth[12] = 0x86u;
    eth[13] = 0xddu;
    eth[14] = 0x60u;
    eth[14u + 1483u] = 0x5au;
    uint8_t out[1600] = {};
    const uint32_t n = encapEthToAwdl8023(eth, sizeof(eth), kSelfMac, 0x0123u, out, sizeof(out));
    CHECK(n == 14u + 1500u);
    CHECK(out[12] == 0x05u && out[13] == 0xdcu);
    CHECK(out[14] == 0xaau && out[15] == 0xaau && out[16] == 0x03u && out[19] == 0xf2u && out[20] == 0x08u);
    CHECK(out[22] == 0x03u && out[23] == 0x04u && out[24] == 0x23u && out[25] == 0x01u);
    CHECK(out[28] == 0x86u && out[29] == 0xddu && out[30] == 0x60u && out[30u + 1483u] == 0x5au);
  }

  // Verify HTT_T2H_PEER_UNMAP2 zero-MAC recovery invalidates prior PEER_MAP2 by peerId
  {
    HttRx rx;
    renew(rx);
    uint8_t mapMsg[16] = {};
    httdetail::put32(mapMsg + 0u, kHttT2hPeerMap2 | (kAwdlHwdpVdevId << 8u) | (14u << 16u));
    for (unsigned i = 0; i < 4; ++i) mapMsg[4u + i] = kPeerMac[i];
    mapMsg[8] = kPeerMac[4];
    mapMsg[9] = kPeerMac[5];
    httdetail::put32(mapMsg + 12u, 0x0042u);
    httReceive(rx, mapMsg, sizeof(mapMsg));
    CHECK(rx.peerMaps == 1u && rx.peerUnmaps == 0u);
    CHECK(httPeerMapOf(rx, kAwdlHwdpVdevId, kPeerMac) != nullptr);

    uint8_t unmapMsg[12] = {};  // zero MAC bytes, only peerId=14
    httdetail::put32(unmapMsg + 0u, kHttT2hPeerUnmap2 | (kAwdlHwdpVdevId << 8u) | (14u << 16u));
    httReceive(rx, unmapMsg, sizeof(unmapMsg));
    CHECK(rx.peerMaps == 1u && rx.peerUnmaps == 1u);
    CHECK(httPeerMapOf(rx, kAwdlHwdpVdevId, kPeerMac) == nullptr);
  }

  // Verify DELBA wait barrier, WMI_PEER_REORDER_QUEUE_REMOVE wire format, and HTT_T2H_PEER_UNMAP teardown barrier
  uint64_t nowMs = 40000u;
  {
    AwdlHwdpEngine eng;
    eng.reset();
    std::memcpy(eng.selfMac, kSelfMac, 6u);
    eng.enabled = true;
    eng.reqBwMhz = 80u;
    CHECK(eng.vdevType() == kWmiVdevTypeStation && eng.dataPeerType() == kWmiPeerTypeTdls);
    CHECK(eng.wmiTxEncapType() == kWmiTxRxNativeWifi && eng.bankConfig() == kDpBankAwdlNativeIdx);
    CHECK(eng.beaconIntervalTu() == 100u);
    std::vector<HwdpOp> upOps;
    driveBringup(eng, 5745u, nowMs, upOps);
    CHECK(eng.isActive());
    eng.beginTeardown(false, nowMs);
    AwdlHwdpEngine::StepContext ctx;
    ctx.nowMs = nowMs;
    ctx.inFlightTcl = 0u;
    ctx.delbaDone = false;
    const HwdpOp reoOp = eng.step(ctx);
    CHECK(reoOp == HwdpOp::kTeardownReoLocal);
    eng.delbaWaitPending = true;
    eng.onOpDone(reoOp, true, nowMs);
    CHECK(eng.state == HwdpState::kTeardownDelbaWait);
    // Before 30ms timeout and before delbaDone, must NOT send VDEV_DOWN!
    ctx.nowMs = nowMs + 10u;
    CHECK(eng.step(ctx) == HwdpOp::kNone && eng.state == HwdpState::kTeardownDelbaWait);
    // Once delbaDone arrives, immediately advances to VDEV_DOWN!
    ctx.delbaDone = true;
    CHECK(eng.step(ctx) == HwdpOp::kSendVdevDown && eng.state == HwdpState::kTeardownVdevDown);
    CHECK(!eng.delbaWaitPending);

    // Verify WMI_PEER_REORDER_QUEUE_REMOVE wire format (0x06014, tag 0x226, 4 words, tidMask=0x1ffff)
    WmiWriter rw;
    uint8_t rbuf[64] = {};
    const uint32_t rlen = assocBuildReorderQueueRemove(rw, rbuf, sizeof(rbuf), kAwdlHwdpVdevId, kPeerMac, 0x1ffffu);
    CHECK(rlen == 4u + 4u + kWmiReorderQueueRemoveWords * 4u);
    CHECK(wmiGet(rbuf, 0u) == kWmiCmdPeerReorderQueueRemove);
    CHECK((wmiGet(rbuf, 1u) >> kWmiTlvTagShift) == kWmiTagReorderQueueRemoveCmd);
    CHECK(wmiGet(rbuf, 2u) == kAwdlHwdpVdevId);
    CHECK(wmiGet(rbuf, 5u) == 0x1ffffu);

    // Verify HTT_T2H_PEER_UNMAP teardown barrier: PEER_DELETE_RESP alone must wait for peerUnmapped!
    eng.onOpDone(HwdpOp::kSendVdevDown, true, nowMs + 12u);
    CHECK(eng.step(ctx) == HwdpOp::kSendPeerDelete);
    eng.onOpDone(HwdpOp::kSendPeerDelete, true, nowMs + 13u);
    CHECK(eng.state == HwdpState::kTeardownWaitPeerDel);
    CHECK(eng.onPeerDeleteResp(kAwdlHwdpVdevId, nowMs + 14u));
    ctx.nowMs = nowMs + 20u;
    ctx.peerUnmapped = false;
    CHECK(eng.step(ctx) == HwdpOp::kNone && eng.state == HwdpState::kTeardownWaitPeerDel);
    ctx.peerUnmapped = true;
    CHECK(eng.step(ctx) == HwdpOp::kSendAnchorDelete && eng.state == HwdpState::kTeardownAnchorDelete);
  }
}

static void buildTcp6Eth(uint8_t *buf, uint32_t len, const uint8_t dst[6], const uint8_t src[6],
                         uint16_t sport, uint16_t dport, uint8_t tcpFlags)
{
  std::memset(buf, 0, len);
  std::memcpy(buf + 0u, dst, 6u);
  std::memcpy(buf + 6u, src, 6u);
  buf[12] = 0x86u;
  buf[13] = 0xddu;
  buf[14] = 0x60u;
  const uint16_t plen = uint16_t(len - 54u);
  buf[18] = uint8_t(plen >> 8u);
  buf[19] = uint8_t(plen & 0xffu);
  buf[20] = 6u;  // TCP
  buf[21] = 64u;
  uint8_t *tcp = buf + 54u;
  tcp[0] = uint8_t(sport >> 8u);
  tcp[1] = uint8_t(sport & 0xffu);
  tcp[2] = uint8_t(dport >> 8u);
  tcp[3] = uint8_t(dport & 0xffu);
  tcp[12] = 0x50u;
  tcp[13] = tcpFlags;
}

static void registerLiveAwdlPeer(AwdlHwRuntime &rt, const uint8_t peerMac[6], uint64_t nowMs)
{
  rt.configuredEnabled = true;
  rt.operMode = kModeUserBridge;
  rt.configureProto(true, kModeUserBridge, nowMs);
  struct nw_awdl_proto peerProto = {};
  nw_awdl_proto_init(&peerProto, peerMac, nowMs);
  nw_awdl_proto_set_enabled(&peerProto, true, kModeUserBridge, nowMs);
  uint8_t psf[512] = {};
  size_t psfLen = 0u;
  CHECK(nw_awdl_proto_build_psf(&peerProto, nowMs * 1000ULL, psf, sizeof(psf), &psfLen) == 0 && psfLen > 24u);
  piano_awdl_action_meta meta = {};
  uint32_t bodyLen = 0u;
  CHECK(rt.ingestActionFrame(psf, uint32_t(psfLen), 5745u, -45, nowMs, false, meta, nullptr, 0u, bodyLen));
  CHECK(nw_awdl_proto_find_peer(&rt.proto, peerMac) != nullptr);
}

static void testRapportdTwoPeerSynStormZeroBringups()
{
  auto rt = std::make_unique<AwdlHwRuntime>();
  rt->resetAll(kSelfMac);
  std::memcpy(rt->selfMac, kSelfMac, 6u);
  std::memcpy(rt->hwdp.selfMac, kSelfMac, 6u);
  rt->macValid = true;
  rt->hwdp.enabled = true;
  rt->hwdp.reqBwMhz = 80u;

  const uint8_t kPeerA[6] = {0x9eu, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u};
  const uint8_t kPeerB[6] = {0xaeu, 0x66u, 0x77u, 0x88u, 0x99u, 0xaau};
  registerLiveAwdlPeer(*rt, kPeerA, 9000u);
  registerLiveAwdlPeer(*rt, kPeerB, 9010u);
  uint8_t syn[86] = {};
  uint8_t tlsSmall[620] = {};
  uint8_t picked[6] = {};

  // Simulate 5 minutes of alternating rapportd/sharingd TCP SYN probes across 2 nearby Apple devices
  // plus occasional small TLS ClientHello frames (< 6 frames / < 8 KiB per window).
  uint64_t nowMs = 10000u;
  for (uint32_t i = 0u; i < 300u; ++i) {
    const uint8_t *peer = (i & 1u) ? kPeerB : kPeerA;
    buildTcp6Eth(syn, sizeof(syn), peer, kSelfMac, uint16_t(50000u + (i & 0xffu)), 51234u, 0x02u);
    CHECK(!AwdlCoexPolicy::isXferTriggerEth(syn, sizeof(syn)));
    CHECK(rt->enqueueTxEth(syn, sizeof(syn), nowMs));
    buildTcp6Eth(syn, sizeof(syn), kSelfMac, peer, 51234u, uint16_t(50000u + (i & 0xffu)), 0x12u);
    CHECK(rt->enqueueRxEth(syn, sizeof(syn), nowMs + 5u));
    if ((i % 20u) == 0u) {
      buildTcp6Eth(tlsSmall, sizeof(tlsSmall), peer, kSelfMac, 50123u, 8770u, 0x18u);
      CHECK(rt->enqueueTxEth(tlsSmall, sizeof(tlsSmall), nowMs + 10u));
    }
    CHECK(!rt->hasBulkPeer(nowMs + 15u, picked));
    CHECK(!rt->hasXferPeer(nowMs + 15u, picked));

    AwdlHwdpEngine::StepContext ctx;
    ctx.wantActive = rt->hasBulkPeer(nowMs + 15u, picked);
    ctx.peerMac = ctx.wantActive ? picked : nullptr;
    ctx.targetFreqMhz = 5745u;
    ctx.nowMs = nowMs + 15u;
    CHECK(rt->hwdp.step(ctx) == HwdpOp::kNone);
    nowMs += 1000u;
  }
  CHECK(rt->hwdp.isIdle());
  CHECK(rt->hwdp.bringups == 0u && rt->hwdp.teardowns == 0u);
}

static void testStickyActivePeerAndBringupCooldown()
{
  auto rt = std::make_unique<AwdlHwRuntime>();
  rt->resetAll(kSelfMac);
  std::memcpy(rt->selfMac, kSelfMac, 6u);
  std::memcpy(rt->hwdp.selfMac, kSelfMac, 6u);
  rt->macValid = true;
  rt->hwdp.enabled = true;
  rt->hwdp.reqBwMhz = 80u;

  const uint8_t kPeerA[6] = {0x9eu, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u};
  const uint8_t kPeerB[6] = {0xaeu, 0x66u, 0x77u, 0x88u, 0x99u, 0xaau};
  uint8_t bulk[1450] = {};
  uint8_t syn[86] = {};
  uint8_t picked[6] = {};
  uint64_t nowMs = 50000u;
  registerLiveAwdlPeer(*rt, kPeerA, nowMs - 100u);
  registerLiveAwdlPeer(*rt, kPeerB, nowMs - 90u);

  // 5 bulk frames are still below threshold (6 frames); 6th qualifies Peer A immediately.
  buildTcp6Eth(bulk, sizeof(bulk), kPeerA, kSelfMac, 55000u, 8770u, 0x18u);
  for (uint32_t i = 0u; i < kAwdlBulkMinFrames - 1u; ++i) {
    CHECK(rt->enqueueTxEth(bulk, sizeof(bulk), nowMs + i * 5u));
    CHECK(!rt->hasBulkPeer(nowMs + i * 5u, picked));
  }
  CHECK(rt->enqueueTxEth(bulk, sizeof(bulk), nowMs + 30u));
  CHECK(rt->hasBulkPeer(nowMs + 30u, picked) && std::memcmp(picked, kPeerA, 6u) == 0);

  // Bring HWDP active on Peer A.
  nowMs += 40u;
  {
    uint8_t wmiBuf[2048];
    for (int iter = 0; iter < 80 && !rt->hwdp.isActive(); ++iter) {
      AwdlHwdpEngine::StepContext ctx;
      ctx.wantActive = true;
      ctx.peerMapped = (rt->hwdp.state == HwdpState::kWaitAnchorMap || rt->hwdp.state == HwdpState::kWaitPeerMap);
      ctx.peerMac = kPeerA;
      ctx.targetFreqMhz = 5745u;
      ctx.nowMs = nowMs;
      const HwdpOp op = rt->hwdp.step(ctx);
      if (op != HwdpOp::kNone) {
        WmiWriter w;
        CHECK(rt->hwdp.buildWmi(op, w, wmiBuf, sizeof(wmiBuf), kWmiPdevIdSoc, 2u, 0x20000000ull) > 0u);
        rt->hwdp.onOpDone(op, true, nowMs);
      } else if (rt->hwdp.state == HwdpState::kWaitStartResp) {
        CHECK(rt->hwdp.onVdevStartResp(kAwdlHwdpVdevId, kWmiVdevStartOk, nowMs));
      } else if (rt->hwdp.state == HwdpState::kWaitAnchorAssocConf || rt->hwdp.state == HwdpState::kWaitPeerAssocConf) {
        CHECK(rt->hwdp.onPeerAssocConf(kAwdlHwdpVdevId, nowMs));
      }
      nowMs += 10u;
    }
  }
  CHECK(rt->hwdp.isActive() && std::memcmp(rt->hwdp.peerMac, kPeerA, 6u) == 0);

  // While Peer A stays active, Peer B sends SYNs AND bulk frames -> Peer A MUST remain sticky (0 teardowns!).
  buildTcp6Eth(syn, sizeof(syn), kSelfMac, kPeerB, 52000u, 52001u, 0x02u);
  buildTcp6Eth(bulk, sizeof(bulk), kSelfMac, kPeerB, 55001u, 8770u, 0x18u);
  for (uint32_t i = 0u; i < 10u; ++i) {
    CHECK(rt->enqueueRxEth(syn, sizeof(syn), nowMs + i * 20u));
    CHECK(rt->enqueueRxEth(bulk, sizeof(bulk), nowMs + i * 20u + 5u));
    CHECK(rt->hasBulkPeer(nowMs + i * 20u + 10u, picked));
    CHECK(std::memcmp(picked, kPeerA, 6u) == 0);
    AwdlHwdpEngine::StepContext ctx;
    ctx.wantActive = true;
    ctx.peerMac = picked;
    ctx.targetFreqMhz = 5745u;
    ctx.nowMs = nowMs + i * 20u + 10u;
    CHECK(rt->hwdp.step(ctx) == HwdpOp::kNone && rt->hwdp.isActive());
  }
  CHECK(rt->hwdp.teardowns == 0u);

  // Once Peer A goes idle > kAwdlHwdpPeerStickyMs while Peer B is actively bulk-transferring,
  // HWDP tears down cleanly and enforces kAwdlHwdpBringupCooldownMs before bringing up Peer B.
  nowMs += kAwdlHwdpPeerStickyMs + 500u;
  for (uint32_t i = 0u; i < kAwdlBulkMinFrames; ++i) {
    CHECK(rt->enqueueRxEth(bulk, sizeof(bulk), nowMs + i * 10u));
  }
  nowMs += 70u;
  CHECK(rt->hasBulkPeer(nowMs, picked) && std::memcmp(picked, kPeerB, 6u) == 0);
  {
    AwdlHwdpEngine::StepContext ctx;
    ctx.wantActive = true;
    ctx.peerMac = picked;
    ctx.targetFreqMhz = 5745u;
    ctx.nowMs = nowMs;
    (void)rt->hwdp.step(ctx);
    CHECK(rt->hwdp.isTearingDown());
  }
  std::vector<HwdpOp> downOps;
  driveTeardown(rt->hwdp, nowMs, false, downOps);
  CHECK(rt->hwdp.isIdle() && rt->hwdp.teardowns == 1u);

  // Immediately after non-chswitch teardown, cooldown MUST block instant re-bringup.
  {
    AwdlHwdpEngine::StepContext ctx;
    ctx.wantActive = true;
    ctx.peerMac = kPeerB;
    ctx.targetFreqMhz = 5745u;
    ctx.nowMs = nowMs + 500u;
    CHECK(rt->hwdp.step(ctx) == HwdpOp::kNone && rt->hwdp.isIdle());
    // After cooldown expires, bringup is allowed cleanly.
    ctx.nowMs = nowMs + kAwdlHwdpBringupCooldownMs + 10u;
    CHECK(rt->hwdp.step(ctx) == HwdpOp::kSendVdevCreate && rt->hwdp.bringups == 2u);
  }
}

static void testDedicatedAwdlReoPoolIsolation500Cycles()
{
  std::vector<uint8_t> en0Mem(kReoPoolBytes, 0u);
  std::vector<uint8_t> awdlMem(kAwdlReoPoolBytes, 0u);
  ReoPool en0Pool, awdlPool;
  reoPoolInit(en0Pool, en0Mem.data(), 0x10000000ull, kReoPoolBytes);
  reoPoolInit(awdlPool, awdlMem.data(), 0x20000000ull, kAwdlReoPoolBytes);

  uint8_t *staVa = nullptr;
  uint64_t staBus = 0u;
  bool wrapped = false;
  CHECK(reoPoolTake(en0Pool, stadetail::kStaReoqBytes, &staVa, &staBus, &wrapped));
  CHECK(!wrapped && staVa == en0Mem.data() && en0Pool.takes == 1u);
  std::memset(staVa, 0xa5, stadetail::kStaReoqBytes);  // live en0 REO sentinel

  // 500 consecutive HWDP bringups + ADDBA allocations exclusively from awdlPool.
  for (uint32_t c = 0u; c < 500u; ++c) {
    uint8_t *hVa = nullptr, *baVa = nullptr;
    uint64_t hBus = 0u, baBus = 0u;
    CHECK(reoPoolTake(awdlPool, stadetail::kStaReoqBytes, &hVa, &hBus, &wrapped));
    CHECK(hVa >= awdlMem.data() && hVa + stadetail::kStaReoqBytes <= awdlMem.data() + awdlMem.size());
    CHECK(reoPoolTake(awdlPool, kReoQueueQosBytes, &baVa, &baBus, &wrapped));
    CHECK(baVa >= awdlMem.data() && baVa + kReoQueueQosBytes <= awdlMem.data() + awdlMem.size());
  }
  CHECK(awdlPool.takes == 1000u && awdlPool.wraps >= 15u);
  CHECK(en0Pool.takes == 1u && en0Pool.wraps == 0u);
  for (uint32_t i = 0u; i < stadetail::kStaReoqBytes; ++i) {
    CHECK(staVa[i] == 0xa5u);
  }
}

static void testPrecisePeerUnmap2AndEn0Persistence()
{
  HttRx rx;
  renew(rx);
  const uint8_t kApMac[6] = {0x10u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u};

  // Map en0 AP on vdev 0, peerId=1
  uint8_t mapMsg[16] = {};
  httdetail::put32(mapMsg + 0u, kHttT2hPeerMap3 | (0u << 8u) | (1u << 16u));
  for (unsigned i = 0; i < 4; ++i) mapMsg[4u + i] = kApMac[i];
  mapMsg[8] = kApMac[4];
  mapMsg[9] = kApMac[5];
  httdetail::put32(mapMsg + 12u, 0x0011u | (0x1234u << 16u));
  httReceive(rx, mapMsg, sizeof(mapMsg));
  CHECK(httPeerMapOf(rx, 0u, kApMac) != nullptr && httPeerIdMapped(rx, 1u));

  // Churn 12 AWDL peer map/unmap pairs (far exceeding kHttPeerMapsKept=8): en0 AP must NEVER be evicted!
  for (uint32_t i = 0u; i < 12u; ++i) {
    const uint32_t pid = 20u + i;
    uint8_t tmpMac[6] = {0x02u, 0xaau, 0xbbu, 0xccu, 0xddu, uint8_t(i)};
    httdetail::put32(mapMsg + 0u, kHttT2hPeerMap2 | (kAwdlHwdpVdevId << 8u) | (pid << 16u));
    for (unsigned k = 0; k < 4; ++k) mapMsg[4u + k] = tmpMac[k];
    mapMsg[8] = tmpMac[4];
    mapMsg[9] = tmpMac[5];
    httReceive(rx, mapMsg, sizeof(mapMsg));
    CHECK(httPeerMapOf(rx, kAwdlHwdpVdevId, tmpMac) != nullptr && httPeerIdMapped(rx, pid));

    // Unmap via 4-byte PEER_UNMAP2 with vdevId=0 (ath12k minimal wire format).
    uint8_t shortUnmap[4] = {};
    httdetail::put32(shortUnmap, kHttT2hPeerUnmap2 | (0u << 8u) | (pid << 16u));
    httReceive(rx, shortUnmap, sizeof(shortUnmap));
    CHECK(httPeerMapOf(rx, kAwdlHwdpVdevId, tmpMac) == nullptr && !httPeerIdMapped(rx, pid));
  }
  CHECK(httPeerMapOf(rx, 0u, kApMac) != nullptr && httPeerMapOf(rx, 0u, kApMac)->peerId == 1u);

  // Map HWDP anchor (peerId=12) + data peer (peerId=14), then send 12-byte PEER_UNMAP2 with non-zero INFO1 garbage.
  httdetail::put32(mapMsg + 0u, kHttT2hPeerMap2 | (kAwdlHwdpVdevId << 8u) | (12u << 16u));
  for (unsigned i = 0; i < 4; ++i) mapMsg[4u + i] = kPianoAwdlBssid[i];
  mapMsg[8] = kPianoAwdlBssid[4];
  mapMsg[9] = kPianoAwdlBssid[5];
  httReceive(rx, mapMsg, sizeof(mapMsg));

  httdetail::put32(mapMsg + 0u, kHttT2hPeerMap2 | (kAwdlHwdpVdevId << 8u) | (14u << 16u));
  for (unsigned i = 0; i < 4; ++i) mapMsg[4u + i] = kPeerMac[i];
  mapMsg[8] = kPeerMac[4];
  mapMsg[9] = kPeerMac[5];
  httReceive(rx, mapMsg, sizeof(mapMsg));
  CHECK(httPeerIdMapped(rx, 12u) && httPeerIdMapped(rx, 14u));

  // Unrelated peerId=99 unmap must NOT unmap peerId=14 or 12 or en0 (peerId=1).
  uint8_t garbageUnmap[12] = {};
  httdetail::put32(garbageUnmap + 0u, kHttT2hPeerUnmap2 | (0u << 8u) | (99u << 16u));
  httdetail::put32(garbageUnmap + 4u, 0xdeadbeefu);
  httdetail::put32(garbageUnmap + 8u, 0xcafebabeu);
  httReceive(rx, garbageUnmap, sizeof(garbageUnmap));
  CHECK(httPeerMapOf(rx, kAwdlHwdpVdevId, kPeerMac) != nullptr && httPeerIdMapped(rx, 14u));
  CHECK(httPeerMapOf(rx, kAwdlHwdpVdevId, kPianoAwdlBssid) != nullptr && httPeerIdMapped(rx, 12u));
  CHECK(httPeerMapOf(rx, 0u, kApMac) != nullptr && httPeerIdMapped(rx, 1u));

  // Exact peerId=14 unmap with non-zero INFO1 must remove ONLY peerId=14.
  httdetail::put32(garbageUnmap + 0u, kHttT2hPeerUnmap2 | (0u << 8u) | (14u << 16u));
  httReceive(rx, garbageUnmap, sizeof(garbageUnmap));
  CHECK(httPeerMapOf(rx, kAwdlHwdpVdevId, kPeerMac) == nullptr && !httPeerIdMapped(rx, 14u));
  CHECK(httPeerMapOf(rx, kAwdlHwdpVdevId, kPianoAwdlBssid) != nullptr && httPeerIdMapped(rx, 12u));
  CHECK(httPeerMapOf(rx, 0u, kApMac) != nullptr && httPeerIdMapped(rx, 1u));

  // Exact peerId=12 unmap via 4-byte PEER_UNMAP2 removes anchor while en0 persists.
  uint8_t shortAnchorUnmap[4] = {};
  httdetail::put32(shortAnchorUnmap, kHttT2hPeerUnmap2 | (0u << 8u) | (12u << 16u));
  httReceive(rx, shortAnchorUnmap, sizeof(shortAnchorUnmap));
  CHECK(httPeerMapOf(rx, kAwdlHwdpVdevId, kPianoAwdlBssid) == nullptr && !httPeerIdMapped(rx, 12u));
  CHECK(httPeerMapOf(rx, 0u, kApMac) != nullptr && httPeerIdMapped(rx, 1u));
}

static void testAddbaDeferredUntilHwdpActiveAndPeerScoped()
{
  auto rt = std::make_unique<AwdlHwRuntime>();
  rt->resetAll(kSelfMac);
  std::memcpy(rt->selfMac, kSelfMac, 6u);
  std::memcpy(rt->hwdp.selfMac, kSelfMac, 6u);
  rt->macValid = true;
  rt->hwdp.enabled = true;
  rt->hwdp.reqBwMhz = 80u;
  uint64_t now = 60000u;

  std::vector<uint8_t> en0Mem(kReoPoolBytes, 0u);
  std::vector<uint8_t> awdlMem(kAwdlReoPoolBytes, 0u);
  ReoPool en0Pool = {};
  ReoPool awdlPool = {};
  reoPoolInit(en0Pool, en0Mem.data(), 0x70000000ULL, en0Mem.size());
  reoPoolInit(awdlPool, awdlMem.data(), 0x71000000ULL, awdlMem.size());

  uint8_t peerB[6] = {0x92, 0xbb, 0xcc, 0xdd, 0xee, 0x22};
  auto buildReq = [&](const uint8_t sa[6], uint8_t tok, uint8_t out[kBaAddbaFrameBytes]) {
    const uint32_t n = AwdlBaManager::buildAddbaAction(out, kSelfMac, sa, kPianoAwdlBssid,
                                                       kBaActReq, tok, 0u, 0u, 64u, 0x0123u, 1u);
    CHECK(n == kBaAddbaFrameBytes);
  };

  auto runDrain = [&](uint64_t t, uint32_t &txCount, uint16_t &lastStatus) {
    if (!rt->hwdp.isActive() && rt->hwdp.enabled) return;
    rt->ba.drainRxEvents(
        t, true, rt->actionSeq, rt->selfMac,
        [&](const uint8_t *sa) -> int { return rt->ba.ensurePeer(sa, rt->hwdp.shouldAdvertiseVht80(), 2u); },
        [&](const uint8_t *sa, uint8_t tid, uint16_t win, uint16_t ssn) -> bool {
          if (!awdlPool.va) return false;
          if (rt->hwdp.enabled && (!rt->hwdp.isActive() || !rt->hwdp.isPeerReady(sa))) return false;
          uint8_t *qva = nullptr;
          uint64_t qbus = 0u;
          bool wrapped = false;
          if (!reoPoolTake(awdlPool, kReoQueueQosBytes, &qva, &qbus, &wrapped)) return false;
          reoQueueInit(qva, tid, win, ssn);
          return true;
        },
        [&](const uint8_t *frame, uint32_t len) -> bool {
          if (len >= 29u) lastStatus = uint16_t(frame[27] | (uint16_t(frame[28]) << 8u));
          ++txCount;
          return true;
        });
  };

  // Case A: Idle ADDBA Request (rapportd probe, no bulk transfer) must NOT be declined with STATUS=37;
  // it stays queued while HWDP is idle and expires silently after kBaRxExpiryMs (800 ms).
  uint8_t reqIdle[kBaAddbaFrameBytes] = {};
  buildReq(kPeerMac, 5u, reqIdle);
  CHECK(rt->ba.enqueueRxFrame(reqIdle, sizeof(reqIdle), now, rt->hwdpCoexHoldUntilMs));
  uint32_t txCount = 0u;
  uint16_t lastStatus = 0xffffu;
  runDrain(now + 10u, txCount, lastStatus);
  CHECK(txCount == 0u && rt->ba.respTx == 0u && awdlPool.takes == 0u && en0Pool.takes == 0u);

  // Case B: Peer -> Tablet bulk transfer sends ADDBA Request at t0 while HWDP is still kIdle;
  // 150 ms later HWDP becomes kActive -> deferred ADDBA Request is accepted with STATUS=0 using awdlPool ONLY.
  now += 1000u;  // > kBaRxExpiryMs so reqIdle silently expires on next enqueue
  uint8_t reqBulk[kBaAddbaFrameBytes] = {};
  buildReq(kPeerMac, 7u, reqBulk);
  CHECK(rt->ba.enqueueRxFrame(reqBulk, sizeof(reqBulk), now, rt->hwdpCoexHoldUntilMs));
  CHECK(rt->ba.rxCount == 1u);  // stale reqIdle expired automatically
  runDrain(now + 10u, txCount, lastStatus);
  CHECK(txCount == 0u);  // still held while HWDP idle/bringing-up

  std::vector<HwdpOp> ops;
  uint64_t tBring = now + 20u;
  driveBringup(rt->hwdp, 5745u, tBring, ops);
  CHECK(rt->hwdp.isActive());
  runDrain(tBring + 10u, txCount, lastStatus);
  CHECK(txCount == 1u && lastStatus == kBaStatusSuccess);
  CHECK(rt->ba.baRxOkCount() == 1u && awdlPool.takes == 1u && en0Pool.takes == 0u);

  // Case C: Foreign Peer B sends ADDBA Request while HWDP is active for Peer A -> rejected by isPeerReady()
  // without touching awdlPool or en0Pool.
  uint8_t reqForeign[kBaAddbaFrameBytes] = {};
  buildReq(peerB, 9u, reqForeign);
  CHECK(rt->ba.enqueueRxFrame(reqForeign, sizeof(reqForeign), tBring + 30u, rt->hwdpCoexHoldUntilMs));
  runDrain(tBring + 40u, txCount, lastStatus);
  CHECK(txCount == 2u && lastStatus == kBaStatusDeclined);
  CHECK(rt->ba.baRxOkCount() == 1u && awdlPool.takes == 1u && en0Pool.takes == 0u);
}

static void testForceIdleOnChipRestartAndBulkClear()
{
  auto rt = std::make_unique<AwdlHwRuntime>();
  rt->resetAll(kSelfMac);
  std::memcpy(rt->selfMac, kSelfMac, 6u);
  std::memcpy(rt->hwdp.selfMac, kSelfMac, 6u);
  rt->macValid = true;
  rt->hwdp.enabled = true;
  rt->hwdp.reqBwMhz = 80u;
  registerLiveAwdlPeer(*rt, kPeerMac, 70000u);

  uint64_t now = 70050u;
  std::vector<HwdpOp> ops;
  driveBringup(rt->hwdp, 5745u, now, ops);
  CHECK(rt->hwdp.isActive());
  for (uint32_t i = 0u; i < kAwdlBulkMinFrames; ++i) {
    rt->noteBulkUc(kPeerMac, 1484u, now + i);
  }
  uint8_t picked[6] = {};
  CHECK(rt->hasBulkPeer(now + 10u, picked) && std::memcmp(picked, kPeerMac, 6u) == 0);

  // Simulate chip power-down / ladderReset() while HWDP is active: forceIdle() + clearBulkPeers()
  // must reset ALL firmware flags and allow an immediate fresh bringup without waiting for cooldown.
  rt->hwdp.forceIdle();
  rt->clearBulkPeers();
  CHECK(rt->hwdp.isIdle());
  CHECK(!rt->hwdp.vdevCreated && !rt->hwdp.vdevStarted && !rt->hwdp.vdevUp);
  CHECK(!rt->hwdp.anchorCreated && !rt->hwdp.peerCreated && !rt->hwdp.peerAssociated);
  CHECK(!rt->hasBulkPeer(now + 20u, picked));

  // Immediate fresh bringup after chip restart must succeed (lastTeardownMs cleared by forceIdle()).
  ops.clear();
  uint64_t t2 = now + 30u;
  driveBringup(rt->hwdp, 5745u, t2, ops);
  CHECK(rt->hwdp.isActive());

  // Also test forceIdle() mid-teardown.
  rt->hwdp.beginTeardown(false, t2 + 10u, false);
  CHECK(rt->hwdp.isTearingDown());
  rt->hwdp.forceIdle();
  CHECK(rt->hwdp.isIdle() && !rt->hwdp.isTearingDown() && !rt->hwdp.delbaWaitPending);
}

static void testMicrosecondPureAckCoalescingAndDirectBulkTx()
{
  auto rt = std::make_unique<AwdlHwRuntime>();
  rt->resetAll(kSelfMac);
  std::memcpy(rt->selfMac, kSelfMac, 6u);
  std::memcpy(rt->hwdp.selfMac, kSelfMac, 6u);
  rt->macValid = true;
  rt->hwdp.enabled = true;
  rt->hwdp.reqBwMhz = 80u;
  uint64_t tBring = 80000u;
  std::vector<HwdpOp> ops;
  driveBringup(rt->hwdp, 5745u, tBring, ops);
  CHECK(rt->hwdp.isActive());

  auto makePureAck = [&](uint8_t out[74], uint32_t ackNum) {
    std::memset(out, 0, 74u);
    std::memcpy(out + 0u, kPeerMac, 6u);
    std::memcpy(out + 6u, kSelfMac, 6u);
    out[12] = 0x86u; out[13] = 0xddu;
    uint8_t *ip6 = out + 14u;
    ip6[0] = 0x60u;
    ip6[4] = 0x00u; ip6[5] = 20u;  // TCP header only
    ip6[6] = 6u;                   // TCP
    ip6[8] = 0xfeu; ip6[9] = 0x80u; ip6[23] = 1u;
    ip6[24] = 0xfeu; ip6[25] = 0x80u; ip6[39] = 2u;
    uint8_t *tcp = ip6 + 40u;
    tcp[0] = 0x22u; tcp[1] = 0x42u;
    tcp[2] = 0x44u; tcp[3] = 0x01u;
    tcp[8] = uint8_t(ackNum >> 24u); tcp[9] = uint8_t(ackNum >> 16u);
    tcp[10] = uint8_t(ackNum >> 8u); tcp[11] = uint8_t(ackNum);
    tcp[12] = 0x50u;  // 20B TCP hdr
    tcp[13] = 0x10u;  // ACK only
  };

  uint8_t ack1[74], ack2[74], ack3[74];
  makePureAck(ack1, 1000u);
  makePureAck(ack2, 2400u);
  makePureAck(ack3, 3800u);
  const uint64_t t0Us = 80100000ULL;
  CHECK(rt->enqueueTxEth(ack1, sizeof(ack1), t0Us / 1000ULL, t0Us));
  CHECK(rt->txCount == 1u && rt->heldPureAckCount == 1u && rt->txRing[rt->txHead].queuedUs == t0Us);
  CHECK(rt->enqueueTxEth(ack2, sizeof(ack2), t0Us / 1000ULL, t0Us + 60u));
  CHECK(rt->enqueueTxEth(ack3, sizeof(ack3), t0Us / 1000ULL, t0Us + 120u));
  // Coalesced in-place preserving original queuedUs so 250 us deadline cannot starve.
  CHECK(rt->txCount == 1u && rt->heldPureAckCount == 1u && rt->txAckCoalesced == 2u);
  CHECK(rt->txRing[rt->txHead].queuedUs == t0Us && rt->txRing[rt->txHead].ackCoalesced == 2u);

  // Direct zero-scratch bulk TX (>128 B) must flush held pure ACK immediately and commit directly,
  // while <= 128 B frames (pure ACKs or background ICMPv6 NDP/MLD) are rejected so enqueueTxEth handles them.
  AwdlEthSlot &directSlot = rt->txRing[rt->txTail];
  std::memset(directSlot.frame, 0x5au, 1484u);
  std::memcpy(directSlot.frame + 0u, kPeerMac, 6u);
  std::memcpy(directSlot.frame + 6u, kSelfMac, 6u);
  directSlot.frame[12] = 0x86u; directSlot.frame[13] = 0xddu;
  CHECK(!rt->commitDirectBulkTx(128u, t0Us / 1000ULL, t0Us + 140u));
  CHECK(rt->commitDirectBulkTx(1484u, t0Us / 1000ULL, t0Us + 150u));
  CHECK(rt->txCount == 2u && rt->heldPureAckCount == 0u && !rt->onlyHeldAckAtomic());
  CHECK(rt->hasPendingTxAtomic());
  CHECK(rt->txRing[rt->txHead].isPureAck == 0u);  // released immediately ahead of bulk frame
}

static void testActivePeersFullTableProtectsEn0AndPurgesDupes()
{
  auto feedMap3 = [](HttRx &target, uint32_t vdevId, uint32_t peerId, const uint8_t mac[6],
                     uint16_t hwPeerId, uint16_t astHash) {
    uint8_t msg[16] = {};
    putLe32(msg + 0u, kHttT2hPeerMap3 | ((vdevId & 0xffu) << 8u) | ((peerId & 0xffffu) << 16u));
    msg[4] = mac[0]; msg[5] = mac[1]; msg[6] = mac[2]; msg[7] = mac[3];
    msg[8] = mac[4]; msg[9] = mac[5];
    putLe32(msg + 12u, uint32_t(hwPeerId) | (uint32_t(astHash) << 16u));
    httReceive(target, msg, sizeof(msg));
  };
  auto feedUnmap2 = [](HttRx &target, uint32_t peerId) {
    uint8_t msg[12] = {};
    putLe32(msg + 0u, kHttT2hPeerUnmap2 | ((peerId & 0xffffu) << 16u));
    httReceive(target, msg, sizeof(msg));
  };

  HttRx rx;
  const uint8_t en0Mac[6] = {0x3cu, 0x52u, 0xa1u, 0x10u, 0x20u, 0x30u};
  feedMap3(rx, 0u, 1u, en0Mac, 100u, 5u);
  CHECK(httPeerMapOf(rx, 0u, en0Mac) != nullptr);

  // Fill all remaining 15 slots and churn 25 more non-en0 peers; en0 (vdev 0) MUST never be evicted.
  for (uint32_t i = 0u; i < 40u; ++i) {
    const uint8_t m[6] = {0x02u, 0x99u, 0x00u, 0x00u, uint8_t(i >> 8u), uint8_t(i & 0xffu)};
    feedMap3(rx, 3u, 100u + i, m, uint16_t(200u + i), 1u);
    const HttPeerMap *ap = httPeerMapOf(rx, 0u, en0Mac);
    CHECK(ap != nullptr && ap->peerId == 1u && ap->hwPeerId == 100u);
  }

  // Reusing a peerId without unmap AND remapping an existing (vdevId, mac) to a new peerId must purge all stale duplicates.
  HttRx rx2;
  const uint8_t macA[6] = {0x02u, 0xaau, 0x00u, 0x00u, 0x00u, 0x01u};
  const uint8_t macB[6] = {0x02u, 0xbbu, 0x00u, 0x00u, 0x00u, 0x02u};
  feedMap3(rx2, 3u, 50u, macA, 300u, 2u);
  feedMap3(rx2, 3u, 51u, macB, 301u, 3u);
  // Firmware reuses peerId=50 for macB (missing unmap of macA AND old peerId=51 for macB).
  feedMap3(rx2, 3u, 50u, macB, 302u, 4u);
  CHECK(httPeerMapOf(rx2, 3u, macA) == nullptr);
  CHECK(!httPeerIdMapped(rx2, 51u));
  const HttPeerMap *mb = httPeerMapOf(rx2, 3u, macB);
  CHECK(mb != nullptr && mb->peerId == 50u && mb->hwPeerId == 302u);
  feedUnmap2(rx2, 50u);
  CHECK(httPeerMapOf(rx2, 3u, macB) == nullptr && !httPeerIdMapped(rx2, 50u));
}

static void testTeardownWmiFailureFastForwardsWithoutTimeout()
{
  AwdlHwdpEngine eng;
  std::memcpy(eng.selfMac, kSelfMac, 6u);
  eng.enabled = true;
  eng.reqBwMhz = 80u;
  uint64_t nowMs = 90000u;
  std::vector<HwdpOp> ops;
  driveBringup(eng, 5745u, nowMs, ops);
  CHECK(eng.isActive());

  // Urgent teardown where every WMI delete/stop fails synchronously (rc < 0): must reach kIdle
  // immediately without burning 300 ms cmdTimeouts in kTeardownWait*.
  const uint32_t timeoutsBefore = eng.cmdTimeouts;
  AwdlHwdpEngine::StepContext ctx;
  ctx.urgentStop = true;
  ctx.inFlightTcl = 0u;
  ctx.nowMs = nowMs;
  for (int guard = 0; guard < 16 && !eng.isIdle(); ++guard) {
    const HwdpOp op = eng.step(ctx);
    if (op != HwdpOp::kNone) {
      eng.onOpDone(op, op == HwdpOp::kTeardownReoLocal, nowMs);
    }
  }
  CHECK(eng.isIdle());
  CHECK(eng.cmdTimeouts == timeoutsBefore);
}

int main()
{
  testBringupAndStrictTeardownOrder();
  testFiveSleepWakeCyclesAndCh44();
  testInPlaceChannelSwitchToCh36();
  testBaDrainRetryPreservesAddbaRequest();
  testHttActionOnlyModeAndMonitorTransitions();
  testAddbaTeardownBarriersAndUnmapRecovery();
  testRapportdTwoPeerSynStormZeroBringups();
  testStickyActivePeerAndBringupCooldown();
  testDedicatedAwdlReoPoolIsolation500Cycles();
  testPrecisePeerUnmap2AndEn0Persistence();
  testAddbaDeferredUntilHwdpActiveAndPeerScoped();
  testForceIdleOnChipRestartAndBulkClear();
  testMicrosecondPureAckCoalescingAndDirectBulkTx();
  testActivePeersFullTableProtectsEn0AndPurgesDupes();
  testTeardownWmiFailureFastForwardsWithoutTimeout();
  if (gFailures) {
    std::printf("awdl_hwdp_lifecycle_host: %d FAILURES (%d checks)\n", gFailures, gChecks);
    return 1;
  }
  std::printf("awdl_hwdp_lifecycle_host: ALL PASS (%d checks, 0 failures)\n", gChecks);
  return 0;
}
