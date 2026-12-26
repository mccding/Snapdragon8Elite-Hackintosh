// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PianoFingerprintQtee.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <PianoDspMemory.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

extern "C" {
extern unsigned long gPhysBase, gPhysSize;
}

#define PIANO_SCM_LOCK_KERNEL 1
#include <PianoScmLock.h>

namespace pianofp {
namespace {

PIANO_SCM_KERNEL_LOCK(gScmLock, 0x46505254u, "PianoFingerprint"); // FPRT

class ScmLock {
public:
    ScmLock() { piano_scm_kernel_take(&gScmLock); }
    ~ScmLock() { piano_scm_kernel_give(&gScmLock); }
};

using wire::SmcResult;

uint64_t nowMs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

SmcResult smcOnce(const wire::SmcArgs &args, uint64_t session = 0) {
    register uint64_t x0 asm("x0") = args.fn, x1 asm("x1") = args.info, x2 asm("x2") = args.a;
    register uint64_t x3 asm("x3") = args.b, x4 asm("x4") = args.c, x5 asm("x5") = args.d;
    register uint64_t x6 asm("x6") = session, x7 asm("x7") = 0;
    asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                 :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    return {int64_t(x0), x1, x2, x3, x6};
}

// All yielding calls use the shared SCM lock. Resume interrupted calls with
// their original argument registers and returned X6. WAITQ changes the
// active call, so busy after a resume retries that resume.
SmcResult smc(const wire::SmcArgs &request) {
    return wire::call(request, smcOnce, nowMs, [](uint32_t ms) { IOSleep(ms); }, [] {
        // Drain the SM8750 wait-queue context like the native SCM path.
        for (unsigned n = 0; n != 16; ++n) {
            const auto ctx = smcOnce({wire::kWaitContextFn, 0, 0, 0, 0, 0});
            if (ctx.status || !uint32_t(ctx.x3)) break;
        }
    });
}

void sync(const void *data, uint32_t size) {
    uint64_t ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t stride = uintptr_t(4) << ((ctr >> 16) & 15);
    const uintptr_t start = reinterpret_cast<uintptr_t>(data);
    for (uintptr_t p = start & ~(stride - 1); p < start + size; p += stride)
        asm volatile("dc civac, %0" :: "r"(p) : "memory");
    asm volatile("dsb sy" ::: "memory");
}

void zeroWords(void *dst, uint32_t size) {
    auto *w = static_cast<volatile uint64_t *>(dst);
    const uint32_t n = size / 8;
    for (uint32_t i = 0; i < n; ++i) w[i] = 0;
    auto *b = reinterpret_cast<volatile uint8_t *>(w + n);
    for (uint32_t i = n * 8; i < size; ++i) *b++ = 0;
}

void copyToIo(void *dst, const void *src, uint32_t size) {
    auto *dw = static_cast<volatile uint64_t *>(dst);
    const auto *sb = static_cast<const uint8_t *>(src);
    const uint32_t n = size / 8;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t v;
        memcpy(&v, sb + i * 8, 8);
        dw[i] = v;
    }
    auto *db = reinterpret_cast<volatile uint8_t *>(dw + n);
    for (uint32_t i = n * 8; i < size; ++i) *db++ = sb[i];
}

void copyFromIo(void *dst, const void *src, uint32_t size) {
    auto *db = static_cast<uint8_t *>(dst);
    const auto *sw = static_cast<const volatile uint64_t *>(src);
    const uint32_t n = size / 8;
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t v = sw[i];
        memcpy(db + i * 8, &v, 8);
    }
    const auto *sb = reinterpret_cast<const volatile uint8_t *>(sw + n);
    for (uint32_t i = n * 8; i < size; ++i) db[i] = *sb++;
}

bool secureObject(uint32_t id) { return id > wire::kRoot && !(id & wire::kPrimordial); }

bool overlapsXnuDram(uint64_t pa, uint64_t bytes) {
    if (!gPhysSize || !bytes || pa > UINT64_MAX - bytes) return true;
    const uint64_t xnuStart = uint64_t(gPhysBase);
    const uint64_t xnuEnd = xnuStart + uint64_t(gPhysSize);
    return pa < xnuEnd && (pa + bytes) > xnuStart;
}

bool canBorrowCdsp() {
    uint32_t cdspArg = 0;
    if (PE_parse_boot_argn("piano-cdsp", &cdspArg, sizeof(cdspArg)) && cdspArg != 0)
        return false;
    if (OSDictionary *matching = IOService::serviceMatching("PianoCdsp")) {
        OSIterator *it = IOService::getMatchingServices(matching);
        matching->release();
        if (it) {
            OSObject *svc = it->getNextObject();
            it->release();
            if (svc) return false;
        }
    }
    return true;
}

} // namespace

IOReturn Qtee::configure(const PianoFpStorageConfig &config) {
    constexpr uint32_t required = PianoFpListenerFs | PianoFpListenerGpfs;
    char root[PIANO_FP_PATH_BYTES];
    if (config.reserved || (config.listenerMask & required) != required ||
        (config.listenerMask & ~(required | PianoFpListenerTime)) ||
        !listener::storageRoot(config.root, root)) return kIOReturnBadArgument;
    if (config.listenerMask == requestedListeners_ && !strcmp(root, storageRoot_)) return kIOReturnSuccess;
    if (registration_ || faulted_) return kIOReturnBusy;
    storage_.clear();
    memcpy(storageRoot_, root, sizeof(root));
    requestedListeners_ = config.listenerMask;
    return kIOReturnSuccess;
}

bool Qtee::ready() const {
    return !faulted_ && loader_ && registeredListeners_ == requestedListeners_;
}

PianoFpQteeStatus Qtee::status() const {
    return {lastScm_, lastResult_, available_, registeredListeners_, ready(), callbacks_};
}

void Qtee::probe() {
    lastScm_ = lastResult_ = 0;
    if (faulted_) {
        lastResult_ = -EIO;
        return;
    }
    if (available_) return;
    SmcResult result;
    {
        ScmLock lock;
        constexpr uint32_t fn = wire::kInvokeFn & 0x3fffffffu;
        result = smc({0x42000601, 1, fn, 0, 0, 0});
        if (result.status < 0 && result.status != -12) result = smc({0xc2000601, 1, fn, 0, 0, 0});
    }
    lastScm_ = int32_t(result.status);
    available_ = !result.status && result.type != 0;
    if (!available_) lastResult_ = -ENOTSUP;
}

bool Qtee::preallocateTaBuffer(uint32_t bytes) {
    auto preallocOne = [&](const char *label, uint32_t reqBytes,
                           IOBufferMemoryDescriptor *&memOut, uint8_t *&vaOut,
                           uint64_t &paOut, uint32_t &sizeOut, bool &busyOut) -> bool {
        if (memOut) return true;
        const uint32_t size = wire::sharedBytes(reqBytes);
        if (!size || size > PIANO_FP_IMAGE_MAX) return false;
        auto *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous, size, 0xfffffffff000ULL);
        if (!memory) {
            IOLog("PianoFingerprint: early %s buffer alloc (%u bytes) failed\n", label, size);
            return false;
        }
        if (memory->prepare() != kIOReturnSuccess) {
            memory->release();
            IOLog("PianoFingerprint: early %s buffer prepare (%u bytes) failed\n", label, size);
            return false;
        }
        IOByteCount segmentBytes = 0;
        const auto pa = memory->getPhysicalSegment(0, &segmentBytes, kIOMemoryMapperNone);
        auto *va = static_cast<uint8_t *>(memory->getBytesNoCopy());
        if (!pa || (pa & 0xfff) || segmentBytes < size || !va) {
            memory->complete();
            memory->release();
            IOLog("PianoFingerprint: early %s buffer segment invalid (pa=%#llx seg=%llu)\n",
                  label, static_cast<unsigned long long>(pa), static_cast<unsigned long long>(segmentBytes));
            return false;
        }
        memset(va, 0, size);
        sync(va, size);
        memOut = memory;
        vaOut = va;
        paOut = pa;
        sizeOut = size;
        busyOut = false;
        IOLog("PianoFingerprint: preallocated %u KiB %s buffer at pa=%#llx\n",
              size / 1024u, label, static_cast<unsigned long long>(pa));
        return true;
    };
    const bool okTa = preallocOne("TA", bytes, taImageMem_, taImageVa_, taImagePa_, taImageSize_, taImageBusy_);
    (void)preallocOne("invoke", wire::kInvokeBytes, invokeMem_, invokeVa_, invokePa_, invokeSize_, invokeBusy_);
    (void)preallocOne("GPFS", wire::kGpfsBytes, gpfsMem_, gpfsVa_, gpfsPa_, gpfsSize_, gpfsBusy_);
    return okTa;
}

bool Qtee::allocate(Region &region, uint32_t bytes) {
    if (region.bridged && !region.pinned) return true;
    if (region.inUse() || !bytes || bytes > PIANO_FP_IMAGE_MAX) return false;
    const uint32_t size = wire::sharedBytes(bytes);
    // Only actual TA images (> kInvokeBytes = 4 MiB) may use taImageMem_ or the CDSP carveout;
    // otherwise in_ (4 MiB) steals taImageMem_ and permanently blocks gfpia.mdt with -ENOMEM (-12).
    const bool largeTa = (size > wire::kInvokeBytes);
    auto bridgeCached = [&](IOBufferMemoryDescriptor *mem, uint8_t *va, uint64_t pa,
                            bool &busyFlag, bool isTa, bool isInvoke, bool isGpfs) -> bool {
        memset(va, 0, size);
        sync(va, size);
        SmcResult result;
        {
            ScmLock lock;
            result = smc(wire::bridgeCreate(pa, size));
        }
        lastScm_ = int32_t(result.status);
        lastResult_ = result.status ? 0 : int32_t(result.type);
        busyFlag = true;
        region = {mem, nullptr, va, pa, result.result, size, 0, 0, 0, 0, -1, false, false, false,
                  isTa, isInvoke, isGpfs, false};
        if (!result.status && !result.type) {
            region.bridged = true;
            return true;
        }
        if (result.status > 0) {
            region.pinned = true;
            faulted_ = true;
        } else {
            destroy(region);
        }
        return false;
    };
    if (largeTa && taImageMem_ && !taImageBusy_ && taImageSize_ >= size) {
        return bridgeCached(taImageMem_, taImageVa_, taImagePa_, taImageBusy_, true, false, false);
    }
    if (!largeTa && size == wire::kInvokeBytes && invokeMem_ && !invokeBusy_ && invokeSize_ >= size) {
        return bridgeCached(invokeMem_, invokeVa_, invokePa_, invokeBusy_, false, true, false);
    }
    if (!largeTa && size == wire::sharedBytes(wire::kGpfsBytes) && gpfsMem_ && !gpfsBusy_ && gpfsSize_ >= size) {
        return bridgeCached(gpfsMem_, gpfsVa_, gpfsPa_, gpfsBusy_, false, false, true);
    }
    constexpr uint64_t masks[] = {0xfffffffff000ULL};
    for (const uint64_t mask : masks) {
        auto *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous, size, mask);
        if (!memory) continue;
        if (memory->prepare() != kIOReturnSuccess) {
            memory->release();
            continue;
        }
        IOByteCount segmentBytes = 0;
        const auto pa = memory->getPhysicalSegment(0, &segmentBytes, kIOMemoryMapperNone);
        auto *va = static_cast<uint8_t *>(memory->getBytesNoCopy());
        if (!pa || (pa & 0xfff) || segmentBytes < size || !va) {
            memory->complete();
            memory->release();
            continue;
        }

        memset(va, 0, size);
        sync(va, size);
        SmcResult result;
        {
            ScmLock lock;
            result = smc(wire::bridgeCreate(pa, size));
        }
        lastScm_ = int32_t(result.status);
        lastResult_ = result.status ? 0 : int32_t(result.type);
        bool cached = false;
        if (largeTa && !taImageMem_) {
            taImageMem_ = memory;
            taImageVa_ = va;
            taImagePa_ = pa;
            taImageSize_ = size;
            taImageBusy_ = true;
            cached = true;
        }
        region = {memory, nullptr, va, pa, result.result, size, 0, 0, 0, 0, -1, false, false, false,
                  cached, false, false, false};
        if (!result.status && !result.type) {
            region.bridged = true;
            return true;
        }
        if (result.status > 0) {
            region.pinned = true;
            faulted_ = true;
        } else {
            destroy(region);
        }
        return false;
    }
    // Fallback for large TA images (e.g. 11.7 MiB gfpia.mdt) when XNU contiguous RAM is fragmented:
    // use the 25 MiB <4 GiB EfiReserved CDSP carveout (PIANO_CDSP_FW_BASE) transiently during TA load,
    // only when PianoCdsp is inactive and the range does not overlap XNU-managed DRAM.
    if (largeTa && size <= PIANO_CDSP_FW_BYTES && !cdspBusy_ &&
        canBorrowCdsp() && !overlapsXnuDram(PIANO_CDSP_FW_BASE, size)) {
        const uint64_t pa = PIANO_CDSP_FW_BASE;
        auto *devMem = IODeviceMemory::withRange(pa, size);
        auto *map = devMem ? devMem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        if (devMem) devMem->release();
        auto *va = map ? reinterpret_cast<uint8_t *>(map->getVirtualAddress()) : nullptr;
        if (map && va) {
            zeroWords(va, size);
            sync(va, size);
            SmcResult result;
            {
                ScmLock lock;
                result = smc(wire::bridgeCreate(pa, size));
            }
            lastScm_ = int32_t(result.status);
            lastResult_ = result.status ? 0 : int32_t(result.type);
            cdspBusy_ = true;
            region = {nullptr, map, va, pa, result.result, size, 0, 0, 0, 0, -1, false, false, false,
                      false, false, false, true};
            if (!result.status && !result.type) {
                region.bridged = true;
                return true;
            }
            if (result.status > 0) {
                region.pinned = true;
                faulted_ = true;
            } else {
                destroy(region);
            }
            return false;
        }
        if (map) map->release();
    }
    lastResult_ = -ENOMEM;
    return false;
}

bool Qtee::allocateLow32(Region &region, uint32_t bytes) {
    constexpr uint32_t kLowSlotBytes = uint32_t(PIANO_DSP_MEMORY_FINGERPRINT_BYTES / 2);
    static_assert(wire::sharedBytes(wire::goodixSpan(PIANO_FP_PAYLOAD_MAX)) <= kLowSlotBytes,
                  "max Goodix payload fits low32 slot");
    if (region.bridged && !region.pinned) return true;
    if (region.inUse() || !bytes) return false;
    const uint32_t size = wire::sharedBytes(bytes);
    if (size > kLowSlotBytes) {
        lastResult_ = -ENOMEM;
        return false;
    }
    int8_t slot = -1;
    for (int8_t i = 0; i < 2; ++i) {
        if (!lowSlotUsed_[i]) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        lastResult_ = -ENOMEM;
        return false;
    }
    const uint64_t pa = PIANO_DSP_MEMORY_FINGERPRINT + uint64_t(slot) * kLowSlotBytes;
    if (overlapsXnuDram(pa, size)) {
        lastResult_ = -EACCES;
        return false;
    }
    auto *devMem = IODeviceMemory::withRange(pa, size);
    auto *map = devMem ? devMem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (devMem) devMem->release();
    auto *va = map ? reinterpret_cast<uint8_t *>(map->getVirtualAddress()) : nullptr;
    if (!map || !va) {
        if (map) map->release();
        lastResult_ = -ENOMEM;
        return false;
    }
    lowSlotUsed_[slot] = true;
    zeroWords(va, size);
    sync(va, size);
    SmcResult result;
    {
        ScmLock lock;
        result = smc(wire::bridgeCreate(pa, size));
    }
    lastScm_ = int32_t(result.status);
    lastResult_ = result.status ? 0 : int32_t(result.type);
    if (verbose_)
        IOLog("PianoFingerprint: low32 slot=%d pa=%#llx size=%#x scm=%d res=%d bridge=%#llx\n",
              int(slot), static_cast<unsigned long long>(pa), size, lastScm_, lastResult_,
              static_cast<unsigned long long>(result.result));
    region = {nullptr, map, va, pa, result.result, size, 0, 0, 0, 0, slot, false, false, false,
              false, false, false, false};
    if (!result.status && !result.type) {
        region.bridged = true;
        return true;
    }
    if (result.status > 0) {
        region.pinned = true;
        faulted_ = true;
    } else {
        destroy(region);
    }
    return false;
}

void Qtee::destroy(Region &region) {
    if (!region.inUse() || region.pinned || region.mapRefs || region.objectRefs) return;
    if (region.bridged) {
        SmcResult result;
        {
            ScmLock lock;
            result = smc(wire::bridgeDelete(region.bridge));
        }
        if (result.status || result.type) {
            region.pinned = true;
            if (result.status > 0) faulted_ = true;
            IOLog("PianoFingerprint: bridge delete failed (%lld/%llu); shared pages retained\n",
                  static_cast<long long>(result.status), static_cast<unsigned long long>(result.type));
            return;
        }
    }
    wire::wipe(region.va, region.size);
    sync(region.va, region.size);
    if (region.lowMap) {
        region.lowMap->release();
        if (region.lowSlot >= 0 && region.lowSlot < 2) lowSlotUsed_[region.lowSlot] = false;
        if (region.borrowedCdsp) cdspBusy_ = false;
    } else if (region.cachedTa && region.memory == taImageMem_) {
        taImageBusy_ = false;
    } else if (region.cachedInvoke && region.memory == invokeMem_) {
        invokeBusy_ = false;
    } else if (region.cachedGpfs && region.memory == gpfsMem_) {
        gpfsBusy_ = false;
    } else if (region.memory) {
        region.memory->complete();
        region.memory->release();
    }
    region = {};
    region.lowSlot = -1;
}

Qtee::Region *Qtee::makeObject(uint32_t size, bool requireLow32) {
    reap();
    if (!faulted_) {
        for (auto &region : regions_) {
            if (region.inUse()) continue;
            const bool ok = requireLow32 ? allocateLow32(region, size) : allocate(region, size);
            if (!ok) return nullptr;
            uint32_t id;
            do { id = 0x81000000u | (++objectSerial_ & 0xffffffu); } while (findObject(id, false));
            region.object = id;
            return &region;
        }
    }
    lastResult_ = faulted_ ? -EIO : -ENOSPC;
    return nullptr;
}

Qtee::Region *Qtee::findObject(uint32_t id, bool mapping) {
    if (!id) return nullptr;
    for (auto &region : regions_)
        if (region.inUse() && (mapping ? region.mapping : region.object) == id) return &region;
    return nullptr;
}

void Qtee::releaseLocal(uint32_t id) {
    if (auto *r = findObject(id, true)) {
        if (r->mapRefs && --r->mapRefs == 0) r->mapping = 0;
    } else if (auto *region = findObject(id, false)) {
        if (region->objectRefs) --region->objectRefs;
    }
}

void Qtee::releaseRemote(uint32_t id) {
    if (secureObject(id) && !faulted_) run({id, wire::kRelease, {0, 0, 0, 0}});
}

void Qtee::reap() {
    if (faulted_) return;
    for (auto &r : regions_) if (r.retired) destroy(r);
}

bool Qtee::handleListener(Listener &listener) {
    auto &r = *listener.region;
    sync(r.va, r.size);
    bool ok;
    if (listener.id == wire::kFsId) {
        ok = listener::dispatchFs(r.va, r.size, storage_, fsError_);
        storageError_ = fsError_;
    } else if (listener.id == wire::kGpfsId) {
        ok = listener::dispatchGpfs(r.va, r.size, storage_, storageError_);
    } else {
        clock_sec_t seconds = 0;
        clock_nsec_t nanos = 0;
        clock_get_calendar_nanotime(&seconds, &nanos);
        ok = listener::dispatchTime(r.va, r.size, seconds, nanos);
    }
    sync(r.va, r.size);
    return ok;
}

int32_t Qtee::dispatch(const wire::Message &m) {
    const uint32_t op = m.op & 0xffff;
    const uint32_t counts = m.counts.word();
    if (op == wire::kRelease || op == wire::kRetain) {
        if (counts) return wire::kInvalid;
        if (op == wire::kRelease) {
            releaseLocal(m.object);
        } else {
            auto *r = findObject(m.object, true);
            if (r && r->mapRefs != UINT32_MAX) {
                ++r->mapRefs;
            } else if ((r = findObject(m.object, false)) && r->objectRefs != UINT32_MAX) {
                ++r->objectRefs;
            } else if (m.object != wire::kPrimordial) {
                for (const auto &listener : listeners_)
                    if (m.object == listener.callback && listener.region) return 0;
                return wire::kUnavailable;
            }
        }
        return 0;
    }

    if (m.object == wire::kPrimordial) {
        if (op == 1 && counts == 0) return 0;
        if (op == 2 && counts == 1 && m.size(0) >= 4) {
            const uint32_t ms = wire::get32(m.buffer(0));
            if (ms) IOSleep(ms > 1000 ? 1000 : ms);
            return 0;
        }
        if (op != 0 || counts != 0x1110 || m.size(0) < 20) return wire::kInvalid;
        auto *r = findObject(m.inObject(0), false);
        if (!r || r->pinned || (r->retired && !r->objectRefs && !r->mapRefs) || r->mapRefs == UINT32_MAX)
            return wire::kInvalid;
        if (!r->mapping) {
            uint32_t id;
            do { id = 0x80000000u | (0x1000u + (++mapSerial_ & 0xfffffu)); } while (findObject(id, true));
            r->mapping = id;
        }
        ++r->mapRefs;
        wire::mappingInfo(m.buffer(0), r->pa, r->size);
        m.setSize(0, 20);
        m.setOutObject(0, r->mapping);
        return 0;
    }

    for (auto &listener : listeners_) {
        if (listener.callback != m.object || !listener.region) continue;
        if (op == 1) return 0;
        if (op == 0 && wire::listenerReply(m) && handleListener(listener)) return 0;
        return wire::kInvalid;
    }
    return wire::kUnavailable;
}

bool Qtee::run(const wire::Call &call) {
    lastScm_ = lastResult_ = 0;
    if (!in_.bridged || !out_.bridged || faulted_) {
        lastResult_ = -EIO;
        return false;
    }
    const uint32_t used = wire::pack(in_.va, in_.size, call);
    if (!used) {
        lastResult_ = -EINVAL;
        return false;
    }

    bool malformed = false, finished = false, pending = false;
    {
        ScmLock lock;
        memset(out_.va, 0, out_.size);
        sync(in_.va, used);
        sync(out_.va, out_.size);
        auto result = smc(wire::invoke(in_.pa, out_.pa));
        const uint64_t start = nowMs();
        uint8_t lastCallbackHeader[16] = {};
        for (unsigned n = 0;; ++n) {
            sync(out_.va, out_.size);
            lastScm_ = int32_t(result.status);
            if (result.status) break;
            if (result.type != wire::kCallbackPending) {
                lastResult_ = int32_t(result.result);
                // Secure world may leave the callback response in place on
                // return. Consume new release records even on a TA error.
                if (!pending || memcmp(out_.va, lastCallbackHeader, sizeof(lastCallbackHeader)))
                    malformed |= !wire::asyncReleases(out_.va, out_.size, 0, [&](uint32_t id) { releaseLocal(id); });
                pending = false;
                finished = true;
                break;
            }
            pending = true;
            if (n >= 512 || nowMs() - start > 15000) break;
            ++callbacks_;
            wire::Message message;
            const bool parsed = wire::parse(out_.va, out_.size, true, message);
            malformed |= !parsed;
            int32_t answer = wire::kInvalid;
            if (parsed) {
                malformed |= !wire::asyncReleases(out_.va, out_.size, message.end, [&](uint32_t id) { releaseLocal(id); });
                if (!malformed) answer = dispatch(message);
                memset(out_.va + message.end, 0, out_.size - message.end);
            }
            wire::put32(out_.va, uint32_t(answer));
            memcpy(lastCallbackHeader, out_.va, sizeof(lastCallbackHeader));
            sync(out_.va, out_.size);
            result = smc(wire::response(out_.pa));
        }
        if (finished && !lastResult_ && !malformed) {
            sync(in_.va, used);
            malformed = !wire::unpack(in_.va, used, call);
        }
    }
    available_ |= finished;
    // A pending or malformed transaction leaves secure references uncertain;
    // stop using the session and retain its wired pages.
    if (pending || malformed || (!finished && lastScm_ != -12 && lastScm_ != -1)) {
        faulted_ = true;
        if (!lastScm_) lastResult_ = malformed ? -EPROTO : -ETIMEDOUT;
    }
    reap();
    if (verbose_)
        IOLog("PianoFingerprint: QTEE op=%#x counts=%#x scm=%d result=%d callbacks=%u\n",
              call.op, call.counts.word(), lastScm_, lastResult_, callbacks_);
    return finished && !lastScm_ && !lastResult_ && !faulted_;
}

bool Qtee::registerListener(Listener &listener) {
    if (listener.registered) return true;
    if (!listener.region) listener.region = makeObject(listener.size);
    if (!listener.region) return false;
    const uint32_t objects[] = {listener.callback, listener.region->object};
    wire::Buffer buf;
    listener.registered = run(wire::registerListener(registration_, listener.id, buf, objects));
    if (listener.registered) registeredListeners_ |= listener.flag;
    return listener.registered;
}

void Qtee::init() {
    lastScm_ = lastResult_ = 0;
    if (ready()) return;
    if (faulted_) {
        lastResult_ = -EIO;
        return;
    }
    storageError_ = uint32_t(storage_.bind(storageRoot_));
    if (storageError_) {
        lastResult_ = -int32_t(storageError_);
        return;
    }
    if (!allocate(in_, wire::kInvokeBytes) || !allocate(out_, wire::kCallbackBytes)) return;

    wire::Buffer buf;
    uint32_t object = 0;
    if (!env_) {
        if (!run(wire::registerLegacy(buf, object))) return;
        if (!secureObject(object)) { lastResult_ = -EPROTO; return; }
        env_ = object;
    }
    if (!loader_) {
        if (!run(wire::open(env_, wire::kLoaderUid, buf, object))) return;
        if (!secureObject(object)) { lastResult_ = -EPROTO; return; }
        loader_ = object;
    }
    if (!registration_) {
        if (!run(wire::open(env_, wire::kListenerUid, buf, object))) return;
        if (!secureObject(object)) { lastResult_ = -EPROTO; return; }
        registration_ = object;
    }
    for (auto &listener : listeners_) {
        if ((requestedListeners_ & listener.flag) && !registerListener(listener)) return;
    }
}

IOReturn Qtee::load(const PianoFpLoadRequest &req, PianoFpLoadResponse &out) {
    if (!ready()) return kIOReturnNotReady;
    if (req.reserved || req.imageBytes > PIANO_FP_IMAGE_MAX ||
        (req.imageBytes && (req.imageBytes < 64 || !req.imageAddress)) ||
        (!req.imageBytes && req.imageAddress)) return kIOReturnBadArgument;

    wire::Buffer buf;
    uint32_t object = 0;
    IOReturn ret = kIOReturnSuccess;
    if (!controller()) {
        if (controller_) {
            const uint32_t stale = controller_;
            controller_ = 0;
            releaseRemote(stale);
            if (!faulted_) lastScm_ = lastResult_ = 0;
        }
        bool ok = !faulted_ && run(wire::ta(loader_, buf, nullptr, object));
        if (!ok && !lastScm_ && !faulted_ && (lastResult_ == 0x17 || lastResult_ == 2) && req.imageBytes) {
            auto *region = makeObject(req.imageBytes);
            if (region) {
                if (region->lowMap) {
                    constexpr uint32_t kCopyChunk = 65536u;
                    auto *bounce = static_cast<uint8_t *>(IOMallocData(kCopyChunk));
                    if (!bounce) {
                        ret = kIOReturnNoMemory;
                    } else {
                        for (uint32_t off = 0; off < req.imageBytes; off += kCopyChunk) {
                            const uint32_t n = (req.imageBytes - off < kCopyChunk) ? (req.imageBytes - off) : kCopyChunk;
                            if (copyin(req.imageAddress + off, bounce, n)) { ret = kIOReturnVMError; break; }
                            copyToIo(region->va + off, bounce, n);
                        }
                        if (ret == kIOReturnSuccess) {
                            uint8_t hdr[64] = {};
                            copyFromIo(hdr, region->va, sizeof(hdr));
                            if (!wire::validTaImage(hdr, req.imageBytes)) {
                                ret = kIOReturnBadArgument;
                            } else {
                                sync(region->va, region->size);
                                ok = run(wire::ta(loader_, buf, &region->object, object));
                                out.newlyLoaded = ok && secureObject(object);
                            }
                        }
                        IOFreeData(bounce, kCopyChunk);
                    }
                } else if (copyin(req.imageAddress, region->va, req.imageBytes)) {
                    ret = kIOReturnVMError;
                } else if (!wire::validTaImage(region->va, req.imageBytes)) {
                    ret = kIOReturnBadArgument;
                } else {
                    sync(region->va, region->size);
                    ok = run(wire::ta(loader_, buf, &region->object, object));
                    out.newlyLoaded = ok && secureObject(object);
                }
                region->retired = true;
                reap();
            }
        }
        if (ok && secureObject(object)) {
            if (!faulted_) lastScm_ = lastResult_ = 0;
            controller_ = object;
            controllerReady_ = true;
        } else if (ok) {
            lastResult_ = -EPROTO;
        }
    } else {
        lastScm_ = lastResult_ = 0;
    }
    out.controller = controller();
    out.qtee = status();
    return ret;
}

IOReturn Qtee::send(const PianoFpSendRequestData &req, PianoFpSendResponse &out) {
    if (!controller()) return kIOReturnNotReady;
    if (!req.payloadInAddress || !req.payloadOutAddress || req.localTimeMs >= 86400000 ||
        !req.payloadBytes || req.payloadBytes != wire::goodixPayloadSize(req.command)) return kIOReturnBadArgument;

    lastScm_ = lastResult_ = 0;
    auto *bounce = static_cast<uint8_t *>(IOMallocData(req.payloadBytes));
    if (!bounce) {
        lastResult_ = -ENOMEM;
        out.qtee = status();
        return kIOReturnNoMemory;
    }
    IOReturn ret = kIOReturnSuccess;
    if (copyin(req.payloadInAddress, bounce, req.payloadBytes)) {
        ret = kIOReturnVMError;
    } else if (!wire::validGoodixPayload(req.command, bounce, req.payloadBytes)) {
        ret = kIOReturnBadArgument;
    } else if (auto *region = makeObject(wire::goodixSpan(req.payloadBytes), true)) {
        copyToIo(region->va, bounce, req.payloadBytes);
        wire::GoodixCall call(sequence_++, req.localTimeMs, req.command, req.payloadBytes, region->object);
        sync(region->va, region->size);
        if (run(call.send(controller_))) {
            if (call.lengths[1] != wire::kGoodixResponseBytes) {
                lastResult_ = -EPROTO;
            } else {
                out.responseBytes = call.lengths[1];
                out.commandStatus = wire::get32(call.response);
                out.refusalStatus = int32_t(wire::get32(call.response + 4));
                memcpy(out.remaining, call.response + 8, sizeof(out.remaining));
                if (verbose_)
                    IOLog("PianoFingerprint: send cmd=%u bytes=%#x pa=%#llx goodix=%u refusal=%d\n",
                          req.command, req.payloadBytes, static_cast<unsigned long long>(region->pa),
                          out.commandStatus, out.refusalStatus);
                if (!out.refusalStatus) {
                    sync(region->va, region->size);
                    copyFromIo(bounce, region->va, req.payloadBytes);
                    if (copyout(bounce, req.payloadOutAddress, req.payloadBytes)) ret = kIOReturnVMError;
                    else out.payloadBytes = req.payloadBytes;
                }
            }
        }
        region->retired = true;
        reap();
    }
    wire::wipe(bounce, req.payloadBytes);
    IOFreeData(bounce, req.payloadBytes);
    out.qtee = status();
    return ret;
}

void Qtee::shutdown() {
    releaseRemote(controller_);
    // Only withdraw services this instance successfully registered. Keep
    // allocations pinned if withdrawal or mapping release cannot be confirmed.
    for (auto &listener : listeners_) {
        if (!listener.region || !listener.registered || faulted_) continue;
        SmcResult result;
        {
            ScmLock lock;
            result = smc({0x72000202, 1, listener.id, 0, 0, 0});
        }
        if (!result.status && !result.type) listener.registered = false;
        else listener.region->pinned = true;
    }
    releaseRemote(registration_);
    releaseRemote(loader_);
    releaseRemote(env_);
    storage_.clear();
    if (!faulted_) {
        for (auto &r : regions_) destroy(r);
        destroy(out_);
        destroy(in_);
    }
}

void Qtee::releasePreallocatedTaBuffer() {
    if (!faulted_ && taImageMem_ && !taImageBusy_) {
        taImageMem_->complete();
        taImageMem_->release();
        taImageMem_ = nullptr;
        taImageVa_ = nullptr;
        taImagePa_ = 0;
        taImageSize_ = 0;
    }
    if (!faulted_ && invokeMem_ && !invokeBusy_) {
        invokeMem_->complete();
        invokeMem_->release();
        invokeMem_ = nullptr;
        invokeVa_ = nullptr;
        invokePa_ = 0;
        invokeSize_ = 0;
    }
    if (!faulted_ && gpfsMem_ && !gpfsBusy_) {
        gpfsMem_->complete();
        gpfsMem_->release();
        gpfsMem_ = nullptr;
        gpfsVa_ = nullptr;
        gpfsPa_ = 0;
        gpfsSize_ = 0;
    }
}

} // namespace pianofp
