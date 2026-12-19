// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <IOKit/IOLib.h>

class TrustyIpc {
public:
    struct Transport {
        void *context;
        // Callbacks must finish using caller buffers before returning, including on error or timeout.
        IOReturn (*send)(void *, const void *, size_t, UInt32);
        IOReturn (*receive)(void *, void *, size_t *, UInt32);
    };

    bool initialize(const Transport &transport, size_t maximumFrame);
    void destroy();
    IOReturn connectHwkey(UInt32 timeoutMilliseconds);
    IOReturn deriveHwkey(const void *input, void *output, size_t length, UInt32 timeoutMilliseconds);

private:
    IOReturn sendFrame(UInt32 source, UInt32 destination, const void *payload, size_t length, UInt64 deadline);
    IOReturn receiveFrame(UInt8 *buffer, size_t &length, UInt64 deadline);
    IOReturn receiveControl(UInt8 *buffer, size_t &length, UInt32 &type, UInt64 deadline);
    IOReturn remaining(UInt64 deadline, UInt32 &milliseconds) const;
    Transport transport = {};
    IOLock *lock = nullptr;
    size_t maxFrame = 0;
    UInt32 remote = 0, maxMessage = 0, operation = 0;
    bool online = false, connecting = false, connected = false, failed = false;
};
