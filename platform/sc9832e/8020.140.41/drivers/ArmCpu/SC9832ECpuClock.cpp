// SPDX-License-Identifier: GPL-2.0-only
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

bool sc9832eConfigureBootCpuClock(IOService *);

namespace {
void delayMicroseconds(uint32_t us)
{
    // Hardware spinlock holders must stay runnable during register settling.
    uint64_t deadline;
    clock_interval_to_deadline(us, kMicrosecondScale, &deadline);
    while (mach_absolute_time() < deadline) { __asm__ volatile("yield"); }
}

constexpr uint32_t kClockEnable = 0x1000;
constexpr uint32_t kClockDisable = 0x2000;
constexpr uint32_t kPllGate = 0x94;
constexpr uint32_t kPllEnable = 1U;
constexpr uint32_t kCpuSelect = 0x54;
constexpr uint32_t kCpuDividers = 0x38;
constexpr uint32_t kMuxMask = 3U;
constexpr uint32_t kCoreDividerMask = 7U << 4;
constexpr uint32_t kAtbDividerShift = 0;
constexpr uint32_t kAxiDividerShift = 8;
constexpr uint32_t kDebugDividerShift = 16;
constexpr uint32_t kDividerMask = 7U;
constexpr uint32_t kPllControl0 = 0;
constexpr uint32_t kPllControl1 = 4;
constexpr uint32_t kPllFractionalSelect = 1U;
constexpr uint32_t kPllModEnable = 1U << 1;
constexpr uint32_t kPllSdmEnable = 1U << 2;
constexpr uint32_t kPllMode = kPllFractionalSelect | kPllSdmEnable;
constexpr uint32_t kPllModeMask = kPllMode | kPllModEnable;
constexpr uint32_t kBiasShift = 6;
constexpr uint32_t kBiasMask = 3U << kBiasShift;
constexpr uint32_t kFractionBits = 23;
constexpr uint32_t kFractionScale = 1U << kFractionBits;
constexpr uint32_t kControl1Mask = (1U << 30) - 1;
constexpr uint32_t kLockToken = 0x800;
constexpr uint32_t kLockRelease = 0x55aa10c5;
constexpr unsigned kAdiLock = 0;
constexpr unsigned kEfuseLock = 8;
constexpr uint32_t kEfuseControl = 0x20;
constexpr uint32_t kEfuseErrors = 0x24;
constexpr uint32_t kEfuseClear = 0x28;
constexpr uint32_t kEfuseData = 0x1000;
constexpr uint32_t kEfuseErrorMask = 0x3fff;
constexpr uint32_t kEfusePower = 1U;
constexpr uint32_t kEfuseDoubleRead = 1U << 2;
constexpr uint32_t kAdiRequest = 0x28;
constexpr uint32_t kAdiResult = 0x2c;
constexpr uint32_t kAdiFifo = 0x30;
constexpr uint32_t kAdiBusy = 1U << 31;
constexpr uint32_t kAdiEmpty = 1U << 10;
constexpr uint32_t kPowerWriteProtection = 0x0efc;
constexpr uint16_t kPowerUnlock = 0x6e7f;
constexpr uint16_t kPowerUnlocked = 1U << 15;
constexpr uint32_t kCpuVoltage = 0x0c44;
constexpr uint16_t kVoltageMask = 0x1ff;

enum Region { ApAhb, Aon, Pmu, Mpll, Efuse, Adi, HardwareLock, RegionCount };

bool readCells(IORegistryEntry *node, const char *name, void *output, size_t bytes)
{
    auto *data = OSDynamicCast(OSData, node->getProperty(name));
    if (!data || data->getLength() != bytes) { return false; }
    memcpy(output, data->getBytesNoCopy(), bytes);
    return true;
}

class CpuClock {
    IOMemoryMap *maps[RegionCount] = {};
    uint32_t physicalAdi;
    uint32_t adiSlave, adiClocks, efuseClock, efuseBlock, efuseMask;
    uint32_t adiTimeout, lockTimeout, efuseSettle, pllSettle;
    uint32_t operatingVoltage[4], targetFrequency, referenceFrequency;
    uint32_t alternateMux, pllMux, bias, minimumAtbDivider, minimumAxiDivider, minimumDebugDivider;
    uint32_t voltageBase, voltageStep, voltageRamp, voltageSettle;

    uint32_t read(Region region, uint32_t offset) const
    {
        uint32_t value = *reinterpret_cast<volatile uint32_t *>(maps[region]->getVirtualAddress() + offset);
        __asm__ volatile("dmb sy" ::: "memory");
        return value;
    }

    void write(Region region, uint32_t offset, uint32_t value) const
    {
        *reinterpret_cast<volatile uint32_t *>(maps[region]->getVirtualAddress() + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    bool lock(unsigned index, boolean_t *interrupts);
    void unlock(unsigned index) { write(HardwareLock, kLockToken + index * 4, kLockRelease); }
    bool waitAdiFifo() const;
    bool readAdi(uint32_t offset, uint16_t &value) const;
    bool writeAdi(uint32_t offset, uint16_t value) const;
    uint32_t readBin();
    bool programClock();

public:
    ~CpuClock()
    {
        for (auto *map : maps) {
            if (map) { map->release(); }
        }
    }

    bool configure(IORegistryEntry *node);
    bool start(IOService *service);
};

bool CpuClock::configure(IORegistryEntry *node)
{
    uint64_t bus[3], regions[RegionCount][2];
    auto *parent = node->getParentEntry(gIODTPlane);
    if (!parent || !readCells(parent, "ranges", bus, sizeof(bus)) ||
        !readCells(node, "reg", regions, sizeof(regions)) ||
        !readCells(node, "clock-frequency", &targetFrequency, sizeof(targetFrequency)) ||
        !readCells(node, "reference-frequency", &referenceFrequency, sizeof(referenceFrequency)) ||
        !readCells(node, "operating-microvolts", operatingVoltage, sizeof(operatingVoltage))) { return false; }
    struct { const char *name; uint32_t &value; } properties[] = {
        {"adi-slave-offset", adiSlave}, {"aon-adi-clock-mask", adiClocks}, {"efuse-clock-mask", efuseClock},
        {"efuse-binning-block", efuseBlock}, {"efuse-binning-mask", efuseMask},
        {"adi-timeout-us", adiTimeout}, {"hwlock-timeout-us", lockTimeout}, {"efuse-settle-us", efuseSettle},
        {"pll-settle-us", pllSettle}, {"alternate-clock-selector", alternateMux},
        {"pll-clock-selector", pllMux}, {"pll-bias", bias}, {"minimum-atb-divider", minimumAtbDivider},
        {"minimum-axi-divider", minimumAxiDivider},
        {"minimum-debug-divider", minimumDebugDivider}, {"regulator-min-microvolt", voltageBase},
        {"voltage-step-microvolt", voltageStep}, {"voltage-ramp-microvolt", voltageRamp},
        {"voltage-settle-us", voltageSettle},
    };
    for (const auto &property : properties) {
        if (!readCells(node, property.name, &property.value, sizeof(property.value))) { return false; }
    }
    for (unsigned i = 0; i < RegionCount; ++i) {
        uint64_t physical = bus[1] + regions[i][0] - bus[0];
        auto *memory = IOMemoryDescriptor::withPhysicalAddress(physical, regions[i][1], kIODirectionInOut);
        if (!memory) { return false; }
        maps[i] = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!maps[i]) { return false; }
        if (i == Adi) { physicalAdi = static_cast<uint32_t>(physical); }
    }
    return true;
}

bool CpuClock::lock(unsigned index, boolean_t *interrupts)
{
    for (uint32_t time = 0; time < lockTimeout; ++time) {
        boolean_t saved = interrupts ? ml_set_interrupts_enabled(FALSE) : FALSE;
        if (!read(HardwareLock, kLockToken + index * 4)) {
            if (interrupts) { *interrupts = saved; }
            return true;
        }
        if (interrupts) { ml_set_interrupts_enabled(saved); }
        delayMicroseconds(1);
    }
    return false;
}

bool CpuClock::waitAdiFifo() const
{
    for (uint32_t time = 0; time < adiTimeout; ++time) {
        if (read(Adi, kAdiFifo) & kAdiEmpty) { return true; }
        delayMicroseconds(1);
    }
    return false;
}

bool CpuClock::readAdi(uint32_t offset, uint16_t &value) const
{
    if (!waitAdiFifo()) { return false; }
    uint32_t address = physicalAdi + adiSlave + offset;
    write(Adi, kAdiRequest, address);
    for (uint32_t time = 0; time < adiTimeout; ++time) {
        uint32_t result = read(Adi, kAdiResult);
        if (!(result & kAdiBusy)) {
            value = static_cast<uint16_t>(result);
            return (result >> 16) == ((address & 0xffff) >> 2);
        }
        delayMicroseconds(1);
    }
    return false;
}

bool CpuClock::writeAdi(uint32_t offset, uint16_t value) const
{
    if (!waitAdiFifo()) { return false; }
    write(Adi, adiSlave + offset, value);
    return waitAdiFifo();
}

uint32_t CpuClock::readBin()
{
    if (!lock(kEfuseLock, nullptr)) { return 0; }
    bool clockWasEnabled = read(Aon, 0) & efuseClock;
    write(Aon, kClockEnable, efuseClock);
    uint32_t saved = read(Efuse, kEfuseControl);
    write(Efuse, kEfuseClear, kEfuseErrorMask);
    write(Efuse, kEfuseControl, saved | kEfusePower);
    delayMicroseconds(efuseSettle);
    write(Efuse, kEfuseControl, saved | kEfusePower | kEfuseDoubleRead);
    uint32_t value = read(Efuse, kEfuseData + efuseBlock * 4);
    write(Efuse, kEfuseControl, saved);
    delayMicroseconds(efuseSettle);
    if (read(Efuse, kEfuseErrors) & kEfuseErrorMask) { value = 0; }
    write(Efuse, kEfuseClear, kEfuseErrorMask);
    if (!clockWasEnabled) { write(Aon, kClockDisable, efuseClock); }
    unlock(kEfuseLock);
    return (value & efuseMask) >> __builtin_ctz(efuseMask);
}

bool CpuClock::programClock()
{
    uint32_t divisor = read(ApAhb, kCpuDividers);
    uint32_t selector = read(ApAhb, kCpuSelect);
    uint32_t control0 = read(Mpll, kPllControl0);
    uint32_t control1 = read(Mpll, kPllControl1);
    bool wasEnabled = read(Pmu, kPllGate) & kPllEnable;
    uint32_t busMask = (kDividerMask << kAtbDividerShift) | (kDividerMask << kAxiDividerShift) |
        (kDividerMask << kDebugDividerShift);
    uint32_t busDividers = ((minimumAtbDivider - 1) << kAtbDividerShift) |
        ((minimumAxiDivider - 1) << kAxiDividerShift) | ((minimumDebugDivider - 1) << kDebugDividerShift);
    uint32_t targetDivisor = (divisor & ~(busMask | kCoreDividerMask)) | busDividers;
    uint32_t alternate = (selector & ~kMuxMask) | alternateMux;
    uint32_t target = (selector & ~kMuxMask) | pllMux;
    uint32_t control0Target = (control0 & ~(kPllModeMask | kBiasMask)) | kPllMode | (bias << kBiasShift);
    uint64_t ratio = (static_cast<uint64_t>(targetFrequency) * kFractionScale + referenceFrequency / 2) /
        referenceFrequency;
    uint32_t control1Target = (control1 & ~kControl1Mask) | static_cast<uint32_t>(ratio);

    // The core must continue running from TWPLL while MPLL is reprogrammed.
    write(ApAhb, kCpuSelect, alternate);
    if ((read(ApAhb, kCpuSelect) & kMuxMask) != alternateMux) { return false; }
    write(ApAhb, kCpuDividers, targetDivisor);
    write(Pmu, kPllGate + kClockEnable, kPllEnable);
    delayMicroseconds(pllSettle);
    write(Mpll, kPllControl0, control0Target);
    write(Mpll, kPllControl1, control1Target);
    delayMicroseconds(pllSettle);
    uint32_t value0 = read(Mpll, kPllControl0);
    uint32_t value1 = read(Mpll, kPllControl1);
    if ((value0 & (kPllModeMask | kBiasMask)) == (control0Target & (kPllModeMask | kBiasMask)) &&
        (value1 & kControl1Mask) == (control1Target & kControl1Mask) &&
        (read(ApAhb, kCpuDividers) & (busMask | kCoreDividerMask)) == busDividers) {
        write(ApAhb, kCpuSelect, target);
        if ((read(ApAhb, kCpuSelect) & kMuxMask) == pllMux) { return true; }
    }
    write(Mpll, kPllControl0, control0 & ~kPllModEnable);
    write(Mpll, kPllControl1, control1);
    delayMicroseconds(pllSettle);
    write(ApAhb, kCpuDividers, divisor);
    write(ApAhb, kCpuSelect, selector);
    if (!wasEnabled) { write(Pmu, kPllGate + kClockDisable, kPllEnable); }
    return false;
}

bool CpuClock::start(IOService *service)
{
    write(Aon, kClockEnable, adiClocks);
    uint32_t bin = readBin();
    uint32_t microvolts = operatingVoltage[bin >= 1 && bin <= 4 ? bin - 1 : 3];
    uint16_t target = static_cast<uint16_t>((microvolts - voltageBase + voltageStep - 1) / voltageStep);
    uint16_t stride = static_cast<uint16_t>(voltageRamp / voltageStep);
    boolean_t interrupts;
    if (!lock(kAdiLock, &interrupts)) { return false; }
    uint16_t protection = 0, voltage = 0;
    bool ready = readAdi(kPowerWriteProtection, protection) && readAdi(kCpuVoltage, voltage);
    bool restoreProtection = ready && !(protection & kPowerUnlocked);
    if (restoreProtection) {
        ready = writeAdi(kPowerWriteProtection, kPowerUnlock) &&
            readAdi(kPowerWriteProtection, protection) && (protection & kPowerUnlocked);
    }
    uint16_t current = voltage & kVoltageMask;
    auto ramp = [&]() {
        while (current != target) {
            unsigned step = current < target
                ? min(static_cast<unsigned>(target - current), static_cast<unsigned>(stride))
                : min(static_cast<unsigned>(current - target), static_cast<unsigned>(stride));
            auto next = static_cast<uint16_t>(current < target ? current + step : current - step);
            uint16_t observed;
            if (!writeAdi(kCpuVoltage, (voltage & ~kVoltageMask) | next)) { return false; }
            delayMicroseconds(voltageSettle);
            if (!readAdi(kCpuVoltage, observed) || (observed & kVoltageMask) != next) { return false; }
            current = next;
        }
        return true;
    };
    if (ready && current < target) { ready = ramp(); }
    bool clockReady = ready && programClock();
    // The regulator must support the active frequency throughout the transition.
    if (clockReady && current > target) { ready = ramp(); }
    if (restoreProtection) {
        bool restored = writeAdi(kPowerWriteProtection, 0);
        ready = ready && restored;
    }
    unlock(kAdiLock);
    ml_set_interrupts_enabled(interrupts);
    if (clockReady) {
        gPEClockFrequencyInfo.cpu_clock_rate_hz = targetFrequency;
        gPEClockFrequencyInfo.cpu_frequency_hz = targetFrequency;
        gPEClockFrequencyInfo.cpu_frequency_min_hz = targetFrequency;
        gPEClockFrequencyInfo.cpu_frequency_max_hz = targetFrequency;
        gPEClockFrequencyInfo.bus_to_cpu_rate_num =
            static_cast<uint64_t>(gPEClockFrequencyInfo.bus_to_cpu_rate_den) * targetFrequency /
            gPEClockFrequencyInfo.bus_clock_rate_hz;
        service->setProperty("CPUClockFrequency", targetFrequency, 32);
        service->setProperty("CPUOperatingMicrovolt", voltageBase + current * voltageStep, 32);
        service->setProperty("CPUPerformanceBin", bin, 32);
    }
    return clockReady && ready;
}
}

bool sc9832eConfigureBootCpuClock(IOService *service)
{
    IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/cpu-clock", gIODTPlane);
    if (!node) { return false; }
    CpuClock clock;
    bool configured = clock.configure(node);
    node->release();
    return configured && clock.start(service);
}
