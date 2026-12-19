// SPDX-License-Identifier: GPL-2.0-only
#include <IOHIDDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSData.h>
#include <arm/machine_routines.h>
#include <kern/clock.h>

namespace {
void delayMicroseconds(UInt32 delay)
{
    UInt64 deadline;
    clock_interval_to_deadline(delay, kMicrosecondScale, &deadline);
    while (mach_absolute_time() < deadline) { __asm__ volatile("yield"); }
}

constexpr UInt32 kEicData = 0, kEicMask = 4, kGateSet = 0x1000;
constexpr UInt32 kAdiCommand = 0x28, kAdiReadData = 0x2c, kAdiFifo = 0x30;
constexpr UInt32 kAdiBusy = 1U << 31, kAdiEmpty = 1U << 10;
constexpr UInt32 kLockToken = 0x800, kLockVersion = 0xffc, kLockRelease = 0x55aa10c5;
constexpr UInt8 kHome = 1, kPower = 2;
const UInt8 kDescriptor[] = {
    0x05,0x0c,0x09,0x01,0xa1,0x01,0x09,0x40,0x09,0x30,
    0x15,0,0x25,1,0x75,1,0x95,2,0x81,2,
    0x75,6,0x95,1,0x81,3,0xc0,
};

bool cell(IORegistryEntry *provider, const char *name, UInt32 &value)
{
    auto *data = OSDynamicCast(OSData, provider->getProperty(name));
    if (!data || data->getLength() != sizeof(value)) { return false; }
    memcpy(&value, data->getBytesNoCopy(), sizeof(value));
    return true;
}
}

class DW99Buttons : public IOHIDDevice {
    OSDeclareDefaultStructors(DW99Buttons)
    enum Region { Eic, Aon, Adi, HardwareLock, RegionCount };
    struct Button {
        bool down = false;
        UInt32 samples = 0;
    } buttons[2];
    IOMemoryMap *maps[RegionCount] = {};
    UInt64 adiPhysical = 0;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    UInt32 homeMask = 0, powerMask = 0, activeLow = 0, pollMs = 0, debounceSamples = 0;
    UInt32 adiSlave = 0, powerEicOffset = 0, adiTimeoutUs = 0, lockTimeoutUs = 0;
    UInt8 reported = 0;
    bool running = false, hidStarted = false;
    UInt64 reportFailures = 0, powerFailures = 0;

    UInt32 read(Region region, UInt32 offset) const
    {
        UInt32 value = *reinterpret_cast<volatile UInt32 *>(maps[region]->getVirtualAddress() + offset);
        __asm__ volatile("dmb sy" ::: "memory");
        return value;
    }

    void write(Region region, UInt32 offset, UInt32 value)
    {
        *reinterpret_cast<volatile UInt32 *>(maps[region]->getVirtualAddress() + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    bool waitAdiFifo() const
    {
        for (UInt32 elapsed = 0; elapsed < adiTimeoutUs; elapsed++) {
            if (read(Adi, kAdiFifo) & kAdiEmpty) { return true; }
            delayMicroseconds(1);
        }
        return false;
    }

    bool readAdi(UInt32 offset, UInt16 &value)
    {
        UInt32 physical = static_cast<UInt32>(adiPhysical + offset);
        write(Adi, kAdiCommand, physical);
        for (UInt32 elapsed = 0; elapsed < adiTimeoutUs; elapsed++) {
            UInt32 data = read(Adi, kAdiReadData);
            if (!(data & kAdiBusy)) {
                if ((data >> 16) != ((physical & 0xffff) >> 2)) { return false; }
                value = static_cast<UInt16>(data);
                return true;
            }
            delayMicroseconds(1);
        }
        return false;
    }

    bool readPower(bool &down, bool enableInput)
    {
        bool acquired = false;
        boolean_t interruptsEnabled = FALSE;
        for (UInt32 elapsed = 0; elapsed < lockTimeoutUs; elapsed++) {
            interruptsEnabled = ml_set_interrupts_enabled(FALSE);
            if (!read(HardwareLock, kLockToken)) { acquired = true; break; }
            ml_set_interrupts_enabled(interruptsEnabled);
            delayMicroseconds(1);
        }
        if (!acquired) { return false; }
        __asm__ volatile("dsb sy" ::: "memory");
        UInt32 eic = adiSlave + powerEicOffset;
        UInt16 value = 0;
        bool success = waitAdiFifo();
        if (success && enableInput) {
            success = readAdi(eic + kEicMask, value);
            if (success) {
                write(Adi, eic + kEicMask, value | powerMask);
                success = waitAdiFifo();
            }
        }
        if (success) { success = readAdi(eic + kEicData, value); }
        write(HardwareLock, kLockToken, kLockRelease);
        ml_set_interrupts_enabled(interruptsEnabled);
        if (!success) { return false; }
        down = ((value & powerMask) != 0) != (activeLow != 0);
        return true;
    }

    bool sendButtons(UInt8 data)
    {
        auto *buffer = IOBufferMemoryDescriptor::withBytes(&data, sizeof(data), kIODirectionNone);
        IOReturn result = buffer ? handleReport(buffer, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
        if (buffer) { buffer->release(); }
        if (result != kIOReturnSuccess) {
            reportFailures++;
            if ((reportFailures & (reportFailures - 1)) == 0) { IOLog("DW99Buttons: HID report failed: 0x%x\n", result); }
            return false;
        }
        UInt8 changed = data ^ reported;
        if (changed & kHome) { IOLog("DW99Buttons: Home %s\n", data & kHome ? "pressed" : "released"); }
        if (changed & kPower) { IOLog("DW99Buttons: Power %s\n", data & kPower ? "pressed" : "released"); }
        reported = data;
        return true;
    }

    static void scan(OSObject *owner, IOTimerEventSource *)
    {
        auto *device = static_cast<DW99Buttons *>(owner);
        if (!device->running) { return; }
        bool down[] = {((device->read(Eic, kEicData) & device->homeMask) != 0) != (device->activeLow != 0), false};
        bool powerValid = device->readPower(down[1], false);
        if (!powerValid) {
            device->buttons[1].samples = 0;
            device->powerFailures++;
            if ((device->powerFailures & (device->powerFailures - 1)) == 0) { IOLog("DW99Buttons: Power input read failed\n"); }
        }
        UInt8 report = device->reported;
        for (unsigned index = 0; index < 2; index++) {
            if (index == 1 && !powerValid) { continue; }
            Button &button = device->buttons[index];
            if (down[index] != button.down) {
                button.down = down[index];
                button.samples = 1;
            } else if (button.samples < device->debounceSamples) {
                button.samples++;
            }
            if (button.samples == device->debounceSamples) {
                UInt8 mask = static_cast<UInt8>(1U << index);
                if (button.down) { report |= mask; }
                else { report &= ~mask; }
            }
        }
        if (report != device->reported) { device->sendButtons(report); }
        device->timer->setTimeoutMS(device->pollMs);
    }

    static IOReturn stopAction(OSObject *owner, void *, void *, void *, void *)
    {
        auto *device = static_cast<DW99Buttons *>(owner);
        device->running = false;
        if (device->timer) { device->timer->cancelTimeout(); }
        if (device->hidStarted && device->reported) { device->sendButtons(0); }
        return kIOReturnSuccess;
    }

public:
    bool start(IOService *provider) override
    {
        UInt32 homePin, powerPin, clockMask;
        if (!cell(provider, "home-pin", homePin) || homePin >= 8 ||
            !cell(provider, "power-pin", powerPin) || powerPin >= 16 ||
            !cell(provider, "active-low", activeLow) || activeLow > 1 ||
            !cell(provider, "poll-interval-ms", pollMs) || !pollMs ||
            !cell(provider, "debounce-samples", debounceSamples) || !debounceSamples ||
            !cell(provider, "aon-clock-mask", clockMask) ||
            !cell(provider, "adi-slave-offset", adiSlave) ||
            !cell(provider, "power-eic-offset", powerEicOffset) ||
            !cell(provider, "adi-timeout-us", adiTimeoutUs) || !adiTimeoutUs ||
            !cell(provider, "hwlock-timeout-us", lockTimeoutUs) || !lockTimeoutUs) { return false; }
        auto *parent = provider->getParentEntry(gIODTPlane);
        auto *ranges = parent ? OSDynamicCast(OSData, parent->getProperty("ranges")) : nullptr;
        auto *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
        UInt64 bus[3], regions[RegionCount * 2];
        if (!ranges || ranges->getLength() != sizeof(bus) || !reg || reg->getLength() != sizeof(regions)) { return false; }
        memcpy(bus, ranges->getBytesNoCopy(), sizeof(bus));
        memcpy(regions, reg->getBytesNoCopy(), sizeof(regions));
        const UInt32 minimum[] = {kEicMask + sizeof(UInt32), kGateSet + sizeof(UInt32),
                                 kAdiFifo + sizeof(UInt32), kLockVersion + sizeof(UInt32)};
        for (unsigned index = 0; index < RegionCount; index++) {
            UInt64 offset = regions[index * 2], size = regions[index * 2 + 1];
            if (size < minimum[index] || offset < bus[0] || offset - bus[0] > bus[2] ||
                size > bus[2] - (offset - bus[0]) || size > UINT32_MAX || bus[1] > UINT32_MAX ||
                offset - bus[0] > UINT32_MAX - bus[1] ||
                size - 1 > UINT32_MAX - (bus[1] + offset - bus[0])) { return false; }
            UInt64 physical = bus[1] + offset - bus[0];
            auto *memory = IOMemoryDescriptor::withPhysicalAddress(physical, size, kIODirectionInOut);
            if (!memory) { return false; }
            maps[index] = memory->map();
            memory->release();
            if (!maps[index]) { return false; }
            if (index == Adi) { adiPhysical = physical; }
        }
        UInt64 eic = static_cast<UInt64>(adiSlave) + powerEicOffset;
        if (adiSlave % sizeof(UInt32) || powerEicOffset % sizeof(UInt32) ||
            eic + kEicMask + sizeof(UInt32) > maps[Adi]->getLength() ||
            adiPhysical > UINT32_MAX || eic + kEicMask > UINT32_MAX - adiPhysical) { return false; }
        homeMask = 1U << homePin;
        powerMask = 1U << powerPin;
        write(Aon, kGateSet, clockMask);
        write(Eic, kEicMask, read(Eic, kEicMask) | homeMask);
        bool powerDown;
        if (read(HardwareLock, kLockVersion) < 0x100 || !readPower(powerDown, true)) { return false; }
        loop = IOWorkLoop::workLoop();
        if (!loop) { return false; }
        timer = IOTimerEventSource::timerEventSource(this, scan);
        if (!timer || loop->addEventSource(timer) != kIOReturnSuccess) { return false; }
        setProperty("HIDDefaultBehavior", true);
        setProperty("Built-In", true);
        if (!IOHIDDevice::start(provider)) { return false; }
        hidStarted = true;
        running = true;
        timer->setTimeoutMS(pollMs);
        registerService();
        IOLog("DW99Buttons: Home and Power input ready\n");
        return true;
    }

    void stop(IOService *provider) override
    {
        if (loop) { loop->runAction(stopAction, this); }
        IOHIDDevice::stop(provider);
        hidStarted = false;
    }

    void free() override
    {
        if (loop) { loop->runAction(stopAction, this); }
        if (timer && timer->getWorkLoop()) { loop->removeEventSource(timer); }
        OSSafeReleaseNULL(timer);
        OSSafeReleaseNULL(loop);
        for (auto *map : maps) { if (map) { map->release(); } }
        IOHIDDevice::free();
    }

    IOWorkLoop *getWorkLoop() const override { return loop; }

protected:
    OSString *newTransportString() const override { return OSString::withCString("GPIO"); }
    OSString *newProductString() const override { return OSString::withCString("DW99 Buttons"); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **result) const override
    {
        *result = IOBufferMemoryDescriptor::withBytes(kDescriptor, sizeof(kDescriptor), kIODirectionNone);
        return *result ? kIOReturnSuccess : kIOReturnNoMemory;
    }
};

OSDefineMetaClassAndStructors(DW99Buttons, IOHIDDevice)
