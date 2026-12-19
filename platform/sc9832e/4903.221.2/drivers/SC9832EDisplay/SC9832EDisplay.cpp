// SPDX-License-Identifier: GPL-2.0-only
#include "IOMobileFramebuffer.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <console/sprd_graphics_console.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <machine/machine_routines.h>

namespace {
constexpr UInt32 kDpuDone = 1U << 0;
constexpr UInt32 kDpuTe = 1U << 1;
constexpr UInt32 kDpuUnderflow = 1U << 2;
constexpr UInt32 kBgra8888 = 0x42475241;
constexpr UInt32 kLayerCount = 3;
constexpr UInt32 kLayerMask = 7;
constexpr UInt32 kBackgroundMask = 1U << 31;
constexpr size_t kPendingHead = 0xad8;
constexpr size_t kPreparedHead = 0xae8;
constexpr size_t kRequestNext = 0x10;
constexpr size_t kRequestSurfaces = 0x20;
constexpr size_t kRequestSourceRect = 0x38;
constexpr size_t kRequestEdgeBlendMode = 0x68;
constexpr size_t kRequestSoftEdgeCoverage = 0x74;
constexpr size_t kRequestDestinationRect = 0x80;
constexpr size_t kRequestTransform = 0xb0;
constexpr size_t kRequestUpdated = 0x168;
// Empty layers and completed IOSurface readiness callbacks set the corresponding bits.
constexpr size_t kRequestReadyLayers = 0x16c;
constexpr size_t kRequestBackground = 0x170;
constexpr size_t kRequestType = 0x17c;
constexpr size_t kCurrentSurfaces = 0x840;

template <typename T>
T field(const OSObject *object, size_t offset)
{
    T result;
    memcpy(&result, reinterpret_cast<const UInt8 *>(object) + offset, sizeof(result));
    return result;
}

template <typename T>
void setField(OSObject *object, size_t offset, T value)
{
    memcpy(reinterpret_cast<UInt8 *>(object) + offset, &value, sizeof(value));
}

struct Rectangle {
    SInt32 x;
    SInt32 y;
    SInt32 width;
    SInt32 height;
};

struct Surface {
    IOMemoryDescriptor *memory;
    UInt32 stride;
    UInt32 offset;
    UInt32 allocation;
};
}

class SC9832EDisplay : public IOMobileFramebuffer {
    OSDeclareDefaultStructors(SC9832EDisplay)

    IOInterruptEventSource *events = nullptr;
    IOTimerEventSource *timeout = nullptr;
    IOBufferMemoryDescriptor *compositeFrame = nullptr;
    OSObject *inFlight = nullptr;
    UInt32 width = 0;
    UInt32 height = 0;
    UInt32 rowbytes = 0;
    UInt32 frameTimeoutUs = 0;
    UInt32 pendingEvents = 0;
    UInt64 doneSequence = 0;
    UInt64 errorSequence = 0;
    UInt64 submittedSequence = 0;
    UInt64 teTimestamp = 0;
    UInt64 teCounter = 0;
    UInt64 previousTeTimestamp = 0;
    UInt64 previousTeCounter = 0;
    bool attached = false;
    bool operational = false;
    bool pumping = false;
    bool repump = false;
    bool frameError = false;
    bool waitingIdle = false;
    UInt32 background = 0xff000000U;

    bool pending(OSObject *request) const;
    bool surface(OSObject *image, Surface &result) const;
    IOReturn compose(OSObject *request);
    void pump();
    void completeFrame(bool success);
    void failQueuedFrames();
    void handleEvents();
    void removeEvents();
    void removeEventsGated();
    static void interrupt(void *, UInt32, UInt64, UInt64);
    static void eventAction(OSObject *, IOInterruptEventSource *, int);
    static void timeoutAction(OSObject *, IOTimerEventSource *);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

protected:
    bool initializeDisplay(IOService *provider) override;
    bool validateSwap(OSObject *request) override;
    void kickSwapQueue() override;
    IOReturn registerNotification(UInt32 type, void *request, const void *arguments) override;
    IOReturn configureNotificationMask(UInt32, void *, UInt32) override { return kIOReturnUnsupported; }
    IOReturn getCounterNames(UInt32, UInt32 *count, void *) override {
        if (count) { *count = 0; }
        return kIOReturnUnsupported;
    }
    IOReturn mapClientMemory(const void *, task_t) override { return kIOReturnUnsupported; }
    IOReturn checkHealth() override {
        UInt32 currentWidth, currentHeight, currentStride;
        return operational && sprd_graphics_mode(&currentWidth, &currentHeight, &currentStride)
            ? kIOReturnSuccess : kIOReturnNotReady;
    }
    void configureDebugNotification(void *, bool) override {
        panic("SC9832EDisplay: unregistered diagnostic notification");
    }
    void sendDebugNotification(void *, const void *) override {
        panic("SC9832EDisplay: unregistered diagnostic notification");
    }
    void recordSwap(UInt32) override {}
    void recordEvent(UInt32) override {}
};

OSDefineMetaClassAndStructors(SC9832EDisplay, IOMobileFramebuffer)

class SC9832EDisplayPlatform : public IOService {
    OSDeclareDefaultStructors(SC9832EDisplayPlatform)
    IOService *displayDevice = nullptr;
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(SC9832EDisplayPlatform, IOService)

bool SC9832EDisplayPlatform::start(IOService *provider)
{
    if (!IOService::start(provider)) { return false; }
    OSObject *object = OSMetaClass::allocClassWithName("AppleARMIODevice");
    IOService *device = OSDynamicCast(IOService, object);
    if (!device) {
        if (object) { object->release(); }
        return false;
    }
    OSDictionary *properties = provider->dictionaryWithProperties();
    bool initialized = properties && device->init(properties);
    if (properties) { properties->release(); }
    if (!initialized) { device->release(); return false; }
    device->setName(provider->getName());
    if (!device->setProperty("SC9832EDisplayProvider", true) || !device->attach(this)) {
        device->release();
        return false;
    }
    displayDevice = device;
    device->registerService();
    return true;
}

void SC9832EDisplayPlatform::stop(IOService *provider)
{
    if (displayDevice) {
        if (!displayDevice->terminate(kIOServiceRequired | kIOServiceSynchronous)) {
            panic("SC9832EDisplay: provider termination failed");
        }
        displayDevice->release();
        displayDevice = nullptr;
    }
    IOService::stop(provider);
}

bool SC9832EDisplay::start(IOService *provider)
{
    if (!IOMobileFramebuffer::start(provider)) {
        removeEvents();
        if (getWorkLoop()) { IOMobileFramebuffer::stop(provider); }
        else {
            for (size_t offset = 0xb70; offset <= 0xb78; offset += sizeof(void *)) {
                if (OSObject *object = field<OSObject *>(this, offset)) {
                    setField<OSObject *>(this, offset, nullptr);
                    object->release();
                }
            }
        }
        return false;
    }
    operational = true;
    return true;
}

bool SC9832EDisplay::initializeDisplay(IOService *provider)
{
    OSData *property = OSDynamicCast(OSData, provider->getProperty("frame-timeout-us"));
    if (!property || property->getLength() != sizeof(frameTimeoutUs) ||
        !sprd_graphics_mode(&width, &height, &rowbytes)) { return false; }
    memcpy(&frameTimeoutUs, property->getBytesNoCopy(), sizeof(frameTimeoutUs));
    if (!frameTimeoutUs) { return false; }

    IOWorkLoop *loop = getWorkLoop();
    if (!loop) { return false; }
    events = IOInterruptEventSource::interruptEventSource(this, eventAction);
    timeout = IOTimerEventSource::timerEventSource(this, timeoutAction);
    if (!events || !timeout || loop->addEventSource(events) != kIOReturnSuccess ||
        loop->addEventSource(timeout) != kIOReturnSuccess) { return false; }
    events->enable();
    compositeFrame = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionOut,
                                                            static_cast<UInt64>(rowbytes) * height);
    if (!compositeFrame) { return false; }
    attached = sprd_graphics_attach(this, interrupt);
    if (!attached) { return false; }

    setField<UInt32>(this, 0xbe8, width);
    setField<UInt32>(this, 0xbec, height);
    for (size_t offset = 0xc04; offset <= 0xc10; offset += sizeof(UInt32)) {
        setField<UInt32>(this, offset, 1);
    }
    setField<UInt32>(this, 0xc30, kBgra8888);
    setField<UInt32>(this, 0xc5c, kBgra8888);
    setField<UInt8>(this, 0xc6c, 0);
    setField<UInt8>(this, 0xc6e, 1);
    setField<UInt8>(this, 0xc6f, 1);
    return true;
}

IOReturn SC9832EDisplay::registerNotification(UInt32 type, void *request, const void *arguments)
{
    if (type == 3) { return kIOReturnUnsupported; }
    return IOMobileFramebuffer::registerNotification(type, request, arguments);
}

bool SC9832EDisplay::surface(OSObject *image, Surface &result) const
{
    if (!image || !image->metaCast("IOSurface")) { return false; }
    UInt32 imageWidth = field<UInt32>(image, 0x90);
    UInt32 imageHeight = field<UInt32>(image, 0x94);
    UInt32 format = field<UInt32>(image, 0xa4);
    UInt32 planes = field<UInt32>(image, 0xb0);
    result.stride = field<UInt32>(image, 0x98);
    result.offset = field<UInt32>(image, 0xa0);
    result.allocation = field<UInt32>(image, 0xac);
    result.memory = SC9832EDisplaySurfaceDescriptor(image, nullptr);
    UInt64 required = static_cast<UInt64>(result.offset) + static_cast<UInt64>(result.stride) * height;
    return imageWidth >= width && imageHeight >= height && format == kBgra8888 && !planes &&
           result.stride >= static_cast<UInt64>(width) * sizeof(UInt32) &&
           !(result.stride % sizeof(UInt32)) && !(result.offset % sizeof(UInt32)) &&
           result.memory && required <= result.allocation && result.allocation <= result.memory->getLength();
}

bool SC9832EDisplay::validateSwap(OSObject *request)
{
    bool swapRequest = request && request->metaCast("IOMFBSwapIORequest");
    UInt32 requestType = swapRequest ? field<UInt32>(request, kRequestType) : 0;
    if (!attached || !swapRequest || requestType) {
        return false;
    }
    UInt32 updated = field<UInt32>(request, kRequestUpdated);
    UInt32 ready = field<UInt32>(request, kRequestReadyLayers);
    if (((updated | ready) & ~(kLayerMask | kBackgroundMask)) || (ready & ~updated)) {
        return false;
    }
    for (UInt32 index = 0; index < kLayerCount; index++) {
        UInt32 mask = 1U << index;
        if (!(updated & mask)) { continue; }
        OSObject *image = field<OSObject *>(request, kRequestSurfaces + index * sizeof(void *));
        if (!image) { continue; }
        if (field<UInt32>(request, kRequestTransform + index * sizeof(UInt32)) ||
            field<UInt32>(request, kRequestEdgeBlendMode + index * sizeof(UInt32)) != 1 ||
            field<UInt32>(request, kRequestSoftEdgeCoverage + index * sizeof(UInt32))) {
            return false;
        }
        Rectangle source = field<Rectangle>(request, kRequestSourceRect + index * sizeof(Rectangle));
        Rectangle destination = field<Rectangle>(request, kRequestDestinationRect + index * sizeof(Rectangle));
        if (source.x || source.y || source.width != static_cast<SInt32>(width) ||
            source.height != static_cast<SInt32>(height) || destination.x || destination.y ||
            destination.width != static_cast<SInt32>(width) || destination.height != static_cast<SInt32>(height)) {
            return false;
        }
        Surface imageInfo;
        if (!surface(image, imageInfo)) {
            return false;
        }
    }
    return true;
}

IOReturn SC9832EDisplay::compose(OSObject *request)
{
    UInt32 updated = field<UInt32>(request, kRequestUpdated);
    UInt32 color = updated & kBackgroundMask
        ? field<UInt32>(request, kRequestBackground) | 0xff000000U : background;
    auto *output = static_cast<UInt32 *>(compositeFrame->getBytesNoCopy());
    for (UInt64 index = 0; index < compositeFrame->getLength() / sizeof(UInt32); index++) {
        output[index] = color;
    }
    for (UInt32 index = 0; index < kLayerCount; index++) {
        OSObject *image = updated & (1U << index)
            ? field<OSObject *>(request, kRequestSurfaces + index * sizeof(void *))
            : field<OSObject *>(this, kCurrentSurfaces + index * sizeof(void *));
        if (!image) { continue; }
        Surface info;
        if (!surface(image, info)) { return kIOReturnBadArgument; }
        IOReturn status = info.memory->prepare(kIODirectionOut);
        if (status != kIOReturnSuccess) { return status; }
        IOMemoryMap *mapping = info.memory->map(kIOMapAnywhere | kIOMapReadOnly);
        if (!mapping || !mapping->getVirtualAddress() || mapping->getLength() < info.allocation) {
            OSSafeReleaseNULL(mapping);
            info.memory->complete(kIODirectionOut);
            return kIOReturnVMError;
        }
        auto *pixels = reinterpret_cast<const UInt8 *>(mapping->getVirtualAddress()) + info.offset;
        for (UInt32 row = 0; row < height; row++) {
            auto *source = reinterpret_cast<const UInt32 *>(pixels + static_cast<UInt64>(row) * info.stride);
            auto *destination = output + static_cast<UInt64>(row) * rowbytes / sizeof(UInt32);
            for (UInt32 column = 0; column < width; column++) {
                UInt32 pixel = source[column];
                UInt32 alpha = pixel >> 24;
                if (alpha == 255) { destination[column] = pixel; continue; }
                if (!alpha) { continue; }
                UInt32 blended = 0xff000000U;
                // IOSurface BGRA channels are premultiplied; the composed destination is opaque.
                for (UInt32 shift = 0; shift < 24; shift += 8) {
                    UInt32 value = ((pixel >> shift) & 255) +
                        ((((destination[column] >> shift) & 255) * (255 - alpha) + 127) / 255);
                    blended |= min(value, 255U) << shift;
                }
                destination[column] = blended;
            }
        }
        mapping->release();
        info.memory->complete(kIODirectionOut);
    }
    return kIOReturnSuccess;
}

bool SC9832EDisplay::pending(OSObject *request) const
{
    OSObject *entry = field<OSObject *>(this, kPendingHead);
    while (entry) {
        if (entry == request) { return true; }
        entry = field<OSObject *>(entry, kRequestNext);
    }
    return false;
}

void SC9832EDisplay::kickSwapQueue()
{
    if (pumping) { repump = true; return; }
    pumping = true;
    do {
        repump = false;
        if (operational && !inFlight) { pump(); }
    } while (repump && operational && !inFlight);
    pumping = false;
}

void SC9832EDisplay::pump()
{
    OSObject *request = field<OSObject *>(this, kPendingHead);
    if (!request) {
        timeout->cancelTimeout();
        waitingIdle = false;
        return;
    }
    if (!validateSwap(request)) {
        IOLog("SC9832EDisplay: invalid queued frame\n");
        SC9832EDisplayCompleteQueuedSwap(this, request, false);
        repump = true;
        return;
    }
    if (field<UInt32>(request, kRequestReadyLayers) != field<UInt32>(request, kRequestUpdated)) {
        timeout->cancelTimeout();
        waitingIdle = false;
        return;
    }
    IOReturn status = compose(request);
    if (status != kIOReturnSuccess) {
        IOLog("SC9832EDisplay: frame composition failed: 0x%x\n", status);
        SC9832EDisplayCompleteQueuedSwap(this, request, false);
        repump = true;
        return;
    }
    kern_return_t result = sprd_graphics_submit(this, compositeFrame->getBytesNoCopy(),
        compositeFrame->getLength(), rowbytes, &submittedSequence);
    if (result == KERN_RESOURCE_SHORTAGE) {
        if (!waitingIdle) {
            waitingIdle = true;
            timeout->setTimeoutUS(frameTimeoutUs);
        }
        return;
    }
    if (result != KERN_SUCCESS) {
        IOLog("SC9832EDisplay: DPU submit failed: %d\n", result);
        SC9832EDisplayCompleteQueuedSwap(this, request, false);
        repump = true;
        return;
    }
    request->retain();
    inFlight = request;
    waitingIdle = false;
    frameError = false;
    timeout->setTimeoutUS(frameTimeoutUs);
}

void SC9832EDisplay::interrupt(void *context, UInt32 status, UInt64 timestamp, UInt64 sequence)
{
    SC9832EDisplay *display = static_cast<SC9832EDisplay *>(context);
    if (status & kDpuDone) { display->doneSequence = sequence; }
    if (status & kDpuUnderflow) { display->errorSequence = sequence; }
    if (status & kDpuTe) {
        display->teTimestamp = timestamp;
        display->teCounter++;
    }
    OSBitOrAtomic(status, &display->pendingEvents);
    display->events->interruptOccurred(nullptr, nullptr, 0);
}

void SC9832EDisplay::eventAction(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<SC9832EDisplay *>(owner)->handleEvents();
}

void SC9832EDisplay::handleEvents()
{
    boolean_t enabled = ml_set_interrupts_enabled(false);
    UInt32 status = pendingEvents;
    pendingEvents = 0;
    UInt64 sequence = doneSequence;
    UInt64 failedSequence = errorSequence;
    UInt64 timestamp = teTimestamp;
    UInt64 counter = teCounter;
    ml_set_interrupts_enabled(enabled);
    if (!operational) { return; }
    if (status & kDpuUnderflow) {
        if (inFlight && failedSequence == submittedSequence) { frameError = true; }
        IOLog("SC9832EDisplay: DPU underflow\n");
    }
    if ((status & kDpuDone) && inFlight && sequence == submittedSequence) { completeFrame(!frameError); }
    if (status & kDpuTe) {
        if (previousTeTimestamp && counter > previousTeCounter) {
            UInt64 interval = (timestamp - previousTeTimestamp) / (counter - previousTeCounter);
            UInt64 nanoseconds;
            absolutetime_to_nanoseconds(interval, &nanoseconds);
            if (nanoseconds && nanoseconds <= UINT32_MAX) {
                SC9832EDisplayUpdateVsync(this, static_cast<UInt32>(nanoseconds));
            }
            SC9832EDisplayNotifyVsync(this, counter, timestamp, interval);
        }
        previousTeTimestamp = timestamp;
        previousTeCounter = counter;
    }
    kickSwapQueue();
}

void SC9832EDisplay::completeFrame(bool success)
{
    timeout->cancelTimeout();
    OSObject *request = inFlight;
    inFlight = nullptr;
    // can cancel a pending swap while its copied scanout is still in flight.
    if (pending(request)) {
        if (success && (field<UInt32>(request, kRequestUpdated) & kBackgroundMask)) {
            background = field<UInt32>(request, kRequestBackground) | 0xff000000U;
        }
        SC9832EDisplayCompleteQueuedSwap(this, request, success);
    }
    request->release();
}

void SC9832EDisplay::timeoutAction(OSObject *owner, IOTimerEventSource *)
{
    SC9832EDisplay *display = static_cast<SC9832EDisplay *>(owner);
    display->operational = false;
    if (!sprd_graphics_detach(display)) { panic("SC9832EDisplay: DPU failed to stop after timeout"); }
    display->attached = false;
    IOLog("SC9832EDisplay: frame timed out sequence=%llu\n", display->submittedSequence);
    if (display->inFlight) { display->completeFrame(false); }
    display->failQueuedFrames();
}

void SC9832EDisplay::failQueuedFrames()
{
    while (OSObject *request = field<OSObject *>(this, kPendingHead)) {
        SC9832EDisplayCompleteQueuedSwap(this, request, false);
    }
    auto head = reinterpret_cast<OSObject **>(reinterpret_cast<uintptr_t>(this) + kPreparedHead);
    while (OSObject *request = *head) {
        SC9832EDisplayAbortPreparedSwap(this, request, head, 3);
        request->release();
    }
}

void SC9832EDisplay::removeEvents()
{
    IOWorkLoop *loop = getWorkLoop();
    if (loop) {
        loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<SC9832EDisplay *>(owner)->removeEventsGated();
            return kIOReturnSuccess;
        }, this);
    } else { removeEventsGated(); }
}

void SC9832EDisplay::removeEventsGated()
{
    operational = false;
    if (attached) {
        if (!sprd_graphics_detach(this)) { panic("SC9832EDisplay: DPU failed to stop"); }
        attached = false;
    }
    if (timeout) { timeout->cancelTimeout(); }
    if (inFlight) { completeFrame(false); }
    failQueuedFrames();
    auto layers = reinterpret_cast<OSObject **>(reinterpret_cast<uintptr_t>(this) + kCurrentSurfaces);
    for (UInt32 index = 0; index < kLayerCount; index++) {
        SC9832EDisplayReleaseLayer(this, layers, index);
    }
    if (IOWorkLoop *loop = getWorkLoop()) {
        if (events && events->getWorkLoop()) { loop->removeEventSource(events); }
        if (timeout && timeout->getWorkLoop()) { loop->removeEventSource(timeout); }
    }
    OSSafeReleaseNULL(events);
    OSSafeReleaseNULL(timeout);
    OSSafeReleaseNULL(compositeFrame);
}

void SC9832EDisplay::stop(IOService *provider)
{
    removeEvents();
    IOMobileFramebuffer::stop(provider);
}

void SC9832EDisplay::free()
{
    removeEvents();
    IOMobileFramebuffer::free();
}
