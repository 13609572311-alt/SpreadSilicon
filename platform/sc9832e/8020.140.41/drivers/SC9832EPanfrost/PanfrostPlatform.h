// SPDX-License-Identifier: GPL-2.0
#ifndef SC9832E_PANFROST_PLATFORM_H
#define SC9832E_PANFROST_PLATFORM_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum panfrost_platform_region {
    PANFROST_PLATFORM_AON,
    PANFROST_PLATFORM_PMU,
    PANFROST_PLATFORM_PLL,
    PANFROST_PLATFORM_GPU_APB
};

struct panfrost_platform_io {
    void *context;
    uint32_t (*read32)(void *, enum panfrost_platform_region, uint32_t);
    void (*write32)(void *, enum panfrost_platform_region, uint32_t, uint32_t);
    bool (*minimum_voltage)(void *, uint32_t microvolts);
    void (*release_voltage)(void *);
    // Obtain exclusive PLL reprogramming permission, accounting for all other consumers.
    bool (*acquire_pll)(void *, uint32_t frequency_hz);
    void (*release_pll)(void *);
    void (*delay_us)(void *, uint32_t);
};

struct panfrost_platform_config {
    uint32_t frequency_hz, voltage_uv, reference_hz;
};

// The owner serializes clock/PMU access; minimum_voltage must arbitrate the shared supply.
bool panfrost_platform_power_on(const struct panfrost_platform_io *, const struct panfrost_platform_config *);
uint32_t panfrost_platform_frequency(const struct panfrost_platform_io *, uint32_t reference_hz);
// Call only after GPU jobs finish, GPU cores power off and interrupts are detached.
void panfrost_platform_power_off(const struct panfrost_platform_io *);

#ifdef __cplusplus
}
#endif
#endif
