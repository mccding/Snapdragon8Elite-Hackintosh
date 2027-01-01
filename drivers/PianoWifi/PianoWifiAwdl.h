// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifiAwdl: macOS 27.3 BSD ifnet (awdl0 via ifnet_allocate_extended) + Apple80211 IOUserClient
// (PianoWifiAwdlUc) for AirDrop / AWDL, gated behind piano-wifi-awdl=1 (default off).
// Zero subclassing of IOEthernetInterface or IO80211Interface (avoids missing 27.3 vtable exports),
// zero static SYSCTL_* macros (runtime sysctl_register_oid / sysctl_unregister_oid only), and heap
// allocations for large IOCTL/stats/event scratch buffers so stack frames stay <= 3072 B.
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/copyio.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>

extern "C" {
#include <net/bpf.h>
#include <net/if_ether.h>
}

#include "PianoWifiNet.h"
#include "PianoWifiUcTransport.h"
#include "WifiAwdlCore.h"
#include "WifiAwdlIoucRing.h"

#ifndef IFNET_INIT_LEGACY
#define IFNET_INIT_LEGACY 0x1
#endif
#ifndef IFNET_INIT_NX_NOAUTO
#define IFNET_INIT_NX_NOAUTO 0x4
#endif

// KERNEL_PRIVATE KPI in <net/kpi_interface.h>, backed by com.apple.kpi.private.
extern "C" errno_t ifnet_notice_node_presence(ifnet_t ifp, struct sockaddr *sa, int32_t rssi,
                                              int lqm, int npm, u_int8_t srvinfo[48]);
extern "C" errno_t ifnet_notice_node_absence(ifnet_t ifp, struct sockaddr *sa);
extern "C" errno_t ifnet_set_link_quality(ifnet_t interface, int quality);

class PianoWifiAwdlIf;
class PianoWifiAwdlUc;

namespace awdlif {

constexpr uint32_t kAwdlIfefFlags = 0x003e0000u;   // IFEF_LOCALNET_PRIVATE | IPV6_ND6ALT | RESTRICTED_RECV | AWDL | NOACKPRI
constexpr uint32_t kAwdlDefaultMtu = 1484u;
constexpr uint64_t kAwdlLinkSpeedBps = 866700000ULL;  // VHT80 2x2 MCS9 SGI ceiling so high-RTT ifclassq AQM does not throttle awdl0
constexpr uint32_t kAwdlMaxIoctlBuf = 0x3c00u;
constexpr uint32_t kAwdlStatsBufBytes = 2048u;

inline void logLine(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
inline void logLine(const char *fmt, ...)
{
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  IOLog("PianoWifiAwdl: %s\n", line);
}

inline IOLock *volatile gPipeLock = nullptr;
inline PianoWifiAwdlUc *gPipeClients = nullptr;

inline IOLock *pipeLock()
{
  IOLock *l = __atomic_load_n(&gPipeLock, __ATOMIC_ACQUIRE);
  if (!l) {
    IOLock *created = IOLockAlloc();
    IOLock *expected = nullptr;
    if (created && !__atomic_compare_exchange_n(&gPipeLock, &expected, created, false,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      IOLockFree(created);
    }
    l = __atomic_load_n(&gPipeLock, __ATOMIC_ACQUIRE);
  }
  return l;
}

inline IOSimpleLock *volatile gSysctlGate = nullptr;
inline PianoWifiAwdlIf *volatile gSysctlOwner = nullptr;
inline unsigned gSysctlBusy = 0;
inline struct sysctl_oid gOidStats = {};
inline struct sysctl_oid gOidMtu = {};
inline struct sysctl_oid gOidDpMode = {};

}  // namespace awdlif

// IOUserClient providing selector 0/6 Apple80211 requests and shared-memory IOUC event pipe
// (selectors 1..5, 7) on awdl0 without subclassing IONetworkInterface/IOEthernetInterface.
class PianoWifiAwdlUc : public IOUserClient {
  OSDeclareDefaultStructors(PianoWifiAwdlUc)

  enum : uint32_t {
    kInputSizeSmall = 0x3c30u,
    kRequestAtSmall = 0x3c08u,
    kDataMaxSmall = 0x3c00u,
    kInputSizeLarge = 0x3c030u,
    kRequestAtLarge = 0x3c008u,
    kDataMaxLarge = 0x3c000u,
    kDataAt = 8u,
  };

  bool fAdministrator = false;
  bool fEventHaveAsyncRef = false;
  bool fEventPipeRegistered = false;
  PianoWifiAwdlIf *fOwner = nullptr;
  IOBufferMemoryDescriptor *fEventRingBuffer = nullptr;
  IOBufferMemoryDescriptor *fEventRingState = nullptr;
  OSAsyncReference64 fEventAsyncRef = {};
  uint16_t fEventSeq = 0;
  PianoWifiAwdlUc *fEventPipeNext = nullptr;

 public:
  PianoWifiAwdlUc *nextPipeClient() const { return fEventPipeNext; }

  bool initWithTask(task_t owningTask, void *security, UInt32 type) override;
  bool start(IOService *provider) override;
  IOReturn clientClose() override;
  void free() override;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                          OSObject *target, void *reference) override;

  IOReturn initEventPipe();
  IOReturn registerEventAsync(IOExternalMethodArguments *args);
  void haltEventPipe();
  void pushAwdlEventLocked(uint32_t code, const void *payload, size_t length, uint64_t sec, uint64_t usec);
  IOReturn answerByte(IOExternalMethodArguments *args, uint8_t value);
  IOReturn request(IOExternalMethodArguments *args, bool large);
};

// Runtime container holding all large structures for PianoWifiAwdlIf on the heap.
struct PianoWifiAwdlRuntime {
  IOLock *lock = nullptr;
  IOLock *nodeLock = nullptr;
  IOLock *drainLock = nullptr;
  piano_awdl_ioctl_state state;
  piano_awdl_nodes nodes;
  piano_awdl_status lastStatus;
  piano_awdl_status statsStatusScratch;
  piano_awdl_core_ops ops;
  uint8_t primaryMac[6];
  uint8_t awdlMac[6];
  char countryCode[3];
  uint32_t dpMode = 4u;
  uint32_t targetMtu = awdlif::kAwdlDefaultMtu;
  uint64_t txPackets = 0;
  uint64_t txDrops = 0;
  uint64_t rxPackets = 0;
  uint64_t rxDrops = 0;
  uint32_t afRxCount = 0;
  uint32_t afRxDrops = 0;
  uint32_t nodePresenceCalls = 0;
  uint32_t nodeAbsenceCalls = 0;
  uint32_t ioctlCount = 0;
  uint32_t lladdrCount = 0;
  int32_t lastIoctlType = 0;
  uint32_t eventCount = 0;
  uint32_t eventDrops = 0;
  struct DeferredKev {
    uint32_t code = 0;
    uint32_t len = 0;
    uint8_t payload[64];
  };
  bool lockHeld = false;
  bool pendingLinkValid = false;
  bool pendingLinkUp = false;
  bool pendingMtuValid = false;
  uint32_t pendingMtu = awdlif::kAwdlDefaultMtu;
  uint32_t pendingKevCount = 0;
  DeferredKev pendingKevs[8];
  char statsBuf[awdlif::kAwdlStatsBufBytes];
  uint8_t eventScratch[PIANO_AWDL_ACT_FRM_HDR_BYTES + PIANO_AWDL_AF_RX_MAX_BODY];
  piano_awdl_node_event nodeEventsScratch[PIANO_AWDL_MAX_NODE_EVENTS];
};

class PianoWifiAwdlIf : public IOService {
  OSDeclareDefaultStructors(PianoWifiAwdlIf)

  ifnet_t fIfp = nullptr;
  PianoWifiAwdlRuntime *fRt = nullptr;
  IONotifier *fSleepNotifier = nullptr;
  bool fPrimaryMacSet = false;
  bool fHwAttached = false;
  bool fIfAttached = false;
  bool fSysctlsRegistered = false;
  volatile bool fDetached = false;
  volatile bool fStopping = false;

  static int coreConfigure(void *ctx, int enable, uint32_t oper_mode, const uint8_t *mac);
  static int coreSetChanseQ(void *ctx, const uint16_t *freqs_mhz, size_t count);
  static void coreStatusGet(void *ctx, struct piano_awdl_status *out);
  static void coreCountryGet(void *ctx, char cc[3]);
  static void coreSleepQuiesce(void *ctx);
  static void coreSetLink(void *ctx, int up);
  static void coreWakeWorker(void *ctx);
  static int coreTxAction(void *ctx, const uint8_t *dst_mac, uint32_t freq_mhz, const uint8_t *body, size_t len);
  static int coreSetServiceTlvs(void *ctx, const uint8_t *tlvs, size_t len);
  static void corePresenceDone(void *ctx, const uint8_t mac[6]);
  static void corePostEvent(void *ctx, uint32_t code, const void *payload, size_t len);

  mbuf_t buildRxMbuf(const uint8_t *frame, uint32_t length);
  static void hwRxEth(void *ctx, const uint8_t *frame, uint32_t length);
  static void hwRxEthBatch(void *ctx, const uint8_t *const *frames, const uint32_t *lengths, uint32_t count);
  static void hwStateChanged(void *ctx, const struct piano_awdl_status *status);
  static void hwActionRx(void *ctx, const struct piano_awdl_action_meta *meta, const uint8_t *action_body,
                         uint32_t length);
  static void hwBtCoex(void *ctx, int ch6_active);

 public:
  bool isStopping() const { return __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE); }
  bool initWithPrimaryMac(const uint8_t primaryMac[6]);
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn newUserClient(task_t owningTask, void *security, UInt32 type, OSDictionary *properties,
                         IOUserClient **handler) override;

  void setCountryHint(const char cc[3]);
  void setParentIfName(const char *name);
  int handleRequest(unsigned long cmd, pianowifi::a80211::Req *rq, void *kernelBuf, uint32_t kernelLen);
  errno_t mediaIoctl(unsigned long cmd, void *data);
  void drainNodes();
  void flushDeferredAfterUnlock();
  void postAwdlEvent(uint32_t code, const void *payload, size_t len);
  bool registerSysctls();
  void unregisterSysctls();

  static errno_t awdlIfOutput(ifnet_t ifp, mbuf_t m);
  static errno_t awdlIfIoctl(ifnet_t ifp, unsigned long cmd, void *data);
  static void awdlIfDetach(ifnet_t ifp);
  static IOReturn sleepInterest(void *target, void *, UInt32 message, IOService *, void *, vm_size_t);
  static int awdlStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
  static int awdlMtuSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
  static int awdlDpModeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
};

OSDefineMetaClassAndStructors(PianoWifiAwdlUc, IOUserClient)
OSDefineMetaClassAndStructors(PianoWifiAwdlIf, IOService)

namespace awdlif {

inline PianoWifiAwdlIf *sysctlEnter()
{
  IOSimpleLock *gate = gSysctlGate;
  if (!gate) return nullptr;
  const IOInterruptState s = IOSimpleLockLockDisableInterrupt(gate);
  PianoWifiAwdlIf *self = gSysctlOwner;
  if (self && !self->isStopping()) ++gSysctlBusy;
  else self = nullptr;
  IOSimpleLockUnlockEnableInterrupt(gate, s);
  return self;
}

inline void sysctlLeave()
{
  IOSimpleLock *gate = gSysctlGate;
  if (!gate) return;
  const IOInterruptState s = IOSimpleLockLockDisableInterrupt(gate);
  if (gSysctlBusy) --gSysctlBusy;
  IOSimpleLockUnlockEnableInterrupt(gate, s);
}

}  // namespace awdlif

// ---- PianoWifiAwdlUc Implementation ----
inline bool PianoWifiAwdlUc::initWithTask(task_t owningTask, void *security, UInt32 type)
{
  if (!IOUserClient::initWithTask(owningTask, security, type)) return false;
  fAdministrator = clientHasPrivilege(security, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
  return true;
}

inline bool PianoWifiAwdlUc::start(IOService *provider)
{
  if (!IOUserClient::start(provider)) return false;
  PianoWifiAwdlIf *owner = OSDynamicCast(PianoWifiAwdlIf, provider);
  if (!owner || owner->isStopping()) return false;
  owner->retain();
  fOwner = owner;
  return true;
}

inline void PianoWifiAwdlUc::haltEventPipe()
{
  OSAsyncReference64 oldRef = {};
  bool releaseOld = false;
  if (IOLock *lock = awdlif::pipeLock()) {
    IOLockLock(lock);
    if (fEventPipeRegistered) {
      for (PianoWifiAwdlUc **cur = &awdlif::gPipeClients; *cur; cur = &(*cur)->fEventPipeNext) {
        if (*cur == this) {
          *cur = fEventPipeNext;
          break;
        }
      }
      fEventPipeNext = nullptr;
      fEventPipeRegistered = false;
    }
    if (fEventHaveAsyncRef) {
      memcpy(oldRef, fEventAsyncRef, sizeof(oldRef));
      memset(fEventAsyncRef, 0, sizeof(fEventAsyncRef));
      fEventHaveAsyncRef = false;
      releaseOld = true;
    }
    IOLockUnlock(lock);
  }
  if (releaseOld) releaseAsyncReference64(oldRef);
}

inline IOReturn PianoWifiAwdlUc::clientClose()
{
  haltEventPipe();
  terminate();
  return kIOReturnSuccess;
}

inline void PianoWifiAwdlUc::free()
{
  haltEventPipe();
  OSSafeReleaseNULL(fEventRingBuffer);
  OSSafeReleaseNULL(fEventRingState);
  OSSafeReleaseNULL(fOwner);
  IOUserClient::free();
}

inline IOReturn PianoWifiAwdlUc::initEventPipe()
{
  IOLock *lock = awdlif::pipeLock();
  if (!lock) return kIOReturnNoMemory;
  constexpr uint32_t kPageAlign = 16384u;
  const IOOptionBits sharedOpts = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared);
  IOLockLock(lock);
  const bool needAlloc = !fEventRingBuffer || !fEventRingState;
  IOLockUnlock(lock);

  IOBufferMemoryDescriptor *ring = nullptr;
  IOBufferMemoryDescriptor *state = nullptr;
  if (needAlloc) {
    ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, sharedOpts, PIANO_AWDL_IOUC_RING_BYTES, kPageAlign);
    state =
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, sharedOpts, PIANO_AWDL_IOUC_STATE_BYTES, kPageAlign);
    if (!ring || !state) {
      OSSafeReleaseNULL(ring);
      OSSafeReleaseNULL(state);
      return kIOReturnNoMemory;
    }
  }

  IOLockLock(lock);
  if (!fEventRingBuffer && ring) {
    fEventRingBuffer = ring;
    ring = nullptr;
  }
  if (!fEventRingState && state) {
    fEventRingState = state;
    state = nullptr;
  }
  if (fEventRingBuffer) {
    if (void *va = fEventRingBuffer->getBytesNoCopy()) memset(va, 0, fEventRingBuffer->getLength());
  }
  if (fEventRingState) {
    if (void *va = fEventRingState->getBytesNoCopy()) memset(va, 0, fEventRingState->getLength());
  }
  fEventSeq = 0;
  if (!fEventPipeRegistered && fEventRingBuffer && fEventRingState) {
    fEventPipeNext = awdlif::gPipeClients;
    awdlif::gPipeClients = this;
    fEventPipeRegistered = true;
  }
  IOLockUnlock(lock);
  OSSafeReleaseNULL(ring);
  OSSafeReleaseNULL(state);
  return (fEventRingBuffer && fEventRingState) ? kIOReturnSuccess : kIOReturnNoMemory;
}

inline IOReturn PianoWifiAwdlUc::registerEventAsync(IOExternalMethodArguments *args)
{
  if (!args || !args->asyncReference || args->asyncWakePort == MACH_PORT_NULL) return kIOReturnBadArgument;
  IOLock *lock = awdlif::pipeLock();
  if (!lock) return kIOReturnNoMemory;

  OSAsyncReference64 nextRef = {};
  const uint32_t count =
      args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;
  memcpy(nextRef, args->asyncReference, count * sizeof(io_user_reference_t));

  OSAsyncReference64 oldRef = {};
  bool releaseOld = false;
  IOLockLock(lock);
  if (fEventHaveAsyncRef) {
    memcpy(oldRef, fEventAsyncRef, sizeof(oldRef));
    releaseOld = true;
  }
  memcpy(fEventAsyncRef, nextRef, sizeof(fEventAsyncRef));
  fEventHaveAsyncRef = true;
  if (!fEventPipeRegistered && fEventRingBuffer && fEventRingState) {
    fEventPipeNext = awdlif::gPipeClients;
    awdlif::gPipeClients = this;
    fEventPipeRegistered = true;
  }
  IOLockUnlock(lock);
  if (releaseOld) releaseAsyncReference64(oldRef);
  return kIOReturnSuccess;
}

inline void PianoWifiAwdlUc::pushAwdlEventLocked(uint32_t code, const void *payload, size_t length, uint64_t sec,
                                                 uint64_t usec)
{
  if (!fEventRingBuffer || !fEventRingState) return;
  uint8_t *ring = static_cast<uint8_t *>(fEventRingBuffer->getBytesNoCopy());
  auto *state = static_cast<volatile piano_awdl_iouc_ring_state *>(fEventRingState->getBytesNoCopy());
  if (!ring || !state) return;
  if (piano_awdl_iouc_ring_write(ring, static_cast<uint32_t>(fEventRingBuffer->getLength()), state, &fEventSeq, code,
                                 "awdl0", payload, length, sec, usec) &&
      fEventHaveAsyncRef) {
    sendAsyncResult64WithOptions(fEventAsyncRef, kIOReturnSuccess, nullptr, 0, kIOUserNotifyOptionCanDrop);
  }
}

inline IOReturn PianoWifiAwdlUc::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
  if (!options || !memory) return kIOReturnBadArgument;
  IOLock *lock = awdlif::pipeLock();
  if (!lock) return kIOReturnNotReady;
  IOReturn rc = kIOReturnBadArgument;
  IOLockLock(lock);
  if (type == 1 && fEventRingBuffer) {
    *options = kIOMapReadOnly;
    fEventRingBuffer->retain();
    *memory = fEventRingBuffer;
    rc = kIOReturnSuccess;
  } else if (type == 2 && fEventRingState) {
    *options = 0;
    fEventRingState->retain();
    *memory = fEventRingState;
    rc = kIOReturnSuccess;
  }
  IOLockUnlock(lock);
  return rc;
}

inline IOReturn PianoWifiAwdlUc::answerByte(IOExternalMethodArguments *args, uint8_t value)
{
  if (!args) return kIOReturnBadArgument;
  if (args->structureOutput && args->structureOutputSize >= 1) {
    *static_cast<uint8_t *>(args->structureOutput) = value;
    args->structureOutputSize = 1;
    return kIOReturnSuccess;
  }
  if (args->scalarOutput && args->scalarOutputCount >= 1) {
    args->scalarOutput[0] = value;
    return kIOReturnSuccess;
  }
  return kIOReturnBadArgument;
}

inline IOReturn __attribute__((noinline)) PianoWifiAwdlUc::request(IOExternalMethodArguments *args, bool large)
{
  if (!args || !fOwner || fOwner->isStopping()) return kIOReturnNotReady;
  const uint32_t wantSize = large ? kInputSizeLarge : kInputSizeSmall;
  const uint32_t requestAt = large ? kRequestAtLarge : kRequestAtSmall;
  const uint32_t dataMax = large ? kDataMaxLarge : kDataMaxSmall;

  IOMemoryDescriptor *inDesc = args->structureInputDescriptor;
  const IOByteCount inDescLen = inDesc ? inDesc->getLength() : 0;
  if (inDesc && (inDescLen < wantSize || inDescLen > UINT32_MAX)) return kIOReturnBadArgument;
  if (!inDesc && (!args->structureInput || args->structureInputSize < wantSize)) return kIOReturnBadArgument;

  pianowifi::a80211::DescriptorPreparation<IOMemoryDescriptor> inPrep(inDesc, kIODirectionOut);
  if (!inPrep.ok()) return kIOReturnBadArgument;

  IOMemoryDescriptor *outDesc = args->structureOutputDescriptor;
  const IOByteCount outDescLen = outDesc ? outDesc->getLength() : 0;
  if (outDesc && outDescLen > UINT32_MAX) return kIOReturnBadArgument;
  uint32_t room = args->structureOutputSize;
  if (outDesc) {
    room = uint32_t(outDescLen);
    if (args->structureOutputDescriptorSize && args->structureOutputDescriptorSize < room)
      room = args->structureOutputDescriptorSize;
  }

  pianowifi::a80211::DescriptorPreparation<IOMemoryDescriptor> outPrep(outDesc, kIODirectionIn);
  if (!outPrep.ok()) return kIOReturnBadArgument;

  uint8_t *input = static_cast<uint8_t *>(IOMallocData(wantSize));
  if (!input) return kIOReturnNoMemory;

  bool have = false;
  if (inDesc) have = pianowifi::a80211::readDescriptor(inDesc, inDescLen, input, wantSize);
  else {
    memcpy(input, args->structureInput, wantSize);
    have = true;
  }
  if (!have) {
    IOFreeData(input, wantSize);
    return kIOReturnBadArgument;
  }

  uint32_t code = 0, sent = 0, length = 0;
  memcpy(&code, input, 4);
  memcpy(&sent, input + 4, 4);
  memcpy(&length, input + requestAt + 24u, 4);
  const bool set = (code == pianowifi::a80211::kUcSetCmd);
  if (!pianowifi::a80211::ucCommandAccepted(code)) {
    IOFreeData(input, wantSize);
    return kIOReturnBadArgument;
  }
  if (set && !fAdministrator) {
    IOFreeData(input, wantSize);
    return kIOReturnNotPrivileged;
  }
  if (!length) {
    if (set) length = sent;
    else if (room > 4u) length = room < dataMax ? room : dataMax;
    memcpy(input + requestAt + 24u, &length, 4);
  }
  if (length > dataMax || sent > dataMax) {
    IOFreeData(input, wantSize);
    return kIOReturnBadArgument;
  }
  if (sent < length) memset(input + kDataAt + sent, 0, length - sent);

  pianowifi::a80211::Req *rq = reinterpret_cast<pianowifi::a80211::Req *>(input + requestAt);
  const int err = fOwner->handleRequest(code, rq, input + kDataAt, length);
  IOReturn result = (err == 0) ? kIOReturnSuccess : (err > 0 ? IOReturn(err) : kIOReturnError);

  if (result == kIOReturnSuccess && !set) {
    uint32_t outVal = uint32_t(rq->value);
    uint32_t outLen = rq->length < dataMax ? rq->length : dataMax;
    const void *from = outLen ? static_cast<const void *>(input + kDataAt) : static_cast<const void *>(&outVal);
    const uint32_t bytes = outLen ? outLen : 4u;
    if (outDesc) {
      const uint32_t n = bytes < room ? bytes : room;
      if (n && !pianowifi::a80211::writeDescriptor(outDesc, outDescLen, 0, from, n)) result = kIOReturnVMError;
      else args->structureOutputDescriptorSize = n;
    } else if (args->structureOutput) {
      const uint32_t n = bytes < args->structureOutputSize ? bytes : args->structureOutputSize;
      if (n) memcpy(args->structureOutput, from, n);
      args->structureOutputSize = n;
    }
  } else if (result == kIOReturnSuccess && set) {
    uint32_t pair[2] = {rq->length, uint32_t(rq->value)};
    if (outDesc && room >= 8u) {
      if (pianowifi::a80211::writeDescriptor(outDesc, outDescLen, 0, pair, 8u)) args->structureOutputDescriptorSize = 8u;
    } else if (args->structureOutput && args->structureOutputSize >= 8u) {
      memcpy(args->structureOutput, pair, 8u);
      args->structureOutputSize = 8u;
    }
  }

  IOFreeData(input, wantSize);
  return result;
}

inline IOReturn PianoWifiAwdlUc::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                IOExternalMethodDispatch *, OSObject *, void *)
{
  switch (selector) {
  case 0: return request(args, false);
  case 6: return request(args, true);
  case 1: return answerByte(args, 1);
  case 2: return registerEventAsync(args);
  case 3: return initEventPipe();
  case 4: haltEventPipe(); return kIOReturnSuccess;
  case 5: return answerByte(args, 1);
  case 7: return answerByte(args, 0);
  default: return kIOReturnUnsupported;
  }
}

// ---- PianoWifiAwdlIf Implementation ----
inline bool PianoWifiAwdlIf::initWithPrimaryMac(const uint8_t primaryMac[6])
{
  if (!IOService::init()) return false;
  fRt = static_cast<PianoWifiAwdlRuntime *>(IOMallocZeroData(sizeof(PianoWifiAwdlRuntime)));
  if (!fRt) return false;
  fRt->lock = IOLockAlloc();
  fRt->nodeLock = IOLockAlloc();
  fRt->drainLock = IOLockAlloc();
  if (!fRt->lock || !fRt->nodeLock || !fRt->drainLock) return false;
  fRt->dpMode = 4u;
  fRt->targetMtu = awdlif::kAwdlDefaultMtu;
  fRt->countryCode[0] = 'X';
  fRt->countryCode[1] = 'X';
  fRt->countryCode[2] = '\0';
  if (primaryMac) {
    piano_awdl_memcpy(fRt->primaryMac, primaryMac, 6u);
    fPrimaryMacSet = true;
    piano_awdl_state_init(&fRt->state, primaryMac);
  } else {
    static const uint8_t kFallback[6] = {0x02u, 0x50u, 0x49u, 0x41u, 0x4eu, 0x02u};
    piano_awdl_state_init(&fRt->state, kFallback);
  }
  piano_awdl_memcpy(fRt->awdlMac, fRt->state.mac, 6u);
  piano_awdl_nodes_init(&fRt->nodes);
  fRt->ops.ctx = this;
  fRt->ops.configure = &PianoWifiAwdlIf::coreConfigure;
  fRt->ops.set_chanseq = &PianoWifiAwdlIf::coreSetChanseQ;
  fRt->ops.status_get = &PianoWifiAwdlIf::coreStatusGet;
  fRt->ops.country_get = &PianoWifiAwdlIf::coreCountryGet;
  fRt->ops.sleep_quiesce = &PianoWifiAwdlIf::coreSleepQuiesce;
  fRt->ops.post_event = &PianoWifiAwdlIf::corePostEvent;
  fRt->ops.set_link = &PianoWifiAwdlIf::coreSetLink;
  fRt->ops.wake_worker = &PianoWifiAwdlIf::coreWakeWorker;
  fRt->ops.tx_action = &PianoWifiAwdlIf::coreTxAction;
  fRt->ops.set_service_tlvs = &PianoWifiAwdlIf::coreSetServiceTlvs;
  fRt->ops.presence_done = &PianoWifiAwdlIf::corePresenceDone;
  return true;
}

inline void PianoWifiAwdlIf::setCountryHint(const char cc[3])
{
  if (!fRt || !fRt->lock || !cc) return;
  if (cc[0] >= 'A' && cc[0] <= 'Z' && cc[1] >= 'A' && cc[1] <= 'Z') {
    IOLockLock(fRt->lock);
    fRt->countryCode[0] = cc[0];
    fRt->countryCode[1] = cc[1];
    fRt->countryCode[2] = '\0';
    IOLockUnlock(fRt->lock);
  }
}

inline void PianoWifiAwdlIf::setParentIfName(const char *name)
{
  if (!fRt || !fRt->lock) return;
  IOLockLock(fRt->lock);
  piano_awdl_set_parent_ifname(&fRt->state, name);
  IOLockUnlock(fRt->lock);
}

inline int PianoWifiAwdlIf::coreConfigure(void *, int enable, uint32_t oper_mode, const uint8_t *mac)
{
  (void)oper_mode;
  return piano_wifi_net_awdl_configure(enable, enable ? 3u : 0u, mac);
}

inline int PianoWifiAwdlIf::coreSetChanseQ(void *, const uint16_t *freqs_mhz, size_t count)
{
  return piano_wifi_net_awdl_set_chanseq(freqs_mhz, uint32_t(count));
}

inline void PianoWifiAwdlIf::coreStatusGet(void *, struct piano_awdl_status *out)
{
  piano_wifi_net_awdl_status_get(out);
}

inline void PianoWifiAwdlIf::coreCountryGet(void *ctx, char cc[3])
{
  auto *self = static_cast<PianoWifiAwdlIf *>(ctx);
  if (!self || !self->fRt || !cc) {
    if (cc) { cc[0] = 'X'; cc[1] = 'X'; cc[2] = '\0'; }
    return;
  }
  cc[0] = self->fRt->countryCode[0];
  cc[1] = self->fRt->countryCode[1];
  cc[2] = '\0';
}

inline void PianoWifiAwdlIf::coreSleepQuiesce(void *) { piano_wifi_net_awdl_sleep_quiesce(); }

inline void PianoWifiAwdlIf::coreSetLink(void *ctx, int up)
{
  auto *self = static_cast<PianoWifiAwdlIf *>(ctx);
  if (!self || !self->fIfp) return;
  if (self->fRt && self->fRt->lockHeld) {
    self->fRt->pendingLinkValid = true;
    self->fRt->pendingLinkUp = (up != 0);
    if (up != 0) {
      self->fRt->pendingMtuValid = true;
      self->fRt->pendingMtu = __atomic_load_n(&self->fRt->targetMtu, __ATOMIC_RELAXED);
    }
    return;
  }
  if (up != 0 && self->fRt) {
    const uint32_t mtu = __atomic_load_n(&self->fRt->targetMtu, __ATOMIC_RELAXED);
    if (ifnet_mtu(self->fIfp) != mtu) (void)ifnet_set_mtu(self->fIfp, mtu);
  }
  (void)ifnet_set_flags(self->fIfp, up ? IFF_RUNNING : 0, IFF_RUNNING);
  (void)ifnet_set_link_quality(self->fIfp, pianowifi::awdl::awdlLinkQuality(up != 0));
}

inline void PianoWifiAwdlIf::coreWakeWorker(void *) { piano_wifi_net_awdl_wake(); }

inline int PianoWifiAwdlIf::coreTxAction(void *, const uint8_t *dst_mac, uint32_t freq_mhz, const uint8_t *body,
                                         size_t len)
{
  return piano_wifi_net_awdl_tx_action(dst_mac, freq_mhz, body, uint32_t(len));
}

inline int PianoWifiAwdlIf::coreSetServiceTlvs(void *, const uint8_t *tlvs, size_t len)
{
  return piano_wifi_net_awdl_set_service_tlvs(tlvs, uint32_t(len));
}

inline void PianoWifiAwdlIf::corePresenceDone(void *ctx, const uint8_t mac[6])
{
  auto *self = static_cast<PianoWifiAwdlIf *>(ctx);
  if (!self || !self->fRt || !self->fRt->nodeLock || !mac) return;
  IOLockLock(self->fRt->nodeLock);
  piano_awdl_nodes_ppp_done(&self->fRt->nodes, mac);
  IOLockUnlock(self->fRt->nodeLock);
}

inline void PianoWifiAwdlIf::corePostEvent(void *ctx, uint32_t code, const void *payload, size_t len)
{
  auto *self = static_cast<PianoWifiAwdlIf *>(ctx);
  if (!self) return;
  if (self->fRt && self->fRt->lockHeld) {
    if (self->fRt->pendingKevCount < 8u && len <= sizeof(self->fRt->pendingKevs[0].payload)) {
      PianoWifiAwdlRuntime::DeferredKev &slot = self->fRt->pendingKevs[self->fRt->pendingKevCount++];
      slot.code = code;
      slot.len = uint32_t(len);
      if (payload && len > 0u) piano_awdl_memcpy(slot.payload, payload, len);
    } else {
      __atomic_fetch_add(&self->fRt->eventDrops, 1u, __ATOMIC_RELAXED);
    }
    return;
  }
  self->postAwdlEvent(code, payload, len);
}

inline void __attribute__((noinline)) PianoWifiAwdlIf::flushDeferredAfterUnlock()
{
  if (!fRt || !fRt->lock || isStopping()) return;
  bool doLink = false, linkUp = false, doMtu = false;
  uint32_t mtu = awdlif::kAwdlDefaultMtu;
  IOLockLock(fRt->lock);
  if (fRt->pendingLinkValid) {
    doLink = true;
    linkUp = fRt->pendingLinkUp;
    fRt->pendingLinkValid = false;
  }
  if (fRt->pendingMtuValid) {
    doMtu = true;
    mtu = fRt->pendingMtu;
    fRt->pendingMtuValid = false;
  }
  IOLockUnlock(fRt->lock);

  if (fIfp) {
    if (doMtu && ifnet_mtu(fIfp) != mtu) (void)ifnet_set_mtu(fIfp, mtu);
    if (doLink) {
      (void)ifnet_set_flags(fIfp, linkUp ? IFF_RUNNING : 0, IFF_RUNNING);
      (void)ifnet_set_link_quality(fIfp, pianowifi::awdl::awdlLinkQuality(linkUp));
    }
  }

  for (uint32_t iter = 0u; iter < 8u; ++iter) {
    PianoWifiAwdlRuntime::DeferredKev ev = {};
    bool have = false;
    IOLockLock(fRt->lock);
    if (fRt->pendingKevCount > 0u) {
      ev = fRt->pendingKevs[0];
      for (uint32_t i = 1u; i < fRt->pendingKevCount; ++i) fRt->pendingKevs[i - 1u] = fRt->pendingKevs[i];
      --fRt->pendingKevCount;
      have = true;
    }
    IOLockUnlock(fRt->lock);
    if (!have) break;
    postAwdlEvent(ev.code, ev.len ? ev.payload : nullptr, ev.len);
  }
}

inline void PianoWifiAwdlIf::postAwdlEvent(uint32_t code, const void *payload, size_t len)
{
  clock_sec_t sec = 0;
  clock_usec_t usec = 0;
  clock_get_system_microtime(&sec, &usec);
  if (IOLock *pl = awdlif::pipeLock()) {
    IOLockLock(pl);
    for (PianoWifiAwdlUc *uc = awdlif::gPipeClients; uc; uc = uc->nextPipeClient()) {
      uc->pushAwdlEventLocked(code, payload, len, uint64_t(sec), uint64_t(usec));
    }
    IOLockUnlock(pl);
  }
  if (pianowifi::awdl::shouldPostBsdKev(code)) {
    struct kev_msg m = {};
    char name[16] = "awdl0";
    m.vendor_code = KEV_VENDOR_APPLE;
    m.kev_class = 6u;     // IEEE 802.11
    m.kev_subclass = 1u;  // apple80211
    m.event_code = code;
    m.dv[0].data_length = sizeof(name);
    m.dv[0].data_ptr = name;
    if (payload && len > 0u) {
      m.dv[1].data_length = uint32_t(len);
      m.dv[1].data_ptr = const_cast<void *>(payload);
    }
    const int e = piano_kev_post_msg(&m);
    if (fRt) {
      __atomic_fetch_add(&fRt->eventCount, 1u, __ATOMIC_RELAXED);
      if (e != 0) __atomic_fetch_add(&fRt->eventDrops, 1u, __ATOMIC_RELAXED);
    }
  } else if (fRt) {
    __atomic_fetch_add(&fRt->eventCount, 1u, __ATOMIC_RELAXED);
  }
}

inline void __attribute__((noinline)) PianoWifiAwdlIf::drainNodes()
{
  if (!fRt || !fRt->nodeLock || !fRt->drainLock || !fIfp || isStopping()) return;
  IOLockLock(fRt->drainLock);
  IOLockLock(fRt->nodeLock);
  const uint32_t n =
      piano_awdl_nodes_take_events(&fRt->nodes, fRt->nodeEventsScratch, PIANO_AWDL_MAX_NODE_EVENTS);
  IOLockUnlock(fRt->nodeLock);
  for (uint32_t i = 0u; i < n; ++i) {
    struct sockaddr_dl sdl;
    memset(&sdl, 0, sizeof(sdl));
    sdl.sdl_len = sizeof(sdl);
    sdl.sdl_family = AF_LINK;
    sdl.sdl_index = u_short(ifnet_index(fIfp));
    sdl.sdl_type = IFT_ETHER;
    sdl.sdl_alen = 6u;
    piano_awdl_memcpy(LLADDR(&sdl), fRt->nodeEventsScratch[i].mac, 6u);
    if (fRt->nodeEventsScratch[i].kind == PIANO_AWDL_NODE_PRESENT) {
      u_int8_t srvinfo[48];
      memset(srvinfo, 0, sizeof(srvinfo));
      (void)ifnet_notice_node_presence(fIfp, reinterpret_cast<struct sockaddr *>(&sdl),
                                       fRt->nodeEventsScratch[i].rssi, 100, 100, srvinfo);
      ++fRt->nodePresenceCalls;
    } else {
      (void)ifnet_notice_node_absence(fIfp, reinterpret_cast<struct sockaddr *>(&sdl));
      ++fRt->nodeAbsenceCalls;
    }
  }
  IOLockUnlock(fRt->drainLock);
}

inline mbuf_t __attribute__((noinline)) PianoWifiAwdlIf::buildRxMbuf(const uint8_t *frame, uint32_t length)
{
  if (!fIfp || !fRt || !frame || length < 14u || length > 1514u) return nullptr;
  constexpr uint32_t kAlign = 2u;
  mbuf_t m = nullptr;
  if (mbuf_allocpacket(MBUF_DONTWAIT, length + kAlign, nullptr, &m) != 0 || !m) {
    __atomic_fetch_add(&fRt->rxDrops, 1u, __ATOMIC_RELAXED);
    return nullptr;
  }
  uint32_t done = 0u;
  bool first = true;
  for (mbuf_t n = m; n; n = mbuf_next(n)) {
    const size_t lead = mbuf_leadingspace(n);
    const size_t maxl = mbuf_maxlen(n);
    if (lead > maxl) { done = 0u; break; }
    size_t room = maxl - lead;
    uint8_t *dst = static_cast<uint8_t *>(mbuf_datastart(n)) + lead;
    if (first) {
      if (room < kAlign + 14u) { done = 0u; break; }
      dst += kAlign;
      room -= kAlign;
      first = false;
    }
    const uint32_t take = (length - done) < room ? (length - done) : uint32_t(room);
    if (take > 0u) {
      if (mbuf_setdata(n, dst, take) != 0) { done = 0u; break; }
      void *checked = mbuf_data_safe(n);
      if (!checked) { done = 0u; break; }
      memcpy(checked, frame + done, take);
    } else {
      mbuf_setlen(n, 0);
    }
    done += take;
  }
  if (done != length) {
    mbuf_freem(m);
    __atomic_fetch_add(&fRt->rxDrops, 1u, __ATOMIC_RELAXED);
    return nullptr;
  }
  mbuf_pkthdr_setlen(m, length);
  (void)mbuf_pkthdr_setrcvif(m, fIfp);
  bpf_tap_in(fIfp, DLT_EN10MB, m, nullptr, 0);
  void *hdr = mbuf_data_safe(m);
  if (!hdr) {
    mbuf_freem(m);
    __atomic_fetch_add(&fRt->rxDrops, 1u, __ATOMIC_RELAXED);
    return nullptr;
  }
  mbuf_pkthdr_setheader(m, hdr);
  mbuf_adj(m, 14);
  mbuf_setnextpkt(m, nullptr);
  return m;
}

inline void __attribute__((noinline)) PianoWifiAwdlIf::hwRxEth(void *ctx, const uint8_t *frame, uint32_t length)
{
  auto *self = static_cast<PianoWifiAwdlIf *>(ctx);
  if (!self || !self->fIfp || !self->fRt || self->isStopping()) return;
  mbuf_t m = self->buildRxMbuf(frame, length);
  if (!m) return;
  if (ifnet_input(self->fIfp, m, nullptr) != 0) {
    __atomic_fetch_add(&self->fRt->rxDrops, 1u, __ATOMIC_RELAXED);
    return;
  }
  __atomic_fetch_add(&self->fRt->rxPackets, 1u, __ATOMIC_RELAXED);
}

// Submit an entire A-MPDU RX batch to DLIL in a single mbuf_setnextpkt chain + one ifnet_input() wakeup.
inline void __attribute__((noinline)) PianoWifiAwdlIf::hwRxEthBatch(void *ctx, const uint8_t *const *frames,
                                                                    const uint32_t *lengths, uint32_t count)
{
  auto *self = static_cast<PianoWifiAwdlIf *>(ctx);
  if (!self || !self->fIfp || !self->fRt || self->isStopping() || !frames || !lengths || count == 0u) return;
  mbuf_t head = nullptr;
  mbuf_t tail = nullptr;
  uint32_t built = 0u;
  for (uint32_t i = 0u; i < count; ++i) {
    mbuf_t m = self->buildRxMbuf(frames[i], lengths[i]);
    if (!m) continue;
    if (!head) head = m;
    else mbuf_setnextpkt(tail, m);
    tail = m;
    ++built;
  }
  if (!head) return;
  if (ifnet_input(self->fIfp, head, nullptr) != 0) {
    __atomic_fetch_add(&self->fRt->rxDrops, built, __ATOMIC_RELAXED);
    return;
  }
  __atomic_fetch_add(&self->fRt->rxPackets, built, __ATOMIC_RELAXED);
}

inline void PianoWifiAwdlIf::hwStateChanged(void *ctx, const struct piano_awdl_status *status)
{
  auto *self = static_cast<PianoWifiAwdlIf *>(ctx);
  if (!self || !self->fRt || !self->fRt->nodeLock || !status || self->isStopping()) return;
  self->fRt->lastStatus = *status;
  IOLockLock(self->fRt->nodeLock);
  piano_awdl_nodes_update(&self->fRt->nodes, status);
  IOLockUnlock(self->fRt->nodeLock);
  self->drainNodes();
}

inline void __attribute__((noinline)) PianoWifiAwdlIf::hwActionRx(void *ctx, const struct piano_awdl_action_meta *meta,
                                                                  const uint8_t *action_body, uint32_t length)
{
  auto *self = static_cast<PianoWifiAwdlIf *>(ctx);
  if (!self || !self->fRt || !meta || !action_body || self->isStopping()) return;
  size_t outLen = 0u;
  IOLockLock(self->fRt->drainLock);
  const int ok = piano_awdl_build_af_rx_event(meta, action_body, length, self->fRt->eventScratch,
                                              sizeof(self->fRt->eventScratch), &outLen);
  if (ok) {
    self->postAwdlEvent(PIANO_A80211_EV_AWDL_AF_RX, self->fRt->eventScratch, outLen);
    ++self->fRt->afRxCount;
  } else {
    ++self->fRt->afRxDrops;
  }
  IOLockUnlock(self->fRt->drainLock);
}

inline void PianoWifiAwdlIf::hwBtCoex(void *ctx, int ch6_active)
{
  (void)ctx;
  (void)ch6_active;
}

inline errno_t __attribute__((noinline)) PianoWifiAwdlIf::awdlIfOutput(ifnet_t ifp, mbuf_t m)
{
  if (!m) return 0;
  PianoWifiAwdlIf *self = ifp ? static_cast<PianoWifiAwdlIf *>(ifnet_softc(ifp)) : nullptr;
  const size_t len = mbuf_pkthdr_len(m);
  if (!self || self->isStopping() || !self->fRt) {
    mbuf_freem(m);
    if (self && self->fRt) __atomic_fetch_add(&self->fRt->txDrops, 1u, __ATOMIC_RELAXED);
    return 0;
  }
  bpf_tap_out(ifp, DLT_EN10MB, m, nullptr, 0);
  const int rc = piano_wifi_net_awdl_tx_mbuf(self, m, uint32_t(len));
  mbuf_freem(m);
  if (rc == 0) {
    (void)ifnet_stat_increment_out(ifp, 1u, uint32_t(len), 0u);
    __atomic_fetch_add(&self->fRt->txPackets, 1u, __ATOMIC_RELAXED);
    return 0;
  }
  (void)ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
  __atomic_fetch_add(&self->fRt->txDrops, 1u, __ATOMIC_RELAXED);
  return (rc == ENOBUFS) ? ENOBUFS : 0;
}

inline int __attribute__((noinline)) PianoWifiAwdlIf::handleRequest(unsigned long cmd, pianowifi::a80211::Req *rq,
                                                                    void *kernelBuf, uint32_t kernelLen)
{
  if (!fRt || !fRt->lock || isStopping()) return ENXIO;
  if (!rq || (cmd != pianowifi::a80211::kSiocSA80211 && cmd != pianowifi::a80211::kSiocGA80211)) return EINVAL;
  const bool isSet = (cmd == pianowifi::a80211::kSiocSA80211);

  uint8_t *scratch = nullptr;
  uint8_t *buf = nullptr;
  uint32_t cap = 0u;
  uint32_t reqLen = kernelBuf ? kernelLen : rq->length;
  const uint32_t maxLen = kernelBuf ? 0x3c000u : awdlif::kAwdlMaxIoctlBuf;
  if (reqLen > maxLen) reqLen = maxLen;

  if (kernelBuf) {
    buf = static_cast<uint8_t *>(kernelBuf);
    cap = reqLen;
  } else if (rq->data && reqLen > 0u) {
    scratch = static_cast<uint8_t *>(IOMallocData(reqLen));
    if (!scratch) return ENOMEM;
    if (isSet) {
      if (copyin(rq->data, scratch, reqLen) != 0) {
        IOFreeData(scratch, reqLen);
        return EFAULT;
      }
    } else {
      memset(scratch, 0, reqLen);
    }
    buf = scratch;
    cap = reqLen;
  }

  int32_t reqVal = rq->value;
  uint32_t outLen = reqLen;
  static constexpr piano_awdl_errnos kErrnos = {EINVAL, EOPNOTSUPP};
  IOLockLock(fRt->lock);
  fRt->lockHeld = true;
  ++fRt->ioctlCount;
  fRt->lastIoctlType = rq->type;
  const int rc = piano_awdl_handle_ioctl(&fRt->state, &fRt->ops, &kErrnos, isSet ? 1 : 0, rq->type,
                                         &reqVal, &outLen, buf, cap);
  fRt->lockHeld = false;
  IOLockUnlock(fRt->lock);

  flushDeferredAfterUnlock();
  if (isSet && rq->type == PIANO_A80211_AWDL_PEER_PRESENCE) drainNodes();

  int ret = rc;
  if (ret == 0 && !isSet) {
    rq->value = reqVal;
    rq->length = outLen;
    if (scratch && rq->data && outLen > 0u) {
      const uint32_t n = outLen < cap ? outLen : cap;
      if (copyout(scratch, rq->data, n) != 0) ret = EFAULT;
    }
  }
  if (scratch) IOFreeData(scratch, cap);
  return ret;
}

inline errno_t PianoWifiAwdlIf::mediaIoctl(unsigned long cmd, void *data)
{
  const bool active = fRt ? (fRt->state.sync_enabled != 0u) : false;
  uint64_t userList = 0u;
  int32_t mediaWord = IFM_IEEE80211 | IFM_AUTO;
  if (pianowifi::awdl::fillMediaIoctlReply(cmd, data, active, mediaWord, userList, mediaWord) != 0) {
    return EINVAL;
  }
  if (userList != 0u) {
    const int err = copyout(&mediaWord, static_cast<user_addr_t>(userList), sizeof(mediaWord));
    if (err != 0) return errno_t(err);
  }
  return 0;
}

inline errno_t __attribute__((noinline)) PianoWifiAwdlIf::awdlIfIoctl(ifnet_t ifp, unsigned long cmd, void *data)
{
  PianoWifiAwdlIf *self = ifp ? static_cast<PianoWifiAwdlIf *>(ifnet_softc(ifp)) : nullptr;
  if (!self || self->isStopping()) return ENXIO;
  if (cmd == pianowifi::a80211::kSiocSA80211 || cmd == pianowifi::a80211::kSiocGA80211) {
    return errno_t(self->handleRequest(cmd, static_cast<pianowifi::a80211::Req *>(data), nullptr, 0));
  }
  bool isMedia64 = false;
  if (pianowifi::awdl::isMediaGetIoctl(cmd, isMedia64)) return self->mediaIoctl(cmd, data);
  if (cmd == SIOCSIFLLADDR) {
    struct ifreq *ifr = static_cast<struct ifreq *>(data);
    if (!ifr || ifr->ifr_addr.sa_len < 6) return EINVAL;
    uint8_t newMac[6];
    piano_awdl_memcpy(newMac, ifr->ifr_addr.sa_data, 6u);
    if (!piano_awdl_mac_valid_unicast(newMac)) return EINVAL;
    const errno_t e = ifnet_set_lladdr(ifp, newMac, 6u);
    if (e != 0) return e;
    bool hwActive = false;
    if (self->fRt && self->fRt->lock) {
      IOLockLock(self->fRt->lock);
      (void)piano_awdl_set_mac(&self->fRt->state, newMac);
      piano_awdl_memcpy(self->fRt->awdlMac, newMac, 6u);
      ++self->fRt->lladdrCount;
      hwActive = (self->fRt->state.sync_enabled != 0u);
      IOLockUnlock(self->fRt->lock);
    }
    if (OSData *macData = OSData::withBytes(newMac, 6u)) {
      self->setProperty("IOMACAddress", macData);
      macData->release();
    }
    if (hwActive) (void)piano_wifi_net_awdl_configure(1, 3u, newMac);
    self->postAwdlEvent(PIANO_A80211_EV_MAC_CHANGED, newMac, sizeof(newMac));
    return 0;
  }
  if (cmd == SIOCSIFFLAGS) {
    const uint32_t cur = uint32_t(ifnet_flags(ifp));
    uint32_t setFlags = 0, clearMask = 0;
    if (pianowifi::awdl::syncRunningFlagsOnIoctl(cur, setFlags, clearMask)) {
      (void)ifnet_set_flags(ifp, uint16_t(setFlags), uint16_t(clearMask));
    }
    (void)ifnet_set_link_quality(ifp, pianowifi::awdl::awdlLinkQuality((cur & IFF_UP) != 0u));
    if ((cur & IFF_UP) == 0u && self->fRt && self->fRt->lock) {
      IOLockLock(self->fRt->lock);
      self->fRt->lockHeld = true;
      if (self->fRt->state.sync_requested != 0u) {
        self->fRt->state.sync_requested = 0u;
        piano_awdl_clear_traffic_and_services(&self->fRt->state, &self->fRt->ops, 1, 1);
        piano_awdl_sync_hardware(&self->fRt->state, &self->fRt->ops);
      }
      self->fRt->lockHeld = false;
      IOLockUnlock(self->fRt->lock);
      self->flushDeferredAfterUnlock();
    }
    return 0;
  }
  if (cmd == SIOCSIFMTU) {
    struct ifreq *ifr = static_cast<struct ifreq *>(data);
    if (!ifr || ifr->ifr_mtu < 576 || ifr->ifr_mtu > 1500) return EINVAL;
    if (self->fRt) __atomic_store_n(&self->fRt->targetMtu, uint32_t(ifr->ifr_mtu), __ATOMIC_RELAXED);
    return ifnet_set_mtu(ifp, uint32_t(ifr->ifr_mtu));
  }
  if (cmd == SIOCADDMULTI || cmd == SIOCDELMULTI) return 0;
  return ether_ioctl(ifp, u_int32_t(cmd), data);
}

inline void PianoWifiAwdlIf::awdlIfDetach(ifnet_t ifp)
{
  PianoWifiAwdlIf *self = ifp ? static_cast<PianoWifiAwdlIf *>(ifnet_softc(ifp)) : nullptr;
  ifnet_release(ifp);
  if (self) __atomic_store_n(&self->fDetached, true, __ATOMIC_RELEASE);
}

inline IOReturn PianoWifiAwdlIf::sleepInterest(void *target, void *, UInt32 message, IOService *, void *, vm_size_t)
{
  auto *self = static_cast<PianoWifiAwdlIf *>(target);
  if (!self || !self->fRt || !self->fRt->lock || self->isStopping()) return kIOReturnSuccess;
  if (message == kIOMessageSystemWillSleep) {
    IOLockLock(self->fRt->lock);
    self->fRt->lockHeld = true;
    piano_awdl_handle_sleep(&self->fRt->state, &self->fRt->ops);
    self->fRt->lockHeld = false;
    IOLockUnlock(self->fRt->lock);
    self->flushDeferredAfterUnlock();
    IOLockLock(self->fRt->nodeLock);
    piano_awdl_nodes_clear(&self->fRt->nodes);
    IOLockUnlock(self->fRt->nodeLock);
    self->drainNodes();
  } else if (message == kIOMessageSystemHasPoweredOn || message == kIOMessageSystemWillNotSleep) {
    IOLockLock(self->fRt->lock);
    self->fRt->lockHeld = true;
    piano_awdl_handle_wake(&self->fRt->state, &self->fRt->ops);
    self->fRt->lockHeld = false;
    IOLockUnlock(self->fRt->lock);
    self->flushDeferredAfterUnlock();
  }
  return kIOReturnSuccess;
}

inline int __attribute__((noinline)) PianoWifiAwdlIf::awdlStatsSysctl(struct sysctl_oid *, void *, int,
                                                                        struct sysctl_req *req)
{
  PianoWifiAwdlIf *self = awdlif::sysctlEnter();
  if (!self || !self->fRt || !self->fRt->lock) {
    if (self) awdlif::sysctlLeave();
    const char empty[] = "awdl0=inactive";
    return SYSCTL_OUT(req, empty, sizeof(empty));
  }
  IOLockLock(self->fRt->lock);
  piano_wifi_net_awdl_status_get(&self->fRt->statsStatusScratch);
  const piano_awdl_status &st = self->fRt->statsStatusScratch;
  const uint32_t syncEn = self->fRt->state.sync_enabled;
  const uint32_t mode = self->fRt->state.oper_mode;
  const uint32_t ioctls = self->fRt->ioctlCount;
  const uint32_t lladdrCnt = self->fRt->lladdrCount;
  const int32_t lastIoc = self->fRt->lastIoctlType;
  const char *parentIf = self->fRt->state.parent_ifname[0] ? self->fRt->state.parent_ifname : "en0";
  const uint32_t svcs = self->fRt->state.active_service_count;
  const uint32_t sleepAcks = self->fRt->state.sleep_acks;
  const uint32_t nanRej = self->fRt->state.nan_rejects;
  const uint32_t evCnt = __atomic_load_n(&self->fRt->eventCount, __ATOMIC_RELAXED);
  const uint32_t evDrop = __atomic_load_n(&self->fRt->eventDrops, __ATOMIC_RELAXED);
  const uint64_t txP = __atomic_load_n(&self->fRt->txPackets, __ATOMIC_RELAXED);
  const uint64_t txD = __atomic_load_n(&self->fRt->txDrops, __ATOMIC_RELAXED);
  const uint64_t rxP = __atomic_load_n(&self->fRt->rxPackets, __ATOMIC_RELAXED);
  const uint64_t rxD = __atomic_load_n(&self->fRt->rxDrops, __ATOMIC_RELAXED);
  const uint32_t afRx = self->fRt->afRxCount;
  const uint32_t pres = self->fRt->nodePresenceCalls;
  const uint32_t absn = self->fRt->nodeAbsenceCalls;
  const uint32_t mtu = __atomic_load_n(&self->fRt->targetMtu, __ATOMIC_RELAXED);
  const uint32_t hwMode = st.enabled ? 3u : 0u;
  snprintf(self->fRt->statsBuf, sizeof(self->fRt->statsBuf),
           "awdl0 parent=%s hw_en=%u sync=%u mode=%u(hw=%u) master=%u peers=%u freq=%u mtu=%u dp=%u "
           "psf=%u/%u mif=%u/%u tx_ok=%llu tx_drop=%llu rx_ok=%llu rx_drop=%llu af_rx=%u ioctls=%u last_ioc=%d "
           "lladdr=%u svcs=%u sleep_acks=%u nan_rej=%u events=%u/%u nodes=%u/%u ba=%u/%u err=%u sw2wbm=%u coex=%u icmp_ign=%u",
           parentIf, unsigned(st.enabled), unsigned(syncEn), unsigned(mode), unsigned(hwMode),
           unsigned(st.is_master),
           unsigned(st.peer_count), unsigned(st.current_freq_mhz), unsigned(mtu), unsigned(st.dp.dp_mode),
           unsigned(st.tx_psf), unsigned(st.rx_psf), unsigned(st.tx_mif), unsigned(st.rx_mif),
           (unsigned long long)txP, (unsigned long long)txD, (unsigned long long)rxP, (unsigned long long)rxD,
           unsigned(afRx), unsigned(ioctls), int(lastIoc), unsigned(lladdrCnt), unsigned(svcs),
           unsigned(sleepAcks), unsigned(nanRej),
           unsigned(evCnt), unsigned(evDrop), unsigned(pres), unsigned(absn),
           unsigned(st.dp.ba_req_rx), unsigned(st.dp.ba_req_tx), unsigned(st.dp.mon_err_entries),
           unsigned(st.dp.sw2wbm_returned), unsigned(st.dp.coex_holds), unsigned(st.dp.icmpv6_ignored));
  char outLine[384];
  size_t outLen = strlen(self->fRt->statsBuf);
  if (outLen >= sizeof(outLine)) outLen = sizeof(outLine) - 1u;
  piano_awdl_memcpy(outLine, self->fRt->statsBuf, outLen);
  outLine[outLen] = '\0';
  IOLockUnlock(self->fRt->lock);
  const int err = SYSCTL_OUT(req, outLine, outLen + 1u);
  awdlif::sysctlLeave();
  return err;
}

inline int PianoWifiAwdlIf::awdlMtuSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoWifiAwdlIf *self = awdlif::sysctlEnter();
  int val = (self && self->fRt) ? int(__atomic_load_n(&self->fRt->targetMtu, __ATOMIC_RELAXED))
                                : int(awdlif::kAwdlDefaultMtu);
  int err = SYSCTL_OUT(req, &val, sizeof(val));
  if (!err && req->newptr && self && self->fRt) {
    int incoming = 0;
    err = SYSCTL_IN(req, &incoming, sizeof(incoming));
    if (!err) {
      if (incoming < 576 || incoming > 1500) err = EINVAL;
      else {
        __atomic_store_n(&self->fRt->targetMtu, uint32_t(incoming), __ATOMIC_RELAXED);
        if (self->fIfp) (void)ifnet_set_mtu(self->fIfp, uint32_t(incoming));
      }
    }
  }
  if (self) awdlif::sysctlLeave();
  return err;
}

inline int PianoWifiAwdlIf::awdlDpModeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoWifiAwdlIf *self = awdlif::sysctlEnter();
  int val = int(piano_wifi_net_awdl_get_dp_mode());
  int err = SYSCTL_OUT(req, &val, sizeof(val));
  if (!err && req->newptr && self && self->fRt) {
    int incoming = 0;
    err = SYSCTL_IN(req, &incoming, sizeof(incoming));
    if (!err) {
      if (incoming < 0 || incoming > 4) err = EINVAL;
      else {
        __atomic_store_n(&self->fRt->dpMode, uint32_t(incoming), __ATOMIC_RELAXED);
        piano_wifi_net_awdl_set_dp_mode(uint32_t(incoming));
      }
    }
  }
  if (self) awdlif::sysctlLeave();
  return err;
}

inline bool PianoWifiAwdlIf::registerSysctls()
{
  if (!awdlif::gSysctlGate) awdlif::gSysctlGate = IOSimpleLockAlloc();
  if (!awdlif::gSysctlGate) return false;
  const IOInterruptState s = IOSimpleLockLockDisableInterrupt(awdlif::gSysctlGate);
  awdlif::gSysctlOwner = this;
  awdlif::gSysctlBusy = 0;
  IOSimpleLockUnlockEnableInterrupt(awdlif::gSysctlGate, s);

  bzero(&awdlif::gOidStats, sizeof(awdlif::gOidStats));
  awdlif::gOidStats.oid_parent = &sysctl__machdep_children;
  awdlif::gOidStats.oid_number = OID_AUTO;
  awdlif::gOidStats.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  awdlif::gOidStats.oid_name = "piano_wifi_awdl_stats";
  awdlif::gOidStats.oid_handler = &PianoWifiAwdlIf::awdlStatsSysctl;
  awdlif::gOidStats.oid_fmt = "A";
  awdlif::gOidStats.oid_descr = "PianoWifi AWDL awdl0 runtime counters";
  awdlif::gOidStats.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&awdlif::gOidStats);

  bzero(&awdlif::gOidMtu, sizeof(awdlif::gOidMtu));
  awdlif::gOidMtu.oid_parent = &sysctl__machdep_children;
  awdlif::gOidMtu.oid_number = OID_AUTO;
  awdlif::gOidMtu.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  awdlif::gOidMtu.oid_name = "piano_wifi_awdl_mtu";
  awdlif::gOidMtu.oid_handler = &PianoWifiAwdlIf::awdlMtuSysctl;
  awdlif::gOidMtu.oid_fmt = "I";
  awdlif::gOidMtu.oid_descr = "PianoWifi awdl0 interface MTU (576..1500)";
  awdlif::gOidMtu.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&awdlif::gOidMtu);

  bzero(&awdlif::gOidDpMode, sizeof(awdlif::gOidDpMode));
  awdlif::gOidDpMode.oid_parent = &sysctl__machdep_children;
  awdlif::gOidDpMode.oid_number = OID_AUTO;
  awdlif::gOidDpMode.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  awdlif::gOidDpMode.oid_name = "piano_wifi_awdl_dp_mode";
  awdlif::gOidDpMode.oid_handler = &PianoWifiAwdlIf::awdlDpModeSysctl;
  awdlif::gOidDpMode.oid_fmt = "I";
  awdlif::gOidDpMode.oid_descr = "PianoWifi AWDL datapath mode (0..4)";
  awdlif::gOidDpMode.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&awdlif::gOidDpMode);
  return true;
}

inline void PianoWifiAwdlIf::unregisterSysctls()
{
  sysctl_unregister_oid(&awdlif::gOidStats);
  sysctl_unregister_oid(&awdlif::gOidMtu);
  sysctl_unregister_oid(&awdlif::gOidDpMode);
  if (!awdlif::gSysctlGate) return;
  const IOInterruptState s = IOSimpleLockLockDisableInterrupt(awdlif::gSysctlGate);
  awdlif::gSysctlOwner = nullptr;
  IOSimpleLockUnlockEnableInterrupt(awdlif::gSysctlGate, s);
  for (unsigned i = 0; i < 500u; ++i) {
    const IOInterruptState s2 = IOSimpleLockLockDisableInterrupt(awdlif::gSysctlGate);
    const unsigned busy = awdlif::gSysctlBusy;
    IOSimpleLockUnlockEnableInterrupt(awdlif::gSysctlGate, s2);
    if (!busy) break;
    IOSleep(10);
  }
}

inline bool PianoWifiAwdlIf::start(IOService *provider)
{
  if (!fRt || !IOService::start(provider)) return false;

  static const uint8_t kBroadcastMac[6] = {0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu};
  struct ifnet_init_eparams ep;
  bzero(&ep, sizeof(ep));
  ep.ver = IFNET_INIT_CURRENT_VERSION;
  ep.len = sizeof(ep);
  ep.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
  ep.name = "awdl";
  ep.unit = 0;
  ep.family = IFNET_FAMILY_ETHERNET;
  ep.subfamily = IFNET_SUBFAMILY_WIFI;
  ep.type = IFT_ETHER;
  ep.output = &PianoWifiAwdlIf::awdlIfOutput;
  ep.demux = ether_demux;
  ep.add_proto = ether_add_proto;
  ep.del_proto = ether_del_proto;
  ep.check_multi = ether_check_multi;
  ep.framer = ether_frameout;
  ep.ioctl = &PianoWifiAwdlIf::awdlIfIoctl;
  ep.detach = &PianoWifiAwdlIf::awdlIfDetach;
  ep.softc = this;
  ep.broadcast_addr = kBroadcastMac;
  ep.broadcast_len = 6u;

  if (ifnet_allocate_extended(&ep, &fIfp) != 0 || !fIfp) {
    awdlif::logLine("ifnet_allocate_extended(awdl0) failed");
    return false;
  }

  (void)ifnet_set_addrlen(fIfp, 6u);
  (void)ifnet_set_hdrlen(fIfp, 14u);
  (void)ifnet_set_mtu(fIfp, fRt->targetMtu);
  (void)ifnet_set_baudrate(fIfp, awdlif::kAwdlLinkSpeedBps);
  (void)ifnet_set_offload(fIfp, 0u);
  (void)ifnet_set_flags(fIfp, uint16_t(pianowifi::awdl::initialAwdlIfFlags()), 0xffffu);
  (void)ifnet_set_eflags(fIfp, awdlif::kAwdlIfefFlags, awdlif::kAwdlIfefFlags);

  struct sockaddr_dl sdl;
  bzero(&sdl, sizeof(sdl));
  sdl.sdl_len = sizeof(sdl);
  sdl.sdl_family = AF_LINK;
  sdl.sdl_type = IFT_ETHER;
  sdl.sdl_alen = 6u;
  piano_awdl_memcpy(LLADDR(&sdl), fRt->awdlMac, 6u);

  if (ifnet_attach(fIfp, &sdl) != 0) {
    awdlif::logLine("ifnet_attach(awdl0) failed");
    ifnet_release(fIfp);
    fIfp = nullptr;
    return false;
  }
  fIfAttached = true;
  (void)bpf_attach(fIfp, DLT_EN10MB, 14u, nullptr, nullptr);

  setName("awdl0");
  setProperty(kIOBuiltin, true);
  setProperty(kIOPrimaryInterface, false);
  setProperty("IOModel", "Qualcomm WCN7850 AWDL");
  setProperty("IOInterfaceName", "awdl0");
  setProperty("BSD Name", "awdl0");
  setProperty("IOInterfaceNamePrefix", "awdl");
  setProperty("IOInterfaceUnit", 0ULL, 32);
  if (OSData *macData = OSData::withBytes(fRt->awdlMac, 6u)) {
    setProperty("IOMACAddress", macData);
    macData->release();
  }
  setProperty("IO80211VirtualInterfaceRole", pianowifi::awdl::kAwdlVirtRole);
  setProperty("IOUserClientClass", "PianoWifiAwdlUc");
  setProperty("IOClassNameOverride", pianowifi::awdl::kAwdlClassOverride);
  setProperty("NativeSandboxGrantProcess",
              "airportd,sharingd,wifip2pd,wifivelocityd,ControlCenter,SystemUIServer,WiFiAgent,"
              "System Settings,configd,symptomsd,nesessionmanager,UserEventAgent,AirPlayXPCHelper,"
              "rapportd,nearbyd,mDNSResponder,identityservicesd");

  piano_wifi_net_awdl_client hwClient;
  bzero(&hwClient, sizeof(hwClient));
  hwClient.version = PIANO_WIFI_NET_AWDL_VERSION_BATCH;
  hwClient.ctx = this;
  hwClient.rx_eth = &PianoWifiAwdlIf::hwRxEth;
  hwClient.rx_eth_batch = &PianoWifiAwdlIf::hwRxEthBatch;
  hwClient.state_changed = &PianoWifiAwdlIf::hwStateChanged;
  hwClient.action_rx = &PianoWifiAwdlIf::hwActionRx;
  hwClient.bt_coex = &PianoWifiAwdlIf::hwBtCoex;
  const int rc = piano_wifi_net_awdl_attach(&hwClient);
  fHwAttached = (rc == 0);
  if (fHwAttached) piano_wifi_net_awdl_set_dp_mode(fRt->dpMode);

  fSysctlsRegistered = registerSysctls();
  if (IOService::getPMRootDomain()) {
    fSleepNotifier = registerSleepWakeInterest(&PianoWifiAwdlIf::sleepInterest, this, nullptr);
  }
  const uint32_t avail = 1u;
  postAwdlEvent(PIANO_A80211_EV_DRIVER_AVAILABLE, &avail, sizeof(avail));
  awdlif::logLine("attached awdl0 (hw=%s mtu=%u dp=%u sysctl=%u)", fHwAttached ? "ok" : "unavailable",
                  unsigned(fRt->targetMtu), unsigned(fRt->dpMode), fSysctlsRegistered ? 1u : 0u);
  return true;
}

inline IOReturn PianoWifiAwdlIf::newUserClient(task_t owningTask, void *security, UInt32 type,
                                               OSDictionary *properties, IOUserClient **handler)
{
  (void)properties;
  if (!handler) return kIOReturnBadArgument;
  if (type != 0 || isStopping()) {
    awdlif::logLine("newUserClient refused type=%u stopping=%u", unsigned(type), isStopping() ? 1u : 0u);
    return kIOReturnUnsupported;
  }
  PianoWifiAwdlUc *uc = OSTypeAlloc(PianoWifiAwdlUc);
  if (!uc || !uc->initWithTask(owningTask, security, type)) {
    OSSafeReleaseNULL(uc);
    return kIOReturnNoMemory;
  }
  if (!uc->attach(this) || !uc->start(this)) {
    uc->detach(this);
    uc->release();
    return kIOReturnError;
  }
  *handler = uc;
  return kIOReturnSuccess;
}

inline void PianoWifiAwdlIf::stop(IOService *provider)
{
  __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
  if (fSleepNotifier) {
    fSleepNotifier->remove();
    fSleepNotifier = nullptr;
  }
  if (fSysctlsRegistered) {
    unregisterSysctls();
    fSysctlsRegistered = false;
  }
  if (fHwAttached) {
    piano_wifi_net_awdl_sleep_quiesce();
    piano_wifi_net_awdl_detach(this);
    fHwAttached = false;
  }
  if (fIfp && fIfAttached) {
    if (ifnet_detach(fIfp) == 0) {
      for (unsigned i = 0; i < 200u && !__atomic_load_n(&fDetached, __ATOMIC_ACQUIRE); ++i) IOSleep(10);
    }
    fIfAttached = false;
    fIfp = nullptr;
  }
  IOService::stop(provider);
}

inline void PianoWifiAwdlIf::free()
{
  if (fRt) {
    if (fRt->drainLock) IOLockFree(fRt->drainLock);
    if (fRt->nodeLock) IOLockFree(fRt->nodeLock);
    if (fRt->lock) IOLockFree(fRt->lock);
    IOFreeData(fRt, sizeof(PianoWifiAwdlRuntime));
    fRt = nullptr;
  }
  IOService::free();
}
