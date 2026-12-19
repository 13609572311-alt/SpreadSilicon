// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/ipc_mig.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSNumber.h>
#include <sys/proc.h>

namespace {
constexpr UInt32 kLockAssertionTypeCount = 4;
constexpr UInt8 kDeviceLockStateDisabled = 3;
}

class AppleKeyStoreUserClient;

class AppleKeyStore : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore)
    friend class AppleKeyStoreUserClient;
    IOLock *stateLock = nullptr;
    AppleKeyStoreUserClient *clients = nullptr;
    bool locked = false;
    void setLocked(bool value);
    bool hasLockAssertions();
public:
    bool start(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
};

class AppleKeyStoreUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient)
    friend class AppleKeyStore;
    struct Notification {
        mach_port_t port = MACH_PORT_NULL;
        io_user_reference_t reference = 0;
    } notifications[2];
    AppleKeyStore *store = nullptr;
    bool connected = false;
    AppleKeyStoreUserClient *next = nullptr;
    UInt64 reportedSelectors[2] = {};
    OSArray *lockAssertions[kLockAssertionTypeCount] = {};
    void disconnect();
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOService *getService() override { return store; }
    IOReturn clientClose() override;
    IOReturn registerNotificationPort(mach_port_t, UInt32, io_user_reference_t) override;
    IOReturn externalMethod(UInt32, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService)
OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient)

bool AppleKeyStore::start(IOService *provider)
{
    if (!IOService::start(provider)) { return false; }
    stateLock = IOLockAlloc();
    if (!stateLock) { return false; }
    setName("AppleKeyStore");
    setProperty("DataProtectionSupported", false);
    registerService();
    IOLog("AppleKeyStoreState: unprotected system bag available\n");
    return true;
}

void AppleKeyStore::free()
{
    if (stateLock) { IOLockFree(stateLock); }
    IOService::free();
}

IOReturn AppleKeyStore::newUserClient(task_t task, void *security, UInt32 type,
                                    OSDictionary *properties, IOUserClient **result)
{
    *result = nullptr;
    if (type != 0) { return kIOReturnUnsupported; }
    auto *client = new AppleKeyStoreUserClient;
    if (!client) { return kIOReturnNoMemory; }
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *result = client;
    return kIOReturnSuccess;
}

bool AppleKeyStoreUserClient::start(IOService *provider)
{
    store = OSDynamicCast(AppleKeyStore, provider);
    if (!store || !IOUserClient::start(provider)) { store = nullptr; return false; }
    store->retain();
    for (auto &assertions : lockAssertions) {
        assertions = OSArray::withCapacity(1);
        if (!assertions) { return false; }
    }
    IOLockLock(store->stateLock);
    connected = true;
    next = store->clients;
    store->clients = this;
    IOLockUnlock(store->stateLock);
    return true;
}

void AppleKeyStoreUserClient::disconnect()
{
    if (!store) { return; }
    IOLockLock(store->stateLock);
    if (!connected) { IOLockUnlock(store->stateLock); return; }
    connected = false;
    for (auto *assertions : lockAssertions) { assertions->flushCollection(); }
    for (auto **entry = &store->clients; *entry; entry = &(*entry)->next) {
        if (*entry == this) { *entry = next; break; }
    }
    for (auto &notification : notifications) {
        if (notification.port != MACH_PORT_NULL) {
            releaseNotificationPort(notification.port);
            notification.port = MACH_PORT_NULL;
        }
    }
    IOLockUnlock(store->stateLock);
}

void AppleKeyStoreUserClient::stop(IOService *provider)
{
    disconnect();
    IOUserClient::stop(provider);
}

void AppleKeyStoreUserClient::free()
{
    disconnect();
    for (auto *assertions : lockAssertions) {
        if (assertions) { assertions->release(); }
    }
    if (store) { store->release(); }
    IOUserClient::free();
}

IOReturn AppleKeyStoreUserClient::clientClose()
{
    disconnect();
    terminate();
    return kIOReturnSuccess;
}

IOReturn AppleKeyStoreUserClient::registerNotificationPort(mach_port_t port, UInt32 type,
                                                         io_user_reference_t reference)
{
    if (!store || type != 0 || (reference != 42 && reference != 43)) {
        if (port != MACH_PORT_NULL) { releaseNotificationPort(port); }
        return store ? kIOReturnUnsupported : kIOReturnNotOpen;
    }
    IOLockLock(store->stateLock);
    if (!connected) {
        if (port != MACH_PORT_NULL) { releaseNotificationPort(port); }
        IOLockUnlock(store->stateLock);
        return kIOReturnNotOpen;
    }
    Notification *slot = nullptr;
    for (auto &notification : notifications) {
        if (notification.port != MACH_PORT_NULL && notification.reference == reference) {
            slot = &notification;
            break;
        }
        if (!slot && notification.port == MACH_PORT_NULL) { slot = &notification; }
    }
    if (slot) {
        if (slot->port != MACH_PORT_NULL) { releaseNotificationPort(slot->port); }
        slot->port = port;
        slot->reference = reference;
    } else if (port != MACH_PORT_NULL) {
        releaseNotificationPort(port);
    }
    IOLockUnlock(store->stateLock);
    return slot ? kIOReturnSuccess : kIOReturnNoResources;
}

bool AppleKeyStore::hasLockAssertions()
{
    UInt64 now;
    clock_get_uptime(&now);
    for (auto *client = clients; client; client = client->next) {
        for (auto *assertions : client->lockAssertions) {
            for (unsigned index = 0; index < assertions->getCount(); index++) {
                auto *entry = static_cast<OSNumber *>(assertions->getObject(index));
                UInt64 deadline = entry->unsigned64BitValue();
                if (!deadline || deadline > now) { return true; }
            }
        }
    }
    return false;
}

void AppleKeyStore::setLocked(bool value)
{
    if (locked == value) { return; }
    locked = value;
    struct Message {
        mach_msg_header_t header;
        UInt32 handle;
        UInt32 lockState;
    } message = {};
    message.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    message.header.msgh_size = sizeof(message);
    message.handle = 0;
    message.lockState = locked;
    for (auto *client = clients; client; client = client->next) {
        for (const auto &notification : client->notifications) {
            if (notification.port == MACH_PORT_NULL ||
                (notification.reference != 42 && notification.reference != 43)) { continue; }
            message.header.msgh_remote_port = notification.port;
            message.header.msgh_id = static_cast<mach_msg_id_t>(notification.reference);
            mach_msg_return_t result = mach_msg_send_from_kernel_with_options(
                &message.header, sizeof(message), MACH_SEND_TIMEOUT, 0);
            if (result != MACH_MSG_SUCCESS) {
                IOLog("AppleKeyStoreState: notification %u failed: 0x%x\n",
                      message.header.msgh_id, result);
            }
        }
    }
}

IOReturn AppleKeyStoreUserClient::externalMethod(UInt32 selector, IOExternalMethodArguments *args,
                                                IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!store) { return kIOReturnNotOpen; }
    if (!args || args->structureInputSize || args->structureInputDescriptor || args->asyncWakePort) {
        return kIOReturnBadArgument;
    }
    IOReturn result = kIOReturnUnsupported;
    IOLockLock(store->stateLock);
    if (!connected) { IOLockUnlock(store->stateLock); return kIOReturnNotOpen; }
    switch (selector) {
    case 0:
        if (args->scalarInputCount || args->scalarOutputCount || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        result = kIOReturnSuccess;
        break;
    case 7:
    case 14:
        if (args->scalarInputCount > 1 || (selector == 7 && args->scalarInputCount != 1) ||
            args->scalarOutputCount != 1 || !args->scalarOutput || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        if (args->scalarInputCount && args->scalarInput[0] != 0) { result = kIOReturnNotFound; break; }
        args->scalarOutput[0] = selector == 14 ? 0 : (6U | static_cast<UInt32>(store->locked));
        result = kIOReturnSuccess;
        break;
    case 17:
    case 31:
    case 35: {
        if (args->scalarInputCount != 1 || args->scalarOutputCount) { result = kIOReturnBadArgument; break; }
        if (args->scalarInput[0] != 0) { result = kIOReturnNotFound; break; }
        UInt8 der[128] = {0x31, 0};
        size_t length = 2;
        // An empty configuration set leaves policy overrides unspecified.
        if (selector != 31) {
            const struct { const char *key; UInt8 value; } entries[] = {
                {"sb", 0}, {"sr", 0}, {"ss", 4}, {"sas", 0}, {"sfa", 0},
                {"sgs", 0}, {"sls", kDeviceLockStateDisabled}, {"sgpe", 0}, {"srcd", 0},
            };
            for (const auto &entry : entries) {
                size_t keyLength = strlen(entry.key);
                der[length++] = 0x30;
                der[length++] = static_cast<UInt8>(keyLength + 5);
                der[length++] = 0x0c;
                der[length++] = static_cast<UInt8>(keyLength);
                memcpy(der + length, entry.key, keyLength);
                length += keyLength;
                der[length++] = 0x02;
                der[length++] = 1;
                der[length++] = entry.value;
            }
        }
        der[1] = static_cast<UInt8>(length - 2);
        IOLockUnlock(store->stateLock);
        if (args->structureOutputDescriptor) {
            if (args->structureOutputDescriptorSize < length) { return kIOReturnNoSpace; }
            IOMemoryDescriptor *output = args->structureOutputDescriptor;
            result = output->prepare(kIODirectionIn);
            if (result != kIOReturnSuccess) { return result; }
            IOByteCount written = output->writeBytes(0, der, length);
            result = output->complete(kIODirectionIn);
            if (result != kIOReturnSuccess) { return result; }
            if (written != length) { return kIOReturnVMError; }
            args->structureOutputDescriptorSize = static_cast<UInt32>(length);
        } else {
            if (!args->structureOutput || args->structureOutputSize < length) { return kIOReturnNoSpace; }
            memcpy(args->structureOutput, der, length);
            args->structureOutputSize = static_cast<UInt32>(length);
        }
        return kIOReturnSuccess;
    }
    case 9:
    case 12:
        if (args->scalarInputCount != 3 || args->scalarOutputCount || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        if (args->scalarInput[0] != 0) { result = kIOReturnNotFound; break; }
        if (args->scalarInput[2] != 0) { break; }
        store->setLocked(false);
        result = kIOReturnSuccess;
        break;
    case 8:
    case 13:
    case 32:
        if (args->scalarInputCount != 1 || args->scalarOutputCount || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        if (args->scalarInput[0] != 0) { result = kIOReturnNotFound; break; }
        if (store->hasLockAssertions()) { result = kIOReturnBusy; break; }
        store->setLocked(true);
        result = kIOReturnSuccess;
        break;
    case 26:
    case 27: {
        if (args->scalarInputCount != (selector == 26 ? 3U : 2U) || args->scalarOutputCount ||
            args->structureOutputSize || args->structureOutputDescriptor ||
            args->scalarInput[0] >= kLockAssertionTypeCount) { result = kIOReturnBadArgument; break; }
        if (args->scalarInput[selector == 26 ? 2 : 1] != 0) { result = kIOReturnNotFound; break; }
        OSArray *assertions = lockAssertions[args->scalarInput[0]];
        if (selector == 27) {
            if (!assertions->getCount()) { result = kIOReturnNotFound; break; }
            assertions->removeObject(assertions->getCount() - 1);
            result = kIOReturnSuccess;
            break;
        }
        if (store->locked) { result = kIOReturnNotPermitted; break; }
        UInt64 seconds = args->scalarInput[1];
        UInt64 deadline = 0;
        if (seconds) {
            if (seconds > UINT64_MAX / NSEC_PER_SEC) { result = kIOReturnBadArgument; break; }
            UInt64 now;
            clock_get_uptime(&now);
            UInt64 duration;
            nanoseconds_to_absolutetime(seconds * NSEC_PER_SEC, &duration);
            if (duration > UINT64_MAX - now) { result = kIOReturnBadArgument; break; }
            deadline = now + duration;
        }
        auto *entry = OSNumber::withNumber(deadline, 64);
        if (!entry) { result = kIOReturnNoMemory; break; }
        bool added = assertions->setObject(entry);
        entry->release();
        result = added ? kIOReturnSuccess : kIOReturnNoMemory;
        break;
    }
    case 34:
        if (args->scalarInputCount != 2 || args->scalarOutputCount != 1 || !args->scalarOutput ||
            args->structureOutputSize || args->structureOutputDescriptor || args->scalarInput[1] > 1) {
            result = kIOReturnBadArgument; break;
        }
        if (args->scalarInput[0] != 0) { result = kIOReturnNotFound; break; }
        args->scalarOutput[0] = 0;
        result = args->scalarInput[1] == 1 ? kIOReturnSuccess : kIOReturnNotFound;
        break;
    case 37:
        if (args->scalarInputCount || args->scalarOutputCount || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        result = kIOReturnSuccess;
        break;
    default:
        break;
    }
    if (result == kIOReturnUnsupported && selector < 128 &&
        !(reportedSelectors[selector / 64] & (1ULL << (selector % 64)))) {
        reportedSelectors[selector / 64] |= 1ULL << (selector % 64);
        char process[MAXCOMLEN + 1];
        proc_selfname(process, sizeof(process));
        IOLog("AppleKeyStoreState: pid=%d process=%s unsupported selector=%u scalar=%u/%u structure=%u/%u\n",
              proc_selfpid(), process, selector, args->scalarInputCount, args->scalarOutputCount,
              args->structureInputDescriptor ? static_cast<UInt32>(args->structureInputDescriptor->getLength()) : args->structureInputSize,
              args->structureOutputDescriptor ? args->structureOutputDescriptorSize : args->structureOutputSize);
    }
    IOLockUnlock(store->stateLock);
    return result;
}
