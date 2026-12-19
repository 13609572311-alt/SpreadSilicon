// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/nvram/IONVRAMController.h>
#include <IOKit/IONVRAM.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>

class VolatileNVRAM : public IONVRAMController {
    OSDeclareDefaultStructors(VolatileNVRAM)
    UInt8 *bank = nullptr;
    IOByteCount bankSize = 0;
    IOLock *lock = nullptr;
    bool bankInitialized = false;
public:
    bool start(IOService *provider) override
    {
        if (!IONVRAMController::start(provider)) { return false; }
        auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
        if (!chosen) { return false; }
        auto *size = OSDynamicCast(OSData, chosen->getProperty("nvram-bank-size"));
        UInt32 configuredSize = 0;
        if (size && size->getLength() == sizeof(configuredSize)) {
            memcpy(&configuredSize, size->getBytesNoCopy(), sizeof(configuredSize));
        }
        chosen->release();
        if (configuredSize < 32 || configuredSize > 65536 || configuredSize % 16) { return false; }
        bankSize = configuredSize;
        bank = static_cast<UInt8 *>(IOMallocZero(bankSize));
        lock = IOLockAlloc();
        if (!bank || !lock || !setProperty("Volatile", true)) { return false; }
        auto *entry = IORegistryEntry::fromPath("/options", gIODTPlane);
        auto *variables = OSDynamicCast(IODTNVRAM, entry);
        if (!variables) {
            OSSafeReleaseNULL(entry);
            IOLog("VolatileNVRAM: NVRAM variable service unavailable\n");
            return false;
        }
        registerService();
        variables->sync();
        entry->release();
        IOLockLock(lock);
        bool ready = bankInitialized;
        IOLockUnlock(lock);
        if (ready) {
            IOLog("VolatileNVRAM: %lu-byte RAM store ready\n", static_cast<unsigned long>(bankSize));
        } else {
            IOLog("VolatileNVRAM: controller registered; initial bank sync did not complete\n");
        }
        return true;
    }
    IOReturn read(IOByteCount offset, UInt8 *buffer, IOByteCount length) override
    {
        if (offset > bankSize || length > bankSize - offset || (length && !buffer)) { return kIOReturnBadArgument; }
        IOLockLock(lock);
        IOReturn result = bankInitialized ? kIOReturnSuccess : kIOReturnNotReady;
        if (result == kIOReturnSuccess && length) { memcpy(buffer, bank + offset, length); }
        IOLockUnlock(lock);
        return result;
    }
    IOReturn write(IOByteCount offset, UInt8 *buffer, IOByteCount length) override
    {
        if (offset > bankSize || length > bankSize - offset || (length && !buffer)) { return kIOReturnBadArgument; }
        IOLockLock(lock);
        IOReturn result = kIOReturnSuccess;
        if (!bankInitialized && (offset || length != bankSize)) {
            result = kIOReturnNotReady;
        } else if (length) {
            memcpy(bank + offset, buffer, length);
            bankInitialized = true;
        }
        IOLockUnlock(lock);
        return result;
    }
    void free() override
    {
        if (bank) { bzero(bank, bankSize); IOFree(bank, bankSize); }
        if (lock) { IOLockFree(lock); }
        IONVRAMController::free();
    }
};
OSDefineMetaClassAndStructors(VolatileNVRAM, IONVRAMController)
