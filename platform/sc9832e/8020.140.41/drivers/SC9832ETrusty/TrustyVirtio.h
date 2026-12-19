// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "TrustyIpc.h"
#include "TrustySmc.h"

class TrustyVirtio {
public:
    IOReturn initialize(TrustySmc &smc, UInt32 apiVersion, UInt32 timeoutMilliseconds,
                        TrustySmc::WaitForIdle waitForIdle, void *context);
    IOReturn shutdown(UInt32 timeoutMilliseconds);
    bool isInitialized() const { return started; }
    TrustyIpc::Transport transport();
    size_t maximumFrame() const { return frameBytes; }

private:
    struct Queue;
    static IOReturn send(void *, const void *, size_t, UInt32);
    static IOReturn receive(void *, void *, size_t *, UInt32);
    IOReturn sendFrame(const void *, size_t, UInt32);
    IOReturn receiveFrame(void *, size_t *, UInt32);
    class IOBufferMemoryDescriptor *tableMemory = nullptr;
    UInt8 *table = nullptr;
    size_t tableBytes = 0;
    size_t frameBytes = 0;
    Queue *queues = nullptr;
    UInt32 queueCount = 0;
    IOLock *lock = nullptr;
    bool started = false;
    bool exposed = false;
    TrustySmc *smc = nullptr;
    TrustySmc::WaitForIdle waitForIdle = nullptr;
    void *idleContext = nullptr;
    UInt32 apiVersion = 0, deviceNotify = 0;
    IOReturn parseResource(size_t resourceBytes);
    IOReturn setupQueue(Queue &queue, void *descriptor, bool receiveQueue);
    IOReturn secureCall(UInt32 number, UInt32 a, UInt32 b, UInt32 c, UInt32 timeout, SInt32 &answer);
    IOReturn kick(Queue &queue, UInt32 timeout);
    void releaseBuffers();
};
