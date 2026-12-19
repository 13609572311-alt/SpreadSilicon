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
    alignas(IOCryptoAccelerator) UInt8 privateState[0xc0 - sizeof(IOCryptoAccelerator)];
public:
    bool start(IOService *) override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    virtual const char *getAlgorithmName();
    virtual IOReturn performAES(void *, void *, task_t, IOByteCount, IOAESIV *,
                               IOAESOperation, IOAESKeyData *, IOAESCompletion, void *);
    virtual IOReturn performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, IOByteCount,
                               IOAESIV *, IOAESOperation, IOAESKeyData *, IOByteCount,
                               IOByteCount, IOAESCompletion, void *);
    virtual bool isKeySupported(unsigned);
    virtual unsigned getSupportedOptions();
protected:
    virtual void preserved358() __asm__("SC9832ECryptoBaseSlot358");
    virtual void preserved35c() __asm__("SC9832ECryptoBaseSlot35c");
    virtual void preserved360() __asm__("SC9832ECryptoBaseSlot360");
    virtual void preserved364() __asm__("SC9832ECryptoBaseSlot364");
    virtual void preserved368() __asm__("SC9832ECryptoBaseSlot368");
    virtual void preserved36c() __asm__("SC9832ECryptoBaseSlot36c");
    virtual void preserved370() __asm__("SC9832ECryptoBaseSlot370");
    virtual void preserved374() __asm__("SC9832ECryptoBaseSlot374");
};

static_assert(sizeof(void *) == 4, "IOAESAccelerator requires the ARM32 ABI");
static_assert(sizeof(IOCryptoAccelerator) == 0x58, "IOCryptoAccelerator ABI");
static_assert(sizeof(IOAESAccelerator) == 0xc0, "IOAESAccelerator ABI");
static_assert(sizeof(IOAESIV) == 16 && sizeof(IOAESKeyData) == 40 &&
              __builtin_offsetof(IOAESKeyData, selector) == 36, "AES argument ABI");
