// SPDX-License-Identifier: GPL-2.0-only
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <kern/task.h>
#include <sys/systm.h>

extern "C" IOReturn armcpu_spi_attach(UInt32, bool, void (*)(void *), void *, UInt32 *, UInt64 *);
extern "C" IOReturn armcpu_spi_detach(UInt32, void (*)(void *), void *);

namespace {
constexpr UInt32 kLoadLow = 0, kLoadHigh = 4, kControl = 8, kClear = 12, kRaw = 16;
constexpr UInt32 kLock = 0x20, kIrqLow = 0x2c, kIrqHigh = 0x30;
constexpr UInt32 kEnable = 0xb, kNewVersion = 4, kLoadBusy = 16, kUnlock = 0xe551;
constexpr UInt32 kGateSet = 0x1000, kGateEnable = 4, kRtcEnable = 0x10;

bool cell(IOService *provider, const char *name, UInt32 &value)
{
    auto *data = OSDynamicCast(OSData, provider->getProperty(name));
    if (!data || data->getLength() != sizeof(value)) { return false; }
    memcpy(&value, data->getBytesNoCopy(), sizeof(value));
    return true;
}
}

class SC9832EWatchdogClient;
class IOWatchdog : public IOService {
    OSDeclareDefaultStructors(IOWatchdog)
};
class SC9832EWatchdog : public IOWatchdog {
    OSDeclareDefaultStructors(SC9832EWatchdog)
    friend class SC9832EWatchdogClient;
    IOMemoryMap *registers = nullptr;
    IOMemoryMap *clocks = nullptr;
    IOLock *lock = nullptr;
    SC9832EWatchdogClient *client = nullptr;
    UInt32 resetTicks = 0, irqTicks = 0, loadTimeoutUs = 0, interruptId = 0;
    bool monitoring = false, paused = false, awake = true, ready = false, pmStarted = false, irqAttached = false;

    UInt32 read(UInt32 offset) const {
        UInt32 value = *reinterpret_cast<volatile UInt32 *>(registers->getVirtualAddress() + offset);
        __asm__ volatile("dmb sy" ::: "memory");
        return value;
    }
    void write(UInt32 offset, UInt32 value) {
        *reinterpret_cast<volatile UInt32 *>(registers->getVirtualAddress() + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void disarm() { write(kControl, read(kControl) & ~kEnable); write(kClear, 1); }
    IOReturn feed() {
        if (!awake || !monitoring) { return kIOReturnSuccess; }
        write(kLoadHigh, resetTicks >> 16); write(kLoadLow, resetTicks & 0xffff);
        write(kIrqHigh, irqTicks >> 16); write(kIrqLow, irqTicks & 0xffff);
        for (UInt32 elapsed = 0; elapsed < loadTimeoutUs; elapsed++) {
            if (!(read(kRaw) & kLoadBusy)) {
                write(kClear, 1);
                write(kControl, read(kControl) | kNewVersion | kEnable);
                return kIOReturnSuccess;
            }
            IODelay(1);
        }
        disarm();
        return kIOReturnTimeout;
    }
    static void expired(void *owner) {
        auto *device = static_cast<SC9832EWatchdog *>(owner);
        if (!(device->read(kRaw) & 1)) { return; }
        device->write(kClear, 1);
        panic("IOWatchdog: userspace check-in timed out");
    }
public:
    bool start(IOService *provider) override;
    IOReturn setProperties(OSObject *properties) override {
        auto *dictionary = OSDynamicCast(OSDictionary, properties);
        auto *stage = dictionary ? OSDynamicCast(OSNumber, dictionary->getObject("IOPMUBootStage")) : nullptr;
        if (!stage || dictionary->getCount() != 1) { return kIOReturnUnsupported; }
        IOReturn result = IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator);
        if (result != kIOReturnSuccess) { return result; }
        if (stage->unsigned64BitValue() > 255) { return kIOReturnBadArgument; }
        return setProperty("IOPMUBootStage", stage) ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long state, IOService *) override {
        IOLockLock(lock);
        awake = state != 0;
        IOReturn result = kIOReturnSuccess;
        if (ready) {
            if (awake) { result = feed(); }
            else { disarm(); }
        }
        IOLockUnlock(lock);
        if (result != kIOReturnSuccess) { IOLog("IOWatchdog: resume failed: 0x%x\n", result); }
        return IOPMAckImplied;
    }
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
};

class SC9832EWatchdogClient : public IOUserClient {
    OSDeclareDefaultStructors(SC9832EWatchdogClient)
    SC9832EWatchdog *watchdog = nullptr;
public:
    bool start(IOService *provider) override {
        watchdog = OSDynamicCast(SC9832EWatchdog, provider);
        if (!watchdog || !IOUserClient::start(provider)) { watchdog = nullptr; return false; }
        watchdog->retain();
        return true;
    }
    void free() override {
        if (watchdog) { watchdog->release(); }
        IOUserClient::free();
    }
    IOReturn clientClose() override {
        if (watchdog) {
            IOLockLock(watchdog->lock);
            if (watchdog->client == this) { watchdog->client = nullptr; }
            // Keep an armed watchdog running when the daemon dies.
            IOLockUnlock(watchdog->lock);
        }
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
        IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!watchdog || !args) { return kIOReturnBadArgument; }
        IOLockLock(watchdog->lock);
        if (!watchdog->ready || watchdog->client != this) { IOLockUnlock(watchdog->lock); return kIOReturnNotOpen; }
        if (args->asyncWakePort || args->scalarInputCount || args->structureOutputSize || args->structureOutputDescriptor) {
            IOLockUnlock(watchdog->lock); return kIOReturnBadArgument;
        }
        if (selector == 2) {
            if (args->scalarOutputCount || args->structureInputSize != 1024 || !args->structureInput || args->structureInputDescriptor) {
                IOLockUnlock(watchdog->lock); return kIOReturnBadArgument;
            }
            char reason[1024];
            memcpy(reason, args->structureInput, sizeof(reason)); reason[sizeof(reason) - 1] = 0;
            IOLockUnlock(watchdog->lock);
            panic("IOWatchdog: %s", reason);
        }
        bool query = selector == 0 || selector == 5 || selector == 9;
        if (args->structureInputSize || args->structureInputDescriptor || args->scalarOutputCount != (query ? 1U : 0U) ||
            (query && !args->scalarOutput)) { IOLockUnlock(watchdog->lock); return kIOReturnBadArgument; }
        IOReturn result = kIOReturnSuccess;
        switch (selector) {
        case 0: args->scalarOutput[0] = 1; break;
        case 5: args->scalarOutput[0] = 0; break;
        // IOKit busy monitoring is separate from the hardware check-in deadline.
        case 9: args->scalarOutput[0] = 0; break;
        case 1:
            if (!watchdog->paused) { watchdog->monitoring = true; result = watchdog->feed(); }
            break;
        case 4: watchdog->paused = false; watchdog->monitoring = true; result = watchdog->feed(); break;
        case 3: watchdog->paused = true; watchdog->monitoring = false; watchdog->disarm(); break;
        default: result = kIOReturnUnsupported; break;
        }
        IOLockUnlock(watchdog->lock);
        return result;
    }
};

OSDefineMetaClassAndStructors(IOWatchdog, IOService)
OSDefineMetaClassAndStructors(SC9832EWatchdog, IOWatchdog)
OSDefineMetaClassAndStructors(SC9832EWatchdogClient, IOUserClient)

bool SC9832EWatchdog::start(IOService *provider)
{
    if (!IOService::start(provider)) { return false; }
    UInt32 frequency, resetSeconds, marginSeconds, enableMask, rtcMask;
    if (!cell(provider, "clock-frequency", frequency) || !frequency ||
        !cell(provider, "reset-timeout-seconds", resetSeconds) || !resetSeconds ||
        resetSeconds > UINT32_MAX / frequency || !cell(provider, "panic-margin-seconds", marginSeconds) ||
        !marginSeconds || marginSeconds >= resetSeconds || !cell(provider, "load-timeout-us", loadTimeoutUs) ||
        !loadTimeoutUs || !cell(provider, "interrupt", interruptId) || !cell(provider, "clock-enable-mask", enableMask) || !enableMask ||
        !cell(provider, "rtc-enable-mask", rtcMask) || !rtcMask) {
        IOLog("IOWatchdog: invalid watchdog configuration\n");
        return false;
    }
    resetTicks = resetSeconds * frequency; irqTicks = marginSeconds * frequency;
    lock = IOLockAlloc();
    if (!lock) { return false; }
    IORegistryEntry *parent = provider->getParentEntry(gIODTPlane);
    auto *ranges = parent ? OSDynamicCast(OSData, parent->getProperty("ranges")) : nullptr;
    auto *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
    UInt64 bus[3], regions[4];
    if (!ranges || ranges->getLength() != sizeof(bus) || !reg || reg->getLength() != sizeof(regions)) {
        IOLog("IOWatchdog: invalid reg/ranges layout\n");
        return false;
    }
    memcpy(bus, ranges->getBytesNoCopy(), sizeof(bus));
    memcpy(regions, reg->getBytesNoCopy(), sizeof(regions));
    IOMemoryMap **maps[] = {&registers, &clocks};
    const UInt32 minimum[] = {0x34, kGateSet + kRtcEnable + sizeof(UInt32)};
    for (unsigned index = 0; index < 2; index++) {
        UInt64 offset = regions[index * 2], size = regions[index * 2 + 1];
        if (size < minimum[index] || offset < bus[0] || offset - bus[0] > bus[2] ||
            size > bus[2] - (offset - bus[0]) || bus[1] > UINT32_MAX ||
            offset - bus[0] > UINT32_MAX - bus[1] || size > UINT32_MAX ||
            size - 1 > UINT32_MAX - (bus[1] + offset - bus[0])) {
            IOLog("IOWatchdog: invalid MMIO region %u\n", index);
            return false;
        }
        auto *memory = IOMemoryDescriptor::withPhysicalAddress(bus[1] + offset - bus[0], size, kIODirectionInOut);
        if (!memory) { return false; }
        *maps[index] = memory->map();
        memory->release();
        if (!*maps[index]) { IOLog("IOWatchdog: MMIO mapping failed for region %u\n", index); return false; }
    }
    *reinterpret_cast<volatile UInt32 *>(clocks->getVirtualAddress() + kGateSet + kGateEnable) = enableMask;
    *reinterpret_cast<volatile UInt32 *>(clocks->getVirtualAddress() + kGateSet + kRtcEnable) = rtcMask;
    __asm__ volatile("dsb sy" ::: "memory");
    write(kLock, kUnlock); disarm(); write(kControl, kNewVersion);
    IOReturn result = armcpu_spi_attach(interruptId, false, expired, this, nullptr, nullptr);
    if (result != kIOReturnSuccess) { IOLog("IOWatchdog: interrupt attach failed: 0x%x\n", result); return false; }
    irqAttached = true; ready = true;
    static IOPMPowerState states[] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, IOPMPowerOn, IOPMPowerOn, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0}
    };
    PMinit(); pmStarted = true; provider->joinPMtree(this); registerPowerDriver(this, states, 2);
    setName("IOWatchdog"); registerService();
    IOLog("IOWatchdog: SC9832E ready, timeout %u s, panic margin %u s\n",
          static_cast<unsigned int>(resetSeconds), static_cast<unsigned int>(marginSeconds));
    return true;
}

void SC9832EWatchdog::stop(IOService *provider)
{
    if (pmStarted) { PMstop(); pmStarted = false; }
    IOLockLock(lock); ready = false; disarm(); IOLockUnlock(lock);
    if (irqAttached) {
        IOReturn result = armcpu_spi_detach(interruptId, expired, this);
        if (result != kIOReturnSuccess) { panic("IOWatchdog: interrupt detach failed: 0x%x", result); }
        irqAttached = false;
    }
    IOService::stop(provider);
}

void SC9832EWatchdog::free()
{
    if (irqAttached) {
        disarm();
        IOReturn result = armcpu_spi_detach(interruptId, expired, this);
        if (result != kIOReturnSuccess) { panic("IOWatchdog: interrupt detach failed: 0x%x", result); }
    }
    if (registers) { registers->release(); }
    if (clocks) { clocks->release(); }
    if (lock) { IOLockFree(lock); }
    IOService::free();
}

IOReturn SC9832EWatchdog::newUserClient(task_t task, void *security, UInt32 type,
    OSDictionary *properties, IOUserClient **output)
{
    *output = nullptr;
    if (type != 1) { return kIOReturnUnsupported; }
    IOReturn result = IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator);
    if (result != kIOReturnSuccess) { return result; }
    auto *connection = new SC9832EWatchdogClient;
    if (!connection) { return kIOReturnNoMemory; }
    if (!connection->initWithTask(task, security, type, properties) || !connection->attach(this)) {
        connection->release(); return kIOReturnError;
    }
    if (!connection->start(this)) { connection->detach(this); connection->release(); return kIOReturnError; }
    IOLockLock(lock);
    bool available = ready && !client;
    if (available) { client = connection; }
    IOLockUnlock(lock);
    if (!available) { connection->stop(this); connection->detach(this); connection->release(); return kIOReturnExclusiveAccess; }
    *output = connection;
    return kIOReturnSuccess;
}
