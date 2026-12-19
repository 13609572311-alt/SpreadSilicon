// SPDX-License-Identifier: GPL-2.0
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IONotifier.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>

namespace {
constexpr UInt32 fullSoc = 1000;
constexpr int zeroCurrentAdc = 8192;
constexpr UInt32 currentSampleHz = 2;
constexpr UInt32 voltageRegister = 0x20;
constexpr UInt32 powerOnVoltageRegister = 0x28;
constexpr UInt32 currentRegister = 0x2c;
constexpr UInt32 counterHighRegister = 0x68;
constexpr UInt32 counterLowRegister = 0x6c;
constexpr UInt32 powerOnCurrentRegister = 0x74;
constexpr UInt32 uiStatusRegister = 0xa8;
constexpr UInt32 rawStatusRegister = 0xc8;

bool cell(IORegistryEntry *entry, const char *name, UInt32 &value)
{
    auto *data = OSDynamicCast(OSData, entry->getProperty(name));
    if (!data || data->getLength() != sizeof(value)) { return false; }
    memcpy(&value, data->getBytesNoCopy(), sizeof(value));
    return true;
}

int64_t divideRounded(int64_t value, int64_t divisor)
{
    return value < 0 ? -((-value + divisor / 2) / divisor) : (value + divisor / 2) / divisor;
}

void delayMicroseconds(UInt32 delay)
{
    UInt64 deadline;
    clock_interval_to_deadline(delay, kMicrosecondScale, &deadline);
    while (mach_absolute_time() < deadline) { __asm__ volatile("yield"); }
}
}

class SC9832EBatterySource : public IOPMPowerSource {
    OSDeclareDefaultStructors(SC9832EBatterySource)
public:
    void publish(UInt32 voltage, int current, UInt32 uiCapacity, UInt32 capacity,
                 bool externalKnown, bool external, UInt32 warning, UInt32 temperatureMillicelsius)
    {
        setBatteryInstalled(true);
        if (externalKnown) {
            setExternalConnected(external);
            setExternalChargeCapable(external);
            setIsCharging(external && uiCapacity < 100);
        }
        setMaxCapacity(capacity);
        // Preserve the UI percentage when IOPMPowerSource converts mAh back to percent.
        setCurrentCapacity(static_cast<UInt32>((static_cast<uint64_t>(capacity) * uiCapacity + 99) / 100));
        setVoltage(voltage);
        setAmperage(current);
        const OSSymbol *temperatureKey = OSSymbol::withCString(kIOPMPSBatteryTemperatureKey);
        auto *temperatureValue = OSNumber::withNumber(temperatureMillicelsius / 10, 32);
        setPSProperty(temperatureKey, temperatureValue);
        OSSafeReleaseNULL(temperatureValue);
        OSSafeReleaseNULL(temperatureKey);
        if (externalKnown) {
            setAtWarnLevel(!external && uiCapacity * 10 <= warning);
            setAtCriticalLevel(!external && uiCapacity == 0);
        }
        updateStatus();
    }
};
OSDefineMetaClassAndStructors(SC9832EBatterySource, IOPMPowerSource)

class SC9832EBattery : public IOService {
    OSDeclareDefaultStructors(SC9832EBattery)
    IOService *pmic = nullptr;
    const OSSymbol *readFunction = nullptr, *updateFunction = nullptr, *efuseFunction = nullptr;
    SC9832EBatterySource *source = nullptr;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    IONotifier *cableNotifier = nullptr;
    UInt32 fguOffset = 0, pollMillis = 0, nominalCapacity = 0, internalResistance = 0;
    UInt32 senseReal = 0, senseSpec = 0, calibrationAdjust = 0, voltageEfuseBlock = 0;
    UInt32 alarmVoltage = 0, shutdownVoltage = 0, softUvlo = 0, endCurrent = 0, relaxCurrent = 0;
    UInt32 ocvType = 0, vbusOffset = 0, vbusMask = 0, sampleRetries = 0, capacityStepSeconds = 0;
    OSData *voltageData = nullptr, *capacityData = nullptr;
    const UInt32 *voltageTable = nullptr, *capacityTable = nullptr;
    UInt32 points = 0;
    UInt32 warningSoc = 0, initialCounter = 0, uiCapacity = 0;
    UInt32 simulatedTemperatureMillicelsius = 0;
    UInt64 lastUiChangeSeconds = 0, lastUiQuerySeconds = 0;
    int initialSoc = 0, voltageAdc = 0, currentAdc = 0;
    bool running = false, initialSample = true;
    UInt32 lastCableNotification = 0;

    bool read(UInt32 offset, UInt16 &value)
    {
        return pmic->callPlatformFunction(readFunction, false, &offset, &value, nullptr, nullptr) == kIOReturnSuccess;
    }
    bool update(UInt32 offset, UInt16 mask, UInt16 bits)
    {
        return pmic->callPlatformFunction(updateFunction, false, &offset, &mask, &bits, nullptr) == kIOReturnSuccess;
    }
    bool stable(UInt32 reg, UInt16 &value)
    {
        UInt16 previous;
        if (!read(fguOffset + reg, previous)) { return false; }
        UInt32 retries = sampleRetries;
        for (;;) {
            if (!read(fguOffset + reg, value)) { return false; }
            if (value == previous || !retries) { return true; }
            previous = value;
            --retries;
            __asm__ volatile("yield");
        }
    }
    bool counter(UInt32 &value)
    {
        auto readCount = [this](UInt32 &count) {
            UInt16 low, high;
            if (!read(fguOffset + counterLowRegister, low) || !read(fguOffset + counterHighRegister, high)) { return false; }
            count = static_cast<UInt32>(high) << 16 | low;
            return true;
        };
        UInt32 next, retries = sampleRetries;
        do {
            delayMicroseconds(10);
            if (!readCount(value) || !readCount(next)) { return false; }
        } while (value != next && retries--);
        return true;
    }
    int millivolts(UInt32 value) const { return (static_cast<int>(value) + static_cast<int32_t>(calibrationAdjust)) * 1000 / voltageAdc; }
    int milliamps(int value) const { return value * 1000 / currentAdc; }
    int socForVoltage(int voltage) const
    {
        if (voltage >= static_cast<int>(voltageTable[0])) { return capacityTable[0] * 10; }
        if (voltage <= static_cast<int>(voltageTable[points - 1])) { return capacityTable[points - 1] * 10; }
        for (UInt32 index = 1; index < points; ++index) {
            if (voltage > static_cast<int>(voltageTable[index])) {
                int ratio = (static_cast<int>(capacityTable[index - 1]) - static_cast<int>(capacityTable[index])) *
                    (voltage - static_cast<int>(voltageTable[index])) * 2 /
                    (static_cast<int>(voltageTable[index - 1]) - static_cast<int>(voltageTable[index]));
                return (static_cast<int>(capacityTable[index]) + (ratio + 1) / 2) * 10;
            }
        }
        return 0;
    }
    bool save(UInt32 reg, UInt16 mask, UInt16 value)
    {
        return update(fguOffset + reg + 4, mask, mask & ~value) && update(fguOffset + reg, mask, mask & value);
    }
    bool initializeGauge()
    {
        UInt16 calibration;
        IOLog("SC9832EBattery: reading FGU calibration\n");
        IOReturn result = pmic->callPlatformFunction(efuseFunction, false, &voltageEfuseBlock, &calibration, nullptr, nullptr);
        if (result != kIOReturnSuccess) { IOLog("SC9832EBattery: calibration read failed: 0x%x\n", result); return false; }
        IOLog("SC9832EBattery: calibration=0x%x\n", calibration);
        int adc4200 = (calibration & 0x1ff) + 6963 - 4096 - 256;
        voltageAdc = static_cast<int>(divideRounded(adc4200 * 10, 42));
        currentAdc = static_cast<int>(divideRounded(static_cast<int64_t>(voltageAdc) * 4 * senseReal, senseSpec));
        IOLog("SC9832EBattery: voltage ADC=%d current ADC=%d\n", voltageAdc, currentAdc);
        if (!update(vbusOffset + 4, static_cast<UInt16>(vbusMask), static_cast<UInt16>(vbusMask)) ||
            !update(0xc08, 0x80, 0x80) || !update(0xc10, 0x40, 0x40) ||
            !update(fguOffset + 0x80, 0x3fff, static_cast<UInt16>(relaxCurrent * currentAdc / 1000))) { return false; }
        delayMicroseconds(130);
        UInt16 ui, raw;
        if (!read(fguOffset + uiStatusRegister, ui) || !read(fguOffset + rawStatusRegister, raw)) { return false; }
        IOLog("SC9832EBattery: saved UI=0x%x SOC=0x%x\n", ui, raw);
        uiCapacity = ui & 0xfff;
        initialSoc = raw & 0xfff;
        if ((ui >> 12) == 0xf || (ui & 0xfff) > 100 || initialSoc > static_cast<int>(fullSoc)) {
            UInt16 chip, voltage, current, vbus = 0;
            if (!read(0xc00, chip) || (!ocvType && !read(vbusOffset, vbus))) { return false; }
            if (chip == 0xa000 || (vbus & vbusMask)) {
                if (!stable(voltageRegister, voltage) || !stable(currentRegister, current)) { return false; }
                initialSoc = socForVoltage(millivolts(voltage) - milliamps(current - zeroCurrentAdc) * static_cast<int>(internalResistance) / 1000);
            } else {
                if (!read(fguOffset + powerOnVoltageRegister, voltage) || !stable(powerOnCurrentRegister, current)) { return false; }
                initialSoc = socForVoltage(millivolts(voltage) - milliamps((current << 1) - zeroCurrentAdc) * static_cast<int>(internalResistance) / 1000);
            }
            uiCapacity = static_cast<UInt32>(initialSoc / 10);
            if (!save(0xa0, 0xfff, static_cast<UInt16>(uiCapacity)) ||
                !save(0xc0, 0xfff, static_cast<UInt16>(initialSoc))) { return false; }
        }
        if (!save(0xa0, 0xf000, 0x5000)) { return false; }
        int capacity = static_cast<int>(divideRounded(static_cast<int64_t>(nominalCapacity) * initialSoc, fullSoc));
        initialCounter = static_cast<UInt32>(divideRounded(static_cast<int64_t>(capacity) * currentAdc * 36 * currentSampleHz, 10));
        if (!update(fguOffset + 0x54, 0xffff, static_cast<UInt16>(initialCounter & 0xffff)) ||
            !update(fguOffset + 0x50, 0xffff, static_cast<UInt16>(initialCounter >> 16)) ||
            !update(fguOffset, 1, 1)) { return false; }
        delayMicroseconds(130);
        IOLog("SC9832EBattery: initial SOC=%d counter=0x%x\n", initialSoc, static_cast<unsigned>(initialCounter));
        return update(fguOffset + 0x90, 0xffff, 0);
    }
    bool sample()
    {
        UInt16 voltageRaw, currentRaw;
        UInt32 count;
        if (!stable(voltageRegister, voltageRaw) || !stable(currentRegister, currentRaw) ||
            !counter(count)) { return false; }
        UInt16 vbus;
        bool externalKnown = read(vbusOffset, vbus);
        bool external = externalKnown && (vbus & vbusMask) != 0;
        int voltage = millivolts(voltageRaw), current = milliamps(static_cast<int>(currentRaw) - zeroCurrentAdc);
        int ocv = voltage - current * static_cast<int>(internalResistance) / 1000;
        int32_t delta = static_cast<int32_t>(count - initialCounter);
        int64_t charge = divideRounded(delta, 360 * currentSampleHz) * 1000 / currentAdc;
        int soc = initialSoc + divideRounded(charge * 100, nominalCapacity);
        int corrected = soc;
        bool adjust = false;
        int absoluteCurrent = current < 0 ? -current : current;
        if (ocv >= static_cast<int>(voltageTable[0]) && absoluteCurrent <= static_cast<int>(endCurrent) && soc < static_cast<int>(fullSoc)) { corrected = fullSoc; adjust = true; }
        if (corrected > static_cast<int>(fullSoc)) { corrected = fullSoc; adjust = true; }
        if (externalKnown && !external) {
            if (corrected <= static_cast<int>(warningSoc) && ocv > static_cast<int>(alarmVoltage)) { corrected = warningSoc + 10; adjust = true; }
            else if (corrected <= 0 && ocv > static_cast<int>(shutdownVoltage)) { corrected = 10; adjust = true; }
            else if (ocv < static_cast<int>(shutdownVoltage)) { corrected = 0; adjust = true; }
            else if (corrected > static_cast<int>(warningSoc) && ocv < static_cast<int>(alarmVoltage)) { corrected = socForVoltage(ocv); adjust = true; }
        }
        UInt32 adjustedCounter;
        if (adjust) {
            if (!counter(adjustedCounter)) { return false; }
            initialSoc = corrected;
            initialCounter = adjustedCounter;
        }
        if (corrected < 0) { corrected = 0; }
        if (!save(0xc0, 0xfff, static_cast<UInt16>(corrected))) { return false; }
        if (voltage < static_cast<int>(softUvlo)) {
            corrected = 0;
            if (!counter(adjustedCounter)) { return false; }
            initialSoc = 0;
            initialCounter = adjustedCounter;
        }
        if (!initialSample) {
            int capacity = static_cast<int>(uiCapacity);
            UInt64 nanoseconds;
            absolutetime_to_nanoseconds(mach_continuous_time(), &nanoseconds);
            UInt64 now = nanoseconds / 1000000000ULL;
            UInt64 period = now - lastUiQuerySeconds, elapsed = now - lastUiChangeSeconds;
            lastUiQuerySeconds = now;
            if (externalKnown && !external) {
                capacity = (corrected + 9) / 10;
                if (capacity >= static_cast<int>(uiCapacity)) {
                    capacity = static_cast<int>(uiCapacity);
                } else {
                    if (period < capacityStepSeconds) { capacity = static_cast<int>(uiCapacity) - 1; }
                    if (static_cast<UInt64>(uiCapacity - capacity) >= elapsed / capacityStepSeconds) {
                        capacity = static_cast<int>(uiCapacity - elapsed / capacityStepSeconds);
                    }
                }
            }
            if (voltage <= static_cast<int>(softUvlo)) { capacity = 0; }
            if (capacity != static_cast<int>(uiCapacity)) {
                UInt32 nextUiCapacity = static_cast<UInt32>(capacity);
                if (!save(0xa0, 0xfff, static_cast<UInt16>(nextUiCapacity))) { return false; }
                uiCapacity = nextUiCapacity;
                lastUiChangeSeconds = now;
            }
        }
        initialSample = false;
        source->publish(voltage, current, uiCapacity, nominalCapacity, externalKnown, external, warningSoc,
                        simulatedTemperatureMillicelsius);
        return true;
    }
    static void tick(OSObject *owner, IOTimerEventSource *)
    {
        auto *device = static_cast<SC9832EBattery *>(owner);
        if (!device->running) { return; }
        if (!device->sample()) { IOLog("SC9832EBattery: FGU sample failed\n"); }
        device->timer->setTimeoutMS(device->pollMillis);
    }
    static bool cableChanged(void *target, void *, IOService *resource, IONotifier *)
    {
        auto *device = static_cast<SC9832EBattery *>(target);
        OSObject *property = resource->copyProperty("AppleUSBCableType");
        auto *cable = OSDynamicCast(OSString, property);
        UInt32 state = cable && cable->isEqualTo("USBHost") ? 2 :
            cable && cable->isEqualTo("Detached") ? 1 : 0;
        OSSafeReleaseNULL(property);
        if (state && __atomic_exchange_n(&device->lastCableNotification, state, __ATOMIC_ACQ_REL) != state) {
            device->loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *battery = static_cast<SC9832EBattery *>(owner);
                if (battery->running) { battery->timer->setTimeoutMS(0); }
                return kIOReturnSuccess;
            }, device);
        }
        return true;
    }
    void shutdown()
    {
        if (cableNotifier) { cableNotifier->remove(); cableNotifier = nullptr; }
        if (loop) {
            loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *device = static_cast<SC9832EBattery *>(owner);
                device->running = false;
                if (device->timer) { device->timer->cancelTimeout(); }
                return kIOReturnSuccess;
            }, this);
        }
        if (source) { source->terminate(kIOServiceRequired | kIOServiceSynchronous); source->release(); source = nullptr; }
    }
public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider)) { return false; }
        pmic = provider;
        auto *configuration = provider->getProvider();
        if (!cell(configuration, "fgu-offset", fguOffset) || !cell(configuration, "battery-poll-ms", pollMillis) ||
            !cell(configuration, "battery-simulated-millicelsius", simulatedTemperatureMillicelsius) ||
            !cell(configuration, "battery-capacity-mah", nominalCapacity) || !cell(configuration, "battery-resistance-milliohm", internalResistance) ||
            !cell(configuration, "battery-sense-real", senseReal) || !cell(configuration, "battery-sense-spec", senseSpec) ||
            !cell(configuration, "fgu-calibration-adjust", calibrationAdjust) || !cell(configuration, "fgu-voltage-efuse-block", voltageEfuseBlock) ||
            !cell(configuration, "battery-alarm-millivolts", alarmVoltage) || !cell(configuration, "battery-soft-uvlo-millivolts", softUvlo) ||
            !cell(configuration, "battery-end-current-ma", endCurrent) || !cell(configuration, "battery-relax-current-ma", relaxCurrent) ||
            !cell(configuration, "battery-cap-step-seconds", capacityStepSeconds) ||
            !cell(configuration, "fgu-ocv-type", ocvType) || !cell(configuration, "battery-vbus-offset", vbusOffset) ||
            !cell(configuration, "battery-vbus-mask", vbusMask) || !cell(configuration, "fgu-sample-retries", sampleRetries)) { return false; }
        auto *voltages = OSDynamicCast(OSData, configuration->getProperty("battery-ocv-millivolts"));
        auto *capacities = OSDynamicCast(OSData, configuration->getProperty("battery-ocv-percent"));
        if (!voltages || !capacities || voltages->getLength() != capacities->getLength() ||
            !voltages->getLength() || voltages->getLength() % sizeof(UInt32)) { return false; }
        points = voltages->getLength() / sizeof(UInt32);
        voltageData = voltages; voltageData->retain();
        capacityData = capacities; capacityData->retain();
        voltageTable = static_cast<const UInt32 *>(voltageData->getBytesNoCopy());
        capacityTable = static_cast<const UInt32 *>(capacityData->getBytesNoCopy());
        shutdownVoltage = voltageTable[points - 1];
        IOLog("SC9832EBattery: configuration ready\n");
        warningSoc = socForVoltage(alarmVoltage);
        IOLog("SC9832EBattery: warning SOC=%u\n", static_cast<unsigned>(warningSoc));
        readFunction = OSSymbol::withCString("SC9832EPmicRead");
        updateFunction = OSSymbol::withCString("SC9832EPmicUpdate");
        efuseFunction = OSSymbol::withCString("SC9832EPmicEfuse");
        if (!readFunction || !updateFunction || !efuseFunction || !initializeGauge()) { return false; }
        IOLog("SC9832EBattery: registering power source\n");
        loop = IOWorkLoop::workLoop();
        timer = IOTimerEventSource::timerEventSource(this, tick);
        if (!loop || !timer || loop->addEventSource(timer) != kIOReturnSuccess) { return false; }
        source = new SC9832EBatterySource;
        if (!source || !source->init() || !source->attach(this)) { OSSafeReleaseNULL(source); return false; }
        if (!source->start(this)) { source->detach(this); OSSafeReleaseNULL(source); return false; }
        source->setProperty("SimulatedTemperature", true);
        UInt64 nanoseconds;
        absolutetime_to_nanoseconds(mach_continuous_time(), &nanoseconds);
        lastUiChangeSeconds = lastUiQuerySeconds = nanoseconds / 1000000000ULL;
        IOLog("SC9832EBattery: publishing first sample\n");
        if (!sample()) { shutdown(); return false; }
        source->registerService();
        running = true;
        timer->setTimeoutMS(pollMillis);
        OSDictionary *matching = IOService::resourceMatching("AppleUSBCableType");
        if (!matching) { shutdown(); return false; }
        cableNotifier = IOService::addMatchingNotification(gIOPublishNotification, matching, cableChanged, this);
        matching->release();
        if (!cableNotifier) { shutdown(); return false; }
        registerService();
        IOLog("SC9832EBattery: FGU ready\n");
        return true;
    }
    void stop(IOService *provider) override { shutdown(); IOService::stop(provider); }
    void free() override
    {
        shutdown();
        if (timer && timer->getWorkLoop()) { loop->removeEventSource(timer); }
        OSSafeReleaseNULL(timer);
        OSSafeReleaseNULL(loop);
        OSSafeReleaseNULL(voltageData);
        OSSafeReleaseNULL(capacityData);
        OSSafeReleaseNULL(readFunction);
        OSSafeReleaseNULL(updateFunction);
        OSSafeReleaseNULL(efuseFunction);
        IOService::free();
    }
};
OSDefineMetaClassAndStructors(SC9832EBattery, IOService)
