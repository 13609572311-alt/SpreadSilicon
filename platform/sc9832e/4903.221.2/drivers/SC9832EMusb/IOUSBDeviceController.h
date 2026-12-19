// SPDX-License-Identifier: BSD-2-Clause

#ifndef SC9832E_USB_DEVICE_CONTROLLER_H
#define SC9832E_USB_DEVICE_CONTROLLER_H

#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSArray.h>
#include <stddef.h>

struct SC9832EUsbRequest {
    UInt32 endpoint;
    UInt32 reserved04;
    IOMemoryDescriptor *memory;
    UInt64 reserved10;
    UInt64 reserved18;
    SC9832EUsbRequest *next;
    IOReturn status;
    UInt32 timeoutMs;
    UInt8 isochronous;
    UInt8 suppressFree;
    UInt8 reserved32[6];
    UInt64 timestamp;
    UInt64 length;
    UInt64 actual;
    void *target;
    void (*action)(void *, void *, IOReturn, UInt32);
    void *parameter;
};
static_assert(sizeof(SC9832EUsbRequest) == 0x68, "USB request ABI");
static_assert(offsetof(SC9832EUsbRequest, actual) == 0x48, "USB completion ABI");

class IOUSBDeviceController : public IOService {
    OSDeclareAbstractStructors(IOUSBDeviceController)

    UInt8 privateState[0x1f0 - sizeof(IOService)];

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setProperties(OSObject *properties) override;

protected:
    virtual void preserved538() __asm__("SC9832EUsbBaseSlot538");
    virtual void preserved540() __asm__("SC9832EUsbBaseSlot540");
    virtual void preserved548() __asm__("SC9832EUsbBaseSlot548");
    virtual void preserved550() __asm__("SC9832EUsbBaseSlot550");
    virtual void preserved558() __asm__("SC9832EUsbBaseSlot558");
    virtual void preserved560() __asm__("SC9832EUsbBaseSlot560");
    virtual void preserved568() __asm__("SC9832EUsbBaseSlot568");
    virtual IOReturn goOnBus(bool on) = 0;
    virtual void preserved578() __asm__("SC9832EUsbBaseSlot578");
    virtual bool connectedWithAccessoryCable() = 0;
    virtual void handleStallEndpoint(UInt32 address, bool stalled) = 0;
    virtual void handleAbortEndpoint(UInt32 address) = 0;
    virtual IOReturn prepareAddress(UInt32 address) = 0;
    virtual IOReturn commitAddress(UInt32 address) = 0;
    virtual SInt32 getConnectionSpeed() = 0;
    virtual IOReturn provideEndpointIDsForConfiguration(OSArray *interfaces, UInt8 *addresses) = 0;
    virtual void prepareConfiguration(OSArray *interfaces) = 0;
    virtual IOReturn activateEndpoint(UInt32 address, UInt32 type, UInt32 packetSize, UInt32 interval) = 0;
    virtual IOReturn deactivateEndpoint(UInt32 address) = 0;
    virtual IOBufferMemoryDescriptor *allocateBuffer(IOOptionBits options, UInt64 length) = 0;
    virtual void preserved5d8() __asm__("SC9832EUsbBaseSlot5d8");
    virtual void preserved5e0() __asm__("SC9832EUsbBaseSlot5e0");
    virtual bool isEndpointStalled(UInt32 address) = 0;
    virtual void resetEndpointDataToggle(UInt32 address) = 0;
    virtual void preserved5f8() __asm__("SC9832EUsbBaseSlot5f8");
    virtual void preserved600() __asm__("SC9832EUsbBaseSlot600");
    virtual void preserved608() __asm__("SC9832EUsbBaseSlot608");
    virtual void preserved610() __asm__("SC9832EUsbBaseSlot610");
    virtual void reconnect() = 0;
    virtual void preserved620() __asm__("SC9832EUsbBaseSlot620");
    virtual void preserved628() __asm__("SC9832EUsbBaseSlot628");
    virtual IOReturn doRemoteWakeGated() = 0;
    virtual void preserved638() __asm__("SC9832EUsbBaseSlot638");
    virtual void preserved640() __asm__("SC9832EUsbBaseSlot640");
    virtual void preserved648() __asm__("SC9832EUsbBaseSlot648");
    virtual void preserved650() __asm__("SC9832EUsbBaseSlot650");
    virtual void preserved658() __asm__("SC9832EUsbBaseSlot658");
    virtual void preserved660() __asm__("SC9832EUsbBaseSlot660");
    virtual void preserved668() __asm__("SC9832EUsbBaseSlot668");
    virtual void preserved670() __asm__("SC9832EUsbBaseSlot670");
    virtual void preserved678() __asm__("SC9832EUsbBaseSlot678");
    virtual void preserved680() __asm__("SC9832EUsbBaseSlot680");
    virtual void preserved688() __asm__("SC9832EUsbBaseSlot688");
    virtual void preserved690() __asm__("SC9832EUsbBaseSlot690");
    virtual void preserved698() __asm__("SC9832EUsbBaseSlot698");
    virtual void preserved6a0() __asm__("SC9832EUsbBaseSlot6a0");
    virtual void preserved6a8() __asm__("SC9832EUsbBaseSlot6a8");
    virtual void preserved6b0() __asm__("SC9832EUsbBaseSlot6b0");
    virtual void preserved6b8() __asm__("SC9832EUsbBaseSlot6b8");
    virtual void preserved6c0() __asm__("SC9832EUsbBaseSlot6c0");
    virtual void preserved6c8() __asm__("SC9832EUsbBaseSlot6c8");
    virtual void preserved6d0() __asm__("SC9832EUsbBaseSlot6d0");
    virtual IOReturn ioGated(SC9832EUsbRequest *request) = 0;
    virtual void preserved6e0() __asm__("SC9832EUsbBaseSlot6e0");
    virtual void preserved6e8() __asm__("SC9832EUsbBaseSlot6e8");
    virtual void preserved6f0() __asm__("SC9832EUsbBaseSlot6f0");
    virtual void preserved6f8() __asm__("SC9832EUsbBaseSlot6f8");
    virtual void preserved700() __asm__("SC9832EUsbBaseSlot700");

    void *controlRequest() const {
        void *request;
        memcpy(&request, reinterpret_cast<const UInt8 *>(this) + 0x1b0, sizeof(request));
        return request;
    }
};
static_assert(sizeof(IOUSBDeviceController) == 0x1f0, "USB controller ABI");

extern "C" {
void SC9832EUsbInitialize(IOUSBDeviceController *);
void SC9832EUsbCompleteRequest(IOUSBDeviceController *, SC9832EUsbRequest *);
void SC9832EUsbResetControl(void *);
void SC9832EUsbInputSetup(void *, const void *);
void SC9832EUsbInputData(void *, const void *, UInt64);
IOReturn SC9832EUsbProcessSetup(void *);
void SC9832EUsbHandleReset(IOUSBDeviceController *);
void SC9832EUsbCableConnect(IOUSBDeviceController *);
void SC9832EUsbCableDisconnect(IOUSBDeviceController *);
void SC9832EUsbSuspend(IOUSBDeviceController *);
void SC9832EUsbResume(IOUSBDeviceController *);
UInt32 SC9832EUsbAltCount(OSObject *);
UInt32 SC9832EUsbEndpointCount(OSObject *, UInt64);
OSObject *SC9832EUsbEndpoint(OSObject *, SInt32, UInt64);
UInt32 SC9832EUsbEndpointDirection(OSObject *);
}

#endif
