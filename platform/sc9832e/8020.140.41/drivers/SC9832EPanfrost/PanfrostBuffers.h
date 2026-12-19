// SPDX-License-Identifier: GPL-2.0
#ifndef SC9832E_PANFROST_BUFFERS_H
#define SC9832E_PANFROST_BUFFERS_H

#include "PanfrostGpu.h"
#include "PanfrostPageTable.h"
#include <IOKit/IOBufferMemoryDescriptor.h>

class PanfrostBuffers {
    struct Backing {
        Backing *next;
        IOMemoryDescriptor *memory;
        IOMemoryMap *mapping;
        void *bytes;
        uint32_t offset, size;
        bool readOnly;
    };
    struct Buffer {
        Buffer *next;
        Backing *backing;
        OSObject *surface;
        uint64_t address;
        uint32_t handle, size, flags;
        uint32_t pending;
        IOReturn completion;
        bool imported, callerReservation;
    };
    Buffer *buffers = nullptr;
    panfrost_page_table *table = nullptr;
    const panfrost_gpu_io *io = nullptr;
    uint32_t addressSpace = 0, nextHandle = 1;
    uint64_t physicalLimit = 0;
    bool failed = false;
    Buffer *find(uint32_t handle) const;
    IOReturn reserveAddress(uint32_t bytes, uint32_t flags, Buffer *&, uint64_t alignment = 4096,
                            uint64_t requestedAddress = 0, uint64_t addressLimit = UINT64_C(1) << 32);
    IOReturn allocateBacking(Buffer *, uint32_t offset, uint32_t bytes);
    IOReturn mapBacking(Buffer *, Backing *, uint32_t offset, uint32_t bytes);
    void releaseBacking(Buffer *);
    IOReturn unmap(uint64_t address, uint32_t bytes);

public:
    // The device gate serializes each task namespace; submissions pin every live buffer.
    bool initialize(panfrost_page_table *, const panfrost_gpu_io *, uint32_t addressSpace);
    IOReturn create(uint32_t &size, uint32_t flags, uint32_t &handle, uint64_t &address);
    IOReturn fault(uint64_t address);
    IOReturn importSurface(OSObject *, IOMemoryDescriptor *, uint32_t &handle, uint64_t &address,
                           uint32_t &size, bool &readOnly);
    IOReturn importMemory(OSObject *, IOMemoryDescriptor *, uint32_t flags, uint32_t &handle,
                          uint64_t &address, uint32_t &size, bool readOnly = false);
    IOReturn reserveImported(uint32_t size, uint64_t alignment, uint64_t requestedAddress,
                             uint32_t &handle, uint64_t &address);
    IOReturn mapImported(uint32_t handle, OSObject *, IOMemoryDescriptor *, bool readOnly = false);
    IOReturn unmapImported(uint32_t handle);
    IOReturn close(uint32_t handle, bool owner = false);
    IOMemoryDescriptor *copyDescriptor(uint32_t handle, bool &readOnly) const;
    IOReturn offset(uint32_t handle, uint64_t &address) const;
    IOReturn reserve(const uint32_t *handles, uint32_t count, uint64_t chain);
    void prepareGpu(const uint32_t *handles, uint32_t count);
    void complete(const uint32_t *handles, uint32_t count, IOReturn result, bool executed);
    IOReturn waitStatus(uint32_t handle) const;
    // Destroy after disabling the hardware AS or completing reset; this releases physical backing pages.
    void destroy();
    bool lost() const { return failed; }
};
#endif
