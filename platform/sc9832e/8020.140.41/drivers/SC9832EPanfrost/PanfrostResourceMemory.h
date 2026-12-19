// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSObject.h>

class IOGraphicsAccelerator2;

// IOAccel allocations retain their family vtables and backing-memory lifecycle.
class IOAccelMemory : public OSObject {
    OSDeclareAbstractStructors(IOAccelMemory)

private:
    alignas(8) uint8_t memoryState[0x78 - sizeof(OSObject)];
public:
    virtual bool init(IOGraphicsAccelerator2 *);
    virtual uint64_t getLength();
};

class IOAccelSysMemory : public IOAccelMemory {
    OSDeclareAbstractStructors(IOAccelSysMemory)

private:
    uint8_t sysMemoryState[0x18];
    IOMemoryDescriptor *backingMemory;
    uint8_t sysMemoryTail[0x9c];

public:
    IOMemoryDescriptor *copyBackingMemory() const;
};

static_assert(sizeof(OSObject) == 8, "OSObject ARMv7k ABI");
static_assert(sizeof(IOAccelMemory) == 0x78, "IOAccelMemory ARMv7k ABI");
static_assert(sizeof(IOAccelSysMemory) == 0x130, "IOAccelSysMemory ARMv7k ABI");

extern "C" IOAccelSysMemory *PanfrostAllocateSysMemory();
extern "C" IOMemoryDescriptor *PanfrostMemoryCopyDescriptor(IOAccelMemory *memory);

class IOAccelShared2;
class IOAccelMemoryMap;
struct IOAccelNewResourceArgs;

class IOAccelResource2 : public OSObject {
    OSDeclareAbstractStructors(IOAccelResource2)
protected:
    alignas(8) uint32_t resourceFlags;
    uint32_t lastUse;
    uint8_t resourceType, readEventIndex, writeEventIndex, reserved13;
    IOGraphicsAccelerator2 *accelerator;
    void *mapState;
    uint32_t prepareCount, resourceRetainCount;
    void *validityState;
    void *events;
    IOAccelMemoryMap *mapping;
    uint8_t reserved30[0x1c];
    IOAccelSysMemory *sysMemory;
    IOAccelMemory *deviceMemory;
    uint8_t reserved54[0x10];
    uint8_t levelCount, planeCount, firstLevel, reserved67;
    uint16_t width, height, depth, reserved6E;
    uint64_t allocationFootprint, rowBytes, deviceLength, systemLength;
    uint16_t bytesPerPixel;
    uint8_t reserved92[6];
    IOAccelResource2 *parentResource;
    uint8_t reserved9C[0x0c];
    uint64_t dataOffset;
    uint32_t mapOptions, reservedB4;
    uint64_t resourceToken, requestedGPUAddress;
    uint8_t reservedC8[0x18];
public:
    int getRetainCount() const override;
    void retain() const override;
    void release() const override;
    void free() override;
    virtual bool allocMemory(IOAccelShared2 *);
    virtual bool allocDataBufferMemory(IOAccelShared2 *, bool, IOOptionBits);
    virtual IOAccelSysMemory *createFallbackMemory();
    virtual bool init(IOGraphicsAccelerator2 *, IOAccelShared2 *, uint32_t);
    virtual bool initialize(IOAccelNewResourceArgs *);
    virtual void initializeEvents(void *, void *);
    virtual void destroyEvents();
    virtual bool waitIdle();
    virtual void removeFromShared(IOAccelShared2 *);
    virtual void completeContext(OSObject *);
    virtual bool prepare();
    virtual void complete();
    virtual void pageonIfNeeded();
    virtual void pageoffAll();
    virtual void beginContext(OSObject *, uint32_t);
    virtual void synchronizeContext(OSObject *);
    virtual bool fallback();
    virtual void pageonWithCPU();
    virtual void pageonWithGPU(void *, bool);
    virtual void pageoffWithCPU();
    virtual void pageoffWithGPU(void *, bool, bool *, uint64_t);
    virtual void backingChanged() = 0;
    virtual uint32_t backingOptions();
    virtual uint32_t cpuBackingOffset(uint8_t, uint8_t, int32_t *, uint32_t, uint32_t) = 0;
    virtual uint32_t cpuDeviceOffset(uint8_t, uint8_t, int32_t *, uint32_t, uint32_t) = 0;
    virtual void computeBackingSizes(uint64_t *, uint64_t *) = 0;
    virtual bool prepareCPUDeviceBacking() = 0;
    virtual void completeCPUDeviceBacking() = 0;
    virtual IOMemoryDescriptor *getCPUDeviceDescriptor(uint32_t *) = 0;
    virtual void synchronizeEvents(void *, uint64_t);
    virtual void waitForEvents();
    virtual void pageoffIfNeeded(uint32_t, uint32_t);
    virtual void pageon();
    virtual void *gartEvent();

    IOAccelResource2 *getStorageResource();
    IOAccelSysMemory *getSystemMemory() const { return sysMemory; }
    IOAccelMemory *getDeviceMemory() const { return deviceMemory; }
    uint64_t getDeviceLength() const { return deviceLength; }
};
static_assert(sizeof(IOAccelResource2) == 0xe0, "IOAccelResource2 ARMv7k ABI");

class PanfrostResource : public IOAccelResource2 {
    OSDeclareDefaultStructors(PanfrostResource)
    IOMemoryDescriptor *cpuDeviceDescriptor = nullptr;
    bool initialized = false, cpuDevicePrepared = false;
    void copyBacking(bool toDevice);
public:
    void free() override;
    bool init(IOGraphicsAccelerator2 *, IOAccelShared2 *, uint32_t) override;
    bool initialize(IOAccelNewResourceArgs *) override;
    void pageonWithCPU() override;
    void pageoffWithCPU() override;
    void backingChanged() override;
    uint32_t cpuBackingOffset(uint8_t, uint8_t, int32_t *, uint32_t, uint32_t) override;
    uint32_t cpuDeviceOffset(uint8_t, uint8_t, int32_t *, uint32_t, uint32_t) override;
    void computeBackingSizes(uint64_t *, uint64_t *) override;
    bool prepareCPUDeviceBacking() override;
    void completeCPUDeviceBacking() override;
    IOMemoryDescriptor *getCPUDeviceDescriptor(uint32_t *) override;
};

extern "C" IOAccelResource2 *PanfrostAllocateResource();
