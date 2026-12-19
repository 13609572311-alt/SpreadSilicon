// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSObject.h>

class IOHIDEvent;
class IOHIDEventDriver : public IOService {
    OSDeclareAbstractStructors(IOHIDEventDriver)
    alignas(IOService) uint8_t state[0xa0 - sizeof(IOService)];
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
    bool didTerminate(IOService *, IOOptionBits, bool *) override;
    IOReturn setProperties(OSObject *) override;
    void close(IOService *, IOOptionBits = 0) override;
    virtual void preserved344() __asm__("IOHIDEventDriverBaseSlot344");
    virtual void preserved348() __asm__("IOHIDEventDriverBaseSlot348");
    virtual void preserved34c() __asm__("IOHIDEventDriverBaseSlot34c");
    virtual void preserved350() __asm__("IOHIDEventDriverBaseSlot350");
    virtual void preserved354() __asm__("IOHIDEventDriverBaseSlot354");
    virtual void preserved358() __asm__("IOHIDEventDriverBaseSlot358");
    virtual void preserved35c() __asm__("IOHIDEventDriverBaseSlot35c");
    virtual void preserved360() __asm__("IOHIDEventDriverBaseSlot360");
    virtual void preserved364() __asm__("IOHIDEventDriverBaseSlot364");
    virtual void preserved368() __asm__("IOHIDEventDriverBaseSlot368");
    virtual void preserved36c() __asm__("IOHIDEventDriverBaseSlot36c");
    virtual void preserved370() __asm__("IOHIDEventDriverBaseSlot370");
    virtual void preserved374() __asm__("IOHIDEventDriverBaseSlot374");
    virtual void preserved378() __asm__("IOHIDEventDriverBaseSlot378");
    virtual void preserved37c() __asm__("IOHIDEventDriverBaseSlot37c");
    virtual void preserved380() __asm__("IOHIDEventDriverBaseSlot380");
    virtual void preserved384() __asm__("IOHIDEventDriverBaseSlot384");
    virtual void preserved388() __asm__("IOHIDEventDriverBaseSlot388");
    virtual void preserved38c() __asm__("IOHIDEventDriverBaseSlot38c");
    virtual void preserved390() __asm__("IOHIDEventDriverBaseSlot390");
    virtual void preserved394() __asm__("IOHIDEventDriverBaseSlot394");
    virtual void preserved398() __asm__("IOHIDEventDriverBaseSlot398");
    virtual void preserved39c() __asm__("IOHIDEventDriverBaseSlot39c");
    virtual void preserved3a0() __asm__("IOHIDEventDriverBaseSlot3a0");
    virtual void preserved3a4() __asm__("IOHIDEventDriverBaseSlot3a4");
    virtual void preserved3a8() __asm__("IOHIDEventDriverBaseSlot3a8");
    virtual void preserved3ac() __asm__("IOHIDEventDriverBaseSlot3ac");
    virtual void preserved3b0() __asm__("IOHIDEventDriverBaseSlot3b0");
    virtual void preserved3b4() __asm__("IOHIDEventDriverBaseSlot3b4");
    virtual void preserved3b8() __asm__("IOHIDEventDriverBaseSlot3b8");
    virtual void preserved3bc() __asm__("IOHIDEventDriverBaseSlot3bc");
    virtual void preserved3c0() __asm__("IOHIDEventDriverBaseSlot3c0");
    virtual void preserved3c4() __asm__("IOHIDEventDriverBaseSlot3c4");
    virtual IOHIDEvent *copyEvent(uint32_t, IOHIDEvent * = nullptr, IOOptionBits = 0) __asm__("IOHIDEventDriverBaseSlot3c8");
    virtual void preserved3cc() __asm__("IOHIDEventDriverBaseSlot3cc");
    virtual void preserved3d0() __asm__("IOHIDEventDriverBaseSlot3d0");
    virtual void preserved3d4() __asm__("IOHIDEventDriverBaseSlot3d4");
    virtual void preserved3d8() __asm__("IOHIDEventDriverBaseSlot3d8");
    virtual void preserved3dc() __asm__("IOHIDEventDriverBaseSlot3dc");
    virtual void preserved3e0() __asm__("IOHIDEventDriverBaseSlot3e0");
    virtual void preserved3e4() __asm__("IOHIDEventDriverBaseSlot3e4");
    virtual void preserved3e8() __asm__("IOHIDEventDriverBaseSlot3e8");
    virtual void preserved3ec() __asm__("IOHIDEventDriverBaseSlot3ec");
    virtual void preserved3f0() __asm__("IOHIDEventDriverBaseSlot3f0");
    virtual void preserved3f4() __asm__("IOHIDEventDriverBaseSlot3f4");
    virtual void preserved3f8() __asm__("IOHIDEventDriverBaseSlot3f8");
    virtual void preserved3fc() __asm__("IOHIDEventDriverBaseSlot3fc");
    virtual void preserved400() __asm__("IOHIDEventDriverBaseSlot400");
    virtual void preserved404() __asm__("IOHIDEventDriverBaseSlot404");
    virtual void preserved408() __asm__("IOHIDEventDriverBaseSlot408");
};
static_assert(sizeof(IOHIDEventDriver) == 0xa0, "IOHIDEventDriver ARMv7k ABI");
