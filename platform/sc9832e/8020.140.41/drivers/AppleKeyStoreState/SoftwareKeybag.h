// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t signature[8];
    uint8_t version[4];
    uint8_t type[4];
    uint8_t uuid[16];
    uint8_t key[32];
} SoftwareKeybag;

#ifdef __cplusplus
static_assert(sizeof(SoftwareKeybag) == 64, "Software keybag wire format");
#else
_Static_assert(sizeof(SoftwareKeybag) == 64, "Software keybag wire format");
#endif

static inline void software_keybag_init(SoftwareKeybag *bag)
{
    const uint8_t signature[] = {'S', 'S', 'K', 'B', 'A', 'G', 0, 0};
    uint8_t *bytes = (uint8_t *)bag;
    for (size_t index = 0; index < sizeof(*bag); index++) bytes[index] = 0;
    for (size_t index = 0; index < sizeof(signature); index++) bag->signature[index] = signature[index];
    bag->version[0] = 1;
    bag->type[0] = 2;
}

static inline int software_keybag_valid(const SoftwareKeybag *bag)
{
    SoftwareKeybag header;
    software_keybag_init(&header);
    const uint8_t *actual = (const uint8_t *)bag;
    const uint8_t *expected = (const uint8_t *)&header;
    for (size_t index = 0; index < offsetof(SoftwareKeybag, uuid); index++) {
        if (actual[index] != expected[index]) return 0;
    }
    return 1;
}

static inline void software_keybag_clear(SoftwareKeybag *bag)
{
    volatile uint8_t *bytes = (volatile uint8_t *)bag;
    for (size_t index = 0; index < sizeof(*bag); index++) bytes[index] = 0;
}
