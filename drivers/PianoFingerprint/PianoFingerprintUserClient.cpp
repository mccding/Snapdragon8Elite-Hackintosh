// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PianoFingerprint.h"

OSDefineMetaClassAndStructors(PianoFingerprintUserClient, IOUserClient)

namespace {

struct StructureSizes { uint32_t input, output; };
constexpr StructureSizes kMethods[] = {
    {0, sizeof(PianoFpInfo)},
    {sizeof(PianoFpResetRequest), sizeof(PianoFpIrqStatus)},
    {0, sizeof(PianoFpIrqStatus)},
    {sizeof(PianoFpIrqWaitRequest), sizeof(PianoFpIrqStatus)},
    {0, sizeof(PianoFpQteeStatus)},
    {0, sizeof(PianoFpQteeStatus)},
    {sizeof(PianoFpLoadRequest), sizeof(PianoFpLoadResponse)},
    {sizeof(PianoFpSendRequestData), sizeof(PianoFpSendResponse)},
    {sizeof(PianoFpStorageConfig), sizeof(PianoFpQteeStatus)}
};
static_assert(sizeof(kMethods) / sizeof(*kMethods) == PianoFpSelectorCount);

} // namespace

bool PianoFingerprintUserClient::initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) {
    if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
    task_ = task;
    // The service serializes operations. IRQ waits release their own lock.
    setProperty("IOUserClientDefaultLocking", false);
    setProperty("IOUserClientDefaultLockingSetProperties", false);
    setProperty("IOUserClientDefaultLockingSingleThreadExternalMethod", false);
    return true;
}

bool PianoFingerprintUserClient::start(IOService *provider) {
    auto *service = OSDynamicCast(PianoFingerprint, provider);
    if (!service || !IOUserClient::start(provider)) return false;
    service->retain();
    service_ = service;
    return true;
}

void PianoFingerprintUserClient::free() {
    if (service_) service_->release();
    IOUserClient::free();
}

IOReturn PianoFingerprintUserClient::clientClose() {
    if (service_) service_->releaseClient(this);
    terminate();
    return kIOReturnSuccess;
}

IOReturn PianoFingerprintUserClient::clientDied() { return clientClose(); }

IOReturn PianoFingerprintUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                    IOExternalMethodDispatch *, OSObject *, void *) {
    if (!service_ || isInactive()) return kIOReturnOffline;
    if (current_task() != task_ || clientHasPrivilege(task_, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (selector >= PianoFpSelectorCount) return kIOReturnUnsupported;
    const auto size = kMethods[selector];
    if (!args || args->scalarInputCount || args->scalarOutputCount || args->asyncWakePort ||
        args->structureInputDescriptor || args->structureOutputDescriptor ||
        args->structureInputSize != size.input || args->structureOutputSize < size.output ||
        (size.input && !args->structureInput) || !args->structureOutput)
        return kIOReturnBadArgument;

    // IOKit owns and sizes these inline kernel buffers. Use a naturally
    // aligned local copy of the fixed ABI structs before passing them on.
    alignas(8) uint8_t input[sizeof(PianoFpStorageConfig)] = {};
    alignas(8) uint8_t output[sizeof(PianoFpSendResponse)] = {};
    static_assert(sizeof(output) >= sizeof(PianoFpInfo));
    if (size.input) memcpy(input, args->structureInput, size.input);
    const IOReturn result = service_->method(this, selector, input, output);
    if (result != kIOReturnSuccess) {
        args->structureOutputSize = 0;
        return result;
    }
    memcpy(args->structureOutput, output, size.output);
    args->structureOutputSize = size.output;
    return kIOReturnSuccess;
}
