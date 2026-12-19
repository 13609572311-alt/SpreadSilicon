// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <IOKit/IOLib.h>
#include <arm/machine_routines.h>
#include <kern/kern_types.h>

extern "C" int cpu_number(void);
extern "C" processor_t cpu_to_processor(int);
extern "C" processor_t thread_bind(processor_t);
extern "C" wait_result_t thread_block(thread_continue_t);

// Banked Trusty interrupts are armed only on the boot CPU.
class BootCpuBinding {
    processor_t previous;

public:
    BootCpuBinding() : previous(thread_bind(cpu_to_processor(ml_get_boot_cpu_number())))
    {
        if (cpu_number() != ml_get_boot_cpu_number()) { thread_block(THREAD_CONTINUE_NULL); }
    }

    ~BootCpuBinding() { thread_bind(previous); }
};

class TrustySmc {
public:
    using WaitForIdle = IOReturn (*)(void *context, UInt32 timeoutMilliseconds);
    using Prepare = void (*)(void *context);

    bool initialize();
    void destroy();
    void setPrepare(Prepare prepare, void *context);
    void disable();
    IOReturn negotiate(UInt32 &version);
    IOReturn nextIrq(UInt32 minimum, bool perCpu, SInt32 &result);
    IOReturn call(UInt32 number, UInt32 arg0, UInt32 arg1, UInt32 arg2,
                  UInt32 timeoutMilliseconds, WaitForIdle waitForIdle,
                  void *context, SInt32 &result);
    IOReturn nop(UInt32 arg0, UInt32 arg1, UInt32 arg2,
                 UInt32 timeoutMilliseconds, SInt32 &result);

private:
    IOReturn execute(UInt32 number, UInt32 arg0, UInt32 arg1, UInt32 arg2,
                     UInt64 deadline, bool &pending, SInt32 &result);
    IOLock *serialLock = nullptr;
    IOLock *stateLock = nullptr;
    IOSimpleLock *prepareLock = nullptr;
    bool failed = false;
    Prepare prepareHook = nullptr;
    void *prepareContext = nullptr;
};
