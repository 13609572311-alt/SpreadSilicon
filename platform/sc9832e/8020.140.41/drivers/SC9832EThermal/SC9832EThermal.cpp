// SPDX-License-Identifier: GPL-2.0-only
#include "SC9832EThermalHardware.h"
#include <IOHIDDevice.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSSymbol.h>

namespace {
const UInt8 descriptor[] = {
    0x05,0x20,0x09,0x31,0xa1,0x01,0x0a,0x34,0x04,
    0x17,0xc0,0x63,0xff,0xff,0x27,0xf0,0x49,0x02,0x00,
    0x55,0x0d,0x75,0x20,0x95,0x01,0x81,0x02,0xc0
};
bool cell(IORegistryEntry *entry, const char *name, UInt32 &value)
{
    auto *data = OSDynamicCast(OSData, entry->getProperty(name));
    if (!data || data->getLength() != sizeof(value)) { return false; }
    memcpy(&value, data->getBytesNoCopy(), sizeof(value));
    return true;
}
const char *stringProperty(IORegistryEntry *entry, const char *name)
{
    auto *data = OSDynamicCast(OSData, entry->getProperty(name));
    if (!data || data->getLength() < 2) { return nullptr; }
    auto *value = static_cast<const char *>(data->getBytesNoCopy());
    return strnlen(value, data->getLength()) == data->getLength() - 1 ? value : nullptr;
}
}

class SC9832ETemperature : public IOHIDDevice {
    OSDeclareDefaultStructors(SC9832ETemperature)
    OSString *product = nullptr;
    IOLock *sampleLock = nullptr;
    int32_t temperature = 0;
    uint64_t timestamp = 0;
    bool valid = false;
public:
    enum Source { Cpu, Gpu, Board, Simulated } source;
    int32_t simulated = 0;
    bool initialize(IORegistryEntry *configuration)
    {
        if (!IOHIDDevice::init()) { return false; }
        auto *name = stringProperty(configuration, "product");
        auto *origin = stringProperty(configuration, "source");
        if (!name || !origin) { return false; }
        if (!strcmp(origin, "cpu")) { source = Cpu; }
        else if (!strcmp(origin, "gpu")) { source = Gpu; }
        else if (!strcmp(origin, "board")) { source = Board; }
        else if (!strcmp(origin, "simulated")) {
            source = Simulated;
            UInt32 value;
            if (!cell(configuration, "simulated-millicelsius", value) || value > 85000) { return false; }
            simulated = static_cast<int32_t>(value);
        } else { return false; }
        product = OSString::withCString(name);
        sampleLock = IOLockAlloc();
        setProperty("TemperatureSource", origin);
        setProperty("SimulatedTemperature", source == Simulated);
        setProperty("HIDDefaultBehavior", true);
        setProperty("Built-In", true);
        return product && sampleLock;
    }
    void publish(bool available, int32_t millicelsius, uint64_t time)
    {
        IOLockLock(sampleLock);
        valid = available;
        temperature = millicelsius;
        timestamp = time;
        IOLockUnlock(sampleLock);
        setProperty("TemperatureAvailable", available);
        if (!available) { return; }
        auto *report = IOBufferMemoryDescriptor::withBytes(&millicelsius, sizeof(millicelsius), kIODirectionNone);
        IOReturn result = report ? handleReport(report, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
        OSSafeReleaseNULL(report);
        if (result != kIOReturnSuccess) { IOLog("SC9832EThermal: report failed: 0x%x\n", result); }
    }
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *value, void *time, void *a, void *b) override
    {
        if (!name->isEqualTo("SC9832ETemperatureRead")) {
            return IOHIDDevice::callPlatformFunction(name, wait, value, time, a, b);
        }
        if (!value || !time) { return kIOReturnBadArgument; }
        IOLockLock(sampleLock);
        bool available = valid;
        if (available) {
            *static_cast<int32_t *>(value) = temperature;
            *static_cast<uint64_t *>(time) = timestamp;
        }
        IOLockUnlock(sampleLock);
        return available ? kIOReturnSuccess : kIOReturnNotReady;
    }
    void free() override
    {
        OSSafeReleaseNULL(product);
        if (sampleLock) { IOLockFree(sampleLock); }
        IOHIDDevice::free();
    }
protected:
    OSString *newTransportString() const override { return OSString::withCString("SoC"); }
    OSString *newProductString() const override { if (product) { product->retain(); } return product; }
    IOReturn newReportDescriptor(IOMemoryDescriptor **output) const override
    {
        *output = IOBufferMemoryDescriptor::withBytes(descriptor, sizeof(descriptor), kIODirectionNone);
        return *output ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override
    {
        if (!report || type != kIOHIDReportTypeInput || options || report->getLength() < sizeof(temperature)) { return kIOReturnBadArgument; }
        IOLockLock(sampleLock);
        IOReturn result = valid && report->writeBytes(0, &temperature, sizeof(temperature)) == sizeof(temperature)
            ? kIOReturnSuccess : kIOReturnNotReady;
        IOLockUnlock(sampleLock);
        return result;
    }
};
OSDefineMetaClassAndStructors(SC9832ETemperature, IOHIDDevice)

class SC9832EThermal : public IOService {
    OSDeclareDefaultStructors(SC9832EThermal)
    SC9832EThermalHardware hardware;
    SC9832ETemperature *sensors[16] = {};
    unsigned count = 0;
    UInt32 pollMillis = 0, criticalMillicelsius = 0;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    bool running = false;
    void sample()
    {
        int32_t cpu = 0, gpu = 0, board = 0;
        bool cpuValid = hardware.readCpu(cpu), gpuValid = hardware.readGpu(gpu), boardValid = hardware.readBoard(board);
        if ((cpuValid && cpu >= static_cast<int32_t>(criticalMillicelsius)) ||
            (gpuValid && gpu >= static_cast<int32_t>(criticalMillicelsius))) {
            panic("SC9832EThermal: critical temperature CPU=%d GPU=%d mC", cpu, gpu);
        }
        uint64_t time = mach_absolute_time();
        for (unsigned i = 0; i < count; ++i) {
            auto *sensor = sensors[i];
            switch (sensor->source) {
            case SC9832ETemperature::Cpu: sensor->publish(cpuValid, cpu, time); break;
            case SC9832ETemperature::Gpu: sensor->publish(gpuValid, gpu, time); break;
            case SC9832ETemperature::Board: sensor->publish(boardValid, board, time); break;
            case SC9832ETemperature::Simulated: sensor->publish(true, sensor->simulated, time); break;
            }
        }
    }
    static void tick(OSObject *owner, IOTimerEventSource *)
    {
        auto *device = static_cast<SC9832EThermal *>(owner);
        if (!device->running) { return; }
        device->sample();
        device->timer->setTimeoutMS(device->pollMillis);
    }
    void shutdown()
    {
        if (loop) {
            loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *device = static_cast<SC9832EThermal *>(owner);
                device->running = false;
                if (device->timer) { device->timer->cancelTimeout(); }
                return kIOReturnSuccess;
            }, this);
        }
        while (count) {
            auto *sensor = sensors[--count];
            sensor->terminate(kIOServiceRequired | kIOServiceSynchronous);
            sensor->release();
            sensors[count] = nullptr;
        }
        hardware.shutdown();
    }
public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider) || !cell(provider, "poll-interval-ms", pollMillis) ||
            !pollMillis || pollMillis > 10000 ||
            !cell(provider, "critical-millicelsius", criticalMillicelsius) ||
            criticalMillicelsius < 85000 || criticalMillicelsius > 150000 || !hardware.initialize(provider)) { return false; }
        loop = IOWorkLoop::workLoop();
        timer = IOTimerEventSource::timerEventSource(this, tick);
        if (!loop || !timer || loop->addEventSource(timer) != kIOReturnSuccess) { return false; }
        auto *iterator = provider->getChildIterator(gIODTPlane);
        if (!iterator) { return false; }
        IORegistryEntry *configuration;
        bool success = true;
        while ((configuration = OSDynamicCast(IORegistryEntry, iterator->getNextObject()))) {
            if (count == 16) { success = false; break; }
            auto *sensor = new SC9832ETemperature;
            if (!sensor || !sensor->initialize(configuration) || !sensor->attach(this)) {
                OSSafeReleaseNULL(sensor); success = false; break;
            }
            if (!sensor->start(this)) { sensor->detach(this); sensor->release(); success = false; break; }
            sensors[count++] = sensor;
        }
        iterator->release();
        if (!success || !count) { shutdown(); return false; }
        sample();
        for (unsigned i = 0; i < count; ++i) { sensors[i]->registerService(); }
        running = true;
        timer->setTimeoutMS(pollMillis);
        IOLog("SC9832EThermal: %u temperature services ready\n", count);
        registerService();
        return true;
    }
    void stop(IOService *provider) override { shutdown(); IOService::stop(provider); }
    void free() override
    {
        shutdown();
        if (timer && timer->getWorkLoop()) { loop->removeEventSource(timer); }
        OSSafeReleaseNULL(timer);
        OSSafeReleaseNULL(loop);
        IOService::free();
    }
};
OSDefineMetaClassAndStructors(SC9832EThermal, IOService)
