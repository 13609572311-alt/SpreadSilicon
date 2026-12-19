// SPDX-License-Identifier: GPL-2.0-only
#include "TrustyVirtio.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
extern "C" {
#include <arm/caches_internal.h>
}
#include <kern/clock.h>
#include <arm/machine_routines.h>

namespace {
constexpr UInt32 resourceVersion = 1;
constexpr UInt32 resourceVdev = 3;
constexpr UInt32 trustyIpcId = 13;
struct __attribute__((packed)) ResourceTable { UInt32 version, count, reserved[2]; UInt32 offsets[0]; };
struct __attribute__((packed)) ResourceHeader { UInt32 type; };
struct __attribute__((packed)) Vdev { UInt32 id, notify, deviceFeatures, guestFeatures, configLength; UInt8 status, queueCount, reserved[2]; };
struct __attribute__((packed)) Vring { UInt32 address, alignment, elements, notify, reserved; };
struct __attribute__((packed)) Descriptor { UInt64 address; UInt32 length; UInt16 flags, next; };
struct __attribute__((packed)) UsedEntry { UInt32 id, length; };
constexpr UInt32 getDescriptor = 0x32000014;
constexpr UInt32 startDevice = 0x32000015;
constexpr UInt32 stopDevice = 0x32000016;
constexpr UInt32 kickQueue = 0x32000018;
constexpr UInt32 kickQueueNop = 0x32000019;
void barrier() { __asm__ volatile("dmb sy" ::: "memory"); }
void writeShared(void *p, size_t n) { CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(p), n); barrier(); }
UInt32 remaining(UInt64 deadline)
{
    UInt64 now, nanoseconds;
    clock_get_uptime(&now);
    if (now >= deadline) { return 0; }
    absolutetime_to_nanoseconds(deadline - now, &nanoseconds);
    UInt64 value = nanoseconds / 1000000 + (nanoseconds % 1000000 != 0);
    return value > UINT32_MAX ? UINT32_MAX : static_cast<UInt32>(value);
}
}

struct TrustyVirtio::Queue {
    IOBufferMemoryDescriptor *memory = nullptr;
    IOBufferMemoryDescriptor *buffers = nullptr;
    UInt8 *bytes = nullptr;
    UInt8 *data = nullptr;
    UInt32 size = 0;
    UInt32 alignment = 0;
    UInt32 notify = 0;
    UInt32 elements = 0, availableOffset = 0;
    UInt32 usedOffset = 0;
    UInt64 physical = 0, dataPhysical = 0;
    UInt16 lastUsed = 0, published = 0;
    UInt32 stride = 0;
    bool inFlight = false;
};

IOReturn TrustyVirtio::secureCall(UInt32 number, UInt32 a, UInt32 b, UInt32 c, UInt32 timeout, SInt32 &answer)
{
    IOReturn status = smc->call(number, a, b, c, timeout, waitForIdle, idleContext, answer);
    if (status != kIOReturnSuccess || answer < 0) {
        IOLog("SC9832ETrusty: SMC 0x%x status=0x%x result=%d\n",
              static_cast<unsigned int>(number), status, static_cast<int>(answer));
    }
    return status != kIOReturnSuccess ? status : answer < 0 ? kIOReturnError : kIOReturnSuccess;
}

IOReturn TrustyVirtio::initialize(TrustySmc &controller, UInt32 version, UInt32 timeout,
                                 TrustySmc::WaitForIdle wait, void *context)
{
    smc = &controller; apiVersion = version; waitForIdle = wait; idleContext = context;
    UInt64 deadline;
    clock_interval_to_deadline(timeout, kMillisecondScale, &deadline);
    tableMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, PAGE_SIZE, UINT64_C(0xfffff000));
    if (!tableMemory) { return kIOReturnNoMemory; }
    IOReturn status = tableMemory->prepare(kIODirectionInOut);
    if (status != kIOReturnSuccess) { tableMemory->release(); tableMemory = nullptr; return status; }
    table = static_cast<UInt8 *>(tableMemory->getBytesNoCopy());
    UInt64 pa = tableMemory->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    bzero(table, PAGE_SIZE);
    CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(table), PAGE_SIZE);
    SInt32 answer = 0;
    exposed = true;
    status = secureCall(getDescriptor, static_cast<UInt32>(pa) | 0x300, 0x00ff0000, PAGE_SIZE, timeout, answer);
    if (status != kIOReturnSuccess || answer <= 0 || answer > PAGE_SIZE) {
        return status != kIOReturnSuccess ? status : kIOReturnBadMessageID;
    }
    exposed = false;
    FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(table), PAGE_SIZE);
    barrier();
    status = parseResource(static_cast<size_t>(answer));
    if (status != kIOReturnSuccess) { if (tableMemory) { releaseBuffers(); } return status; }
    CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(table), tableBytes);
    UInt32 available = remaining(deadline);
    if (!available) { return kIOReturnTimeout; }
    exposed = true;
    status = secureCall(startDevice, static_cast<UInt32>(pa) | 0x300, 0x00ff0000,
                        static_cast<UInt32>(tableBytes), available, answer);
    if (status != kIOReturnSuccess || answer != 0) { return status == kIOReturnSuccess ? kIOReturnError : status; }
    started = true;
    available = remaining(deadline);
    status = available ? kick(queues[0], available) : kIOReturnTimeout;
    if (status != kIOReturnSuccess) {
        IOReturn stopped = shutdown(timeout);
        if (stopped != kIOReturnSuccess) { IOLog("SC9832ETrusty: failed to stop after initial kick: 0x%x\n", stopped); }
    }
    return status;
}

IOReturn TrustyVirtio::setupQueue(Queue &queue, void *, bool receiver)
{
    UInt64 stride = (static_cast<UInt64>(frameBytes) + PAGE_SIZE - 1) & ~static_cast<UInt64>(PAGE_SIZE - 1);
    UInt64 total = queue.elements * stride;
    if (!total || total > UINT32_MAX) { return kIOReturnNoResources; }
    queue.stride = static_cast<UInt32>(stride);
    queue.buffers = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, total, UINT64_C(0xfffff000));
    if (!queue.buffers) { return kIOReturnNoMemory; }
    IOReturn status = queue.buffers->prepare(kIODirectionInOut);
    if (status != kIOReturnSuccess) { queue.buffers->release(); queue.buffers = nullptr; return status; }
    queue.dataPhysical = queue.buffers->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    queue.data = static_cast<UInt8 *>(queue.buffers->getBytesNoCopy());
    bzero(queue.data, static_cast<size_t>(total));
    bzero(queue.bytes, queue.size);
    auto *descriptors = reinterpret_cast<Descriptor *>(queue.bytes);
    auto *available = reinterpret_cast<UInt16 *>(queue.bytes + queue.availableOffset);
    if (receiver) {
        for (UInt32 i = 0; i < queue.elements; ++i) {
            descriptors[i] = {queue.dataPhysical + static_cast<UInt64>(i) * queue.stride, static_cast<UInt32>(frameBytes), 2, 0};
            available[2 + i] = static_cast<UInt16>(i);
        }
        barrier(); available[1] = static_cast<UInt16>(queue.elements);
        queue.published = static_cast<UInt16>(queue.elements);
    }
    CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(queue.bytes), queue.size);
    CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(queue.data), static_cast<size_t>(total));
    return kIOReturnSuccess;
}

IOReturn TrustyVirtio::parseResource(size_t resourceBytes)
{
    if (resourceBytes < sizeof(ResourceTable)) { return kIOReturnBadArgument; }
    auto *header = reinterpret_cast<const ResourceTable *>(table);
    if (header->version != resourceVersion ||
        header->count > (resourceBytes - sizeof(ResourceTable)) / sizeof(UInt32)) { return kIOReturnBadArgument; }
    Vdev *device = nullptr;
    for (UInt32 index = 0; index < header->count; ++index) {
        UInt32 offset = header->offsets[index];
        if (offset > resourceBytes || resourceBytes - offset < sizeof(ResourceHeader)) { return kIOReturnBadArgument; }
        auto *entry = reinterpret_cast<ResourceHeader *>(table + offset);
        if (entry->type != resourceVdev) { continue; }
        if (resourceBytes - offset < sizeof(ResourceHeader) + sizeof(Vdev)) { return kIOReturnBadArgument; }
        auto *candidate = reinterpret_cast<Vdev *>(entry + 1);
        if (candidate->id != trustyIpcId) { continue; }
        if (candidate->queueCount < 2 ||
            candidate->configLength > resourceBytes - offset - sizeof(ResourceHeader) - sizeof(Vdev) ||
            resourceBytes - offset - sizeof(ResourceHeader) - sizeof(Vdev) - candidate->configLength < candidate->queueCount * sizeof(Vring)) { return kIOReturnBadArgument; }
        device = candidate;
        auto *rings = reinterpret_cast<Vring *>(device + 1);
        for (unsigned queue = 0; queue < 2; ++queue) {
            if (!rings[queue].elements || rings[queue].elements > UINT16_MAX ||
                (rings[queue].elements & (rings[queue].elements - 1)) ||
                !rings[queue].alignment ||
                (rings[queue].alignment & (rings[queue].alignment - 1))) { return kIOReturnBadArgument; }
        }
        break;
    }
    if (!device) { return kIOReturnBadArgument; }
    auto *rings = reinterpret_cast<Vring *>(device + 1);
    frameBytes = 4096;
    if (device->configLength) {
        if (device->configLength < sizeof(UInt32)) { return kIOReturnBadArgument; }
        UInt32 size;
        memcpy(&size, rings + device->queueCount, sizeof(size));
        frameBytes = size;
    }
    deviceNotify = device->notify;
    device->guestFeatures = 0;
    device->status = 7;
    lock = IOLockAlloc();
    queueCount = 2;
    queues = static_cast<Queue *>(IOMallocZero(sizeof(Queue) * queueCount));
    if (!lock || !queues) { releaseBuffers(); return kIOReturnNoMemory; }
    for (unsigned queue = 0; queue < 2; ++queue) {
        UInt32 availableOffset = rings[queue].elements * 16;
        UInt32 descriptorEnd = availableOffset + 6 + rings[queue].elements * 2;
        UInt32 aligned = (descriptorEnd + rings[queue].alignment - 1) & ~(rings[queue].alignment - 1);
        if (aligned < descriptorEnd || aligned > UINT32_MAX - 6 - rings[queue].elements * 8) { releaseBuffers(); return kIOReturnNoMemory; }
        UInt32 required = aligned + 6 + rings[queue].elements * 8;
        UInt32 bytes = PAGE_SIZE;
        while (bytes < required) { if (bytes > UINT32_MAX / 2) { releaseBuffers(); return kIOReturnNoMemory; } bytes *= 2; }
        queues[queue].memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes,
            UINT64_C(0xffffffff) & ~static_cast<UInt64>(rings[queue].alignment - 1));
        if (!queues[queue].memory) { releaseBuffers(); return kIOReturnNoMemory; }
        if (queues[queue].memory->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            queues[queue].memory->release(); queues[queue].memory = nullptr; releaseBuffers(); return kIOReturnNoMemory;
        }
        queues[queue].bytes = static_cast<UInt8 *>(queues[queue].memory->getBytesNoCopy());
        queues[queue].size = bytes;
        queues[queue].alignment = rings[queue].alignment;
        queues[queue].notify = rings[queue].notify;
        queues[queue].elements = rings[queue].elements;
        queues[queue].availableOffset = availableOffset;
        queues[queue].usedOffset = aligned;
        queues[queue].physical = queues[queue].memory->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        rings[queue].address = static_cast<UInt32>(queues[queue].physical);
        rings[queue].reserved = 0;
        IOReturn result = setupQueue(queues[queue], rings + queue, queue == 0);
        if (result != kIOReturnSuccess) { releaseBuffers(); return result; }
    }
    tableBytes = resourceBytes;
    return kIOReturnSuccess;
}

IOReturn TrustyVirtio::shutdown(UInt32 timeout)
{
    if (started) {
        SInt32 answer = 0;
        IOByteCount span = 0;
        UInt64 pa = tableMemory->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
        IOReturn status = secureCall(stopDevice, static_cast<UInt32>(pa) | 0x300,
                                     0x00ff0000, static_cast<UInt32>(tableBytes), timeout, answer);
        if (status != kIOReturnSuccess || answer) {
            smc->disable();
            return status != kIOReturnSuccess ? status : kIOReturnError;
        }
        started = false; exposed = false;
    }
    if (exposed) { smc->disable(); return kIOReturnOffline; }
    releaseBuffers();
    return kIOReturnSuccess;
}

void TrustyVirtio::releaseBuffers()
{
    if (queues) {
        for (unsigned index = 0; index < queueCount; ++index) {
            if (queues[index].buffers) { queues[index].buffers->complete(kIODirectionInOut); queues[index].buffers->release(); }
            if (queues[index].memory) { queues[index].memory->complete(kIODirectionInOut); queues[index].memory->release(); }
        }
        IOFree(queues, sizeof(Queue) * queueCount);
    }
    if (tableMemory) { tableMemory->complete(kIODirectionInOut); tableMemory->release(); tableMemory = nullptr; }
    if (lock) { IOLockFree(lock); }
    table = nullptr; tableBytes = frameBytes = queueCount = 0; queues = nullptr; lock = nullptr;
}

TrustyIpc::Transport TrustyVirtio::transport()
{
    return {this, send, receive};
}

IOReturn TrustyVirtio::send(void *context, const void *data, size_t length, UInt32 timeout)
{ return static_cast<TrustyVirtio *>(context)->sendFrame(data, length, timeout); }
IOReturn TrustyVirtio::receive(void *context, void *data, size_t *length, UInt32 timeout)
{ return static_cast<TrustyVirtio *>(context)->receiveFrame(data, length, timeout); }
IOReturn TrustyVirtio::kick(Queue &queue, UInt32 timeout)
{
    SInt32 answer = 0;
    IOReturn status = apiVersion >= 3
        ? smc->nop(kickQueueNop, deviceNotify, queue.notify, timeout, answer)
        : secureCall(kickQueue, deviceNotify, queue.notify, 0, timeout, answer);
    if (status == kIOReturnSuccess && apiVersion < 3 && answer) { status = kIOReturnError; }
    if (status != kIOReturnSuccess) {
        IOLog("SC9832ETrusty: %s kick failed status=0x%x result=%d vdev=%u queue=%u\n",
              &queue == &queues[0] ? "RX" : "TX", status, static_cast<int>(answer),
              static_cast<unsigned int>(deviceNotify), static_cast<unsigned int>(queue.notify));
    }
    return status;
}

IOReturn TrustyVirtio::sendFrame(const void *data, size_t length, UInt32 timeout)
{
    IOLockLock(lock);
    Queue &q = queues[1];
    if (q.inFlight) { IOLockUnlock(lock); return kIOReturnNotReady; }
    auto *available = reinterpret_cast<volatile UInt16 *>(q.bytes + q.availableOffset);
    auto *used = reinterpret_cast<volatile UInt16 *>(q.bytes + q.usedOffset);
    FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(q.bytes + q.availableOffset), 4);
    FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(q.bytes + q.usedOffset), 4);
    barrier();
    UInt16 availableBefore = available[1];
    UInt16 usedBefore = used[1];
    if (availableBefore != q.published || usedBefore != q.lastUsed) {
        IOLog("SC9832ETrusty: TX invalid published=%u avail=%u seen=%u used=%u\n",
                 static_cast<unsigned int>(q.published), static_cast<unsigned int>(availableBefore),
                 static_cast<unsigned int>(q.lastUsed), static_cast<unsigned int>(usedBefore));
        IOLockUnlock(lock);
        return kIOReturnBadMessageID;
    }
    memcpy(q.data, data, length);
    writeShared(q.data, length);
    auto *descriptors = reinterpret_cast<Descriptor *>(q.bytes);
    descriptors[0] = {q.dataPhysical, static_cast<UInt32>(length), 0, 0};
    writeShared(descriptors, sizeof(Descriptor));
    available[2 + (q.published % q.elements)] = 0;
    barrier();
    available[1] = ++q.published;
    writeShared(q.bytes, q.usedOffset);
    q.inFlight = true;
    UInt64 deadline;
    clock_interval_to_deadline(timeout, kMillisecondScale, &deadline);
    IOReturn status = kick(q, timeout);
    while (status == kIOReturnSuccess) {
        FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(q.bytes + q.usedOffset), q.size - q.usedOffset);
        barrier();
        if (static_cast<UInt16>(used[1] - q.lastUsed) > 1) { status = kIOReturnBadMessageID; break; }
        if (used[1] != q.lastUsed) {
            auto *entries = reinterpret_cast<volatile UsedEntry *>(q.bytes + q.usedOffset + 4);
            if (entries[q.lastUsed % q.elements].id != 0) { status = kIOReturnBadMessageID; break; }
            ++q.lastUsed; q.inFlight = false;
            bzero(q.data, length); writeShared(q.data, length);
            break;
        }
        UInt32 timeLeft = remaining(deadline);
        if (!timeLeft) { status = kIOReturnTimeout; break; }
        if (apiVersion >= 2) {
            SInt32 result = 0;
            status = smc->nop(0, 0, 0, timeLeft, result);
        } else {
            SInt32 answer = 0;
            status = secureCall(0x3c000001, 0, 0, 0, timeLeft, answer);
            if (status == kIOReturnSuccess && answer) { status = kIOReturnError; }
        }
        IOSleep(1);
    }
    if (status != kIOReturnSuccess) { IOLog("SC9832ETrusty: TX failed: 0x%x\n", status); }
    IOLockUnlock(lock);
    return status;
}

IOReturn TrustyVirtio::receiveFrame(void *data, size_t *length, UInt32 timeout)
{
    IOLockLock(lock);
    Queue &q = queues[0];
    UInt64 deadline; clock_interval_to_deadline(timeout, kMillisecondScale, &deadline);
    IOReturn status = kIOReturnSuccess;
    SInt32 nopResult = 0;
    for (;;) {
        auto *used = reinterpret_cast<volatile UInt16 *>(q.bytes + q.usedOffset);
        FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(q.bytes + q.usedOffset), q.size - q.usedOffset);
        barrier();
        if (static_cast<UInt16>(used[1] - q.lastUsed) > q.elements) { status = kIOReturnBadMessageID; break; }
        if (used[1] != q.lastUsed) {
            auto *entries = reinterpret_cast<volatile UsedEntry *>(q.bytes + q.usedOffset + 4);
            UInt32 id = entries[q.lastUsed % q.elements].id;
            UInt32 count = entries[q.lastUsed % q.elements].length;
            if (id >= q.elements) { status = kIOReturnBadMessageID; break; }
            bool oversized = count > frameBytes || count > *length;
            if (!oversized) {
                UInt8 *buffer = q.data + id * q.stride;
                FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(buffer), frameBytes);
                barrier(); memcpy(data, buffer, count); *length = count;
            } else {
                IOLog("SC9832ETrusty: dropping oversized RX frame=%u\n", static_cast<unsigned int>(count));
            }
            ++q.lastUsed;
            auto *available = reinterpret_cast<volatile UInt16 *>(q.bytes + q.availableOffset);
            available[2 + (q.published % q.elements)] = static_cast<UInt16>(id);
            barrier(); available[1] = ++q.published;
            writeShared(q.bytes + q.availableOffset, 4 + q.elements * sizeof(UInt16));
            UInt32 timeLeft = remaining(deadline);
            status = timeLeft ? kick(q, timeLeft) : kIOReturnTimeout;
            if (status == kIOReturnSuccess && oversized) { continue; }
            break;
        }
        UInt32 timeLeft = remaining(deadline);
        if (!timeLeft) { status = kIOReturnTimeout; break; }
        if (apiVersion >= 2) {
            status = smc->nop(0, 0, 0, timeLeft, nopResult);
            if (status != kIOReturnSuccess) { break; }
        } else {
            SInt32 answer = 0;
            status = secureCall(0x3c000001, 0, 0, 0, timeLeft, answer);
            if (status != kIOReturnSuccess || answer) { status = kIOReturnError; break; }
        }
        IOSleep(1);
    }
    if (status != kIOReturnSuccess) {
        auto *available = reinterpret_cast<volatile UInt16 *>(q.bytes + q.availableOffset);
        auto *used = reinterpret_cast<volatile UInt16 *>(q.bytes + q.usedOffset);
        FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(used), sizeof(UInt16) * 2);
        barrier();
        IOLog("SC9832ETrusty: RX failed: 0x%x avail=%u used=%u seen=%u NOP=%d\n", status,
              static_cast<unsigned>(available[1]), static_cast<unsigned>(used[1]),
              static_cast<unsigned>(q.lastUsed), static_cast<int>(nopResult));
    }
    IOLockUnlock(lock);
    return status;
}
