// SPDX-License-Identifier: GPL-2.0
#include "PanfrostBuffers.h"
#include "PanfrostMmu.h"
#include <IOKit/IOLib.h>
extern "C" {
#include <arm/caches_internal.h>
}

namespace {
constexpr uint32_t pageBytes = 4096;
constexpr uint64_t vaBegin = 0x2000000, vaEnd = UINT64_C(1) << 32;
constexpr uint32_t noExecute = 1, heap = 2;
constexpr uint32_t heapChunkBytes = 2 * 1024 * 1024;
constexpr uint64_t programCounterSpan = 16 * 1024 * 1024;
}

bool PanfrostBuffers::initialize(panfrost_page_table *pageTable, const panfrost_gpu_io *registers,
                                 uint32_t as)
{
    if (table || !pageTable || !pageTable->root || !registers || as >= 16) { return false; }
    table = pageTable;
    io = registers;
    addressSpace = as;
    physicalLimit = UINT64_C(1) << table->physical_bits;
    return true;
}

PanfrostBuffers::Buffer *PanfrostBuffers::find(uint32_t handle) const
{
    for (auto *buffer = buffers; buffer; buffer = buffer->next) {
        if (buffer->handle == handle) { return buffer; }
    }
    return nullptr;
}

IOReturn PanfrostBuffers::unmap(uint64_t address, uint32_t bytes)
{
    for (uint64_t offset = 0; offset < bytes; offset += pageBytes) {
        if (panfrost_page_table_unmap(table, address + offset) != PANFROST_MAPPING_OK) {
            failed = true;
            return kIOReturnInternalError;
        }
    }
    if (panfrost_mmu_flush(io, addressSpace, address, bytes, true) != PANFROST_GPU_SUCCESS) {
        failed = true;
        return kIOReturnTimeout;
    }
    return kIOReturnSuccess;
}

IOReturn PanfrostBuffers::allocateBacking(Buffer *buffer, uint32_t offset, uint32_t bytes)
{
    auto *backing = static_cast<Backing *>(IOMalloc(sizeof(Backing)));
    if (!backing) { return kIOReturnNoMemory; }
    *backing = {};
    auto *memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        kIODirectionInOut | kIOMemoryKernelUserShared, bytes, pageBytes);
    if (!memory) { IOFree(backing, sizeof(Backing)); return kIOReturnNoMemory; }
    IOReturn result = memory->prepare(kIODirectionInOut);
    if (result != kIOReturnSuccess) { memory->release(); IOFree(backing, sizeof(Backing)); return result; }
    bzero(memory->getBytesNoCopy(), bytes);
    FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(memory->getBytesNoCopy()), bytes);
    __asm__ volatile("dsb sy" ::: "memory");
    backing->memory = memory;
    backing->bytes = memory->getBytesNoCopy();
    return mapBacking(buffer, backing, offset, bytes);
}

IOReturn PanfrostBuffers::mapBacking(Buffer *buffer, Backing *backing, uint32_t offset, uint32_t bytes)
{
    auto *memory = backing->memory;
    IOReturn result = kIOReturnSuccess;
    uint32_t mapped = 0;
    unsigned permissions = PANFROST_MAPPING_READ | PANFROST_MAPPING_CACHE;
    if (!backing->readOnly) {
        permissions |= PANFROST_MAPPING_WRITE;
        if (!(buffer->flags & noExecute)) { permissions |= PANFROST_MAPPING_EXECUTE; }
    }
    for (; mapped < bytes; mapped += pageBytes) {
        IOByteCount length = 0;
        uint64_t physical = memory->getPhysicalSegment(mapped, &length, kIOMemoryMapperNone);
        if (length < pageBytes || (physical & (pageBytes - 1)) || physical >= physicalLimit) {
            if (buffer->imported) {
                IOLog("SC9832EPanfrost: import physical segment offset=%u length=%llu aligned=%u addressable=%u\n",
                    mapped, static_cast<unsigned long long>(length),
                    !(physical & (pageBytes - 1)), physical < physicalLimit);
            }
            result = kIOReturnNotAligned;
            break;
        }
        enum panfrost_mapping_result status = panfrost_page_table_map(table,
            buffer->address + offset + mapped, physical, permissions);
        if (status != PANFROST_MAPPING_OK) {
            if (buffer->imported) {
                IOLog("SC9832EPanfrost: import page table offset=%u status=%u\n",
                    mapped, static_cast<unsigned>(status));
            }
            result = status == PANFROST_MAPPING_NO_MEMORY ? kIOReturnNoMemory : kIOReturnInternalError;
            break;
        }
    }
    // Retain backing before flushing so a timeout cannot release pages still visible to the GPU.
    backing->memory = memory;
    backing->offset = offset;
    backing->size = bytes;
    backing->next = buffer->backing;
    buffer->backing = backing;
    if (result == kIOReturnSuccess &&
        panfrost_mmu_flush(io, addressSpace, buffer->address + offset, bytes, false) != PANFROST_GPU_SUCCESS) {
        if (buffer->imported) { IOLog("SC9832EPanfrost: import MMU flush timed out\n"); }
        failed = true;
        return kIOReturnTimeout;
    }
    if (result != kIOReturnSuccess) {
        if (mapped && unmap(buffer->address + offset, mapped) != kIOReturnSuccess) { return kIOReturnTimeout; }
        buffer->backing = backing->next;
        OSSafeReleaseNULL(backing->mapping);
        IOReturn completion = memory->complete(backing->readOnly ? kIODirectionOut : kIODirectionInOut);
        if (completion != kIOReturnSuccess) { panic("Panfrost: buffer rollback completion failed: 0x%x", completion); }
        memory->release();
        IOFree(backing, sizeof(Backing));
    }
    return result;
}

void PanfrostBuffers::releaseBacking(Buffer *buffer)
{
    while (buffer->backing) {
        auto *backing = buffer->backing;
        buffer->backing = backing->next;
        OSSafeReleaseNULL(backing->mapping);
        IOReturn result = backing->memory->complete(backing->readOnly ? kIODirectionOut : kIODirectionInOut);
        if (result != kIOReturnSuccess) { panic("Panfrost: buffer completion failed: 0x%x", result); }
        backing->memory->release();
        IOFree(backing, sizeof(Backing));
    }
    OSSafeReleaseNULL(buffer->surface);
}

IOReturn PanfrostBuffers::create(uint32_t &bytes, uint32_t flags, uint32_t &handle, uint64_t &address)
{
    handle = 0;
    address = 0;
    if (!table || failed) { return kIOReturnNotReady; }
    uint32_t alignment = (flags & heap) ? heapChunkBytes : pageBytes;
    if (!bytes || bytes > UINT32_MAX - (alignment - 1) || (flags & ~(noExecute | heap)) ||
        ((flags & heap) && !(flags & noExecute))) { return kIOReturnBadArgument; }
    bytes = (bytes + alignment - 1) & ~(alignment - 1);
    Buffer *buffer = nullptr;
    uint64_t virtualAlignment = alignment;
    if (!(flags & noExecute)) {
        // The 24-bit shader PC cannot carry across a 16 MB segment.
        while (virtualAlignment < bytes) { virtualAlignment <<= 1; }
    }
    uint64_t addressLimit = (flags & noExecute) ? vaEnd : vaEnd - programCounterSpan;
    IOReturn reserved = reserveAddress(bytes, flags, buffer, virtualAlignment, 0, addressLimit);
    if (reserved != kIOReturnSuccess) { return reserved; }
    if (!(flags & heap)) {
        IOReturn result = allocateBacking(buffer, 0, bytes);
        if (result != kIOReturnSuccess) {
            if (!failed) {
                Buffer **position = &buffers;
                while (*position != buffer) { position = &(*position)->next; }
                *position = buffer->next;
                IOFree(buffer, sizeof(Buffer));
            }
            return result;
        }
    }
    handle = buffer->handle;
    address = buffer->address;
    return kIOReturnSuccess;
}

IOReturn PanfrostBuffers::reserveAddress(uint32_t bytes, uint32_t flags, Buffer *&buffer,
    uint64_t alignment, uint64_t requestedAddress, uint64_t addressLimit)
{
    if (!nextHandle) { return kIOReturnNoResources; }
    if (flags & heap) { alignment = heapChunkBytes; }
    if (alignment < pageBytes || (alignment & (alignment - 1)) || alignment >= vaEnd ||
        (requestedAddress && (requestedAddress < vaBegin || (requestedAddress & (alignment - 1))))) {
        return kIOReturnBadArgument;
    }
    uint64_t candidate = requestedAddress ? requestedAddress : vaBegin;
    Buffer **position = &buffers;
    while (*position) {
        candidate = (candidate + alignment - 1) & ~static_cast<uint64_t>(alignment - 1);
        if (candidate <= (*position)->address && bytes <= (*position)->address - candidate) { break; }
        if (requestedAddress && candidate < (*position)->address + (*position)->size) { return kIOReturnNoSpace; }
        if (!requestedAddress) { candidate = (*position)->address + (*position)->size; }
        position = &(*position)->next;
    }
    candidate = (candidate + alignment - 1) & ~static_cast<uint64_t>(alignment - 1);
    if (candidate >= addressLimit || bytes > addressLimit - candidate) { return kIOReturnNoSpace; }
    buffer = static_cast<Buffer *>(IOMalloc(sizeof(Buffer)));
    if (!buffer) { return kIOReturnNoMemory; }
    *buffer = {};
    buffer->address = candidate;
    buffer->size = bytes;
    buffer->flags = flags;
    buffer->handle = nextHandle++;
    buffer->next = *position;
    *position = buffer;
    return kIOReturnSuccess;
}

IOReturn PanfrostBuffers::importSurface(OSObject *surface, IOMemoryDescriptor *memory,
    uint32_t &handle, uint64_t &address, uint32_t &bytes, bool &readOnly)
{
    readOnly = false;
    IOReturn result = importMemory(surface, memory, noExecute, handle, address, bytes);
    if (result == KERN_PROTECTION_FAILURE) {
        result = importMemory(surface, memory, noExecute, handle, address, bytes, true);
        readOnly = result == kIOReturnSuccess;
    }
    return result;
}

IOReturn PanfrostBuffers::importMemory(OSObject *owner, IOMemoryDescriptor *memory, uint32_t flags,
    uint32_t &handle, uint64_t &address, uint32_t &bytes, bool readOnly)
{
    handle = 0;
    address = 0;
    if (!memory || !memory->getLength() || memory->getLength() > UINT32_MAX ||
        (memory->getLength() & (pageBytes - 1)) || (flags & ~noExecute)) { return kIOReturnBadArgument; }
    bytes = static_cast<uint32_t>(memory->getLength());
    IOReturn result = reserveImported(bytes, pageBytes, 0, handle, address);
    if (result != kIOReturnSuccess) { return result; }
    auto *buffer = find(handle);
    buffer->flags = flags;
    buffer->callerReservation = false;
    result = mapImported(handle, owner, memory, readOnly);
    if (result != kIOReturnSuccess && !failed) {
        IOReturn closed = close(handle);
        if (closed != kIOReturnSuccess) { panic("Panfrost: import rollback failed: 0x%x", closed); }
        handle = 0;
        address = 0;
    }
    return result;
}

IOReturn PanfrostBuffers::reserveImported(uint32_t bytes, uint64_t alignment,
    uint64_t requestedAddress, uint32_t &handle, uint64_t &address)
{
    handle = 0;
    address = 0;
    if (!table || failed) { return kIOReturnNotReady; }
    if (!bytes || (bytes & (pageBytes - 1))) { return kIOReturnBadArgument; }
    Buffer *buffer = nullptr;
    IOReturn result = reserveAddress(bytes, 0, buffer, alignment, requestedAddress);
    if (result != kIOReturnSuccess) { return result; }
    buffer->imported = true;
    buffer->callerReservation = true;
    handle = buffer->handle;
    address = buffer->address;
    return kIOReturnSuccess;
}

IOReturn PanfrostBuffers::mapImported(uint32_t handle, OSObject *owner, IOMemoryDescriptor *memory,
                                      bool readOnly)
{
    if (!table || failed) { return kIOReturnNotReady; }
    auto *buffer = find(handle);
    if (!buffer || !buffer->imported || !owner || !memory || memory->getLength() != buffer->size) {
        return kIOReturnBadArgument;
    }
    if (buffer->pending || buffer->backing) { return kIOReturnBusy; }
    auto *backing = static_cast<Backing *>(IOMalloc(sizeof(Backing)));
    if (!backing) { return kIOReturnNoMemory; }
    *backing = {};
    backing->readOnly = readOnly;
    IODirection direction = readOnly ? kIODirectionOut : kIODirectionInOut;
    IOReturn result = memory->prepare(direction);
    if (result != kIOReturnSuccess) {
        IOFree(backing, sizeof(Backing));
        return result;
    }
    backing->mapping = memory->map(kIOMapAnywhere | (readOnly ? kIOMapReadOnly : 0));
    if (!backing->mapping) {
        IOLog("SC9832EPanfrost: import kernel mapping failed size=%u\n", buffer->size);
        result = memory->complete(direction);
        if (result != kIOReturnSuccess) { panic("Panfrost: surface prepare rollback failed: 0x%x", result); }
        IOFree(backing, sizeof(Backing));
        return kIOReturnNoMemory;
    }
    owner->retain();
    buffer->surface = owner;
    memory->retain();
    backing->memory = memory;
    backing->bytes = reinterpret_cast<void *>(backing->mapping->getVirtualAddress());
    result = mapBacking(buffer, backing, 0, buffer->size);
    if (result != kIOReturnSuccess) {
        if (!failed) { releaseBacking(buffer); }
        return result;
    }
    return kIOReturnSuccess;
}

IOReturn PanfrostBuffers::unmapImported(uint32_t handle)
{
    if (!table || failed) { return kIOReturnNotReady; }
    auto *buffer = find(handle);
    if (!buffer || !buffer->imported) { return kIOReturnBadArgument; }
    if (buffer->pending) { return kIOReturnBusy; }
    for (auto *backing = buffer->backing; backing; backing = backing->next) {
        IOReturn result = unmap(buffer->address + backing->offset, backing->size);
        if (result != kIOReturnSuccess) { return result; }
    }
    releaseBacking(buffer);
    return kIOReturnSuccess;
}

IOReturn PanfrostBuffers::fault(uint64_t address)
{
    if (!table || failed) { return kIOReturnNotReady; }
    for (auto *buffer = buffers; buffer; buffer = buffer->next) {
        if (address < buffer->address || address - buffer->address >= buffer->size) { continue; }
        if (!(buffer->flags & heap) || !buffer->pending) { return kIOReturnBadArgument; }
        uint32_t offset = static_cast<uint32_t>(address - buffer->address) & ~(heapChunkBytes - 1);
        for (auto *backing = buffer->backing; backing; backing = backing->next) {
            if (backing->offset == offset) {
                return panfrost_mmu_flush(io, addressSpace, buffer->address + offset,
                    heapChunkBytes, false) == PANFROST_GPU_SUCCESS ? kIOReturnSuccess : kIOReturnTimeout;
            }
        }
        return allocateBacking(buffer, offset, heapChunkBytes);
    }
    return kIOReturnNotFound;
}

IOReturn PanfrostBuffers::close(uint32_t handle, bool owner)
{
    if (!table || failed) { return kIOReturnNotReady; }
    Buffer **position = &buffers;
    while (*position && (*position)->handle != handle) { position = &(*position)->next; }
    if (!*position) { return kIOReturnNotFound; }
    auto *buffer = *position;
    if (buffer->callerReservation && !owner) { return kIOReturnNotPermitted; }
    if (buffer->pending) { return kIOReturnBusy; }
    for (auto *backing = buffer->backing; backing; backing = backing->next) {
        IOReturn result = unmap(buffer->address + backing->offset, backing->size);
        if (result != kIOReturnSuccess) { return result; }
    }
    *position = buffer->next;
    releaseBacking(buffer);
    IOFree(buffer, sizeof(Buffer));
    return kIOReturnSuccess;
}

IOMemoryDescriptor *PanfrostBuffers::copyDescriptor(uint32_t handle, bool &readOnly) const
{
    auto *buffer = find(handle);
    if (!buffer || (buffer->flags & heap) || !buffer->backing) { return nullptr; }
    readOnly = buffer->backing->readOnly;
    buffer->backing->memory->retain();
    return buffer->backing->memory;
}

IOReturn PanfrostBuffers::offset(uint32_t handle, uint64_t &address) const
{
    auto *buffer = failed ? nullptr : find(handle);
    if (!buffer) { return failed ? kIOReturnNotReady : kIOReturnNotFound; }
    address = buffer->address;
    return kIOReturnSuccess;
}

IOReturn PanfrostBuffers::reserve(const uint32_t *handles, uint32_t count, uint64_t chain)
{
    if (failed || !handles || !count) { return kIOReturnBadArgument; }
    bool chainMapped = false;
    for (uint32_t i = 0; i < count; i++) {
        auto *buffer = find(handles[i]);
        if (!buffer || buffer->pending == UINT32_MAX ||
            (buffer->imported && !buffer->backing)) { return kIOReturnBadArgument; }
        for (uint32_t j = 0; j < i; j++) {
            if (handles[j] == handles[i]) { return kIOReturnBadArgument; }
        }
        chainMapped |= !(buffer->flags & heap) && chain >= buffer->address && chain - buffer->address < buffer->size;
    }
    if (!chainMapped) { return kIOReturnBadArgument; }
    for (uint32_t i = 0; i < count; i++) {
        auto *buffer = find(handles[i]);
        if (!buffer->pending) { buffer->completion = kIOReturnSuccess; }
        buffer->pending++;
    }
    return kIOReturnSuccess;
}

void PanfrostBuffers::prepareGpu(const uint32_t *handles, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        auto *buffer = find(handles[i]);
        if (!buffer || !buffer->pending) { panic("Panfrost: preparing an unreserved buffer"); }
        // Heap backing is GPU-only; cleaning stale CPU lines must not overwrite live tiler data.
        if (buffer->flags & heap) { continue; }
        auto *backing = buffer->backing;
        const auto address = reinterpret_cast<vm_offset_t>(backing->bytes);
        if (backing->readOnly) {
            CleanPoC_DcacheRegion_Force(address, backing->size);
        } else {
            FlushPoC_DcacheRegion(address, backing->size);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void PanfrostBuffers::complete(const uint32_t *handles, uint32_t count, IOReturn result, bool executed)
{
    for (uint32_t i = 0; i < count; i++) {
        auto *buffer = find(handles[i]);
        if (!buffer || !buffer->pending) { panic("Panfrost: completing an unreserved buffer"); }
        buffer->pending--;
        if (result != kIOReturnSuccess) { buffer->completion = result; }
        auto *backing = buffer->backing;
        if (!executed || (buffer->flags & heap) || backing->readOnly) { continue; }
        // Evict prefetched lines without discarding dirty writes from other CPUs.
        FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(backing->bytes), backing->size);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

IOReturn PanfrostBuffers::waitStatus(uint32_t handle) const
{
    auto *buffer = find(handle);
    if (!buffer) { return kIOReturnNotFound; }
    return buffer->pending ? kIOReturnBusy : buffer->completion;
}

void PanfrostBuffers::destroy()
{
    while (buffers) {
        auto *buffer = buffers;
        if (buffer->pending) { panic("Panfrost: destroying a reserved buffer"); }
        buffers = buffer->next;
        releaseBacking(buffer);
        IOFree(buffer, sizeof(Buffer));
    }
    table = nullptr;
    io = nullptr;
}
