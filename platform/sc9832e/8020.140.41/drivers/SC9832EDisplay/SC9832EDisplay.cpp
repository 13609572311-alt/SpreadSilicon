// SPDX-License-Identifier: GPL-2.0-only
#include "IOMobileFramebuffer.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOTimerEventSource.h>
#include <console/sprd_graphics_console.h>
extern "C" {
#include <arm/caches_internal.h>
}
#include <kern/clock.h>
#include <libkern/c++/OSData.h>

namespace {
constexpr UInt32 kDpuDone = 1U << 0;
constexpr UInt32 kDpuTe = 1U << 1;
constexpr UInt32 kDpuFrameErrors = (1U << 2) | SPRD_GRAPHICS_MMU_FAULTS;
constexpr UInt32 kBgra8888 = 0x42475241;
constexpr UInt32 kRgba8888 = 0x52474241;
constexpr UInt32 kRgbx8888 = 0x52474258;
constexpr UInt32 kRgb565 = 0x4c353635;
constexpr UInt32 kLayerEnable = 1U << 0;
constexpr UInt32 kLayerOpaque = 1U << 2;
constexpr UInt32 kLayerArgb8888 = 2U << 4;
constexpr UInt32 kLayerRgb565 = 3U << 4;
constexpr UInt32 kLayerSwapRb = 1U << 15;
constexpr UInt32 kLayerPremultiplied = 1U << 16;
constexpr UInt32 kLayerCount = SPRD_GRAPHICS_LAYER_COUNT;
constexpr UInt32 kLayerMask = (1U << kLayerCount) - 1;
constexpr UInt32 kPageSize = 1U << SPRD_GRAPHICS_PAGE_SHIFT;
constexpr UInt32 kPageCount = SPRD_GRAPHICS_IOVA_SIZE / kPageSize;
constexpr UInt32 kPageTableBytes = kPageCount * sizeof(UInt32);
constexpr UInt32 kBackgroundMask = 1U << 31;
constexpr size_t kActiveRequest = 0xdb0;
constexpr size_t kPendingHead = 0xdb4;
constexpr size_t kPendingTail = 0xdb8;
constexpr size_t kPreparedHead = 0xdbc;
constexpr size_t kRequestNext = 0x6b4;
constexpr size_t kRequestPrevious = 0x6b8;
constexpr size_t kRequestSurfaces = 0x658;
constexpr size_t kRequestSourceRect = 0x9;
constexpr size_t kRequestEdgeBlendMode = 0x20c;
constexpr size_t kRequestSoftEdgeCoverage = 0x228;
constexpr size_t kRequestTransform = 0x238;
constexpr size_t kRequestUpdated = 0x2b8;
// Empty layers and completed IOSurface readiness callbacks set the corresponding bits.
constexpr size_t kRequestReadyLayers = 0x2bc;
constexpr size_t kRequestBackground = 0x2c0;
constexpr size_t kRequestType = 0x2cc;
constexpr size_t kCurrentSurfaces = 0xcf0;
constexpr size_t kCurrentSourceRect = 0xa41;
constexpr size_t kCurrentBackground = 0xe84;
constexpr size_t kAllocateDefaultFramebuffer = 0xf38;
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

struct Geometry {
    Rectangle source;
    Rectangle destination;
};

struct PixelFormat {
    UInt32 bytes;
    UInt32 control;
};

PixelFormat pixelFormat(UInt32 format)
{
    switch (format) {
    case kBgra8888: return {4, kLayerEnable | kLayerArgb8888 | kLayerPremultiplied};
    case kRgba8888: return {4, kLayerEnable | kLayerArgb8888 | kLayerPremultiplied | kLayerSwapRb};
    case kRgbx8888: return {4, kLayerEnable | kLayerArgb8888 | kLayerOpaque | kLayerSwapRb};
    case kRgb565: return {2, kLayerEnable | kLayerRgb565 | kLayerOpaque};
    default: return {};
    }
}

bool fits(const Rectangle &rect, UInt32 width, UInt32 height)
{
    return rect.x >= 0 && rect.y >= 0 && rect.width > 0 && rect.height > 0 &&
           static_cast<UInt64>(rect.x) + rect.width <= width &&
           static_cast<UInt64>(rect.y) + rect.height <= height;
}

UInt32 dpuPair(UInt32 x, UInt32 y)
{
    return x | (y << 16);
}

struct Surface {
    IOMemoryDescriptor *memory;
    PixelFormat format;
    UInt32 width;
    UInt32 height;
    UInt32 stride;
    UInt32 offset;
    UInt32 allocation;
    UInt32 planes;

    UInt64 end(const Rectangle &rect) const
    {
        return offset + (static_cast<UInt64>(rect.y) + rect.height - 1) * stride +
               (static_cast<UInt64>(rect.x) + rect.width) * format.bytes;
    }
};

Surface describeSurface(OSObject *image)
{
    return {SC9832EDisplaySurfaceDescriptor(image), pixelFormat(field<UInt32>(image, 0x78)),
        field<UInt32>(image, 0x64), field<UInt32>(image, 0x68), field<UInt32>(image, 0x6c),
        field<UInt32>(image, 0x74), field<UInt32>(image, 0x80), field<UInt32>(image, 0x84)};
}

Geometry layerGeometry(const OSObject *owner, size_t source, UInt32 index)
{
    // The family stores two consecutive packed arrays of four rectangles.
    size_t offset = source + index * sizeof(Rectangle);
    return {field<Rectangle>(owner, offset), field<Rectangle>(owner, offset + kLayerCount * sizeof(Rectangle))};
}

void releaseFrame(IOMemoryDescriptor *(&surfaces)[kLayerCount])
{
    for (auto *&memory : surfaces) {
        if (memory) {
            memory->complete(kIODirectionOut);
            OSSafeReleaseNULL(memory);
        }
    }
}
}

class AppleCLCD : public IOMobileFramebufferLegacy {
    OSDeclareAbstractStructors(AppleCLCD)
};

OSDefineMetaClassAndAbstractStructors(AppleCLCD, IOMobileFramebufferLegacy)

static_assert(sizeof(AppleCLCD) == sizeof(IOMobileFramebufferLegacy), "Framebuffer compatibility class ABI");

class SC9832EDisplay : public AppleCLCD {
    OSDeclareDefaultStructors(SC9832EDisplay)

    IOInterruptEventSource *events = nullptr;
    IOSimpleLock *eventLock = nullptr;
    IOTimerEventSource *timeout = nullptr;
    IOBufferMemoryDescriptor *pageTableMemory = nullptr;
    UInt32 *pageTable = nullptr;
    UInt64 pageTablePhysical = 0;
    UInt64 dramBase = 0;
    UInt32 tableDirtyPages = 0;
    IOMemoryDescriptor *displayedSurfaces[kLayerCount] = {};
    IOMemoryDescriptor *submittedSurfaces[kLayerCount] = {};
    OSObject *inFlight = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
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

    bool pending(OSObject *request) const;
    IOReturn prepareFrame(OSObject *request, sprd_graphics_layer (&layers)[kLayerCount]);
    void pump();
    void completeQueuedSwap(OSObject *request, bool success);
    void completeFrame(bool success);
    void failQueuedFrames();
    void handleEvents();
    void removeEvents();
    void removeEventsGated();
    static void interrupt(void *, uint32_t, UInt64, UInt64);
    static void eventAction(OSObject *, IOInterruptEventSource *, int);
    static void timeoutAction(OSObject *, IOTimerEventSource *);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

protected:
    bool initializeDisplay() override;
    UInt64 currentTime() override { return mach_continuous_time(); }
    void absoluteToNanoseconds(UInt32, UInt64 value, UInt64 *result) override { absolutetime_to_nanoseconds(value, result); }
    void nanosecondsToAbsolute(UInt32, UInt64 value, UInt64 *result) override { nanoseconds_to_absolutetime(value, result); }
    bool usesIdleSurface() override { return false; }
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
        return operational ? kIOReturnSuccess : kIOReturnNotReady;
    }
    void configureDebugNotification(void *, bool) override {
        panic("SC9832EDisplay: unregistered diagnostic notification");
    }
    IOReturn sendDebugNotification(void *, const void *) override {
        panic("SC9832EDisplay: unregistered diagnostic notification");
    }
    void recordSwap(UInt32) override {}
    void recordEvent(UInt32) override {}
};

OSDefineMetaClassAndStructors(SC9832EDisplay, AppleCLCD)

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
    if (!IOMobileFramebufferLegacy::start(provider)) {
        IOLog("SC9832EDisplay: framebuffer initialization failed\n");
        removeEvents();
        IOMobileFramebufferLegacy::stop(provider);
        return false;
    }
    operational = true;
    return true;
}

bool SC9832EDisplay::initializeDisplay()
{
    IOService *provider = getProvider();
    OSData *property = OSDynamicCast(OSData, provider->getProperty("frame-timeout-us"));
    if (!property || property->getLength() != sizeof(frameTimeoutUs) ||
        !sprd_graphics_mode(&width, &height, &dramBase)) { return false; }
    memcpy(&frameTimeoutUs, property->getBytesNoCopy(), sizeof(frameTimeoutUs));
    if (!frameTimeoutUs) { return false; }

    IOWorkLoop *loop = getWorkLoop();
    if (!loop) { return false; }
    eventLock = IOSimpleLockAlloc();
    events = IOInterruptEventSource::interruptEventSource(this, eventAction);
    timeout = IOTimerEventSource::timerEventSource(kIOTimerEventSourceOptionsPriorityWorkLoop, this, timeoutAction);
    if (!eventLock || !events || !timeout || loop->addEventSource(events) != kIOReturnSuccess ||
        loop->addEventSource(timeout) != kIOReturnSuccess) { return false; }
    events->enable();
    pageTableMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        kIODirectionOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
        kPageTableBytes + kPageSize, kPageSize);
    if (!pageTableMemory || pageTableMemory->prepare(kIODirectionOut) != kIOReturnSuccess) { return false; }
    pageTable = static_cast<UInt32 *>(pageTableMemory->getBytesNoCopy());
    pageTablePhysical = pageTableMemory->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    memset(pageTable, 0xff, kPageTableBytes);
    memset(pageTable + kPageCount, 0, kPageSize);
    CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(pageTable), kPageTableBytes + kPageSize);

    attached = sprd_graphics_attach(this, interrupt);
    if (!attached) { return false; }

    setField<UInt32>(this, 0xe70, width);
    setField<UInt32>(this, 0xe74, height);
    for (size_t offset = 0xe8c; offset <= 0xe98; offset += sizeof(UInt32)) {
        setField<UInt32>(this, offset, 1);
    }
    setField<UInt32>(this, 0xeb8, kBgra8888);
    setField<UInt32>(this, 0xebc, 1);
    setField<UInt32>(this, 0xec0, sizeof(UInt32));
    // IOMobileFramebufferLegacy owns allocation and exports the layer 0 surface.
    setField<UInt8>(this, kAllocateDefaultFramebuffer, 1);
    setField<UInt8>(this, 0xf3a, 1);
    return true;
}

IOReturn SC9832EDisplay::registerNotification(UInt32 type, void *request, const void *arguments)
{
    return type == 3 || type == 4 ? kIOReturnUnsupported
        : IOMobileFramebufferLegacy::registerNotification(type, request, arguments);
}

bool SC9832EDisplay::validateSwap(OSObject *request)
{
    if (!attached || !request || !request->metaCast("IOMFBSwapIORequest") ||
        field<UInt32>(request, kRequestType)) { return false; }
    UInt32 updated = field<UInt32>(request, kRequestUpdated);
    UInt32 ready = field<UInt32>(request, kRequestReadyLayers);
    if (((updated | ready) & ~(kLayerMask | kBackgroundMask)) || (ready & ~updated)) { return false; }
    for (UInt32 index = 0; index < kLayerCount; index++) {
        if (!(updated & (1U << index))) { continue; }
        OSObject *image = field<OSObject *>(request, kRequestSurfaces + index * sizeof(void *));
        if (!image) { continue; }
        if (!image->metaCast("IOSurface") ||
            field<UInt32>(request, kRequestTransform + index * sizeof(UInt32)) ||
            field<UInt32>(request, kRequestEdgeBlendMode + index * sizeof(UInt32)) != 1 ||
            field<UInt32>(request, kRequestSoftEdgeCoverage + index * sizeof(UInt32))) {
            return false;
        }

        Surface info = describeSurface(image);
        Geometry geometry = layerGeometry(request, kRequestSourceRect, index);
        const auto &source = geometry.source;
        const auto &destination = geometry.destination;
        UInt32 bytes = info.format.bytes;
        if (!bytes || info.planes || !info.memory || !fits(source, info.width, info.height) ||
            !fits(destination, width, height) || source.x > UINT16_MAX || source.y > UINT16_MAX ||
            source.width != destination.width ||
            source.height != destination.height || info.stride / bytes < info.width ||
            info.stride % bytes || info.offset % bytes || info.end(source) > info.allocation ||
            info.allocation > info.memory->getLength()) {
            return false;
        }
    }
    return true;
}

IOReturn SC9832EDisplay::prepareFrame(OSObject *request, sprd_graphics_layer (&layers)[kLayerCount])
{
    UInt32 updated = field<UInt32>(request, kRequestUpdated);
    UInt32 pages = 0;
    for (UInt32 index = 0; index < kLayerCount; index++) {
        bool changed = updated & (1U << index);
        OSObject *image = changed
            ? field<OSObject *>(request, kRequestSurfaces + index * sizeof(void *))
            : field<OSObject *>(this, kCurrentSurfaces + index * sizeof(void *));
        if (!image) { continue; }
        const auto geometry = changed
            ? layerGeometry(request, kRequestSourceRect, index)
            : layerGeometry(this, kCurrentSourceRect, index);
        const auto &source = geometry.source;
        const auto &destination = geometry.destination;
        Surface info = describeSurface(image);
        IOReturn status = info.memory->prepare(kIODirectionOut);
        if (status != kIOReturnSuccess) { return status; }
        info.memory->retain();
        submittedSurfaces[index] = info.memory;
        auto &layer = layers[index];
        layer.control = info.format.control;
        layer.pitch = info.stride / info.format.bytes;
        layer.size = dpuPair(destination.width, destination.height);
        layer.position = dpuPair(destination.x, destination.y);
        layer.crop_start = dpuPair(source.x, source.y);

        IOByteCount end = static_cast<IOByteCount>(info.end(source));
        IOMemoryMap *mapping = info.memory->map(kIOMapAnywhere | kIOMapReadOnly);
        if (!mapping) { return kIOReturnVMError; }
        // The DPU reads memory outside the CPU coherency domain.
        CleanPoC_DcacheRegion_Force(mapping->getVirtualAddress() + info.offset, end - info.offset);
        mapping->release();
        for (IOByteCount offset = info.offset; offset < end;) {
            IOByteCount span = 0;
            UInt64 physical = info.memory->getPhysicalSegment(offset, &span, kIOMemoryMapperNone);
            IOByteCount length = min(span, end - offset);
            UInt32 pageOffset = static_cast<UInt32>(physical) & (kPageSize - 1);
            UInt32 count = static_cast<UInt32>((static_cast<UInt64>(pageOffset) + length + kPageSize - 1) /
                kPageSize);
            // Discontinuities in the DMA mapping can only occur at an IOVA page boundary.
            if (!length || physical < dramBase || count > kPageCount - pages ||
                (offset != info.offset && pageOffset) ||
                (length != end - offset && (pageOffset + length) % kPageSize)) {
                return kIOReturnVMError;
            }
            if (offset == info.offset) {
                layer.address = SPRD_GRAPHICS_IOVA_BASE + pages * kPageSize + pageOffset;
            }
            UInt32 ppn = static_cast<UInt32>((physical - dramBase) >> SPRD_GRAPHICS_PAGE_SHIFT);
            for (UInt32 page = 0; page < count; ++page) { pageTable[pages++] = ppn + page; }
            tableDirtyPages = max(tableDirtyPages, pages);
            offset += length;
        }
    }
    if (tableDirtyPages) {
        memset(pageTable + pages, 0xff, (tableDirtyPages - pages) * sizeof(UInt32));
        CleanPoC_DcacheRegion_Force(reinterpret_cast<vm_offset_t>(pageTable),
                                   tableDirtyPages * sizeof(UInt32));
    }
    tableDirtyPages = pages;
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
        completeQueuedSwap(request, false);
        repump = true;
        return;
    }
    UInt32 updated = field<UInt32>(request, kRequestUpdated);
    if (field<UInt32>(request, kRequestReadyLayers) != updated) {
        timeout->cancelTimeout();
        waitingIdle = false;
        return;
    }
    struct sprd_graphics_layer layers[kLayerCount] = {};
    IOReturn status = prepareFrame(request, layers);
    if (status != kIOReturnSuccess) {
        releaseFrame(submittedSurfaces);
        IOLog("SC9832EDisplay: DMA preparation failed: 0x%x\n", status);
        completeQueuedSwap(request, false);
        repump = true;
        return;
    }
    UInt32 color = updated & kBackgroundMask
        ? field<UInt32>(request, kRequestBackground) : field<UInt32>(this, kCurrentBackground);
    kern_return_t result = sprd_graphics_submit(this, layers, color, pageTablePhysical,
        pageTablePhysical + kPageTableBytes, &submittedSequence);
    if (result != KERN_SUCCESS) {
        releaseFrame(submittedSurfaces);
        if (result == KERN_RESOURCE_SHORTAGE) {
            if (!waitingIdle) {
                waitingIdle = true;
                timeout->setTimeoutUS(frameTimeoutUs);
            }
            return;
        }
        IOLog("SC9832EDisplay: DPU submit failed: %d\n", result);
        completeQueuedSwap(request, false);
        repump = true;
        return;
    }
    request->retain();
    inFlight = request;
    waitingIdle = false;
    frameError = false;
    timeout->setTimeoutUS(frameTimeoutUs);
}

void SC9832EDisplay::interrupt(void *context, uint32_t status, UInt64 timestamp, UInt64 sequence)
{
    SC9832EDisplay *display = static_cast<SC9832EDisplay *>(context);
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(display->eventLock);
    if (status & kDpuDone) { display->doneSequence = sequence; }
    if (status & kDpuFrameErrors) { display->errorSequence = sequence; }
    if (status & kDpuTe) {
        display->teTimestamp = timestamp;
        display->teCounter++;
    }
    display->pendingEvents |= status;
    IOSimpleLockUnlockEnableInterrupt(display->eventLock, state);
    display->events->interruptOccurred(nullptr, nullptr, 0);
}

void SC9832EDisplay::eventAction(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<SC9832EDisplay *>(owner)->handleEvents();
}

void SC9832EDisplay::handleEvents()
{
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(eventLock);
    UInt32 status = pendingEvents;
    pendingEvents = 0;
    UInt64 sequence = doneSequence;
    UInt64 failedSequence = errorSequence;
    UInt64 timestamp = teTimestamp;
    UInt64 counter = teCounter;
    IOSimpleLockUnlockEnableInterrupt(eventLock, state);
    if (!operational) { return; }
    if ((status & kDpuFrameErrors) && inFlight && failedSequence == submittedSequence && !frameError) {
        frameError = true;
        IOLog("SC9832EDisplay: DPU frame %llu fault 0x%lx\n", failedSequence, status & kDpuFrameErrors);
    }
    if ((status & kDpuDone) && inFlight && sequence == submittedSequence) { completeFrame(!frameError); }
    if (status & kDpuTe) {
        if (previousTeTimestamp && counter > previousTeCounter) {
            UInt64 elapsedFrames = counter - previousTeCounter;
            UInt64 nanoseconds;
            absolutetime_to_nanoseconds(timestamp - previousTeTimestamp, &nanoseconds);
            if (nanoseconds && nanoseconds <= UINT32_MAX && elapsedFrames <= UINT32_MAX) {
                UInt32 period = static_cast<UInt32>(nanoseconds) / static_cast<UInt32>(elapsedFrames);
                if (period) {
                    UInt64 interval;
                    nanoseconds_to_absolutetime(period, &interval);
                    SC9832EDisplayUpdateVsync(this, period);
                    SC9832EDisplayNotifyVsync(this, 0, static_cast<UInt32>(counter), 0, timestamp, interval);
                }
            }
        }
        previousTeTimestamp = timestamp;
        previousTeCounter = counter;
    }
    kickSwapQueue();
}

void SC9832EDisplay::completeQueuedSwap(OSObject *request, bool success)
{
    OSObject *next = field<OSObject *>(request, kRequestNext);
    OSObject **previous = field<OSObject **>(request, kRequestPrevious);
    if (next) { setField<OSObject **>(next, kRequestPrevious, previous); }
    else { setField<OSObject **>(this, kPendingTail, previous); }
    *previous = next;
    // completion owns the active request and releases its queue reference.
    setField<OSObject *>(this, kActiveRequest, request);
    SC9832EDisplayCompleteSwap(this, success);
}

void SC9832EDisplay::completeFrame(bool success)
{
    timeout->cancelTimeout();
    OSObject *request = inFlight;
    inFlight = nullptr;
    // DPU_DONE ends the command transfer even when the client cancels or scanout underflows.
    releaseFrame(displayedSurfaces);
    if (operational) {
        memcpy(displayedSurfaces, submittedSurfaces, sizeof(displayedSurfaces));
        memset(submittedSurfaces, 0, sizeof(submittedSurfaces));
    } else {
        releaseFrame(submittedSurfaces);
    }
    if (pending(request)) { completeQueuedSwap(request, success); }
    request->release();
}

void SC9832EDisplay::timeoutAction(OSObject *owner, IOTimerEventSource *)
{
    SC9832EDisplay *display = static_cast<SC9832EDisplay *>(owner);
    IOLog("SC9832EDisplay: timeout waiting=%s sequence=%llu\n",
        display->waitingIdle ? "idle" : "done", display->submittedSequence);
    display->operational = false;
    if (!sprd_graphics_detach(display)) { panic("SC9832EDisplay: DPU failed to stop after timeout"); }
    display->attached = false;
    if (display->inFlight) { display->completeFrame(false); }
    releaseFrame(display->displayedSurfaces);
    display->failQueuedFrames();
}

void SC9832EDisplay::failQueuedFrames()
{
    while (OSObject *request = field<OSObject *>(this, kPendingHead)) {
        completeQueuedSwap(request, false);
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
    releaseFrame(displayedSurfaces);
    failQueuedFrames();
    for (UInt32 index = 0; index < kLayerCount; index++) {
        SC9832EDisplayReleaseLayer(this, reinterpret_cast<UInt8 *>(this) + 0xa40, index);
    }
    if (IOWorkLoop *loop = getWorkLoop()) {
        if (events && events->getWorkLoop()) { loop->removeEventSource(events); }
        if (timeout && timeout->getWorkLoop()) { loop->removeEventSource(timeout); }
    }
    OSSafeReleaseNULL(events);
    OSSafeReleaseNULL(timeout);
    if (eventLock) { IOSimpleLockFree(eventLock); eventLock = nullptr; }
    if (pageTable) {
        pageTableMemory->complete(kIODirectionOut);
        pageTable = nullptr;
    }
    OSSafeReleaseNULL(pageTableMemory);
}

void SC9832EDisplay::stop(IOService *provider)
{
    removeEvents();
    IOMobileFramebufferLegacy::stop(provider);
}

void SC9832EDisplay::free()
{
    removeEvents();
    IOMobileFramebufferLegacy::free();
}
