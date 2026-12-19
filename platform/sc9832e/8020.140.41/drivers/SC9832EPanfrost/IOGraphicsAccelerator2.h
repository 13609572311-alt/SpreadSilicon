// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "IOAcceleratorES.h"
#include <IOKit/IOUserClient.h>

class IOAccelEventMachine2;
class IOAccelTask;
class IOAccelShared2;
class IOAccelSysMemory;
class IOAccelMemory;
class IOAccelMemoryMap;
class IOAccelResource2;
class IOAccelDevice2;
class IOAccelSharedUserClient2;

class IOGraphicsAccelerator2 : public IOAcceleratorES {
    OSDeclareAbstractStructors(IOGraphicsAccelerator2)
    alignas(IOAcceleratorES) uint8_t state[0x868 - sizeof(IOAcceleratorES)];
public:
    void free() override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn message(UInt32, IOService *, void * = nullptr) override;
    IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) override;
    IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) override;
    IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) override;
    virtual void reserved344() __asm__("PanfrostAcceleratorSlot344");
    virtual void reserved348() __asm__("PanfrostAcceleratorSlot348");
    virtual void reserved34c() __asm__("PanfrostAcceleratorSlot34c");
    virtual void reserved350() __asm__("PanfrostAcceleratorSlot350");
    virtual IOMemoryDescriptor *copyDeviceSharedMemory(uint32_t *) = 0;
    virtual IOAccelEventMachine2 *createEventMachine();
    virtual IOAccelEventMachine2 *allocateEventMachine() = 0;
    virtual void reserved360() __asm__("PanfrostAcceleratorSlot360");
    virtual void reserved364() __asm__("PanfrostAcceleratorSlot364");
    virtual void reserved368() __asm__("PanfrostAcceleratorSlot368");
    virtual void reserved36c() __asm__("PanfrostAcceleratorSlot36c");
    virtual IOAccelShared2 *createShared(task_t);
    virtual IOAccelSysMemory *createSystemMemory();
    virtual IOAccelMemoryMap *createMemoryMap(IOAccelTask *, IOAccelMemory *, uint32_t);
    virtual void reserved37c() __asm__("PanfrostAcceleratorSlot37c");
    virtual void reserved380() __asm__("PanfrostAcceleratorSlot380");
    virtual void reserved384() __asm__("PanfrostAcceleratorSlot384");
    virtual void reserved388() __asm__("PanfrostAcceleratorSlot388");
    virtual void reserved38c() __asm__("PanfrostAcceleratorSlot38c");
    virtual OSObject *createNamespace(task_t, OSObject *);
    virtual uint32_t sharedNamespaceLimit();
    virtual void reserved398() __asm__("PanfrostAcceleratorSlot398");
    virtual void reserved39c() __asm__("PanfrostAcceleratorSlot39c");
    virtual void reserved3a0() __asm__("PanfrostAcceleratorSlot3a0");
    virtual void reserved3a4() __asm__("PanfrostAcceleratorSlot3a4");
    virtual void reserved3a8() __asm__("PanfrostAcceleratorSlot3a8");
    virtual void reserved3ac() __asm__("PanfrostAcceleratorSlot3ac");
    virtual void reserved3b0() __asm__("PanfrostAcceleratorSlot3b0");
    virtual void reserved3b4() __asm__("PanfrostAcceleratorSlot3b4");
    virtual void reserved3b8() __asm__("PanfrostAcceleratorSlot3b8");
    virtual void reserved3bc() __asm__("PanfrostAcceleratorSlot3bc");
    virtual void reserved3c0() __asm__("PanfrostAcceleratorSlot3c0");
    virtual void reserved3c4() __asm__("PanfrostAcceleratorSlot3c4");
    virtual void reserved3c8() __asm__("PanfrostAcceleratorSlot3c8");
    virtual IOAccelTask *createTask() = 0;
    virtual void fillConfiguration(void *) = 0;
    virtual void reserved3d4() __asm__("PanfrostAcceleratorSlot3d4");
    virtual bool configureDevice(IOService *) = 0;
    virtual void unconfigureDevice(IOService *) = 0;
    virtual IOAccelTask *createKernelTask() = 0;
    virtual void reserved3e4() __asm__("PanfrostAcceleratorSlot3e4");
    virtual void reserved3e8() __asm__("PanfrostAcceleratorSlot3e8");
    virtual IOAccelShared2 *allocateShared();
    virtual IOAccelSharedUserClient2 *allocateSharedClient();
    virtual IOAccelDevice2 *allocateDeviceClient();
    virtual OSObject *allocateChannel() = 0;
    virtual void reserved3fc() __asm__("PanfrostAcceleratorSlot3fc");
    virtual void reserved400() __asm__("PanfrostAcceleratorSlot400");
    virtual void reserved404() __asm__("PanfrostAcceleratorSlot404");
    virtual IOAccelSysMemory *allocateSystemMemory() = 0;
    virtual OSObject *allocateDeviceMemory() = 0;
    virtual IOAccelResource2 *allocateResource() = 0;
    virtual void reserved414() __asm__("PanfrostAcceleratorSlot414");
    virtual void reserved418() __asm__("PanfrostAcceleratorSlot418");
    virtual IOAccelMemoryMap *allocateMemoryMap() = 0;
    virtual void reserved420() __asm__("PanfrostAcceleratorSlot420");
    virtual void reserved424() __asm__("PanfrostAcceleratorSlot424");
    virtual void reserved428() __asm__("PanfrostAcceleratorSlot428");
    virtual void reserved42c() __asm__("PanfrostAcceleratorSlot42c");
    virtual void reserved430() __asm__("PanfrostAcceleratorSlot430");
};
static_assert(sizeof(IOGraphicsAccelerator2) == 0x868, "IOGraphicsAccelerator2 ARMv7k ABI");
