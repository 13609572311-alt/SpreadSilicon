// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The block provider performs one AES encryption or decryption for RFC 3394.
static inline int software_key_wrap(int wrapping, const uint8_t *input, size_t input_size,
                                   uint8_t *output, void *context,
                                   int (*crypt_block)(void *, const uint8_t *, uint8_t *))
{
    if (!input || !output || !crypt_block || input_size % 8 ||
        input_size < (wrapping ? 16U : 24U) || input_size > (wrapping ? 64U : 72U)) return -1;
    size_t blocks = input_size / 8 - (wrapping ? 0 : 1);
    size_t output_size = wrapping ? input_size + 8 : input_size - 8;
    uint8_t accumulator[8], block[16];
    if (wrapping) {
        memset(accumulator, 0xa6, sizeof(accumulator));
        memmove(output + 8, input, input_size);
    } else {
        memcpy(accumulator, input, sizeof(accumulator));
        memmove(output, input + 8, output_size);
    }
    int result = 0;
    for (size_t round = 0; round < 6 && !result; round++) {
        for (size_t index = 0; index < blocks && !result; index++) {
            size_t position = wrapping ? index : blocks - 1 - index;
            uint64_t counter = (wrapping ? round : 5 - round) * blocks + position + 1;
            uint8_t *part = output + position * 8 + (wrapping ? 8 : 0);
            memcpy(block, accumulator, sizeof(accumulator));
            memcpy(block + 8, part, 8);
            if (!wrapping) {
                for (size_t byte = 0; byte < 8; byte++) block[byte] ^= (uint8_t)(counter >> (56 - byte * 8));
            }
            result = crypt_block(context, block, block);
            if (!result) {
                memcpy(accumulator, block, sizeof(accumulator));
                if (wrapping) {
                    for (size_t byte = 0; byte < 8; byte++) accumulator[byte] ^= (uint8_t)(counter >> (56 - byte * 8));
                }
                memcpy(part, block + 8, 8);
            }
        }
    }
    if (!result && !wrapping) {
        uint8_t difference = 0;
        for (size_t byte = 0; byte < 8; byte++) difference |= accumulator[byte] ^ 0xa6;
        if (difference) result = -1;
    }
    if (!result && wrapping) memcpy(output, accumulator, sizeof(accumulator));
    if (result) {
        volatile uint8_t *clear = output;
        for (size_t byte = 0; byte < output_size; byte++) clear[byte] = 0;
    }
    volatile uint8_t *clear_accumulator = accumulator;
    volatile uint8_t *clear_block = block;
    for (size_t byte = 0; byte < sizeof(accumulator); byte++) clear_accumulator[byte] = 0;
    for (size_t byte = 0; byte < sizeof(block); byte++) clear_block[byte] = 0;
    return result;
}
