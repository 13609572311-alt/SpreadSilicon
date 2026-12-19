// SPDX-License-Identifier: GPL-2.0
#ifndef SC9832E_PANFROST_MEMORY_H
#define SC9832E_PANFROST_MEMORY_H

#include "PanfrostPageTable.h"

// Keep this context alive until all page tables using its allocator have been destroyed.
struct PanfrostMemory {
    uint64_t physicalMask;
    bool initialize(unsigned physicalBits, panfrost_page_allocator &allocator);
};
#endif
