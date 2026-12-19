// SPDX-License-Identifier: GPL-2.0
#pragma once

#include <IOKit/IOLib.h>
#include <libkern/c++/OSObject.h>

class IOGraphicsAccelerator2;
class IOWorkLoop;
class IOTimerEventSource;
class IOInterruptEventSource;

struct alignas(8) sIOAccelEvent {
    uint64_t stamps[8];
};

struct PanfrostStampCommand {
    uint32_t stamp;
    int32_t channel;
};

struct PanfrostBarrierCommand {
    uint32_t count;
    PanfrostStampCommand elements[1];
};

class IOAccelEventMachine2 : public OSObject {
    OSDeclareAbstractStructors(IOAccelEventMachine2)
protected:
    IOGraphicsAccelerator2 *accelerator;
    uint32_t reserved0c;
    volatile uint32_t *stampBase;
    volatile uint32_t **stampAddresses;
    int32_t channelCount;
    uint32_t reserved1c;
    bool enabled;
    uint8_t reserved21[3];
    uint32_t *waiterCounts;
    IOLock *stampLock;
    IOWorkLoop *progressLoop;
    IOTimerEventSource *progressTimer;
    IOInterruptEventSource *progressInterrupt;
    uint32_t progressInterval;
    bool timerArmed;
    uint8_t reserved3d[3];
    IOInterruptEventSource *resetInterrupt;
    IOInterruptEventSource *errorInterrupt;
    IOLock *progressLock;
    int32_t errorChannel;
    uint32_t errorType;
    uint32_t *channelErrors;
    uint8_t reserved58[0x38];
};

// Virtual declarations follow the watchOS 8 ARMv7k vtable, starting at offset 0x3c.
class IOAccelEventMachineFast2 : public IOAccelEventMachine2 {
    OSDeclareAbstractStructors(IOAccelEventMachineFast2)
protected:
    struct ChannelState {
        uint64_t progressTime;
        uint32_t completed;
        uint32_t prepared;
        uint32_t previous;
        uint32_t submitted;
    } channels[128];
    uint8_t reservedc90[0x30];
public:
    void free() override;
    virtual bool init(IOGraphicsAccelerator2 *, uint32_t intervalMillis, int32_t channels);
    virtual const char *testName();
    virtual int32_t getChannelCount();
    virtual void setStampMemory(volatile uint32_t *);
    virtual uint32_t stampOffset(int32_t);
    virtual void initializeEvent(sIOAccelEvent *);
    virtual void clearEvent(sIOAccelEvent *);
    virtual int32_t waitForChannel(int32_t);
    virtual int32_t waitForAllChannels();
    virtual bool channelComplete(int32_t);
    virtual bool allChannelsComplete();
    virtual bool allStampsComplete();
    virtual int32_t waitForEvent(sIOAccelEvent *);
    virtual bool eventComplete(sIOAccelEvent *);
    virtual int32_t finishEvent(sIOAccelEvent *);
    virtual bool tryFinishEvent(sIOAccelEvent *);
    virtual int32_t waitForEventExcept(sIOAccelEvent *, int32_t);
    virtual bool eventCompleteExcept(sIOAccelEvent *, int32_t);
    virtual void consumeEvent(sIOAccelEvent *, sIOAccelEvent *);
    virtual void copyEvent(sIOAccelEvent *, sIOAccelEvent *);
    virtual void mergeEvent(sIOAccelEvent *, sIOAccelEvent *);
    virtual bool copyEventExcept(sIOAccelEvent *, sIOAccelEvent *, int32_t);
    virtual bool mergeEventExcept(sIOAccelEvent *, sIOAccelEvent *, int32_t);
    virtual void addChannelToEvent(int32_t, sIOAccelEvent *);
    virtual void advanceStamp(int32_t);
    virtual void writeCurrentStamp(int32_t, void *, PanfrostStampCommand *);
    virtual void writeEventStamp(int32_t, void *, sIOAccelEvent *, PanfrostStampCommand *);
    virtual uint32_t writeBarrier(void *, sIOAccelEvent *, PanfrostBarrierCommand *, int32_t);
    virtual void submittedStamp(int32_t);
    virtual uint32_t resetStamp();
    virtual uint32_t getStamp(int32_t);
    virtual void checkGPUProgress();
    virtual bool hasGPUProgress(int32_t);
    virtual OSObject *channelForStamp(int32_t);
    virtual void signalStamp(int32_t, uint32_t);
    virtual void processStampInterrupt();
    virtual IOReturn waitForStamp(int32_t, uint32_t, uint32_t *);
    virtual void enableStampInterrupt(int32_t);
    virtual void disableStampInterrupt(int32_t);
    virtual void retainEvent(sIOAccelEvent *);
    virtual void releaseEvent(sIOAccelEvent *);
    virtual void stop();
    virtual bool pruneEvent(sIOAccelEvent *);
    virtual void writeStamp(int32_t, PanfrostStampCommand *, uint32_t) = 0;
    virtual uint32_t beginBarrier(PanfrostBarrierCommand *) = 0;
    virtual uint32_t endBarrier(PanfrostBarrierCommand *) = 0;
    virtual void writeBarrierElement(PanfrostBarrierCommand *, int32_t, uint32_t) = 0;
    virtual IOReturn waitForAnyStamp(sIOAccelEvent *, int32_t *);

    void signalHardwareError(uint32_t restartRequest, int32_t);
};

static_assert(sizeof(IOAccelEventMachine2) == 0x90, "IOAccelEventMachine2 ARMv7k ABI");
static_assert(sizeof(IOAccelEventMachineFast2) == 0xcc0, "IOAccelEventMachineFast2 ARMv7k ABI");
static_assert(sizeof(sIOAccelEvent) == 0x40, "sIOAccelEvent ARMv7k ABI");

struct PanfrostEventCallbacks {
    void *context;
    void (*checkProgress)(void *);
    OSObject *(*channelForStamp)(void *, int32_t);
};

struct PanfrostEventSubmission {
    uint64_t sequence;
    uint32_t stamp, firstStamp;
    uint32_t generation;
    bool pending;
};

class PanfrostEventMachine : public IOAccelEventMachineFast2 {
    OSDeclareDefaultStructors(PanfrostEventMachine)
private:
    struct FailedRange { uint32_t first, last; IOReturn result; } failures[64] = {};
    uint32_t failureCount = 0, generation = 1;
    uint32_t lastCapturedStamp = 0;
    PanfrostEventCallbacks callbacks = {};
    volatile uint32_t completedStamp = 0;
    uint64_t lastSubmittedSequence = 0;
    uint64_t lastCompletedSequence = 0;
    uint32_t pendingCount = 0;
    uint32_t activeWaiters = 0;
    IOReturn failure = kIOReturnSuccess;
    bool initializing = false;
    bool initAttempted = false;
    bool initialized = false;
    bool stopped = false;
    IOReturn stampResultLocked(uint32_t) const;
public:
    static PanfrostEventMachine *allocate(const PanfrostEventCallbacks &);
    static PanfrostEventMachine *create(IOGraphicsAccelerator2 *, uint32_t,
                                       const PanfrostEventCallbacks &);
    bool init(IOGraphicsAccelerator2 *, uint32_t, int32_t) override;
    // Submission capture and completion run under the accelerator command gate.
    IOReturn captureSubmission(PanfrostEventSubmission &, uint64_t sequence);
    void completeSubmission(PanfrostEventSubmission &, IOReturn);
    IOReturn beginGeneration();
    IOReturn status() const;
    void free() override;
    void stop() override;
    void checkGPUProgress() override;
    void advanceStamp(int32_t) override;
    void addChannelToEvent(int32_t, sIOAccelEvent *) override;
    OSObject *channelForStamp(int32_t) override;
    IOReturn waitForStamp(int32_t, uint32_t, uint32_t *) override;
    IOReturn waitForAnyStamp(sIOAccelEvent *, int32_t *) override;
    int32_t waitForChannel(int32_t) override;
    int32_t waitForAllChannels() override;
    bool channelComplete(int32_t) override;
    bool allChannelsComplete() override;
    bool allStampsComplete() override;
    int32_t waitForEvent(sIOAccelEvent *) override;
    bool eventComplete(sIOAccelEvent *) override;
    int32_t finishEvent(sIOAccelEvent *) override;
    bool tryFinishEvent(sIOAccelEvent *) override;
    int32_t waitForEventExcept(sIOAccelEvent *, int32_t) override;
    bool eventCompleteExcept(sIOAccelEvent *, int32_t) override;
    bool pruneEvent(sIOAccelEvent *) override;
    void mergeEvent(sIOAccelEvent *, sIOAccelEvent *) override;
    bool copyEventExcept(sIOAccelEvent *, sIOAccelEvent *, int32_t) override;
    bool mergeEventExcept(sIOAccelEvent *, sIOAccelEvent *, int32_t) override;
    void writeStamp(int32_t, PanfrostStampCommand *, uint32_t) override;
    uint32_t writeBarrier(void *, sIOAccelEvent *, PanfrostBarrierCommand *, int32_t) override;
    uint32_t beginBarrier(PanfrostBarrierCommand *) override;
    uint32_t endBarrier(PanfrostBarrierCommand *) override;
    void writeBarrierElement(PanfrostBarrierCommand *, int32_t, uint32_t) override;
};
