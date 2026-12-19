// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSString.h>

struct IOHIDCompletion {
    void *target;
    void (*action)(void *, void *, IOReturn, UInt32);
    void *parameter;
};

class IOHIDDevice : public IOService {
    OSDeclareAbstractStructors(IOHIDDevice)
    UInt8 privateState[0xd0 - sizeof(IOService)];
public:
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
protected:
    virtual void preserved538() __asm__("IOHIDDeviceBaseSlot538");
    virtual void preserved540() __asm__("IOHIDDeviceBaseSlot540");
    virtual void preserved548() __asm__("IOHIDDeviceBaseSlot548");
    virtual OSString *newTransportString() const;
    virtual void preserved558() __asm__("IOHIDDeviceBaseSlot558");
    virtual OSString *newProductString() const;
    virtual void preserved568() __asm__("IOHIDDeviceBaseSlot568");
    virtual void preserved570() __asm__("IOHIDDeviceBaseSlot570");
    virtual void preserved578() __asm__("IOHIDDeviceBaseSlot578");
    virtual void preserved580() __asm__("IOHIDDeviceBaseSlot580");
    virtual void preserved588() __asm__("IOHIDDeviceBaseSlot588");
    virtual void preserved590() __asm__("IOHIDDeviceBaseSlot590");
    virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const = 0;
    virtual IOReturn handleReport(IOMemoryDescriptor *, UInt32, IOOptionBits) __asm__("IOHIDDeviceBaseSlot5a0");
    virtual IOReturn getReport(IOMemoryDescriptor *, UInt32, IOOptionBits) __asm__("IOHIDDeviceBaseSlot5a8");
    virtual void preserved5b0() __asm__("IOHIDDeviceBaseSlot5b0");
    virtual void preserved5b8() __asm__("IOHIDDeviceBaseSlot5b8");
    virtual void preserved5c0() __asm__("IOHIDDeviceBaseSlot5c0");
    virtual void preserved5c8() __asm__("IOHIDDeviceBaseSlot5c8");
    virtual void preserved5d0() __asm__("IOHIDDeviceBaseSlot5d0");
    virtual void preserved5d8() __asm__("IOHIDDeviceBaseSlot5d8");
    virtual void preserved5e0() __asm__("IOHIDDeviceBaseSlot5e0");
    virtual void preserved5e8() __asm__("IOHIDDeviceBaseSlot5e8");
    virtual void preserved5f0() __asm__("IOHIDDeviceBaseSlot5f0");
    virtual void preserved5f8() __asm__("IOHIDDeviceBaseSlot5f8");
    virtual IOReturn getReport(IOMemoryDescriptor *, UInt32, IOOptionBits, UInt32, IOHIDCompletion *)
        __asm__("IOHIDDeviceBaseSlot600");
    virtual void preserved608() __asm__("IOHIDDeviceBaseSlot608");
    virtual void preserved610() __asm__("IOHIDDeviceBaseSlot610");
    virtual void preserved618() __asm__("IOHIDDeviceBaseSlot618");
    virtual void preserved620() __asm__("IOHIDDeviceBaseSlot620");
    virtual void preserved628() __asm__("IOHIDDeviceBaseSlot628");
    virtual void preserved630() __asm__("IOHIDDeviceBaseSlot630");
    virtual void preserved638() __asm__("IOHIDDeviceBaseSlot638");
    virtual void preserved640() __asm__("IOHIDDeviceBaseSlot640");
    virtual void preserved648() __asm__("IOHIDDeviceBaseSlot648");
};

static_assert(sizeof(IOHIDDevice) == 0xd0, "IOHIDDevice ABI");
