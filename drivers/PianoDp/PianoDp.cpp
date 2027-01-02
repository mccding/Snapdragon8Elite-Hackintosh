// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDp: USB-C DisplayPort Alt Mode for macOS 27 on piano (SM8750), native at EL1.
//
// Runtime levels (boot-arg piano-dp=N; without piano-dp probe() declines and maps nothing):
//   piano-dp=1  Read-only D1 survey (DpSurvey.h with SM8750 HW_CTL AHB gate rule) + D2 PMIC GLINK
//               USB-C port event decoding & logging. Zero MMIO stores.
//   piano-dp=2  + Hardware bringup (DpMmioIo.h): QMP combo PHY lease via PianoPower QmpComboArbiter,
//               DIO4485 SBU mux (default piano-dp-mux-keep-usb2=1 preserving D+/D-), DISPCC DP clocks,
//               mdss_dp0 AUX/DPCD/EDID, TPS1..TPS4 link training (default HBR2; opt-in piano-dp-hbr3=1
//               with automatic fallback to HBR2), IRQ_HPD handling, optional Audio SDP (piano-dp-audio=1).
//   piano-dp=3  + Full external display scanout: configures PianoDpu orthogonal external pipe
//               (CTL1 / DMA2+DMA3 / LM2+LM3 / MERGE_3D_1 / INTF0 widebus_en=1) and notifies
//               NativeGopDisplayExternal via PianoDpScanout platform function.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <PianoAdspContract.h>
#include <PianoDio4485Mux.h>
#include <PianoUsbComboLease.h>
#include <PianoDpScanout.h>
#include "DpSurvey.h"
#include "DpPort.h"
#include "DpFake.h"
#include "DpHotplug.h"
#include "DpMmioIo.h"

using namespace pianodp;

extern "C" {
volatile int32_t piano_dp_stage = 0;
}

namespace {

struct Args {
  uint32_t level, survey, raw, delay;
  uint32_t mux, keepUsb2, hbr3, y420, audio, widebus, tpg;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("piano-dp", 0);
  gArgs.survey = bootArg("piano-dp-survey", 1);
  gArgs.raw = bootArg("piano-dp-raw", 16);
  if (gArgs.raw > 1000) gArgs.raw = 1000;
  gArgs.delay = bootArg("piano-dp-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.mux = bootArg("piano-dp-mux", gArgs.level >= 2 ? 1u : 0u);
  gArgs.keepUsb2 = bootArg("piano-dp-mux-keep-usb2", 1u);
  gArgs.hbr3 = bootArg("piano-dp-hbr3", 0u);
  gArgs.y420 = bootArg("piano-dp-y420", 0u);
  gArgs.audio = bootArg("piano-dp-audio", 0u);
  gArgs.widebus = bootArg("piano-dp-widebus", 1u);
  gArgs.tpg = bootArg("piano-dp-tpg", 0u);
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[480];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoDp: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_dp_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}

inline void wr32(uintptr_t a, uint32_t v)
{
  __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(a) : "memory");
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 64;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  return rd32(va + uintptr_t(pa & 0xfff));
}

// Runtime-gated store helper: strictly refuses any write when piano-dp < 2 or outside allowed DP/QMP/DISPCC windows.
bool dpWriteAllowedPa(uint64_t pa)
{
  if (gArgs.level < 2 || (pa & 3u)) return false;
  if (pa >= kDpAhb && pa < kDpEnd) return true;
  if (pa >= pianousbhost::kQmp && pa < pianousbhost::kQmp + pianousbhost::kQmpBytes) return true;
  if (pa >= pianodpu::kDispCc + 0x8040u && pa < pianodpu::kDispCc + 0x8260u) return true;
  return false;
}

void store(uint64_t pa, uint32_t v)
{
  if (!dpWriteAllowedPa(pa)) return;
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return;
  }
  wr32(va + uintptr_t(pa & 0xfff), v);
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

struct KernelDpHal {
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(unsigned us) { IODelay(us); }
  void sleepMs(unsigned ms) { IOSleep(ms); }

  bool acquireDpLease(bool pinD, bool reversed, bool keepUsb2, PianoQmpComboPlan &out)
  {
    const int rc = pinD ? piano_qmp_combo_acquire_dp2(reversed, keepUsb2, &out)
                        : piano_qmp_combo_acquire_dp4(reversed, keepUsb2, &out);
    return rc == 0 && out.admitted != 0;
  }

  bool releaseDpLease(bool pinD, bool verified, PianoQmpComboExit *out)
  {
    const int rc = pinD ? piano_qmp_combo_release_dp2(verified, out)
                        : piano_qmp_combo_release_dp4(verified, out);
    return rc == 0;
  }

  void markResetDone() { piano_qmp_combo_mark_reset_done(); }

  bool setDioMode(bool dp, bool usb, uint8_t ori)
  {
    const int rc = piano_dio4485_set_dp_mode(dp, usb, ori);
    if (rc != 0) note("dio4485 set dp=%u usb=%u ori=%u returned %d", unsigned(dp), unsigned(usb), unsigned(ori), rc);
    return rc == 0;
  }
};

const char *onOff(uint32_t cbcr) { return pianodpu::branchOn(cbcr) ? "on" : "off"; }

__attribute__((noinline)) void reportGate(const Survey &s)
{
  const pianodpu::ClockGate &g = s.mdss;
  note("gate: %s (gcc disp ahb %08x, dispcc mdss gdsc %08x ahb %08x mdp %08x)", g.why, g.gccDispAhb, g.gdsc, g.ahb, g.mdp);
  if (!s.clocks.read) {
    note("dispcc dp clocks: not read (GCC's display AHB clock is off)");
    return;
  }
  const DpClocks &c = s.clocks;
  note("dispcc dp branches: aux %08x (%s) link %08x (%s) link_intf %08x (%s) pixel0 %08x (%s)", c.aux, onOff(c.aux),
       c.link, onOff(c.link), c.linkIntf, onOff(c.linkIntf), c.pixel0, onOff(c.pixel0));
}

__attribute__((noinline)) void reportCtrl(const Survey &s)
{
  const DpCtrl &d = s.ctrl;
  if (!d.core) {
    note("dp controller: %s", d.why);
    return;
  }
  const Version v = hwVersion(d.hwVersion);
  note("dp ahb: hw version %08x (%u.%u.%u), sw reset %08x, phy ctrl %08x, clk ctrl %08x active %08x",
       d.hwVersion, v.major, v.minor, v.step, d.swReset, d.phyCtrl, d.clkCtrl, d.clkActive);
  note("dp aux: hpd ctrl %08x (%s), hpd int status %08x (%s), aux ctrl %08x (%s), status %08x",
       d.hpdCtrl, (d.hpdCtrl & 1u) ? "on" : "off", d.hpdIntStatus, hpdStateName(hpdState(d.hpdIntStatus)),
       d.auxCtrl, (d.auxCtrl & 1u) ? "enabled" : "disabled", d.auxStatus);
}

__attribute__((noinline)) void reportPhy(const Survey &s)
{
  const pianousbhost::Clocks &c = s.usb;
  if (!s.phy.read) {
    note("qmp: not read (usb3 phy gdsc %08x, aux %08x, com_aux %08x)", c.phyGdsc, c.aux, c.comAux);
    return;
  }
  const DpPhy &p = s.phy;
  const pianousbhost::Qmp &q = p.com;
  char pd[64];
  pdCtlText(p.pdCtl, pd, sizeof pd);
  note("qmp dp_com: mode %08x (%s), typec %08x, reset ovrd %08x; dp phy pd_ctl %08x (%s) mode %08x status %08x",
       q.phyMode, pianousbhost::qmpModeName(q.phyMode), q.typec, q.resetOvrd, p.pdCtl, pd, p.mode, p.status);
}

__attribute__((noinline)) void reportPath(const Survey &s, char *summary, size_t size)
{
  using namespace pianodpu;
  const SecondPath &p = s.path;
  if (!p.read) {
    note("dpu dp side: not read (the display gate is closed)");
    snprintf(summary, size, "dpu not read");
    return;
  }
  const PathView v = viewPath(p);
  note("dpu verdict: panel ctl%d lm %#x; dp ctl%d lm pair %d merge_3d1 %s intf0 %s (%s)",
       v.panelCtl, v.panelLms, v.dpCtl, v.dpLmPair, v.merge3d1Free ? "free" : "taken",
       v.intf0Running ? "running" : v.intf0Free ? "free" : "taken",
       v.fourK ? "4K dual-LM ready" : "2560 single-LM or busy");
  snprintf(summary, size, "panel ctl%d lm %#x; dp ctl%d lm pair %d merge_3d1 %s intf0 %s", v.panelCtl, v.panelLms,
           v.dpCtl, v.dpLmPair, v.merge3d1Free ? "free" : "taken",
           v.intf0Running ? "running" : v.intf0Free ? "free" : "taken");
}

__attribute__((noinline)) void reportPins(const Survey &s)
{
  using namespace pianousbhost;
  const PinDecode o = decodePin(s.pins.orientation.cfg, s.pins.orientation.io);
  note("pins: gpio%u (Type-C orientation) in %u (%s), pull %s",
       kGpioOrientation, o.in, o.in ? "reverse" : "normal or none", pullName(o.pull));
}

void reportGatesAgain(const Survey &s, const char *why)
{
  note("%s: dispcc dp aux %s link %s pixel0 %s; dp controller %s; qmp %s; intf0 %s",
       why, s.clocks.read ? onOff(s.clocks.aux) : "?", s.clocks.read ? onOff(s.clocks.link) : "?",
       s.clocks.read ? onOff(s.clocks.pixel0) : "?", s.ctrl.core ? "clocked" : "not clocked",
       s.phy.read ? pianousbhost::qmpModeName(s.phy.com.phyMode) : "not read",
       s.path.read ? (pianodpu::viewIntf(s.path.intf[0]).enabled ? "running" : "off") : "?");
}

void reportFake()
{
  FakeArgs a;
  a.dp = gArgs.level;
  a.plug = bootArg("piano-dp-fake", 0);
  a.boot = bootArg("piano-dp-fake-boot", 0);
  a.unplug = bootArg("piano-dp-fake-unplug", 0);
  a.cycles = bootArg("piano-dp-fake-cycles", 0);
  a.primary = bootArg("piano-dp-fake-primary", 0);
  char mode[32] = {}, mm[32] = {};
  if (PE_parse_boot_arg_str("piano-dp-fake-mode", mode, sizeof mode)) a.mode = mode;
  if (PE_parse_boot_arg_str("piano-dp-fake-mm", mm, sizeof mm)) a.mm = mm;
  const FakeConfig c = fakeConfig(a);
  if (c.armed)
    note("D6 fake display armed: %ux%u@%u, %ux%u mm", c.width, c.height, c.hz, c.widthMm, c.heightMm);
}

const char *hotplugStatusName(DpHotplugStatus st)
{
  switch (st) {
    case DpHotplugStatus::Disconnected: return "disconnected";
    case DpHotplugStatus::Active: return "active";
    case DpHotplugStatus::InvalidPinLanes: return "invalid-pin-lanes";
    case DpHotplugStatus::EdidAuxError: return "edid-aux-error";
    case DpHotplugStatus::BadEdid: return "bad-edid";
    case DpHotplugStatus::TrainFailed: return "train-failed";
    case DpHotplugStatus::NoMode: return "no-mode";
    case DpHotplugStatus::StreamFailed: return "stream-failed";
    case DpHotplugStatus::NoSink: return "no-sink";
    case DpHotplugStatus::UnsupportedTopology: return "unsupported-topology";
    default: return "?";
  }
}

IOService *findSiblingPlatformChild(IOService *provider, const char *className)
{
  if (!provider) return nullptr;
  OSIterator *it = provider->getClientIterator();
  if (!it) return nullptr;
  IOService *found = nullptr;
  while (OSObject *obj = it->getNextObject()) {
    IOService *svc = OSDynamicCast(IOService, obj);
    if (svc && svc->metaCast(className)) {
      svc->retain();
      found = svc;
      break;
    }
  }
  it->release();
  return found;
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class PianoDp : public IOService {
  OSDeclareDefaultStructors(PianoDp)

  static constexpr unsigned kRing = 16;
  IOSimpleLock *fLock = nullptr;
  IOLock *fScanoutLock = nullptr;
  Survey *fSurvey = nullptr;
  KernelDpHal *fHal = nullptr;
  DpMmioIo<KernelDpHal> *fMmio = nullptr;
  DpHotplug *fHotplug = nullptr;
  IOService *fDpu = nullptr;
  const OSSymbol *fDpuExtSym = nullptr;
  PianoDpHotplugCallback fScanoutCb = nullptr;
  void *fScanoutCtx = nullptr;
  PianoDpHotplugEvent fLastEvent{};
  PianoPortEvent fRing[kRing];
  unsigned fHead = 0, fCount = 0;
  uint32_t fDropped = 0, fDroppedLogged = 0;
  PortState fPorts[kPorts];
  uint32_t fEvents = 0, fInvalid = 0;
  bool fResurveyed = false;
  bool fLinkUp = false;

  static void thread(void *self, wait_result_t);
  static void portEvent(void *context, const PianoPortEvent *event);
  void run();
  void runSurvey(bool full);
  void handle(const PianoPortEvent &e);
  void handleBringup(unsigned port, bool irq);
  void handleTeardown(unsigned port);
  void notifyScanout(const PianoDpHotplugEvent &ev);
  bool callDpuExternal(uint32_t op, const PianoDpHotplugEvent *ev);
  void logRaw(const PianoPortEvent &e);
  void publishPort(unsigned port);
  void publishLink(const char *status);
  void publishStream();
  void publishDiag(const char *tag, DpHotplugStatus st);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void free() override;
  using IOService::callPlatformFunction;
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};

OSDefineMetaClassAndStructors(PianoDp, IOService)

IOService *PianoDp::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoDp::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: piano-dp=%u mux=%u keep-usb2=%u hbr3=%u y420=%u audio=%u widebus=%u tpg=%u",
       gArgs.level, gArgs.mux, gArgs.keepUsb2, gArgs.hbr3, gArgs.y420, gArgs.audio, gArgs.widebus, gArgs.tpg);
  reportFake();
  setProperty("piano-dp", gArgs.level, 32);
  fLock = IOSimpleLockAlloc();
  fScanoutLock = IOLockAlloc();
  fSurvey = static_cast<Survey *>(IOMalloc(sizeof(Survey)));
  if (gArgs.level >= 2) {
    fHal = static_cast<KernelDpHal *>(IOMalloc(sizeof(KernelDpHal)));
    fHotplug = static_cast<DpHotplug *>(IOMalloc(sizeof(DpHotplug)));
    fMmio = static_cast<DpMmioIo<KernelDpHal> *>(IOMalloc(sizeof(DpMmioIo<KernelDpHal>)));
    if (fHal) bzero(fHal, sizeof(KernelDpHal));
    if (fHotplug) bzero(fHotplug, sizeof(DpHotplug));
    if (fMmio && fHal) {
      bzero(fMmio, sizeof(DpMmioIo<KernelDpHal>));
      DpBringupPolicy pol{};
      pol.allowHbr3 = gArgs.hbr3 != 0;
      pol.allowY420 = gArgs.y420 != 0;
      pol.allowAudio = gArgs.audio != 0;
      pol.keepUsb2 = gArgs.keepUsb2 != 0;
      pol.dpMux = gArgs.mux != 0;
      pol.widebus = gArgs.widebus != 0;
      pol.enableTpg = gArgs.tpg != 0;
      pol.deferSendVideo = (gArgs.level >= 3 && gArgs.tpg == 0);
      fMmio->init(fHal, pol);
    }
    fDpuExtSym = OSSymbol::withCStringNoCopy(kPianoDpuExternalFunction);
    fLastEvent.size = sizeof(fLastEvent);
    fLastEvent.version = kPianoDpScanoutVersion;
    registerService();
  }
  thread_t t = nullptr;
  if (!fLock || !fScanoutLock || !fSurvey || kernel_thread_start(&PianoDp::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, !fSurvey ? "no survey buffer" : "no thread");
    return true;
  }
  thread_deallocate(t);
  return true;
}

void PianoDp::free()
{
  if (fMmio) { IOFree(fMmio, sizeof(DpMmioIo<KernelDpHal>)); fMmio = nullptr; }
  if (fHotplug) { IOFree(fHotplug, sizeof(DpHotplug)); fHotplug = nullptr; }
  if (fHal) { IOFree(fHal, sizeof(KernelDpHal)); fHal = nullptr; }
  if (fSurvey) { IOFree(fSurvey, sizeof(Survey)); fSurvey = nullptr; }
  if (fDpu) { fDpu->release(); fDpu = nullptr; }
  if (fDpuExtSym) { fDpuExtSym->release(); fDpuExtSym = nullptr; }
  if (fScanoutLock) { IOLockFree(fScanoutLock); fScanoutLock = nullptr; }
  if (fLock) { IOSimpleLockFree(fLock); fLock = nullptr; }
  IOService::free();
}

IOReturn PianoDp::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
  if (name && name->isEqualTo(kPianoDpScanoutFunction)) {
    auto *req = static_cast<PianoDpScanoutRequest *>(p1);
    if (!req || req->size < sizeof(PianoDpScanoutRequest) || req->version != kPianoDpScanoutVersion)
      return kIOReturnBadArgument;
    if (!fScanoutLock) return kIOReturnNotReady;
    IOLockLock(fScanoutLock);
    if (req->op == kPianoDpScanoutRegister) {
      fScanoutCb = req->callback;
      fScanoutCtx = req->context;
      req->current = fLastEvent;
      setProperty("piano-dp-client", 1ULL, 32);
      note("scanout client registered (connected=%u %ux%u@%u)",
           fLastEvent.connected, fLastEvent.width, fLastEvent.height, fLastEvent.hz);
    } else if (req->op == kPianoDpScanoutUnregister) {
      fScanoutCb = nullptr;
      fScanoutCtx = nullptr;
      setProperty("piano-dp-client", 0ULL, 32);
    } else if (req->op == kPianoDpScanoutQuery) {
      req->current = fLastEvent;
    } else {
      IOLockUnlock(fScanoutLock);
      return kIOReturnBadArgument;
    }
    IOLockUnlock(fScanoutLock);
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

void PianoDp::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-dp");
  static_cast<PianoDp *>(self)->run();
}

void PianoDp::portEvent(void *context, const PianoPortEvent *event)
{
  PianoDp *self = static_cast<PianoDp *>(context);
  IOSimpleLockLock(self->fLock);
  if (self->fCount < kRing) {
    self->fRing[(self->fHead + self->fCount) % kRing] = *event;
    self->fCount++;
  } else {
    self->fDropped++;
  }
  IOSimpleLockUnlock(self->fLock);
  thread_wakeup((event_t)self);
}

__attribute__((noinline)) void PianoDp::runSurvey(bool full)
{
  if (!fSurvey) return;
  bzero(fSurvey, sizeof(Survey));
  Survey &s = *fSurvey;
  s.ctrl.why = "";
  // SM8750 GCC_DISP_AHB_CBCR has HW_CTL set (0x88000003); accept Linux/PianoDpu HW-gated rule!
  survey(s, load, true);
  if (full) {
    reportGate(s);
    reportCtrl(s);
    reportPhy(s);
    char summary[160];
    reportPath(s, summary, sizeof summary);
    reportPins(s);
    char line[240];
    snprintf(line, sizeof line, "dp %s; qmp %s; %s", s.ctrl.core ? "clocked" : "not clocked",
             s.phy.read ? pianousbhost::qmpModeName(s.phy.com.phyMode) : "not read", summary);
    setProperty("piano-dp-survey", line);
    const Version v = s.ctrl.core ? hwVersion(s.ctrl.hwVersion) : Version{0, 0, 0};
    const PathView pv = s.path.read ? viewPath(s.path) : PathView{};
    const pianousbhost::PinDecode ori = pianousbhost::decodePin(s.pins.orientation.cfg, s.pins.orientation.io);
    char hw[240];
    snprintf(hw, sizeof hw,
             "hw=%u.%u.%u mdss=%u aux=%u link=%u px0=%u qmp=%s pd=%#04x ctl=%d lm=%d m3d1=%u intf0=%u ori=%u",
             v.major, v.minor, v.step, unsigned(s.mdss.readable),
             unsigned(s.clocks.read && pianodpu::branchOn(s.clocks.aux)),
             unsigned(s.clocks.read && pianodpu::branchOn(s.clocks.link)),
             unsigned(s.clocks.read && pianodpu::branchOn(s.clocks.pixel0)),
             s.phy.read ? pianousbhost::qmpModeName(s.phy.com.phyMode) : "off",
             s.phy.read ? (s.phy.pdCtl & 0xffu) : 0u,
             pv.dpCtl, pv.dpLmPair, unsigned(pv.merge3d1Free), unsigned(pv.intf0Free), ori.in);
    setProperty("piano-dp-hw", hw);
    setProperty("piano-dp-stage", uint64_t(piano_dp_stage), 32);
    note("summary: %s", line);
  } else {
    reportGatesAgain(s, "after HPD high, read again");
  }
  note("%s: %u MMIO loads; %u pages mapped, %u map failures", full ? "survey done" : "re-read done", s.loads, gPageCount,
       gMapFailures);
  if (gArgs.level < 2) unmapAll();
}

void PianoDp::publishLink(const char *status)
{
  char buf[200];
  if (fLinkUp && fLastEvent.connected) {
    snprintf(buf, sizeof buf, "%s %ux%u@%u %uMHz/%uL widebus=%u qmp=%#x",
             status, fLastEvent.width, fLastEvent.height, fLastEvent.hz,
             fLastEvent.linkRateKhz / 1000u, fLastEvent.lanes, fLastEvent.widebus,
             piano_qmp_combo_word());
  } else {
    snprintf(buf, sizeof buf, "%s qmp=%#x", status, piano_qmp_combo_word());
  }
  setProperty("piano-dp-link", buf);
  setProperty("piano-dp-stage", uint64_t(piano_dp_stage), 32);
}

void PianoDp::publishStream()
{
  if (!fMmio) return;
  const DpBringupState &ms = fMmio->state();
  char buf[384];
  snprintf(buf, sizeof buf,
           "vRdy=%u mlRdy=%#x intr2=%#x clkAct=%#x px0=%#x tu=%#x vb1=%#x vb2=%#x mvid=%#x nvid=%#x p0=%#x misr=%#x/%#x/%#x crc=%#x/%#x post=%u:%02x%02x%02x%02x%02x%02x",
           ms.videoReadyOk, ms.lastMlReady, ms.lastIntr2, ms.lastClkActive, ms.lastPx0Cbcr,
           ms.lastTuReg, ms.lastVb1Reg, ms.lastVb2Reg, ms.lastMvidReg, ms.lastNvidReg, ms.lastP0CfgReg,
           ms.lastMisrR, ms.lastMisrG, ms.lastMisrB, ms.lastCrcRg, ms.lastCrcB,
           ms.postDpcdOk, ms.postDpcd[0], ms.postDpcd[1], ms.postDpcd[2], ms.postDpcd[3], ms.postDpcd[4], ms.postDpcd[5]);
  setProperty("piano-dp-stream", buf);
}

void PianoDp::publishDiag(const char *tag, DpHotplugStatus st)
{
  if (!fMmio || !fHotplug) return;
  const DpBringupState &ms = fMmio->state();
  const DpReceiverCaps &rc = fHotplug->caps();
  char buf[448];
  snprintf(buf, sizeof buf,
           "tag=%s st=%s act=%u qmp=%#x com=%#x/%#x/%#x/%#x/%#x dpcd=%#x/%u/%uL edid=%zu d0=%u try=%u/%uL phyFail=%u patRdy=%u idle=%u clkAct=%#x lnk=%#x/%#x ml=%#x/%#x/%#x ls=%02x%02x%02x%02x%02x%02x aux=%u/%u/%u",
           tag, hotplugStatusName(st), unsigned(ms.comPlan.com_action), piano_qmp_combo_word(),
           ms.comModeRd & 0xffu, ms.comSwRstRd & 0xffu, ms.comPwrdnRd & 0xffu,
           ms.comTypecRd & 0xffu, ms.comOvrdRd & 0xffu,
           rc.revision, rc.maxRateKhz / 1000u, rc.maxLanes, fHotplug->edid().modeCount,
           ms.d0WakeOk, ms.lastAttemptRateKhz / 1000u, unsigned(ms.lastAttemptLanes),
           unsigned(ms.lastPhyFail), unsigned(ms.lastPatReadyOk), unsigned(ms.lastIdleOk),
           ms.lastClkActive, ms.lastLnkCbcr, ms.lastLnkIfCbcr,
           ms.lastMlCtrl, ms.lastStCtrl, ms.lastMlReady,
           ms.lastLs[0], ms.lastLs[1], ms.lastLs[2], ms.lastLs[3], ms.lastLs[4], ms.lastLs[5],
           ms.auxErrors, ms.auxDefers, ms.auxTimeouts);
  setProperty("piano-dp-diag", buf);
}

void PianoDp::notifyScanout(const PianoDpHotplugEvent &ev)
{
  PianoDpHotplugCallback cb = nullptr;
  void *ctx = nullptr;
  if (fScanoutLock) {
    IOLockLock(fScanoutLock);
    fLastEvent = ev;
    cb = fScanoutCb;
    ctx = fScanoutCtx;
    IOLockUnlock(fScanoutLock);
  }
  if (cb) cb(ctx, &ev);
}

bool PianoDp::callDpuExternal(uint32_t op, const PianoDpHotplugEvent *ev)
{
  if (gArgs.level < 3 || !fDpuExtSym) return false;
  if (!fDpu) fDpu = findSiblingPlatformChild(getProvider(), "PianoDpu");
  if (!fDpu) {
    note("dpu-ext: PianoDpu service not found yet");
    return false;
  }
  PianoDpuExternalRequest req{};
  req.size = sizeof(req);
  req.version = kPianoDpuExternalVersion;
  req.op = op;
  if (ev) req.timing = *ev;
  const IOReturn ret = fDpu->callPlatformFunction(fDpuExtSym, false, &req, nullptr, nullptr, nullptr);
  note("dpu-ext op=%u -> ret=%#x res=%u dualLm=%u widebus=%u", op, ret, req.result, req.dualLm, req.widebus);
  return ret == kIOReturnSuccess && req.result == kPianoDpuExtOk;
}

__attribute__((noinline)) void PianoDp::handleBringup(unsigned port, bool irq)
{
  if (gArgs.level < 2 || !fMmio || !fHotplug) return;
  const PortState &s = fPorts[port];
  const PinInfo pin = pinInfo(s.pin);
  if (!s.dp || !pin.supported) return;
  const bool rev = (s.orientation == 1);

  const bool wasLinkUp = fLinkUp;
  DpHotplugStatus st = DpHotplugStatus::Disconnected;
  const unsigned maxAttempts = (!irq && !wasLinkUp) ? 2u : 1u;

  for (unsigned attempt = 0; attempt < maxAttempts; ++attempt) {
    if (attempt > 0) {
      // Fresh unplug/replug retry: some HDMI PCON adapters need ~250 ms after HPD high before CR locks.
      (void)fHotplug->hpd(*fMmio, false, false, 0);
      if (fMmio->state().leaseHeld || fMmio->state().auxReady) fMmio->teardown();
      IOSleep(250);
      if (!fPorts[port].attached || !fPorts[port].dp || !fPorts[port].hpd) return;
    }

    if (!fMmio->state().auxReady) {
      stage(3, "DP AUX / QMP PHY / DIO4485 bringup");
      if (!fMmio->prepareAux(pin.lanes, rev)) {
        note("port %u: prepareAux failed (pin %c, rev=%u)", port, pin.letter, unsigned(rev));
        publishDiag(attempt ? "aux-retry" : "aux-fail", DpHotplugStatus::Disconnected);
        publishLink("aux-failed");
        return;
      }
    }

    // Never reuse a stale non-Active cached status on a fresh HPD-high bringup!
    if (!irq && fHotplug->status() != DpHotplugStatus::Disconnected && fHotplug->status() != DpHotplugStatus::Active) {
      (void)fHotplug->hpd(*fMmio, false, false, 0);
    }

    stage(4, irq ? "DP IRQ_HPD service" : "DP DPCD / EDID / link training");
    st = fHotplug->hpd(*fMmio, true, irq, pin.lanes, fMmio->policyMaxRateKhz(), true);
    const DpReceiverCaps &rcDiag = fHotplug->caps();
    const uint8_t *eb = fHotplug->rawEdid();
    note("port %u: hpd(irq=%u try=%u) -> %s (hw=%#x dpcd rev=%#x rate=%u lanes=%u dfp=%u; edid v%u.%u ext=%u rawModes=%zu; link %u kHz x %u, %zu modes; phyFail=%u aux err=%u def=%u to=%u)",
         port, unsigned(irq), attempt + 1u, hotplugStatusName(st), fMmio->state().hwVersion,
         rcDiag.revision, rcDiag.maxRateKhz, rcDiag.maxLanes, unsigned(rcDiag.downstream),
         eb[18], eb[19], eb[126], fHotplug->edid().modeCount,
         fHotplug->link().rateKhz, fHotplug->link().lanes, fHotplug->modes().count,
         fMmio->state().lastPhyFail, fMmio->state().auxErrors, fMmio->state().auxDefers, fMmio->state().auxTimeouts);
    if (st != DpHotplugStatus::Active) {
      const DpBringupState &ms = fMmio->state();
      note("port %u: train diag: d0=%u last=%u/%uL patRdy=%u mlRdy=%#x ls=%02x %02x %02x %02x %02x %02x",
           port, ms.d0WakeOk, ms.lastAttemptRateKhz, ms.lastAttemptLanes, ms.lastPatReadyOk, ms.lastMlReady,
           ms.lastLs[0], ms.lastLs[1], ms.lastLs[2], ms.lastLs[3], ms.lastLs[4], ms.lastLs[5]);
      note("port %u: edid[0..15]=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x ext=%u cksum=%02x",
           port, eb[0], eb[1], eb[2], eb[3], eb[4], eb[5], eb[6], eb[7],
           eb[8], eb[9], eb[10], eb[11], eb[12], eb[13], eb[14], eb[15], eb[126], eb[127]);
    }
    publishDiag(irq ? "irq" : (attempt ? "retry" : "plug"), st);
    if (st == DpHotplugStatus::Active) break;
    if (st != DpHotplugStatus::TrainFailed && st != DpHotplugStatus::EdidAuxError) break;
  }

  if (st != DpHotplugStatus::Active || !fHotplug->modes().count) {
    if (fLinkUp) {
      handleTeardown(port);
    } else {
      if (fMmio->state().leaseHeld || fMmio->state().auxReady) fMmio->teardown();
      publishLink(hotplugStatusName(st));
    }
    return;
  }

  // Healthy IRQ_HPD on an already-active link: keep DPU12 scanout & macOS display undisturbed!
  if (wasLinkUp && irq && fHotplug->lastIrq().linkHealthy && !fHotplug->lastIrq().downstreamChanged) {
    fMmio->samplePostStreamDiag();
    publishStream();
    return;
  }

  const DpExternalTiming &m = fHotplug->modes().modes[0];
  const EdidInfo &ed = fHotplug->edid();
  const DpReceiverCaps &rc = fHotplug->caps();
  PianoDpHotplugEvent ev{};
  ev.size = sizeof(ev);
  ev.version = kPianoDpScanoutVersion;
  ev.connected = 1u;
  ev.widebus = fMmio->policy().widebus ? 1u : 0u;
  ev.width = m.horizontal.active;
  ev.height = m.vertical.active;
  ev.hz = (m.refresh16_16 + 0x8000u) >> 16;
  if (!ev.hz) ev.hz = 60u;
  ev.widthMm = ed.widthMm ? ed.widthMm : 600u;
  ev.heightMm = ed.heightMm ? ed.heightMm : 340u;
  ev.pixelKhz = m.pixelHz / 1000u;
  ev.hTotal = m.horizontal.total;
  ev.hSyncWidth = m.horizontal.syncWidth;
  ev.hBackPorch = m.horizontal.backPorch;
  ev.hFrontPorch = m.horizontal.frontPorch;
  ev.vTotal = m.vertical.total;
  ev.vSyncWidth = m.vertical.syncWidth;
  ev.vBackPorch = m.vertical.backPorch;
  ev.vFrontPorch = m.vertical.frontPorch;
  ev.hSyncPositive = m.horizontal.positiveSync ? 1u : 0u;
  ev.vSyncPositive = m.vertical.positiveSync ? 1u : 0u;
  ev.linkRateKhz = fHotplug->link().rateKhz;
  ev.lanes = fHotplug->link().lanes;
  {
    const uint8_t *raw = fHotplug->rawEdid();
    ev.legacyManufacturerId = (uint32_t(raw[8]) << 8) | uint32_t(raw[9]);
    ev.productCode = ed.productCode;
    if (ed.manufacturer[0]) {
      ev.manufacturer[0] = ed.manufacturer[0];
      ev.manufacturer[1] = ed.manufacturer[1];
      ev.manufacturer[2] = ed.manufacturer[2];
      ev.manufacturer[3] = 0;
    }
    // Extract VESA EDID 0xFC Monitor Name descriptor from base block descriptors (offsets 54, 72, 90, 108).
    char edidName[16]{};
    for (unsigned off = 54u; off <= 108u; off += 18u) {
      if (raw[off] == 0u && raw[off + 1] == 0u && raw[off + 2] == 0u && raw[off + 3] == 0xfcu && raw[off + 4] == 0u) {
        size_t len = 0;
        for (unsigned i = 0; i < 13u; ++i) {
          const uint8_t ch = raw[off + 5u + i];
          if (ch == 0x0au || ch == 0x0du || ch == 0x00u) break;
          if (ch >= 0x20u && ch <= 0x7eu) edidName[len++] = char(ch);
        }
        while (len && edidName[len - 1] == ' ') --len;
        edidName[len] = 0;
        if (len) break;
      }
    }
    if (edidName[0]) {
      snprintf(ev.productName, sizeof ev.productName, "%s", edidName);
    } else if (ev.manufacturer[0]) {
      snprintf(ev.productName, sizeof ev.productName, "%s %04X", ev.manufacturer, unsigned(ev.productCode));
    } else {
      snprintf(ev.productName, sizeof ev.productName, "External Display");
    }
  }

  char edidProp[140];
  const char *dfp = rc.downstream == DpDownstreamPort::Tmds ? "hdmi"
                  : rc.downstream == DpDownstreamPort::DisplayPort ? "dp"
                  : rc.downstream == DpDownstreamPort::Analog ? "analog" : "direct";
  snprintf(edidProp, sizeof edidProp, "%s prod=%#06x %ux%umm modes=%zu dpcd=%#04x dfp=%s",
           ed.manufacturer[0] ? ed.manufacturer : "UNK", ed.productCode,
           ev.widthMm, ev.heightMm, fHotplug->modes().count, rc.revision, dfp);
  setProperty("piano-dp-edid", edidProp);

  fLinkUp = true;
  if (gArgs.level >= 3 && gArgs.tpg == 0) {
    stage(5, "DP DPU12 external pipe & NativeGopDisplay hotplug");
    const bool dpuOk = callDpuExternal(kPianoDpuExtConfigure, &ev);
    if (dpuOk) {
      IOSleep(5); // let INTF0 timing engine emit initial sync & blank pixels before SEND_VIDEO
      const bool ready = fMmio->engageVideoStream();
      IOSleep(35); // let 2 frames scan out so MISR/CRC & sink lock status settle
      fMmio->samplePostStreamDiag();
      note("port %u: post-DPU stream engage ready=%u mlRdy=%#x intr2=%#x clkAct=%#x misr=%#x/%#x/%#x",
           port, unsigned(ready), fMmio->state().lastMlReady, fMmio->state().lastIntr2,
           fMmio->state().lastClkActive, fMmio->state().lastMisrR, fMmio->state().lastMisrG, fMmio->state().lastMisrB);
    }
    publishStream();
    notifyScanout(ev);
  } else {
    fLastEvent = ev;
    IOSleep(35);
    fMmio->samplePostStreamDiag();
    publishStream();
  }
  publishLink("active");
}

__attribute__((noinline)) void PianoDp::handleTeardown(unsigned port)
{
  if (gArgs.level < 2 || !fMmio || !fHotplug) return;
  PianoDpHotplugEvent ev{};
  ev.size = sizeof(ev);
  ev.version = kPianoDpScanoutVersion;
  ev.connected = 0u;
  if (fLinkUp && gArgs.level >= 3) {
    notifyScanout(ev);
    // Upstream SM8750 teardown order: PUSH_IDLE while INTF0/PIXEL0/LINK are still live,
    // THEN stop DPU INTF0 and wait for frame-end (INTF_STATUS==0) + CTL1_SW_RESET,
    // THEN stop DP mainlink & halt/park PIXEL0/LINK/AUX clocks and DP PHY!
    (void)fMmio->quiesceVideo();
    (void)callDpuExternal(kPianoDpuExtTeardown, nullptr);
  }
  fLinkUp = false;
  (void)fHotplug->hpd(*fMmio, false, false, 0);
  fMmio->teardown();
  setProperty("piano-dp-stream", "disconnected");
  note("port %u: DP link torn down cleanly", port);
  publishLink("disconnected");
}

void PianoDp::logRaw(const PianoPortEvent &e)
{
  const uint8_t *d = e.data;
  char hex[3 * PIANO_PORT_EVENT_MAX + 1];
  unsigned at = 0;
  const uint32_t n = e.length < PIANO_PORT_EVENT_MAX ? e.length : PIANO_PORT_EVENT_MAX;
  for (uint32_t i = 0; i < n && at + 4 < sizeof hex; ++i) {
    static const char digits[] = "0123456789abcdef";
    if (i && (i % 4) == 0) hex[at++] = ' ';
    hex[at++] = digits[d[i] >> 4];
    hex[at++] = digits[d[i] & 15];
  }
  hex[at] = 0;
  note("event #%u: %u bytes: %s", e.sequence, e.length, hex);
}

void PianoDp::publishPort(unsigned port)
{
  const PortState &s = fPorts[port];
  char key[20], value[120];
  snprintf(key, sizeof key, "piano-dp-port%u", port);
  snprintf(value, sizeof value, "%s, mux %u, %s, pin %c, HPD %s; %u events, %u plugs, %u unplugs, %u IRQ_HPD",
           s.attached ? (s.dp ? "DisplayPort" : "attached") : "detached", s.mux, orientationName(s.orientation),
           pinInfo(s.pin).letter, s.hpd ? "high" : "low", s.events, s.plugs, s.unplugs, s.irqs);
  setProperty(key, value);
}

void PianoDp::handle(const PianoPortEvent &raw)
{
  fEvents++;
  if (fEvents <= gArgs.raw) logRaw(raw);
  const PortEvent e = decodePortEvent(raw.data, raw.length);
  if (!e.valid) {
    if (++fInvalid <= 16) note("event #%u: not decoded: %s", raw.sequence, e.why);
    return;
  }
  PortState &s = fPorts[e.port];
  const PortStep r = portStep(s, e);
  const uint32_t ch = r.changes;
  const PinInfo pin = pinInfo(s.pin);
  if (ch & kChAttach) note("port %u: attach (%s, %s)", e.port, muxName(e.mux), orientationName(e.orientation));
  if (ch & kChDpEnter) note("port %u: DP alt mode entered: pin %c (%u lanes%s)", e.port, pin.letter, pin.lanes,
                            pin.usb3 ? " + USB 3" : ", USB 2 only");
  if (ch & kChHpdUp) {
    note("port %u: HPD high (plug %u)", e.port, s.plugs);
    if (!fResurveyed && gArgs.survey) {
      fResurveyed = true;
      runSurvey(false);
    }
    if (e.port == 0 && gArgs.level >= 2) handleBringup(e.port, false);
  }
  if (ch & kChIrqHpd) {
    note("port %u: IRQ_HPD", e.port);
    if (e.port == 0 && gArgs.level >= 2) handleBringup(e.port, true);
  }
  if ((ch & (kChHpdDown | kChDpExit | kChDetach)) && e.port == 0 && gArgs.level >= 2) {
    if (fLinkUp || (fMmio && (fMmio->state().leaseHeld || fMmio->state().auxReady)) ||
        (fHotplug && fHotplug->status() != DpHotplugStatus::Disconnected))
      handleTeardown(e.port);
  }
  publishPort(e.port);
}

void PianoDp::run()
{
  if (gArgs.delay) {
    note("waiting %u s first (piano-dp-delay)", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  if (gArgs.survey) {
    stage(1, "D1 survey (SM8750 HW_CTL AHB gate enabled)");
    runSurvey(true);
  } else {
    stage(1, "no survey (piano-dp-survey=0)");
  }
  static const PianoPortClient client = {&PianoDp::portEvent};
  const int slot = piano_port_events(&client, this);
  if (slot < 0) {
    stage(-2, slot == -1 ? "port events: all slots taken" : "port events: refused");
    return;
  }
  note("port events: registered with PianoPower (slot %d, %u seen so far)", slot, piano_port_seen());
  stage(2, gArgs.level >= 3 ? "ready for DP bringup + DPU12 external scanout"
         : gArgs.level == 2 ? "ready for DP bringup (AUX/EDID/LinkTrain)"
                            : "D2 port events (read only)");
  publishLink("idle");
  uint64_t statusDue = nowMs() + 180000;
  for (;;) {
    for (;;) {
      PianoPortEvent e;
      bool have = false;
      uint32_t dropped = 0;
      IOSimpleLockLock(fLock);
      if (fCount) {
        e = fRing[fHead];
        fHead = (fHead + 1) % kRing;
        fCount--;
        have = true;
      }
      dropped = fDropped;
      IOSimpleLockUnlock(fLock);
      if (dropped != fDroppedLogged) {
        note("%u port notifications dropped", dropped - fDroppedLogged);
        fDroppedLogged = dropped;
      }
      if (!have) break;
      handle(e);
    }
    if (statusDue && nowMs() >= statusDue) {
      statusDue = 0;
      if (!fEvents) {
        PianoAdspHealth h = {};
        piano_adsp_health(&h);
        note("no port notification 3m after start (PianoPower stage %d, DSP %s, %u seen)",
             h.stage, h.dsp_up ? "up" : "not up", piano_port_seen());
      }
    }
    if (statusDue) {
      const uint64_t now = nowMs();
      assert_wait_timeout((event_t)this, THREAD_UNINT, uint32_t(statusDue > now ? statusDue - now : 1), kMillisecondScale);
    } else {
      assert_wait((event_t)this, THREAD_UNINT);
    }
    IOSimpleLockLock(fLock);
    const bool pending = fCount != 0;
    IOSimpleLockUnlock(fLock);
    if (pending) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
  }
}
