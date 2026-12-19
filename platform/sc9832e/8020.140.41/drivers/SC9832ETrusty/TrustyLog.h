// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "TrustySmc.h"
#include <IOKit/IOBufferMemoryDescriptor.h>

class TrustyLog {
public:
    IOReturn initialize(TrustySmc &controller, UInt32 timeoutMilliseconds,
                        TrustySmc::WaitForIdle waitForIdle, void *context);
    void dump();
    IOReturn shutdown(UInt32 timeoutMilliseconds);

private:
    void releaseMemory();
    TrustySmc *smc = nullptr;
    TrustySmc::WaitForIdle waitForIdle = nullptr;
    void *idleContext = nullptr;
    IOBufferMemoryDescriptor *memory = nullptr;
    UInt8 *bytes = nullptr;
    UInt64 physical = 0;
    UInt32 readOffset = 0;
    bool exposed = false;
    bool registered = false;
};
