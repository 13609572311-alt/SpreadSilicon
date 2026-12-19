// SPDX-License-Identifier: GPL-2.0-only
#include "TrustyIpc.h"
#include <kern/clock.h>
#include <libkern/libkern.h>

namespace {
constexpr UInt32 controlAddress = 53;
constexpr UInt32 localAddress = 1024;
constexpr UInt32 onlineMessage = 1;
constexpr UInt32 offlineMessage = 2;
constexpr UInt32 connectRequest = 3;
constexpr UInt32 connectResponse = 4;
constexpr UInt32 disconnectRequest = 5;
constexpr UInt32 deriveRequest = 2;
constexpr UInt32 deriveVersion = 1;
constexpr char hwkeyPort[] = "com.android.trusty.hwkey";

struct __attribute__((packed)) Frame {
    UInt32 source, destination, reserved;
    UInt16 length, flags;
};
struct __attribute__((packed)) Control { UInt32 type, length; };
struct __attribute__((packed)) Connection {
    UInt32 target, status, remote, maxSize, maxCount;
};
struct __attribute__((packed)) Hwkey {
    UInt32 command, operation, status, version, reserved;
};
static_assert(sizeof(Frame) == 16 && sizeof(Control) == 8 && sizeof(Connection) == 20 && sizeof(Hwkey) == 20,
              "Trusty IPC ABI");
}

bool TrustyIpc::initialize(const Transport &callbacks, size_t maximumFrame)
{
    lock = IOLockAlloc();
    if (!lock) { return false; }
    transport = callbacks;
    maxFrame = maximumFrame;
    return true;
}

void TrustyIpc::destroy()
{
    if (lock) { IOLockFree(lock); lock = nullptr; }
    transport = {};
    maxFrame = 0;
    remote = maxMessage = operation = 0;
    online = connecting = connected = failed = false;
}

IOReturn TrustyIpc::remaining(UInt64 deadline, UInt32 &milliseconds) const
{
    UInt64 now, nanoseconds;
    clock_get_uptime(&now);
    if (now >= deadline) { return kIOReturnTimeout; }
    absolutetime_to_nanoseconds(deadline - now, &nanoseconds);
    UInt64 result = nanoseconds / 1000000 + (nanoseconds % 1000000 != 0);
    milliseconds = result > UINT32_MAX ? UINT32_MAX : static_cast<UInt32>(result);
    return kIOReturnSuccess;
}

IOReturn TrustyIpc::sendFrame(UInt32 source, UInt32 destination, const void *payload, size_t length, UInt64 deadline)
{
    if (sizeof(Frame) + length > maxFrame || length > UINT16_MAX) { return kIOReturnMessageTooLarge; }
    UInt32 timeout;
    IOReturn result = remaining(deadline, timeout);
    if (result != kIOReturnSuccess) { return result; }
    size_t total = sizeof(Frame) + length;
    auto *buffer = static_cast<UInt8 *>(IOMallocZero(total));
    if (!buffer) { return kIOReturnNoMemory; }
    Frame header = {source, destination, 0, static_cast<UInt16>(length), 0};
    memcpy(buffer, &header, sizeof(header));
    if (length) { memcpy(buffer + sizeof(header), payload, length); }
    result = transport.send(transport.context, buffer, total, timeout);
    bzero(buffer, total);
    IOFree(buffer, total);
    return result;
}

IOReturn TrustyIpc::receiveFrame(UInt8 *buffer, size_t &length, UInt64 deadline)
{
    for (;;) {
        UInt32 timeout;
        IOReturn result = remaining(deadline, timeout);
        if (result != kIOReturnSuccess) { return result; }
        length = maxFrame;
        result = transport.receive(transport.context, buffer, &length, timeout);
        if (result != kIOReturnSuccess) { return result; }
        if (length < sizeof(Frame) || length > maxFrame) {
            IOLog("SC9832ETrusty: dropping frame size=%zu max=%zu\n", length, maxFrame);
            continue;
        }
        Frame header;
        memcpy(&header, buffer, sizeof(header));
        if (header.length != length - sizeof(Frame)) {
            IOLog("SC9832ETrusty: dropping frame length=%u actual=%zu\n",
                  static_cast<unsigned int>(header.length), length - sizeof(Frame));
            continue;
        }
        if (header.destination == controlAddress) {
            if (header.length < sizeof(Control)) { continue; }
            Control control;
            memcpy(&control, buffer + sizeof(Frame), sizeof(control));
            if (control.length != header.length - sizeof(Control)) { continue; }
            if (control.type == offlineMessage) {
                if (!online) { continue; }
                online = connecting = connected = false;
                return kIOReturnOffline;
            }
            if (control.type == disconnectRequest) {
                if (control.length != sizeof(UInt32)) { continue; }
                UInt32 target;
                memcpy(&target, buffer + sizeof(Frame) + sizeof(Control), sizeof(target));
                if (target != localAddress || (!connecting && !connected)) { continue; }
                connecting = connected = false;
                return kIOReturnOffline;
            }
            if (control.type == connectResponse) {
                if (control.length != sizeof(Connection)) { continue; }
                Connection response;
                memcpy(&response, buffer + sizeof(Frame) + sizeof(Control), sizeof(response));
                if (response.target != localAddress || !connecting) { continue; }
                return kIOReturnSuccess;
            }
            if (control.type == onlineMessage) { online = true; return kIOReturnSuccess; }
            continue;
        }
        if (header.destination == localAddress && connected) { return kIOReturnSuccess; }
    }
}

IOReturn TrustyIpc::receiveControl(UInt8 *buffer, size_t &length, UInt32 &type, UInt64 deadline)
{
    for (;;) {
        IOReturn result = receiveFrame(buffer, length, deadline);
        if (result != kIOReturnSuccess) { return result; }
        Frame header;
        memcpy(&header, buffer, sizeof(header));
        if (header.destination != controlAddress) { continue; }
        Control message;
        memcpy(&message, buffer + sizeof(Frame), sizeof(message));
        type = message.type;
        return kIOReturnSuccess;
    }
}

IOReturn TrustyIpc::connectHwkey(UInt32 timeoutMilliseconds)
{
    IOLockLock(lock);
    if (failed) { IOLockUnlock(lock); return kIOReturnOffline; }
    if (connected) { IOLockUnlock(lock); return kIOReturnSuccess; }
    UInt64 deadline;
    clock_interval_to_deadline(timeoutMilliseconds, kMillisecondScale, &deadline);
    auto *buffer = static_cast<UInt8 *>(IOMallocZero(maxFrame));
    if (!buffer) { IOLockUnlock(lock); return kIOReturnNoMemory; }
    IOReturn result = kIOReturnSuccess;
    size_t length = 0;
    UInt32 type = 0;
    if (!online) {
        result = receiveControl(buffer, length, type, deadline);
        if (result != kIOReturnSuccess) { IOLog("SC9832ETrusty: IPC online receive failed=0x%x\n", result); }
    }
    if (result == kIOReturnSuccess) {
        struct __attribute__((packed)) { Control header; char name[256]; } request = {};
        request.header = {connectRequest, sizeof(request.name)};
        memcpy(request.name, hwkeyPort, sizeof(hwkeyPort));
        connecting = true;
        result = sendFrame(localAddress, controlAddress, &request, sizeof(request), deadline);
        if (result != kIOReturnSuccess) { IOLog("SC9832ETrusty: IPC connect send failed=0x%x\n", result); }
    }
    if (result == kIOReturnSuccess) {
        do {
            result = receiveControl(buffer, length, type, deadline);
        } while (result == kIOReturnSuccess && type == onlineMessage);
        if (result != kIOReturnSuccess) { IOLog("SC9832ETrusty: IPC connect receive failed=0x%x\n", result); }
        if (result == kIOReturnSuccess) {
            Connection response;
            memcpy(&response, buffer + sizeof(Frame) + sizeof(Control), sizeof(response));
            if (response.status) { result = kIOReturnNotOpen; }
            else { remote = response.remote; maxMessage = response.maxSize; connected = true; }
        }
    }
    connecting = false;
    if (result != kIOReturnSuccess) { failed = true; }
    bzero(buffer, maxFrame);
    IOFree(buffer, maxFrame);
    IOLockUnlock(lock);
    return result;
}

IOReturn TrustyIpc::deriveHwkey(const void *input, void *output, size_t length, UInt32 timeoutMilliseconds)
{
    IOLockLock(lock);
    if (!connected || failed) { IOLockUnlock(lock); return kIOReturnNotReady; }
    if (sizeof(Hwkey) + length > maxMessage || sizeof(Frame) + sizeof(Hwkey) + length > maxFrame) {
        IOLockUnlock(lock); return kIOReturnMessageTooLarge;
    }
    UInt64 deadline;
    clock_interval_to_deadline(timeoutMilliseconds, kMillisecondScale, &deadline);
    auto *buffer = static_cast<UInt8 *>(IOMallocZero(maxFrame));
    if (!buffer) { IOLockUnlock(lock); return kIOReturnNoMemory; }
    UInt32 id = ++operation;
    if (!id) { id = ++operation; }
    Hwkey request = {deriveRequest, id, 0, deriveVersion, 0};
    memcpy(buffer, &request, sizeof(request));
    memcpy(buffer + sizeof(request), input, length);
    IOReturn result = sendFrame(localAddress, remote, buffer, sizeof(request) + length, deadline);
    size_t received = 0;
    if (result == kIOReturnSuccess) {
        for (;;) {
            result = receiveFrame(buffer, received, deadline);
            if (result != kIOReturnSuccess) { break; }
            Frame frame;
            memcpy(&frame, buffer, sizeof(frame));
            if (frame.destination == localAddress) { break; }
        }
    }
    if (result == kIOReturnSuccess) {
        if (received != sizeof(Frame) + sizeof(Hwkey) + length) {
            IOLog("SC9832ETrusty: invalid hwkey response size=%zu expected=%zu\n",
                  received, sizeof(Frame) + sizeof(Hwkey) + length);
            result = kIOReturnBadMessageID;
        }
        else {
            Hwkey response;
            memcpy(&response, buffer + sizeof(Frame), sizeof(response));
            if (response.command != (deriveRequest | 1) || response.operation != id ||
                response.status || response.version != deriveVersion) {
                IOLog("SC9832ETrusty: invalid hwkey response status=%u\n",
                      static_cast<unsigned int>(response.status));
                result = kIOReturnError;
            }
            else { memcpy(output, buffer + sizeof(Frame) + sizeof(Hwkey), length); }
        }
    }
    if (result != kIOReturnSuccess) { failed = true; connected = false; }
    bzero(buffer, maxFrame);
    IOFree(buffer, maxFrame);
    IOLockUnlock(lock);
    return result;
}
