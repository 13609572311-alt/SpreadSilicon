// SPDX-License-Identifier: GPL-2.0
#pragma once
#include "PanfrostBuffers.h"
#include <libkern/c++/OSObject.h>

class IOGraphicsAccelerator2;
class IOAccelMemory;
class IOAccelMemoryMap;
class PanfrostTask;

class IOAccelTask : public OSObject {
    OSDeclareAbstractStructors(IOAccelTask)
    uint8_t storage[0x1d8];
public:
    void release() const override;
    void free() override;
    virtual bool init(IOGraphicsAccelerator2 *, unsigned, OSObject **);
    virtual bool freeToAllocGPUAddress(IOAccelMemoryMap *);
    virtual void purgeMappings();
    virtual void purgeNonvolatileMappings();
    virtual void purgeVolatileMappings();
    virtual uint64_t allocGPUAddress(IOAccelMemoryMap *);
    virtual void freeGPUAddress(IOAccelMemoryMap *, uint64_t);
    virtual bool reserveGPUAddress(unsigned, uint64_t, uint64_t);
    virtual void addMemoryStatistics(OSObject *);
    virtual bool reclaimMappings(IOAccelMemoryMap *, bool);
};
static_assert(sizeof(IOAccelTask) == 0x1e0, "IOAccelTask ARMv7k ABI");

class IOAccelMemoryMap : public OSObject {
    OSDeclareAbstractStructors(IOAccelMemoryMap)
protected:
    uint32_t prepareCount, mappingFlags;
    IOAccelMemory *memory;
    uint32_t lastUse;
    uint8_t reserved18[0x48];
    uint32_t segment, reserved64;
    uint64_t alignment;
    IOGraphicsAccelerator2 *accelerator;
    IOAccelTask *gpuTask;
    uint64_t gpuAddress;
    uint8_t reserved80[0x58];
public:
    void release() const override;
    void free() override;
    virtual bool init(IOGraphicsAccelerator2 *, IOAccelTask *, IOAccelMemory *, uint32_t);
    virtual bool compatibleWithOptions(uint32_t);
    virtual uint64_t getGPUAddress();
    virtual uint64_t getGPUAddressForSegment();
    virtual bool prepare();
    virtual void complete();
    virtual bool sameSegment(IOAccelMemoryMap *);
    virtual bool allocGPUAddress();
    virtual bool allocGPUAddressAtAddressLength(unsigned, uint64_t, uint64_t);
    virtual void freeGPUAddress();
    virtual uint64_t getLength();
    virtual bool mapBacking() = 0;
    virtual void unmapBacking() = 0;
    virtual void refreshBacking() = 0;
    virtual uint64_t getBackingLength();
    virtual bool replaceMemory(IOAccelMemory *);
};
static_assert(sizeof(IOAccelMemoryMap) == 0xd8, "IOAccelMemoryMap ARMv7k ABI");

struct PanfrostTaskHardware {
    const panfrost_gpu_io *io;
    panfrost_page_allocator allocator;
    uint32_t addressSpace;
    unsigned virtualBits, physicalBits;
};
using PanfrostTaskAction = IOReturn (*)(PanfrostTask *, void *);
extern "C" IOReturn PanfrostTaskRunAction(IOGraphicsAccelerator2 *, PanfrostTask *, PanfrostTaskAction, void *);
extern "C" IOReturn PanfrostTaskAcquireHardware(IOGraphicsAccelerator2 *, PanfrostTask *, PanfrostTaskHardware *);
extern "C" void PanfrostTaskQuiesce(IOGraphicsAccelerator2 *, PanfrostTask *);
extern "C" void PanfrostTaskReleaseHardware(IOGraphicsAccelerator2 *, PanfrostTask *);
extern "C" IOMemoryDescriptor *PanfrostMemoryCopyDescriptor(IOAccelMemory *);

class PanfrostMemoryMap;
class PanfrostTask : public IOAccelTask {
    OSDeclareDefaultStructors(PanfrostTask)
    friend class PanfrostMemoryMap;
    struct Reservation {
        Reservation *next;
        PanfrostMemoryMap *mapping;
        uint64_t address;
        uint32_t handle, size;
    };
    IOGraphicsAccelerator2 *provider = nullptr;
    PanfrostTaskHardware hardware = {};
    panfrost_page_table table = {};
    PanfrostBuffers bufferNamespace;
    Reservation *reservations = nullptr;
    PanfrostMemoryMap *mappings = nullptr;
    bool initialized = false, hardwareAcquired = false, enabled = false, shuttingDown = false;
    IOReturn reserveMapping(PanfrostMemoryMap *, uint32_t, uint64_t, uint64_t, Reservation *&);
    void releaseMapping(PanfrostMemoryMap *, uint64_t);
    void shutdownGated();
public:
    void release() const override;
    void free() override;
    uint64_t allocGPUAddress(IOAccelMemoryMap *) override;
    void freeGPUAddress(IOAccelMemoryMap *, uint64_t) override;
    bool reserveGPUAddress(unsigned, uint64_t, uint64_t) override;
    virtual bool init(IOGraphicsAccelerator2 *);
    void shutdown();
    PanfrostBuffers &buffers() { return bufferNamespace; }
    panfrost_page_table &pageTable() { return table; }
    uint32_t hardwareAddressSpace() const { return hardware.addressSpace; }
    bool isEnabled() const { return enabled; }
};

class PanfrostMemoryMap : public IOAccelMemoryMap {
    OSDeclareDefaultStructors(PanfrostMemoryMap)
    friend class PanfrostTask;
    PanfrostTask *owner = nullptr;
    PanfrostMemoryMap *next = nullptr;
    uint64_t length = 0;
    uint32_t bufferHandle = 0;
    bool initialized = false, mapped = false;
    IOReturn mapGated();
    IOReturn unmapGated();
public:
    void release() const override;
    void free() override;
    bool init(IOGraphicsAccelerator2 *, IOAccelTask *, IOAccelMemory *, uint32_t) override;
    bool prepare() override;
    bool allocGPUAddress() override;
    bool allocGPUAddressAtAddressLength(unsigned, uint64_t, uint64_t) override;
    void freeGPUAddress() override;
    uint64_t getLength() override { return length; }
    bool mapBacking() override;
    void unmapBacking() override;
    void refreshBacking() override;
    bool replaceMemory(IOAccelMemory *) override;
    uint32_t handle() const { return bufferHandle; }
};
