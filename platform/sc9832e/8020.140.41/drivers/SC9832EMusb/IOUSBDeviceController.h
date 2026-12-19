// SPDX-License-Identifier: BSD-2-Clause
#ifndef SC9832E_USB_DEVICE_CONTROLLER_H
#define SC9832E_USB_DEVICE_CONTROLLER_H

#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSArray.h>
#include <stddef.h>

struct SC9832EUsbRequest {
    UInt32 endpoint;
    IOMemoryDescriptor *memory;
    UInt32 reserved08;
    UInt32 reserved0c;
    SC9832EUsbRequest *next;
    IOReturn status;
    UInt32 timeoutMs;
    UInt8 isochronous;
    UInt8 suppressFree;
    UInt8 reserved1e[2];
    UInt64 traceSequence;
    IOByteCount length;
    IOByteCount actual;
    void *target;
    void (*action)(void *, void *, IOReturn, UInt32);
    void *parameter;
    UInt32 reserved3c;
};

static_assert(sizeof(void *) == 4, "USB controller requires the ARM32 ABI");
static_assert(sizeof(SC9832EUsbRequest) == 0x40, "USB request ABI");
static_assert(offsetof(SC9832EUsbRequest, memory) == 0x04, "USB memory ABI");
static_assert(offsetof(SC9832EUsbRequest, next) == 0x10, "USB queue ABI");
static_assert(offsetof(SC9832EUsbRequest, status) == 0x14, "USB status ABI");
static_assert(offsetof(SC9832EUsbRequest, timeoutMs) == 0x18, "USB timeout ABI");
static_assert(offsetof(SC9832EUsbRequest, isochronous) == 0x1c, "USB transfer type ABI");
static_assert(offsetof(SC9832EUsbRequest, suppressFree) == 0x1d, "USB request ownership ABI");
static_assert(offsetof(SC9832EUsbRequest, traceSequence) == 0x20, "USB trace sequence ABI");
static_assert(offsetof(SC9832EUsbRequest, length) == 0x28, "USB length ABI");
static_assert(offsetof(SC9832EUsbRequest, actual) == 0x2c, "USB completion ABI");
static_assert(offsetof(SC9832EUsbRequest, target) == 0x30, "USB callback target ABI");
static_assert(offsetof(SC9832EUsbRequest, action) == 0x34, "USB callback ABI");
static_assert(offsetof(SC9832EUsbRequest, parameter) == 0x38, "USB callback parameter ABI");

// Private slots follow the ARMv7k IOUSBDeviceFamily 2.0.0 vtable.
class IOUSBDeviceController : public IOService {
    OSDeclareAbstractStructors(IOUSBDeviceController)
    alignas(IOService) UInt8 privateState[0x170 - sizeof(IOService)];

public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn setProperties(OSObject *) override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;

protected:
    virtual void preserved344() __asm__("SC9832EUsbBaseSlot344");
    virtual void preserved348() __asm__("SC9832EUsbBaseSlot348");
    virtual void preserved34c() __asm__("SC9832EUsbBaseSlot34c");
    virtual void preserved350() __asm__("SC9832EUsbBaseSlot350");
    virtual void preserved354() __asm__("SC9832EUsbBaseSlot354");
    virtual void preserved358() __asm__("SC9832EUsbBaseSlot358");
    virtual void preserved35c() __asm__("SC9832EUsbBaseSlot35c");
    virtual void handlePlatformPanic(UInt32) = 0;
    virtual void preserved364() __asm__("SC9832EUsbBaseSlot364");
    virtual IOReturn goOnBus(bool) = 0;
    virtual void preserved36c() __asm__("SC9832EUsbBaseSlot36c");
    virtual bool connectedWithAccessoryCable() = 0;
    virtual void handleStallEndpoint(UInt32, bool) = 0;
    virtual void handleAbortEndpoint(UInt32) = 0;
    virtual IOReturn prepareAddress(UInt32) = 0;
    virtual IOReturn commitAddress(UInt32) = 0;
    virtual SInt32 getConnectionSpeed() = 0;
    virtual IOReturn provideEndpointIDsForConfiguration(OSArray *, UInt8 *) = 0;
    virtual void prepareConfiguration(OSArray *) = 0;
    virtual IOReturn activateEndpoint(UInt32, UInt32, UInt32, UInt32) = 0;
    virtual IOReturn deactivateEndpoint(UInt32) = 0;
    virtual IOBufferMemoryDescriptor *allocateBuffer(IOOptionBits, UInt64) = 0;
    virtual void preserved39c() __asm__("SC9832EUsbBaseSlot39c");
    virtual void preserved3a0() __asm__("SC9832EUsbBaseSlot3a0");
    virtual bool isEndpointStalled(UInt32) = 0;
    virtual void resetEndpointDataToggle(UInt32) = 0;
    virtual void preserved3ac() __asm__("SC9832EUsbBaseSlot3ac");
    virtual void preserved3b0() __asm__("SC9832EUsbBaseSlot3b0");
    virtual void preserved3b4() __asm__("SC9832EUsbBaseSlot3b4");
    virtual void preserved3b8() __asm__("SC9832EUsbBaseSlot3b8");
    virtual void reconnect() = 0;
    virtual void preserved3c0() __asm__("SC9832EUsbBaseSlot3c0");
    virtual void preserved3c4() __asm__("SC9832EUsbBaseSlot3c4");
    virtual IOReturn doRemoteWakeGated() = 0;
    virtual void preserved3cc() __asm__("SC9832EUsbBaseSlot3cc");
    virtual void preserved3d0() __asm__("SC9832EUsbBaseSlot3d0");
    virtual void preserved3d4() __asm__("SC9832EUsbBaseSlot3d4");
    virtual void preserved3d8() __asm__("SC9832EUsbBaseSlot3d8");
    virtual void preserved3dc() __asm__("SC9832EUsbBaseSlot3dc");
    virtual void preserved3e0() __asm__("SC9832EUsbBaseSlot3e0");
    virtual void preserved3e4() __asm__("SC9832EUsbBaseSlot3e4");
    virtual void preserved3e8() __asm__("SC9832EUsbBaseSlot3e8");
    virtual void preserved3ec() __asm__("SC9832EUsbBaseSlot3ec");
    virtual void preserved3f0() __asm__("SC9832EUsbBaseSlot3f0");
    virtual void preserved3f4() __asm__("SC9832EUsbBaseSlot3f4");
    virtual void preserved3f8() __asm__("SC9832EUsbBaseSlot3f8");
    virtual void preserved3fc() __asm__("SC9832EUsbBaseSlot3fc");
    virtual void preserved400() __asm__("SC9832EUsbBaseSlot400");
    virtual void preserved404() __asm__("SC9832EUsbBaseSlot404");
    virtual void preserved408() __asm__("SC9832EUsbBaseSlot408");
    virtual void preserved40c() __asm__("SC9832EUsbBaseSlot40c");
    virtual void preserved410() __asm__("SC9832EUsbBaseSlot410");
    virtual void preserved414() __asm__("SC9832EUsbBaseSlot414");
    virtual void preserved418() __asm__("SC9832EUsbBaseSlot418");
    virtual void preserved41c() __asm__("SC9832EUsbBaseSlot41c");
    virtual void preserved420() __asm__("SC9832EUsbBaseSlot420");
    virtual IOReturn ioGated(SC9832EUsbRequest *) = 0;
    virtual void preserved428() __asm__("SC9832EUsbBaseSlot428");
    virtual void preserved42c() __asm__("SC9832EUsbBaseSlot42c");
    virtual void preserved430() __asm__("SC9832EUsbBaseSlot430");
    virtual void preserved434() __asm__("SC9832EUsbBaseSlot434");
    virtual void preserved438() __asm__("SC9832EUsbBaseSlot438");
    virtual void preserved43c() __asm__("SC9832EUsbBaseSlot43c");

    void *controlRequest() const {
        void *request;
        memcpy(&request, reinterpret_cast<const UInt8 *>(this) + 0x140, sizeof(request));
        return request;
    }
};

static_assert(sizeof(IOUSBDeviceController) == 0x170, "USB controller ABI");

extern "C" {
void SC9832EUsbInitialize(IOUSBDeviceController *);
void SC9832EUsbCompleteRequest(IOUSBDeviceController *, SC9832EUsbRequest *);
void SC9832EUsbResetControl(void *);
void SC9832EUsbInputSetup(void *, const void *);
void SC9832EUsbInputData(void *, const void *, IOByteCount);
IOReturn SC9832EUsbProcessSetup(void *);
void SC9832EUsbHandleReset(IOUSBDeviceController *);
void SC9832EUsbCableConnect(IOUSBDeviceController *);
void SC9832EUsbCableDisconnect(IOUSBDeviceController *);
void SC9832EUsbSuspend(IOUSBDeviceController *);
void SC9832EUsbResume(IOUSBDeviceController *);
UInt32 SC9832EUsbAltCount(OSObject *);
UInt32 SC9832EUsbEndpointCount(OSObject *, UInt32);
OSObject *SC9832EUsbEndpoint(OSObject *, SInt32, UInt32);
UInt32 SC9832EUsbEndpointDirection(OSObject *);
}
#endif
