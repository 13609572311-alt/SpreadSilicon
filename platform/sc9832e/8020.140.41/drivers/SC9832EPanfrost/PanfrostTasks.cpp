// SPDX-License-Identifier: GPL-2.0
#include "PanfrostTasks.h"
#include "PanfrostMmu.h"
#include "PanfrostResourceMemory.h"
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOSubMemoryDescriptor.h>

extern "C" void PanfrostMemoryMapUnmap(IOAccelMemoryMap *);

OSDefineMetaClassAndStructors(PanfrostTask, IOAccelTask)
OSDefineMetaClassAndStructors(PanfrostMemoryMap, IOAccelMemoryMap)

bool PanfrostTask::init(IOGraphicsAccelerator2 *accelerator)
{
    if (!accelerator || provider) { return false; }
    provider = accelerator;
    reinterpret_cast<IOService *>(provider)->retain();
    if (!IOAccelTask::init(provider, 0, nullptr)) { return false; }
    initialized = true;
    return PanfrostTaskRunAction(provider, this, [](PanfrostTask *task, void *) -> IOReturn {
        IOReturn result = PanfrostTaskAcquireHardware(task->provider, task, &task->hardware);
        if (result != kIOReturnSuccess) { return result; }
        task->hardwareAcquired = true;
        if (!task->hardware.io || task->hardware.addressSpace >= 16) { return kIOReturnBadArgument; }
        if (panfrost_page_table_init(&task->table, &task->hardware.allocator,
                task->hardware.virtualBits, task->hardware.physicalBits) != PANFROST_MAPPING_OK) {
            return kIOReturnNoMemory;
        }
        // A failed enable can still leave a page-table walk in progress.
        task->enabled = true;
        if (panfrost_mmu_enable(task->hardware.io, task->hardware.addressSpace,
                panfrost_page_table_transtab(&task->table), panfrost_page_table_memattr()) != PANFROST_GPU_SUCCESS) {
            return kIOReturnTimeout;
        }
        return task->bufferNamespace.initialize(&task->table, task->hardware.io,
            task->hardware.addressSpace) ? kIOReturnSuccess : kIOReturnInternalError;
    }, nullptr) == kIOReturnSuccess;
}

void PanfrostTask::release() const
{
    if (initialized) { IOAccelTask::release(); }
    else { OSObject::release(); }
}

void PanfrostTask::shutdownGated()
{
    if (!hardwareAcquired) { return; }
    PanfrostTaskQuiesce(provider, this);
    if (enabled) {
        if (panfrost_mmu_disable(hardware.io, hardware.addressSpace) != PANFROST_GPU_SUCCESS) {
            panic("Panfrost: task address space could not be disabled");
        }
        enabled = false;
    }
    // Release retained backing only after the hardware can no longer walk this table.
    shuttingDown = true;
    while (reservations) {
        auto *reservation = reservations;
        if (reservation->mapping) {
            auto *mapping = reservation->mapping;
            if (mapping->mapped) { PanfrostMemoryMapUnmap(mapping); }
            mapping->freeGPUAddress();
            if (reservations == reservation) { panic("Panfrost: mapping retained its GPU address"); }
        } else {
            reservations = reservation->next;
            IOFree(reservation, sizeof(Reservation));
        }
    }
    while (mappings) {
        auto *mapping = mappings;
        if (mapping->mappingFlags & 4) { PanfrostMemoryMapUnmap(mapping); }
        if (mapping->mappingFlags & 1) { mapping->freeGPUAddress(); }
        mappings = mapping->next;
        mapping->owner = nullptr;
        mapping->next = nullptr;
    }
    bufferNamespace.destroy();
    panfrost_page_table_destroy(&table);
    PanfrostTaskReleaseHardware(provider, this);
    hardwareAcquired = false;
}

void PanfrostTask::shutdown()
{
    if (!provider) { return; }
    IOReturn result = PanfrostTaskRunAction(provider, this, [](PanfrostTask *task, void *) -> IOReturn {
        task->shutdownGated();
        return kIOReturnSuccess;
    }, nullptr);
    if (result != kIOReturnSuccess) { panic("Panfrost: task shutdown failed: 0x%x", result); }
}

void PanfrostTask::free()
{
    shutdown();
    auto *accelerator = reinterpret_cast<IOService *>(provider);
    if (initialized) { IOAccelTask::free(); }
    else { OSObject::free(); }
    if (accelerator) { accelerator->release(); }
}

IOReturn PanfrostTask::reserveMapping(PanfrostMemoryMap *mapping, uint32_t bytes,
    uint64_t alignment, uint64_t address, Reservation *&output)
{
    output = nullptr;
    if (!enabled || bufferNamespace.lost()) { return kIOReturnNotReady; }
    for (auto *reservation = reservations; reservation; reservation = reservation->next) {
        if (mapping && reservation->mapping == mapping) { return kIOReturnExclusiveAccess; }
        if (mapping && address && !reservation->mapping && reservation->address == address && reservation->size == bytes) {
            reservation->mapping = mapping;
            output = reservation;
            return kIOReturnSuccess;
        }
    }
    auto *reservation = static_cast<Reservation *>(IOMalloc(sizeof(Reservation)));
    if (!reservation) { return kIOReturnNoMemory; }
    *reservation = {};
    IOReturn result = bufferNamespace.reserveImported(bytes, alignment, address,
        reservation->handle, reservation->address);
    if (result != kIOReturnSuccess) { IOFree(reservation, sizeof(Reservation)); return result; }
    reservation->mapping = mapping;
    reservation->size = bytes;
    reservation->next = reservations;
    reservations = reservation;
    output = reservation;
    return kIOReturnSuccess;
}

uint64_t PanfrostTask::allocGPUAddress(IOAccelMemoryMap *memoryMap)
{
    auto *mapping = OSDynamicCast(PanfrostMemoryMap, memoryMap);
    if (!mapping || mapping->owner != this || mapping->getLength() > UINT32_MAX) { return 0; }
    uint64_t address = 0;
    struct Request { PanfrostMemoryMap *mapping; uint64_t *address; } request = {mapping, &address};
    IOReturn result = PanfrostTaskRunAction(provider, this, [](PanfrostTask *task, void *argument) -> IOReturn {
        auto *request = static_cast<Request *>(argument);
        auto *mapping = request->mapping;
        Reservation *reservation = nullptr;
        IOReturn result = task->reserveMapping(mapping, static_cast<uint32_t>(mapping->getLength()),
            mapping->alignment ? mapping->alignment : 4096, 0, reservation);
        if (result != kIOReturnSuccess) { return result; }
        mapping->bufferHandle = reservation->handle;
        *request->address = reservation->address;
        return kIOReturnSuccess;
    }, &request);
    return result == kIOReturnSuccess ? address : 0;
}

void PanfrostTask::releaseMapping(PanfrostMemoryMap *mapping, uint64_t address)
{
    Reservation **position = &reservations;
    while (*position && ((*position)->mapping != mapping || (*position)->address != address)) {
        position = &(*position)->next;
    }
    if (!*position) { panic("Panfrost: unknown GPU address release"); }
    auto *reservation = *position;
    if (!shuttingDown) {
        if (bufferNamespace.waitStatus(reservation->handle) == kIOReturnBusy) {
            PanfrostTaskQuiesce(provider, this);
        }
        IOReturn result = bufferNamespace.close(reservation->handle, true);
        if (result != kIOReturnSuccess) { panic("Panfrost: GPU address release failed: 0x%x", result); }
    }
    if (mapping) { mapping->bufferHandle = 0; mapping->mapped = false; }
    *position = reservation->next;
    IOFree(reservation, sizeof(Reservation));
}

void PanfrostTask::freeGPUAddress(IOAccelMemoryMap *memoryMap, uint64_t address)
{
    auto *mapping = OSDynamicCast(PanfrostMemoryMap, memoryMap);
    if (!mapping || mapping->owner != this) { panic("Panfrost: mapping belongs to another task"); }
    struct Request { PanfrostMemoryMap *mapping; uint64_t address; } request = {mapping, address};
    IOReturn result = PanfrostTaskRunAction(provider, this, [](PanfrostTask *task, void *argument) -> IOReturn {
        auto *request = static_cast<Request *>(argument);
        task->releaseMapping(request->mapping, request->address);
        return kIOReturnSuccess;
    }, &request);
    if (result != kIOReturnSuccess) { panic("Panfrost: mapping release failed: 0x%x", result); }
}

bool PanfrostTask::reserveGPUAddress(unsigned segment, uint64_t address, uint64_t bytes)
{
    if (segment >= 16 || !address || !bytes || bytes > UINT32_MAX) { return false; }
    struct Request { uint64_t address; uint32_t bytes; } request = {address, static_cast<uint32_t>(bytes)};
    return PanfrostTaskRunAction(provider, this, [](PanfrostTask *task, void *argument) -> IOReturn {
        auto *request = static_cast<Request *>(argument);
        Reservation *reservation = nullptr;
        return task->reserveMapping(nullptr, request->bytes, 4096, request->address, reservation);
    }, &request) == kIOReturnSuccess;
}

bool PanfrostMemoryMap::init(IOGraphicsAccelerator2 *provider, IOAccelTask *task,
    IOAccelMemory *backingMemory, uint32_t options)
{
    owner = OSDynamicCast(PanfrostTask, task);
    if (!owner || !owner->isEnabled() ||
        !IOAccelMemoryMap::init(provider, task, backingMemory, options)) { owner = nullptr; return false; }
    initialized = true;
    if (mappingFlags & 0x60) { owner = nullptr; return false; }
    IOReturn result = PanfrostTaskRunAction(provider, owner, [](PanfrostTask *task, void *argument) -> IOReturn {
        auto *mapping = static_cast<PanfrostMemoryMap *>(argument);
        mapping->next = task->mappings;
        task->mappings = mapping;
        return kIOReturnSuccess;
    }, this);
    if (result != kIOReturnSuccess) { owner = nullptr; return false; }
    uint64_t bytes = IOAccelMemoryMap::getLength();
    if (!bytes || bytes > UINT32_MAX - 4095) { return false; }
    length = (bytes + 4095) & ~UINT64_C(4095);
    segment = (options >> 16) & 15;
    alignment = 4096;
    return true;
}

void PanfrostMemoryMap::release() const
{
    if (initialized) { IOAccelMemoryMap::release(); }
    else { OSObject::release(); }
}

void PanfrostMemoryMap::free()
{
    if (bufferHandle) {
        if (mapped) { PanfrostMemoryMapUnmap(this); }
        freeGPUAddress();
    }
    if (owner) {
        IOReturn result = PanfrostTaskRunAction(accelerator, owner,
            [](PanfrostTask *task, void *argument) -> IOReturn {
                auto *mapping = static_cast<PanfrostMemoryMap *>(argument);
                auto **position = &task->mappings;
                while (*position && *position != mapping) { position = &(*position)->next; }
                if (!*position) { return kIOReturnNotFound; }
                *position = mapping->next;
                mapping->next = nullptr;
                mapping->owner = nullptr;
                return kIOReturnSuccess;
            }, this);
        if (result != kIOReturnSuccess) { panic("Panfrost: mapping detach failed: 0x%x", result); }
    }
    if (initialized) { IOAccelMemoryMap::free(); }
    else { OSObject::free(); }
}

bool PanfrostMemoryMap::allocGPUAddress()
{
    return owner && owner->isEnabled() && IOAccelMemoryMap::allocGPUAddress();
}

bool PanfrostMemoryMap::prepare()
{
    if (!owner || !owner->isEnabled() || prepareCount == UINT32_MAX) { return false; }
    if (!(mappingFlags & 1) && !allocGPUAddress()) { return false; }
    if (prepareCount && !(mappingFlags & 4)) {
        uint32_t count = prepareCount;
        prepareCount = 0;
        bool prepared = IOAccelMemoryMap::prepare();
        prepareCount = count;
        if (!prepared) { return false; }
    }
    return IOAccelMemoryMap::prepare();
}

bool PanfrostMemoryMap::replaceMemory(IOAccelMemory *backingMemory)
{
    if (!owner || !owner->isEnabled() || !backingMemory) { return false; }
    uint64_t bytes = backingMemory->getLength();
    if (!bytes || bytes > UINT32_MAX - 4095 || ((bytes + 4095) & ~UINT64_C(4095)) != length) { return false; }
    if (mappingFlags & 4) { PanfrostMemoryMapUnmap(this); }
    if (!IOAccelMemoryMap::replaceMemory(backingMemory)) { return false; }
    if (!prepareCount) { return true; }
    uint32_t count = prepareCount;
    prepareCount = 0;
    bool prepared = prepare();
    prepareCount = count;
    return prepared;
}

bool PanfrostMemoryMap::allocGPUAddressAtAddressLength(unsigned requestedSegment,
    uint64_t address, uint64_t bytes)
{
    if (!owner || requestedSegment >= 16 || bytes != length || !address) { return false; }
    struct Request { PanfrostMemoryMap *mapping; uint64_t address; } request = {this, address};
    IOReturn result = PanfrostTaskRunAction(accelerator, owner,
        [](PanfrostTask *task, void *argument) -> IOReturn {
            auto *request = static_cast<Request *>(argument);
            auto *mapping = request->mapping;
            PanfrostTask::Reservation *reservation = nullptr;
            IOReturn result = task->reserveMapping(mapping, static_cast<uint32_t>(mapping->length),
                mapping->alignment, request->address, reservation);
            if (result == kIOReturnSuccess) { mapping->bufferHandle = reservation->handle; }
            return result;
        }, &request);
    if (result != kIOReturnSuccess) { return false; }
    return IOAccelMemoryMap::allocGPUAddressAtAddressLength(requestedSegment, address, bytes);
}

void PanfrostMemoryMap::freeGPUAddress()
{
    if (!owner) { return; }
    if (mappingFlags & 4) { PanfrostMemoryMapUnmap(this); }
    uint64_t address = gpuAddress;
    IOAccelMemoryMap::freeGPUAddress();
    // fixed-address maps leave their reservation under the caller's ownership.
    if (bufferHandle) { owner->freeGPUAddress(this, address); }
}

IOReturn PanfrostMemoryMap::mapGated()
{
    if (!owner->isEnabled() || !bufferHandle || mapped) { return kIOReturnNotReady; }
    auto *descriptor = PanfrostMemoryCopyDescriptor(memory);
    if (!descriptor) { return kIOReturnNotReady; }
    IOMemoryDescriptor *range = nullptr;
    if (descriptor->getLength() >= length) {
        range = IOSubMemoryDescriptor::withSubRange(descriptor, 0, length,
            kIODirectionInOut | kIOMemoryThreadSafe);
    }
    descriptor->release();
    if (!range) { return kIOReturnBadArgument; }
    IOReturn result = owner->buffers().mapImported(bufferHandle, reinterpret_cast<OSObject *>(memory), range);
    range->release();
    if (result == kIOReturnSuccess) { mapped = true; }
    return result;
}

IOReturn PanfrostMemoryMap::unmapGated()
{
    if (!bufferHandle || !mapped) { return kIOReturnNotReady; }
    if (owner->shuttingDown) { mapped = false; return kIOReturnSuccess; }
    if (owner->buffers().waitStatus(bufferHandle) == kIOReturnBusy) {
        PanfrostTaskQuiesce(accelerator, owner);
    }
    IOReturn result = owner->buffers().unmapImported(bufferHandle);
    if (result == kIOReturnSuccess) { mapped = false; }
    return result;
}

bool PanfrostMemoryMap::mapBacking()
{
    if (!owner) { return false; }
    return PanfrostTaskRunAction(accelerator, owner, [](PanfrostTask *, void *argument) -> IOReturn {
        return static_cast<PanfrostMemoryMap *>(argument)->mapGated();
    }, this) == kIOReturnSuccess;
}

void PanfrostMemoryMap::unmapBacking()
{
    if (!owner) { panic("Panfrost: mapping has no GPU task"); }
    IOReturn result = PanfrostTaskRunAction(accelerator, owner, [](PanfrostTask *, void *argument) -> IOReturn {
        return static_cast<PanfrostMemoryMap *>(argument)->unmapGated();
    }, this);
    if (result != kIOReturnSuccess) { panic("Panfrost: backing unmap failed: 0x%x", result); }
}

void PanfrostMemoryMap::refreshBacking()
{
    if (!owner) { panic("Panfrost: mapping has no GPU task"); }
    IOReturn result = PanfrostTaskRunAction(accelerator, owner, [](PanfrostTask *, void *argument) -> IOReturn {
        auto *mapping = static_cast<PanfrostMemoryMap *>(argument);
        IOReturn result = mapping->unmapGated();
        return result == kIOReturnSuccess ? mapping->mapGated() : result;
    }, this);
    if (result != kIOReturnSuccess) { panic("Panfrost: backing refresh failed: 0x%x", result); }
}
