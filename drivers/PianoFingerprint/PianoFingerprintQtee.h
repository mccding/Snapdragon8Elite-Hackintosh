// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include "PianoFingerprintStorage.h"

namespace pianofp {

class Qtee {
public:
    void setVerbose(bool enabled) { verbose_ = enabled; }
    bool preallocateTaBuffer(uint32_t bytes = 12u * 1024u * 1024u);
    void releasePreallocatedTaBuffer();
    IOReturn configure(const PianoFpStorageConfig &);
    void probe();
    void init();
    IOReturn load(const PianoFpLoadRequest &, PianoFpLoadResponse &);
    IOReturn send(const PianoFpSendRequestData &, PianoFpSendResponse &);
    void invalidateController() { controllerReady_ = false; }
    void shutdown();
    PianoFpQteeStatus status() const;
    uint32_t controller() const { return controllerReady_ && !faulted_ ? controller_ : 0; }
    bool faulted() const { return faulted_; }
    uint32_t storageError() const { return storageError_; }

private:
    struct Region {
        IOBufferMemoryDescriptor *memory;
        IOMemoryMap *lowMap;
        uint8_t *va;
        uint64_t pa, bridge;
        uint32_t size, object, mapping, mapRefs, objectRefs;
        int8_t lowSlot;
        bool bridged, retired, pinned, cachedTa, cachedInvoke, cachedGpfs, borrowedCdsp;
        bool inUse() const { return memory != nullptr || lowMap != nullptr; }
    };
    struct Listener {
        uint32_t flag, id, callback, size;
        Region *region;
        bool registered;
    };

    Region in_ = {}, out_ = {}, regions_[16] = {};
    IOBufferMemoryDescriptor *taImageMem_ = nullptr;
    uint8_t *taImageVa_ = nullptr;
    uint64_t taImagePa_ = 0;
    uint32_t taImageSize_ = 0;
    bool taImageBusy_ = false;
    IOBufferMemoryDescriptor *invokeMem_ = nullptr;
    uint8_t *invokeVa_ = nullptr;
    uint64_t invokePa_ = 0;
    uint32_t invokeSize_ = 0;
    bool invokeBusy_ = false;
    IOBufferMemoryDescriptor *gpfsMem_ = nullptr;
    uint8_t *gpfsVa_ = nullptr;
    uint64_t gpfsPa_ = 0;
    uint32_t gpfsSize_ = 0;
    bool gpfsBusy_ = false;
    bool cdspBusy_ = false;
    bool lowSlotUsed_[2] = {};
    Listener listeners_[3] = {
        {PianoFpListenerFs, wire::kFsId, wire::kFsCbo, wire::kFsBytes, nullptr, false},
        {PianoFpListenerGpfs, wire::kGpfsId, wire::kGpfsCbo, wire::kGpfsBytes, nullptr, false},
        {PianoFpListenerTime, wire::kTimeId, wire::kTimeCbo, wire::kTimeBytes, nullptr, false}
    };
    Storage storage_;
    char storageRoot_[PIANO_FP_PATH_BYTES] = PIANO_FP_STORAGE_DEFAULT;
    uint32_t requestedListeners_ = PianoFpListenerFs | PianoFpListenerGpfs;
    uint32_t registeredListeners_ = 0, storageError_ = 0, fsError_ = 0;
    uint32_t env_ = 0, loader_ = 0, registration_ = 0, controller_ = 0;
    uint32_t objectSerial_ = 0, mapSerial_ = 0, sequence_ = 1, callbacks_ = 0;
    int32_t lastScm_ = 0, lastResult_ = 0;
    bool available_ = false, faulted_ = false, controllerReady_ = false, verbose_ = false;

    bool allocate(Region &, uint32_t size);
    bool allocateLow32(Region &, uint32_t size);
    Region *makeObject(uint32_t size, bool requireLow32 = false);
    Region *findObject(uint32_t object, bool mapping);
    void releaseLocal(uint32_t object);
    void releaseRemote(uint32_t object);
    void reap();
    void destroy(Region &);
    bool run(const wire::Call &);
    int32_t dispatch(const wire::Message &);
    bool handleListener(Listener &);
    bool registerListener(Listener &);
    bool ready() const;
};

} // namespace pianofp
