// SPDX-License-Identifier: GPL-2.0-only
#include "../Include/IOHIDEventDriver.h"
#include <libkern/c++/OSSymbol.h>

extern "C" IOHIDEvent *SC9832ETemperatureEvent(uint64_t timestamp, int32_t temperature, IOOptionBits options);

class SC9832ETemperatureEvents : public IOHIDEventDriver {
    OSDeclareDefaultStructors(SC9832ETemperatureEvents)
public:
    IOHIDEvent *copyEvent(uint32_t type, IOHIDEvent *matching, IOOptionBits options) override;
};
OSDefineMetaClassAndStructors(SC9832ETemperatureEvents, IOHIDEventDriver)

IOHIDEvent *SC9832ETemperatureEvents::copyEvent(uint32_t type, IOHIDEvent *matching, IOOptionBits options)
{
    if (type != 15) { return IOHIDEventDriver::copyEvent(type, matching, options); }
    auto *interface = getProvider();
    auto *device = interface ? interface->getProvider() : nullptr;
    if (!device) { return nullptr; }
    auto *function = OSSymbol::withCString("SC9832ETemperatureRead");
    if (!function) { return nullptr; }
    int32_t temperature = 0;
    uint64_t timestamp = 0;
    IOReturn result = device->callPlatformFunction(function, false, &temperature, &timestamp, nullptr, nullptr);
    function->release();
    bool valid = result == kIOReturnSuccess && timestamp && temperature >= -40000 && temperature <= 150000;
    if (!valid) { return nullptr; }
    return SC9832ETemperatureEvent(timestamp, static_cast<int32_t>(static_cast<int64_t>(temperature) * 65536 / 1000), options);
}
