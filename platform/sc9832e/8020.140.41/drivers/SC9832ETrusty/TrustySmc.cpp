// SPDX-License-Identifier: GPL-2.0-only
#include "TrustySmc.h"
#include <kern/clock.h>

namespace {
constexpr UInt32 fastCall = 0x80000000U;
constexpr UInt32 smc64 = 0x40000000U;
constexpr UInt32 restartLast = 0x3c000000U;
constexpr UInt32 restartFiq = 0x3c000002U;
constexpr UInt32 normalNop = 0x3c000003U;
constexpr UInt32 apiVersion = 0xbc00000bU;
constexpr UInt32 getNextIrq = 0xbc000003U;
constexpr UInt32 highestVersion = 3;
constexpr SInt32 undefinedSmc = -1;
constexpr SInt32 interrupted = -3;
constexpr SInt32 busy = -5;
constexpr SInt32 securePanic = -11;
constexpr SInt32 fiqInterrupted = -12;
constexpr SInt32 cpuIdle = -13;
constexpr SInt32 nopInterrupted = -14;
constexpr SInt32 nopDone = -15;
UInt32 globalFailure = 0;

SInt32 smc(UInt32 number, UInt32 arg0, UInt32 arg1, UInt32 arg2)
{
    register UInt32 r0 __asm__("r0") = number;
    register UInt32 r1 __asm__("r1") = arg0;
    register UInt32 r2 __asm__("r2") = arg1;
    register UInt32 r3 __asm__("r3") = arg2;
    __asm__ volatile(".arch_extension sec\n\tsmc #0"
                     : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
                     : : "r12", "cc", "memory");
    return static_cast<SInt32>(r0);
}

bool expired(UInt64 deadline)
{
    UInt64 now;
    clock_get_uptime(&now);
    return now >= deadline;
}
}

bool TrustySmc::initialize()
{
    serialLock = IOLockAlloc();
    stateLock = IOLockAlloc();
    prepareLock = IOSimpleLockAlloc();
    if (!serialLock || !stateLock || !prepareLock) {
        destroy();
        return false;
    }
    return true;
}

void TrustySmc::destroy()
{
    if (serialLock) { IOLockFree(serialLock); serialLock = nullptr; }
    if (stateLock) { IOLockFree(stateLock); stateLock = nullptr; }
    if (prepareLock) { IOSimpleLockFree(prepareLock); prepareLock = nullptr; }
}

void TrustySmc::setPrepare(Prepare prepare, void *context)
{
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(prepareLock);
    prepareHook = prepare;
    prepareContext = context;
    IOSimpleLockUnlockEnableInterrupt(prepareLock, state);
}

void TrustySmc::disable()
{
    __atomic_store_n(&globalFailure, 1U, __ATOMIC_RELEASE);
    if (stateLock) {
        IOLockLock(stateLock);
        failed = true;
        IOLockUnlock(stateLock);
    }
}

IOReturn TrustySmc::negotiate(UInt32 &version)
{
    BootCpuBinding binding;
    IOLockLock(serialLock);
    IOLockLock(stateLock);
    bool unavailable = failed || __atomic_load_n(&globalFailure, __ATOMIC_ACQUIRE);
    IOLockUnlock(stateLock);
    if (unavailable) { IOLockUnlock(serialLock); return kIOReturnOffline; }
    SInt32 answer = smc(apiVersion, highestVersion, 0, 0);
    if (answer == securePanic) { disable(); }
    IOLockUnlock(serialLock);
    if (answer == undefinedSmc) { version = 0; return kIOReturnSuccess; }
    if (answer == securePanic) { return kIOReturnOffline; }
    if (answer < 0 || static_cast<UInt32>(answer) > highestVersion) { return kIOReturnUnsupported; }
    version = static_cast<UInt32>(answer);
    return kIOReturnSuccess;
}

IOReturn TrustySmc::nextIrq(UInt32 minimum, bool perCpu, SInt32 &result)
{
    BootCpuBinding binding;
    IOLockLock(serialLock);
    IOLockLock(stateLock);
    bool unavailable = failed || __atomic_load_n(&globalFailure, __ATOMIC_ACQUIRE);
    IOLockUnlock(stateLock);
    if (unavailable) { IOLockUnlock(serialLock); return kIOReturnOffline; }
    result = smc(getNextIrq, minimum, perCpu ? 1 : 0, 0);
    if (result == securePanic) { disable(); }
    IOLockUnlock(serialLock);
    return result == securePanic ? kIOReturnOffline : kIOReturnSuccess;
}

IOReturn TrustySmc::execute(UInt32 number, UInt32 arg0, UInt32 arg1, UInt32 arg2,
                            UInt64 deadline, bool &pending, SInt32 &result)
{
    UInt32 delay = 1;
    for (;;) {
        // FIQ restart must execute on the CPU that entered the secure monitor.
        bool interruptsEnabled = ml_set_interrupts_enabled(false);
        IOSimpleLockLock(prepareLock);
        if (prepareHook) { prepareHook(prepareContext); }
        IOSimpleLockUnlock(prepareLock);
        result = smc(number, arg0, arg1, arg2);
        bool wasPending = pending;
        while (result == fiqInterrupted) {
            pending = true;
            if (expired(deadline)) {
                ml_set_interrupts_enabled(interruptsEnabled);
                return kIOReturnTimeout;
            }
            result = smc(restartFiq, 0, 0, 0);
        }
        pending = wasPending;
        ml_set_interrupts_enabled(interruptsEnabled);
        if (result != busy) { return kIOReturnSuccess; }
        if (expired(deadline)) { return kIOReturnTimeout; }
        IOSleep(delay);
        if (delay < 128) { delay *= 2; }
    }
}

IOReturn TrustySmc::call(UInt32 number, UInt32 arg0, UInt32 arg1, UInt32 arg2,
                        UInt32 timeoutMilliseconds, WaitForIdle waitForIdle,
                        void *context, SInt32 &result)
{
    result = 0;
    if (number & (fastCall | smc64)) {
        return kIOReturnBadArgument;
    }
    BootCpuBinding binding;
    UInt64 deadline;
    clock_interval_to_deadline(timeoutMilliseconds, kMillisecondScale, &deadline);
    IOLockLock(serialLock);
    IOLockLock(stateLock);
    bool unavailable = failed || __atomic_load_n(&globalFailure, __ATOMIC_ACQUIRE);
    IOLockUnlock(stateLock);
    if (unavailable) { IOLockUnlock(serialLock); return kIOReturnOffline; }
    bool pending = false;
    IOReturn status = execute(number, arg0, arg1, arg2, deadline, pending, result);
    while (status == kIOReturnSuccess && (result == interrupted || result == cpuIdle)) {
        pending = true;
        if (expired(deadline)) { status = kIOReturnTimeout; break; }
        if (result == cpuIdle) {
            if (!waitForIdle) { status = kIOReturnNotReady; break; }
            UInt64 now, remainingNanoseconds;
            clock_get_uptime(&now);
            if (now >= deadline) { status = kIOReturnTimeout; break; }
            absolutetime_to_nanoseconds(deadline - now, &remainingNanoseconds);
            UInt64 remainingMilliseconds = (remainingNanoseconds + 999999) / 1000000;
            status = waitForIdle(context, static_cast<UInt32>(remainingMilliseconds));
            if (status != kIOReturnSuccess) { break; }
            if (expired(deadline)) { status = kIOReturnTimeout; break; }
        }
        status = execute(restartLast, 0, 0, 0, deadline, pending, result);
    }
    if (result == securePanic || (status != kIOReturnSuccess && pending)) {
        disable();
    }
    IOLockUnlock(serialLock);
    return status;
}

IOReturn TrustySmc::nop(UInt32 arg0, UInt32 arg1, UInt32 arg2,
                       UInt32 timeoutMilliseconds, SInt32 &result)
{
    BootCpuBinding binding;
    IOLockLock(stateLock);
    bool unavailable = failed || __atomic_load_n(&globalFailure, __ATOMIC_ACQUIRE);
    IOLockUnlock(stateLock);
    if (unavailable) { return kIOReturnOffline; }
    UInt64 deadline;
    clock_interval_to_deadline(timeoutMilliseconds, kMillisecondScale, &deadline);
    bool pending = false;
    IOReturn status;
    do {
        status = execute(normalNop, arg0, arg1, arg2, deadline, pending, result);
        arg0 = arg1 = arg2 = 0;
        if (status == kIOReturnSuccess && result == nopInterrupted && expired(deadline)) {
            status = kIOReturnTimeout;
        }
    } while (status == kIOReturnSuccess && result == nopInterrupted);
    if (result == securePanic || (status != kIOReturnSuccess && pending)) {
        disable();
    }
    if (status != kIOReturnSuccess) { return status; }
    if (result == nopDone) { return kIOReturnSuccess; }
    IOLog("SC9832ETrusty: NOP failed result=%d\n", static_cast<int>(result));
    return kIOReturnError;
}
