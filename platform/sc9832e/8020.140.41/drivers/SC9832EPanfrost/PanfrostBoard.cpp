// SPDX-License-Identifier: GPL-2.0
#include "PanfrostBoard.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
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

enum Region { Aon, Pmu, Pll, GpuApb, Adi, HardwareLock, NicClock };
constexpr uint32_t adiReadCommand = 0x28, adiReadData = 0x2c, adiFifoStatus = 0x30;
constexpr uint32_t adiReadBusy = 1U << 31, adiFifoEmpty = 1U << 10;
constexpr uint32_t lockToken = 0x800, lockRelease = 0x55aa10c5;
constexpr uint32_t coreVoltage = 0xc54, writeProtect = 0xefc, unlockKey = 0x6e7f;
constexpr uint16_t voltageMask = 0x1ff;

bool property(IOService *provider, const char *name, uint32_t &value)
{
    auto *data = OSDynamicCast(OSData, provider->getProperty(name));
    if (!data || data->getLength() != sizeof(value)) { return false; }
    memcpy(&value, data->getBytesNoCopy(), sizeof(value));
    return true;
}
}

uint32_t PanfrostBoard::read(unsigned region, uint32_t offset) const
{
    uint32_t value = *reinterpret_cast<volatile uint32_t *>(maps[region]->getVirtualAddress() + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return value;
}

void PanfrostBoard::write(unsigned region, uint32_t offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(maps[region]->getVirtualAddress() + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

bool PanfrostBoard::fifoReady() const
{
    for (uint32_t elapsed = 0; elapsed < adiTimeoutUs; elapsed++) {
        if (read(Adi, adiFifoStatus) & adiFifoEmpty) { return true; }
        delayAdiMicroseconds(1);
    }
    return false;
}

bool PanfrostBoard::acquireAdi(boolean_t &interruptState) const
{
    for (uint32_t elapsed = 0; elapsed < lockTimeoutUs; elapsed++) {
        interruptState = ml_set_interrupts_enabled(FALSE);
        if (!read(HardwareLock, lockToken)) {
            __asm__ volatile("dsb sy" ::: "memory");
            return true;
        }
        ml_set_interrupts_enabled(interruptState);
        delayAdiMicroseconds(1);
    }
    return false;
}

void PanfrostBoard::releaseAdi() { write(HardwareLock, lockToken, lockRelease); }

bool PanfrostBoard::readAdi(uint32_t offset, uint16_t &value)
{
    uint32_t physical = static_cast<uint32_t>(adiPhysical + adiSlave + offset);
    if (!fifoReady()) { return false; }
    write(Adi, adiReadCommand, physical);
    for (uint32_t elapsed = 0; elapsed < adiTimeoutUs; elapsed++) {
        uint32_t data = read(Adi, adiReadData);
        if (!(data & adiReadBusy)) {
            if ((data >> 16) != ((physical & 0xffff) >> 2)) { return false; }
            value = static_cast<uint16_t>(data);
            return true;
        }
        delayAdiMicroseconds(1);
    }
    return false;
}

bool PanfrostBoard::writeAdi(uint32_t offset, uint16_t value)
{
    if (!fifoReady()) { return false; }
    write(Adi, adiSlave + offset, value);
    return fifoReady();
}

bool PanfrostBoard::requestVoltage(uint32_t microvolts)
{
    boolean_t interruptsEnabled;
    if (voltageOwned || microvolts < minimumUv ||
        microvolts - minimumUv > voltageMask * stepUv || !acquireAdi(interruptsEnabled)) { return false; }
    uint16_t value = 0;
    bool success = readAdi(coreVoltage, value);
    uint32_t target = (microvolts - minimumUv + stepUv - 1) / stepUv;
    uint32_t current = value & voltageMask;
    if (success && current < target) { success = writeAdi(writeProtect, unlockKey); }
    while (success && current < target) {
        uint32_t next = current + 1;
        success = writeAdi(coreVoltage, static_cast<uint16_t>((value & ~voltageMask) | next));
        delayAdiMicroseconds(1);
        if (success) { success = readAdi(coreVoltage, value) && (value & voltageMask) >= next; }
        current = value & voltageMask;
    }
    releaseAdi();
    ml_set_interrupts_enabled(interruptsEnabled);
    voltageOwned = success;
    return success;
}

bool PanfrostBoard::acquirePll(uint32_t frequency)
{
    if (pllOwned || frequency != 680000000) { return false; }
    // NIC_GPU is the other GPLL consumer in the SC9832E clock tree.
    if ((read(NicClock, 0x2d8) & 7) == 4) {
        IOLog("Panfrost: GPLL is in use by NIC_GPU\n");
        return false;
    }
    pllOwned = true;
    return true;
}

bool PanfrostBoard::initialize(IOService *provider)
{
    if (!provider || maps[0]) { return false; }
    uint32_t adiClockMask;
    auto *parent = provider->getParentEntry(gIODTPlane);
    auto *ranges = parent ? OSDynamicCast(OSData, parent->getProperty("ranges")) : nullptr;
    auto *regions = OSDynamicCast(OSData, provider->getProperty("platform-reg"));
    uint64_t bus[3], reg[14];
    if (!ranges || ranges->getLength() != sizeof(bus) || !regions || regions->getLength() != sizeof(reg) ||
        !property(provider, "adi-slave-offset", adiSlave) || !property(provider, "adi-timeout-us", adiTimeoutUs) ||
        !property(provider, "hwlock-timeout-us", lockTimeoutUs) ||
        !property(provider, "supply-min-microvolt", minimumUv) || !property(provider, "supply-step-microvolt", stepUv) ||
        !property(provider, "aon-adi-clock-mask", adiClockMask) || !adiClockMask ||
        !adiTimeoutUs || !lockTimeoutUs || !stepUv || stepUv > UINT32_MAX / voltageMask ||
        adiSlave > UINT32_MAX - writeProtect - sizeof(uint32_t)) { return false; }
    memcpy(bus, ranges->getBytesNoCopy(), sizeof(bus));
    memcpy(reg, regions->getBytesNoCopy(), sizeof(reg));
    const uint32_t minimum[] = {0x3000, 0x3000, 0x38, 0x18, adiSlave + writeProtect + 4, 0x804, 0x2dc};
    for (unsigned index = 0; index < 7; index++) {
        uint64_t offset = reg[index * 2], size = reg[index * 2 + 1];
        if (size < minimum[index] || size > UINT32_MAX || offset < bus[0] ||
            offset - bus[0] > bus[2] || size > bus[2] - (offset - bus[0]) ||
            bus[1] > UINT32_MAX || offset - bus[0] > UINT32_MAX - bus[1] ||
            size - 1 > UINT32_MAX - (bus[1] + offset - bus[0])) { release(); return false; }
        uint64_t physical = bus[1] + offset - bus[0];
        auto *descriptor = IOMemoryDescriptor::withPhysicalAddress(physical, size, kIODirectionInOut);
        if (!descriptor) { release(); return false; }
        maps[index] = descriptor->map(kIOMapAnywhere | kIOMapInhibitCache);
        descriptor->release();
        if (!maps[index]) { release(); return false; }
        if (index == Adi) { adiPhysical = physical; }
    }
    write(Aon, 0x1000, adiClockMask);
    if ((read(Aon, 0) & adiClockMask) != adiClockMask) { release(); return false; }
    io.context = this;
    io.read32 = [](void *context, panfrost_platform_region region, uint32_t offset) {
        return static_cast<PanfrostBoard *>(context)->read(static_cast<unsigned>(region), offset);
    };
    io.write32 = [](void *context, panfrost_platform_region region, uint32_t offset, uint32_t value) {
        static_cast<PanfrostBoard *>(context)->write(static_cast<unsigned>(region), offset, value);
    };
    io.minimum_voltage = [](void *context, uint32_t value) { return static_cast<PanfrostBoard *>(context)->requestVoltage(value); };
    // Only the GPU vote is removed; retain the shared rail voltage until a common regulator owner can lower it.
    io.release_voltage = [](void *context) { static_cast<PanfrostBoard *>(context)->voltageOwned = false; };
    io.acquire_pll = [](void *context, uint32_t value) { return static_cast<PanfrostBoard *>(context)->acquirePll(value); };
    io.release_pll = [](void *context) { static_cast<PanfrostBoard *>(context)->pllOwned = false; };
    io.delay_us = [](void *, uint32_t value) { IODelay(value); };
    return true;
}

bool PanfrostBoard::powerOn(const panfrost_platform_config &config)
{
    if (!maps[0] || powered) { return false; }
    powered = panfrost_platform_power_on(&io, &config);
    return powered;
}

void PanfrostBoard::powerOff()
{
    if (powered) { panfrost_platform_power_off(&io); powered = false; }
}

uint32_t PanfrostBoard::frequency(uint32_t reference) const
{
    return powered ? panfrost_platform_frequency(&io, reference) : 0;
}

void PanfrostBoard::release()
{
    powerOff();
    for (auto &mapping : maps) { OSSafeReleaseNULL(mapping); }
}
