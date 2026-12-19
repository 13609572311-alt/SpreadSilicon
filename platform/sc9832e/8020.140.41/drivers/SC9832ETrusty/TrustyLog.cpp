// SPDX-License-Identifier: GPL-2.0-only
#include "TrustyLog.h"
extern "C" {
#include <arm/caches_internal.h>
}

namespace {
constexpr UInt32 sharedLogVersion = 0x33000000;
constexpr UInt32 sharedLogAdd = 0x33000001;
constexpr UInt32 sharedLogRemove = 0x33000002;
constexpr UInt32 logApiVersion = 1;
constexpr size_t logBufferSize = PAGE_SIZE * 4;

struct LogHeader {
    volatile UInt32 alloc;
    volatile UInt32 put;
    volatile UInt32 size;
};
}

IOReturn TrustyLog::initialize(TrustySmc &controller, UInt32 timeoutMilliseconds,
                               TrustySmc::WaitForIdle wait, void *context)
{
    smc = &controller;
    waitForIdle = wait;
    idleContext = context;
    SInt32 result = 0;
    IOReturn status = smc->call(sharedLogVersion, logApiVersion, 0, 0,
                                timeoutMilliseconds, waitForIdle, idleContext, result);
    if (status != kIOReturnSuccess) { return status; }
    if (result == -1 || (result >= 0 && result != static_cast<SInt32>(logApiVersion))) {
        return kIOReturnUnsupported;
    }
    if (result < 0) {
        IOLog("SC9832ETrusty: secure log version failed: %d\n", static_cast<int>(result));
        return kIOReturnError;
    }
    memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, logBufferSize, UINT64_C(0xfffff000));
    if (!memory) { return kIOReturnNoMemory; }
    status = memory->prepare(kIODirectionInOut);
    if (status != kIOReturnSuccess) {
        memory->release();
        memory = nullptr;
        return status;
    }
    bytes = static_cast<UInt8 *>(memory->getBytesNoCopy());
    physical = memory->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    bzero(bytes, logBufferSize);
    CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(bytes), logBufferSize);
    __asm__ volatile("dmb sy" ::: "memory");
    exposed = true;
    result = 0;
    status = smc->call(sharedLogAdd, static_cast<UInt32>(physical),
                       static_cast<UInt32>(physical >> 32), logBufferSize,
                       timeoutMilliseconds, waitForIdle, idleContext, result);
    if (status != kIOReturnSuccess || result < 0) {
        IOLog("SC9832ETrusty: secure log add failed: status=0x%x result=%d\n",
              status, static_cast<int>(result));
        return status != kIOReturnSuccess ? status : kIOReturnError;
    }
    registered = true;
    return kIOReturnSuccess;
}

void TrustyLog::dump()
{
    if (!exposed) { return; }
    FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(bytes), logBufferSize);
    __asm__ volatile("dmb sy" ::: "memory");
    auto *header = reinterpret_cast<LogHeader *>(bytes);
    UInt32 size = header->size;
    UInt32 put = header->put;
    __asm__ volatile("dmb sy" ::: "memory");
    UInt32 alloc = header->alloc;
    if (!size || (size & (size - 1)) || size > logBufferSize - sizeof(LogHeader)) {
        IOLog("SC9832ETrusty: invalid secure log size %u\n", static_cast<unsigned int>(size));
        return;
    }
    UInt32 get = readOffset;
    if (alloc - get > size) { get = alloc - size; }
    if (put - get > size) {
        IOLog("SC9832ETrusty: invalid secure log positions\n");
        return;
    }
    bool truncated = get != readOffset;
    auto *data = reinterpret_cast<volatile UInt8 *>(bytes + sizeof(LogHeader));
    if (get == put) {
        IOLog("SC9832ETrusty: secure log empty\n");
        readOffset = put;
        return;
    }
    IOLog("SC9832ETrusty: secure log%s:\n", truncated ? " (tail)" : "");
    while (get != put) {
        UInt32 lineStart = get;
        char line[129];
        size_t length = 0;
        while (get != put && length < sizeof(line) - 1) {
            UInt8 c = data[get & (size - 1)];
            ++get;
            if (c == '\n') { break; }
            if (c == '\r') { continue; }
            line[length++] = c >= 0x20 && c <= 0x7e ? static_cast<char>(c) : '.';
        }
        __asm__ volatile("dmb sy" ::: "memory");
        FlushPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(bytes), sizeof(LogHeader));
        __asm__ volatile("dmb sy" ::: "memory");
        if (header->alloc - lineStart > size) {
            IOLog("SC9832ETrusty: secure log overwritten during read\n");
            return;
        }
        line[length] = '\0';
        IOLog("TrustOS: %s\n", line);
    }
    readOffset = get;
}

IOReturn TrustyLog::shutdown(UInt32 timeoutMilliseconds)
{
    if (!memory) { return kIOReturnSuccess; }
    if (exposed && !registered) {
        smc->disable();
        return kIOReturnOffline;
    }
    if (registered) {
        SInt32 result = 0;
        IOReturn status = smc->call(sharedLogRemove, static_cast<UInt32>(physical),
                                    static_cast<UInt32>(physical >> 32), 0,
                                    timeoutMilliseconds, waitForIdle, idleContext, result);
        if (status != kIOReturnSuccess || result != 0) {
            IOLog("SC9832ETrusty: secure log remove failed: status=0x%x result=%d\n",
                  status, static_cast<int>(result));
            dump();
            smc->disable();
            return status != kIOReturnSuccess ? status : kIOReturnError;
        }
        registered = false;
        exposed = false;
    }
    releaseMemory();
    return kIOReturnSuccess;
}

void TrustyLog::releaseMemory()
{
    if (memory) {
        memory->complete(kIODirectionInOut);
        memory->release();
    }
    memory = nullptr;
    bytes = nullptr;
    physical = 0;
    readOffset = 0;
}
