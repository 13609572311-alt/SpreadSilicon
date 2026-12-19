// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>

class IOAcceleratorES : public IOService {
    OSDeclareAbstractStructors(IOAcceleratorES)
};

static_assert(sizeof(IOAcceleratorES) == 0x58, "IOAcceleratorES ARMv7k ABI");
