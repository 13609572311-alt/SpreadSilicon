// SPDX-License-Identifier: GPL-2.0
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <mach/boolean.h>

class SC9832EThermalHardware {
    enum Region { Cpu, Gpu, Aon, Efuse, Adi, HardwareLock, RegionCount };
    IOMemoryMap *maps[RegionCount] = {};
    uint32_t physicalAdi = 0, adiSlave = 0, adiTimeout = 0, lockTimeout = 0;
    uint32_t efuseTimeout = 0, adcTimeout = 0, boardChannel = 0;
    int32_t slope[2] = {}, intercept[2] = {};
    uint32_t calibrationFields[6] = {};
    int32_t adcLow = 0, adcHigh = 0;
    uint32_t voltages[32] = {}, pointCount = 0;
    int32_t temperatures[32] = {};
    bool ready = false;
    bool dieActive[2] = {};
    uint32_t read(unsigned, uint32_t) const;
    void write(unsigned, uint32_t, uint32_t);
    bool acquire(unsigned, boolean_t *interruptState = nullptr);
    void release(unsigned);
    bool readAdi(uint32_t, uint16_t &);
    bool readAdiLocked(uint32_t, uint16_t &);
    bool writeAdiLocked(uint32_t, uint16_t);
    bool writeAdi(uint32_t, uint16_t);
    bool updateAdi(uint32_t, uint16_t, uint16_t);
    bool waitAdi(uint32_t, uint16_t, uint16_t, uint32_t);
    bool readPmicEfuse(unsigned, uint16_t &);
    bool readDie(unsigned, int32_t &);
public:
    // The caller serializes initialization, sampling and shutdown.
    bool initialize(IOService *);
    bool readCpu(int32_t &millicelsius) { return readDie(Cpu, millicelsius); }
    bool readGpu(int32_t &millicelsius) { return readDie(Gpu, millicelsius); }
    bool readBoard(int32_t &millicelsius);
    void shutdown();
};
