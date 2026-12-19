// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>

class IOCryptoAccelerator : public IOService {
    OSDeclareAbstractStructors(IOCryptoAccelerator)
};

struct IOAESIV { UInt8 bytes[16]; };
struct IOAESKeyData { UInt32 bits; UInt8 bytes[32]; UInt32 selector; };
enum IOAESOperation : unsigned { IOAESEncrypt, IOAESDecrypt };
using IOAESCompletion = void (*)(void *, int);

class IOAESAccelerator : public IOCryptoAccelerator {
    OSDeclareAbstractStructors(IOAESAccelerator)
    UInt8 privateState[0x120 - sizeof(IOCryptoAccelerator)];
public:
    bool start(IOService *) override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    virtual const char *getAlgorithmName();
    virtual IOReturn performAES(void *, void *, task_t, unsigned long long, IOAESIV *,
                               IOAESOperation, IOAESKeyData *, IOAESCompletion, void *);
    virtual IOReturn performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long,
                               IOAESIV *, IOAESOperation, IOAESKeyData *, unsigned long long,
                               unsigned long long, IOAESCompletion, void *);
    virtual bool isKeySupported(unsigned);
    virtual unsigned getSupportedOptions();
protected:
    virtual void preserved560() __asm__("SoftwareAESBaseSlot560");
    virtual void preserved568() __asm__("SoftwareAESBaseSlot568");
    virtual void preserved570() __asm__("SoftwareAESBaseSlot570");
    virtual void preserved578() __asm__("SoftwareAESBaseSlot578");
    virtual void preserved580() __asm__("SoftwareAESBaseSlot580");
    virtual void preserved588() __asm__("SoftwareAESBaseSlot588");
    virtual void preserved590() __asm__("SoftwareAESBaseSlot590");
    virtual void preserved598() __asm__("SoftwareAESBaseSlot598");
};

static_assert(sizeof(IOCryptoAccelerator) == 0x88, "IOCryptoAccelerator ABI");
static_assert(sizeof(IOAESAccelerator) == 0x120, "IOAESAccelerator ABI");
static_assert(sizeof(IOAESIV) == 16 && sizeof(IOAESKeyData) == 40 &&
              __builtin_offsetof(IOAESKeyData, selector) == 36, "AES argument ABI");
