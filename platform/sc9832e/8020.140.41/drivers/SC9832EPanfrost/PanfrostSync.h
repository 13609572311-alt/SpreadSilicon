// SPDX-License-Identifier: GPL-2.0
#ifndef SC9832E_PANFROST_SYNC_H
#define SC9832E_PANFROST_SYNC_H
#include <IOKit/IOLib.h>

struct PanfrostFence {
    uint32_t references;
    bool pending;
    IOReturn result;
    static PanfrostFence *create(bool pending);
    void retain();
    void release();
};

class PanfrostSync {
public:
    struct Waiter { void *object; Waiter *next; PanfrostFence *fence; };
private:
    struct Object { Object *next; uint32_t handle; PanfrostFence *fence; Waiter *waiters; bool alive; };
    Object *objects = nullptr;
    uint32_t nextHandle = 1, count = 0;
    Object *find(uint32_t) const;
public:
    // The same work-loop gate serializes object replacement and every captured fence reference.
    IOReturn create(bool signaled, uint32_t &handle);
    IOReturn destroy(uint32_t handle);
    IOReturn capture(uint32_t handle, PanfrostFence *&fence) const;
    IOReturn replace(uint32_t handle, PanfrostFence *fence);
    IOReturn transfer(uint32_t source, uint32_t destination);
    IOReturn update(const uint32_t *handles, uint32_t count, bool signal);
    bool exists(uint32_t handle) const { return find(handle) != nullptr; }
    IOReturn watch(uint32_t handle, Waiter &waiter);
    void unwatch(Waiter &waiter);
    void destroy();
};
#endif
