// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PianoFingerprint.h"

#include <IOKit/IODeviceMemory.h>
#include <PianoPowerContract.h>
#include "../PianoPower/QcomRpmh.h"

extern "C" {
extern volatile uint32_t sm8750_rpmh_drv2_owner;
}

OSDefineMetaClassAndStructors(PianoFingerprint, IOService)

namespace {

using namespace pianofp;
constexpr uint32_t kPollIdlePeriodMs = 20;
constexpr uint32_t kPollActivePeriodMs = 5;

class Lock {
public:
    explicit Lock(IOLock *lock) : lock_(lock) { IOLockLock(lock_); }
    ~Lock() { IOLockUnlock(lock_); }
private:
    IOLock *const lock_;
};

IOMemoryMap *mapDevice(uint64_t pa, uint32_t bytes) {
    auto *memory = IODeviceMemory::withRange(pa, bytes);
    if (!memory) return nullptr;
    auto *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    if (map && !map->getVirtualAddress()) {
        map->release();
        return nullptr;
    }
    return map;
}

uint32_t findRail() {
    constexpr uint64_t kCmdDbPa = 0x81C60000ULL;
    constexpr uint32_t kCmdDbSize = 0x20000u;
    constexpr uint32_t kCmdDbSlvVrm = 4u;
    auto *map = mapDevice(kCmdDbPa, kCmdDbSize);
    if (!map) return 0;
    auto *db = static_cast<uint32_t *>(IOMallocData(kCmdDbSize));
    QcomRpmhResource resource = {};
    if (db) {
        const auto va = uintptr_t(map->getVirtualAddress());
        for (unsigned i = 0; i < kCmdDbSize / sizeof(*db); ++i)
            db[i] = pianoirq::rd32(va + i * sizeof(*db));
        if (qcom_cmd_db_find(reinterpret_cast<uint8_t *>(db), kCmdDbSize, "ldob9", &resource) != QcomRpmhOk)
            resource.address = 0;
        IOFreeData(db, kCmdDbSize);
    }
    map->release();
    // VRM base address must leave room for the enable and mode registers.
    return ((resource.address >> 16) & 7) == kCmdDbSlvVrm && !(resource.address & 0xf) ? resource.address : 0;
}

IOReturn rpmhWriteActive(const uint32_t *addrs, const uint32_t *vals, unsigned count) {
    constexpr uint64_t kRscDrv2Pa = 0x16520000ULL;
    constexpr uint32_t kRscSize = 0x00010000u;
    constexpr uint32_t kRscTcsOff = 0x00000D00u;
    constexpr uint32_t kDrv2TagFp = 0x46504944u; // 'FPID'
    if (!addrs || !vals || count == 0u || count > 4u) return kIOReturnBadArgument;
    auto *map = mapDevice(kRscDrv2Pa, kRscSize);
    if (!map) return kIOReturnNoMemory;
    const auto va = uintptr_t(map->getVirtualAddress());
    bool locked = false;
    for (unsigned step = 0; step < 200000u; ++step) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, kDrv2TagFp,
                                        false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            locked = true;
            break;
        }
        IODelay(10);
    }
    if (!locked) {
        map->release();
        return kIOReturnBusy;
    }
    const QcomRscLayout layout = qcom_rsc_layout(pianoirq::rd32(va));
    constexpr unsigned kTcs = 1u;
    const uint32_t irqBit = 1u << kTcs;
    QcomRpmhWrite writes[20]{};
    const unsigned n = qcom_rpmh_active_request(&layout, kTcs, addrs, vals, count, writes, 20u);
    IOReturn ret = kIOReturnSuccess;
    if (!n) {
        ret = kIOReturnBadArgument;
    } else {
        const uint32_t irqEn = pianoirq::rd32(va + kRscTcsOff);
        if ((irqEn & irqBit) == 0u) {
            pianoirq::wr32(va + kRscTcsOff, irqEn | irqBit);
            pianoirq::dsb();
        }
        pianoirq::wr32(va + kRscTcsOff + layout.irq_clear, irqBit);
        pianoirq::dsb();
        for (unsigned i = 0; i < n; ++i) {
            pianoirq::wr32(va + kRscTcsOff + writes[i].offset, writes[i].value);
            pianoirq::dsb();
        }
        bool done = false;
        for (unsigned t = 0; t < 200u; ++t) {
            if (pianoirq::rd32(va + kRscTcsOff + layout.irq_status) & irqBit) {
                done = true;
                break;
            }
            IODelay(200);
        }
        const unsigned m = qcom_rpmh_finish(&layout, kTcs, writes, 20u);
        for (unsigned i = 0; i < m; ++i) {
            pianoirq::wr32(va + kRscTcsOff + writes[i].offset, writes[i].value);
            pianoirq::dsb();
        }
        if (!done) ret = kIOReturnTimeout;
    }
    uint32_t expected = kDrv2TagFp;
    (void)__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, 0u,
                                      false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    map->release();
    return ret;
}

} // namespace

uint32_t PianoFingerprint::PinIo::readReset(uint32_t offset) const {
    const uint32_t v = pianoirq::rd32(reset + offset);
    pianoirq::dsb();
    return v;
}
uint32_t PianoFingerprint::PinIo::readIrq(uint32_t offset) const {
    const uint32_t v = pianoirq::rd32(irq + offset);
    pianoirq::dsb();
    return v;
}
void PianoFingerprint::PinIo::writeReset(uint32_t offset, uint32_t value) const {
    pianoirq::wr32(reset + offset, value);
    pianoirq::dsb();
}
void PianoFingerprint::PinIo::writeIrq(uint32_t offset, uint32_t value) const {
    pianoirq::wr32(irq + offset, value);
    pianoirq::dsb();
}
void PianoFingerprint::PinIo::sleepMs(uint32_t ms) const { IOSleep(ms); }

bool PianoFingerprint::start(IOService *provider) {
    mode_ = fingerprintBootMode(PE_boot_args());
    if (!mode_ || !IOService::start(provider)) return false;
    sessionLock_ = IOLockAlloc();
    pinsLock_ = IOLockAlloc();
    powerCall_ = thread_call_allocate(powerWorker, this);
    resetMap_ = mapDevice(kResetPa, kStride);
    irqMap_ = mapDevice(kIrqPa, kStride);
    if (!sessionLock_ || !pinsLock_ || !powerCall_ || !resetMap_ || !irqMap_) return false;

    io_ = {uintptr_t(resetMap_->getVirtualAddress()), uintptr_t(irqMap_->getVirtualAddress())};
    qtee_.setVerbose(mode_ == 2);
    // Reserve the 12 MiB contiguous TA staging buffer early at boot while RAM is unfragmented,
    // preventing late-boot -ENOMEM (-12) failures when loading the 11.7 MiB gfpia.mdt image.
    qtee_.preallocateTaBuffer();
    if (pianopower::join(this) != kIOReturnSuccess) {
        PMstop();
        return false;
    }
    pmJoined_ = true;
    setProperty("PianoFingerprintABI", PIANO_FP_ABI_VERSION, 32);
    setProperty("PianoFingerprintBootMode", mode_, 32);
    setProperty("PianoFingerprintSensor", "Goodix gf3656zs1");
    setProperty("PianoFingerprintRail", "vreg_l9b_3p3");
    setProperty("PianoFingerprintIrqMode", "TLMM raw latch poll");
    {
        Lock lock(sessionLock_);
        publishStatus();
    }
    registerService();
    return true;
}

void PianoFingerprint::stop(IOService *provider) {
    {
        Lock lock(sessionLock_);
        Lock pins(pinsLock_);
        stopping_ = true;
        parkSensor();
    }
    if (pmJoined_) {
        PMstop();
        pmJoined_ = false;
    }
    thread_call_cancel_wait(powerCall_);
    {
        Lock lock(sessionLock_);
        qtee_.shutdown();
        qtee_.releasePreallocatedTaBuffer();
    }
    IOService::stop(provider);
}

void PianoFingerprint::free() {
    if (powerCall_) thread_call_free(powerCall_);
    if (resetMap_) resetMap_->release();
    if (irqMap_) irqMap_->release();
    if (sessionLock_) IOLockFree(sessionLock_);
    if (pinsLock_) IOLockFree(pinsLock_);
    IOService::free();
}

// Lock order is session, then pins. IRQ polling only takes pins. PM takes the
// same locks so VFS/SMC work and new GPIO commands cannot cross the park.
bool PianoFingerprint::restoreSensor(bool pulse) {
    if (!powered_) {
        if (!rail_) rail_ = findRail();
        if (!rail_) {
            powerError_ = kIOReturnNotFound;
            return false;
        }
        const uint32_t addrs[3] = {rail_ + 8, rail_, rail_ + 4};
        const uint32_t vals[3] = {kSupplyMode, kSupplyMillivolts, 1};
        railVoted_ = true; // a failed batch may still have applied its enable
        powerError_ = rpmhWriteActive(addrs, vals, 3);
        if (powerError_) {
            const uint32_t disAddr = rail_ + 4, disVal = 0;
            if (!rpmhWriteActive(&disAddr, &disVal, 1)) railVoted_ = false;
            return false;
        }
        IOSleep(2); // let vreg_l9b_3p3 settle before releasing GPIO73 reset
        pins_.configure(io_);
        powered_ = true;
    }
    if (pulse) {
        pins_.pulse(io_);
        sensorReady_ = true;
        ++generation_;
    }
    powerError_ = 0;
    return true;
}

void PianoFingerprint::parkSensor() {
    if (powered_) {
        pins_.disarm(io_);
        pins_.reset(io_, false);
        powered_ = sensorReady_ = false;
        pins_.level = 0;
        ++generation_;
        qtee_.invalidateController();
    }
    if (railVoted_) {
        const uint32_t disAddr = rail_ + 4, disVal = 0;
        powerError_ = rpmhWriteActive(&disAddr, &disVal, 1);
        if (!powerError_) railVoted_ = false;
    }
    IOLockWakeup(pinsLock_, &pins_, false);
}

void PianoFingerprint::applyPower(bool on) {
    {
        Lock lock(pinsLock_);
        systemOn_ = on;
        if (!on || stopping_) parkSensor();
        else if (owner_ && !sensorReady_) restoreSensor(true);
        powerTransition_ = false;
        IOLockWakeup(pinsLock_, &pins_, false);
    }
    publishStatus();
}

void PianoFingerprint::powerWorker(thread_call_param_t context, thread_call_param_t param) {
    auto *self = static_cast<PianoFingerprint *>(context);
    {
        Lock lock(self->sessionLock_);
        self->applyPower(reinterpret_cast<uintptr_t>(param) == pianopower::kOn);
    }
    self->acknowledgeSetPowerState();
}

IOReturn PianoFingerprint::setPowerState(unsigned long state, IOService *) {
    {
        Lock lock(pinsLock_);
        if (stopping_) return pianopower::kAckNow;
        powerTransition_ = true;
        IOLockWakeup(pinsLock_, &pins_, false);
    }
    if (!IOLockTryLock(sessionLock_)) {
        thread_call_enter1(powerCall_, reinterpret_cast<void *>(uintptr_t(state)));
        return 30000000; // microseconds, with explicit acknowledgment by powerWorker
    }
    applyPower(state == pianopower::kOn);
    IOLockUnlock(sessionLock_);
    return pianopower::kAckNow;
}

IOReturn PianoFingerprint::newUserClient(task_t task, void *security, UInt32 type,
                                         OSDictionary *properties, IOUserClient **out) {
    if (!out) return kIOReturnBadArgument;
    *out = nullptr;
    if (!mode_ || !sessionLock_ || type != PIANO_FP_OPEN_TYPE) return kIOReturnUnsupported;
    if (!task || task != current_task() ||
        IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;

    Lock lock(sessionLock_);
    if (stopping_) return kIOReturnOffline;
    if (owner_) return kIOReturnExclusiveAccess;
    auto *client = new PianoFingerprintUserClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    {
        Lock pins(pinsLock_);
        owner_ = client;
        if (systemOn_ && !powerTransition_ && !sensorReady_) restoreSensor(true);
    }
    publishStatus();
    *out = client;
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::newUserClient(task_t task, void *security, UInt32 type, IOUserClient **out) {
    return newUserClient(task, security, type, nullptr, out);
}

void PianoFingerprint::releaseClient(PianoFingerprintUserClient *client) {
    Lock lock(sessionLock_);
    Lock pins(pinsLock_);
    if (owner_ == client) {
        owner_ = nullptr;
        if (powered_) pins_.disarm(io_);
        IOLockWakeup(pinsLock_, &pins_, false);
    }
}

void PianoFingerprint::fillIrq(PianoFpIrqStatus &out, uint32_t flags) {
    out = {pins_.count, pins_.level, flags | (pins_.armed ? uint32_t(PianoFpIrqArmed) : 0u), generation_};
}

IOReturn PianoFingerprint::irqMethod(PianoFingerprintUserClient *client, uint32_t selector,
                                     const PianoFpIrqWaitRequest *wait, PianoFpIrqStatus &out) {
    Lock lock(pinsLock_);
    if (owner_ != client || stopping_) return kIOReturnOffline;
    if (!systemOn_ || powerTransition_ || !sensorReady_) return kIOReturnNotReady;
    if (selector == PianoFpIrqRearm) {
        pins_.sample(io_);
        pins_.rearm(io_);
        fillIrq(out);
        IOLockWakeup(pinsLock_, &pins_, false);
        return kIOReturnSuccess;
    }
    if (wait->timeoutMs > PIANO_FP_IRQ_WAIT_MAX_MS) return kIOReturnBadArgument;
    const uint32_t generation = generation_;
    const uint64_t expires = pianoirq::nowMs() + wait->timeoutMs;
    for (;;) {
        if (owner_ != client || stopping_) return kIOReturnOffline;
        if (!systemOn_ || powerTransition_ || !sensorReady_) return kIOReturnNotReady;
        if (pins_.sample(io_)) IOLockWakeup(pinsLock_, &pins_, false);
        if (pins_.count != wait->lastCount || generation_ != generation) break;
        const uint64_t now = pianoirq::nowMs();
        if (now >= expires) {
            fillIrq(out, PianoFpIrqTimedOut);
            return kIOReturnSuccess;
        }
        const uint64_t remain = expires - now;
        const uint32_t pollPeriod = pins_.level ? kPollActivePeriodMs : kPollIdlePeriodMs;
        const uint32_t interval = pins_.armed && remain > pollPeriod ? pollPeriod : uint32_t(remain);
        uint64_t deadline;
        clock_interval_to_deadline(interval, NSEC_PER_MSEC, &deadline);
        if (IOLockSleepDeadline(pinsLock_, &pins_, deadline, THREAD_INTERRUPTIBLE) == THREAD_INTERRUPTED)
            return kIOReturnAborted;
    }
    fillIrq(out, pins_.count != wait->lastCount ? PianoFpIrqChanged : 0u);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::reset(const PianoFpResetRequest &req, PianoFpIrqStatus &out) {
    if (req.reserved || req.action > PianoFpResetRelease) return kIOReturnBadArgument;
    Lock lock(pinsLock_);
    if (!restoreSensor(false)) return kIOReturnNotReady;
    if (req.action == PianoFpResetPulse) {
        pins_.pulse(io_);
    } else {
        pins_.disarm(io_);
        pins_.reset(io_, req.action == PianoFpResetRelease);
        if (req.action == PianoFpResetRelease) io_.sleepMs(10);
    }
    sensorReady_ = req.action != PianoFpResetAssert;
    pins_.sample(io_);
    qtee_.invalidateController();
    ++generation_;
    fillIrq(out);
    IOLockWakeup(pinsLock_, &pins_, false);
    return kIOReturnSuccess;
}

void PianoFingerprint::fillInfo(PianoFpInfo &out) {
    Lock lock(pinsLock_);
    if (powered_ && systemOn_ && !powerTransition_ && pins_.sample(io_)) IOLockWakeup(pinsLock_, &pins_, false);
    const auto qtee = qtee_.status();
    uint32_t state = PianoFpPollingIrq;
    if (powered_) state |= PianoFpPowered;
    if (sensorReady_) state |= PianoFpSensorReady;
    if (qtee.ready) state |= PianoFpQteeReady;
    if (qtee_.controller()) state |= PianoFpControllerReady;
    if (qtee_.faulted()) state |= PianoFpTransportFaulted;
    out = {PIANO_FP_ABI_VERSION, mode_, state, qtee.listenerMask, generation_, pins_.count, pins_.level, qtee_.controller(),
           PIANO_FP_IMAGE_MAX, PIANO_FP_PAYLOAD_MAX, qtee.scmStatus, qtee.qteeResult, qtee.callbackCount, qtee_.storageError(),
           powerError_, 0};
}

void PianoFingerprint::publishStatus() {
    PianoFpInfo status;
    fillInfo(status);
    setProperty("PianoFingerprintState", status.state, 32);
    setProperty("PianoFingerprintGeneration", status.generation, 32);
    setProperty("PianoFingerprintListeners", status.listenerMask, 32);
    setProperty("PianoFingerprintPowerError", uint32_t(status.lastPowerError), 32);
    setProperty("PianoFingerprintScmStatus", uint32_t(status.lastScm), 32);
    setProperty("PianoFingerprintQteeResult", uint32_t(status.lastQtee), 32);
}

IOReturn PianoFingerprint::method(PianoFingerprintUserClient *client, uint32_t selector, const void *in, void *out) {
    if (selector == PianoFpIrqWait || selector == PianoFpIrqRearm)
        return irqMethod(client, selector, static_cast<const PianoFpIrqWaitRequest *>(in), *static_cast<PianoFpIrqStatus *>(out));

    Lock lock(sessionLock_);
    {
        Lock pins(pinsLock_);
        if (owner_ != client || stopping_) return kIOReturnOffline;
        if (selector != PianoFpGetInfo && selector != PianoFpConfigureStorage && (!systemOn_ || powerTransition_))
            return kIOReturnNotReady;
    }
    IOReturn result = kIOReturnSuccess;
    switch (selector) {
        case PianoFpGetInfo:
            fillInfo(*static_cast<PianoFpInfo *>(out));
            return kIOReturnSuccess;
        case PianoFpReset:
            result = reset(*static_cast<const PianoFpResetRequest *>(in), *static_cast<PianoFpIrqStatus *>(out));
            break;
        case PianoFpQteeProbe:
            qtee_.probe();
            *static_cast<PianoFpQteeStatus *>(out) = qtee_.status();
            break;
        case PianoFpQteeInit:
            qtee_.init();
            *static_cast<PianoFpQteeStatus *>(out) = qtee_.status();
            break;
        case PianoFpLoadTa:
            if (!sensorReady_) return kIOReturnNotReady;
            result = qtee_.load(*static_cast<const PianoFpLoadRequest *>(in), *static_cast<PianoFpLoadResponse *>(out));
            break;
        case PianoFpSendRequest:
            if (!sensorReady_) return kIOReturnNotReady;
            result = qtee_.send(*static_cast<const PianoFpSendRequestData *>(in), *static_cast<PianoFpSendResponse *>(out));
            break;
        case PianoFpConfigureStorage:
            result = qtee_.configure(*static_cast<const PianoFpStorageConfig *>(in));
            *static_cast<PianoFpQteeStatus *>(out) = qtee_.status();
            break;
        default:
            return kIOReturnUnsupported;
    }
    publishStatus();
    return result;
}
