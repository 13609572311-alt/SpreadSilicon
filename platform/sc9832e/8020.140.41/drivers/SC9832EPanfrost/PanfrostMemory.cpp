// SPDX-License-Identifier: GPL-2.0
#include "PanfrostMemory.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
extern "C" {
#include <arm/caches_internal.h>
}

namespace {
constexpr size_t pageBytes = 4096;

bool allocatePage(void *context, panfrost_page *page)
{
    auto *memory = static_cast<PanfrostMemory *>(context);
    auto *descriptor = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, pageBytes, memory->physicalMask & ~(pageBytes - 1));
    if (!descriptor) { return false; }
    if (descriptor->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        descriptor->release();
        return false;
    }
    IOByteCount span = 0;
    uint64_t physical = descriptor->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
    if (span < pageBytes) {
        descriptor->complete(kIODirectionInOut);
        descriptor->release();
        return false;
    }
    *page = {static_cast<uint64_t *>(descriptor->getBytesNoCopy()), physical, descriptor};
    return true;
}

void releasePage(void *, panfrost_page *page)
{
    auto *descriptor = static_cast<IOBufferMemoryDescriptor *>(page->owner);
    IOReturn status = descriptor->complete(kIODirectionInOut);
    if (status != kIOReturnSuccess) { panic("Panfrost: page completion failed: 0x%x", status); }
    descriptor->release();
    *page = {};
}

void cleanPage(void *, const panfrost_page *page)
{
    CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(page->entries), pageBytes);
    __asm__ volatile("dsb sy" ::: "memory");
}

void publishEntry(void *, const panfrost_page *page, unsigned index, uint64_t value)
{
    auto *entry = &page->entries[index];
    __asm__ volatile("dmb sy" ::: "memory");
    uint64_t previous;
    do {
        previous = *reinterpret_cast<volatile uint64_t *>(entry);
    } while (!OSCompareAndSwap64(previous, value, entry));
    CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(entry), sizeof(*entry));
    __asm__ volatile("dsb sy" ::: "memory");
}

void *allocateMetadata(void *, size_t size) { return IOMalloc(size); }
void releaseMetadata(void *, void *memory, size_t size) { IOFree(memory, size); }
}

bool PanfrostMemory::initialize(unsigned physicalBits, panfrost_page_allocator &allocator)
{
    if (physicalBits < 32 || physicalBits > 40) { return false; }
    physicalMask = (UINT64_C(1) << physicalBits) - 1;
    allocator = {this, allocatePage, releasePage, cleanPage, publishEntry, allocateMetadata, releaseMetadata};
    return true;
}
