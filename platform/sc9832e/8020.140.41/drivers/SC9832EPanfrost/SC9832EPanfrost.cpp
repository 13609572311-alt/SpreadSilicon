// SPDX-License-Identifier: GPL-2.0
#include "PanfrostBoard.h"
#include "PanfrostGpu.h"
#include "PanfrostMemory.h"
#include "PanfrostMmu.h"
#include "PanfrostBuffers.h"
#include "PanfrostABI.h"
#include "PanfrostJob.h"
#include "PanfrostSync.h"
#include "IOGraphicsAccelerator2.h"
#include "PanfrostClients.h"
#include "PanfrostResourceMemory.h"
#include "PanfrostTasks.h"
#include "PanfrostEvents.h"
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <kern/clock.h>
#include <sys/systm.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#define BIT(index) (UINT32_C(1) << (index))
#include "upstream/panfrost_regs.h"

extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_detach(uint32_t, void (*)(void *), void *);
extern "C" OSObject *PanfrostSurfaceLookup(IOService *, uint32_t, task_t);
extern "C" IOMemoryDescriptor *PanfrostSurfaceDescriptor(OSObject *);
extern "C" bool PanfrostTryRetain(const OSObject *, const void *) __asm__("__ZNK8OSObject15taggedTryRetainEPKv");

namespace {
bool cell(IOService *provider, const char *name, uint32_t &value)
{
    auto *data = OSDynamicCast(OSData, provider->getProperty(name));
    if (!data || data->getLength() != sizeof(value)) { return false; }
    memcpy(&value, data->getBytesNoCopy(), sizeof(value));
    return true;
}
}

class SC9832EPanfrostClient;
struct PanfrostSubmission {
    PanfrostSubmission *next;
    SC9832EPanfrostClient *client;
    uint64_t chain, sequence;
    uint32_t slot, count;
    bool needsTimestamp, counterStarted;
    PanfrostEventSubmission event;
    uint32_t handles[256];
    uint32_t dependencyCount;
    PanfrostFence *dependencies[64];
    PanfrostFence *completion;
};
class SC9832EPanfrost : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(SC9832EPanfrost)
    friend class SC9832EPanfrostClient;
    struct TaskEntry { TaskEntry *next; PanfrostTask *task; task_t owner; };
    TaskEntry *tasks = nullptr;
    IOBufferMemoryDescriptor *deviceSharedMemory = nullptr;
    PanfrostEventMachine *events = nullptr;
    bool started = false, creatingKernelTask = false;
    PanfrostBoard board;
    PanfrostMemory memory = {};
    panfrost_gpu_io io = {};
    panfrost_gpu_features features = {};
    IOMemoryMap *registers = nullptr;
    IOWorkLoop *workLoop = nullptr;
    IOInterruptEventSource *interruptEvent = nullptr;
    IOCommandGate *waitGate = nullptr;
    IOTimerEventSource *jobTimer = nullptr;
    uint32_t interruptId = 0;
    bool powered = false, interruptAttached = false, eventAdded = false;
    bool waitGateAdded = false, timerAdded = false;
    uint32_t occupiedAddressSpaces = 0;
    bool acceptingClients = false;
    bool afbcDisabled = false;
    SC9832EPanfrostClient *clients = nullptr;
    PanfrostSubmission *queue = nullptr, *running = nullptr;
    uint32_t queued = 0;
    uint64_t nextSequence = 1;

    void shutdown();
    void shutdownGated();
    static void interrupt(void *context);
    static void handleInterrupt(OSObject *owner, IOInterruptEventSource *, int);
    static void timedOut(OSObject *, IOTimerEventSource *);
    void startJob();
    void finishJob(PanfrostSubmission *, IOReturn, bool);
    void resetJobs(IOReturn);
    void cancelJobs(SC9832EPanfrostClient *);

public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    bool configureDevice(IOService *) override;
    void unconfigureDevice(IOService *) override { shutdown(); }
    void fillConfiguration(void *) override;
    IOMemoryDescriptor *copyDeviceSharedMemory(uint32_t *) override;
    IOAccelEventMachine2 *allocateEventMachine() override;
    IOAccelShared2 *createShared(task_t) override;
    IOAccelShared2 *copySharedForClient(task_t);
    IOAccelTask *createTask() override;
    IOAccelTask *createKernelTask() override;
    IOAccelDevice2 *allocateDeviceClient() override;
    OSObject *allocateChannel() override { return nullptr; }
    IOAccelSysMemory *allocateSystemMemory() override { return PanfrostAllocateSysMemory(); }
    OSObject *allocateDeviceMemory() override { return nullptr; }
    IOAccelResource2 *allocateResource() override { return PanfrostAllocateResource(); }
    IOAccelMemoryMap *allocateMemoryMap() override { return new PanfrostMemoryMap; }
    IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
    IOWorkLoop *getWorkLoop() const override { return workLoop; }
    IOReturn runTask(PanfrostTask *, PanfrostTaskAction, void *);
    IOReturn acquireTask(PanfrostTask *, PanfrostTaskHardware *);
    void quiesceTask(PanfrostTask *);
    void releaseTask(PanfrostTask *);
};

OSDefineMetaClassAndStructors(SC9832EPanfrost, IOGraphicsAccelerator2)

class SC9832EPanfrostClient : public IOAccelDevice2 {
    OSDeclareDefaultStructors(SC9832EPanfrostClient)
    friend class SC9832EPanfrost;
    SC9832EPanfrost *gpu = nullptr;
    SC9832EPanfrostClient *next = nullptr;
    OSObject *shared = nullptr;
    PanfrostTask *gpuTask = nullptr;
    PanfrostSync sync;
    bool enabled = false;
    IOReturn failure = kIOReturnSuccess;
    task_t task = nullptr;
    PanfrostBuffers &buffers() { return gpuTask->buffers(); }
    uint32_t addressSpace() const { return gpuTask->hardwareAddressSpace(); }
    void releaseGated();
    void releaseState(bool failedStart = true);
    IOReturn methodGated(uint32_t, IOExternalMethodArguments *);
public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override;
    IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) override;
};

OSDefineMetaClassAndStructors(SC9832EPanfrostClient, IOAccelDevice2)

IOAccelDevice2 *SC9832EPanfrost::allocateDeviceClient() { return new SC9832EPanfrostClient; }

bool SC9832EPanfrostClient::start(IOService *provider)
{
    auto *device = OSDynamicCast(SC9832EPanfrost, provider);
    if (!device || !device->acceptingClients || !IOAccelDevice2::start(provider)) { return false; }
    gpu = device;
    gpu->retain();
    task = getTask();
    shared = reinterpret_cast<OSObject *>(gpu->copySharedForClient(task));
    if (!shared) { releaseState(); return false; }
    IOAccelTask *sharedTask = nullptr;
    memcpy(&sharedTask, reinterpret_cast<uint8_t *>(shared) + 0x30, sizeof(sharedTask));
    gpuTask = OSDynamicCast(PanfrostTask, sharedTask);
    if (!gpuTask) { releaseState(); return false; }
    bool started = gpu->workLoop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
        auto *client = static_cast<SC9832EPanfrostClient *>(owner);
        if (!client->gpu->acceptingClients || !client->gpuTask->isEnabled()) { return kIOReturnNotReady; }
        client->enabled = true;
        client->next = client->gpu->clients;
        client->gpu->clients = client;
        return kIOReturnSuccess;
    }, this) == kIOReturnSuccess;
    if (!started) { releaseState(); }
    return started;
}

void SC9832EPanfrostClient::releaseState(bool failedStart)
{
    auto *loop = gpu->IOGraphicsAccelerator2::getWorkLoop();
    loop->runAction([](OSObject *object, void *argument, void *, void *, void *) -> IOReturn {
        auto *client = static_cast<SC9832EPanfrostClient *>(object);
        IOLock *lock = nullptr;
        memcpy(&lock, reinterpret_cast<uint8_t *>(client->gpu) + 0x54, sizeof(lock));
        IOLockLock(lock);
        if (argument) { client->releaseSharedState(); }
        client->gpuTask = nullptr;
        OSSafeReleaseNULL(client->shared);
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    }, this, failedStart ? this : nullptr);
}

void SC9832EPanfrostClient::releaseGated()
{
    gpu->cancelJobs(this);
    enabled = false;
    sync.destroy();
    SC9832EPanfrostClient **position = &gpu->clients;
    while (*position && *position != this) { position = &(*position)->next; }
    if (*position) { *position = next; }
    next = nullptr;
}

void SC9832EPanfrostClient::stop(IOService *provider)
{
    if (gpu && gpu->workLoop) {
        gpu->workLoop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<SC9832EPanfrostClient *>(owner)->releaseGated();
            return kIOReturnSuccess;
        }, this);
    }
    retain();
    IOAccelDevice2::stop(provider);
    if (gpu && shared) { releaseState(false); }
    release();
}

void SC9832EPanfrostClient::free()
{
    if (enabled || shared) { panic("Panfrost: freeing an active connection"); }
    gpuTask = nullptr;
    OSSafeReleaseNULL(gpu);
    IOAccelDevice2::free();
}

IOReturn SC9832EPanfrost::newUserClient(task_t task, void *security, UInt32 type, IOUserClient **output)
{
    if (!output) { return kIOReturnBadArgument; }
    *output = nullptr;
    if (!acceptingClients) { return kIOReturnNotReady; }
    if (type != PANFROST_CLIENT_DEVICE && type != PANFROST_CLIENT_SHARED) { return kIOReturnUnsupported; }
    return IOGraphicsAccelerator2::newUserClient(task, security, type, output);
}

IOReturn SC9832EPanfrost::newUserClient(task_t task, void *security, UInt32 type,
    OSDictionary *, IOUserClient **output)
{
    return newUserClient(task, security, type, output);
}

IOReturn SC9832EPanfrostClient::externalMethod(uint32_t method, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    if (method < 8) { return IOUserClient::externalMethod(method, args, dispatch, target, reference); }
    if (!gpu || !gpu->workLoop || !args) { return kIOReturnNotReady; }
    return gpu->workLoop->runAction([](OSObject *owner, void *request, void *selector, void *, void *) -> IOReturn {
        return static_cast<SC9832EPanfrostClient *>(owner)->methodGated(
            static_cast<uint32_t>(reinterpret_cast<uintptr_t>(selector)), static_cast<IOExternalMethodArguments *>(request));
    }, this, args, reinterpret_cast<void *>(static_cast<uintptr_t>(method)));
}

IOReturn SC9832EPanfrostClient::methodGated(uint32_t method, IOExternalMethodArguments *args)
{
    if (failure != kIOReturnSuccess) { return failure; }
    if (!enabled || !gpu->acceptingClients || buffers().lost()) { return kIOReturnNotReady; }
    if (args->asyncWakePort || args->scalarInputCount || args->scalarOutputCount ||
        args->structureInputDescriptor || args->structureOutputDescriptor) { return kIOReturnBadArgument; }
    if (method == PANFROST_CLIENT_IMPORT_MEMORY) {
        if (!args->structureInput || !args->structureOutput || current_task() != task ||
            args->structureInputSize != sizeof(panfrost_client_memory) ||
            args->structureOutputSize != sizeof(panfrost_client_memory)) { return kIOReturnBadArgument; }
        panfrost_client_memory request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (!request.address || !request.size || request.size > UINT32_MAX ||
            request.address > UINT32_MAX || request.size - 1 > UINT32_MAX - request.address ||
            ((request.address | request.size) & 4095) || request.flags || request.handle || request.offset) {
            return kIOReturnBadArgument;
        }
        auto *descriptor = IOMemoryDescriptor::withAddressRange(request.address, request.size,
            kIODirectionInOut, task);
        if (!descriptor) { return kIOReturnNoMemory; }
        uint32_t length = 0;
        bool readOnly = false;
        IOReturn result = buffers().importMemory(descriptor, descriptor, 0,
            request.handle, request.offset, length);
        descriptor->release();
        // Read-only client pages may back vertex data and constants.
        if (result == KERN_PROTECTION_FAILURE) {
            descriptor = IOMemoryDescriptor::withAddressRange(request.address, request.size,
                kIODirectionOut, task);
            if (!descriptor) { return kIOReturnNoMemory; }
            result = buffers().importMemory(descriptor, descriptor, 0,
                request.handle, request.offset, length, true);
            descriptor->release();
            readOnly = result == kIOReturnSuccess;
        }
        if (readOnly) { request.flags = PANFROST_CLIENT_MEMORY_READ_ONLY; }
        if (result == kIOReturnSuccess) { memcpy(args->structureOutput, &request, sizeof(request)); }
        return result;
    }
    if (method == PANFROST_CLIENT_IMPORT_SURFACE) {
        if (!args->structureInput || !args->structureOutput || current_task() != task ||
            args->structureInputSize != sizeof(panfrost_client_surface) ||
            args->structureOutputSize != sizeof(panfrost_client_surface)) { return kIOReturnBadArgument; }
        panfrost_client_surface response, expected = {};
        memcpy(&response, args->structureInput, sizeof(response));
        expected.surface_id = response.surface_id;
        if (!response.surface_id || memcmp(&response, &expected, sizeof(response))) { return kIOReturnBadArgument; }
        auto *matching = IOService::serviceMatching("IOSurfaceRoot");
        if (!matching) { return kIOReturnNoMemory; }
        auto *root = IOService::copyMatchingService(matching);
        matching->release();
        if (!root) { return kIOReturnNotReady; }
        auto *surface = PanfrostSurfaceLookup(root, response.surface_id, task);
        root->release();
        if (!surface) { return kIOReturnNotPermitted; }
        auto *memory = PanfrostSurfaceDescriptor(surface);
        const auto *fields = reinterpret_cast<const uint8_t *>(surface);
        memcpy(&response.width, fields + 0x64, sizeof(uint32_t));
        memcpy(&response.height, fields + 0x68, sizeof(uint32_t));
        memcpy(&response.stride, fields + 0x6c, sizeof(uint32_t));
        memcpy(&response.data_offset, fields + 0x74, sizeof(uint32_t));
        memcpy(&response.format, fields + 0x78, sizeof(uint32_t));
        memcpy(&response.planes, fields + 0x84, sizeof(uint32_t));
        uint32_t allocation = 0;
        memcpy(&allocation, fields + 0x80, sizeof(allocation));
        uint64_t end = response.data_offset + static_cast<uint64_t>(response.stride) * response.height;
        IOReturn result = kIOReturnUnsupported;
        if (memory && response.width && response.height && allocation <= memory->getLength() &&
            (response.planes || (response.stride && end <= allocation))) {
            uint32_t size = 0;
            bool readOnly = false;
            result = buffers().importSurface(surface, memory, response.handle, response.offset, size, readOnly);
            response.size = size;
            if (readOnly) { response.flags = PANFROST_CLIENT_SURFACE_READ_ONLY; }
        }
        surface->release();
        if (result == kIOReturnSuccess) { memcpy(args->structureOutput, &response, sizeof(response)); }
        return result;
    }
    if (method == PANFROST_CLIENT_SUBMIT) {
        if (!args->structureInput || args->structureInputSize != sizeof(panfrost_client_submit) ||
            args->structureOutputSize || current_task() != task) { return kIOReturnBadArgument; }
        panfrost_client_submit request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (request.in_sync_count > 64 || (request.requirements & ~3U)) {
            return kIOReturnUnsupported;
        }
        if (!request.bo_handle_count || request.bo_handle_count > 256 || !request.bo_handles ||
            request.bo_handles > UINT32_MAX || (request.bo_handles & 3) || !request.jc || (request.jc & 63)) {
            return kIOReturnBadArgument;
        }
        if (gpu->queued >= 64 || !gpu->nextSequence) { return kIOReturnNoResources; }
        auto *job = static_cast<PanfrostSubmission *>(IOMalloc(sizeof(PanfrostSubmission)));
        if (!job) { return kIOReturnNoMemory; }
        *job = {};
        if (request.in_sync_count) {
            uint32_t handles[64];
            size_t size = request.in_sync_count * sizeof(uint32_t);
            if (!request.in_syncs || request.in_syncs > UINT32_MAX || (request.in_syncs & 3) ||
                size - 1 > UINT32_MAX - request.in_syncs || copyin(request.in_syncs, handles, size)) {
                IOFree(job, sizeof(PanfrostSubmission)); return kIOReturnBadArgument;
            }
            for (; job->dependencyCount < request.in_sync_count; job->dependencyCount++) {
                IOReturn result = sync.capture(handles[job->dependencyCount], job->dependencies[job->dependencyCount]);
                if (result != kIOReturnSuccess) {
                    for (uint32_t i = 0; i < job->dependencyCount; i++) { job->dependencies[i]->release(); }
                    IOFree(job, sizeof(PanfrostSubmission));
                    return result == kIOReturnNotReady ? kIOReturnBadArgument : result;
                }
            }
        }
        if (request.out_sync && !sync.exists(request.out_sync)) {
            for (uint32_t i = 0; i < job->dependencyCount; i++) { job->dependencies[i]->release(); }
            IOFree(job, sizeof(PanfrostSubmission)); return kIOReturnNotFound;
        }
        job->completion = PanfrostFence::create(true);
        if (!job->completion) {
            for (uint32_t i = 0; i < job->dependencyCount; i++) { job->dependencies[i]->release(); }
            IOFree(job, sizeof(PanfrostSubmission)); return kIOReturnNoMemory;
        }
        size_t bytes = request.bo_handle_count * sizeof(uint32_t);
        if (bytes - 1 > UINT32_MAX - request.bo_handles ||
            copyin(request.bo_handles, job->handles, bytes)) {
            for (uint32_t i = 0; i < job->dependencyCount; i++) { job->dependencies[i]->release(); }
            job->completion->release();
            IOFree(job, sizeof(PanfrostSubmission)); return kIOReturnBadArgument;
        }
        IOReturn result = buffers().reserve(job->handles, request.bo_handle_count, request.jc);
        if (result != kIOReturnSuccess) {
            for (uint32_t i = 0; i < job->dependencyCount; i++) { job->dependencies[i]->release(); }
            job->completion->release();
            IOFree(job, sizeof(PanfrostSubmission)); return result;
        }
        job->sequence = gpu->nextSequence++;
        result = gpu->events ? gpu->events->captureSubmission(job->event, job->sequence) : kIOReturnNotReady;
        if (result != kIOReturnSuccess) {
            buffers().complete(job->handles, request.bo_handle_count, result, false);
            for (uint32_t i = 0; i < job->dependencyCount; i++) { job->dependencies[i]->release(); }
            job->completion->release();
            IOFree(job, sizeof(PanfrostSubmission));
            return result;
        }
        if (request.out_sync) { sync.replace(request.out_sync, job->completion); }
        gpu->waitGate->commandWakeup(this);
        job->client = this;
        job->chain = request.jc;
        job->count = request.bo_handle_count;
        job->slot = request.requirements & 1 ? 0 : 1;
        job->needsTimestamp = request.requirements & 2;
        retain();
        auto **tail = &gpu->queue;
        while (*tail) { tail = &(*tail)->next; }
        *tail = job;
        gpu->queued++;
        gpu->startJob();
        return kIOReturnSuccess;
    }
    if (method == PANFROST_CLIENT_SYNCOBJ_CREATE) {
        if (!args->structureInput || !args->structureOutput ||
            args->structureInputSize != sizeof(panfrost_client_syncobj_create) ||
            args->structureOutputSize != sizeof(panfrost_client_syncobj_create)) { return kIOReturnBadArgument; }
        panfrost_client_syncobj_create request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (request.handle || (request.flags & ~1U)) { return kIOReturnBadArgument; }
        IOReturn result = sync.create(request.flags & 1, request.handle);
        if (result == kIOReturnSuccess) { memcpy(args->structureOutput, &request, sizeof(request)); }
        return result;
    }
    if (method == PANFROST_CLIENT_SYNCOBJ_DESTROY) {
        if (!args->structureInput || args->structureInputSize != sizeof(panfrost_client_gem_close) ||
            args->structureOutputSize) { return kIOReturnBadArgument; }
        panfrost_client_gem_close request;
        memcpy(&request, args->structureInput, sizeof(request));
        IOReturn result = request.pad ? kIOReturnBadArgument : sync.destroy(request.handle);
        gpu->waitGate->commandWakeup(this);
        return result;
    }
    if (method == PANFROST_CLIENT_SYNCOBJ_RESET || method == PANFROST_CLIENT_SYNCOBJ_SIGNAL) {
        if (!args->structureInput || args->structureInputSize != sizeof(panfrost_client_syncobj_array) ||
            args->structureOutputSize || current_task() != task) { return kIOReturnBadArgument; }
        panfrost_client_syncobj_array request;
        memcpy(&request, args->structureInput, sizeof(request));
        uint32_t handles[256];
        size_t bytes = request.count * sizeof(uint32_t);
        if (request.pad || !request.count || request.count > 256 || !request.handles ||
            request.handles > UINT32_MAX || (request.handles & 3) || bytes - 1 > UINT32_MAX - request.handles ||
            copyin(request.handles, handles, bytes)) { return kIOReturnBadArgument; }
        IOReturn result = sync.update(handles, request.count, method == PANFROST_CLIENT_SYNCOBJ_SIGNAL);
        gpu->waitGate->commandWakeup(this);
        return result;
    }
    if (method == PANFROST_CLIENT_SYNCOBJ_TRANSFER) {
        if (!args->structureInput || current_task() != task || args->structureOutputSize ||
            args->structureInputSize != sizeof(panfrost_client_syncobj_transfer)) { return kIOReturnBadArgument; }
        panfrost_client_syncobj_transfer request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (request.flags || request.pad) { return kIOReturnBadArgument; }
        IOReturn result = sync.transfer(request.source, request.destination);
        gpu->waitGate->commandWakeup(this);
        return result;
    }
    if (method == PANFROST_CLIENT_SYNCOBJ_WAIT) {
        if (!args->structureInput || !args->structureOutput || current_task() != task ||
            args->structureInputSize != sizeof(panfrost_client_syncobj_wait) ||
            args->structureOutputSize != sizeof(panfrost_client_syncobj_wait)) { return kIOReturnBadArgument; }
        panfrost_client_syncobj_wait request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (!request.count) {
            if (request.pad || request.deadline_ns || (request.flags & ~3U)) { return kIOReturnBadArgument; }
            request.first_signaled = 0;
            memcpy(args->structureOutput, &request, sizeof(request));
            return kIOReturnSuccess;
        }
        uint32_t handles[64];
        PanfrostSync::Waiter waiters[64] = {};
        size_t bytes = request.count * sizeof(uint32_t);
        if (request.pad || request.deadline_ns || request.count > 64 ||
            (request.flags & ~3U) || !request.handles || request.handles > UINT32_MAX ||
            (request.handles & 3) || bytes - 1 > UINT32_MAX - request.handles ||
            copyin(request.handles, handles, bytes)) { return kIOReturnBadArgument; }
        IOReturn result = kIOReturnSuccess;
        for (uint32_t i = 0; i < request.count; i++) {
            result = sync.watch(handles[i], waiters[i]);
            if (result != kIOReturnSuccess) { break; }
            if (!waiters[i].fence && !(request.flags & 2)) { result = kIOReturnBadArgument; break; }
        }
        for (;;) {
            if (result != kIOReturnSuccess) { break; }
            if (failure != kIOReturnSuccess) { result = failure; break; }
            if (!enabled || !gpu->acceptingClients) { result = kIOReturnNotReady; break; }
            uint32_t signaled = 0, first = UINT32_MAX;
            for (uint32_t i = 0; i < request.count; i++) {
                if (waiters[i].fence && !waiters[i].fence->pending) {
                    if (waiters[i].fence->result != kIOReturnSuccess) { result = waiters[i].fence->result; break; }
                    signaled++;
                    if (first == UINT32_MAX) { first = i; }
                }
            }
            if (result != kIOReturnSuccess) { break; }
            if ((request.flags & 1) ? signaled == request.count : signaled != 0) {
                request.first_signaled = first;
                memcpy(args->structureOutput, &request, sizeof(request));
                break;
            }
            uint64_t deadline = 0;
            if (request.timeout_ns <= 0) { result = kIOReturnTimeout; break; }
            nanoseconds_to_absolutetime(static_cast<uint64_t>(request.timeout_ns), &deadline);
            if (mach_absolute_time() >= deadline) { result = kIOReturnTimeout; break; }
            IOReturn wake = gpu->waitGate->commandSleep(this, deadline, THREAD_ABORTSAFE);
            if (wake != THREAD_AWAKENED) {
                result = wake == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted;
                break;
            }
        }
        for (uint32_t i = 0; i < request.count; i++) { sync.unwatch(waiters[i]); }
        return result;
    }
    if (method == PANFROST_CLIENT_WAIT_BO) {
        if (!args->structureInput || args->structureInputSize != sizeof(panfrost_client_wait_bo) ||
            args->structureOutputSize) { return kIOReturnBadArgument; }
        panfrost_client_wait_bo request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (request.pad) { return kIOReturnBadArgument; }
        for (;;) {
            if (failure != kIOReturnSuccess) { return failure; }
            if (!enabled || !gpu->acceptingClients) { return kIOReturnNotReady; }
            IOReturn result = buffers().waitStatus(request.handle);
            if (result != kIOReturnBusy) { return result; }
            uint64_t deadline = 0;
            if (request.timeout_ns <= 0) { return kIOReturnTimeout; }
            nanoseconds_to_absolutetime(static_cast<uint64_t>(request.timeout_ns), &deadline);
            if (mach_absolute_time() >= deadline) { return kIOReturnTimeout; }
            result = gpu->waitGate->commandSleep(this, deadline, THREAD_ABORTSAFE);
            if (result == THREAD_TIMED_OUT) { return kIOReturnTimeout; }
            if (result != THREAD_AWAKENED) { return kIOReturnAborted; }
        }
    }
    if (method == PANFROST_CLIENT_GET_PARAM) {
        if (!args->structureInput || !args->structureOutput ||
            args->structureInputSize != sizeof(panfrost_client_get_param) ||
            args->structureOutputSize != sizeof(panfrost_client_get_param)) { return kIOReturnBadArgument; }
        panfrost_client_get_param request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (request.pad || request.value) { return kIOReturnBadArgument; }
        const auto &f = gpu->features;
        const uint64_t values[] = {f.gpu_id >> 16, f.gpu_id & 0xffff, f.shaders_present, f.tilers_present,
            f.l2_present, f.stacks_present, f.address_spaces, f.job_slots, f.l2, f.core, f.tiler, f.memory,
            f.mmu, f.thread, f.max_threads, f.max_workgroup_size, f.max_barrier_size, f.coherency};
        if (request.param < sizeof(values) / sizeof(values[0])) { request.value = values[request.param]; }
        else if (request.param < 22) { request.value = f.texture[request.param - 18]; }
        else if (request.param < 38) { request.value = f.job[request.param - 22]; }
        else if (request.param == 38) { request.value = static_cast<uint64_t>(__builtin_popcountll(f.l2_present)); }
        else if (request.param == 39) { request.value = f.tls_alloc; }
        else if (request.param == 40) { request.value = gpu->afbcDisabled ? (f.afbc | 1U) : f.afbc; }
        else if (request.param == 41) {
            bool counterRunning = gpu->running && gpu->running->counterStarted;
            if (!counterRunning) { gpu->io.write32(gpu, GPU_CMD, GPU_CMD_CYCLE_COUNT_START); }
            uint32_t high, low;
            do {
                high = gpu->io.read32(gpu, GPU_TIMESTAMP_HI);
                low = gpu->io.read32(gpu, GPU_TIMESTAMP_LO);
            } while (high != gpu->io.read32(gpu, GPU_TIMESTAMP_HI));
            request.value = (static_cast<uint64_t>(high) << 32) | low;
            if (!counterRunning) { gpu->io.write32(gpu, GPU_CMD, GPU_CMD_CYCLE_COUNT_STOP); }
        } else if (request.param == 42) {
            uint32_t frequency;
            __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(frequency));
            request.value = frequency;
        }
        else { return kIOReturnUnsupported; }
        memcpy(args->structureOutput, &request, sizeof(request));
        return kIOReturnSuccess;
    }
    if (method == PANFROST_CLIENT_CREATE_BO) {
        if (!args->structureInput || !args->structureOutput ||
            args->structureInputSize != sizeof(panfrost_client_create_bo) ||
            args->structureOutputSize != sizeof(panfrost_client_create_bo)) { return kIOReturnBadArgument; }
        panfrost_client_create_bo request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (request.pad || request.handle || request.offset) { return kIOReturnBadArgument; }
        IOReturn result = buffers().create(request.size, request.flags, request.handle, request.offset);
        if (result != kIOReturnSuccess) { return result; }
        memcpy(args->structureOutput, &request, sizeof(request));
        return kIOReturnSuccess;
    }
    if (method == PANFROST_CLIENT_GEM_CLOSE) {
        if (!args->structureInput || args->structureInputSize != sizeof(panfrost_client_gem_close) ||
            args->structureOutputSize) { return kIOReturnBadArgument; }
        panfrost_client_gem_close request;
        memcpy(&request, args->structureInput, sizeof(request));
        return request.pad ? kIOReturnBadArgument : buffers().close(request.handle);
    }
    if (method == PANFROST_CLIENT_GET_BO_OFFSET || method == PANFROST_CLIENT_MMAP_BO) {
        if (!args->structureInput || !args->structureOutput ||
            args->structureInputSize != sizeof(panfrost_client_bo_offset) ||
            args->structureOutputSize != sizeof(panfrost_client_bo_offset)) { return kIOReturnBadArgument; }
        panfrost_client_bo_offset request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (request.flags || request.offset) { return kIOReturnBadArgument; }
        IOReturn result = buffers().offset(request.handle, request.offset);
        if (result != kIOReturnSuccess) { return result; }
        if (method == PANFROST_CLIENT_MMAP_BO) { request.offset = static_cast<uint64_t>(request.handle) << 12; }
        memcpy(args->structureOutput, &request, sizeof(request));
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

IOReturn SC9832EPanfrostClient::clientMemoryForType(UInt32 handle, IOOptionBits *options,
                                                  IOMemoryDescriptor **output)
{
    if (!gpu || !gpu->workLoop || !options || !output) { return kIOReturnBadArgument; }
    *output = nullptr;
    return gpu->workLoop->runAction([](OSObject *owner, void *type, void *flags, void *memory, void *) -> IOReturn {
        auto *client = static_cast<SC9832EPanfrostClient *>(owner);
        // IOKit also queries this descriptor when unmapping an existing CPU mapping.
        if (!client->enabled) { return kIOReturnNotReady; }
        bool readOnly;
        auto *descriptor = client->buffers().copyDescriptor(
            static_cast<uint32_t>(reinterpret_cast<uintptr_t>(type)), readOnly);
        if (!descriptor) { return kIOReturnNotFound; }
        *static_cast<IOOptionBits *>(flags) = kIOMapDefaultCache | (readOnly ? kIOMapReadOnly : 0);
        *static_cast<IOMemoryDescriptor **>(memory) = descriptor;
        return kIOReturnSuccess;
    }, this, reinterpret_cast<void *>(static_cast<uintptr_t>(handle)), options, output);
}

bool SC9832EPanfrost::start(IOService *provider)
{
    workLoop = IOWorkLoop::workLoop();
    deviceSharedMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        kIODirectionInOut | kIOMemoryKernelUserShared, 4096, 4096);
    if (!workLoop || !deviceSharedMemory) { IOLog("SC9832EPanfrost: shared state allocation failed\n"); return false; }
    bzero(deviceSharedMemory->getBytesNoCopy(), 4096);
    if (!IOGraphicsAccelerator2::start(provider)) { IOLog("SC9832EPanfrost: accelerator start failed\n"); return false; }
    started = true;
    acceptingClients = true;
    registerService();
    return true;
}

void SC9832EPanfrost::stop(IOService *provider)
{
    acceptingClients = false;
    if (started) {
        IOGraphicsAccelerator2::stop(provider);
        started = false;
    } else { shutdown(); }
}

void SC9832EPanfrost::free()
{
    shutdown();
    if (waitGateAdded) { workLoop->removeEventSource(waitGate); waitGateAdded = false; }
    OSSafeReleaseNULL(waitGate);
    OSSafeReleaseNULL(deviceSharedMemory);
    events = nullptr;
    auto *loop = workLoop;
    workLoop = nullptr;
    IOGraphicsAccelerator2::free();
    if (loop) { loop->release(); }
}

IOMemoryDescriptor *SC9832EPanfrost::copyDeviceSharedMemory(uint32_t *offset)
{
    if (!offset || !deviceSharedMemory) { return nullptr; }
    *offset = 0;
    return deviceSharedMemory;
}

void SC9832EPanfrost::fillConfiguration(void *configuration)
{
    auto *words = static_cast<uint32_t *>(configuration);
    words[0] = reinterpret_cast<uintptr_t>("Mali-T820");
    words[5] = 1;
    words[6] = 0;
    words[7] = 0;
    words[8] = 1;
    words[9] = 1;
}

IOAccelEventMachine2 *SC9832EPanfrost::allocateEventMachine()
{
    PanfrostEventCallbacks callbacks = {};
    events = PanfrostEventMachine::allocate(callbacks);
    if (!events) { IOLog("SC9832EPanfrost: event allocation failed\n"); }
    return events;
}

IOAccelShared2 *SC9832EPanfrost::createShared(task_t owner)
{
    if (!owner || owner != current_task()) { return nullptr; }
    return IOGraphicsAccelerator2::createShared(owner);
}

IOAccelShared2 *SC9832EPanfrost::copySharedForClient(task_t owner)
{
    if (!owner || owner != current_task()) { return nullptr; }
    struct Request { task_t owner; IOAccelShared2 *shared; } request = {owner, nullptr};
    auto *loop = IOGraphicsAccelerator2::getWorkLoop();
    if (!loop) { return nullptr; }
    loop->runAction([](OSObject *object, void *argument, void *, void *, void *) -> IOReturn {
        auto *gpu = static_cast<SC9832EPanfrost *>(object);
        auto *request = static_cast<Request *>(argument);
        IOLock *lock = nullptr;
        memcpy(&lock, reinterpret_cast<uint8_t *>(gpu) + 0x54, sizeof(lock));
        if (!lock) { return kIOReturnNotReady; }
        IOLockLock(lock);
        request->shared = gpu->IOGraphicsAccelerator2::createShared(request->owner);
        IOLockUnlock(lock);
        return request->shared ? kIOReturnSuccess : kIOReturnNoMemory;
    }, this, &request);
    return request.shared;
}

IOAccelTask *SC9832EPanfrost::createTask()
{
    PanfrostTask *existing = nullptr;
    task_t owner = current_task();
    struct Request { task_t owner; PanfrostTask **task; } request = {owner, &existing};
    workLoop->runAction([](OSObject *object, void *argument, void *, void *, void *) -> IOReturn {
        auto *gpu = static_cast<SC9832EPanfrost *>(object);
        auto *request = static_cast<Request *>(argument);
        for (auto *entry = gpu->tasks; entry; entry = entry->next) {
            if (entry->owner == request->owner && entry->task->isEnabled() &&
                PanfrostTryRetain(entry->task, nullptr)) {
                *request->task = entry->task;
                break;
            }
        }
        return kIOReturnSuccess;
    }, this, &request);
    if (existing) { return existing; }
    auto *task = new PanfrostTask;
    if (task && !task->init(this)) { task->release(); return nullptr; }
    return task;
}

IOAccelTask *SC9832EPanfrost::createKernelTask()
{
    creatingKernelTask = true;
    auto *task = new PanfrostTask;
    bool initialized = task && task->init(this);
    creatingKernelTask = false;
    if (!initialized) {
        IOLog("SC9832EPanfrost: kernel task initialization failed\n");
        OSSafeReleaseNULL(task);
    }
    return task;
}

IOReturn SC9832EPanfrost::runTask(PanfrostTask *task, PanfrostTaskAction action, void *argument)
{
    if (!workLoop || !task || !action) { return kIOReturnNotReady; }
    struct Request { PanfrostTask *task; PanfrostTaskAction action; void *argument; } request = {task, action, argument};
    return workLoop->runAction([](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
        auto *request = static_cast<Request *>(argument);
        return request->action(request->task, request->argument);
    }, this, &request);
}

IOReturn SC9832EPanfrost::acquireTask(PanfrostTask *task, PanfrostTaskHardware *hardware)
{
    if (!powered || !hardware) { return kIOReturnNotReady; }
    uint32_t index = 0;
    while (index < 16 && (!(features.address_spaces & (1U << index)) ||
        (occupiedAddressSpaces & (1U << index)))) { index++; }
    if (index == 16) { return kIOReturnNoResources; }
    auto *entry = static_cast<TaskEntry *>(IOMalloc(sizeof(TaskEntry)));
    if (!entry) { return kIOReturnNoMemory; }
    *hardware = {};
    hardware->io = &io;
    hardware->addressSpace = index;
    hardware->virtualBits = features.mmu & 0xff;
    hardware->physicalBits = (features.mmu >> 8) & 0xff;
    if (!memory.initialize(hardware->physicalBits, hardware->allocator)) {
        IOFree(entry, sizeof(TaskEntry));
        return kIOReturnNoMemory;
    }
    entry->owner = creatingKernelTask ? kernel_task : current_task();
    task_reference(entry->owner);
    entry->task = task;
    entry->next = tasks;
    tasks = entry;
    occupiedAddressSpaces |= 1U << index;
    return kIOReturnSuccess;
}

void SC9832EPanfrost::quiesceTask(PanfrostTask *task)
{
    if (running && running->client->gpuTask == task) { resetJobs(kIOReturnAborted); }
    auto **position = &queue;
    while (*position) {
        auto *job = *position;
        if (job->client->gpuTask == task) {
            *position = job->next;
            finishJob(job, kIOReturnAborted, false);
        } else { position = &job->next; }
    }
}

void SC9832EPanfrost::releaseTask(PanfrostTask *task)
{
    auto **position = &tasks;
    while (*position && (*position)->task != task) { position = &(*position)->next; }
    if (!*position) { panic("Panfrost: releasing an unknown GPU task"); }
    auto *entry = *position;
    *position = entry->next;
    occupiedAddressSpaces &= ~(1U << task->hardwareAddressSpace());
    task_deallocate(entry->owner);
    IOFree(entry, sizeof(TaskEntry));
}

extern "C" IOReturn PanfrostTaskRunAction(IOGraphicsAccelerator2 *provider, PanfrostTask *task,
    PanfrostTaskAction action, void *argument)
{
    return static_cast<SC9832EPanfrost *>(provider)->runTask(task, action, argument);
}
extern "C" IOReturn PanfrostTaskAcquireHardware(IOGraphicsAccelerator2 *provider, PanfrostTask *task,
    PanfrostTaskHardware *hardware)
{
    return static_cast<SC9832EPanfrost *>(provider)->acquireTask(task, hardware);
}
extern "C" void PanfrostTaskQuiesce(IOGraphicsAccelerator2 *provider, PanfrostTask *task)
{
    static_cast<SC9832EPanfrost *>(provider)->quiesceTask(task);
}
extern "C" void PanfrostTaskReleaseHardware(IOGraphicsAccelerator2 *provider, PanfrostTask *task)
{
    static_cast<SC9832EPanfrost *>(provider)->releaseTask(task);
}

bool SC9832EPanfrost::configureDevice(IOService *provider)
{
    const char *stage = "gpu-mode";
    auto fail = [this, &stage]() {
        IOLog("SC9832EPanfrost: initialization failed at %s\n", stage);
        shutdown();
        return false;
    };
    auto *mode = OSDynamicCast(OSData, provider->getProperty("gpu-mode"));
    if (!mode || mode->getLength() != sizeof("metal") ||
        memcmp(mode->getBytesNoCopy(), "metal", sizeof("metal"))) { return fail(); }
    stage = "device-tree parameters";
    uint32_t disableAfbc = 0;
    cell(provider, "gpu-afbc-disabled", disableAfbc);
    afbcDisabled = disableAfbc != 0;
    panfrost_platform_config config = {};
    if (!cell(provider, "clock-frequency", config.frequency_hz) ||
        !cell(provider, "operating-microvolt", config.voltage_uv) ||
        !cell(provider, "reference-frequency", config.reference_hz) ||
        !cell(provider, "interrupt", interruptId) || interruptId < 32 || interruptId >= 1020) { return fail(); }
    stage = "board resources";
    if (!board.initialize(provider)) { return fail(); }
    stage = "register ranges";
    auto *parent = provider->getParentEntry(gIODTPlane);
    auto *ranges = parent ? OSDynamicCast(OSData, parent->getProperty("ranges")) : nullptr;
    auto *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
    uint64_t bus[3], region[2];
    if (!ranges || ranges->getLength() != sizeof(bus) || !reg || reg->getLength() != sizeof(region)) {
        return fail();
    }
    memcpy(bus, ranges->getBytesNoCopy(), sizeof(bus));
    memcpy(region, reg->getBytesNoCopy(), sizeof(region));
    if (region[1] < 0x4000 || region[1] > UINT32_MAX || region[0] < bus[0] ||
        region[0] - bus[0] > bus[2] || region[1] > bus[2] - (region[0] - bus[0]) ||
        bus[1] > UINT32_MAX || region[0] - bus[0] > UINT32_MAX - bus[1] ||
        region[1] - 1 > UINT32_MAX - (bus[1] + region[0] - bus[0])) { return fail(); }
    stage = "register mapping";
    auto *descriptor = IOMemoryDescriptor::withPhysicalAddress(bus[1] + region[0] - bus[0], region[1], kIODirectionInOut);
    if (!descriptor) { return fail(); }
    registers = descriptor->map(kIOMapAnywhere | kIOMapInhibitCache);
    descriptor->release();
    if (!registers) { return fail(); }
    stage = "power and clocks";
    if (!board.powerOn(config)) { return fail(); }
    powered = true;
    io.context = this;
    io.read32 = [](void *context, uint32_t offset) -> uint32_t {
        auto *gpu = static_cast<SC9832EPanfrost *>(context);
        uint32_t value = *reinterpret_cast<volatile uint32_t *>(gpu->registers->getVirtualAddress() + offset);
        __asm__ volatile("dmb sy" ::: "memory");
        return value;
    };
    io.write32 = [](void *context, uint32_t offset, uint32_t value) {
        auto *gpu = static_cast<SC9832EPanfrost *>(context);
        *reinterpret_cast<volatile uint32_t *>(gpu->registers->getVirtualAddress() + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    };
    io.delay_us = [](void *, uint32_t value) { IODelay(value); };
    stage = "GPU identification";
    if (panfrost_gpu_probe(&io, &features) != PANFROST_GPU_SUCCESS) { return fail(); }
    stage = "GPU reset";
    if (panfrost_gpu_reset(&io) != PANFROST_GPU_SUCCESS) { return fail(); }
    stage = "GPU core power";
    if (panfrost_gpu_power_on(&io, &features) != PANFROST_GPU_SUCCESS) { return fail(); }
    stage = "page allocator";
    panfrost_page_allocator allocator = {};
    if (!memory.initialize((features.mmu >> 8) & 0xff, allocator)) { return fail(); }
    setProperty("GPUProductID", features.gpu_id >> 16, 32);
    setProperty("GPURevision", features.gpu_id & 0xffff, 32);
    setProperty("GPUClockFrequency", board.frequency(config.reference_hz), 32);
    setProperty("GPUOperatingMicrovolt", config.voltage_uv, 32);
    setProperty("GPUShaderPresent", features.shaders_present, 64);
    setProperty("GPUAddressSpaces", features.address_spaces, 32);
    setProperty("GPUJobSlots", features.job_slots, 32);
    setProperty("GPUAFBCFeatures", features.afbc, 32);
    setProperty("GPUAFBCDisabled", afbcDisabled);
    setProperty("GPUAFBCFeaturesEffective", afbcDisabled ? (features.afbc | 1U) : features.afbc, 32);
    setProperty("GPUMode", "metal");
    setProperty("MetalPluginName", "MaliMetal");
    setProperty("MetalPluginClassName", "MaliMetalDevice");
    stage = "interrupt event";
    interruptEvent = IOInterruptEventSource::interruptEventSource(this, handleInterrupt);
    if (!workLoop || !interruptEvent || workLoop->addEventSource(interruptEvent) != kIOReturnSuccess) {
        return fail();
    }
    eventAdded = true;
    stage = "command gate";
    waitGate = IOCommandGate::commandGate(this);
    jobTimer = IOTimerEventSource::timerEventSource(this, timedOut);
    if (!waitGate || !jobTimer || workLoop->addEventSource(waitGate) != kIOReturnSuccess) { return fail(); }
    waitGateAdded = true;
    stage = "job timer";
    if (workLoop->addEventSource(jobTimer) != kIOReturnSuccess) { return fail(); }
    timerAdded = true;
    interruptEvent->enable();
    stage = "interrupt attachment";
    IOReturn status = armcpu_spi_attach(interruptId, false, interrupt, this, nullptr, nullptr);
    if (status != kIOReturnSuccess) { return fail(); }
    interruptAttached = true;

    io.write32(io.context, GPU_INT_MASK, GPU_IRQ_MASK_ERROR);
    return true;
}

void SC9832EPanfrost::interrupt(void *context)
{
    auto *gpu = static_cast<SC9832EPanfrost *>(context);
    panfrost_gpu_mask_interrupts(&gpu->io);
    gpu->interruptEvent->interruptOccurred(nullptr, nullptr, 0);
}

void SC9832EPanfrost::handleInterrupt(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *gpu = static_cast<SC9832EPanfrost *>(owner);
    // Sources are masked by the primary interrupt; inspect raw status before clearing it.
    const uint32_t gpuStatus = gpu->io.read32(gpu, GPU_INT_RAWSTAT);
    const uint32_t jobStatus = gpu->io.read32(gpu, JOB_INT_RAWSTAT);
    const uint32_t mmuStatus = gpu->io.read32(gpu, MMU_INT_RAWSTAT);
    if (gpuStatus & GPU_IRQ_MASK_ERROR) {
        uint32_t fault = gpu->io.read32(gpu, GPU_FAULT_STATUS);
        uint64_t address = gpu->io.read32(gpu, GPU_FAULT_ADDRESS_LO) |
            (static_cast<uint64_t>(gpu->io.read32(gpu, GPU_FAULT_ADDRESS_HI)) << 32);
        IOLog("SC9832EPanfrost: GPU fault irq=0x%x status=0x%x address=0x%llx\n", gpuStatus, fault, address);
        gpu->resetJobs(kIOReturnIOError);
        return;
    }
    for (uint32_t as = 0; as < 16; as++) {
        uint32_t mask = UINT32_C(0x10001) << as;
        if (!(mmuStatus & mask)) { continue; }
        uint32_t fault = gpu->io.read32(gpu, AS_FAULTSTATUS(as));
        uint64_t address = gpu->io.read32(gpu, AS_FAULTADDRESS_LO(as)) |
            (static_cast<uint64_t>(gpu->io.read32(gpu, AS_FAULTADDRESS_HI(as))) << 32);
        // Clear before replay; a new fault raised during the page-table flush must remain pending.
        gpu->io.write32(gpu, MMU_INT_CLEAR, mask);
        if ((mmuStatus & mask) != (UINT32_C(1) << as) || (fault & 0xf8) != 0xc0 ||
            ((fault >> 8) & 3) == 1 || !gpu->running ||
            gpu->running->client->addressSpace() != as ||
            gpu->running->client->buffers().fault(address) != kIOReturnSuccess) {
            IOLog("SC9832EPanfrost: MMU fault as=%u status=0x%x address=0x%llx\n", as, fault, address);
            gpu->resetJobs(kIOReturnIOError);
            return;
        }
    }
    if (gpu->running) {
        auto *job = gpu->running;
        uint32_t events = jobStatus & (UINT32_C(0x10001) << job->slot);
        if (events & JOB_INT_MASK_ERR(job->slot)) {
            uint32_t exception = gpu->io.read32(gpu, JS_STATUS(job->slot));
            IOLog("SC9832EPanfrost: job fault sequence=%llu slot=%u status=0x%x chain=0x%llx\n",
                job->sequence, job->slot, exception, job->chain);
            gpu->resetJobs(kIOReturnIOError);
            return;
        }
        if (events & JOB_INT_MASK_DONE(job->slot)) {
            gpu->io.write32(gpu, JOB_INT_CLEAR, events);
            if (!(gpu->io.read32(gpu, JOB_INT_JS_STATE) & (UINT32_C(0x10001) << job->slot))) {
                gpu->running = nullptr;
                gpu->jobTimer->cancelTimeout();
                gpu->finishJob(job, kIOReturnSuccess, true);
            }
        }
    }
    gpu->io.write32(gpu, GPU_INT_CLEAR, gpuStatus);
    if (!gpu->running) { gpu->io.write32(gpu, JOB_INT_CLEAR, jobStatus); }
    gpu->startJob();
    gpu->io.write32(gpu, GPU_INT_MASK, GPU_IRQ_MASK_ERROR);
    if (gpu->running) { gpu->io.write32(gpu, JOB_INT_MASK, UINT32_C(0x10001) << gpu->running->slot); }
    if (gpu->running) {
        gpu->io.write32(gpu, MMU_INT_MASK, UINT32_C(0x10001) << gpu->running->client->addressSpace());
    }
}

void SC9832EPanfrost::startJob()
{
    if (running || !queue || !acceptingClients) { return; }
    auto *job = queue;
    queue = job->next;
    job->next = nullptr;
    running = job;
    if (job->client->failure != kIOReturnSuccess) {
        running = nullptr;
        finishJob(job, job->client->failure, false);
        startJob();
        return;
    }
    for (uint32_t i = 0; i < job->dependencyCount; i++) {
        if (job->dependencies[i]->pending || job->dependencies[i]->result != kIOReturnSuccess) {
            running = nullptr;
            finishJob(job, job->dependencies[i]->pending ? kIOReturnNotReady : job->dependencies[i]->result, false);
            startJob();
            return;
        }
    }
    job->client->buffers().prepareGpu(job->handles, job->count);
    io.write32(this, MMU_INT_MASK, UINT32_C(0x10001) << job->client->addressSpace());
    panfrost_job_registers registers = {job->slot, job->client->addressSpace(), job->chain,
                                        features.shaders_present, job->sequence};
    if (job->needsTimestamp) {
        io.write32(this, GPU_CMD, GPU_CMD_CYCLE_COUNT_START);
        job->counterStarted = true;
    }
    auto status = panfrost_job_submit(&io, &features, &registers);
    if (status != PANFROST_GPU_SUCCESS) {
        IOLog("SC9832EPanfrost: job submission failed sequence=%llu slot=%u status=%d\n",
            job->sequence, job->slot, static_cast<int>(status));
        running = nullptr;
        finishJob(job, kIOReturnIOError, false);
        startJob();
        return;
    }
    jobTimer->setTimeoutMS(500);
}

void SC9832EPanfrost::finishJob(PanfrostSubmission *job, IOReturn result, bool executed)
{
    if (job->counterStarted) { io.write32(this, GPU_CMD, GPU_CMD_CYCLE_COUNT_STOP); }
    auto *client = job->client;
    client->buffers().complete(job->handles, job->count, result, executed);
    if (result != kIOReturnSuccess && client->failure == kIOReturnSuccess) {
        client->failure = kIOReturnIOError;
    }
    if (events) { events->completeSubmission(job->event, result); }
    job->completion->result = result;
    job->completion->pending = false;
    for (uint32_t i = 0; i < job->dependencyCount; i++) { job->dependencies[i]->release(); }
    job->completion->release();
    for (auto *connection = clients; connection; connection = connection->next) {
        if (connection->gpuTask == client->gpuTask) { waitGate->commandWakeup(connection); }
    }
    queued--;
    IOFree(job, sizeof(PanfrostSubmission));
    client->release();
}

void SC9832EPanfrost::resetJobs(IOReturn result)
{
    jobTimer->cancelTimeout();
    panfrost_gpu_mask_interrupts(&io);
    if (panfrost_gpu_reset(&io) != PANFROST_GPU_SUCCESS) { panic("Panfrost: active job reset failed"); }
    if (running) { auto *job = running; running = nullptr; finishJob(job, result, true); }
    while (queue) { auto *job = queue; queue = job->next; finishJob(job, result, false); }
    if (panfrost_gpu_power_on(&io, &features) != PANFROST_GPU_SUCCESS) {
        IOLog("SC9832EPanfrost: core power recovery failed\n");
        acceptingClients = false;
        return;
    }
    for (auto *entry = tasks; entry; entry = entry->next) {
        if (entry->task->isEnabled() && panfrost_mmu_enable(&io, entry->task->hardwareAddressSpace(),
            panfrost_page_table_transtab(&entry->task->pageTable()), panfrost_page_table_memattr()) != PANFROST_GPU_SUCCESS) {
            IOLog("SC9832EPanfrost: address space %u recovery failed\n", entry->task->hardwareAddressSpace());
            acceptingClients = false;
            return;
        }
    }
    if (events && events->beginGeneration() != kIOReturnSuccess) { acceptingClients = false; return; }
    io.write32(this, GPU_INT_MASK, GPU_IRQ_MASK_ERROR);
}

void SC9832EPanfrost::timedOut(OSObject *owner, IOTimerEventSource *)
{
    auto *gpu = static_cast<SC9832EPanfrost *>(owner);
    if (auto *job = gpu->running) {
        IOLog("SC9832EPanfrost: job timed out sequence=%llu slot=%u\n", job->sequence, job->slot);
        gpu->resetJobs(kIOReturnTimeout);
    }
}

void SC9832EPanfrost::cancelJobs(SC9832EPanfrostClient *client)
{
    if (running && running->client == client) { resetJobs(kIOReturnAborted); }
    auto **position = &queue;
    while (*position) {
        auto *job = *position;
        if (job->client == client) {
            *position = job->next;
            finishJob(job, kIOReturnAborted, false);
        } else { position = &job->next; }
    }
    if (waitGate) { waitGate->commandWakeup(client); }
}

void SC9832EPanfrost::shutdown()
{
    if (workLoop) {
        workLoop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<SC9832EPanfrost *>(owner)->shutdownGated();
            return kIOReturnSuccess;
        }, this);
    } else {
        shutdownGated();
    }
}

void SC9832EPanfrost::shutdownGated()
{
    acceptingClients = false;
    if (running || queue) { resetJobs(kIOReturnAborted); }
    while (clients) { clients->releaseGated(); }
    if (powered) {
        panfrost_gpu_mask_interrupts(&io);
        if (interruptAttached) {
            IOReturn status = armcpu_spi_detach(interruptId, interrupt, this);
            if (status != kIOReturnSuccess) { panic("Panfrost: interrupt detach failed: 0x%x", status); }
            interruptAttached = false;
        }
        if (interruptEvent) {
            interruptEvent->disable();
            if (eventAdded) { workLoop->removeEventSource(interruptEvent); eventAdded = false; }
        }
        while (tasks) { tasks->task->shutdown(); }
        if (features.gpu_id) { panfrost_gpu_power_off(&io, &features); }
        board.powerOff();
        powered = false;
    }
    board.release();
    if (jobTimer) {
        jobTimer->cancelTimeout();
        if (timerAdded) { workLoop->removeEventSource(jobTimer); timerAdded = false; }
    }
    OSSafeReleaseNULL(jobTimer);
    OSSafeReleaseNULL(interruptEvent);
    OSSafeReleaseNULL(registers);
}
