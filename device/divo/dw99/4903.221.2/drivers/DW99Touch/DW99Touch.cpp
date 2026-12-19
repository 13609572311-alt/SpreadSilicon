// SPDX-License-Identifier: GPL-2.0-only
#include <IOHIDDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>

extern "C" IOReturn armcpu_spi_attach(UInt32, bool, void (*)(void *), void *, UInt32 *, UInt64 *);
extern "C" IOReturn armcpu_spi_detach(UInt32, void (*)(void *), void *);

namespace {
constexpr UInt32 kI2cControl = 0x00, kI2cAddress = 0x04, kI2cCount = 0x08;
constexpr UInt32 kI2cReceive = 0x0c, kI2cTransmit = 0x10, kI2cStatus = 0x14;
constexpr UInt32 kI2cDivider0 = 0x20, kI2cDivider1 = 0x24, kI2cStartDivider = 0x28, kI2cReset = 0x2c;
constexpr UInt32 kI2cStart = 1, kI2cInterruptEnable = 1U << 1, kI2cEnable = 1U << 2;
constexpr UInt32 kI2cRead = 1U << 3, kI2cDividerOption = 1U << 8, kI2cSuppressStop = 1U << 20;
constexpr UInt32 kI2cNoAck = 1U << 1, kI2cInterrupt = 1U << 2, kI2cFifoEmpty = 1U << 3;
constexpr UInt32 kGpioData = 0, kGpioMask = 4, kGpioDirection = 8, kGpioSense = 0x0c;
constexpr UInt32 kGpioBothEdges = 0x10, kGpioPolarity = 0x14, kGpioEnable = 0x18;
constexpr UInt32 kGpioPending = 0x20, kGpioClear = 0x24, kGpioInputEnable = 0x28;
constexpr UInt32 kGateSet = 0x1000, kAdiCommand = 0x28, kAdiReadData = 0x2c, kAdiFifo = 0x30;
constexpr UInt32 kAdiBusy = 1U << 31, kAdiEmpty = 1U << 10, kLockToken = 0x800;
constexpr UInt32 kLockVersion = 0xffc, kLockRelease = 0x55aa10c5;
constexpr UInt32 kPowerProtection = 0xefc, kPowerUnlock = 0x6e7f, kPowerUnlocked = 1U << 15;
constexpr UInt32 kSdCorePowerDown = 0xcf4, kSdCoreVoltage = 0xcf8;
constexpr UInt16 kTouchData = 0xd000, kTouchNormal = 0xd109;
constexpr unsigned kContacts = 5;

#define TOUCH_FINGER_DESCRIPTOR \
    0x09,0x22,0xa1,0x02,0x09,0x42,0x15,0,0x25,1,0x75,1,0x95,1,0x81,2, \
    0x09,0x47,0x81,2,0x75,6,0x95,1,0x81,3, \
    0x09,0x51,0x75,8,0x95,1,0x15,0,0x25,4,0x81,2, \
    0x05,1,0x09,0x30,0x15,0,0x26,0xff,0x7f,0x75,16,0x95,1,0x81,2, \
    0x09,0x31,0x81,2,0x05,0x0d,0xc0
const UInt8 kDescriptor[] = {
    0x05,0x0d,0x09,4,0xa1,1,0x85,1,
    TOUCH_FINGER_DESCRIPTOR, TOUCH_FINGER_DESCRIPTOR, TOUCH_FINGER_DESCRIPTOR,
    TOUCH_FINGER_DESCRIPTOR, TOUCH_FINGER_DESCRIPTOR,
    0x09,0x54,0x75,8,0x95,1,0x15,0,0x25,5,0x81,2,
    0x09,0x55,0x75,8,0x95,1,0x15,0,0x25,5,0xb1,2,0xc0,
};
#undef TOUCH_FINGER_DESCRIPTOR

bool cell(IORegistryEntry *provider, const char *name, UInt32 &value)
{
    auto *data = OSDynamicCast(OSData, provider->getProperty(name));
    if (!data || data->getLength() != sizeof(value)) { return false; }
    memcpy(&value, data->getBytesNoCopy(), sizeof(value));
    return true;
}
}

class DW99Touch : public IOHIDDevice {
    OSDeclareDefaultStructors(DW99Touch)
    enum Region { I2c, Gpio, Clock, Apb, Aon, Adi, HardwareLock, Pins, RegionCount };
    IOMemoryMap *maps[RegionCount] = {};
    mach_vm_address_t registers[RegionCount] = {};
    UInt64 adiPhysical = 0;
    IOWorkLoop *loop = nullptr;
    IOInterruptEventSource *events = nullptr;
    UInt32 interruptId = 0, address = 0, sourceClock = 0, busFrequency = 0;
    UInt32 irqGpio = 0, resetGpio = 0, width = 0, height = 0, timeoutUs = 0;
    UInt32 adiSlave = 0, adiTimeoutUs = 0, lockTimeoutUs = 0;
    UInt32 powerSettleMs = 0, resetLowMs = 0, resetHighMs = 0, initDelayMs = 0;
    UInt32 active = 0;
    UInt16 positions[kContacts][2] = {};
    UInt64 failures = 0;
    bool attached = false, running = false, hidStarted = false;
    UInt32 read(Region region, UInt32 offset) const {
        UInt32 value = *reinterpret_cast<volatile UInt32 *>(registers[region] + offset);
        __asm__ volatile("dmb sy" ::: "memory");
        return value;
    }
    void write(Region region, UInt32 offset, UInt32 value) {
        *reinterpret_cast<volatile UInt32 *>(registers[region] + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void update(Region region, UInt32 offset, UInt32 mask, UInt32 value) {
        write(region, offset, (read(region, offset) & ~mask) | (value & mask));
    }
    UInt32 gpioOffset(UInt32 pin, UInt32 offset) const { return pin / 16 * 0x80 + offset; }
    UInt32 gpioBit(UInt32 pin) const { return 1U << (pin % 16); }
    bool mapResources(IOService *);
    bool initialize(IOService *);
    bool adiRead(UInt32, UInt16 &);
    bool adiWrite(UInt32, UInt16);
    bool powerOn(UInt32);
    bool transfer(bool, UInt8 *, UInt32, bool);
    bool readRegister(UInt16, UInt8 *, UInt32);
    bool acknowledge();
    void readFrame();
    void report(UInt32);
    void cleanup();
    static void interrupt(void *);
    static void action(OSObject *, IOInterruptEventSource *, int);
    static IOReturn stopAction(OSObject *, void *, void *, void *, void *);
public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override { return loop; }
protected:
    OSString *newTransportString() const override { return OSString::withCString("I2C"); }
    OSString *newProductString() const override { return OSString::withCString("CST9217 Touchscreen"); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **result) const override {
        *result = IOBufferMemoryDescriptor::withBytes(kDescriptor, sizeof(kDescriptor), kIODirectionNone);
        return *result ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    IOReturn getReport(IOMemoryDescriptor *buffer, UInt32 type, IOOptionBits options) override {
        if (!buffer || type != 2 || (options & 0xff) != 1) { return kIOReturnUnsupported; }
        const UInt8 feature[] = {1, kContacts};
        return buffer->writeBytes(0, feature, sizeof(feature)) == sizeof(feature)
            ? kIOReturnSuccess : kIOReturnNoSpace;
    }
    IOReturn getReport(IOMemoryDescriptor *buffer, UInt32 type, IOOptionBits options,
                       UInt32, IOHIDCompletion *completion) override {
        if (completion && !completion->action) { return kIOReturnBadArgument; }
        IOReturn result = getReport(buffer, type, options);
        if (result != kIOReturnSuccess || !completion) { return result; }
        completion->action(completion->target, completion->parameter, result,
                           static_cast<UInt32>(buffer->getLength() - 2));
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(DW99Touch, IOHIDDevice)

bool DW99Touch::mapResources(IOService *provider)
{
    auto *parent = provider->getParentEntry(gIODTPlane);
    auto *ranges = parent ? OSDynamicCast(OSData, parent->getProperty("ranges")) : nullptr;
    auto *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
    UInt64 bus[3], regions[RegionCount * 2];
    if (!ranges || ranges->getLength() != sizeof(bus) || !reg || reg->getLength() != sizeof(regions)) { return false; }
    memcpy(bus, ranges->getBytesNoCopy(), sizeof(bus));
    memcpy(regions, reg->getBytesNoCopy(), sizeof(regions));
    const UInt32 minimum[] = {0x30, 0x1000, 0x1000, 0x1004, 0x1004, 0x9000, 0x1000, 0x1000};
    for (unsigned index = 0; index < RegionCount; index++) {
        UInt64 offset = regions[index * 2], size = regions[index * 2 + 1];
        if (size < minimum[index] || offset < bus[0] || offset - bus[0] > bus[2] ||
            size > bus[2] - (offset - bus[0]) || bus[1] > UINT64_MAX - (offset - bus[0])) { return false; }
        auto *memory = IOMemoryDescriptor::withPhysicalAddress(bus[1] + offset - bus[0], size, kIODirectionInOut);
        if (!memory) { return false; }
        maps[index] = memory->map();
        memory->release();
        if (!maps[index]) { return false; }
        registers[index] = maps[index]->getVirtualAddress();
        if (index == Adi) { adiPhysical = bus[1] + offset - bus[0]; }
    }
    return true;
}

bool DW99Touch::adiRead(UInt32 offset, UInt16 &value)
{
    UInt32 physical = static_cast<UInt32>(adiPhysical + adiSlave + offset);
    write(Adi, kAdiCommand, physical);
    for (UInt32 elapsed = 0; elapsed < adiTimeoutUs; elapsed++) {
        UInt32 data = read(Adi, kAdiReadData);
        if (!(data & kAdiBusy)) {
            if ((data >> 16) != ((physical & 0xffff) >> 2)) { return false; }
            value = static_cast<UInt16>(data);
            return true;
        }
        IODelay(1);
    }
    return false;
}

bool DW99Touch::adiWrite(UInt32 offset, UInt16 value)
{
    for (UInt32 elapsed = 0; elapsed < adiTimeoutUs; elapsed++) {
        if (read(Adi, kAdiFifo) & kAdiEmpty) {
            write(Adi, adiSlave + offset, value);
            for (UInt32 wait = 0; wait < adiTimeoutUs; wait++) {
                if (read(Adi, kAdiFifo) & kAdiEmpty) { return true; }
                IODelay(1);
            }
            return false;
        }
        IODelay(1);
    }
    return false;
}

bool DW99Touch::powerOn(UInt32 voltage)
{
    if (read(HardwareLock, kLockVersion) < 0x100) { return false; }
    bool acquired = false;
    for (UInt32 elapsed = 0; elapsed < lockTimeoutUs; elapsed++) {
        if (!read(HardwareLock, kLockToken)) { acquired = true; break; }
        IODelay(1);
    }
    if (!acquired) { return false; }
    __asm__ volatile("dsb sy" ::: "memory");
    UInt16 protection = 0, value = 0;
    bool success = adiRead(kPowerProtection, protection);
    bool restoreProtection = success && !(protection & kPowerUnlocked);
    if (success && restoreProtection) { success = adiWrite(kPowerProtection, kPowerUnlock); }
    if (success) { success = adiRead(kPowerProtection, value) && (value & kPowerUnlocked); }
    if (success) {
        success = adiRead(kSdCoreVoltage, value) &&
            adiWrite(kSdCoreVoltage, static_cast<UInt16>((value & ~0xffU) | voltage));
    }
    if (success) {
        success = adiRead(kSdCorePowerDown, value) &&
            adiWrite(kSdCorePowerDown, static_cast<UInt16>(value & ~1U));
    }
    if (success) { success = adiRead(kSdCoreVoltage, value) && (value & 0xff) == voltage; }
    if (success) { success = adiRead(kSdCorePowerDown, value) && !(value & 1); }
    if (restoreProtection && !adiWrite(kPowerProtection, 0)) { success = false; }
    write(HardwareLock, kLockToken, kLockRelease);
    return success;
}

bool DW99Touch::initialize(IOService *provider)
{
    IORegistryEntry *panel = nullptr;
    OSIterator *children = provider->getChildIterator(gIODTPlane);
    if (!children) { return false; }
    while (OSObject *object = children->getNextObject()) {
        auto *entry = OSDynamicCast(IORegistryEntry, object);
        auto *compatible = entry ? OSDynamicCast(OSData, entry->getProperty("compatible")) : nullptr;
        const char expected[] = "hynitron,hyn_ts";
        if (compatible && compatible->getLength() == sizeof(expected) &&
            memcmp(compatible->getBytesNoCopy(), expected, sizeof(expected)) == 0) { panel = entry; break; }
    }
    if (panel) { panel->retain(); }
    children->release();
    if (!panel) { return false; }
    UInt32 reset[3], irq[3], coordinates[2], maximum;
    auto *resetData = OSDynamicCast(OSData, panel->getProperty("hynitron,reset-gpio"));
    auto *irqData = OSDynamicCast(OSData, panel->getProperty("hynitron,irq-gpio"));
    auto *coords = OSDynamicCast(OSData, panel->getProperty("hynitron,display-coords"));
    auto *supply = OSDynamicCast(OSData, panel->getProperty("vdd_name"));
    const char expectedSupply[] = "vddsdcore";
    bool valid = cell(panel, "reg", address) && cell(panel, "hynitron,max-touch-number", maximum) &&
        maximum == kContacts && resetData && resetData->getLength() == sizeof(reset) &&
        irqData && irqData->getLength() == sizeof(irq) && coords && coords->getLength() == sizeof(coordinates) &&
        supply && supply->getLength() == sizeof(expectedSupply) &&
        memcmp(supply->getBytesNoCopy(), expectedSupply, sizeof(expectedSupply)) == 0;
    if (valid) {
        memcpy(reset, resetData->getBytesNoCopy(), sizeof(reset));
        memcpy(irq, irqData->getBytesNoCopy(), sizeof(irq));
        memcpy(coordinates, coords->getBytesNoCopy(), sizeof(coordinates));
        valid = reset[0] == irq[0] && reset[2] == 0 && irq[2] == 0;
        resetGpio = reset[1]; irqGpio = irq[1]; width = coordinates[0]; height = coordinates[1];
    }
    panel->release();
    if (!valid) { return false; }
    UInt32 apbMask, aonMask, muxOffset, muxMask, muxValue, voltage;
    if (!cell(provider, "gpio-interrupt", interruptId) ||
        !cell(provider, "source-clock-hz", sourceClock) || !cell(provider, "bus-frequency", busFrequency) ||
        !cell(provider, "transaction-timeout-us", timeoutUs) || !cell(provider, "adi-slave-offset", adiSlave) ||
        !cell(provider, "adi-timeout-us", adiTimeoutUs) || !cell(provider, "hwlock-timeout-us", lockTimeoutUs) ||
        !cell(provider, "power-settle-ms", powerSettleMs) || !cell(provider, "reset-low-ms", resetLowMs) ||
        !cell(provider, "reset-high-ms", resetHighMs) || !cell(provider, "init-delay-ms", initDelayMs) ||
        !cell(provider, "apb-clock-mask", apbMask) || !cell(provider, "aon-clock-mask", aonMask) ||
        !cell(provider, "clock-mux-offset", muxOffset) || !cell(provider, "clock-mux-mask", muxMask) ||
        !cell(provider, "clock-mux-value", muxValue) || !cell(provider, "voltage-selector", voltage) ||
        address > 0x7f || irqGpio > 255 || resetGpio > 255 || irqGpio == resetGpio || width < 2 || height < 2 ||
        width > 4096 || height > 4096 || (busFrequency != 100000 && busFrequency != 400000) ||
        sourceClock < 4 * busFrequency || !timeoutUs || !adiTimeoutUs || !lockTimeoutUs || voltage > 255 ||
        muxOffset % 4 || muxOffset > maps[Clock]->getLength() - 4 ||
        adiSlave % 4 || adiSlave > maps[Adi]->getLength() - kPowerProtection - 4 ||
        adiPhysical + adiSlave + kPowerProtection > UINT32_MAX) { return false; }
    write(Apb, kGateSet, apbMask);
    write(Aon, kGateSet, aonMask);
    update(Clock, muxOffset, muxMask, muxValue);
    auto *pinConfig = OSDynamicCast(OSData, provider->getProperty("pin-config"));
    if (!pinConfig || pinConfig->getLength() % (3 * sizeof(UInt32))) { return false; }
    for (unsigned offset = 0; offset < pinConfig->getLength(); offset += 3 * sizeof(UInt32)) {
        UInt32 setting[3];
        memcpy(setting, static_cast<const UInt8 *>(pinConfig->getBytesNoCopy()) + offset, sizeof(setting));
        if (setting[0] % 4 || setting[0] > maps[Pins]->getLength() - 4) { return false; }
        update(Pins, setting[0], setting[1], setting[2]);
    }
    if (!powerOn(voltage)) { IOLog("DW99Touch: vddsdcore initialization failed\n"); return false; }
    IOSleep(powerSettleMs);
    UInt32 irqBit = gpioBit(irqGpio), resetBit = gpioBit(resetGpio);
    update(Gpio, gpioOffset(irqGpio, kGpioEnable), irqBit, 0);
    update(Gpio, gpioOffset(irqGpio, kGpioMask), irqBit, irqBit);
    update(Gpio, gpioOffset(irqGpio, kGpioDirection), irqBit, 0);
    update(Gpio, gpioOffset(irqGpio, kGpioInputEnable), irqBit, irqBit);
    update(Gpio, gpioOffset(irqGpio, kGpioSense), irqBit, 0);
    update(Gpio, gpioOffset(irqGpio, kGpioBothEdges), irqBit, 0);
    update(Gpio, gpioOffset(irqGpio, kGpioPolarity), irqBit, irqBit);
    update(Gpio, gpioOffset(resetGpio, kGpioMask), resetBit, resetBit);
    update(Gpio, gpioOffset(resetGpio, kGpioData), resetBit, 0);
    update(Gpio, gpioOffset(resetGpio, kGpioInputEnable), resetBit, 0);
    update(Gpio, gpioOffset(resetGpio, kGpioDirection), resetBit, resetBit);
    IOSleep(resetLowMs);
    update(Gpio, gpioOffset(resetGpio, kGpioData), resetBit, resetBit);
    IOSleep(resetHighMs);
    UInt32 divider = sourceClock / (4 * busFrequency) - 1;
    UInt32 high = divider * 4 / 5, low = divider * 6 / 5;
    write(I2c, kI2cControl, kI2cDividerOption | (15U << 16) | (4U << 12));
    write(I2c, kI2cDivider0, ((high & 0xffff) << 16) | (low & 0xffff));
    write(I2c, kI2cDivider1, (high & 0xffff0000) | (low >> 16));
    write(I2c, kI2cStartDivider, busFrequency == 100000 ? 4 * sourceClock / 1000000 : 6 * sourceClock / 10000000);
    write(I2c, kI2cReset, 1);
    write(I2c, kI2cStatus, read(I2c, kI2cStatus) & ~(kI2cInterrupt | kI2cNoAck));
    update(I2c, kI2cControl, kI2cEnable | kI2cInterruptEnable, kI2cEnable | kI2cInterruptEnable);
    UInt8 command[] = {static_cast<UInt8>(kTouchNormal >> 8), static_cast<UInt8>(kTouchNormal)};
    if (!transfer(false, command, sizeof(command), true)) { return false; }
    IOSleep(initDelayMs);
    return true;
}

bool DW99Touch::transfer(bool receive, UInt8 *data, UInt32 count, bool stop)
{
    write(I2c, kI2cReset, 1);
    write(I2c, kI2cStatus, read(I2c, kI2cStatus) & ~(kI2cInterrupt | kI2cNoAck));
    update(I2c, kI2cControl, kI2cStart | kI2cRead | kI2cSuppressStop,
           (receive ? kI2cRead : 0) | (stop ? 0 : kI2cSuppressStop));
    write(I2c, kI2cAddress, address << 1);
    write(I2c, kI2cCount, count);
    if (!receive) {
        for (unsigned index = 0; index < count; index++) { write(I2c, kI2cTransmit, data[index]); }
    }
    update(I2c, kI2cControl, kI2cStart, kI2cStart);
    UInt32 received = 0, status = 0;
    bool success = false;
    for (UInt32 elapsed = 0; elapsed < timeoutUs; elapsed++) {
        status = read(I2c, kI2cStatus);
        if (status & kI2cNoAck) { break; }
        if (receive) {
            while (received < count && !(read(I2c, kI2cStatus) & kI2cFifoEmpty)) {
                data[received++] = static_cast<UInt8>(read(I2c, kI2cReceive));
            }
        }
        if (status & kI2cInterrupt) { success = !receive || received == count; break; }
        IODelay(1);
    }
    update(I2c, kI2cControl, kI2cStart, 0);
    write(I2c, kI2cStatus, read(I2c, kI2cStatus) & ~(kI2cInterrupt | kI2cNoAck));
    if (!success) {
        if (((failures + 1) & failures) == 0) {
            IOLog("DW99Touch: I2C %s count=%u received=%u status=0x%x\n",
                  receive ? "read" : "write", count, received, status);
        }
        UInt32 control = read(I2c, kI2cControl) & ~kI2cSuppressStop;
        write(I2c, kI2cControl, control & ~kI2cEnable);
        write(I2c, kI2cReset, 1);
        write(I2c, kI2cControl, control);
    }
    return success;
}

bool DW99Touch::readRegister(UInt16 reg, UInt8 *data, UInt32 count)
{
    UInt8 command[] = {static_cast<UInt8>(reg >> 8), static_cast<UInt8>(reg)};
    return transfer(false, command, sizeof(command), false) && transfer(true, data, count, true);
}

bool DW99Touch::acknowledge()
{
    UInt8 command[] = {static_cast<UInt8>(kTouchData >> 8), static_cast<UInt8>(kTouchData), 0xab};
    return transfer(false, command, sizeof(command), true);
}

void DW99Touch::report(UInt32 nextActive)
{
    UInt8 data[1 + kContacts * 6 + 1] = {1};
    unsigned count = 0;
    for (unsigned id = 0; id < kContacts; id++) {
        if (!((active | nextActive) & (1U << id))) { continue; }
        UInt8 *contact = data + 1 + count++ * 6;
        contact[0] = (nextActive & (1U << id)) ? 3 : 2;
        contact[1] = static_cast<UInt8>(id);
        for (unsigned axis = 0; axis < 2; axis++) {
            UInt32 maximum = axis ? height : width;
            UInt32 coordinate = positions[id][axis] < maximum ? positions[id][axis] : maximum - 1;
            UInt16 normalized = static_cast<UInt16>(coordinate * 32767 / (maximum - 1));
            contact[2 + axis * 2] = static_cast<UInt8>(normalized);
            contact[3 + axis * 2] = static_cast<UInt8>(normalized >> 8);
        }
    }
    if (!count) { return; }
    data[sizeof(data) - 1] = static_cast<UInt8>(count);
    auto *buffer = IOBufferMemoryDescriptor::withBytes(data, sizeof(data), kIODirectionNone);
    IOReturn result = buffer ? handleReport(buffer, 0, 0) : kIOReturnNoMemory;
    if (buffer) { buffer->release(); }
    if (result != kIOReturnSuccess) { IOLog("DW99Touch: HID report failed: 0x%x\n", result); }
    if (result == kIOReturnSuccess) { active = nextActive; }
}

void DW99Touch::readFrame()
{
    UInt8 data[28] = {};
    bool frameRead = readRegister(kTouchData, data, 7);
    bool valid = frameRead && data[6] == 0xab && data[0] != 0xab && !(data[5] & 0x80);
    unsigned count = data[5] & 0x7f;
    valid = valid && count <= kContacts;
    if (valid && count > 1) {
        unsigned extra = (count - 1) * 5 + 1;
        valid = readRegister(kTouchData + 7, data + 7, extra) && data[7 + extra - 1] == 0xab;
    }
    UInt32 seen = 0, nextActive = 0;
    UInt16 nextPositions[kContacts][2];
    memcpy(nextPositions, positions, sizeof(positions));
    for (unsigned index = 0; valid && index < count; index++) {
        unsigned offset = index == 0 ? 0 : 7 + (index - 1) * 5;
        unsigned id = data[offset] >> 4, event = (data[offset] & 15) >> 1;
        UInt16 x = static_cast<UInt16>((data[offset + 1] << 4) | (data[offset + 3] >> 4));
        UInt16 y = static_cast<UInt16>((data[offset + 2] << 4) | (data[offset + 3] & 15));
        if (id >= kContacts || (seen & (1U << id)) || (event != 0 && event != 3) || x > width || y > height) {
            valid = false; break;
        }
        seen |= 1U << id;
        nextPositions[id][0] = x;
        nextPositions[id][1] = y;
        if (event == 3) { nextActive |= 1U << id; }
    }
    bool acknowledged = acknowledge();
    if (!acknowledged) { valid = false; }
    if (!valid) {
        failures++;
        if ((failures & (failures - 1)) == 0) {
            IOLog("DW99Touch: rejected frame count=%llu read=%u ack=%u data=%02x %02x %02x %02x %02x %02x %02x\n",
                  failures, frameRead, acknowledged, data[0], data[1], data[2], data[3], data[4], data[5], data[6]);
        }
        report(0);
        return;
    }
    memcpy(positions, nextPositions, sizeof(positions));
    report(nextActive);
}

void DW99Touch::interrupt(void *context)
{
    auto *device = static_cast<DW99Touch *>(context);
    UInt32 bit = device->gpioBit(device->irqGpio);
    if (!(device->read(Gpio, device->gpioOffset(device->irqGpio, kGpioPending)) & bit)) { return; }
    device->update(Gpio, device->gpioOffset(device->irqGpio, kGpioEnable), bit, 0);
    device->write(Gpio, device->gpioOffset(device->irqGpio, kGpioClear), bit);
    device->events->interruptOccurred(nullptr, nullptr, 0);
}

void DW99Touch::action(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *device = static_cast<DW99Touch *>(owner);
    if (!device->running) { return; }
    device->readFrame();
    UInt32 bit = device->gpioBit(device->irqGpio);
    device->update(Gpio, device->gpioOffset(device->irqGpio, kGpioEnable), bit, bit);
}

bool DW99Touch::start(IOService *provider)
{
    if (!mapResources(provider) || !initialize(provider)) { IOLog("DW99Touch: hardware initialization failed\n"); return false; }
    loop = IOWorkLoop::workLoop();
    if (!loop) { return false; }
    events = IOInterruptEventSource::interruptEventSource(this, action);
    if (!events || loop->addEventSource(events) != kIOReturnSuccess) { return false; }
    events->enable();
    setProperty("HIDDefaultBehavior", true);
    setProperty("Built-In", true);
    setProperty("DisplayIntegrated", true);
    if (!IOHIDDevice::start(provider)) { return false; }
    hidStarted = true;
    IOReturn result = armcpu_spi_attach(interruptId, false, interrupt, this, nullptr, nullptr);
    if (result != kIOReturnSuccess) { IOLog("DW99Touch: GPIO interrupt attach failed: 0x%x\n", result); cleanup(); return false; }
    attached = true;
    running = true;
    write(Gpio, gpioOffset(irqGpio, kGpioClear), gpioBit(irqGpio));
    update(Gpio, gpioOffset(irqGpio, kGpioEnable), gpioBit(irqGpio), gpioBit(irqGpio));
    registerService();
    IOLog("DW99Touch: CST9217 ready %ux%u address=0x%x\n", width, height, address);
    return true;
}

IOReturn DW99Touch::stopAction(OSObject *owner, void *, void *, void *, void *)
{
    auto *device = static_cast<DW99Touch *>(owner);
    device->running = false;
    if (device->attached) {
        device->update(Gpio, device->gpioOffset(device->irqGpio, kGpioEnable), device->gpioBit(device->irqGpio), 0);
        IOReturn result = armcpu_spi_detach(device->interruptId, interrupt, device);
        if (result != kIOReturnSuccess) { panic("DW99Touch: interrupt detach failed: 0x%x", result); }
        device->attached = false;
    }
    if (device->hidStarted) { device->report(0); }
    return kIOReturnSuccess;
}

void DW99Touch::cleanup()
{
    if (loop) { loop->runAction(stopAction, this); }
    if (events) {
        events->disable();
        if (events->getWorkLoop()) { loop->removeEventSource(events); }
        events->release();
        events = nullptr;
    }
    if (hidStarted) { IOHIDDevice::stop(getProvider()); hidStarted = false; }
}

void DW99Touch::stop(IOService *) { cleanup(); }

void DW99Touch::free()
{
    cleanup();
    if (loop) { loop->release(); }
    for (auto *map : maps) { if (map) { map->release(); } }
    IOHIDDevice::free();
}
