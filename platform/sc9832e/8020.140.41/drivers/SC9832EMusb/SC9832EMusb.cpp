// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 EDK2-SPRD contributors.

#include "IOUSBDeviceController.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>

extern "C" IOReturn armcpu_spi_attach(UInt32, bool, void (*)(void *), void *, UInt32 *, UInt64 *);
extern "C" IOReturn armcpu_spi_detach(UInt32, void (*)(void *), void *);

namespace {
void delayAdiMicroseconds(UInt32 delay)
{
    UInt64 deadline;
    clock_interval_to_deadline(delay, kMicrosecondScale, &deadline);
    while (mach_absolute_time() < deadline) { __asm__ volatile("yield"); }
}

constexpr UInt32 kEndpointCount = 16;
constexpr UInt32 kPacketBytes = 1024;
constexpr UInt32 kAddress = 0x00;
constexpr UInt32 kPower = 0x01;
constexpr UInt32 kInterruptTx = 0x02;
constexpr UInt32 kInterruptRx = 0x04;
constexpr UInt32 kInterruptTxEnable = 0x06;
constexpr UInt32 kInterruptRxEnable = 0x08;
constexpr UInt32 kInterruptUsb = 0x0a;
constexpr UInt32 kInterruptUsbEnable = 0x0b;
constexpr UInt32 kIndex = 0x0e;
constexpr UInt32 kTestMode = 0x0f;
constexpr UInt32 kTxMaxPacket = 0x10;
constexpr UInt32 kTxCsr = 0x12;
constexpr UInt32 kRxMaxPacket = 0x14;
constexpr UInt32 kRxCsr = 0x16;
constexpr UInt32 kRxCount = 0x18;
constexpr UInt32 kDeviceControl = 0x60;
constexpr UInt32 kTxFifoSize = 0x62;
constexpr UInt32 kRxFifoSize = 0x63;
constexpr UInt32 kTxFifoAddress = 0x64;
constexpr UInt32 kRxFifoAddress = 0x66;
constexpr UInt32 kOtgExtendedCsr = 0x34b;
constexpr UInt8 kSoftConnect = 0x40;
constexpr UInt8 kHighSpeedEnable = 0x20;
constexpr UInt8 kHighSpeedMode = 0x10;
constexpr UInt8 kResume = 0x04;
constexpr UInt8 kUsbSuspend = 0x01;
constexpr UInt8 kUsbResume = 0x02;
constexpr UInt8 kUsbReset = 0x04;
constexpr UInt8 kUsbDisconnect = 0x20;
constexpr UInt8 kUsbInterruptMask = kUsbSuspend | kUsbResume | kUsbReset | kUsbDisconnect;
constexpr UInt16 kControlRxReady = 0x01;
constexpr UInt16 kControlTxReady = 0x02;
constexpr UInt16 kControlSentStall = 0x04;
constexpr UInt16 kControlDataEnd = 0x08;
constexpr UInt16 kControlSetupEnd = 0x10;
constexpr UInt16 kControlSendStall = 0x20;
constexpr UInt16 kControlServiceRx = 0x40;
constexpr UInt16 kControlServiceSetup = 0x80;
constexpr UInt16 kTxUnderrun = 0x04;
constexpr UInt16 kTxFlush = 0x08;
constexpr UInt16 kTxStall = 0x10;
constexpr UInt16 kTxSentStall = 0x20;
constexpr UInt16 kTxClearToggle = 0x40;
constexpr UInt16 kTxMode = 0x2000;
constexpr UInt16 kTxDmaMode = 0x0400;
constexpr UInt16 kTxDmaEnable = 0x1000;
constexpr UInt16 kTxAutoSet = 0x8000;
constexpr UInt16 kTxWriteZeroClear = 0x00a6;
constexpr UInt16 kRxReady = 0x01;
constexpr UInt16 kRxOverrun = 0x04;
constexpr UInt16 kRxFlush = 0x10;
constexpr UInt16 kRxStall = 0x20;
constexpr UInt16 kRxSentStall = 0x40;
constexpr UInt16 kRxClearToggle = 0x80;
constexpr UInt16 kRxWriteZeroClear = kRxSentStall | kRxOverrun | kRxReady;
constexpr UInt16 kRxDmaMode = 0x0800;
constexpr UInt16 kRxDisableNyet = 0x1000;
constexpr UInt16 kRxDmaEnable = 0x2000;
constexpr UInt16 kRxAutoClear = 0x8000;
constexpr UInt32 kDmaFragmentWait = 0x1004;
constexpr UInt32 kDmaInterruptStatus = 0x100c;
constexpr UInt32 kDmaChannelBase = 0x1c00;
constexpr UInt32 kDmaChannelStride = 0x20;
constexpr UInt32 kDmaPause = 0x00;
constexpr UInt32 kDmaConfiguration = 0x04;
constexpr UInt32 kDmaInterrupt = 0x08;
constexpr UInt32 kDmaAddress = 0x0c;
constexpr UInt32 kDmaLength = 0x10;
constexpr UInt32 kDmaList = 0x14;
constexpr UInt32 kDmaAddressHigh = 0x18;
constexpr UInt32 kDmaEnable = 1;
constexpr UInt32 kDmaListInterruptEnable = 1U << 2;
constexpr UInt32 kDmaRxInterruptEnable = 1U << 4;
constexpr UInt32 kDmaClearInterruptEnable = 1U << 5;
constexpr UInt32 kDmaInterruptEnableMask = 0x3f;
constexpr UInt32 kDmaClear = 1U << 15;
constexpr UInt32 kDmaListInterrupt = 1U << 18;
constexpr UInt32 kDmaStartInterrupt = 1U << 19;
constexpr UInt32 kDmaRxInterrupt = 1U << 20;
constexpr UInt32 kDmaClearInterrupt = 1U << 21;
constexpr UInt32 kDmaInterruptStatusMask = 0x3c0000;
constexpr UInt32 kDmaInterruptClearMask = 0x1f000000;
constexpr UInt32 kDmaDescriptorEnd = 1;
constexpr UInt32 kDmaDescriptorInterrupt = 1U << 2;
constexpr UInt32 kDmaFragmentBytes = 32;
constexpr UInt32 kDmaMaximumBlockBytes = 0xfffc;
constexpr UInt64 kDmaAddressMask = (1ULL << 36) - 1;
constexpr UInt32 kGateEnable = 0x00;
constexpr UInt32 kResetSet = 0x1004;
constexpr UInt32 kResetClear = 0x2004;
constexpr UInt32 kPhyTune = 0x3020;
constexpr UInt32 kPhyTest = 0x3024;
constexpr UInt32 kPhyControl = 0x3028;
constexpr UInt32 kPhyControl0 = 0x302c;
constexpr UInt32 kPhyControl1 = 0x3030;
constexpr UInt32 kAonPower = 0x24;
constexpr UInt32 kAnalogIsolation = 0x10;
constexpr UInt32 kCoreGate = 1U << 4;
constexpr UInt32 kResetMask = (1U << 4) | (1U << 5) | (1U << 6);
constexpr UInt32 kPhyPowerDown = (1U << 16) | (1U << 17);
constexpr UInt32 kVbusValid = (1U << 22) | (1U << 24);
constexpr UInt32 kAdiReadCommand = 0x28;
constexpr UInt32 kAdiReadData = 0x2c;
constexpr UInt32 kAdiFifoStatus = 0x30;
constexpr UInt32 kAdiReadBusy = 1U << 31;
constexpr UInt32 kAdiFifoEmpty = 1U << 10;
constexpr UInt32 kHardwareLockToken = 0x800;
constexpr UInt32 kHardwareLockVersion = 0xffc;
constexpr UInt32 kHardwareLockRelease = 0x55aa10c5;
constexpr UInt64 kSoftwarePump = 1ULL << 63;

bool readCell(IOService *provider, const char *name, UInt32 &value)
{
    OSData *data = OSDynamicCast(OSData, provider->getProperty(name));
    if (!data || data->getLength() != sizeof(value)) { return false; }
    memcpy(&value, data->getBytesNoCopy(), sizeof(value));
    return true;
}
}

class SC9832EMusb : public IOUSBDeviceController {
    OSDeclareDefaultStructors(SC9832EMusb)

    struct Transfer {
        Transfer *next;
        SC9832EUsbRequest *request;
        UInt64 deadline;
        UInt32 timeoutMs;
        UInt32 packetBytes;
        bool inFlight;
    };

    struct DmaDescriptor {
        UInt32 address;
        UInt16 fragmentBytes;
        UInt16 blockBytes;
        UInt32 flags;
        UInt32 reserved;
    };
    static_assert(sizeof(DmaDescriptor) == 16, "SPRD DMA V3 descriptor stride");

    struct Endpoint {
        Transfer *first;
        Transfer *last;
        UInt32 fifoBytes;
        UInt16 fifoAddress;
        UInt16 packetSize;
        bool doubleBuffered;
        bool active;
        bool stalled;
        IOBufferMemoryDescriptor *dmaBuffer;
        IOBufferMemoryDescriptor *dmaTable;
        UInt64 dmaAddress;
        UInt64 tableAddress;
        UInt32 dmaBytes;
        bool dmaActive;
    };

    enum class ControlStage { Setup, DataIn, DataOut, StatusIn, StatusOut };
    Endpoint endpoints[kEndpointCount][2] = {};
    IOMemoryMap *maps[6] = {};
    uintptr_t registers[6] = {};
    UInt64 adiPhysicalBase = 0;
    UInt64 adiRegionBytes = 0;
    IOWorkLoop *workLoop = nullptr;
    IOInterruptEventSource *interruptSource = nullptr;
    IOTimerEventSource *timeoutSource = nullptr;
    IOTimerEventSource *reconnectSource = nullptr;
    IOTimerEventSource *wakeSource = nullptr;
    IOTimerEventSource *vbusSource = nullptr;
    const OSSymbol *hostCableType = nullptr;
    const OSSymbol *detachedCableType = nullptr;
    UInt32 interruptId = 0;
    UInt32 phyTune = 0;
    UInt32 maximumTransferBytes = 0;
    UInt32 defaultTimeoutMs = 0;
    UInt32 fifoRamBytes = 0;
    UInt32 endpointCount = 0;
    UInt32 resetDelayMs = 0;
    UInt32 settleDelayMs = 0;
    UInt32 reconnectDelayMs = 0;
    UInt32 adiSlaveOffset = 0;
    UInt32 vbusEicOffset = 0;
    UInt32 vbusMask = 0;
    UInt32 adiTimeoutUs = 0;
    UInt32 hardwareLockTimeoutUs = 0;
    UInt32 vbusPollMs = 0;
    UInt32 dmaBufferBytes = 0;
    UInt32 dmaFragmentWait = 0;
    UInt32 dmaStopTimeoutUs = 0;
    IOSimpleLock *irqLock = nullptr;
    UInt32 activeDmaChannels = 0;
    UInt32 abortingDmaChannel = 0;
    UInt32 pendingDmaEvents[31] = {};
    UInt64 pendingInterrupts = 0;
    UInt16 txMask = 1;
    UInt16 rxMask = 0;
    UInt16 controlLength = 0;
    UInt16 controlReceived = 0;
    UInt8 pendingAddress = 0;
    UInt8 packet[kPacketBytes] = {};
    ControlStage controlStage = ControlStage::Setup;
    bool onBus = false;
    bool suspended = false;
    bool stopping = false;
    bool irqAttached = false;
    bool baseStarted = false;
    bool controlInitialized = false;
    bool mapped = false;
    bool hardwareReady = false;
    bool cableConnected = false;
    bool cableReadFailed = false;
    bool controlRxPending = false;
    bool preserveSetupPacket = false;
    bool sourcesAdded[5] = {};

    UInt8 read8(UInt32 offset) const { return *reinterpret_cast<volatile UInt8 *>(registers[0] + offset); }
    UInt16 read16(UInt32 offset) const { return *reinterpret_cast<volatile UInt16 *>(registers[0] + offset); }
    void write8(UInt32 offset, UInt8 value) {
        *reinterpret_cast<volatile UInt8 *>(registers[0] + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void write16(UInt32 offset, UInt16 value) {
        *reinterpret_cast<volatile UInt16 *>(registers[0] + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    UInt32 read32(unsigned region, UInt32 offset) const {
        return *reinterpret_cast<volatile UInt32 *>(registers[region] + offset);
    }
    void write32(unsigned region, UInt32 offset, UInt32 value) {
        *reinterpret_cast<volatile UInt32 *>(registers[region] + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void update32(unsigned region, UInt32 offset, UInt32 mask, UInt32 value) {
        write32(region, offset, (read32(region, offset) & ~mask) | value);
    }
    void select(UInt32 endpoint) { write8(kIndex, UInt8(endpoint)); }
    bool mapResources(IOService *provider);
    bool readConfiguration(IOService *provider);
    IOReturn readVbus(bool &connected, bool enableInput);
    bool waitAdiFifo();
    bool readAdi(UInt32 offset, UInt16 &value);
    void pollVbus();
    void initializeHardware();
    void configureFifos();
    void stopDma();
    void stopEndpointDma(UInt32 endpoint, unsigned direction);
    void handleDmaInterrupts();
    void maskInterruptsLocked();
    void maskInterrupts();
    void restoreInterrupts();
    void signalPump();
    void readFifo(UInt32 endpoint, UInt32 bytes);
    void writeFifo(UInt32 endpoint, UInt32 bytes);
    void flushEndpoint(UInt32 endpoint, unsigned direction, bool resetToggle = false);
    void pumpEndpoint(UInt32 endpoint, unsigned direction);
    void handleControl();
    void handleReset();
    void handleInterrupts();
    void armTimeout();
    Transfer *detachEndpoint(UInt32 endpoint, unsigned direction, IOReturn status);
    Transfer *detachAll(IOReturn status);
    void completeList(Transfer *list);
    void completeFirst(UInt32 endpoint, unsigned direction, IOReturn status);
    void stopHardware();
    static IOReturn initializeAction(OSObject *, void *, void *, void *, void *);
    static IOReturn stopAction(OSObject *, void *, void *, void *, void *);
    static void interrupt(void *context);
    static void interruptAction(OSObject *owner, IOInterruptEventSource *, int);
    static void timeoutAction(OSObject *owner, IOTimerEventSource *);
    static void reconnectAction(OSObject *owner, IOTimerEventSource *);
    static void wakeAction(OSObject *owner, IOTimerEventSource *);
    static void vbusAction(OSObject *owner, IOTimerEventSource *);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override { return workLoop; }

protected:
    void handlePlatformPanic(UInt32) override;
    IOReturn goOnBus(bool on) override;
    bool connectedWithAccessoryCable() override { return false; }
    void handleStallEndpoint(UInt32 address, bool stalled) override;
    void handleAbortEndpoint(UInt32 address) override;
    IOReturn prepareAddress(UInt32 address) override;
    IOReturn commitAddress(UInt32 address) override;
    SInt32 getConnectionSpeed() override;
    IOReturn provideEndpointIDsForConfiguration(OSArray *interfaces, UInt8 *addresses) override;
    void prepareConfiguration(OSArray *interfaces) override;
    IOReturn activateEndpoint(UInt32 address, UInt32 type, UInt32 packetSize, UInt32 interval) override;
    IOReturn deactivateEndpoint(UInt32 address) override;
    IOBufferMemoryDescriptor *allocateBuffer(IOOptionBits options, UInt64 length) override;
    bool isEndpointStalled(UInt32 address) override;
    void resetEndpointDataToggle(UInt32 address) override;
    void reconnect() override;
    IOReturn doRemoteWakeGated() override;
    IOReturn ioGated(SC9832EUsbRequest *request) override;
};

OSDefineMetaClassAndStructors(SC9832EMusb, IOUSBDeviceController)

bool SC9832EMusb::mapResources(IOService *provider)
{
    IORegistryEntry *parent = provider->getParentEntry(gIODTPlane);
    OSData *ranges = parent ? OSDynamicCast(OSData, parent->getProperty("ranges")) : nullptr;
    OSData *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
    UInt64 bus[3], regions[12];
    if (!ranges || ranges->getLength() != sizeof(bus) || !reg || reg->getLength() != sizeof(regions)) {
        return false;
    }
    memcpy(bus, ranges->getBytesNoCopy(), sizeof(bus));
    memcpy(regions, reg->getBytesNoCopy(), sizeof(regions));
    const UInt32 minimum[] = {0x2000, kPhyControl1 + 4, kAonPower + 4, kAnalogIsolation + 4,
                              kAdiFifoStatus + 4, kHardwareLockVersion + 4};
    for (unsigned index = 0; index < 6; index++) {
        UInt64 offset = regions[index * 2], size = regions[index * 2 + 1];
        if (size < minimum[index] || offset < bus[0] || offset - bus[0] > bus[2] ||
            size > bus[2] - (offset - bus[0]) || bus[1] > UINT64_MAX - (offset - bus[0])) {
            return false;
        }
        UInt64 physical = bus[1] + offset - bus[0];
        if (physical > UINT32_MAX || size > UINT32_MAX || size - 1 > UINT32_MAX - physical) {
            return false;
        }
        IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
            IOPhysicalAddress(physical), IOByteCount(size), kIODirectionInOut);
        if (!memory) { return false; }
        maps[index] = memory->map();
        memory->release();
        if (!maps[index]) { return false; }
        registers[index] = maps[index]->getVirtualAddress();
        if (index == 4) { adiPhysicalBase = bus[1] + offset - bus[0]; adiRegionBytes = size; }
    }
    mapped = true;
    return true;
}

bool SC9832EMusb::readConfiguration(IOService *provider)
{
    UInt32 inheritPower;
    if (!readCell(provider, "interrupt", interruptId) ||
        !readCell(provider, "phy-tune", phyTune) ||
        !readCell(provider, "max-transfer-bytes", maximumTransferBytes) ||
        !readCell(provider, "request-timeout-ms", defaultTimeoutMs) ||
        !readCell(provider, "dma-buffer-bytes", dmaBufferBytes) ||
        !readCell(provider, "dma-fragment-wait", dmaFragmentWait) ||
        !readCell(provider, "dma-stop-timeout-us", dmaStopTimeoutUs) ||
        !readCell(provider, "fifo-ram-bytes", fifoRamBytes) ||
        !readCell(provider, "endpoint-count", endpointCount) ||
        !readCell(provider, "core-reset-delay-ms", resetDelayMs) ||
        !readCell(provider, "phy-settle-delay-ms", settleDelayMs) ||
        !readCell(provider, "reconnect-delay-ms", reconnectDelayMs) ||
        !readCell(provider, "adi-slave-offset", adiSlaveOffset) ||
        !readCell(provider, "vbus-eic-offset", vbusEicOffset) ||
        !readCell(provider, "vbus-mask", vbusMask) ||
        !readCell(provider, "adi-timeout-us", adiTimeoutUs) ||
        !readCell(provider, "hwlock-timeout-us", hardwareLockTimeoutUs) ||
        !readCell(provider, "vbus-poll-ms", vbusPollMs) ||
        !readCell(provider, "inherit-phy-power", inheritPower) || !inheritPower ||
        !maximumTransferBytes || !defaultTimeoutMs || !resetDelayMs || !settleDelayMs ||
        dmaBufferBytes < PAGE_SIZE || dmaBufferBytes > 0x10000 ||
        (dmaBufferBytes & (dmaBufferBytes - 1)) || !dmaStopTimeoutUs ||
        !reconnectDelayMs || !adiTimeoutUs || !hardwareLockTimeoutUs || !vbusPollMs ||
        !vbusMask || vbusMask > UINT16_MAX || endpointCount < 2 || endpointCount > kEndpointCount ||
        UInt64(adiSlaveOffset) + vbusEicOffset + 8 > adiRegionBytes ||
        adiPhysicalBase + adiSlaveOffset + vbusEicOffset + 4 > UINT32_MAX || fifoRamBytes > 0x80000) {
        return false;
    }
    OSData *fifo = OSDynamicCast(OSData, provider->getProperty("fifo-config"));
    if (!fifo || fifo->getLength() != (endpointCount - 1) * 5 * sizeof(UInt32)) { return false; }
    UInt32 offset = 64;
    for (unsigned index = 0; index < endpointCount - 1; index++) {
        UInt32 values[5];
        memcpy(values, static_cast<const UInt8 *>(fifo->getBytesNoCopy()) + index * sizeof(values), sizeof(values));
        if (values[0] != index + 1 || values[3] > 1 || values[4] > 1) { return false; }
        for (unsigned direction = 0; direction < 2; direction++) {
            UInt32 size = values[direction ? 1 : 2];
            bool doubled = values[direction ? 3 : 4] != 0;
            if (size < 8 || size > 4096 || (size & (size - 1)) ||
                offset > fifoRamBytes || (size << unsigned(doubled)) > fifoRamBytes - offset) {
                return false;
            }
            Endpoint &endpoint = endpoints[index + 1][direction];
            endpoint.fifoBytes = size;
            endpoint.fifoAddress = UInt16(offset >> 3);
            endpoint.doubleBuffered = doubled;
            offset += size << unsigned(doubled);
        }
    }
    endpoints[0][0].fifoBytes = endpoints[0][1].fifoBytes = 64;
    endpoints[0][0].packetSize = endpoints[0][1].packetSize = 64;
    return true;
}

bool SC9832EMusb::waitAdiFifo()
{
    for (UInt32 elapsed = 0; elapsed < adiTimeoutUs; elapsed++) {
        if (read32(4, kAdiFifoStatus) & kAdiFifoEmpty) { return true; }
        delayAdiMicroseconds(1);
    }
    return false;
}

bool SC9832EMusb::readAdi(UInt32 offset, UInt16 &value)
{
    UInt32 physical = UInt32(adiPhysicalBase + offset);
    write32(4, kAdiReadCommand, physical);
    for (UInt32 elapsed = 0; elapsed < adiTimeoutUs; elapsed++) {
        UInt32 data = read32(4, kAdiReadData);
        if (!(data & kAdiReadBusy)) {
            if ((data >> 16) != ((physical & 0xffff) >> 2)) { return false; }
            value = UInt16(data);
            return true;
        }
        delayAdiMicroseconds(1);
    }
    return false;
}

IOReturn SC9832EMusb::readVbus(bool &connected, bool enableInput)
{
    bool acquired = false;
    boolean_t interruptsEnabled = FALSE;
    for (UInt32 elapsed = 0; elapsed < hardwareLockTimeoutUs; elapsed++) {
        interruptsEnabled = ml_set_interrupts_enabled(FALSE);
        if (!read32(5, kHardwareLockToken)) { acquired = true; break; }
        ml_set_interrupts_enabled(interruptsEnabled);
        delayAdiMicroseconds(1);
    }
    if (!acquired) { return kIOReturnTimeout; }
    __asm__ volatile("dsb sy" ::: "memory");
    UInt32 eic = adiSlaveOffset + vbusEicOffset;
    UInt16 value = 0;
    bool success = waitAdiFifo();
    if (success && enableInput) {
        success = readAdi(eic + 4, value);
        if (success) {
            write32(4, eic + 4, value | vbusMask);
            success = waitAdiFifo();
        }
    }
    if (success) { success = readAdi(eic, value); }
    write32(5, kHardwareLockToken, kHardwareLockRelease);
    ml_set_interrupts_enabled(interruptsEnabled);
    if (!success) { return kIOReturnIOError; }
    connected = (value & vbusMask) != 0;
    return kIOReturnSuccess;
}

void SC9832EMusb::pollVbus()
{
    if (stopping) { return; }
    bool connected = false;
    IOReturn status = readVbus(connected, false);
    if (status != kIOReturnSuccess) {
        if (!cableReadFailed) { IOLog("SC9832EMusb: VBUS read failed: 0x%x\n", status); }
        cableReadFailed = true;
    } else {
        cableReadFailed = false;
        if (connected != cableConnected) {
            cableConnected = connected;
            IOLog("SC9832EMusb: VBUS %s\n", connected ? "present" : "absent");
            if (connected) {
                IOLog("SC9832EMusb: notifying USB device family of cable connection\n");
                SC9832EUsbCableConnect(this);
                IOLog("SC9832EMusb: USB device family cable notification returned\n");
                publishResource("AppleUSBCableType", const_cast<OSSymbol *>(hostCableType));
            } else {
                publishResource("AppleUSBCableType", const_cast<OSSymbol *>(detachedCableType));
                SC9832EUsbCableDisconnect(this);
                if (onBus) { goOnBus(false); }
            }
            IOLog("SC9832EMusb: cable resource published: %s\n", connected ? "USBHost" : "Detached");
        }
    }
    if (!stopping) { vbusSource->setTimeoutMS(vbusPollMs); }
}

void SC9832EMusb::vbusAction(OSObject *owner, IOTimerEventSource *)
{
    static_cast<SC9832EMusb *>(owner)->pollVbus();
}

void SC9832EMusb::maskInterruptsLocked()
{
    write8(kInterruptUsbEnable, 0);
    write16(kInterruptTxEnable, 0);
    write16(kInterruptRxEnable, 0);
    for (UInt32 channels = activeDmaChannels & ~abortingDmaChannel; channels;) {
        UInt32 channel = __builtin_ctz(channels);
        channels &= channels - 1;
        UInt32 offset = kDmaChannelBase + channel * kDmaChannelStride + kDmaInterrupt;
        write32(0, offset, read32(0, offset) & ~kDmaInterruptEnableMask);
    }
}

void SC9832EMusb::maskInterrupts()
{
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(irqLock);
    maskInterruptsLocked();
    IOSimpleLockUnlockEnableInterrupt(irqLock, state);
}

void SC9832EMusb::restoreInterrupts()
{
    if (!onBus || stopping) { return; }
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(irqLock);
    write16(kInterruptTxEnable, txMask);
    write16(kInterruptRxEnable, rxMask);
    write8(kInterruptUsbEnable, kUsbInterruptMask);
    for (UInt32 channels = activeDmaChannels & ~abortingDmaChannel; channels;) {
        UInt32 channel = __builtin_ctz(channels);
        channels &= channels - 1;
        UInt32 offset = kDmaChannelBase + channel * kDmaChannelStride + kDmaInterrupt;
        UInt32 enables = kDmaListInterruptEnable | kDmaClearInterruptEnable;
        if (channel >= 15) { enables |= kDmaRxInterruptEnable; }
        write32(0, offset, (read32(0, offset) & ~kDmaInterruptEnableMask) | enables);
    }
    IOSimpleLockUnlockEnableInterrupt(irqLock, state);
}

void SC9832EMusb::signalPump()
{
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(irqLock);
    pendingInterrupts |= kSoftwarePump;
    interruptSource->interruptOccurred(nullptr, nullptr, 0);
    IOSimpleLockUnlockEnableInterrupt(irqLock, state);
}

void SC9832EMusb::stopDma()
{
    for (UInt32 index = 1; index < endpointCount; index++) {
        for (unsigned direction = 0; direction < 2; direction++) { stopEndpointDma(index, direction); }
    }
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(irqLock);
    for (UInt32 channel = 0; channel < 31; channel++) {
        UInt32 base = kDmaChannelBase + channel * kDmaChannelStride;
        write32(0, base + kDmaInterrupt, kDmaInterruptClearMask);
        write32(0, base + kDmaPause, 0);
        write32(0, base + kDmaConfiguration, 0);
        pendingDmaEvents[channel] = 0;
    }
    IOSimpleLockUnlockEnableInterrupt(irqLock, state);
}

void SC9832EMusb::stopEndpointDma(UInt32 index, unsigned direction)
{
    Endpoint &endpoint = endpoints[index][direction];
    if (!endpoint.dmaActive) { return; }
    UInt32 channel = index + (direction ? 0 : 15);
    UInt32 base = kDmaChannelBase + (channel - 1) * kDmaChannelStride;
    UInt32 bit = 1U << (channel - 1);
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(irqLock);
    abortingDmaChannel = bit;
    UInt32 events = read32(0, base + kDmaInterrupt) |
                    pendingDmaEvents[channel - 1];
    write32(0, base + kDmaInterrupt, kDmaListInterruptEnable | kDmaClearInterruptEnable);
    events |= read32(0, base + kDmaInterrupt);
    bool terminal = (events & (kDmaListInterrupt | kDmaClearInterrupt)) != 0;
    if (!terminal) { write32(0, base + kDmaPause, read32(0, base + kDmaPause) | kDmaClear); }
    select(index);
    if (direction) {
        UInt16 csr = (read16(kTxCsr) | kTxWriteZeroClear) & ~UInt16(kTxAutoSet | kTxDmaEnable);
        write16(kTxCsr, csr);
        write16(kTxCsr, csr & ~kTxDmaMode);
    } else {
        write16(kRxCsr, (read16(kRxCsr) | kRxWriteZeroClear) &
                ~UInt16(kRxAutoClear | kRxDmaEnable | kRxDmaMode));
    }
    IOSimpleLockUnlockEnableInterrupt(irqLock, state);
    UInt64 deadline, now;
    clock_interval_to_deadline(dmaStopTimeoutUs, kMicrosecondScale, &deadline);
    // The abort owns the channel until the clear completes.
    while (!terminal && !(read32(0, base + kDmaInterrupt) & (kDmaListInterrupt | kDmaClearInterrupt))) {
        clock_get_uptime(&now);
        if (now >= deadline) {
            UInt32 status = read32(0, base + kDmaInterrupt);
            panic("SC9832EMusb: DMA clear timed out channel=%lu interrupt=0x%lx", channel, status);
        }
        IODelay(1);
    }
    state = IOSimpleLockLockDisableInterrupt(irqLock);
    write32(0, base + kDmaPause, 0);
    write32(0, base + kDmaConfiguration, 0);
    write32(0, base + kDmaInterrupt, kDmaInterruptClearMask);
    write32(0, base + kDmaList, 0);
    write32(0, base + kDmaAddress, 0);
    pendingDmaEvents[channel - 1] = 0;
    activeDmaChannels &= ~bit;
    abortingDmaChannel = 0;
    endpoint.dmaActive = false;
    IOSimpleLockUnlockEnableInterrupt(irqLock, state);
}

void SC9832EMusb::initializeHardware()
{
    update32(1, kGateEnable, kCoreGate, kCoreGate);
    update32(3, kAnalogIsolation, 1, 0);
    update32(2, kAonPower, kPhyPowerDown, 0);
    write32(1, kPhyTune, phyTune);
    IOSleep(settleDelayMs);
    update32(1, kPhyTest, kVbusValid, kVbusValid);
    update32(1, kPhyControl, (1U << 29) | (1U << 30) | (1U << 20) | (1U << 21) | (1U << 3), 1U << 3);
    update32(1, kPhyControl0, 3U << 30, 2U << 30);
    update32(1, kPhyControl1, 1U << 20, 1U << 20);
    IOSleep(resetDelayMs);
    write32(1, kResetSet, kResetMask);
    IOSleep(resetDelayMs);
    write32(1, kResetClear, kResetMask);
    maskInterrupts();
    write8(kPower, kHighSpeedEnable);
    write8(kDeviceControl, 0);
    write8(kOtgExtendedCsr, read8(kOtgExtendedCsr) & ~UInt8(1));
    write8(kTestMode, 0);
    write8(kAddress, 0);
    stopDma();
    write32(0, kDmaFragmentWait, dmaFragmentWait);
    configureFifos();
    (void)read8(kInterruptUsb);
    (void)read16(kInterruptTx);
    (void)read16(kInterruptRx);
}

void SC9832EMusb::configureFifos()
{
    for (UInt32 index = 1; index < endpointCount; index++) {
        select(index);
        for (unsigned direction = 0; direction < 2; direction++) {
            Endpoint &endpoint = endpoints[index][direction];
            UInt8 size = 0;
            for (UInt32 bytes = endpoint.fifoBytes; bytes > 8; bytes >>= 1) { size++; }
            if (endpoint.doubleBuffered) { size |= 0x10; }
            write8(direction ? kTxFifoSize : kRxFifoSize, size);
            write16(direction ? kTxFifoAddress : kRxFifoAddress, endpoint.fifoAddress);
            flushEndpoint(index, direction, true);
        }
    }
    select(0);
    write16(kTxCsr, 0x100);
}

void SC9832EMusb::readFifo(UInt32 endpoint, UInt32 bytes)
{
    volatile UInt8 *fifo = reinterpret_cast<volatile UInt8 *>(registers[0] + 0x20 + endpoint * 4);
    for (UInt32 index = 0; index < bytes; index++) { packet[index] = *fifo; }
    __asm__ volatile("dsb sy" ::: "memory");
}

void SC9832EMusb::writeFifo(UInt32 endpoint, UInt32 bytes)
{
    volatile UInt8 *fifo = reinterpret_cast<volatile UInt8 *>(registers[0] + 0x20 + endpoint * 4);
    for (UInt32 index = 0; index < bytes; index++) { *fifo = packet[index]; }
    __asm__ volatile("dsb sy" ::: "memory");
}

void SC9832EMusb::flushEndpoint(UInt32 endpoint, unsigned direction, bool resetToggle)
{
    select(endpoint);
    if (!endpoint) {
        write16(kTxCsr, 0x100);
        return;
    }
    stopEndpointDma(endpoint, direction);
    UInt16 value = direction ? (kTxMode | kTxFlush) : kRxFlush;
    if (resetToggle) { value |= direction ? kTxClearToggle : kRxClearToggle; }
    UInt32 csr = direction ? kTxCsr : kRxCsr;
    write16(csr, value);
    if (endpoints[endpoint][direction].doubleBuffered) { write16(csr, value); }
}

SC9832EMusb::Transfer *SC9832EMusb::detachEndpoint(UInt32 endpoint, unsigned direction, IOReturn status)
{
    Endpoint &state = endpoints[endpoint][direction];
    Transfer *list = state.first;
    state.first = state.last = nullptr;
    for (Transfer *entry = list; entry; entry = entry->next) { entry->request->status = status; }
    return list;
}

SC9832EMusb::Transfer *SC9832EMusb::detachAll(IOReturn status)
{
    Transfer *list = nullptr;
    for (UInt32 endpoint = 0; endpoint < endpointCount; endpoint++) {
        for (unsigned direction = 0; direction < 2; direction++) {
            Transfer *part = detachEndpoint(endpoint, direction, status);
            if (!part) { continue; }
            Transfer *last = part;
            while (last->next) { last = last->next; }
            last->next = list;
            list = part;
        }
    }
    return list;
}

void SC9832EMusb::completeList(Transfer *list)
{
    while (list) {
        Transfer *next = list->next;
        SC9832EUsbRequest *request = list->request;
        request->next = nullptr;
        IOReturn status = request->memory->complete(kIODirectionNone);
        if (status != kIOReturnSuccess && request->status == kIOReturnSuccess) { request->status = status; }
        IOFree(list, sizeof(*list));
        SC9832EUsbCompleteRequest(this, request);
        list = next;
    }
}

void SC9832EMusb::completeFirst(UInt32 endpoint, unsigned direction, IOReturn status)
{
    Endpoint &state = endpoints[endpoint][direction];
    Transfer *entry = state.first;
    if (!entry) { return; }
    state.first = entry->next;
    if (!state.first) { state.last = nullptr; }
    entry->next = nullptr;
    entry->request->status = status;
    completeList(entry);
    if (onBus && !stopping) { signalPump(); }
    armTimeout();
}

void SC9832EMusb::handlePlatformPanic(UInt32)
{
    if (!mapped || !hardwareReady) { return; }
    // Panic may suspend a CPU holding the interrupt lock.
    write8(kPower, read8(kPower) & ~UInt8(kSoftConnect | kResume));
    write8(kInterruptUsbEnable, 0);
    write16(kInterruptTxEnable, 0);
    write16(kInterruptRxEnable, 0);
    for (UInt32 channel = 0; channel < 31; ++channel) {
        UInt32 offset = kDmaChannelBase + channel * kDmaChannelStride + kDmaInterrupt;
        write32(0, offset, 0);
    }
}

IOReturn SC9832EMusb::goOnBus(bool on)
{
    if (on && (stopping || !cableConnected)) { return kIOReturnOffline; }
    if (on == onBus) { return kIOReturnSuccess; }
    if (!on) {
        onBus = false;
        stopHardware();
        return kIOReturnSuccess;
    }
    controlStage = ControlStage::Setup;
    controlLength = controlReceived = 0;
    pendingAddress = 0;
    controlRxPending = false;
    suspended = false;
    txMask = 1;
    rxMask = 0;
    endpoints[0][0].active = endpoints[0][1].active = true;
    endpoints[0][0].stalled = endpoints[0][1].stalled = false;
    configureFifos();
    write8(kAddress, 0);
    (void)read8(kInterruptUsb);
    (void)read16(kInterruptTx);
    (void)read16(kInterruptRx);
    onBus = true;
    restoreInterrupts();
    write8(kPower, kHighSpeedEnable | kSoftConnect);
    IOLog("SC9832EMusb: connected, SPRD DMA V3 USB2 peripheral\n");
    return kIOReturnSuccess;
}

void SC9832EMusb::stopHardware()
{
    reconnectSource->cancelTimeout();
    timeoutSource->cancelTimeout();
    wakeSource->cancelTimeout();
    if (!mapped) { return; }
    write8(kPower, read8(kPower) & ~UInt8(kSoftConnect | kResume));
    maskInterrupts();
    stopDma();
    for (UInt32 index = 0; index < endpointCount; index++) {
        flushEndpoint(index, 0);
        if (index) { flushEndpoint(index, 1); }
        endpoints[index][0].active = endpoints[index][1].active = false;
    }
    Transfer *list = detachAll(kIOReturnAborted);
    completeList(list);
    if (controlInitialized) { SC9832EUsbResetControl(controlRequest()); }
}

void SC9832EMusb::handleStallEndpoint(UInt32 address, bool stalled)
{
    UInt32 index = address & 0x7f;
    if (index >= endpointCount || !onBus) { return; }
    unsigned direction = (address >> 7) & 1;
    Endpoint &endpoint = endpoints[index][direction];
    endpoint.stalled = stalled;
    select(index);
    if (!index) {
        endpoints[0][0].stalled = endpoints[0][1].stalled = stalled;
        write16(kTxCsr, stalled ? kControlSendStall | (controlRxPending ? kControlServiceRx : 0) : 0);
        controlRxPending = false;
    } else {
        UInt32 csr = direction ? kTxCsr : kRxCsr;
        UInt16 value = read16(csr);
        UInt16 mask = direction ? (kTxStall | kTxSentStall) : (kRxStall | kRxSentStall);
        value &= ~mask;
        if (stalled) { value |= direction ? kTxStall : kRxStall; }
        else { value |= direction ? kTxClearToggle : kRxClearToggle; }
        write16(csr, value);
    }
    if (!stalled) { signalPump(); }
}

void SC9832EMusb::handleAbortEndpoint(UInt32 address)
{
    UInt32 index = address & 0x7f;
    if (index >= endpointCount) { return; }
    unsigned direction = (address >> 7) & 1;
    if (mapped && (index || !preserveSetupPacket)) { flushEndpoint(index, direction); }
    Transfer *list = detachEndpoint(index, direction, kIOReturnAborted);
    if (index && list) {
        IOLog("SC9832EMusb: abort ep=0x%lx actual=%lu length=%lu\n", address,
              list->request->actual, list->request->length);
    }
    completeList(list);
    armTimeout();
}

IOReturn SC9832EMusb::prepareAddress(UInt32 address)
{
    if (address > 127) { return kIOReturnBadArgument; }
    pendingAddress = UInt8(address);
    return kIOReturnSuccess;
}

IOReturn SC9832EMusb::commitAddress(UInt32 address)
{
    if (address > 127 || address != pendingAddress) { return kIOReturnBadArgument; }
    write8(kAddress, pendingAddress);
    return kIOReturnSuccess;
}

SInt32 SC9832EMusb::getConnectionSpeed()
{
    if (!cableConnected) { return -1; }
    if (!onBus) { return 1; }
    return (read8(kPower) & kHighSpeedMode) ? 2 : 1;
}

IOReturn SC9832EMusb::provideEndpointIDsForConfiguration(OSArray *interfaces, UInt8 *addresses)
{
    UInt32 baseIn = 1, baseOut = 1, output = 0;
    for (unsigned index = 0; index < interfaces->getCount(); index++) {
        OSObject *interface = interfaces->getObject(index);
        UInt32 maximumIn = 0, maximumOut = 0;
        for (UInt32 alternate = 0; alternate < SC9832EUsbAltCount(interface); alternate++) {
            UInt32 usedIn = 0, usedOut = 0;
            UInt32 count = SC9832EUsbEndpointCount(interface, alternate);
            for (UInt32 endpoint = 0; endpoint < count; endpoint++) {
                OSObject *descriptor = SC9832EUsbEndpoint(interface, endpoint, alternate);
                UInt32 direction = SC9832EUsbEndpointDirection(descriptor);
                if (direction > 1) { return kIOReturnBadArgument; }
                UInt32 number = direction ? baseIn + usedIn++ : baseOut + usedOut++;
                if (number >= endpointCount) { return kIOReturnNoResources; }
                addresses[output++] = UInt8(number | (direction ? 0x80 : 0));
            }
            if (usedIn > maximumIn) { maximumIn = usedIn; }
            if (usedOut > maximumOut) { maximumOut = usedOut; }
        }
        baseIn += maximumIn;
        baseOut += maximumOut;
    }
    return kIOReturnSuccess;
}

void SC9832EMusb::prepareConfiguration(OSArray *interfaces)
{
    (void)interfaces;
    Transfer *list = nullptr;
    for (UInt32 index = 1; index < endpointCount; index++) {
        for (unsigned direction = 0; direction < 2; direction++) {
            endpoints[index][direction].active = false;
            Transfer *part = detachEndpoint(index, direction, kIOReturnAborted);
            if (part) {
                Transfer *last = part;
                while (last->next) { last = last->next; }
                last->next = list;
                list = part;
            }
            flushEndpoint(index, direction);
        }
    }
    txMask = 1;
    rxMask = 0;
    completeList(list);
    restoreInterrupts();
    armTimeout();
}

IOReturn SC9832EMusb::activateEndpoint(UInt32 address, UInt32 type, UInt32 packetSize, UInt32 interval)
{
    (void)interval;
    UInt32 index = address & 0x7f;
    unsigned direction = (address >> 7) & 1;
    if (index >= endpointCount || (address & ~0xffU)) { return kIOReturnBadArgument; }
    if (type == 1) { return kIOReturnUnsupported; }
    if ((index && type != 2 && type != 3) || (!index && type != 0) ||
        !packetSize || packetSize > kPacketBytes || packetSize > endpoints[index][direction].fifoBytes ||
        (!index && packetSize != 64) || (type == 2 && packetSize > (getConnectionSpeed() == 2 ? 512U : 64U))) {
        return kIOReturnBadArgument;
    }
    Endpoint &endpoint = endpoints[index][direction];
    if (index && !endpoint.dmaBuffer) {
        IOOptionBits options = kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone | kIODirectionInOut;
        auto *data = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, dmaBufferBytes,
                kDmaAddressMask & ~(UInt64(dmaBufferBytes) - 1));
        auto *table = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, PAGE_SIZE,
                kDmaAddressMask & ~UInt64(PAGE_SIZE - 1));
        IOByteCount dataSpan = 0, tableSpan = 0;
        UInt64 dataAddress = data ? data->getPhysicalSegment(0, &dataSpan, kIOMemoryMapperNone) : 0;
        UInt64 tableAddress = table ? table->getPhysicalSegment(0, &tableSpan, kIOMemoryMapperNone) : 0;
        if (!dataAddress || !tableAddress || dataSpan < dmaBufferBytes || tableSpan < sizeof(DmaDescriptor) ||
            (dataAddress & (dmaBufferBytes - 1)) || (tableAddress & (PAGE_SIZE - 1)) ||
            dataAddress > kDmaAddressMask - dmaBufferBytes + 1 ||
            tableAddress > kDmaAddressMask - sizeof(DmaDescriptor) + 1) {
            if (data) { data->release(); }
            if (table) { table->release(); }
            IOLog("SC9832EMusb: DMA allocation failed ep=0x%lx\n", address);
            return kIOReturnNoMemory;
        }
        endpoint.dmaBuffer = data;
        endpoint.dmaTable = table;
        endpoint.dmaAddress = dataAddress;
        endpoint.tableAddress = tableAddress;
    }
    endpoint.packetSize = UInt16(packetSize);
    endpoint.stalled = false;
    endpoint.active = true;
    flushEndpoint(index, direction, true);
    if (index) {
        select(index);
        write16(direction ? kTxMaxPacket : kRxMaxPacket, UInt16(packetSize));
        if (!direction && type == 3) { write16(kRxCsr, kRxDisableNyet); }
        if (direction) { txMask |= UInt16(1U << index); }
        else { rxMask |= UInt16(1U << index); }
    }
    restoreInterrupts();
    return kIOReturnSuccess;
}

IOReturn SC9832EMusb::deactivateEndpoint(UInt32 address)
{
    UInt32 index = address & 0x7f;
    if (index >= endpointCount) { return kIOReturnBadArgument; }
    unsigned direction = (address >> 7) & 1;
    endpoints[index][direction].active = false;
    if (index) {
        if (direction) { txMask &= ~UInt16(1U << index); }
        else { rxMask &= ~UInt16(1U << index); }
    }
    handleAbortEndpoint(address);
    restoreInterrupts();
    return kIOReturnSuccess;
}

IOBufferMemoryDescriptor *SC9832EMusb::allocateBuffer(IOOptionBits options, UInt64 length)
{
    if (!length || length > maximumTransferBytes) { return nullptr; }
    return IOBufferMemoryDescriptor::withOptions(options, vm_size_t(length), 1);
}

bool SC9832EMusb::isEndpointStalled(UInt32 address)
{
    UInt32 index = address & 0x7f;
    return index < endpointCount && endpoints[index][(address >> 7) & 1].stalled;
}

void SC9832EMusb::resetEndpointDataToggle(UInt32 address)
{
    UInt32 index = address & 0x7f;
    if (!index || index >= endpointCount) { return; }
    unsigned direction = (address >> 7) & 1;
    select(index);
    UInt32 csr = direction ? kTxCsr : kRxCsr;
    write16(csr, read16(csr) | (direction ? kTxClearToggle : kRxClearToggle));
}

void SC9832EMusb::reconnect()
{
    if (!onBus || stopping) { return; }
    write8(kPower, read8(kPower) & ~kSoftConnect);
    reconnectSource->setTimeoutMS(reconnectDelayMs);
}

void SC9832EMusb::reconnectAction(OSObject *owner, IOTimerEventSource *)
{
    auto *device = static_cast<SC9832EMusb *>(owner);
    if (device->onBus && !device->stopping) {
        device->write8(kPower, device->read8(kPower) | kSoftConnect);
    }
}

IOReturn SC9832EMusb::doRemoteWakeGated()
{
    if (!onBus || stopping) { return kIOReturnOffline; }
    if (!suspended) { return kIOReturnNotReady; }
    write8(kPower, read8(kPower) | kResume);
    wakeSource->setTimeoutMS(10);
    return kIOReturnSuccess;
}

void SC9832EMusb::wakeAction(OSObject *owner, IOTimerEventSource *)
{
    auto *device = static_cast<SC9832EMusb *>(owner);
    if (device->onBus && !device->stopping) {
        device->write8(kPower, device->read8(kPower) & ~kResume);
    }
}

IOReturn SC9832EMusb::ioGated(SC9832EUsbRequest *request)
{
    if (!onBus || stopping) { return kIOReturnOffline; }
    if (request->isochronous) { return kIOReturnUnsupported; }
    UInt32 index = request->endpoint & 0x7f;
    unsigned direction = (request->endpoint >> 7) & 1;
    if (index >= endpointCount || (request->endpoint & ~0xffU) ||
        !request->memory || request->length > maximumTransferBytes ||
        request->length > request->memory->getLength()) { return kIOReturnBadArgument; }
    if (!index && (!direction ||
        (controlStage == ControlStage::StatusIn ? request->length != 0 :
         (controlStage != ControlStage::DataIn || request->length > controlLength - controlReceived)))) {
        return kIOReturnBadArgument;
    }
    Endpoint &endpoint = endpoints[index][direction];
    if (!endpoint.active || endpoint.stalled) { return kIOReturnNotReady; }
    Transfer *transfer = static_cast<Transfer *>(IOMalloc(sizeof(Transfer)));
    if (!transfer) { return kIOReturnNoMemory; }
    IOReturn status = request->memory->prepare(kIODirectionNone);
    if (status != kIOReturnSuccess) { IOFree(transfer, sizeof(*transfer)); return status; }
    transfer->next = nullptr;
    transfer->request = request;
    transfer->packetBytes = 0;
    transfer->inFlight = false;
    transfer->timeoutMs = request->timeoutMs ? request->timeoutMs : (direction ? defaultTimeoutMs : 0);
    transfer->deadline = 0;
    request->actual = 0;
    request->status = kIOReturnSuccess;
    if (endpoint.last) { endpoint.last->next = transfer; }
    else { endpoint.first = transfer; }
    endpoint.last = transfer;
    signalPump();
    armTimeout();
    return kIOReturnSuccess;
}

void SC9832EMusb::pumpEndpoint(UInt32 index, unsigned direction)
{
    Endpoint &endpoint = endpoints[index][direction];
    Transfer *transfer = endpoint.first;
    if (!onBus || stopping || !endpoint.active || endpoint.stalled || !transfer) { return; }
    if (!index) { handleControl(); return; }
    if (endpoint.dmaActive) { return; }
    SC9832EUsbRequest *request = transfer->request;
    IOByteCount remaining = request->length - request->actual;
    UInt32 limit = dmaBufferBytes < kDmaMaximumBlockBytes ? dmaBufferBytes : kDmaMaximumBlockBytes;
    UInt32 count = remaining < limit ? UInt32(remaining) : limit;
    if (remaining > count) { count -= count % endpoint.packetSize; }
    void *buffer = endpoint.dmaBuffer->getBytesNoCopy();
    if (direction && count && request->memory->readBytes(request->actual, buffer, count) != count) {
        completeFirst(index, direction, kIOReturnIOError);
        return;
    }
    IOReturn status = count ? IOFlushProcessorCache(kernel_task, reinterpret_cast<IOVirtualAddress>(buffer), count)
                           : kIOReturnSuccess;
    auto *descriptor = static_cast<DmaDescriptor *>(endpoint.dmaTable->getBytesNoCopy());
    *descriptor = {UInt32(endpoint.dmaAddress), kDmaFragmentBytes, UInt16(count),
                   kDmaDescriptorEnd | kDmaDescriptorInterrupt | (UInt32(endpoint.dmaAddress >> 32) << 8), 0};
    if (status == kIOReturnSuccess) {
        status = IOFlushProcessorCache(kernel_task, reinterpret_cast<IOVirtualAddress>(descriptor), sizeof(*descriptor));
    }
    if (status != kIOReturnSuccess) { completeFirst(index, direction, status); return; }
    UInt32 channel = index + (direction ? 0 : 15);
    UInt32 base = kDmaChannelBase + (channel - 1) * kDmaChannelStride;
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(irqLock);
    pendingDmaEvents[channel - 1] = 0;
    write32(0, base + kDmaInterrupt, kDmaInterruptClearMask);
    write32(0, base + kDmaPause, 0);
    write32(0, base + kDmaList, UInt32(endpoint.tableAddress));
    write32(0, base + kDmaAddressHigh, UInt32(endpoint.tableAddress >> 32) << 4);
    select(index);
    if (direction) {
        write16(kTxCsr, (read16(kTxCsr) | kTxWriteZeroClear | kTxMode | kTxDmaMode | kTxDmaEnable | kTxAutoSet)
                & ~kTxUnderrun);
    } else {
        // RXPKTRDY is WZC; preserving it leaves queued packets for DMA.
        write16(kRxCsr, read16(kRxCsr) | kRxWriteZeroClear | kRxDmaMode | kRxDmaEnable | kRxAutoClear);
    }
    endpoint.dmaBytes = count;
    endpoint.dmaActive = true;
    activeDmaChannels |= 1U << (channel - 1);
    UInt32 enables = kDmaListInterruptEnable | kDmaClearInterruptEnable;
    if (!direction) { enables |= kDmaRxInterruptEnable; }
    write32(0, base + kDmaInterrupt, enables);
    write32(0, base + kDmaConfiguration, kDmaEnable);
    IOSimpleLockUnlockEnableInterrupt(irqLock, state);
}

void SC9832EMusb::handleDmaInterrupts()
{
    for (UInt32 channel = 1; channel <= 31; channel++) {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(irqLock);
        UInt32 events = pendingDmaEvents[channel - 1];
        pendingDmaEvents[channel - 1] = 0;
        IOSimpleLockUnlockEnableInterrupt(irqLock, state);
        if (!events) { continue; }
        if (channel == 31) { IOLog("SC9832EMusb: unexpected DMA channel %lu event=0x%lx\n", channel, events); continue; }
        unsigned direction = channel <= 15 ? 1 : 0;
        UInt32 index = direction ? channel : channel - 15;
        Endpoint &endpoint = endpoints[index][direction];
        Transfer *transfer = endpoint.first;
        if (!endpoint.dmaActive || !transfer) { continue; }
        UInt32 base = kDmaChannelBase + (channel - 1) * kDmaChannelStride;
        if (events & (kDmaStartInterrupt | kDmaClearInterrupt)) {
            IOLog("SC9832EMusb: DMA error channel=%lu event=0x%lx\n", channel, events);
            if (events & kDmaClearInterrupt) {
                state = IOSimpleLockLockDisableInterrupt(irqLock);
                pendingDmaEvents[channel - 1] |= kDmaClearInterrupt;
                IOSimpleLockUnlockEnableInterrupt(irqLock, state);
            }
            flushEndpoint(index, direction);
            completeFirst(index, direction, kIOReturnIOError);
            continue;
        }
        if (!(events & kDmaListInterrupt)) { continue; }
        UInt32 remaining = direction ? 0 : (read32(0, base + kDmaLength) >> 16);
        state = IOSimpleLockLockDisableInterrupt(irqLock);
        write32(0, base + kDmaConfiguration, 0);
        write32(0, base + kDmaInterrupt, kDmaInterruptClearMask);
        pendingDmaEvents[channel - 1] = 0;
        activeDmaChannels &= ~(1U << (channel - 1));
        endpoint.dmaActive = false;
        IOSimpleLockUnlockEnableInterrupt(irqLock, state);
        if (remaining > endpoint.dmaBytes) {
            IOLog("SC9832EMusb: invalid DMA residue channel=%lu residue=%lu length=%lu\n",
                  channel, remaining, endpoint.dmaBytes);
            flushEndpoint(index, direction);
            completeFirst(index, direction, kIOReturnOverrun);
            continue;
        }
        UInt32 actual = endpoint.dmaBytes - remaining;
        SC9832EUsbRequest *request = transfer->request;
        IOReturn status = kIOReturnSuccess;
        if (!direction && actual) {
            void *buffer = endpoint.dmaBuffer->getBytesNoCopy();
            status = IOFlushProcessorCache(kernel_task, reinterpret_cast<IOVirtualAddress>(buffer), actual);
            if (status == kIOReturnSuccess) {
                IOByteCount written = request->memory->writeBytes(request->actual, buffer, actual);
                request->actual += written;
                if (written != actual) { status = kIOReturnIOError; }
            }
        } else { request->actual += actual; }
        if (status != kIOReturnSuccess || actual < endpoint.dmaBytes || request->actual == request->length) {
            completeFirst(index, direction, status);
        } else { pumpEndpoint(index, direction); }
    }
}

void SC9832EMusb::handleControl()
{
    select(0);
    UInt16 csr = read16(kTxCsr);
    if (csr & (kControlSentStall | kControlSetupEnd)) {
        preserveSetupPacket = (csr & kControlRxReady) != 0;
        write16(kTxCsr, (csr & kControlSetupEnd) ? kControlServiceSetup : 0);
        Transfer *in = detachEndpoint(0, 1, kIOReturnAborted);
        Transfer *out = detachEndpoint(0, 0, kIOReturnAborted);
        endpoints[0][0].stalled = endpoints[0][1].stalled = false;
        controlStage = ControlStage::Setup;
        controlRxPending = false;
        completeList(in);
        completeList(out);
        if (!onBus || stopping || !controlInitialized) { preserveSetupPacket = false; return; }
        SC9832EUsbResetControl(controlRequest());
        preserveSetupPacket = false;
        if (!onBus || stopping || !controlInitialized) { return; }
        select(0);
        csr = read16(kTxCsr);
    }
    if (controlStage == ControlStage::StatusOut && !(csr & kControlTxReady)) {
        Transfer *response = endpoints[0][1].first;
        if (response && response->inFlight) {
            response->request->actual += response->packetBytes;
            completeFirst(0, 1, kIOReturnSuccess);
            if (!onBus || stopping) { return; }
            select(0);
            csr = read16(kTxCsr);
        }
    }
    if (csr & kControlDataEnd) { return; }
    if (controlStage == ControlStage::StatusOut && !(csr & kControlTxReady)) {
        // MUSB consumes the status OUT handshake when DATAEND clears.
        controlStage = ControlStage::Setup;
        SC9832EUsbInputData(controlRequest(), nullptr, 0);
        if (!onBus || stopping) { return; }
        select(0);
        csr = read16(kTxCsr);
        if ((csr & kControlRxReady) && !read16(kRxCount)) {
            write16(kTxCsr, kControlServiceRx);
            csr = read16(kTxCsr);
        }
    }
    if (controlStage == ControlStage::Setup && (csr & kControlRxReady)) {
        UInt32 count = read16(kRxCount);
        if (count != 8) { write16(kTxCsr, kControlServiceRx | kControlSendStall); return; }
        readFifo(0, 8);
        UInt8 setup[8];
        memcpy(setup, packet, sizeof(setup));
        controlLength = UInt16(setup[6] | (UInt16(setup[7]) << 8));
        controlReceived = 0;
        controlStage = controlLength ? ((setup[0] & 0x80) ? ControlStage::DataIn : ControlStage::DataOut)
                                     : ControlStage::StatusIn;
        controlRxPending = !controlLength;
        if (!controlRxPending) { write16(kTxCsr, kControlServiceRx); }
        SC9832EUsbInputSetup(controlRequest(), setup);
        IOReturn result = SC9832EUsbProcessSetup(controlRequest());
        if (result != kIOReturnSuccess) { handleStallEndpoint(0, true); }
        return;
    }
    if (controlStage == ControlStage::DataOut && (csr & kControlRxReady)) {
        UInt32 count = read16(kRxCount);
        if (count > 64 || count > controlLength - controlReceived) {
            write16(kTxCsr, kControlServiceRx | kControlSendStall);
            return;
        }
        readFifo(0, count);
        controlReceived += UInt16(count);
        bool last = count < 64 || controlReceived == controlLength;
        controlRxPending = last;
        if (last) { controlStage = ControlStage::StatusIn; }
        else { write16(kTxCsr, kControlServiceRx); }
        SC9832EUsbInputData(controlRequest(), packet, count);
        return;
    }
    Transfer *transfer = endpoints[0][1].first;
    if ((controlStage != ControlStage::DataIn && controlStage != ControlStage::StatusIn) || !transfer ||
        (csr & kControlTxReady)) { return; }
    SC9832EUsbRequest *request = transfer->request;
    if (transfer->inFlight) {
        request->actual += transfer->packetBytes;
        transfer->inFlight = false;
        if (request->actual == request->length) {
            if (controlStage == ControlStage::StatusIn) { controlStage = ControlStage::Setup; }
            completeFirst(0, 1, kIOReturnSuccess);
            signalPump();
            return;
        }
    }
    if (controlStage == ControlStage::StatusIn) {
        if (request->length) { completeFirst(0, 1, kIOReturnBadArgument); handleStallEndpoint(0, true); return; }
        transfer->inFlight = true;
        transfer->packetBytes = 0;
        write16(kTxCsr, kControlDataEnd | (controlRxPending ? kControlServiceRx : 0));
        controlRxPending = false;
        return;
    }
    IOByteCount remaining = request->length - request->actual;
    UInt32 count = UInt32(remaining < 64 ? remaining : 64);
    if (count && request->memory->readBytes(request->actual, packet, count) != count) {
        completeFirst(0, 1, kIOReturnIOError);
        handleStallEndpoint(0, true);
        return;
    }
    bool dataEnd = count < 64 || controlReceived + count == controlLength;
    controlReceived += UInt16(count);
    writeFifo(0, count);
    transfer->packetBytes = count;
    transfer->inFlight = true;
    write16(kTxCsr, kControlTxReady | (dataEnd ? kControlDataEnd : 0));
    if (dataEnd) { controlStage = ControlStage::StatusOut; }
}

void SC9832EMusb::handleReset()
{
    // Hardware reset clears EP0; a SETUP may already be waiting when callbacks run.
    preserveSetupPacket = true;
    Transfer *list = detachAll(kIOReturnAborted);
    txMask = 1;
    rxMask = 0;
    controlStage = ControlStage::Setup;
    controlLength = controlReceived = 0;
    pendingAddress = 0;
    controlRxPending = false;
    suspended = false;
    for (UInt32 index = 0; index < endpointCount; index++) {
        for (unsigned direction = 0; direction < 2; direction++) {
            endpoints[index][direction].active = !index;
            endpoints[index][direction].stalled = false;
            if (index) { flushEndpoint(index, direction, true); }
        }
    }
    write8(kAddress, 0);
    completeList(list);
    if (controlInitialized && onBus && !stopping) {
        SC9832EUsbResetControl(controlRequest());
        if (controlInitialized && onBus && !stopping) { SC9832EUsbHandleReset(this); }
    }
    preserveSetupPacket = false;
    armTimeout();
}

void SC9832EMusb::interrupt(void *context)
{
    auto *device = static_cast<SC9832EMusb *>(context);
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(device->irqLock);
    UInt64 usb = device->read8(kInterruptUsb);
    UInt64 tx = device->read16(kInterruptTx);
    UInt64 rx = device->read16(kInterruptRx);
    UInt32 dma = device->read32(0, kDmaInterruptStatus) & ~device->abortingDmaChannel;
    for (UInt32 channel = 0; channel < 31; channel++) {
        if (!(dma & (1U << channel))) { continue; }
        UInt32 offset = kDmaChannelBase + channel * kDmaChannelStride + kDmaInterrupt;
        UInt32 events = device->read32(0, offset);
        // Acknowledge only observed causes; another cause may arrive before this write.
        UInt32 clear = (events & (kDmaListInterrupt | kDmaStartInterrupt | kDmaRxInterrupt)) << 8;
        device->write32(0, offset, clear);
        device->pendingDmaEvents[channel] |= events & kDmaInterruptStatusMask;
    }
    UInt64 status = usb | (tx << 8) | (rx << 24);
    if (status || dma) {
        device->maskInterruptsLocked();
        device->pendingInterrupts |= status;
        device->interruptSource->interruptOccurred(nullptr, nullptr, 0);
    }
    IOSimpleLockUnlockEnableInterrupt(device->irqLock, state);
}

void SC9832EMusb::interruptAction(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<SC9832EMusb *>(owner)->handleInterrupts();
}

void SC9832EMusb::handleInterrupts()
{
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(irqLock);
    UInt64 status = pendingInterrupts;
    pendingInterrupts = 0;
    IOSimpleLockUnlockEnableInterrupt(irqLock, state);
    if (!onBus || stopping) { return; }
    UInt8 usb = UInt8(status);
    if (usb & kUsbReset) {
        handleReset();
    }
    if (usb & kUsbDisconnect) {
        pollVbus();
        if (!onBus) { return; }
    }
    if (usb & kUsbSuspend) { suspended = true; SC9832EUsbSuspend(this); }
    if (usb & kUsbResume) { suspended = false; SC9832EUsbResume(this); }
    if (!onBus || stopping) { return; }
    UInt16 tx = UInt16(status >> 8);
    UInt16 rx = UInt16(status >> 24);
    if ((tx & 1) || (status & kSoftwarePump)) { handleControl(); }
    handleDmaInterrupts();
    if (!onBus || stopping) { return; }
    for (UInt32 index = 1; index < endpointCount; index++) {
        if ((tx & (1U << index)) || (status & kSoftwarePump)) { pumpEndpoint(index, 1); }
        if ((rx & (1U << index)) || (status & kSoftwarePump)) { pumpEndpoint(index, 0); }
    }
    restoreInterrupts();
    armTimeout();
}

void SC9832EMusb::armTimeout()
{
    if (!timeoutSource) { return; }
    UInt64 next = UINT64_MAX;
    for (UInt32 index = 0; index < endpointCount; index++) {
        for (unsigned direction = 0; direction < 2; direction++) {
            Transfer *entry = endpoints[index][direction].first;
            if (!entry || !entry->timeoutMs) { continue; }
            if (!entry->deadline) {
                clock_interval_to_deadline(entry->timeoutMs, kMillisecondScale, &entry->deadline);
            }
            if (entry->deadline < next) { next = entry->deadline; }
        }
    }
    if (next == UINT64_MAX || stopping) { timeoutSource->cancelTimeout(); return; }
    timeoutSource->wakeAtTime(next);
}

void SC9832EMusb::timeoutAction(OSObject *owner, IOTimerEventSource *)
{
    auto *device = static_cast<SC9832EMusb *>(owner);
    if (!device->onBus || device->stopping) { return; }
    UInt64 now;
    clock_get_uptime(&now);
    for (UInt32 index = 0; index < device->endpointCount; index++) {
        for (unsigned direction = 0; direction < 2; direction++) {
            Endpoint &endpoint = device->endpoints[index][direction];
            Transfer *entry = endpoint.first;
            if (entry && entry->deadline && entry->deadline <= now) {
                IOLog("SC9832EMusb: timeout ep=0x%lx actual=%lu length=%lu\n",
                      index | (direction ? 0x80U : 0), entry->request->actual, entry->request->length);
                device->flushEndpoint(index, direction);
                if (!index) {
                    device->controlStage = ControlStage::Setup;
                    device->controlRxPending = false;
                }
                device->completeFirst(index, direction, kIOReturnTimeout);
                if (!device->onBus || device->stopping) { return; }
                if (!index && device->controlInitialized && !device->stopping) {
                    SC9832EUsbResetControl(device->controlRequest());
                }
            }
        }
    }
    device->armTimeout();
}

bool SC9832EMusb::start(IOService *provider)
{
    hostCableType = OSSymbol::withCStringNoCopy("USBHost");
    detachedCableType = OSSymbol::withCStringNoCopy("Detached");
    if (!hostCableType || !detachedCableType) {
        IOLog("SC9832EMusb: cannot allocate USB cable state symbols\n");
        return false;
    }
    workLoop = IOWorkLoop::workLoop();
    irqLock = IOSimpleLockAlloc();
    if (!irqLock || !workLoop || !mapResources(provider) || !readConfiguration(provider)) {
        IOLog("SC9832EMusb: invalid controller resources\n");
        return false;
    }
    interruptSource = IOInterruptEventSource::interruptEventSource(this, interruptAction);
    timeoutSource = IOTimerEventSource::timerEventSource(kIOTimerEventSourceOptionsPriorityWorkLoop, this, timeoutAction);
    reconnectSource = IOTimerEventSource::timerEventSource(kIOTimerEventSourceOptionsPriorityWorkLoop, this, reconnectAction);
    wakeSource = IOTimerEventSource::timerEventSource(kIOTimerEventSourceOptionsPriorityWorkLoop, this, wakeAction);
    vbusSource = IOTimerEventSource::timerEventSource(kIOTimerEventSourceOptionsPriorityWorkLoop, this, vbusAction);
    IOEventSource *sources[] = {interruptSource, timeoutSource, reconnectSource, wakeSource, vbusSource};
    for (unsigned index = 0; index < 5; index++) {
        if (!sources[index] || workLoop->addEventSource(sources[index]) != kIOReturnSuccess) { return false; }
        sourcesAdded[index] = true;
    }
    update32(2, 0, (1U << 22) | (1U << 16), (1U << 22) | (1U << 16));
    if (read32(5, kHardwareLockVersion) < 0x100) {
        IOLog("SC9832EMusb: unsupported ADI hardware lock version\n");
        return false;
    }
    bool sensedVbus = false;
    IOReturn status = readVbus(sensedVbus, true);
    if (status != kIOReturnSuccess) {
        IOLog("SC9832EMusb: cannot enable VBUS sensing: 0x%x\n", status);
        return false;
    }
    initializeHardware();
    hardwareReady = true;
    baseStarted = true;
    if (!IOUSBDeviceController::start(provider)) { return false; }
    status = armcpu_spi_attach(interruptId, false, interrupt, this, nullptr, nullptr);
    if (status != kIOReturnSuccess) { IOLog("SC9832EMusb: interrupt attach failed: 0x%x\n", status); return false; }
    irqAttached = true;
    status = workLoop->runAction(initializeAction, this);
    if (status != kIOReturnSuccess) { IOLog("SC9832EMusb: controller initialization failed: 0x%x\n", status); }
    return status == kIOReturnSuccess;
}

IOReturn SC9832EMusb::initializeAction(OSObject *owner, void *, void *, void *, void *)
{
    auto *device = static_cast<SC9832EMusb *>(owner);
    device->controlInitialized = true;
    SC9832EUsbInitialize(device);
    device->controlInitialized = device->controlRequest() != nullptr;
    if (!device->controlInitialized) { return kIOReturnNoMemory; }
    publishResource("AppleUSBCableType", const_cast<OSSymbol *>(device->detachedCableType));
    device->pollVbus();
    return kIOReturnSuccess;
}

void SC9832EMusb::stop(IOService *provider)
{
    if (workLoop) { workLoop->runAction(stopAction, this, provider); }
    else { stopAction(this, provider, nullptr, nullptr, nullptr); }
}

IOReturn SC9832EMusb::stopAction(OSObject *owner, void *provider, void *, void *, void *)
{
    auto *device = static_cast<SC9832EMusb *>(owner);
    if (device->stopping) { return kIOReturnSuccess; }
    device->stopping = true;
    device->onBus = false;
    if (device->vbusSource) { device->vbusSource->cancelTimeout(); }
    if (device->hardwareReady) { device->stopHardware(); }
    if (device->irqAttached) {
        IOReturn status = armcpu_spi_detach(device->interruptId, interrupt, device);
        if (status != kIOReturnSuccess) { panic("SC9832EMusb: cannot detach interrupt: 0x%x", status); }
        device->irqAttached = false;
    }
    if (device->irqLock) {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(device->irqLock);
        device->pendingInterrupts = 0;
        IOSimpleLockUnlockEnableInterrupt(device->irqLock, state);
    }
    if (device->interruptSource) { device->interruptSource->disable(); }
    device->cableConnected = false;
    if (device->detachedCableType) { publishResource("AppleUSBCableType", const_cast<OSSymbol *>(device->detachedCableType)); }
    if (device->baseStarted) {
        device->IOUSBDeviceController::stop(static_cast<IOService *>(provider));
        device->baseStarted = false;
    }
    device->controlInitialized = false;
    if (device->mapped && device->hardwareReady) {
        device->update32(1, kPhyTest, kVbusValid, 0);
        device->update32(2, kAonPower, kPhyPowerDown, kPhyPowerDown);
        device->update32(3, kAnalogIsolation, 1, 1);
        device->update32(1, kGateEnable, kCoreGate, 0);
        device->hardwareReady = false;
    }
    return kIOReturnSuccess;
}

void SC9832EMusb::free()
{
    if (hardwareReady || irqAttached || baseStarted) { stop(getProvider()); }
    IOEventSource *sources[] = {interruptSource, timeoutSource, reconnectSource, wakeSource, vbusSource};
    for (unsigned index = 0; index < 5; index++) {
        if (sources[index]) {
            if (sourcesAdded[index]) { workLoop->removeEventSource(sources[index]); }
            sources[index]->release();
        }
    }
    if (workLoop) { workLoop->release(); workLoop = nullptr; }
    if (irqLock) { IOSimpleLockFree(irqLock); }
    for (UInt32 index = 1; index < endpointCount; index++) {
        for (unsigned direction = 0; direction < 2; direction++) {
            Endpoint &endpoint = endpoints[index][direction];
            if (endpoint.dmaActive) { panic("SC9832EMusb: freeing active DMA endpoint %lu", index); }
            if (endpoint.dmaTable) { endpoint.dmaTable->release(); }
            if (endpoint.dmaBuffer) { endpoint.dmaBuffer->release(); }
        }
    }
    for (IOMemoryMap *mapping : maps) { if (mapping) { mapping->release(); } }
    if (hostCableType) { hostCableType->release(); }
    if (detachedCableType) { detachedCableType->release(); }
    IOUSBDeviceController::free();
}
