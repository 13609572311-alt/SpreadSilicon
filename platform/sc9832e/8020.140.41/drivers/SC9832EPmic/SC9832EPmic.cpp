// SPDX-License-Identifier: GPL-2.0
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <arm/machine_routines.h>

extern "C" void console_write_unbuffered(char);

namespace {
constexpr UInt32 kRtcModuleEnable = 0xc08;
constexpr UInt32 kRtcClockEnable = 0xc10;
constexpr UInt16 kRtcEnable = 1U << 1;
constexpr UInt32 kRtcSecond = 0x00;
constexpr UInt32 kRtcMinute = 0x04;
constexpr UInt32 kRtcHour = 0x08;
constexpr UInt32 kRtcDay = 0x0c;
constexpr UInt32 kRtcCounterUpdate = 0x10;
constexpr UInt32 kRtcInterruptEnable = 0x30;
constexpr UInt32 kRtcInterruptRaw = 0x34;
constexpr UInt32 kRtcInterruptClear = 0x38;
constexpr UInt32 kRtcSpgValue = 0x50;
constexpr UInt32 kRtcSpgUpdate = 0x54;
constexpr UInt16 kRtcInterruptMask = 0xffffU & ~((1U << 5) | (1U << 7));
constexpr UInt16 kRtcCounterAck = 0x0f00;
constexpr UInt16 kRtcSpgAck = 1U << 7;
constexpr UInt16 kRtcPowerdownReset = 1U << 9;
constexpr UInt16 kRtcSecondMask = 0x3f;
constexpr UInt16 kRtcMinuteMask = 0x3f;
constexpr UInt16 kRtcHourMask = 0x1f;
constexpr UInt32 kSecondsPerMinute = 60;
constexpr UInt32 kSecondsPerHour = 60 * kSecondsPerMinute;
constexpr UInt32 kSecondsPerDay = 24 * kSecondsPerHour;
constexpr clock_sec_t kRtcLastUnixSecond = 0x7f000000;
constexpr unsigned kRtcReadAttempts = 10;
constexpr unsigned kRtcAckAttempts = 150;
constexpr unsigned kRtcAckIntervalMs = 20;
constexpr UInt16 kWatchdogLoadBusy = 1U << 4;
constexpr UInt32 kWatchdogLoadTimeoutUs = 10000;
}

static void delayMicroseconds(UInt32 delay) {
    UInt64 deadline;
    clock_interval_to_deadline(delay, kMicrosecondScale, &deadline);
    while (mach_absolute_time() < deadline) { __asm__ volatile("yield"); }
}

class SC9832EPmic : public IOService {
    OSDeclareDefaultStructors(SC9832EPmic)
    IOMemoryMap *maps[3] = {};
    UInt32 adiBase = 0, slaveOffset = 0, fifoRetries = 0, adiReadRetries = 0, lockTimeout = 0;
    UInt32 efuseOffset = 0, efuseTimeout = 0, watchdogOffset = 0, resetTicks = 0;
    UInt32 rtcOffset = 0, rtcEpoch = 0;
    IOLock *efuseLock = nullptr, *regmapLock = nullptr, *rtcLock = nullptr;
    UInt32 read(unsigned region, UInt32 offset) const {
        UInt32 value = *reinterpret_cast<volatile UInt32 *>(maps[region]->getVirtualAddress() + offset);
        __asm__ volatile("dmb sy" ::: "memory");
        return value;
    }
    void write(unsigned region, UInt32 offset, UInt32 value) {
        *reinterpret_cast<volatile UInt32 *>(maps[region]->getVirtualAddress() + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool acquire(unsigned index, boolean_t *interruptState = nullptr) {
        UInt64 deadline;
        clock_interval_to_deadline(lockTimeout, kMicrosecondScale, &deadline);
        do {
            boolean_t enabled = interruptState ? ml_set_interrupts_enabled(FALSE) : FALSE;
            if (!read(2, 0x800 + index * 4)) {
                if (interruptState) { *interruptState = enabled; }
                return true;
            }
            if (interruptState) { ml_set_interrupts_enabled(enabled); }
            __asm__ volatile("yield");
        } while (mach_absolute_time() < deadline);
        return false;
    }
    void release(unsigned index) {
        __asm__ volatile("dmb sy" ::: "memory");
        write(2, 0x800 + index * 4, 0x55aa10c5);
    }
    bool fifoEmpty() {
        UInt32 retries = fifoRetries;
        while (!(read(0, 0x30) & (1U << 10)) && --retries) { delayMicroseconds(1); }
        return retries != 0;
    }
    bool readLocked(UInt32 offset, UInt16 &value) {
        if (!fifoEmpty()) { return false; }
        UInt32 address = adiBase + slaveOffset + offset;
        write(0, 0x28, address);
        for (UInt32 retries = 0; retries < adiReadRetries; ++retries) {
            UInt32 data = read(0, 0x2c);
            if (!(data & (1U << 31))) {
                if ((data >> 16) != ((address & 0xffff) >> 2)) { return false; }
                value = static_cast<UInt16>(data);
                return true;
            }
            delayMicroseconds(1);
        }
        return false;
    }
    bool writeLocked(UInt32 offset, UInt16 value) {
        if (!fifoEmpty()) { return false; }
        write(0, slaveOffset + offset, value);
        return fifoEmpty();
    }
    bool updateLocked(UInt32 offset, UInt16 mask, UInt16 bits) {
        UInt16 value;
        return readLocked(offset, value) && writeLocked(offset, (value & ~mask) | bits);
    }
    IOReturn readRegister(UInt32 offset, UInt16 &value) {
        boolean_t enabled;
        if (!acquire(0, &enabled)) {
            if (ml_get_interrupts_enabled()) {
                IOLog("SC9832EPmic: ADI lock timeout reading offset=0x%x\n", static_cast<unsigned>(offset));
            }
            return kIOReturnTimeout;
        }
        bool success = readLocked(offset & 0xfff, value);
        release(0);
        ml_set_interrupts_enabled(enabled);
        if (!success && ml_get_interrupts_enabled()) {
            IOLog("SC9832EPmic: ADI read failed offset=0x%x\n", static_cast<unsigned>(offset));
        }
        return success ? kIOReturnSuccess : kIOReturnIOError;
    }
    IOReturn writeRegister(UInt32 offset, UInt16 value) {
        boolean_t enabled;
        if (!acquire(0, &enabled)) {
            if (ml_get_interrupts_enabled()) {
                IOLog("SC9832EPmic: ADI lock timeout writing offset=0x%x\n", static_cast<unsigned>(offset));
            }
            return kIOReturnTimeout;
        }
        bool success = writeLocked(offset & 0xfff, value);
        release(0);
        ml_set_interrupts_enabled(enabled);
        if (!success && ml_get_interrupts_enabled()) {
            IOLog("SC9832EPmic: ADI FIFO timeout writing offset=0x%x\n", static_cast<unsigned>(offset));
        }
        return success ? kIOReturnSuccess : kIOReturnIOError;
    }
    IOReturn setRegister(UInt32 offset, UInt16 mask, UInt16 bits) {
        boolean_t enabled;
        if (!acquire(0, &enabled)) { return kIOReturnTimeout; }
        bool success = updateLocked(offset & 0xfff, mask, bits);
        release(0);
        ml_set_interrupts_enabled(enabled);
        return success ? kIOReturnSuccess : kIOReturnIOError;
    }
    IOReturn access(UInt32 offset, UInt16 &value, const UInt16 *bits) {
        IOLockLock(regmapLock);
        IOReturn result;
        if (bits) {
            boolean_t enabled;
            result = kIOReturnTimeout;
            if (acquire(0, &enabled)) {
                UInt16 current;
                result = kIOReturnIOError;
                offset &= 0xfff;
                if (readLocked(offset, current)) {
                    UInt16 updated = (current & ~value) | (*bits & value);
                    if (updated == current || writeLocked(offset, updated)) { result = kIOReturnSuccess; }
                }
                release(0);
                ml_set_interrupts_enabled(enabled);
            }
        } else {
            result = readRegister(offset, value);
        }
        IOLockUnlock(regmapLock);
        return result;
    }
    IOReturn writeValue(UInt32 offset, UInt16 value) {
        IOLockLock(regmapLock);
        IOReturn result = writeRegister(offset, value);
        IOLockUnlock(regmapLock);
        return result;
    }
    IOReturn readRtcCounter(UInt64 &elapsed) {
        for (unsigned attempt = 0; attempt < kRtcReadAttempts; ++attempt) {
            UInt16 second, minute, hour, day, nextSecond;
            IOReturn result = readRegister(rtcOffset + kRtcSecond, second);
            if (result == kIOReturnSuccess) { result = readRegister(rtcOffset + kRtcMinute, minute); }
            if (result == kIOReturnSuccess) { result = readRegister(rtcOffset + kRtcHour, hour); }
            if (result == kIOReturnSuccess) { result = readRegister(rtcOffset + kRtcDay, day); }
            if (result == kIOReturnSuccess) { result = readRegister(rtcOffset + kRtcSecond, nextSecond); }
            if (result != kIOReturnSuccess) { return result; }
            // A seconds rollover can leave a mixed snapshot of the higher counters.
            if ((second & kRtcSecondMask) != (nextSecond & kRtcSecondMask)) { continue; }
            elapsed = static_cast<UInt64>(day) * kSecondsPerDay + (hour & kRtcHourMask) * kSecondsPerHour +
                      (minute & kRtcMinuteMask) * kSecondsPerMinute + (second & kRtcSecondMask);
            return kIOReturnSuccess;
        }
        return kIOReturnTimeout;
    }
    IOReturn waitRtcAck(UInt16 mask) {
        for (unsigned attempt = 0; attempt < kRtcAckAttempts; ++attempt) {
            UInt16 status;
            IOReturn result = readRegister(rtcOffset + kRtcInterruptRaw, status);
            if (result != kIOReturnSuccess) { return result; }
            if ((status & mask) == mask) { return kIOReturnSuccess; }
            IOSleep(kRtcAckIntervalMs);
        }
        return kIOReturnTimeout;
    }
    IOReturn writeRtcCounter(UInt32 elapsed) {
        IOReturn result = writeRegister(rtcOffset + kRtcInterruptClear, kRtcCounterAck);
        UInt32 update = rtcOffset + kRtcCounterUpdate;
        if (result == kIOReturnSuccess) { result = writeRegister(update + kRtcSecond, elapsed % kSecondsPerMinute); }
        if (result == kIOReturnSuccess) { result = writeRegister(update + kRtcMinute, elapsed / kSecondsPerMinute % 60); }
        if (result == kIOReturnSuccess) { result = writeRegister(update + kRtcHour, elapsed / kSecondsPerHour % 24); }
        if (result == kIOReturnSuccess) { result = writeRegister(update + kRtcDay, elapsed / kSecondsPerDay); }
        if (result == kIOReturnSuccess) { result = waitRtcAck(kRtcCounterAck); }
        IOReturn cleared = writeRegister(rtcOffset + kRtcInterruptClear, kRtcCounterAck);
        return result == kIOReturnSuccess ? cleared : result;
    }
    IOReturn initializeRtc() {
        IOReturn result = setRegister(kRtcModuleEnable, kRtcEnable, kRtcEnable);
        if (result == kIOReturnSuccess) { result = setRegister(kRtcClockEnable, kRtcEnable, kRtcEnable); }
        if (result == kIOReturnSuccess) { result = writeRegister(rtcOffset + kRtcInterruptEnable, 0); }
        if (result == kIOReturnSuccess) { result = writeRegister(rtcOffset + kRtcInterruptClear, kRtcInterruptMask); }
        UInt16 spg;
        if (result == kIOReturnSuccess) { result = readRegister(rtcOffset + kRtcSpgValue, spg); }
        if (result != kIOReturnSuccess) { return result; }
        if (spg & kRtcPowerdownReset) {
            UInt64 elapsed;
            result = readRtcCounter(elapsed);
            if (result != kIOReturnSuccess || elapsed + rtcEpoch <= kRtcLastUnixSecond) { return result; }
        }

        result = writeRtcCounter(0);
        if (result != kIOReturnSuccess) { return result; }
        result = writeRegister(rtcOffset + kRtcInterruptClear, kRtcSpgAck);
        if (result == kIOReturnSuccess) { result = writeRegister(rtcOffset + kRtcSpgUpdate, spg | kRtcPowerdownReset); }
        if (result == kIOReturnSuccess) { result = waitRtcAck(kRtcSpgAck); }
        IOReturn cleared = writeRegister(rtcOffset + kRtcInterruptClear, kRtcSpgAck);
        return result == kIOReturnSuccess ? cleared : result;
    }
    static IOReturn readRtcTime(void *context, clock_sec_t &seconds) {
        auto *device = static_cast<SC9832EPmic *>(context);
        IOLockLock(device->rtcLock);
        UInt64 elapsed;
        IOReturn result = device->readRtcCounter(elapsed);
        IOLockUnlock(device->rtcLock);
        if (result == kIOReturnSuccess) {
            UInt64 timestamp = elapsed + device->rtcEpoch;
            seconds = timestamp <= kRtcLastUnixSecond ? static_cast<clock_sec_t>(timestamp) : device->rtcEpoch;
        }
        return result;
    }
    static IOReturn writeRtcTime(void *context, clock_sec_t seconds) {
        auto *device = static_cast<SC9832EPmic *>(context);
        if (seconds < device->rtcEpoch || seconds > kRtcLastUnixSecond) { return kIOReturnBadArgument; }
        // Acknowledgement sleeps must leave the shared ADI register map available.
        IOLockLock(device->rtcLock);
        IOReturn result = device->writeRtcCounter(seconds - device->rtcEpoch);
        IOLockUnlock(device->rtcLock);
        return result;
    }
    IOReturn efuse(unsigned block, UInt16 &value) {
        IOLockLock(efuseLock);
        bool acquired = acquire(12);
        UInt16 mask = 1U << 6, bits = mask;
        IOReturn result = acquired ? access(0xc08, mask, &bits) : kIOReturnTimeout;
        auto waitReady = [this](UInt16 flag) -> IOReturn {
            delayMicroseconds(2000);
            UInt64 deadline;
            clock_interval_to_deadline(efuseTimeout, kMicrosecondScale, &deadline);
            for (;;) {
                UInt16 status;
                IOReturn accessResult = access(efuseOffset + 0x14, status, nullptr);
                if (accessResult != kIOReturnSuccess) { return accessResult; }
                if (status & flag) { return kIOReturnSuccess; }
                if (mach_absolute_time() > deadline) { return kIOReturnTimeout; }
                __asm__ volatile("yield");
            }
        };
        if (result == kIOReturnSuccess) { result = waitReady(1U << 2); }
        if (result == kIOReturnSuccess) {
            result = writeValue(efuseOffset + 0x0c, static_cast<UInt16>(block & 0x1f));
            UInt16 startMask = 2, startBits = 2;
            if (result == kIOReturnSuccess) { result = access(efuseOffset + 0x10, startMask, &startBits); }
        }
        if (result == kIOReturnSuccess) { result = waitReady(1U << 4); }
        if (result == kIOReturnSuccess) { result = access(efuseOffset + 4, value, nullptr); }
        if (result == kIOReturnSuccess) {
            UInt16 clearMask = 4, clearBits = 4;
            result = access(efuseOffset + 0x10, clearMask, &clearBits);
        }
        if (acquired) {
            bits = 0;
            IOReturn powerResult = access(0xc08, mask, &bits);
            if (result == kIOReturnSuccess) { result = powerResult; }
            release(12);
        }
        IOLockUnlock(efuseLock);
        return result;
    }
    static int haltRestart(void *context, unsigned type) {
        auto *device = static_cast<SC9832EPmic *>(context);
        boolean_t enabled = ml_set_interrupts_enabled(FALSE);
        IOReturn result;
        if (type == kPEHaltCPU || type == kPEUPSDelayHaltCPU) {
            result = device->writeRegister(0xefc, 0x6e7f);
            IOReturn firstFailure = result;
            if (result == kIOReturnSuccess) {
                UInt16 status;
                do { result = device->readRegister(0xefc, status); } while (result == kIOReturnSuccess && !(status & 0x8000));
            }
            if (firstFailure == kIOReturnSuccess && result != kIOReturnSuccess) { firstFailure = result; }
            IOReturn next = device->setRegister(0xd98, 4, 0);
            if (firstFailure == kIOReturnSuccess && next != kIOReturnSuccess) { firstFailure = next; }
            next = device->writeRegister(0xc20, 1);
            if (firstFailure == kIOReturnSuccess && next != kIOReturnSuccess) { firstFailure = next; }
            result = firstFailure;
        } else {
            bool panicRestart = type == kPEPanicRestartCPU || type == kPEPanicRestartCPUNoCallouts;
            UInt32 ticks = device->resetTicks;
            UInt32 base = device->watchdogOffset;
            result = device->writeRegister(0xed8, panicRestart ? 0x80 : 0x40);
            auto record = [&result](IOReturn next) { if (result == kIOReturnSuccess) { result = next; } };
            record(device->setRegister(0xc08, 4, 4));
            record(device->setRegister(0xc10, 4, 4));
            record(device->writeRegister(base + 0x20, 0xe551));
            record(device->setRegister(base + 8, 4, 4));
            record(device->writeRegister(base + 4, static_cast<UInt16>(ticks >> 16)));
            record(device->writeRegister(base, static_cast<UInt16>(ticks)));
            if (result == kIOReturnSuccess) {
                UInt64 deadline;
                clock_interval_to_deadline(kWatchdogLoadTimeoutUs, kMicrosecondScale, &deadline);
                for (;;) {
                    UInt16 status;
                    result = device->readRegister(base + 0x10, status);
                    if (result != kIOReturnSuccess || !(status & kWatchdogLoadBusy)) { break; }
                    if (mach_absolute_time() >= deadline) { result = kIOReturnTimeout; break; }
                    delayMicroseconds(1);
                }
            }
            if (result == kIOReturnSuccess) { result = device->writeRegister(base + 0x0c, 1); }
            if (result == kIOReturnSuccess) { result = device->setRegister(base + 8, 0xa, 0xa); }
            record(device->writeRegister(base + 0x20, static_cast<UInt16>(~0xe551)));
        }
        if (result != kIOReturnSuccess) {
            for (const char *message = "SC9832EPmic: halt/restart failed\n"; *message; ++message) {
                console_write_unbuffered(*message);
            }
            ml_set_interrupts_enabled(enabled);
            return result;
        }
        for (;;) { __asm__ volatile("wfi"); }
    }
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) { return false; }
        auto cell = [provider](const char *name, UInt32 &value) {
            auto *data = OSDynamicCast(OSData, provider->getProperty(name));
            if (!data || data->getLength() != sizeof(value)) { return false; }
            memcpy(&value, data->getBytesNoCopy(), sizeof(value));
            return true;
        };
        UInt32 clockMask;
        if (!cell("adi-slave-offset", slaveOffset) || !cell("adi-fifo-retries", fifoRetries) ||
            !cell("adi-read-retries", adiReadRetries) ||
            !cell("hwlock-timeout-us", lockTimeout) || !cell("efuse-offset", efuseOffset) ||
            !cell("efuse-timeout-us", efuseTimeout) || !cell("watchdog-offset", watchdogOffset) ||
            !cell("restart-watchdog-ticks", resetTicks) || !cell("aon-adi-clock-mask", clockMask) ||
            !cell("rtc-offset", rtcOffset) || !cell("rtc-epoch", rtcEpoch)) { return false; }
        auto *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
        auto *parent = provider->getParentEntry(gIODTPlane);
        auto *ranges = OSDynamicCast(OSData, parent->getProperty("ranges"));
        UInt64 regions[3][2], bus[3];
        if (!reg || reg->getLength() != sizeof(regions) || !ranges || ranges->getLength() != sizeof(bus)) { return false; }
        memcpy(regions, reg->getBytesNoCopy(), sizeof(regions));
        memcpy(bus, ranges->getBytesNoCopy(), sizeof(bus));
        for (unsigned i = 0; i < 3; ++i) {
            UInt64 physical = regions[i][0] - bus[0] + bus[1];
            if (i == 0) { adiBase = physical; }
            auto *memory = IOMemoryDescriptor::withPhysicalAddress(physical, regions[i][1], kIODirectionInOut);
            if (!memory) { return false; }
            maps[i] = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
            memory->release();
            if (!maps[i]) { return false; }
        }
        write(1, 0x1000, clockMask);
        efuseLock = IOLockAlloc();
        regmapLock = IOLockAlloc();
        rtcLock = IOLockAlloc();
        if (!efuseLock || !regmapLock || !rtcLock) { return false; }
        auto *function = OSSymbol::withCString("SC9832EPmicRegisterPower");
        if (!function) { return false; }
        using PowerAction = int (*)(void *, unsigned);
        PowerAction action = haltRestart;
        IOReturn result = getPlatform()->callPlatformFunction(function, false, this, &action, nullptr, nullptr);
        function->release();
        if (result != kIOReturnSuccess) { return false; }
        result = initializeRtc();
        if (result == kIOReturnSuccess) {
            function = OSSymbol::withCString("SC9832EPmicRegisterRTC");
            if (function) {
                auto read = &readRtcTime;
                auto write = &writeRtcTime;
                result = getPlatform()->callPlatformFunction(function, false, this, &read, &write, nullptr);
                function->release();
            } else {
                result = kIOReturnNoMemory;
            }
        }
        registerService();
        if (result == kIOReturnSuccess) { publishResource("IORTC", this); }
        else { IOLog("SC9832EPmic: RTC initialization failed: 0x%x\n", result); }
        IOLog("SC9832EPmic: SC2721 ready\n");
        return true;
    }
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *offset, void *value, void *bits, void *unused) override {
        if (name->isEqualTo("SC9832EPmicRead")) { return access(*static_cast<UInt32 *>(offset), *static_cast<UInt16 *>(value), nullptr); }
        if (name->isEqualTo("SC9832EPmicUpdate")) { return access(*static_cast<UInt32 *>(offset), *static_cast<UInt16 *>(value), static_cast<UInt16 *>(bits)); }
        if (name->isEqualTo("SC9832EPmicWrite")) {
            return writeValue(*static_cast<UInt32 *>(offset), *static_cast<UInt16 *>(value));
        }
        if (name->isEqualTo("SC9832EPmicEfuse")) { return efuse(*static_cast<UInt32 *>(offset), *static_cast<UInt16 *>(value)); }
        return IOService::callPlatformFunction(name, wait, offset, value, bits, unused);
    }
    void free() override {
        for (auto *mapping : maps) { OSSafeReleaseNULL(mapping); }
        if (efuseLock) { IOLockFree(efuseLock); }
        if (regmapLock) { IOLockFree(regmapLock); }
        if (rtcLock) { IOLockFree(rtcLock); }
        IOService::free();
    }
};
OSDefineMetaClassAndStructors(SC9832EPmic, IOService)
