// SPDX-License-Identifier: MIT
#pragma once
#import <Metal/Metal.h>

static id BGMTLNewEvent(id device, BOOL shared, MTLSharedEventHandle *handle);
static BOOL BGMTLEventCompatible(id event, id device);
static void BGMTLEventSignal(id event, uint64_t value);
static void BGMTLEventWait(id event, uint64_t value);
