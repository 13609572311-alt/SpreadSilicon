// SPDX-License-Identifier: GPL-2.0
#include "PanfrostSync.h"

PanfrostFence *PanfrostFence::create(bool pending)
{
    auto *fence = static_cast<PanfrostFence *>(IOMalloc(sizeof(PanfrostFence)));
    if (fence) { *fence = {1, pending, kIOReturnSuccess}; }
    return fence;
}

void PanfrostFence::retain()
{
    if (!references || references == UINT32_MAX) { panic("Panfrost: invalid fence reference"); }
    references++;
}

void PanfrostFence::release()
{
    if (!references) { panic("Panfrost: fence reference underflow"); }
    if (!--references) { IOFree(this, sizeof(PanfrostFence)); }
}

PanfrostSync::Object *PanfrostSync::find(uint32_t handle) const
{
    for (auto *object = objects; object; object = object->next) {
        if (object->handle == handle) { return object; }
    }
    return nullptr;
}

IOReturn PanfrostSync::create(bool signaled, uint32_t &handle)
{
    handle = 0;
    if (!nextHandle || count >= 4096) { return kIOReturnNoResources; }
    auto *object = static_cast<Object *>(IOMalloc(sizeof(Object)));
    if (!object) { return kIOReturnNoMemory; }
    PanfrostFence *fence = signaled ? PanfrostFence::create(false) : nullptr;
    if (signaled && !fence) { IOFree(object, sizeof(Object)); return kIOReturnNoMemory; }
    *object = {objects, nextHandle++, fence, nullptr, true};
    objects = object;
    count++;
    handle = object->handle;
    return kIOReturnSuccess;
}

IOReturn PanfrostSync::destroy(uint32_t handle)
{
    Object **position = &objects;
    while (*position && (*position)->handle != handle) { position = &(*position)->next; }
    if (!*position) { return kIOReturnNotFound; }
    auto *object = *position;
    *position = object->next;
    if (object->fence) { object->fence->release(); }
    object->fence = nullptr;
    object->alive = false;
    if (!object->waiters) { IOFree(object, sizeof(Object)); }
    count--;
    return kIOReturnSuccess;
}

IOReturn PanfrostSync::capture(uint32_t handle, PanfrostFence *&fence) const
{
    fence = nullptr;
    auto *object = find(handle);
    if (!object) { return kIOReturnNotFound; }
    if (!object->fence) { return kIOReturnNotReady; }
    fence = object->fence;
    fence->retain();
    return kIOReturnSuccess;
}

IOReturn PanfrostSync::replace(uint32_t handle, PanfrostFence *fence)
{
    auto *object = find(handle);
    if (!object) { return kIOReturnNotFound; }
    if (fence) { fence->retain(); }
    if (object->fence) { object->fence->release(); }
    object->fence = fence;
    if (fence) {
        for (auto *waiter = object->waiters; waiter; waiter = waiter->next) {
            if (!waiter->fence) { fence->retain(); waiter->fence = fence; }
        }
    }
    return kIOReturnSuccess;
}

IOReturn PanfrostSync::update(const uint32_t *handles, uint32_t length, bool signal)
{
    if (!handles || !length || length > 256) { return kIOReturnBadArgument; }
    for (uint32_t i = 0; i < length; i++) {
        if (!find(handles[i])) { return kIOReturnNotFound; }
    }
    PanfrostFence *fence = signal ? PanfrostFence::create(false) : nullptr;
    if (signal && !fence) { return kIOReturnNoMemory; }
    for (uint32_t i = 0; i < length; i++) { replace(handles[i], fence); }
    if (fence) { fence->release(); }
    return kIOReturnSuccess;
}

IOReturn PanfrostSync::transfer(uint32_t source, uint32_t destination)
{
    if (!find(destination)) { return kIOReturnNotFound; }
    PanfrostFence *fence = nullptr;
    IOReturn result = capture(source, fence);
    if (result != kIOReturnSuccess) { return result; }
    result = replace(destination, fence);
    fence->release();
    return result;
}

void PanfrostSync::destroy()
{
    while (objects) { destroy(objects->handle); }
}

IOReturn PanfrostSync::watch(uint32_t handle, Waiter &waiter)
{
    auto *object = find(handle);
    if (!object || waiter.object) { return kIOReturnNotFound; }
    waiter = {object, object->waiters, object->fence};
    if (waiter.fence) { waiter.fence->retain(); }
    object->waiters = &waiter;
    return kIOReturnSuccess;
}

void PanfrostSync::unwatch(Waiter &waiter)
{
    auto *object = static_cast<Object *>(waiter.object);
    if (!object) { return; }
    Waiter **position = &object->waiters;
    while (*position && *position != &waiter) { position = &(*position)->next; }
    if (!*position) { panic("Panfrost: missing synchronization waiter"); }
    *position = waiter.next;
    if (waiter.fence) { waiter.fence->release(); }
    waiter = {};
    if (!object->alive && !object->waiters) { IOFree(object, sizeof(Object)); }
}
