// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLib.h>

namespace {
constexpr UInt32 kTransferBytes = 4096;
constexpr UInt32 kReceiveBytes = 4 * kTransferBytes;
constexpr UInt32 kActivated = 0xe3ff8110;
constexpr UInt32 kDeactivated = 0xe3ff8111;
struct Completion {
    OSObject *target;
    void (*action)(OSObject *, void *, IOReturn, UInt32);
    void *parameter;
};
struct Setup {
    UInt8 type, request;
    UInt16 value, index, length;
};
extern "C" {
UInt32 UsbSerialSetClass(IOService *, UInt32, UInt32, UInt32);
IOReturn UsbSerialPublish(IOService *);
OSObject *UsbSerialCreatePipe(IOService *, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32);
IOBufferMemoryDescriptor *UsbSerialAllocate(IOService *, IOOptionBits, UInt64);
IOReturn UsbSerialPipeIO(OSObject *, IOMemoryDescriptor *, IOByteCount, Completion *, UInt32 *, UInt32);
IOReturn UsbSerialPipeAbort(OSObject *);
IOReturn UsbSerialSetRequestHandler(IOService *, OSObject *,
    bool (*)(OSObject *, const Setup *, IOReturn *, IOMemoryDescriptor **, IOByteCount *, void *));
IOReturn UsbSerialClearRequestHandler(IOService *);
IOReturn UsbSerialSetDescriptors(IOService *,
    UInt32 (*)(IOService *, UInt8 *, UInt32, UInt32, UInt32, UInt32, UInt32, void *), void *);
}
}

class UsbSerialControl : public IOService {
    OSDeclareDefaultStructors(UsbSerialControl)
    IOBufferMemoryDescriptor *lineCoding = nullptr;
    static UInt32 descriptors(IOService *, UInt8 *, UInt32, UInt32, UInt32, UInt32, UInt32, void *);
    static bool request(OSObject *, const Setup *, IOReturn *, IOMemoryDescriptor **, IOByteCount *, void *);
public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
};

class UsbSerialClient;
class UsbSerialData : public IOService {
    OSDeclareDefaultStructors(UsbSerialData)
    friend class UsbSerialClient;
    IOCommandGate *gate = nullptr;
    OSObject *receivePipe = nullptr, *transmitPipe = nullptr;
    IOBufferMemoryDescriptor *receiveBuffer = nullptr, *transmitBuffer = nullptr;
    IOLock *lock = nullptr;
    UInt8 *receiveQueue = nullptr;
    UInt32 head = 0, count = 0;
    bool active = false, stopped = false, receivePending = false, transmitBusy = false, transmitPending = false;
    bool opened = false;
    uintptr_t generation = 0;
    IOReturn receiveStatus = kIOReturnSuccess, transmitStatus = kIOReturnSuccess;
    UInt32 transmitActual = 0;
    UInt32 transmitLength = 0, transmitPart = 0;
    static IOReturn submitRead(OSObject *, void *, void *, void *, void *);
    static IOReturn submitWrite(OSObject *, void *, void *, void *, void *);
    static IOReturn disconnect(OSObject *, void *, void *, void *, void *);
    static IOReturn cancelSession(OSObject *, void *, void *, void *, void *);
    static void readComplete(OSObject *, void *, IOReturn, UInt32);
    static void writeComplete(OSObject *, void *, IOReturn, UInt32);
public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn message(UInt32, IOService *, void *) override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
};

class UsbSerialClient : public IOUserClient {
    OSDeclareDefaultStructors(UsbSerialClient)
    UsbSerialData *serial = nullptr;
    bool closing = false;
public:
    bool start(IOService *) override;
    void free() override;
    IOReturn clientClose() override;
    IOService *getService() override { return serial; }
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override;
};

OSDefineMetaClassAndStructors(UsbSerialControl, IOService)
OSDefineMetaClassAndStructors(UsbSerialData, IOService)
OSDefineMetaClassAndStructors(UsbSerialClient, IOUserClient)

UInt32 UsbSerialControl::descriptors(IOService *, UInt8 *output, UInt32 capacity,
    UInt32 interface, UInt32 alternate, UInt32, UInt32, void *)
{
    if (alternate) { return 0; }
    const UInt8 descriptors[] = {
        5, 0x24, 0, 0x10, 1,
        5, 0x24, 1, 0, static_cast<UInt8>(interface + 1),
        4, 0x24, 2, 2,
        5, 0x24, 6, static_cast<UInt8>(interface), static_cast<UInt8>(interface + 1),
    };
    if (capacity < sizeof(descriptors)) { return 0; }
    memcpy(output, descriptors, sizeof(descriptors));
    return sizeof(descriptors);
}

bool UsbSerialControl::request(OSObject *target, const Setup *setup, IOReturn *status,
    IOMemoryDescriptor **buffer, IOByteCount *length, void *)
{
    auto *self = static_cast<UsbSerialControl *>(target);
    if ((setup->type & 0x7f) != 0x21) { return false; }
    *status = kIOReturnUnsupported;
    if ((setup->request == 0x20 && setup->type == 0x21 && setup->length == 7) ||
        (setup->request == 0x21 && setup->type == 0xa1 && setup->length == 7)) {
        self->lineCoding->retain();
        *buffer = self->lineCoding;
        *length = 7;
        *status = kIOReturnSuccess;
    } else if (setup->request == 0x22 && setup->type == 0x21 && !setup->length) {
        *status = kIOReturnSuccess;
    }
    return true;
}

bool UsbSerialControl::start(IOService *provider)
{
    if (!provider->metaCast("IOUSBDeviceInterface") || !IOService::start(provider)) { return false; }
    lineCoding = UsbSerialAllocate(provider, kIODirectionInOut, 7);
    if (!lineCoding) { return false; }
    const UInt8 initial[] = {0x00, 0xc2, 0x01, 0x00, 0, 0, 8};
    memcpy(lineCoding->getBytesNoCopy(), initial, sizeof(initial));
    if (UsbSerialSetClass(provider, 2, 2, 1) != 0 ||
        UsbSerialSetDescriptors(provider, descriptors, nullptr) != kIOReturnSuccess) { return false; }
    OSObject *notification = UsbSerialCreatePipe(provider, 3, 1, 16, 16, 0, 0);
    if (!notification) { return false; }
    notification->release();
    if (UsbSerialSetRequestHandler(provider, this, request) != kIOReturnSuccess) { return false; }
    if (UsbSerialPublish(provider) != kIOReturnSuccess) {
        UsbSerialClearRequestHandler(provider);
        return false;
    }
    return true;
}

void UsbSerialControl::stop(IOService *provider)
{
    UsbSerialClearRequestHandler(provider);
    IOService::stop(provider);
}

void UsbSerialControl::free()
{
    if (lineCoding) { lineCoding->release(); }
    IOService::free();
}

bool UsbSerialData::start(IOService *provider)
{
    if (!provider->metaCast("IOUSBDeviceInterface") || !IOService::start(provider)) { return false; }
    receiveQueue = static_cast<UInt8 *>(IOMallocData(kReceiveBytes));
    lock = IOLockAlloc();
    gate = IOCommandGate::commandGate(this);
    if (!receiveQueue || !lock || !gate || !provider->getWorkLoop() ||
        provider->getWorkLoop()->addEventSource(gate) != kIOReturnSuccess) { return false; }
    receiveBuffer = UsbSerialAllocate(provider, kIODirectionIn, kTransferBytes);
    transmitBuffer = UsbSerialAllocate(provider, kIODirectionOut, kTransferBytes);
    if (!receiveBuffer || !transmitBuffer || UsbSerialSetClass(provider, 0x0a, 0, 0) != 0) {
        stop(provider); return false;
    }
    receivePipe = UsbSerialCreatePipe(provider, 2, 0, UINT32_MAX, 0, 0, 0);
    transmitPipe = UsbSerialCreatePipe(provider, 2, 1, UINT32_MAX, 0, 0, 0);
    if (!receivePipe || !transmitPipe || UsbSerialPublish(provider) != kIOReturnSuccess) {
        stop(provider); return false;
    }
    registerService();
    return true;
}

IOReturn UsbSerialData::submitRead(OSObject *target, void *, void *, void *, void *)
{
    auto *self = static_cast<UsbSerialData *>(target);
    IOLockLock(self->lock);
    bool submit = !self->stopped && self->active && !self->receivePending && self->receiveStatus == kIOReturnSuccess &&
        kReceiveBytes - self->count >= kTransferBytes;
    if (submit) { self->receivePending = true; self->retain(); }
    IOLockUnlock(self->lock);
    if (!submit) { return kIOReturnSuccess; }
    Completion completion = {self, readComplete, nullptr};
    IOReturn result = UsbSerialPipeIO(self->receivePipe, self->receiveBuffer, kTransferBytes, &completion, nullptr, 0);
    if (result != kIOReturnSuccess) { readComplete(self, nullptr, result, 0); }
    return result;
}

void UsbSerialData::readComplete(OSObject *target, void *, IOReturn status, UInt32 actual)
{
    auto *self = static_cast<UsbSerialData *>(target);
    IOLockLock(self->lock);
    self->receivePending = false;
    if (status == kIOReturnSuccess && actual <= kTransferBytes && actual <= kReceiveBytes - self->count) {
        auto *bytes = static_cast<UInt8 *>(self->receiveBuffer->getBytesNoCopy());
        UInt32 tail = (self->head + self->count) % kReceiveBytes;
        UInt32 first = min(actual, kReceiveBytes - tail);
        memcpy(self->receiveQueue + tail, bytes, first);
        memcpy(self->receiveQueue, bytes + first, actual - first);
        self->count += actual;
    } else {
        self->receiveStatus = status == kIOReturnSuccess ? kIOReturnOverrun : status;
    }
    IOLockWakeup(self->lock, &self->count, false);
    IOLockUnlock(self->lock);
    if (status == kIOReturnSuccess) { submitRead(self, nullptr, nullptr, nullptr, nullptr); }
    self->release();
}

IOReturn UsbSerialData::submitWrite(OSObject *target, void *length, void *generation, void *, void *)
{
    auto *self = static_cast<UsbSerialData *>(target);
    IOLockLock(self->lock);
    bool submit = !self->stopped && self->active && self->generation == reinterpret_cast<uintptr_t>(generation);
    if (submit) {
        self->transmitPending = true;
        self->transmitActual = 0;
        self->transmitLength = reinterpret_cast<uintptr_t>(length);
        // A short packet completes CDC host reads at both full and high speed.
        self->transmitPart = self->transmitLength % 64 ? self->transmitLength : self->transmitLength - 1;
    }
    IOLockUnlock(self->lock);
    if (!submit) { return kIOReturnNotReady; }
    Completion completion = {self, writeComplete, nullptr};
    self->retain();
    IOReturn result = UsbSerialPipeIO(self->transmitPipe, self->transmitBuffer,
        self->transmitPart, &completion, nullptr, 0);
    if (result != kIOReturnSuccess) { writeComplete(self, nullptr, result, 0); }
    return kIOReturnSuccess;
}

void UsbSerialData::writeComplete(OSObject *target, void *, IOReturn status, UInt32 actual)
{
    auto *self = static_cast<UsbSerialData *>(target);
    IOLockLock(self->lock);
    self->transmitActual += actual;
    if (status == kIOReturnSuccess && actual != self->transmitPart) { status = kIOReturnUnderrun; }
    bool tail = status == kIOReturnSuccess && self->transmitActual < self->transmitLength;
    if (tail) {
        auto *bytes = static_cast<UInt8 *>(self->transmitBuffer->getBytesNoCopy());
        bytes[0] = bytes[self->transmitLength - 1];
        self->transmitPart = 1;
        IOLockUnlock(self->lock);
        Completion completion = {self, writeComplete, nullptr};
        IOReturn result = UsbSerialPipeIO(self->transmitPipe, self->transmitBuffer, 1, &completion, nullptr, 0);
        if (result != kIOReturnSuccess) { writeComplete(self, nullptr, result, 0); }
        return;
    }
    self->transmitStatus = status;
    self->transmitPending = false;
    IOLockWakeup(self->lock, &self->transmitPending, false);
    IOLockUnlock(self->lock);
    self->release();
}

IOReturn UsbSerialData::disconnect(OSObject *target, void *, void *, void *, void *)
{
    auto *self = static_cast<UsbSerialData *>(target);
    IOLockLock(self->lock);
    self->active = false;
    IOLockUnlock(self->lock);
    return cancelSession(self, nullptr, nullptr, nullptr, nullptr);
}

IOReturn UsbSerialData::cancelSession(OSObject *target, void *, void *, void *, void *)
{
    auto *self = static_cast<UsbSerialData *>(target);
    IOLockLock(self->lock);
    ++self->generation;
    self->count = self->head = 0;
    IOLockWakeup(self->lock, &self->count, false);
    IOLockWakeup(self->lock, &self->transmitBusy, false);
    IOLockUnlock(self->lock);
    IOReturn receiveAbort = self->receivePipe ? UsbSerialPipeAbort(self->receivePipe) : kIOReturnSuccess;
    IOReturn transmitAbort = self->transmitPipe ? UsbSerialPipeAbort(self->transmitPipe) : kIOReturnSuccess;
    IOLockLock(self->lock);
    if (self->receivePending || self->transmitPending) {
        panic("UsbSerial: incomplete abort read=0x%x write=0x%x", receiveAbort, transmitAbort);
    }
    if (self->active) { self->receiveStatus = kIOReturnSuccess; }
    IOLockUnlock(self->lock);
    submitRead(self, nullptr, nullptr, nullptr, nullptr);
    return kIOReturnSuccess;
}

IOReturn UsbSerialData::message(UInt32 type, IOService *provider, void *argument)
{
    if (type == kActivated) {
        IOLockLock(lock);
        if (stopped) { IOLockUnlock(lock); return kIOReturnOffline; }
        active = true;
        receiveStatus = kIOReturnSuccess;
        IOLockWakeup(lock, &count, false);
        IOLockWakeup(lock, &transmitBusy, false);
        IOLockUnlock(lock);
        return gate->runAction(submitRead);
    }
    if (type == kDeactivated) { return gate->runAction(disconnect); }
    return IOService::message(type, provider, argument);
}

void UsbSerialData::stop(IOService *provider)
{
    if (lock) {
        IOLockLock(lock);
        stopped = true;
        IOLockUnlock(lock);
    }
    if (gate && gate->getWorkLoop()) {
        gate->runAction(disconnect);
        gate->getWorkLoop()->removeEventSource(gate);
    }
    IOService::stop(provider);
}

void UsbSerialData::free()
{
    if (receiveQueue) { IOFreeData(receiveQueue, kReceiveBytes); }
    if (gate) { gate->release(); }
    if (receivePipe) { receivePipe->release(); }
    if (transmitPipe) { transmitPipe->release(); }
    if (receiveBuffer) { receiveBuffer->release(); }
    if (transmitBuffer) { transmitBuffer->release(); }
    if (lock) { IOLockFree(lock); }
    IOService::free();
}

IOReturn UsbSerialData::newUserClient(task_t task, void *security, UInt32 type,
    OSDictionary *properties, IOUserClient **result)
{
    *result = nullptr;
    if (type || IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
        return kIOReturnNotPrivileged;
    }
    auto *client = new UsbSerialClient;
    if (!client) { return kIOReturnNoMemory; }
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
        client->release(); return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this); client->release(); return kIOReturnExclusiveAccess;
    }
    *result = client;
    return kIOReturnSuccess;
}

bool UsbSerialClient::start(IOService *provider)
{
    auto *device = OSDynamicCast(UsbSerialData, provider);
    if (!device || !IOUserClient::start(provider)) { return false; }
    IOLockLock(device->lock);
    bool available = !device->opened && !device->stopped;
    if (available) { device->opened = true; }
    IOLockUnlock(device->lock);
    if (!available) { return false; }
    serial = device;
    serial->retain();
    return true;
}

IOReturn UsbSerialClient::clientClose()
{
    IOLockLock(serial->lock);
    if (closing) { IOLockUnlock(serial->lock); return kIOReturnSuccess; }
    closing = true;
    IOLockWakeup(serial->lock, &serial->count, false);
    IOLockWakeup(serial->lock, &serial->transmitBusy, false);
    IOLockUnlock(serial->lock);
    serial->gate->runAction(UsbSerialData::cancelSession);
    terminate();
    return kIOReturnSuccess;
}

void UsbSerialClient::free()
{
    if (serial) {
        IOLockLock(serial->lock);
        serial->opened = false;
        IOLockUnlock(serial->lock);
        serial->release();
    }
    IOUserClient::free();
}

IOReturn UsbSerialClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *, OSObject *, void *)
{
    if (selector > 1 || args->scalarInputCount || args->scalarOutputCount ||
        args->structureInputDescriptor || args->structureOutputDescriptor ||
        (selector == 0 && (args->structureInputSize || !args->structureOutputSize ||
                          args->structureOutputSize > kTransferBytes)) ||
        (selector == 1 && (!args->structureInputSize || args->structureInputSize > kTransferBytes ||
                          args->structureOutputSize))) { return kIOReturnBadArgument; }
    IOLockLock(serial->lock);
    uintptr_t generation = serial->generation;
    while (!closing && !serial->stopped && generation == serial->generation &&
        (!serial->active || (selector == 0 ? !serial->count && serial->receiveStatus == kIOReturnSuccess : serial->transmitBusy))) {
        int result = IOLockSleep(serial->lock, selector == 0 ? static_cast<void *>(&serial->count) :
            static_cast<void *>(&serial->transmitBusy), THREAD_ABORTSAFE);
        if (result == THREAD_INTERRUPTED) { IOLockUnlock(serial->lock); return kIOReturnAborted; }
    }
    if (closing || serial->stopped || generation != serial->generation) {
        IOLockUnlock(serial->lock); return kIOReturnOffline;
    }
    if (selector == 0) {
        if (!serial->count) {
            IOReturn result = serial->receiveStatus;
            IOLockUnlock(serial->lock); return result;
        }
        UInt32 size = min(args->structureOutputSize, serial->count);
        UInt32 first = min(size, kReceiveBytes - serial->head);
        auto *output = static_cast<UInt8 *>(args->structureOutput);
        memcpy(output, serial->receiveQueue + serial->head, first);
        memcpy(output + first, serial->receiveQueue, size - first);
        serial->head = (serial->head + size) % kReceiveBytes;
        serial->count -= size;
        args->structureOutputSize = size;
        IOLockUnlock(serial->lock);
        serial->gate->runAction(UsbSerialData::submitRead);
        return kIOReturnSuccess;
    }
    serial->transmitBusy = true;
    memcpy(serial->transmitBuffer->getBytesNoCopy(), args->structureInput, args->structureInputSize);
    IOLockUnlock(serial->lock);
    IOReturn result = serial->gate->runAction(UsbSerialData::submitWrite,
        reinterpret_cast<void *>(static_cast<uintptr_t>(args->structureInputSize)),
        reinterpret_cast<void *>(static_cast<uintptr_t>(generation)));
    IOLockLock(serial->lock);
    while (serial->transmitPending) { IOLockSleep(serial->lock, &serial->transmitPending, THREAD_UNINT); }
    if (result == kIOReturnSuccess) {
        result = serial->transmitStatus;
        if (result == kIOReturnSuccess && serial->transmitActual != args->structureInputSize) { result = kIOReturnUnderrun; }
    }
    if (closing || serial->stopped || generation != serial->generation) { result = kIOReturnOffline; }
    serial->transmitBusy = false;
    IOLockWakeup(serial->lock, &serial->transmitBusy, false);
    IOLockUnlock(serial->lock);
    return result;
}
