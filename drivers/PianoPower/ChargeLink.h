// SPDX-License-Identifier: BSD-2-Clause-Patent
// ChargePolicy (ChargePolicy.h) wired to PianoMca's codec: what PianoPower does at level 2 with piano-power-policy=1
// (docs/drivers/charging-policy.md §8). Portable, header only, no I/O: the owner hands in what it read besides the codec (the
// charger_pd state, the two packs, the Type-C block, PianoThermal's board temperatures, the wake count) and acts on the outcome
// (relink the codec, set the charging-hold assertion, log). Host-tested with the DSP model of tests/power_host.cpp.
//
//   - Gates: nothing is decided until msm/adsp/charger_pd reports up and the codec's board configuration of this link is through
//     (taken, or given up after five cycles), so the stock board configuration always precedes the first policy write.
//   - Cadence: one decision per finished codec cycle (5 s, and the cycles a notification or a write's read-back start); while a sleep
//     or a shutdown is handed over, also one per write answer, until the plan says ready.
//   - Writes: in the plan's order through piano_mca_queue, whose allowlist (piano_mca_write_allowed_for) is the codec's, not the
//     policy's: a write it refuses is answered to the policy as refused (three refusals: given up until the next attach). Every
//     answer, a timeout's included, goes back through piano_charge_ack(), and so does a late answer to a write the owner's timer had
//     given up on (McaLateWritten: the owner calls answered() for it too). The codec's input limit bound follows the policy's
//     (piano_mca_allow_icl(piano_charge_icl_max)): above 1600 mA only for the stepped Type-C current (charging-policy.md §15); its
//     0x2003 = 0 only with battery health or the charging restart on (charging-policy.md §17).
//   - Read-back: the input limit, the enable bit and the bus voltage request are compared with the first cycle read after they were
//     taken (the policy itself writes a limit again after two disagreeing read-backs); the charge current has none (0x2005 reads 0).
//   - Resync (a wake, Ubuntu #18): the plan's writes are not queued; the owner relinks the codec (board configuration, port enable,
//     UCSI read, everything read again) and the new generation sends everything again.
#ifndef PIANO_POWER_CHARGE_LINK_H
#define PIANO_POWER_CHARGE_LINK_H
#include <stdint.h>
#include "Gauge.h"
#include "ChargerPmic.h"
#include "PianoBoardTemps.h"
#include "ChargePolicy.h"
#include "PianoMca.h"
#include "PianoMcaScan_v2.h"
#include "ChargeContract.h"

namespace pianopower {

struct LinkOptions {
  bool strictContract = false;     // production contract-bounded buck session
  bool writes = true;              // piano-power-write
  unsigned hv = 0;                 // piano-power-hv: 0, 1 fixed 9 V PDO, 2 also a PPS APDO
  bool qc3 = false;                // piano-power-b4pd: HVDCP3 9 V request (0x2011)
  bool rp = false;                 // piano-power-rp: the Type-C Rp current as the 5 V limit of a source without PD
  bool ramp = true;                // piano-power-ramp: that limit in steps from the row (ChargePolicy cfg.ramp, docs §15)
  unsigned rpMax = 0;              // piano-power-rp-max: the stepped limit's ceiling, mA (0: the 1600 mA cap; at most 3000)
  bool health = false;             // piano-power-health: stop at stopPct, resume at resumePct
  unsigned stopPct = 80, resumePct = 75;
  bool kick = true;                // piano-power-kick: the charging restart (ChargePolicy cfg.kick, charging-policy.md §17)
  // charge/pd1 (charging-policy.md §21), strict session only, each off by default:
  bool hvOrder = false;            // piano-power-hv-order: the other 9 V object when the mode's own is missing (cfg.hv_order)
  bool hvCaps = false;             // piano-power-hv-caps: the stock 9 V rows at a validated 9 V contract (cfg.hv_caps)
  bool qc = false;                 // piano-power-qc: QC2/QC3 9 V through 0x2011 (cfg.qc)
  bool fvHot = false;              // piano-power-fv-hot: 4060 mV from 48 degC and the warm hold (cfg.fv_hot)
  bool ownBus = false;             // piano-power-own-bus: our own VBUS (a USB device on the port) is no source (cfg.own_bus)
  bool hvPdoStep = false;          // piano-power-hv-pdo-icl: guarded Fixed-9V Source-PDO stepping above RDO (cfg.hv_pdo_step)
  bool thermalHigh = false;        // piano-power-thermal-high: opt-in 55 degC JEITA charging envelope (cfg.thermal_high)
  bool bypassHv = false;           // piano-power-bypass-hv: opt-in 9 V power-path retention on SOC hold (cfg.bypass_hv)
};

// OS4 can report a compact list after MiPPS, not PD object order. Bind only
// the previously confirmed vSafe5V and the one APDO selected by the observed
// PPS RDO. Never infer extra current, fixed 9 V positions or missing objects.
// The regular UCSI status pair must still validate the offer before use.
struct MippsPdoBinding {
  uint32_t link = 0, attach = 0;
  bool bound = false;
  uint32_t bootstrap = 0;
  uint64_t boundMs = 0;
  // Do not lock in the reduced request just because the first thermal
  // sample is late. Never postpone a live PPS refresh or withdrawal.
  bool samplingWindow(uint64_t now) const {
    return bound && !observedNine && bootstrap == 0x7301f441u && now >= boundMs && now-boundMs < 10000u;
  }
  bool observedNine = false, observedFull = false;
  // Only the verified 6.1 A profile previously confirmed at full buck
  // current can use the ordinary reduced PPS rung after thermal withdrawal.
  bool reducedReturn(const PianoChargeState &s, uint64_t now) const {
    if (!s.hv_retry_ms || now < s.hv_retry_ms) return false;
    return bound && bootstrap == 0x7301f441u && observedNine && observedFull && !s.pps_skin_hot &&
           !s.pps_failed && s.hv == PIANO_CHG_HV_OFF && s.volt_set_prop == PIANO_CHG_PD_FIXED &&
           s.volt_set_value == 5000 && s.hv_skin_tier != 0;
  }
  bool cooledReturn(const PianoChargeState &s) const {
    return bound && observedNine && !s.pps_skin_hot && !s.hv_skin_tier && !s.pps_failed &&
           s.hv == PIANO_CHG_HV_OFF && s.volt_set_prop == PIANO_CHG_PD_FIXED && s.volt_set_value == 5000;
  }
  // Preserve the live proposal only during the same bounded PPS transaction.
  // The previous fixed contract cannot grant higher current. The policy owns
  // expiry, readback, withdrawal, and the transition current barrier.
  bool awaitingNine(const PianoChargeState &s, uint64_t now) const {
    const bool reduced = observedFull && bootstrap == 0x7301f441u &&
                         s.volt_want_value == piano_charge_pps_word(9000, 1600);
    return bound && observedNine && !s.pps_skin_hot && (!s.hv_skin_tier || reduced) && !s.pps_failed &&
           s.hv == PIANO_CHG_HV_ASKED && s.hv_pps && s.ladder_obj == 6 && s.contract_transition &&
           s.volt_want_prop == PIANO_CHG_PPS && now >= s.hv_asked_ms && !piano_charge_pps_expired(&s, now) &&
           (s.volt_want_value == piano_charge_pps_word(9000, 1600) ||
            (observedFull && s.volt_want_value == piano_charge_pps_word(9000, 2500)));
  }
  static bool slot(const uint32_t p[3], uint32_t lo, uint32_t hi) {
    return p[0] == lo && p[1] == hi && p[2] == 3000;
  }
  static bool compact(const PianoMca &m) {
    return m.abi_guarded && m.abi == PIANO_MCA_ABI_OS4 && m.pdo_fmt == PIANO_MCA_PDO_FMT_12B_TRIPLET &&
           piano_mca_has(&m, McaPdos) && m.pdos == 3 && m.value[McaPdos] == 3 &&
           slot(m.pdo[1], 5000, 5000) && slot(m.pdo[2], 9000, 9000) &&
           (slot(m.pdo[0], 5000, 11000) ||
            (m.pdo[0][0] == 5000 && m.pdo[0][1] == 11000 && m.pdo[0][2] == 5000 &&
             m.pdo_raw_ma[0] == 6100 && m.pdo_raw_ma[1] == 3000 && m.pdo_raw_ma[2] == 3000 &&
             !m.pdo_tail_nonzero && piano_mca_has(&m, McaPdVerified) && m.value[McaPdVerified] == 1));
  }
  static void sparse(const PianoMca &m, uint32_t out[7][3]) {
    for (unsigned i = 0; i < 7; ++i) for (unsigned k = 0; k < 3; ++k)
      out[i][k] = i == 0 ? m.pdo[1][k] : i == 6 ? m.pdo[0][k] : 0;
  }
  void begin(const PianoMca &m, const PianoChargeContract &c, uint32_t seq, uint64_t now) {
    *this = MippsPdoBinding{};
    if (m.abi != PIANO_MCA_ABI_OS4 || !m.abi_guarded || !seq || !m.links || !piano_contract_fresh(&c, now) ||
        !c.connected || !c.sink || !c.pd || c.pdo_origin != PIANO_CONTRACT_PDO_FIRMWARE || c.pdos != 2 ||
        c.object != 1 || c.protocol != PIANO_CONTRACT_FIXED || c.mv != 5000 || c.source_ma != 3000 ||
        c.ma < 500 || c.ma > 3000 ||
        c.source_pdo[0] != piano_contract_firmware_pdo_word(5000,5000,3000) ||
        c.source_pdo[1] != piano_contract_firmware_pdo_word(9000,9000,3000)) return;
    link = m.links; attach = seq;
  }
  // A two-object OS4 offer can arrive before UCSI finishes the fixed 5 V
  // status pair. Do not spend the single authentication attempt in that gap.
  // Wait only on the exact compact precursor. At the deadline the original
  // authentication path still requires begin() and offer(); no inferred PDO.
  static bool deferStart(const PianoMca &m, const PianoChargeContract &c, uint32_t seq,
                         uint64_t now, uint64_t since) {
    if (!seq || !m.links || !m.abi_guarded || m.abi != PIANO_MCA_ABI_OS4 ||
        m.pdo_fmt != PIANO_MCA_PDO_FMT_12B_TRIPLET || !c.pdo_fallback || (c.features & 16u) ||
        !piano_mca_has(&m, McaPdos) || m.pdos != 2 || m.value[McaPdos] != 2 ||
        !slot(m.pdo[0], 5000, 5000) || !slot(m.pdo[1], 9000, 9000) ||
        now < since || now - since >= 7500u) return false;
    MippsPdoBinding probe{};
    probe.begin(m, c, seq, now);
    return !probe.link || c.connector_event || c.quarantined || c.offer_misses;
  }
  static bool fixed5vRdo(const PianoMca &m, uint32_t rdo) {
    const uint32_t pdo1 = piano_contract_firmware_pdo_word(m.pdo[1][0], m.pdo[1][1], m.pdo[1][2]);
    PianoContractDecoded d{};
    return pdo1 != 0 && piano_contract_decode(&pdo1, 1, rdo, &d) &&
           d.protocol == PIANO_CONTRACT_FIXED && d.object == 1 && d.mv == 5000;
  }
  bool offer(const PianoMca &m, PianoChargeContract &c, uint32_t seq, uint64_t now, bool verified) {
    if (!link || link != m.links || attach != seq) { *this = MippsPdoBinding{}; return false; }
    const bool match = verified && compact(m) && c.pdo_fallback && !(c.features & 16u) &&
        c.connected && c.sink && c.pd && !c.quarantined && piano_mca_has(&m, McaType) &&
        m.value[McaType] == PIANO_MCA_TYPE_PD_PPS && piano_mca_has(&m, McaPdState) && m.value[McaPdState] == 2 &&
        piano_mca_has(&m, McaVerify) && !m.value[McaVerify] && piano_mca_has(&m, McaBusVoltage) &&
        m.value[McaBusVoltage] >= 4000000 && !m.hv_fault_latched;
    const uint32_t initial = match ? piano_contract_compact_boot(m.pdo[0][2]) : 0;
    if (bound && (!match || !initial || bootstrap != initial)) {
      piano_contract_drop_offer(&c);
      if (c.pdo_origin == PIANO_CONTRACT_PDO_FIRMWARE) piano_contract_invalidate(&c, PIANO_CONTRACT_CHANGED, 1);
      *this = MippsPdoBinding{};
      return false;
    }
    if (!bound) {
      // Initial binding at the measured 5 V bus: accept either the OS4
      // vendor bootstrap RDO (object 7) or a valid vSafe5V Fixed RDO (object 1
      // matching m.pdo[1], which OS4 keeps on hot-replug after MiPPS succeeds).
      if (!match || !piano_contract_status_fresh(&c, now) || c.connector_event || !initial ||
          (c.rdo != initial && !fixed5vRdo(m, c.rdo)) ||
          m.value[McaBusVoltage] < 4500000 || m.value[McaBusVoltage] > 5500000) return false;
      bootstrap = initial; boundMs = now; bound = true;
    }
    // A confirmed selected object on THIS attach can be reconsidered after
    // withdrawal (or after an SC8541 direct-charge session on object #6 hands
    // back to 5 V). No remembered RDO ever grants voltage or input current.
    if (c.compact_pps && piano_contract_fresh(&c, now) && !c.connector_event &&
        c.pdo_origin == PIANO_CONTRACT_PDO_FIRMWARE && c.protocol == PIANO_CONTRACT_PPS &&
        c.object == 6) {
      const bool buck9 = c.mv == 9000 && piano_contract_compact_9v(c.rdo) &&
                         m.value[McaBusVoltage] >= 8000000 && m.value[McaBusVoltage] <= 9600000;
      const bool cpPps = c.mv >= 8000 && c.mv <= 11000 && c.ma >= 2500 &&
                         m.value[McaBusVoltage] >= 8000000 && m.value[McaBusVoltage] <= 11000000;
      if (buck9 || cpPps) {
        observedNine = true;
        // History of an actual full RDO (>= 2500 mA on object #6), never an authorization to draw it.
        if ((buck9 && c.rdo == 0x63038432u && c.ma == 2500) || (cpPps && m.pdo_raw_ma[0] == 6100u))
          observedFull = true;
      }
    }
    if (c.connector_event) observedNine = observedFull = false;
    uint32_t list[7][3]; sparse(m, list);
    piano_contract_offer_pdos(&c, list, 7, 1);
    c.compact_pps = 1;
    c.compact_pps_max_ma = (m.pdo_raw_ma[0] == 6100u && verified) ? 6100u : 0u;
    return true;
  }
};

// What the owner knows besides the codec, for one decision.
struct LinkView {
  const PianoChargeContract *contract = nullptr;
  bool safetyFresh = false, cpOff = false, dtptValid = false, dtpt = false; // dtpt: a confirmed alert, even if another field is missing
  uint64_t nowMs = 0;
  bool chargerPdUp = false;                   // msm/adsp/charger_pd reports up (PianoQrtr.c's servreg listener)
  uint64_t chargerPdUpMs = 0;                 // when it was seen coming up (nowMs's clock; each up again moves it)
  const GaugeReading *packs = nullptr;        // the two packs' last reading, or none
  bool packsFresh = false;                    // that reading is recent enough to decide with
  uint64_t packsMs = 0;                       // when it was taken (nowMs's clock; 0: not known)
  const PortState *port = nullptr;            // the charger PMIC's Type-C block, or not readable
  const piano_board_temps *board = nullptr;   // PianoThermal's last round, or PianoThermal not there
  const piano_skin_temps *skin = nullptr;     // virtual skin reading for the PPS buck
  uint32_t wakes = 0;                         // system wakes so far
  bool willSleep = false, shutdown = false;   // a handover is asked for
  bool compactNineSeen = false, compactFullSeen = false, compactAwaiting = false;
  bool compactReduced = false;
  bool compactSampling = false;
  bool compactPps = false;                  // selected APDO in a verified OS4 compact list
  bool mippsBusy = false;                     // MiPPS runs or owes its 0x21002 = 0: no voltage step (an authentication)
  bool cpFirst = false;                       // charge/mipps2: the armed pump would start from this 5 V (no 9 V request now)
  bool mippsPending = false;                  // charge/mipps2: MiPPS will run on this attach and has not finished (no 9 V first)
};

struct LinkReadback {
  uint32_t property = 0, written = 0;
  int32_t read = 0;
  bool readable = false, agrees = false;
};

// What one step did.
struct LinkOutcome {
  bool decided = false;
  bool resync = false;            // relink the codec now
  bool waitingPd = false;         // not deciding: charger_pd is not up (once per wait)
  bool waitingBoard = false;      // not deciding: the board configuration is not through (once per link)
  bool planChanged = false;       // the class, a limit, the voltage, charging or the hold differ from the last one reported
  bool handoverReady = false;     // willSleep / shutdown: nothing is left to hand over
  uint32_t events = 0;            // PIANO_CHG_EV_*
  unsigned queued = 0, refused = 0, full = 0;
  uint32_t refusedProperty = 0, refusedValue = 0;
  LinkReadback readback[3];       // the input limit, the enable bit, the bus voltage request
  unsigned readbacks = 0;
};

inline int32_t milliToDeci(int32_t mc) { return mc >= 0 ? mc / 100 : -((-mc + 99) / 100); }

// The bus is our own boost's (usb-host.md section 6.4, Q17): a USB device on the port and the DSP's firmware sourcing VBUS for it.
// A source's Rp on the PMIC's Type-C block never is (a charger, a computer, a dock); else UCSI's fresh status decides (connected and
// we are the provider, not the sink); without one, the PMIC: a sink's Rd (we source). Unknown is never ours.
inline bool ownBus(const PianoChargeContract *c, const PortState *p, uint64_t nowMs)
{
  if (p && p->ok && p->sourceSeen) return false;
  if (c && piano_contract_status_fresh(c, nowMs)) return c->connected && !c->sink;
  return p && p->ok && p->sinkSeen;
}

// The contract's "the gauges' I2C idle" (docs/power.md 4): from the sleep handover's acknowledgement to the wake no report runs (the
// gauges' bit-banged I2C, the Type-C block and the RTC over SPMI), so the freeze cuts none of them in the middle; the report that
// fell due meanwhile runs right after the wake. The codec's DSP traffic is not paused (the DSP stays as it is). update() once per
// pass of the owner's loop: +1 when the reports stop, -1 when they run again, 0 otherwise.
struct SleepReports {
  bool quiet = false;
  int update(bool policyOn, bool handover, bool acknowledged)
  {
    const bool q = policyOn && handover && acknowledged;
    if (q == quiet) return 0;
    quiet = q;
    return q ? 1 : -1;
  }
};

class ChargeLink {
 public:
  PianoChargeConfig cfg{};
  PianoChargeState st{};
  PianoChargePlan plan{};
  PianoChargeInput in{};
  uint32_t decisions = 0, queuedTotal = 0, refusedTotal = 0, answers = 0, resyncs = 0;
  bool hold = false;              // the charging-hold assertion's level
  bool healthRefused = false;     // the thresholds were refused: battery health stays off

  // After piano_mca_init (and the allow_* calls): the policy's configuration, and the codec told to leave its built-in policy out.
  void configure(PianoMca &m, const LinkOptions &o)
  {
    piano_charge_config_default(&cfg);
    cfg.strict_contract = o.strictContract ? 1 : 0;
    cfg.writes = o.writes && m.policy ? 1 : 0;
    cfg.hv = uint8_t(o.hv <= 2 ? o.hv : 0);
    cfg.qc3 = o.qc3 ? 1 : 0;
    cfg.rp = o.rp ? 1 : 0;
    cfg.ramp = o.rp && o.ramp ? 1 : 0;
    cfg.rp_cap_ma = uint16_t(cfg.ramp && o.rpMax ? (o.rpMax > PIANO_CHG_RP_ABS_MAX ? PIANO_CHG_RP_ABS_MAX : o.rpMax) : 0);
    cfg.kick = o.kick ? 1 : 0;
    cfg.hv_order = o.strictContract && o.hvOrder ? 1 : 0;
    cfg.hv_caps = o.strictContract && o.hvCaps ? 1 : 0;
    cfg.qc = o.strictContract && o.qc ? 1 : 0;
    cfg.fv_hot = o.strictContract && o.fvHot ? 1 : 0;
    cfg.own_bus = o.ownBus ? 1 : 0;
    cfg.hv_pdo_step = o.strictContract && o.hvCaps && o.hvPdoStep ? 1 : 0;
    cfg.thermal_high = o.thermalHigh ? 1 : 0;
    cfg.bypass_hv = o.bypassHv ? 1 : 0;
    healthRefused = o.health && piano_charge_config_limit(&cfg, 1, o.stopPct, o.resumePct) != 0;
    piano_charge_init(&st);
    // 0x2003 = 0 through the codec only for battery health's stop and the charging restart's
    piano_mca_use_external_policy(&m, cfg.strict_contract || cfg.limit || cfg.kick, ppsEnabled(),
                                  cfg.qc3 || cfg.qc);
    piano_mca_allow_icl(&m, piano_charge_icl_max(&cfg));   // the codec's bound follows the policy's (1600 unless stepped higher)
    // charge/pd1: the charge current up to the stock 9 V rows (3500) and the warm float (0x2007 = 4400 / 4060) only with their options
    piano_mca_allow_fast(&m, cfg.hv_caps, cfg.fv_hot);
  }

  void syncPpsOption(PianoMca &m) const {m.pps_allowed = m.policy && ppsEnabled();}

  // The charger thermistor's reading was taken while charger_pd was up (at or after it came up this time).
  static bool chargerReadingCounts(const LinkView &v)
  {
    if (!v.chargerPdUp || !v.board) return false;
    const uint64_t age = v.board->age_ms[PIANO_BOARD_TEMP_CHARGER];
    return age <= v.nowMs && v.nowMs - age >= v.chargerPdUpMs;
  }

  static void fill(PianoChargeInput &x, const PianoMca &m, const LinkView &v, bool ownBusGuard = false)
  {
    x = PianoChargeInput();
    x.now_ms = v.nowMs;
    x.generation = m.links;
    x.wakes = v.wakes;
    x.sleep = v.willSleep ? PIANO_CHG_WILL_SLEEP : PIANO_CHG_AWAKE;
    auto has = [&](int f) { return piano_mca_has(&m, f) != 0; };
    if (has(McaBusVoltage)) {x.valid |= PIANO_CHG_IN_BUS; x.bus_mv = m.value[McaBusVoltage] / 1000;}
    if (has(McaBusCurrent)) {x.valid |= PIANO_CHG_IN_IBUS; x.ibus_ma = m.value[McaBusCurrent] / 1000;}
    if (has(McaType)) {x.valid |= PIANO_CHG_IN_TYPE; x.type = m.value[McaType];}
    if (has(McaIcl)) {x.valid |= PIANO_CHG_IN_ICL; x.icl_ma = m.value[McaIcl];}
    if (has(McaChargeEnable)) {x.valid |= PIANO_CHG_IN_ENABLE; x.enable = m.value[McaChargeEnable];}
    if (has(McaTermVolt)) {x.valid |= PIANO_CHG_IN_FV; x.fv_raw = m.value[McaTermVolt];}
    if (has(McaVerify)) {x.valid |= PIANO_CHG_IN_VERIFY; x.verify = m.value[McaVerify];}
    if (v.mippsBusy) {x.valid |= PIANO_CHG_IN_VERIFY; x.verify = 1;}
    x.mipps_pending = (v.mippsPending || v.mippsBusy) ? 1 : 0;
    x.cp_first = v.cpFirst ? 1 : 0;
    if (has(McaTbat)) {x.valid |= PIANO_CHG_IN_TBAT; x.tbat_c = m.value[McaTbat];}
    if (has(McaAiclStatus)) {x.valid |= PIANO_CHG_IN_AICL; x.aicl_ma = m.value[McaAiclStatus];}
    if (has(McaPdos)) {
      x.valid |= PIANO_CHG_IN_PDOS;
      x.pdos = m.pdos < 7 ? m.pdos : 7;
      for (unsigned i = 0; i < x.pdos; ++i)
        for (unsigned k = 0; k < 3; ++k) x.pdo[i][k] = m.pdo[i][k];
    }
    if (v.compactPps && MippsPdoBinding::compact(m)) {
      MippsPdoBinding::sparse(m, x.pdo);
      x.pdos = 7;
      if (v.contract && v.contract->compact_pps && v.contract->object == 6) {
        for (unsigned k = 0; k < 3; ++k) { x.pdo[5][k] = x.pdo[6][k]; x.pdo[6][k] = 0; }
        x.pdos = 6;
      }
    }
    if (v.contract) {
      x.contract_notify_pending = v.contract->notify_pending;
      x.contract_notify_ms = v.contract->notify_ms;
    }
    // cfg.qc's evidence that the partner is no PD source: a fresh status of a connected sink in a non-PD operation mode
    if (v.contract && piano_contract_status_fresh(v.contract, v.nowMs) && v.contract->connected && v.contract->sink &&
        !v.contract->pd)
      x.valid |= PIANO_CHG_IN_NONPD;
    // charge/mipps2: a fresh PD sink status whose RDO does not decode against the firmware's list (a verified MiPPS adapter's vendor
    // object). 0x21011 is the firmware's own list, not the source's objects by position: cp-first2 had RDO object 7 with a 4-entry
    // list whose first slot was no 5000/5000 object, cp-first1 object 7 with 2 entries. So no position test here: any RDO object
    // 1-7 with this cycle's list read. Ubuntu's 5 V PD input (xiaomi_mca_5v_input, xiaomi_mca_pd_5v_ma) never looks at the RDO; the
    // policy gives the class's 5 V row from a 5000/5000 entry at any slot (else 500 mA) and never a contract (no 9 V, PPS or pump).
    if (v.contract && piano_contract_status_fresh(v.contract, v.nowMs) && v.contract->connected && v.contract->sink &&
        v.contract->pd && !v.contract->valid && v.contract->last_error == PIANO_CONTRACT_RDO && (x.valid & PIANO_CHG_IN_PDOS) &&
        x.pdos) {
      const unsigned object = (v.contract->rdo >> 28) & 15u;
      if (object >= 1 && object <= 7) {
        x.valid |= PIANO_CHG_IN_PD_UNMAPPED;
        x.rdo_object = uint8_t(object);
      }
    }
    if (v.contract) x.contract_observing = v.contract->linked && !v.contract->quarantined &&
        v.contract->stage != PianoContractIdle &&
        (v.contract->last_error == PIANO_CONTRACT_OK || v.contract->last_error == PIANO_CONTRACT_CHANGED);
    // Only the selected raw PDO + current RDO grant a contract. MCA triplets
    // remain diagnostics and never authorize a new HV request.
    if (v.contract && piano_contract_fresh(v.contract, v.nowMs)) {
      const PianoChargeContract &c = *v.contract;
      x.valid |= PIANO_CHG_IN_CONTRACT | PIANO_CHG_IN_SOURCE;
      x.contract_generation = c.generation;
      x.contract_link_generation = m.links;
      x.contract_mv = c.mv; x.contract_ma = c.ma; x.contract_protocol = c.protocol; x.contract_object = c.object;
      x.fixed9_ma = x.pps9_ma = 0;
      bool fixed5 = false;
      for (unsigned i = 0; i < c.pdos && i < 7; ++i) {
        const uint32_t raw = c.source_pdo[i];
        if ((raw >> 30) == 0) {
          const uint32_t mv = ((raw >> 10) & 1023) * 50, ma = (raw & 1023) * 10;
          if (mv == 5000 && ma >= 100) fixed5 = true;
          if (mv == 9000 && ma >= 100 && ma <= 5000) x.fixed9_ma = ma;
        } else if ((raw >> 28) == 12) {
          const uint32_t lo = ((raw >> 8) & 255) * 100, hi = ((raw >> 17) & 255) * 100, ma = (raw & 127) * 50;
          if (lo < hi && lo <= 9000 && hi >= 9000 && lo >= 3000 && hi <= 21000 && ma >= 500 && ma <= 5000) {
            // With firmware PDOs, check the selected slot against this cycle's list too. An older UCSI snapshot can
            // outlive a new firmware offer until the next agreeing GET_CONNECTOR_STATUS pair.
            PianoContractDecoded cd{};
            const bool compact = v.compactPps && c.compact_pps && c.pdo_origin == PIANO_CONTRACT_PDO_FIRMWARE &&
                                 MippsPdoBinding::compact(m) &&
                                 ((i == 5 && piano_contract_compact_decode(raw, c.compact_pps_max_ma, c.rdo, 6u, &cd)) ||
                                  (i == 6 && c.rdo == piano_contract_compact_boot(m.pdo[0][2])));
            if (c.compact_pps && !compact) continue;
            const unsigned slot = compact ? 6 : i;
            const bool matches = c.pdo_origin != PIANO_CONTRACT_PDO_FIRMWARE ||
                                 (slot < c.offer_n && piano_contract_firmware_pdo_word(c.offer_pdo[slot][0],
                                      c.offer_pdo[slot][1], c.offer_pdo[slot][2]) == raw);
            if ((x.valid & PIANO_CHG_IN_PDOS) &&
                (i >= x.pdos || piano_contract_firmware_pdo_word(x.pdo[i][0], x.pdo[i][1], x.pdo[i][2]) !=
                  piano_contract_firmware_pdo_word(lo, hi, ma))) continue;
            if (matches && ma > x.pps9_ma) {
              // Keep the requested object check: only #6 is evidenced at 9 V.
              x.pps9_ma = compact && ma > 2500 ? 2500 : ma;
              x.pps9_object = compact ? 6 : uint8_t(i + 1);
              x.compact_full_history = compact && v.compactFullSeen && !c.connector_event && !c.offer_misses &&
                  m.pdo_raw_ma[0] == 6100 && c.mv == 9000 && i == 5 &&
                  ((c.rdo == 0x63038420u && c.ma == 1600) || (c.rdo == 0x63038432u && c.ma == 2500));
              x.compact_sampling = compact && v.compactSampling && i == 6 && c.mv == 5000 &&
                                   c.rdo == 0x7301f441u && !c.connector_event;
            }
          }
        }
      }
      // After a thermal withdrawal or SC8541 handback, the selected fixed contract has only
      // object #1. Reconsider the observed PPS object as a candidate only, after cooling,
      // with the same live firmware offer and its latch. Also allow initial 5 V 3 A Fixed
      // hot-replug RDO (0x1304b12c, c.ma == 3000) on verified 6.1 A MiPPS compact lists.
      // Do not change the current fixed contract or create a second APDO.
      const bool compactHotReplug5v = !v.compactNineSeen && c.ma == 3000 &&
          m.pdo_raw_ma[0] == 6100 && MippsPdoBinding::fixed5vRdo(m, c.rdo);
      const bool compactReturn5v = v.compactNineSeen &&
          ((c.rdo == 0x130280a0u && c.ma == 1600) || MippsPdoBinding::fixed5vRdo(m, c.rdo));
      if (fixed5 && v.compactPps && (compactReturn5v || compactHotReplug5v) && c.compact_pps && !c.connector_event &&
          c.pdo_origin == PIANO_CONTRACT_PDO_FIRMWARE && c.protocol == PIANO_CONTRACT_FIXED &&
          c.pdos == 1 && c.object == 1 && c.mv == 5000 &&
          c.offer_n == 7 && !c.offer_misses && MippsPdoBinding::compact(m) &&
          has(McaPdVerified) && m.value[McaPdVerified] == 1 && !m.hv_fault_latched &&
          has(McaBusVoltage) && m.value[McaBusVoltage] >= 4500000 &&
          (m.value[McaBusVoltage] <= 5500000 || (v.compactAwaiting && m.value[McaBusVoltage] <= 9600000)) &&
          has(McaPdState) && m.value[McaPdState] == 2 && has(McaVerify) && !m.value[McaVerify] &&
          has(McaType) && m.value[McaType] == PIANO_MCA_TYPE_PD_PPS &&
          c.offer_pdo[6][0] == 5000 && c.offer_pdo[6][1] == 11000 && c.offer_pdo[6][2] == m.pdo[0][2] &&
          v.skin && v.skin->version == PIANO_SKIN_TEMPS_VERSION && v.skin->virtual_valid &&
          v.skin->virtual_milli_c >= 0 && (v.skin->virtual_milli_c < 40000 ||
            (v.compactReduced && v.compactFullSeen && m.pdo_raw_ma[0] == 6100 && v.skin->virtual_milli_c < 44000))) {
        // Only nominate the full buck budget after the same cable has held
        // an object #6 full RDO (or on fresh verified 6.1 A 5 V 3 A hot-replug).
        // Policy still checks the live thermal cap, current barrier and new contract.
        x.pps9_ma = !v.compactReduced && (v.compactFullSeen || compactHotReplug5v) && m.pdo_raw_ma[0] == 6100 ? 2500 : 1600;
        x.pps9_object = 6;
      }
      if (fixed5 && has(McaPdState) &&
          piano_mca_pd_sink_ready((PianoMcaAbi)m.abi, m.value[McaPdState],
                                  has(McaOtgBoost) ? m.value[McaOtgBoost] : 0,
                                  has(McaTypecMode) ? m.value[McaTypecMode] : 0,
                                  has(McaType) ? m.value[McaType] : 0, c.rdo) &&
          (!has(McaType) || x.type == PIANO_CHG_T_UNKNOWN || x.type == PIANO_CHG_T_FLOAT ||
           x.type == PIANO_CHG_T_TYPEC || x.type == PIANO_CHG_T_DCP)) {
        x.type = c.protocol == PIANO_CONTRACT_PPS ? PIANO_CHG_T_PPS : PIANO_CHG_T_PD;
        x.valid |= PIANO_CHG_IN_TYPE;
      }
    }
    if (m.board_allowed && m.board_done == 7) x.safety |= PIANO_CHG_SAFE_BOARD;
    if (v.safetyFresh && v.cpOff) x.safety |= PIANO_CHG_SAFE_CP_OFF;
    if (has(McaLpd) && m.value[McaLpd] == 0) x.safety |= PIANO_CHG_SAFE_LPD_DRY;
    if (v.safetyFresh && v.dtptValid && !v.dtpt) x.safety |= PIANO_CHG_SAFE_DTPT;
    if (has(McaLpd) && m.value[McaLpd] != 0) x.faults |= 1;
    if (v.safetyFresh && v.dtpt) x.faults |= 2;
    // the gauges only when both packs read (one charger feeds both)
    if (v.packs && v.packsFresh && v.packs[0].ok && v.packs[1].ok) {
      const GaugeReading &a = v.packs[0], &b = v.packs[1];
      x.valid |= PIANO_CHG_IN_GAUGES;
      x.soc_max_pct = a.socPct > b.socPct ? a.socPct : b.socPct;
      x.soc_min_pct = a.socPct > b.socPct ? b.socPct : a.socPct;
      x.vbat_max_mv = a.voltageMv > b.voltageMv ? a.voltageMv : b.voltageMv;
      x.t_warm_dc = a.tempDeciC > b.tempDeciC ? a.tempDeciC : b.tempDeciC;
      x.t_cool_dc = a.tempDeciC > b.tempDeciC ? b.tempDeciC : a.tempDeciC;
      x.ibat_ma = a.currentMa + b.currentMa;
      x.gauge_ms = v.packsMs;
    }
    if (v.port && v.port->ok) {
      x.valid |= PIANO_CHG_IN_TYPEC;
      x.typec_source = v.port->sourceSeen ? 1 : 0;
      x.rp_ma = v.port->sourceSeen ? rpMilliamps(v.port->rpBits) : 0;
    }
    if (!(x.valid & (PIANO_CHG_IN_CONTRACT | PIANO_CHG_IN_PD_UNMAPPED)) &&
        v.contract && piano_contract_status_fresh(v.contract, v.nowMs) && v.contract->connected && v.contract->sink &&
        v.contract->pd && !v.contract->valid && v.contract->last_error == PIANO_CONTRACT_RDO &&
        (!(x.valid & PIANO_CHG_IN_PDOS) || !x.pdos) &&
        (x.valid & PIANO_CHG_IN_TYPEC) && x.typec_source && x.rp_ma >= 500) {
      const uint32_t rdo = v.contract->rdo;
      const unsigned object = (rdo >> 28) & 15u;
      const uint32_t op_ma = ((rdo >> 10) & 1023u) * 10u;
      const uint32_t lim_ma = (rdo & 1023u) * 10u;
      const bool giveback_ok = (rdo & (1u << 27)) ? (lim_ma <= op_ma) : (lim_ma >= op_ma);
      if (object == 1 && op_ma >= 100 && op_ma <= 3000 && lim_ma >= 100 && lim_ma <= 3000 && giveback_ok) {
        x.valid |= PIANO_CHG_IN_PD_UNMAPPED;
        x.rdo_object = 1;
        x.pd_unmapped_5v_ma = uint16_t(op_ma < x.rp_ma ? op_ma : x.rp_ma);
      }
    }
    if (ownBusGuard && ownBus(v.contract, v.port, v.nowMs)) x.valid |= PIANO_CHG_IN_OWN_BUS;
    // PianoThermal's: each temperature only with its valid bit (missing = unknown, never cool). The charger thermistor only from a
    // reading taken after charger_pd came up: its pin is the DSP firmware's, and before that firmware runs the channel reads the
    // pin's load (59.5-60.8 C at an idle board, 2026-11-12 queue5 P12; PianoThermal also holds it out while the pin is not
    // high-impedance, AdcChannels.h kPinGates).
    if (v.board && v.board->version == PIANO_BOARD_TEMPS_VERSION) {
      static const struct {unsigned index; uint32_t bit;} kMap[] = {
          {PIANO_BOARD_TEMP_BATTERY, PIANO_CHG_IN_NTC}, {PIANO_BOARD_TEMP_CHARGER, PIANO_CHG_IN_CHGR},
          {PIANO_BOARD_TEMP_CONNECTOR, PIANO_CHG_IN_CONN1}, {PIANO_BOARD_TEMP_CONNECTOR2, PIANO_CHG_IN_CONN2}};
      int32_t *const dst[] = {&x.t_ntc_dc, &x.t_chgr_dc, &x.t_conn1_dc, &x.t_conn2_dc};
      for (unsigned i = 0; i < 4; ++i) {
        if (!(v.board->valid & (1u << kMap[i].index))) continue;
        if (kMap[i].index == PIANO_BOARD_TEMP_CHARGER && !chargerReadingCounts(v)) continue;
        x.valid |= kMap[i].bit;
        *dst[i] = milliToDeci(v.board->milli_c[kMap[i].index]);
      }
    }
    if (v.skin && v.skin->version == PIANO_SKIN_TEMPS_VERSION && v.skin->virtual_valid) {
      const int32_t dc = milliToDeci(v.skin->virtual_milli_c);
      if (dc > -400 && dc < 1250) {
        x.valid |= PIANO_CHG_IN_SKIN;
        x.t_skin_dc = int16_t(dc);
      }
    }
  }

  // A sleep handover only has 2 s. The periodic UCSI poll may be 5 s
  // away, even after an acknowledged withdrawal and a 5 V MCA readback.
  // Queue one normal status pair; only its real replies can confirm 5 V.
  bool refreshSleep5V(const PianoMca &m, PianoChargeContract &c) const
  {
    if (!cfg.strict_contract || !st.sleeping || !st.attached || st.handover_fault ||
        st.volt_set_prop != PIANO_CHG_PD_FIXED || st.volt_set_value != 5000 ||
        !piano_mca_has(&m, McaBusVoltage) || m.value[McaBusVoltage] < 4500000 ||
        m.value[McaBusVoltage] > 5500000 || m.hv_fault_latched ||
        !c.linked || !c.initialized || c.quarantined || !c.connected || !c.sink ||
        !c.pd || !c.valid || c.mv != 9000 || c.connector_event || c.notify_pending) return false;
    piano_contract_refresh(&c);
    return true;
  }

  // A decision is due: a codec cycle ended since the last one, or (handing over) the first time and after each write answer.
  bool due(const PianoMca &m, const LinkView &v) const
  {
    if (!m.external) return false;
    if (force_ || m.cycles != lastCycles_ || v.wakes != st.wakes) return true;
    const bool handover = v.willSleep || v.shutdown;
    if (!handover && v.nowMs != in.now_ms && piano_charge_pps_due(&st, v.nowMs)) return true;
    return handover && (!lastHandover_ || answers != answersAtDecision_);
  }

  void step(PianoMca &m, const LinkView &v, LinkOutcome &o)
  {
    o = LinkOutcome();
    if (!m.external) return;
    const bool handover = v.willSleep || v.shutdown;
    if (!v.chargerPdUp) {
      if (st.volt_want_prop == PIANO_CHG_PPS) cancelQueued(m);
      if (!pdNoted_) {pdNoted_ = true; o.waitingPd = true;}
      if (handover) o.handoverReady = !st.disabled && !st.pending;
      hold = false;
      return;
    }
    pdNoted_ = false;
    if (m.links != boardLinks_) {boardLinks_ = m.links; boardNoted_ = false;}
    if (!piano_mca_board_settled(&m)) {
      if (!boardNoted_) {boardNoted_ = true; o.waitingBoard = true;}
      if (handover) o.handoverReady = false;
      return;
    }
    if (!due(m, v)) {
      o.handoverReady = handover && lastHandover_ && plan.sleep_ready && !m.queued && !m.sent_write;
      return;
    }
    force_ = false;
    const bool newCycle = m.cycles != lastCycles_;
    lastCycles_ = m.cycles;
    lastHandover_ = handover;
    answersAtDecision_ = answers;
    const bool buckPps = st.volt_want_prop == PIANO_CHG_PPS;
    syncPpsOption(m);
    const bool wasOwnBus = (in.valid & PIANO_CHG_IN_OWN_BUS) != 0;
    fill(in, m, v, cfg.own_bus != 0);
    if (!wasOwnBus && (in.valid & PIANO_CHG_IN_OWN_BUS)) cancelQueued(m);
    if (v.shutdown) piano_charge_shutdown(&cfg, &in, &st, &plan);
    else piano_charge_decide(&cfg, &in, &st, &plan);
    if (buckPps && (handover || st.volt_want_prop != PIANO_CHG_PPS ||
                    !(in.valid & PIANO_CHG_IN_CONTRACT))) cancelQueued(m);
    decisions++;
    o.decided = true;
    o.events = plan.events;
    if (newCycle) readBack(m, o);
    if (plan.resync && !v.shutdown) {
      // the writes go to the new generation instead (the policy forgets this one when the generation moves)
      o.resync = true;
      resyncs++;
      for (auto &r : rb_) r = Pending();
      hold = false;
      return;
    }
    for (unsigned i = 0; i < plan.writes; ++i) {
      const PianoChargeWrite &w = plan.write[i];
      const int r = piano_mca_queue(&m, w.property, w.value, w.bytes);
      if (!r) {o.queued++; queuedTotal++; continue;}
      if (r == -2) {o.full++; continue;}   // left pending: the policy plans it again after 10 s
      piano_charge_ack(&st, w.property, w.value, -1);
      o.refused++;
      refusedTotal++;
      o.refusedProperty = w.property;
      o.refusedValue = w.value;
    }
    hold = plan.hold_awake && !handover;
    o.handoverReady = handover && plan.sleep_ready;
    if (plan.cls != shown_.cls || plan.icl_ma != shown_.icl || plan.fcc_ma != shown_.fcc || plan.hv != shown_.hv ||
        plan.charge != shown_.charge || plan.icl_why != shown_.why || (hold ? 1 : 0) != shown_.hold) {
      shown_ = {plan.cls, plan.hv, plan.charge, plan.icl_why, uint8_t(hold ? 1 : 0), plan.icl_ma, plan.fcc_ma};
      o.planChanged = true;
    }
  }

  void requestDecision() {force_ = true;}

  // A configuration/contract change revokes unsent policy writes. The single
  // already-sent transaction is still matched and its ACK reported; board
  // setup is never cancelled. No stale unsent enable/HV/up-current escapes.
  // When preserveCp is set (an active SC8541 session whose own PPS step caused
  // a UCSI contract generation bump), keep the pump's queued PPS/QC request.
  void cancelQueued(PianoMca &m, bool preserveCp = false)
  {
    unsigned dst = m.sent_write ? 1 : 0;
    for (unsigned i = dst; i < m.queued; ++i) {
      const uint32_t prop = m.queue[i].property;
      if (prop == PIANO_MCA_CP_STATE || prop == PIANO_MCA_OTG_CFG || prop == PIANO_MCA_CID_CFG ||
          (preserveCp && (prop == PIANO_MCA_PPS || prop == PIANO_MCA_QC_PULSE))) {
        m.queue[dst++] = m.queue[i];
      } else {
        const int slot = prop == PIANO_CHG_ENABLE ? PIANO_CHG_S_ENABLE : prop == PIANO_CHG_FCC ? PIANO_CHG_S_FCC :
                         prop == PIANO_CHG_ICL ? PIANO_CHG_S_ICL : prop == PIANO_CHG_FV ? PIANO_CHG_S_FV :
                         prop == PIANO_CHG_PD_FIXED || prop == PIANO_CHG_PPS ? PIANO_CHG_S_VOLT : -1;
        if (slot >= 0) st.pending &= uint8_t(~(1u << slot));
        // Cancellation is not a firmware refusal. An unsent stop alone
        // creates no right to lift a firmware-owned disable afterwards.
        if (prop == PIANO_CHG_ENABLE && !m.queue[i].value && !disableObligation_) st.disabled = 0;
        force_ = true;
      }
    }
    m.queued = uint8_t(dst);
  }

  // Called only when the owner hands this serialized request to GLINK.
  void sent(const PianoMca &m)
  {
    if (m.sent_write && m.queued && m.queue[0].property == PIANO_CHG_ENABLE && !m.queue[0].value)
      disableObligation_ = true;
  }

  // The codec answered a write (McaWritten): the policy learns the result; a taken limit, enable or voltage is read back next cycle.
  void answered(const PianoMca &m, uint64_t now = 0, bool late = false)
  {
    if (!m.external) return;
    if (m.last_property == PIANO_MCA_PPS && late) return;   // a timed-out renew cannot extend the PPS deadline
    answers++;
    const int32_t result = m.last_property == PIANO_MCA_PPS && piano_charge_pps_expired(&st, now) ? -60 : m.last_result;
    piano_charge_ack(&st, m.last_property, m.last_value, result);
    if (result) return;
    if (m.last_property == PIANO_CHG_ENABLE) disableObligation_ = m.last_value == 0;
    const int slot = m.last_property == PIANO_MCA_ICL ? 0 : m.last_property == PIANO_MCA_CHARGE_ENABLE ? 1
                     : m.last_property == PIANO_MCA_PD_FIXED || m.last_property == PIANO_MCA_PPS ? 2 : -1;
    if (slot >= 0) rb_[slot] = Pending{m.last_property, m.last_value, m.cycles, true};
  }

  // The owner's timer gave up on the request in flight: a write's goes to the policy as no answer (-60, a refusal).
  void timeout(PianoMca &m)
  {
    const bool write = m.in_flight && m.sent_write;
    piano_mca_timeout(&m);
    if (write) answered(m);
  }

 private:
  bool ppsEnabled() const {return !healthRefused && piano_charge_pps_enabled(&cfg);}
  struct Pending {uint32_t property = 0, value = 0, cycle = 0; bool armed = false;};
  struct Shown {uint8_t cls = 0xff, hv = 0xff, charge = 0xff, why = 0xff, hold = 0xff; uint32_t icl = 0, fcc = 0;};
  uint32_t lastCycles_ = 0, answersAtDecision_ = 0, boardLinks_ = 0;
  bool force_ = false, disableObligation_ = false;
  bool lastHandover_ = false, pdNoted_ = false, boardNoted_ = false;
  Pending rb_[3];
  Shown shown_;

  void readBack(const PianoMca &m, LinkOutcome &o)
  {
    for (Pending &p : rb_) {
      if (!p.armed || m.cycles <= p.cycle || o.readbacks >= 3) continue;
      LinkReadback &r = o.readback[o.readbacks++];
      r.property = p.property;
      r.written = p.value;
      if (p.property == PIANO_MCA_ICL) {
        r.readable = piano_mca_has(&m, McaIcl) != 0;
        r.read = m.value[McaIcl];
        r.agrees = r.readable && r.read <= int32_t(p.value) + 50 && r.read + 50 >= int32_t(p.value);
      } else if (p.property == PIANO_MCA_CHARGE_ENABLE) {
        r.readable = piano_mca_has(&m, McaChargeEnable) != 0;
        r.read = m.value[McaChargeEnable];
        r.agrees = r.readable && r.read == int32_t(p.value);
      } else {
        // the bus voltage request: 9 V counts in 8.0-9.6 V, 5 V below 6 V (the PPS word asks for 9 V)
        r.readable = piano_mca_has(&m, McaBusVoltage) != 0;
        r.read = m.value[McaBusVoltage] / 1000;
        const bool nine = p.property == PIANO_MCA_PPS || p.value == 9000;
        r.agrees = r.readable && (nine ? r.read >= 8000 && r.read <= 9600 : r.read < 6000);
      }
      p.armed = false;
    }
  }
};

}  // namespace pianopower
#endif
