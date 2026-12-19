// SPDX-License-Identifier: GPL-2.0
#ifndef SC9832E_PANFROST_BOARD_H
#define SC9832E_PANFROST_BOARD_H

#include "PanfrostPlatform.h"
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <mach/boolean.h>

class PanfrostBoard {
    IOMemoryMap *maps[7] = {};
    uint64_t adiPhysical = 0;
    uint32_t adiSlave = 0, adiTimeoutUs = 0, lockTimeoutUs = 0;
    uint32_t minimumUv = 0, stepUv = 0;
    bool pllOwned = false, voltageOwned = false, powered = false;
    uint32_t read(unsigned region, uint32_t offset) const;
    void write(unsigned region, uint32_t offset, uint32_t value);
    bool fifoReady() const;
    bool acquireAdi(boolean_t &interruptState) const;
    void releaseAdi();
    bool readAdi(uint32_t offset, uint16_t &value);
    bool writeAdi(uint32_t offset, uint16_t value);
    bool requestVoltage(uint32_t microvolts);
    bool acquirePll(uint32_t frequency);
    panfrost_platform_io io = {};

public:
    bool initialize(IOService *provider);
    bool powerOn(const panfrost_platform_config &config);
    void powerOff();
    uint32_t frequency(uint32_t reference) const;
    void release();
};
#endif
