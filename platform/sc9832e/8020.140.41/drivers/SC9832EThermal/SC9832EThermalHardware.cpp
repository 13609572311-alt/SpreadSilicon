// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2015-2017 Spreadtrum Communications Inc.
#include "SC9832EThermalHardware.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <arm/machine_routines.h>
#include <kern/clock.h>

namespace {
void delayAdiMicroseconds(uint32_t delay)
{
    uint64_t deadline;
    clock_interval_to_deadline(delay, kMicrosecondScale, &deadline);
    while (mach_absolute_time() < deadline) { __asm__ volatile("yield"); }
}

bool property(IOService *provider, const char *name, uint32_t &value)
{
    auto *data = OSDynamicCast(OSData, provider->getProperty(name));
    if (!data || data->getLength() != sizeof(value)) { return false; }
    memcpy(&value, data->getBytesNoCopy(), sizeof(value));
    return true;
}
}

uint32_t SC9832EThermalHardware::read(unsigned region, uint32_t offset) const
{
    uint32_t value = *reinterpret_cast<volatile uint32_t *>(maps[region]->getVirtualAddress() + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return value;
}
void SC9832EThermalHardware::write(unsigned region, uint32_t offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(maps[region]->getVirtualAddress() + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
bool SC9832EThermalHardware::acquire(unsigned index, boolean_t *interruptState)
{
    for (uint32_t i = 0; i < lockTimeout; ++i) {
        boolean_t enabled = interruptState ? ml_set_interrupts_enabled(FALSE) : FALSE;
        if (!read(HardwareLock, 0x800 + index * 4)) {
            if (interruptState) { *interruptState = enabled; }
            return true;
        }
        if (interruptState) { ml_set_interrupts_enabled(enabled); }
        delayAdiMicroseconds(1);
    }
    return false;
}
void SC9832EThermalHardware::release(unsigned index) { write(HardwareLock, 0x800 + index * 4, 0x55aa10c5); }

bool SC9832EThermalHardware::readAdiLocked(uint32_t offset, uint16_t &value)
{
    bool success = false;
    uint32_t address = physicalAdi + adiSlave + offset;
    for (uint32_t i = 0; i < adiTimeout; ++i) {
        if (!(read(Adi, 0x30) & (1U << 10))) { delayAdiMicroseconds(1); continue; }
        write(Adi, 0x28, address);
        for (uint32_t j = 0; j < adiTimeout; ++j) {
            uint32_t data = read(Adi, 0x2c);
            if (!(data & (1U << 31))) {
                success = (data >> 16) == ((address & 0xffff) >> 2);
                if (success) { value = static_cast<uint16_t>(data); }
                break;
            }
            delayAdiMicroseconds(1);
        }
        break;
    }
    return success;
}
bool SC9832EThermalHardware::writeAdiLocked(uint32_t offset, uint16_t value)
{
    bool success = false;
    for (uint32_t i = 0; i < adiTimeout; ++i) {
        if (read(Adi, 0x30) & (1U << 10)) {
            write(Adi, adiSlave + offset, value);
            for (uint32_t j = 0; j < adiTimeout; ++j) {
                if (read(Adi, 0x30) & (1U << 10)) { success = true; break; }
                delayAdiMicroseconds(1);
            }
            break;
        }
        delayAdiMicroseconds(1);
    }
    return success;
}
bool SC9832EThermalHardware::readAdi(uint32_t offset, uint16_t &value)
{
    boolean_t enabled;
    if (!acquire(0, &enabled)) { return false; }
    bool result = readAdiLocked(offset, value);
    release(0);
    ml_set_interrupts_enabled(enabled);
    return result;
}
bool SC9832EThermalHardware::writeAdi(uint32_t offset, uint16_t value)
{
    boolean_t enabled;
    if (!acquire(0, &enabled)) { return false; }
    bool result = writeAdiLocked(offset, value);
    release(0);
    ml_set_interrupts_enabled(enabled);
    return result;
}
bool SC9832EThermalHardware::updateAdi(uint32_t offset, uint16_t mask, uint16_t bits)
{
    boolean_t enabled;
    if (!acquire(0, &enabled)) { return false; }
    uint16_t value;
    bool result = readAdiLocked(offset, value) && writeAdiLocked(offset, (value & ~mask) | bits);
    release(0);
    ml_set_interrupts_enabled(enabled);
    return result;
}
bool SC9832EThermalHardware::waitAdi(uint32_t offset, uint16_t mask, uint16_t expected, uint32_t timeout)
{
    for (uint32_t i = 0; i < timeout; i += 10) {
        uint16_t value;
        if (!readAdi(offset, value)) { return false; }
        if ((value & mask) == expected) { return true; }
        delayAdiMicroseconds(10);
    }
    return false;
}
bool SC9832EThermalHardware::readPmicEfuse(unsigned block, uint16_t &value)
{
    if (block > 31 || !acquire(12)) { return false; }
    uint16_t saved = 0;
    bool savedValid = readAdi(0xc08, saved);
    bool success = savedValid && writeAdi(0xc08, saved | (1U << 6));
    if (success) {
        success = waitAdi(0x314, 1U << 2, 1U << 2, efuseTimeout) &&
            writeAdi(0x30c, static_cast<uint16_t>(block)) && updateAdi(0x310, 1U << 1, 1U << 1) &&
            waitAdi(0x314, 1U << 4, 1U << 4, efuseTimeout) && readAdi(0x304, value);
    }
    bool cleared = updateAdi(0x310, 1U << 2, 1U << 2);
    bool restored = !savedValid || updateAdi(0xc08, 1U << 6, saved & (1U << 6));
    release(12);
    return success && cleared && restored;
}

bool SC9832EThermalHardware::initialize(IOService *provider)
{
    auto fail = [this](const char *stage) {
        IOLog("SC9832EThermal: hardware initialization failed: %s\n", stage);
        shutdown();
        return false;
    };
    uint32_t adiClocks, thermalClocks, efuseClock, block, k, b;
    if (!provider || maps[0] || !property(provider, "adi-slave-offset", adiSlave) ||
        !property(provider, "adi-timeout-us", adiTimeout) || !adiTimeout || adiTimeout > 1000000 ||
        !property(provider, "hwlock-timeout-us", lockTimeout) || !lockTimeout || lockTimeout > 1000000 ||
        !property(provider, "efuse-timeout-us", efuseTimeout) || !efuseTimeout || efuseTimeout > 1000000 ||
        !property(provider, "adc-timeout-us", adcTimeout) || !adcTimeout || adcTimeout > 1000000 ||
        !property(provider, "aon-adi-clock-mask", adiClocks) || !adiClocks ||
        !property(provider, "thermal-clock-mask", thermalClocks) || !thermalClocks ||
        !property(provider, "efuse-clock-mask", efuseClock) || !efuseClock ||
        !property(provider, "thermal-calibration-block", block) || block > 127 ||
        !property(provider, "thermal-calibration-k", k) || !k || k > 10000 ||
        !property(provider, "thermal-calibration-b", b) || b > 1000000 ||
        !property(provider, "board-adc-channel", boardChannel) || boardChannel > 4) { return fail("device-tree scalar properties"); }
    auto *fields = OSDynamicCast(OSData, provider->getProperty("thermal-calibration-fields"));
    auto *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
    auto *parent = provider->getParentEntry(gIODTPlane);
    auto *busData = parent ? OSDynamicCast(OSData, parent->getProperty("ranges")) : nullptr;
    uint64_t bus[3];
    auto *mv = OSDynamicCast(OSData, provider->getProperty("board-ntc-millivolts"));
    auto *mc = OSDynamicCast(OSData, provider->getProperty("board-ntc-millicelsius"));
    auto *nominal = OSDynamicCast(OSData, provider->getProperty("board-adc-nominal-counts"));
    uint32_t nominalCounts[2];
    if (!busData || busData->getLength() != sizeof(bus) || !fields || fields->getLength() != sizeof(calibrationFields) || !reg ||
        reg->getLength() != RegionCount * 16 || !mv || !mc || mv->getLength() != mc->getLength() ||
        mv->getLength() < 8 || mv->getLength() > sizeof(voltages) || mv->getLength() % 4 || !nominal || nominal->getLength() != sizeof(nominalCounts)) {
        return fail("device-tree tables or register ranges");
    }
    memcpy(nominalCounts, nominal->getBytesNoCopy(), sizeof(nominalCounts));
    if (nominalCounts[0] >= nominalCounts[1] || nominalCounts[1] > 4095) { return fail("nominal ADC calibration"); }
    memcpy(bus, busData->getBytesNoCopy(), sizeof(bus));
    memcpy(calibrationFields, fields->getBytesNoCopy(), sizeof(calibrationFields));
    for (unsigned i = 0; i < 6; ++i) { if (calibrationFields[i] > (i % 3 == 2 ? 31U : 25U)) { return fail("thermal calibration fields"); } }
    pointCount = mv->getLength() / 4;
    memcpy(voltages, mv->getBytesNoCopy(), mv->getLength());
    memcpy(temperatures, mc->getBytesNoCopy(), mc->getLength());
    for (unsigned i = 1; i < pointCount; ++i) {
        if (voltages[i] >= voltages[i - 1] || temperatures[i] <= temperatures[i - 1]) { return fail("board NTC ordering"); }
    }
    uint64_t ranges[RegionCount][2];
    memcpy(ranges, reg->getBytesNoCopy(), sizeof(ranges));
    const uint32_t minimum[RegionCount] = {0x100, 0x100, 0x2000, 0x2000, 0x9000, 0x834};
    for (unsigned i = 0; i < RegionCount; ++i) {
        auto offset = ranges[i][0], length = ranges[i][1];
        if (length < minimum[i] || length > UINT32_MAX || offset < bus[0] ||
            offset - bus[0] > bus[2] || length > bus[2] - (offset - bus[0]) || bus[1] > UINT32_MAX ||
            offset - bus[0] > UINT32_MAX - bus[1] ||
            length - 1 > UINT32_MAX - (bus[1] + offset - bus[0])) { return fail("register mapping"); }
        uint64_t address = bus[1] + offset - bus[0];
        if (address & 3) { return fail("register mapping"); }
        if (i == Adi) {
            if (adiSlave > length || 0xf00 > length - adiSlave || length - 1 > UINT32_MAX - address) { return fail("register mapping"); }
            physicalAdi = static_cast<uint32_t>(address);
        }
        auto *memory = IOMemoryDescriptor::withPhysicalAddress(address, length, kIODirectionInOut);
        if (!memory) { return fail("register mapping"); }
        maps[i] = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!maps[i]) { return fail("register mapping"); }
    }
    write(Aon, 0x1000, adiClocks | efuseClock);
    write(Aon, 0x1004, thermalClocks);
    if ((read(Aon, 0) & (adiClocks | efuseClock)) != (adiClocks | efuseClock) ||
        (read(Aon, 4) & thermalClocks) != thermalClocks) { return fail("AON clock enable"); }
    if (!acquire(8)) { return fail("AP efuse hardware lock"); }
    uint32_t saved = read(Efuse, 0x20);
    write(Efuse, 0x28, 0x3fff);
    write(Efuse, 0x20, saved | 5U);
    IODelay(1000);
    uint32_t calibration = read(Efuse, 0x1000 + block * 4);
    write(Efuse, 0x20, saved);
    IODelay(1000);
    bool fuseValid = !(read(Efuse, 0x24) & 0x3fff);
    write(Efuse, 0x28, 0x3fff);
    release(8);
    if (!fuseValid) { return fail("AP efuse read status"); }
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t offset = calibration ? (calibration >> calibrationFields[i * 3]) & 127 : 64;
        uint32_t ratio = (calibration >> calibrationFields[i * 3 + 1]) & 127;
        int sign = (calibration >> calibrationFields[i * 3 + 2]) & 1;
        slope[i] = k * (sign ? 1000 - ratio : 1000 + ratio) / 1000;
        intercept[i] = b + (static_cast<int32_t>(offset) - 64) * 500;
        dieActive[i] = true;
        write(i, 4, 0);
        write(i, 0x18, UINT32_MAX);
        write(i, 0x10, 0x800);
        write(i, 0x34, 9);
        write(i, 0x30, 0x40);
        write(i, 0, read(i, 0) | 2U);
        uint32_t elapsed = 0;
        while ((read(i, 0) & (1U << 5)) && elapsed < 700) { IODelay(10); elapsed += 10; }
        if (read(i, 0) & (1U << 5)) { return fail(i == Cpu ? "CPU monitor ready" : "GPU monitor ready"); }
        write(i, 0, read(i, 0) | 0x11U);
    }
    uint16_t adcCalibration;
    if (!readPmicEfuse(19, adcCalibration)) { return fail("PMIC ADC calibration read"); }
    if (adcCalibration) {
        adcHigh = ((adcCalibration & 255) + 838 - 128) * 4;
        adcLow = (((adcCalibration >> 8) & 255) + 84 - 128) * 4;
    } else {
        adcLow = static_cast<int32_t>(nominalCounts[0]);
        adcHigh = static_cast<int32_t>(nominalCounts[1]);
        IOLog("SC9832EThermal: ADC uses nominal calibration (%d, %d); efuse is unprogrammed\n", adcLow, adcHigh);
    }
    if (adcLow < 0 || adcHigh > 4095 || adcLow >= adcHigh || !updateAdi(0xc08, 1U << 5, 1U << 5) ||
        !updateAdi(0xc0c, 0x60, 0x60) || !updateAdi(0xe9c, 0x100, 0x100)) { return fail("ADC calibration or PMIC clock enable"); }
    // The conversion engine must complete its first full monitor period before samples are published.
    IOSleep(1000);
    ready = true;
    return true;
}

bool SC9832EThermalHardware::readDie(unsigned region, int32_t &millicelsius)
{
    if (!ready) { return false; }
    uint32_t raw = read(region, 0x38) & 255;
    int32_t result = slope[region] * raw - intercept[region];
    if (result < -40000 || result > 150000) { return false; }
    millicelsius = result;
    return true;
}
bool SC9832EThermalHardware::readBoard(int32_t &millicelsius)
{
    if (!ready || !acquire(4)) { return false; }
    bool success = writeAdi(0x450, 0) && writeAdi(0x404, static_cast<uint16_t>(boardChannel)) && writeAdi(0x400, 0) &&
        writeAdi(0x454, 1) && writeAdi(0x400, 0xe7) && waitAdi(0x45c, 1, 1, adcTimeout);
    uint16_t samples[15] = {};
    if (success) {
        for (unsigned i = 0; i < 15; ++i) {
            if (!readAdi(0x44c, samples[i])) { success = false; break; }
            samples[i] &= 4095;
        }
    }
    bool disabled = updateAdi(0x400, 1, 0);
    release(4);
    if (!success || !disabled) { return false; }
    for (unsigned i = 1; i < 15; ++i) {
        uint16_t value = samples[i]; unsigned j = i;
        while (j && samples[j - 1] > value) { samples[j] = samples[j - 1]; --j; }
        samples[j] = value;
    }
    int32_t raw = 0;
    for (unsigned i = 3; i < 12; ++i) { raw += samples[i]; }
    raw /= 9;
    int32_t mv = 1000 + 900 * (raw - adcHigh) / (adcHigh - adcLow);
    if (mv < 0 || static_cast<uint32_t>(mv) > voltages[0] || static_cast<uint32_t>(mv) < voltages[pointCount - 1]) { return false; }
    for (unsigned i = 1; i < pointCount; ++i) {
        if (static_cast<uint32_t>(mv) < voltages[i]) { continue; }
        int64_t difference = static_cast<int64_t>(temperatures[i]) - temperatures[i - 1];
        millicelsius = temperatures[i - 1] + difference * (voltages[i - 1] - mv) / (voltages[i - 1] - voltages[i]);
        return true;
    }
    return false;
}
void SC9832EThermalHardware::shutdown()
{
    ready = false;
    for (unsigned i = 0; i < 2; ++i) {
        if (dieActive[i]) {
            write(i, 4, 0);
            write(i, 0, read(i, 0) & ~0x13U);
            dieActive[i] = false;
        }
    }
    for (unsigned i = 0; i < RegionCount; ++i) { OSSafeReleaseNULL(maps[i]); }
}
