// SPDX-License-Identifier: GPL-2.0
#include "PanfrostEvents.h"
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/sched_prim.h>

OSDefineMetaClassAndStructors(PanfrostEventMachine, IOAccelEventMachineFast2)

PanfrostEventMachine *PanfrostEventMachine::allocate(const PanfrostEventCallbacks &eventCallbacks)
{
    auto *events = new PanfrostEventMachine;
    if (!events) { return nullptr; }
    events->callbacks = eventCallbacks;
    return events;
}

PanfrostEventMachine *PanfrostEventMachine::create(IOGraphicsAccelerator2 *provider,
    uint32_t intervalMillis, const PanfrostEventCallbacks &eventCallbacks)
{
    auto *events = allocate(eventCallbacks);
    if (!events) { return nullptr; }
    if (!events->init(provider, intervalMillis, 1)) { events->release(); return nullptr; }
    return events;
}

bool PanfrostEventMachine::init(IOGraphicsAccelerator2 *provider, uint32_t intervalMillis, int32_t requestedChannels)
{
    if (!provider || requestedChannels != 1 || initAttempted || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) {
        return false;
    }
    initAttempted = true;
    // init invokes virtual free on allocation failure; the allocating caller owns the instance.
    initializing = true;
    bool ready = IOAccelEventMachineFast2::init(provider, intervalMillis, requestedChannels);
    initializing = false;
    if (!ready) { return false; }
    setStampMemory(&completedStamp);
    __atomic_store_n(&initialized, true, __ATOMIC_RELEASE);
    return true;
}

IOReturn PanfrostEventMachine::status() const
{
    return __atomic_load_n(&failure, __ATOMIC_ACQUIRE);
}

IOReturn PanfrostEventMachine::stampResultLocked(uint32_t stamp) const
{
    for (uint32_t i = 0; i < failureCount; ++i) {
        if (stamp >= failures[i].first && stamp <= failures[i].last) { return failures[i].result; }
    }
    if (__atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) { return kIOReturnAborted; }
    if (stamp > completedStamp) {
        IOReturn result = status();
        if (result != kIOReturnSuccess) { return result; }
        return kIOReturnBusy;
    }
    return kIOReturnSuccess;
}

IOReturn PanfrostEventMachine::beginGeneration()
{
    if (!initialized || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) { return kIOReturnNotReady; }
    IOLockLock(stampLock);
    IOReturn result = kIOReturnSuccess;
    if (pendingCount) { result = kIOReturnBusy; }
    else {
        uint32_t prepared = channels[0].prepared;
        if (failureCount == 64 || generation == UINT32_MAX || prepared >= UINT32_C(0x3ffffffe)) {
            result = kIOReturnNoResources;
        } else {
            ++generation;
            channels[0].progressTime = 0;
            channels[0].submitted = completedStamp;
        }
    }
    IOLockUnlock(stampLock);
    return result;
}

void PanfrostEventMachine::advanceStamp(int32_t channel)
{
    if (channel != 0) { panic("Panfrost: invalid stamp channel"); }
    IOLockLock(stampLock);
    if (channels[0].prepared < UINT32_C(0x3ffffffe) && status() == kIOReturnSuccess) {
        IOAccelEventMachineFast2::advanceStamp(channel);
    } else if (status() == kIOReturnSuccess) {
        __atomic_store_n(&failure, kIOReturnNoResources, __ATOMIC_RELEASE);
    }
    IOLockUnlock(stampLock);
}

void PanfrostEventMachine::addChannelToEvent(int32_t channel, sIOAccelEvent *event)
{
    if (channel != 0 || !event || !initialized) { panic("Panfrost: invalid event dependency"); }
    sIOAccelEvent current;
    initializeEvent(&current);
    IOLockLock(stampLock);
    current.stamps[0] = static_cast<uint64_t>(channels[0].prepared) << 32;
    IOLockUnlock(stampLock);
    mergeEvent(&current, event);
}

IOReturn PanfrostEventMachine::captureSubmission(PanfrostEventSubmission &submission, uint64_t sequence)
{
    IOReturn result = status();
    if (result != kIOReturnSuccess) { return result; }
    if (!__atomic_load_n(&initialized, __ATOMIC_ACQUIRE) || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) {
        return kIOReturnNotReady;
    }
    if (submission.pending || !sequence || sequence <= lastSubmittedSequence) { return kIOReturnBadArgument; }
    uint32_t completed = __atomic_load_n(&completedStamp, __ATOMIC_ACQUIRE);
    if (getStamp(0) >= UINT32_C(0x3ffffffe) || getStamp(0) - completed >= UINT32_C(0x7fffffff) ||
        failureCount + pendingCount >= 64) {
        return kIOReturnNoResources;
    }
    advanceStamp(0);
    if (status() != kIOReturnSuccess) { return status(); }
    uint32_t stamp = getStamp(0);
    submission = {sequence, stamp, lastCapturedStamp + 1, generation, true};
    lastCapturedStamp = stamp;
    lastSubmittedSequence = sequence;
    ++pendingCount;
    submittedStamp(0);
    return kIOReturnSuccess;
}

void PanfrostEventMachine::completeSubmission(PanfrostEventSubmission &submission, IOReturn result)
{
    if (!submission.pending || !pendingCount) { panic("Panfrost: unmatched event completion"); }
    if (submission.generation != generation) { panic("Panfrost: stale event completion"); }
    submission.pending = false;
    --pendingCount;
    if (result != kIOReturnSuccess) {
        IOLockLock(stampLock);
        bool recorded = false;
        for (uint32_t i = 0; i < failureCount; ++i) {
            if (failures[i].result != result) { continue; }
            if (submission.stamp + 1 == failures[i].first) {
                failures[i].first = submission.firstStamp;
                recorded = true;
                break;
            }
            if (failures[i].last != UINT32_MAX && submission.firstStamp == failures[i].last + 1) {
                failures[i].last = submission.stamp;
                recorded = true;
                break;
            }
        }
        if (!recorded) {
            if (failureCount == 64) { panic("Panfrost: failed stamp capacity exhausted"); }
            failures[failureCount++] = {submission.firstStamp, submission.stamp, result};
        }
        IOLockWakeup(stampLock, const_cast<uint32_t *>(&completedStamp), false);
        IOLockUnlock(stampLock);
        if (initialized && !__atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) { signalHardwareError(3, 0); }
        thread_wakeup(this);
        return;
    }
    if (__atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) { return; }
    if (submission.sequence <= lastCompletedSequence) { panic("Panfrost: out-of-order event completion"); }
    lastCompletedSequence = submission.sequence;
    // A stamp becomes visible only after the IRQ completion path has synchronized GPU writes.
    IOLockLock(stampLock);
    __atomic_store_n(&completedStamp, submission.stamp, __ATOMIC_RELEASE);
    IOLockWakeup(stampLock, const_cast<uint32_t *>(&completedStamp), false);
    IOLockUnlock(stampLock);
    signalStamp(0, submission.stamp);
}

void PanfrostEventMachine::stop()
{
    if (__atomic_exchange_n(&stopped, true, __ATOMIC_ACQ_REL)) { return; }
    if (stampLock) { IOLockLock(stampLock); }
    if (status() == kIOReturnSuccess) { __atomic_store_n(&failure, kIOReturnAborted, __ATOMIC_RELEASE); }
    thread_wakeup(const_cast<uint32_t *>(&completedStamp));
    if (stampLock) { IOLockUnlock(stampLock); }
    thread_wakeup(this);
    // The base stop removes progress sources; the hardware error source has a separate owner reference.
    if (errorInterrupt) {
        errorInterrupt->disable();
        if (progressLoop) { progressLoop->removeEventSource(errorInterrupt); }
        errorInterrupt->release();
        errorInterrupt = nullptr;
    }
    if (initAttempted) { IOAccelEventMachineFast2::stop(); }
    callbacks = {};
}

void PanfrostEventMachine::free()
{
    if (initializing) { return; }
    stop();
    if (pendingCount) { panic("Panfrost: events released with pending submissions"); }
    if (stampLock) {
        IOLockLock(stampLock);
        while (activeWaiters) { IOLockSleep(stampLock, &activeWaiters, THREAD_UNINT); }
        IOLockUnlock(stampLock);
    }
    if (initAttempted) { IOAccelEventMachineFast2::free(); }
    else { OSObject::free(); }
}

void PanfrostEventMachine::checkGPUProgress()
{
    if (status() != kIOReturnSuccess || !__atomic_load_n(&initialized, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) { return; }
    if (callbacks.checkProgress) { callbacks.checkProgress(callbacks.context); }
    IOAccelEventMachineFast2::checkGPUProgress();
}

OSObject *PanfrostEventMachine::channelForStamp(int32_t channel)
{
    if (channel != 0 || !__atomic_load_n(&initialized, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) { return nullptr; }
    if (callbacks.channelForStamp) { return callbacks.channelForStamp(callbacks.context, channel); }
    return IOAccelEventMachineFast2::channelForStamp(channel);
}

IOReturn PanfrostEventMachine::waitForStamp(int32_t channel, uint32_t stamp, uint32_t *observed)
{
    if (channel != 0 || !observed) { return kIOReturnBadArgument; }
    *observed = __atomic_load_n(&completedStamp, __ATOMIC_ACQUIRE);
    IOReturn result;
    if (!__atomic_load_n(&initialized, __ATOMIC_ACQUIRE) || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) {
        return kIOReturnNotReady;
    }
    IOLockLock(stampLock);
    if (stamp > channels[0].prepared) { IOLockUnlock(stampLock); return kIOReturnBadArgument; }
    ++activeWaiters;
    while ((result = stampResultLocked(stamp)) == kIOReturnBusy) {
        *observed = __atomic_load_n(&completedStamp, __ATOMIC_ACQUIRE);
        int wake = IOLockSleep(stampLock, const_cast<uint32_t *>(&completedStamp), THREAD_UNINT);
        if (wake != THREAD_AWAKENED) { result = kIOReturnAborted; break; }
    }
    *observed = __atomic_load_n(&completedStamp, __ATOMIC_ACQUIRE);
    if (!--activeWaiters) { IOLockWakeup(stampLock, &activeWaiters, false); }
    IOLockUnlock(stampLock);
    return result;
}

IOReturn PanfrostEventMachine::waitForAnyStamp(sIOAccelEvent *event, int32_t *index)
{
    if (!event || !index) { return kIOReturnBadArgument; }
    *index = -1;
    IOReturn result;
    uint32_t earliest = 0;
    int32_t selected = -1;
    for (int32_t i = 0; i < 8; ++i) {
        uint64_t entry = __atomic_load_n(&event->stamps[i], __ATOMIC_ACQUIRE);
        int32_t channel = static_cast<int32_t>(entry);
        if (channel == -1) { *index = i; return kIOReturnSuccess; }
        if (channel != 0) { return kIOReturnBadArgument; }
        uint32_t stamp = static_cast<uint32_t>(entry >> 32);
        if (selected == -1 || stamp < earliest) { earliest = stamp; selected = i; }
    }
    uint32_t observed = 0;
    result = waitForStamp(0, earliest, &observed);
    if (result == kIOReturnSuccess) { *index = selected; }
    return result;
}

int32_t PanfrostEventMachine::waitForChannel(int32_t channel)
{
    if (channel != 0) { return -1; }
    uint32_t observed = 0;
    return waitForStamp(channel, getStamp(channel), &observed) == kIOReturnSuccess ? 0 : -1;
}

int32_t PanfrostEventMachine::waitForAllChannels()
{
    return waitForChannel(0);
}

bool PanfrostEventMachine::channelComplete(int32_t channel)
{
    if (channel != 0 || !__atomic_load_n(&initialized, __ATOMIC_ACQUIRE)) { return false; }
    IOLockLock(stampLock);
    bool complete = stampResultLocked(channels[0].prepared) == kIOReturnSuccess;
    IOLockUnlock(stampLock);
    return complete;
}

bool PanfrostEventMachine::allChannelsComplete()
{
    return channelComplete(0);
}

bool PanfrostEventMachine::allStampsComplete()
{
    return channelComplete(0);
}

int32_t PanfrostEventMachine::waitForEvent(sIOAccelEvent *event)
{
    return waitForEventExcept(event, -1);
}

bool PanfrostEventMachine::eventComplete(sIOAccelEvent *event)
{
    return eventCompleteExcept(event, -1);
}

int32_t PanfrostEventMachine::finishEvent(sIOAccelEvent *event)
{
    int32_t result = waitForEvent(event);
    if (result == 0) { clearEvent(event); }
    return result;
}

bool PanfrostEventMachine::tryFinishEvent(sIOAccelEvent *event)
{
    if (!eventComplete(event)) { return false; }
    clearEvent(event);
    return true;
}

int32_t PanfrostEventMachine::waitForEventExcept(sIOAccelEvent *event, int32_t except)
{
    if (!event) { return -1; }
    for (unsigned i = 0; i < 8; ++i) {
        uint64_t entry = __atomic_load_n(&event->stamps[i], __ATOMIC_ACQUIRE);
        int32_t channel = static_cast<int32_t>(entry);
        if (channel == -1 || channel == except) { continue; }
        uint32_t observed = 0;
        if (waitForStamp(channel, static_cast<uint32_t>(entry >> 32), &observed) != kIOReturnSuccess) { return -1; }
    }
    return 0;
}

bool PanfrostEventMachine::eventCompleteExcept(sIOAccelEvent *event, int32_t except)
{
    if (!event || !__atomic_load_n(&initialized, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) { return false; }
    IOLockLock(stampLock);
    bool complete = true;
    for (unsigned i = 0; i < 8; ++i) {
        uint64_t entry = __atomic_load_n(&event->stamps[i], __ATOMIC_ACQUIRE);
        int32_t channel = static_cast<int32_t>(entry);
        if (channel == -1 || channel == except) { continue; }
        if (channel != 0 || stampResultLocked(static_cast<uint32_t>(entry >> 32)) != kIOReturnSuccess) {
            complete = false;
            break;
        }
    }
    IOLockUnlock(stampLock);
    return complete;
}

bool PanfrostEventMachine::pruneEvent(sIOAccelEvent *event)
{
    if (!event || !__atomic_load_n(&initialized, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) { return false; }
    IOLockLock(stampLock);
    bool empty = true;
    for (unsigned i = 0; i < 8; ++i) {
        uint64_t entry = __atomic_load_n(&event->stamps[i], __ATOMIC_ACQUIRE);
        int32_t channel = static_cast<int32_t>(entry);
        if (channel == -1) { continue; }
        if (channel == 0 && stampResultLocked(static_cast<uint32_t>(entry >> 32)) == kIOReturnSuccess) {
            __atomic_store_n(&event->stamps[i], UINT64_C(0xffffffff), __ATOMIC_RELEASE);
        } else { empty = false; }
    }
    IOLockUnlock(stampLock);
    return empty;
}

void PanfrostEventMachine::mergeEvent(sIOAccelEvent *source, sIOAccelEvent *destination)
{
    mergeEventExcept(source, destination, -1);
}

bool PanfrostEventMachine::copyEventExcept(sIOAccelEvent *source, sIOAccelEvent *destination, int32_t except)
{
    if (!source || !destination) { return false; }
    sIOAccelEvent snapshot;
    for (unsigned i = 0; i < 8; ++i) {
        snapshot.stamps[i] = __atomic_load_n(&source->stamps[i], __ATOMIC_ACQUIRE);
    }
    clearEvent(destination);
    return mergeEventExcept(&snapshot, destination, except);
}

bool PanfrostEventMachine::mergeEventExcept(sIOAccelEvent *source, sIOAccelEvent *destination, int32_t except)
{
    if (!source || !destination || !initialized || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE)) { return false; }
    IOLockLock(stampLock);
    uint32_t latest = 0, failedStamp = 0;
    bool failedEntry = false;
    bool pending = false;
    for (unsigned i = 0; i < 16; ++i) {
        auto *event = i < 8 ? source : destination;
        uint64_t entry = __atomic_load_n(&event->stamps[i % 8], __ATOMIC_ACQUIRE);
        int32_t channel = static_cast<int32_t>(entry);
        if (channel == -1 || (i < 8 && channel == except)) { continue; }
        if (channel != 0) { IOLockUnlock(stampLock); return false; }
        uint32_t stamp = static_cast<uint32_t>(entry >> 32);
        IOReturn result = stampResultLocked(stamp);
        if (result == kIOReturnSuccess) { continue; }
        if (result != kIOReturnBusy) { failedStamp = stamp; failedEntry = true; }
        else { latest = stamp > latest ? stamp : latest; pending = true; }
    }
    clearEvent(destination);
    if (failedEntry || pending) {
        __atomic_store_n(&destination->stamps[0], static_cast<uint64_t>(failedEntry ? failedStamp : latest) << 32,
                         __ATOMIC_RELEASE);
    }
    IOLockUnlock(stampLock);
    return !failedEntry && !pending;
}

void PanfrostEventMachine::writeStamp(int32_t channel, PanfrostStampCommand *command, uint32_t stamp)
{
    if (channel != 0 || !command) { panic("Panfrost: invalid stamp command"); }
    command->stamp = stamp;
    command->channel = channel;
}

uint32_t PanfrostEventMachine::writeBarrier(void *, sIOAccelEvent *event,
    PanfrostBarrierCommand *barrier, int32_t except)
{
    if (!event || !barrier || !initialized) { return 0; }
    beginBarrier(barrier);
    IOLockLock(stampLock);
    for (unsigned i = 0; i < 8; ++i) {
        uint64_t entry = __atomic_load_n(&event->stamps[i], __ATOMIC_ACQUIRE);
        int32_t channel = static_cast<int32_t>(entry);
        if (channel == -1 || channel == except) { continue; }
        uint32_t stamp = static_cast<uint32_t>(entry >> 32);
        IOReturn result = stampResultLocked(stamp);
        if (channel != 0 || (result != kIOReturnSuccess && result != kIOReturnBusy)) {
            IOLockUnlock(stampLock);
            return 0;
        }
        if (result == kIOReturnBusy) { writeBarrierElement(barrier, channel, stamp); }
    }
    IOLockUnlock(stampLock);
    return endBarrier(barrier);
}

uint32_t PanfrostEventMachine::beginBarrier(PanfrostBarrierCommand *barrier)
{
    if (!barrier) { panic("Panfrost: missing barrier command"); }
    barrier->count = 0;
    return 0;
}

uint32_t PanfrostEventMachine::endBarrier(PanfrostBarrierCommand *barrier)
{
    if (!barrier || barrier->count > 1) { panic("Panfrost: invalid barrier count"); }
    return 1;
}

void PanfrostEventMachine::writeBarrierElement(PanfrostBarrierCommand *barrier, int32_t channel, uint32_t stamp)
{
    if (!barrier || channel != 0) { panic("Panfrost: invalid barrier channel"); }
    if (!barrier->count || static_cast<int32_t>(stamp - barrier->elements[0].stamp) > 0) {
        barrier->elements[0] = {stamp, channel};
    }
    barrier->count = 1;
}
