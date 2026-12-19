// SPDX-License-Identifier: GPL-2.0-only
#include "TrustySmc.h"
#include "TrustyLog.h"
#include "TrustyVirtio.h"
#include "TrustyIpc.h"
#include <IOKit/IOService.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>

extern "C" IOReturn armcpu_irq_attach_existing(UInt32, void (*)(void *), void *);
extern "C" IOReturn armcpu_spi_detach(UInt32, void (*)(void *), void *);
extern "C" IOReturn armcpu_spi_mask(UInt32);
extern "C" IOReturn armcpu_spi_unmask(UInt32);

class SC9832ETrusty : public IOService {
    OSDeclareDefaultStructors(SC9832ETrusty)
    TrustySmc smc;
    TrustyLog log;
    TrustyVirtio virtio;
    TrustyIpc ipc;
    IOLock *stateLock = nullptr;
    IOSimpleLock *interruptLock = nullptr;
    UInt32 timeoutMilliseconds = 0;
    UInt32 apiVersion = 0;
    struct Interrupt {
        SC9832ETrusty *owner;
        UInt32 number;
        bool pending;
    };
    Interrupt interrupts[16] = {};
    UInt32 interruptCount = 0;
    IOWorkLoop *interruptWorkLoop = nullptr;
    IOInterruptEventSource *interruptSource = nullptr;
    bool interruptSourceAdded = false;
    bool interruptStopping = true;
    bool smcInitialized = false;
    bool logInitialized = false;
    bool virtioInitialized = false;
    bool ipcInitialized = false;
    bool ready = false;

    static void interruptHandler(void *context)
    {
        auto *entry = static_cast<Interrupt *>(context);
        auto *service = entry->owner;
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(service->interruptLock);
        bool active = !service->interruptStopping;
        if (active) {
            armcpu_spi_mask(entry->number);
            entry->pending = true;
            service->interruptSource->interruptOccurred(nullptr, nullptr, 0);
        }
        IOSimpleLockUnlockEnableInterrupt(service->interruptLock, state);
    }

    static void prepareSmc(void *context)
    {
        auto *service = static_cast<SC9832ETrusty *>(context);
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(service->interruptLock);
        if (!service->interruptStopping) {
            for (UInt32 index = 0; index < service->interruptCount; ++index) {
                auto &entry = service->interrupts[index];
                if (entry.pending) {
                    entry.pending = false;
                    armcpu_spi_unmask(entry.number);
                }
            }
        }
        IOSimpleLockUnlockEnableInterrupt(service->interruptLock, state);
    }

    static void interruptAction(OSObject *owner, IOInterruptEventSource *, int)
    {
        auto *service = static_cast<SC9832ETrusty *>(owner);
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(service->interruptLock);
        bool stopping = service->interruptStopping;
        IOSimpleLockUnlockEnableInterrupt(service->interruptLock, state);
        if (stopping) { return; }
        SInt32 result = 0;
        IOReturn status = service->smc.nop(0, 0, 0, service->timeoutMilliseconds, result);
        if (status != kIOReturnSuccess) {
            IOLog("SC9832ETrusty: interrupt NOP failed: 0x%x result=%d\n", status, static_cast<int>(result));
        }
    }

    IOReturn initializeInterrupts()
    {
        interruptWorkLoop = IOWorkLoop::workLoop();
        if (!interruptWorkLoop) { return kIOReturnNoMemory; }
        interruptSource = IOInterruptEventSource::interruptEventSource(this, interruptAction);
        if (!interruptSource) { return kIOReturnNoMemory; }
        IOReturn status = interruptWorkLoop->addEventSource(interruptSource);
        if (status != kIOReturnSuccess) { return status; }
        interruptSourceAdded = true;
        interruptSource->enable();
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(interruptLock);
        interruptStopping = false;
        IOSimpleLockUnlockEnableInterrupt(interruptLock, state);
        smc.setPrepare(prepareSmc, this);
        BootCpuBinding binding;
        for (unsigned pass = 0; pass < 2; ++pass) {
            bool perCpu = pass == 0;
            UInt32 minimum = 0;
            for (;;) {
                SInt32 irq = 0;
                status = smc.nextIrq(minimum, perCpu, irq);
                if (status != kIOReturnSuccess) { return status; }
                if (irq == -10) { break; }
                if (irq < 0) {
                    IOLog("SC9832ETrusty: IRQ enumeration failed: %d\n", static_cast<int>(irq));
                    return kIOReturnError;
                }
                if ((perCpu && irq >= 32) || (!perCpu && irq < 32) || irq >= 1020 || static_cast<UInt32>(irq) < minimum ||
                    interruptCount == sizeof(interrupts) / sizeof(interrupts[0])) {
                    IOLog("SC9832ETrusty: unsupported IRQ %d perCPU=%u\n", static_cast<int>(irq), perCpu ? 1U : 0U);
                    return kIOReturnUnsupported;
                }
                IOInterruptState state = IOSimpleLockLockDisableInterrupt(interruptLock);
                auto &entry = interrupts[interruptCount];
                entry = {this, static_cast<UInt32>(irq), false};
                status = armcpu_irq_attach_existing(entry.number, interruptHandler, &entry);
                if (status == kIOReturnSuccess) { ++interruptCount; }
                IOSimpleLockUnlockEnableInterrupt(interruptLock, state);
                if (status != kIOReturnSuccess) {
                    IOLog("SC9832ETrusty: IRQ %d attach failed: 0x%x\n", static_cast<int>(irq), status);
                    return status;
                }
                minimum = entry.number + 1;
            }
        }
        return kIOReturnSuccess;
    }

    void stopInterrupts()
    {
        if (!interruptWorkLoop) { return; }
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(interruptLock);
        interruptStopping = true;
        IOSimpleLockUnlockEnableInterrupt(interruptLock, state);
        if (interruptCount) {
            BootCpuBinding binding;
            for (UInt32 index = 0; index < interruptCount; ++index) {
                auto &entry = interrupts[index];
                IOReturn status = armcpu_spi_detach(entry.number, interruptHandler, &entry);
                if (status != kIOReturnSuccess) { panic("SC9832ETrusty: IRQ detach failed: 0x%x", status); }
            }
        }
        state = IOSimpleLockLockDisableInterrupt(interruptLock);
        interruptCount = 0;
        IOSimpleLockUnlockEnableInterrupt(interruptLock, state);
        if (interruptSourceAdded) {
            interruptSource->disable();
            interruptWorkLoop->removeEventSource(interruptSource);
            interruptSourceAdded = false;
        }
        smc.setPrepare(nullptr, nullptr);
        if (interruptSource) { interruptSource->release(); interruptSource = nullptr; }
        if (interruptWorkLoop) { interruptWorkLoop->release(); interruptWorkLoop = nullptr; }
    }

    static IOReturn waitForIdle(void *context, UInt32 timeout)
    {
        if (!timeout) { return kIOReturnTimeout; }
        auto *service = static_cast<SC9832ETrusty *>(context);
        if (service->apiVersion < 2) { return kIOReturnNotReady; }
        SInt32 result;
        return service->smc.nop(0, 0, 0, timeout, result);
    }
    void shutdown()
    {
        if (stateLock) { IOLockLock(stateLock); }
        ready = false;
        stopInterrupts();
        if (ipcInitialized) { ipc.destroy(); ipcInitialized = false; }
        if (virtioInitialized) {
            IOReturn status = virtio.shutdown(timeoutMilliseconds);
            if (status != kIOReturnSuccess) { IOLog("SC9832ETrusty: transport stop failed: 0x%x\n", status); }
            virtioInitialized = false;
        }
        if (logInitialized) {
            IOReturn status = log.shutdown(timeoutMilliseconds);
            if (status != kIOReturnSuccess) { IOLog("SC9832ETrusty: secure log retained: 0x%x\n", status); }
            logInitialized = false;
        }
        if (smcInitialized) { smc.destroy(); smcInitialized = false; }
        if (stateLock) { IOLockUnlock(stateLock); }
    }
public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider)) { return false; }
        auto *timeout = OSDynamicCast(OSNumber, getProperty("TimeoutMilliseconds"));
        if (!timeout) { return false; }
        timeoutMilliseconds = timeout->unsigned32BitValue();
        if (!timeoutMilliseconds) { return false; }
        stateLock = IOLockAlloc();
        interruptLock = IOSimpleLockAlloc();
        if (!stateLock || !interruptLock || !smc.initialize()) { return false; }
        smcInitialized = true;
        IOReturn status = smc.negotiate(apiVersion);
        if (status == kIOReturnSuccess) {
            status = initializeInterrupts();
        }
        if (status == kIOReturnSuccess) {
            logInitialized = true;
            IOReturn logStatus = log.initialize(smc, timeoutMilliseconds, waitForIdle, this);
            if (logStatus == kIOReturnUnsupported) {
                IOLog("SC9832ETrusty: secure log unsupported\n");
            } else if (logStatus != kIOReturnSuccess) {
                status = logStatus;
            }
        }
        if (status == kIOReturnSuccess) {
            virtioInitialized = true;
            status = virtio.initialize(smc, apiVersion, timeoutMilliseconds, waitForIdle, this);
        }
        if (status == kIOReturnSuccess) {
            if (!ipc.initialize(virtio.transport(), virtio.maximumFrame())) { status = kIOReturnNoMemory; }
            else { ipcInitialized = true; }
        }
        if (status == kIOReturnSuccess) {
            status = ipc.connectHwkey(timeoutMilliseconds);
        }
        if (status != kIOReturnSuccess) {
            IOLog("SC9832ETrusty: initialization failed: 0x%x\n", status);
            if (logInitialized) { log.dump(); }
            shutdown();
            return false;
        }
        if (!setProperty("TrustyAPIVersion", apiVersion, 32)) {
            if (logInitialized) { log.dump(); }
            shutdown();
            return false;
        }
        ready = true;
        registerService();
        return true;
    }
    IOReturn callPlatformFunction(const OSSymbol *function, bool wait, void *input, void *output,
                                  void *length, void *unused) override
    {
        if (!function || !function->isEqualTo("SC9832ETrustyDeriveKey")) {
            return IOService::callPlatformFunction(function, wait, input, output, length, unused);
        }
        if (!input || !output || !length || *static_cast<UInt32 *>(length) != 32) { return kIOReturnBadArgument; }
        IOLockLock(stateLock);
        IOReturn result = ready ? ipc.deriveHwkey(input, output, 32, timeoutMilliseconds) : kIOReturnNotReady;
        if (result != kIOReturnSuccess) {
            if (ready && logInitialized) { log.dump(); }
            volatile UInt8 *clearOutput = static_cast<UInt8 *>(output);
            for (size_t index = 0; index < 32; ++index) { clearOutput[index] = 0; }
        }
        IOLockUnlock(stateLock);
        return result;
    }
    void stop(IOService *provider) override
    {
        shutdown();
        IOService::stop(provider);
    }
    void free() override
    {
        shutdown();
        if (stateLock) { IOLockFree(stateLock); }
        if (interruptLock) { IOSimpleLockFree(interruptLock); }
        IOService::free();
    }
};
OSDefineMetaClassAndStructors(SC9832ETrusty, IOService)
