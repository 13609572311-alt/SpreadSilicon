// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PanfrostResourceMemory.h"
#include <IOKit/IOLib.h>
#include <sys/systm.h>

extern "C" void *PanfrostSysMemoryAllocate(size_t size);
extern "C" IOAccelSysMemory *PanfrostSysMemoryConstruct(void *storage, const OSMetaClass *metaClass);

IOAccelSysMemory *PanfrostAllocateSysMemory()
{
    void *storage = PanfrostSysMemoryAllocate(sizeof(IOAccelSysMemory));
    if (!storage) { return nullptr; }
    auto *memory = PanfrostSysMemoryConstruct(storage, &IOAccelSysMemory::gMetaClass);
    IOAccelSysMemory::gMetaClass.instanceConstructed();
    return memory;
}

IOMemoryDescriptor *IOAccelSysMemory::copyBackingMemory() const
{
    if (backingMemory) { backingMemory->retain(); }
    return backingMemory;
}

IOMemoryDescriptor *PanfrostMemoryCopyDescriptor(IOAccelMemory *memory)
{
    auto *systemMemory = static_cast<IOAccelSysMemory *>(IOAccelSysMemory::gMetaClass.checkMetaCast(memory));
    return systemMemory ? systemMemory->copyBackingMemory() : nullptr;
}

OSDefineMetaClassAndStructors(PanfrostResource, IOAccelResource2)

IOAccelResource2 *PanfrostAllocateResource()
{
    return new PanfrostResource;
}

bool PanfrostResource::init(IOGraphicsAccelerator2 *provider, IOAccelShared2 *shared, uint32_t type)
{
    resourceRetainCount = 1;
    if (type != 0 && type != 0x80 && type != 0x82 && type != 10) {
        IOLog("Panfrost: unsupported resource type 0x%x\n", type);
        return false;
    }
    initialized = true;
    return IOAccelResource2::init(provider, shared, type);
}

bool PanfrostResource::initialize(IOAccelNewResourceArgs *arguments)
{
    if (!IOAccelResource2::initialize(arguments)) { return false; }
    if (levelCount != 1 || planeCount != 1 || firstLevel || depth > 1) {
        IOLog("Panfrost: unsupported resource layout\n");
        return false;
    }
    return true;
}

void PanfrostResource::free()
{
    completeCPUDeviceBacking();
    if (initialized) { IOAccelResource2::free(); return; }
    OSObject::free();
}

void PanfrostResource::backingChanged()
{
    if (cpuDevicePrepared) { panic("Panfrost: replacing CPU-locked resource backing"); }
    OSSafeReleaseNULL(cpuDeviceDescriptor);
}

uint32_t PanfrostResource::cpuBackingOffset(uint8_t level, uint8_t plane, int32_t *status,
                                           uint32_t, uint32_t)
{
    if (status) { *status = kIOReturnSuccess; }
    if (level || plane || levelCount != 1 || planeCount != 1) {
        if (status) { *status = kIOReturnUnsupported; }
        return 0;
    }
    auto *storage = getStorageResource();
    auto *descriptor = storage ? PanfrostMemoryCopyDescriptor(storage->getSystemMemory()) : nullptr;
    if (!descriptor) {
        if (status) { *status = kIOReturnNotReady; }
        return 0;
    }
    descriptor->release();
    return 0;
}

uint32_t PanfrostResource::cpuDeviceOffset(uint8_t level, uint8_t plane, int32_t *status,
                                          uint32_t, uint32_t)
{
    if (status) { *status = kIOReturnSuccess; }
    if (level || plane || levelCount != 1 || planeCount != 1) {
        if (status) { *status = kIOReturnUnsupported; }
        return 0;
    }
    if (!cpuDevicePrepared && status) { *status = kIOReturnNotReady; }
    return 0;
}

void PanfrostResource::computeBackingSizes(uint64_t *requestedSize, uint64_t *backingSize)
{
    auto *storage = getStorageResource();
    auto *descriptor = storage ? PanfrostMemoryCopyDescriptor(
        storage->getDeviceMemory() ? storage->getDeviceMemory() : storage->getSystemMemory()) : nullptr;
    uint64_t length = descriptor ? descriptor->getLength() : systemLength;
    OSSafeReleaseNULL(descriptor);
    if (requestedSize) { *requestedSize = length; }
    if (backingSize) { *backingSize = length; }
}

void PanfrostResource::copyBacking(bool toDevice)
{
    auto *storage = getStorageResource();
    if (!storage) { panic("Panfrost: copying resource without storage"); }
    if (!storage->getDeviceMemory() || !storage->getSystemMemory()) { return; }
    auto *source = PanfrostMemoryCopyDescriptor(
        toDevice ? storage->getSystemMemory() : storage->getDeviceMemory());
    auto *destination = PanfrostMemoryCopyDescriptor(
        toDevice ? storage->getDeviceMemory() : storage->getSystemMemory());
    if (!source || !destination) { panic("Panfrost: copying unsupported resource backing"); }
    if (source == destination) {
        source->release();
        destination->release();
        return;
    }
    uint64_t length = storage->getDeviceLength();
    if (!length || length > source->getLength() || length > destination->getLength()) {
        panic("Panfrost: incompatible resource backing lengths");
    }
    if (source->prepare(kIODirectionInOut) != kIOReturnSuccess ||
        destination->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        panic("Panfrost: resource backing could not be prepared for copying");
    }
    uint8_t bytes[256];
    for (IOByteCount offset = 0; offset < length;) {
        IOByteCount count = length - offset < sizeof(bytes) ? length - offset : sizeof(bytes);
        if (source->readBytes(offset, bytes, count) != count ||
            destination->writeBytes(offset, bytes, count) != count) {
            panic("Panfrost: resource backing copy was incomplete");
        }
        offset += count;
    }
    if (destination->complete(kIODirectionInOut) != kIOReturnSuccess ||
        source->complete(kIODirectionInOut) != kIOReturnSuccess) {
        panic("Panfrost: resource backing could not be completed after copying");
    }
    source->release();
    destination->release();
}

void PanfrostResource::pageonWithCPU()
{
    copyBacking(true);
}

void PanfrostResource::pageoffWithCPU()
{
    copyBacking(false);
}

bool PanfrostResource::prepareCPUDeviceBacking()
{
    if (cpuDevicePrepared) { return true; }
    auto *storage = getStorageResource();
    if (!storage) { return false; }
    cpuDeviceDescriptor = PanfrostMemoryCopyDescriptor(storage->getDeviceMemory());
    if (!cpuDeviceDescriptor) { return false; }
    if (cpuDeviceDescriptor->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        OSSafeReleaseNULL(cpuDeviceDescriptor);
        return false;
    }
    cpuDevicePrepared = true;
    return true;
}

void PanfrostResource::completeCPUDeviceBacking()
{
    if (cpuDevicePrepared) {
        if (cpuDeviceDescriptor->complete(kIODirectionInOut) != kIOReturnSuccess) {
            panic("Panfrost: resource backing could not be completed");
        }
        cpuDevicePrepared = false;
    }
    OSSafeReleaseNULL(cpuDeviceDescriptor);
}

IOMemoryDescriptor *PanfrostResource::getCPUDeviceDescriptor(uint32_t *sizes)
{
    if (!cpuDevicePrepared) { return nullptr; }
    if (sizes) {
        sizes[0] = cpuDeviceDescriptor->getLength();
        sizes[1] = 0;
    }
    return cpuDeviceDescriptor;
}
