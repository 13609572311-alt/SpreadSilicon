// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/hid/IOHIDDeviceTypes.h>
#include <libkern/c++/OSString.h>

class IOHIDDevice : public IOService {
    OSDeclareAbstractStructors(IOHIDDevice)
    alignas(IOService) UInt8 privateState[0x80 - sizeof(IOService)];
public:
    kern_return_t Dispatch(const IORPC) override;
    bool init(OSDictionary * = nullptr) override;
    void free() override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool handleOpen(IOService *, IOOptionBits, void *) override;
    void handleClose(IOService *, IOOptionBits) override;
    bool handleIsOpen(const IOService *) const override;
    bool matchPropertyTable(OSDictionary *, SInt32 *) override;
    IOReturn message(UInt32, IOService *, void *) override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
    using IOService::setProperty;
    bool setProperty(const OSSymbol *, OSObject *) override;
protected:
    // Unused methods.
    virtual void preserved344() __asm__("IOHIDDeviceBaseSlot344");
    virtual void preserved348() __asm__("IOHIDDeviceBaseSlot348");
    virtual void preserved34c() __asm__("IOHIDDeviceBaseSlot34c");
    virtual OSString *newTransportString() const;
    virtual void preserved354() __asm__("IOHIDDeviceBaseSlot354");
    virtual OSString *newProductString() const;
    virtual void preserved35c() __asm__("IOHIDDeviceBaseSlot35c");
    virtual void preserved360() __asm__("IOHIDDeviceBaseSlot360");
    virtual void preserved364() __asm__("IOHIDDeviceBaseSlot364");
    virtual void preserved368() __asm__("IOHIDDeviceBaseSlot368");
    virtual void preserved36c() __asm__("IOHIDDeviceBaseSlot36c");
    virtual void preserved370() __asm__("IOHIDDeviceBaseSlot370");
    virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const = 0;
    virtual IOReturn handleReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits)
        __asm__("IOHIDDeviceBaseSlot378");
    virtual IOReturn getReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits)
        __asm__("IOHIDDeviceBaseSlot37c");
    virtual void preserved380() __asm__("IOHIDDeviceBaseSlot380");
    virtual void preserved384() __asm__("IOHIDDeviceBaseSlot384");
    virtual void preserved388() __asm__("IOHIDDeviceBaseSlot388");
    virtual void preserved38c() __asm__("IOHIDDeviceBaseSlot38c");
    virtual void preserved390() __asm__("IOHIDDeviceBaseSlot390");
    virtual void preserved394() __asm__("IOHIDDeviceBaseSlot394");
    virtual void preserved398() __asm__("IOHIDDeviceBaseSlot398");
    virtual void preserved39c() __asm__("IOHIDDeviceBaseSlot39c");
    virtual void preserved3a0() __asm__("IOHIDDeviceBaseSlot3a0");
    virtual void preserved3a4() __asm__("IOHIDDeviceBaseSlot3a4");
    virtual IOReturn getReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits, UInt32, IOHIDCompletion *)
        __asm__("IOHIDDeviceBaseSlot3a8");
    virtual void preserved3ac() __asm__("IOHIDDeviceBaseSlot3ac");
    virtual void preserved3b0() __asm__("IOHIDDeviceBaseSlot3b0");
    virtual void preserved3b4() __asm__("IOHIDDeviceBaseSlot3b4");
    virtual void preserved3b8() __asm__("IOHIDDeviceBaseSlot3b8");
    virtual void preserved3bc() __asm__("IOHIDDeviceBaseSlot3bc");
    virtual void preserved3c0() __asm__("IOHIDDeviceBaseSlot3c0");
    virtual void preserved3c4() __asm__("IOHIDDeviceBaseSlot3c4");
    virtual void preserved3c8() __asm__("IOHIDDeviceBaseSlot3c8");
    virtual void preserved3cc() __asm__("IOHIDDeviceBaseSlot3cc");
    virtual void preserved3d0() __asm__("IOHIDDeviceBaseSlot3d0");
    virtual void preserved3d4() __asm__("IOHIDDeviceBaseSlot3d4");
};

static_assert(sizeof(void *) == 4, "IOHIDDevice requires the ARM32 ABI");
static_assert(sizeof(IOHIDDevice) == 0x80, "IOHIDDevice ABI");
