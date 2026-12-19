// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOUserClient.h>

class IOGraphicsAccelerator2;
class IOAccelShared2;

class IOAccelDevice2 : public IOUserClient {
    OSDeclareAbstractStructors(IOAccelDevice2)

private:
    alignas(8) uint32_t reserved80;
    task_t owningTask;
    int32_t owningPid;
    uint32_t reserved8C;
    uint64_t connectionToken;
    IOMemoryMap *taskMemoryMap;
    IOGraphicsAccelerator2 *accelerator;
    bool pendingClose;
    bool sharedStateReady;
    uint8_t reservedA2[6];
    IOMemoryDescriptor *sharedMemory;
    IOMemoryMap *sharedMemoryMap;
    uint32_t sharedMemoryOffset;
    uint8_t reservedB4[0x34];

public:
    using IOUserClient::init;
    bool init(OSDictionary *properties, task_t task);
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOExternalMethod *getTargetAndMethodForIndex(IOService **target, UInt32 index) override;

    virtual bool initializeSharedState();
    virtual void releaseSharedState();

    task_t getTask() const { return owningTask; }
    IOGraphicsAccelerator2 *getAccelerator() const { return accelerator; }
    uint64_t getConnectionToken() const { return connectionToken; }
    bool getSharedStateReady() const { return sharedStateReady; }
};

class IOAccelSharedUserClient2 : public IOUserClient {
    OSDeclareAbstractStructors(IOAccelSharedUserClient2)

private:
    alignas(8) task_t owningTask;
    int32_t owningPid;
    uint32_t reserved88;
    IOGraphicsAccelerator2 *accelerator;
    IOAccelShared2 *shared;
    uint32_t sharedStateReady;
    bool pendingClose;
    uint8_t reserved99[0x37];

public:
    using IOUserClient::init;
    bool init(OSDictionary *properties, task_t task);
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                           IOExternalMethodDispatch *dispatch = nullptr,
                           OSObject *target = nullptr, void *reference = nullptr) override;
    IOExternalMethod *getTargetAndMethodForIndex(IOService **target, UInt32 index) override;

    virtual bool initializeSharedState();
    virtual void releaseSharedState();

    task_t getTask() const { return owningTask; }
    IOGraphicsAccelerator2 *getAccelerator() const { return accelerator; }
    IOAccelShared2 *getShared() const { return shared; }
};

static_assert(sizeof(IOUserClient) == 0x80, "IOUserClient ARMv7k ABI");
static_assert(sizeof(IOAccelDevice2) == 0xe8, "IOAccelDevice2 ARMv7k ABI");
static_assert(sizeof(IOAccelSharedUserClient2) == 0xd0, "IOAccelSharedUserClient2 ARMv7k ABI");
