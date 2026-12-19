// SPDX-License-Identifier: GPL-2.0
#include "PanfrostPlatform.h"

#define AON_GPU_GATE UINT32_C(0x08000000)
#define AON_ENABLE UINT32_C(0x0000)
#define AON_SET UINT32_C(0x1000)
#define AON_CLEAR UINT32_C(0x2000)
#define PMU_GPU_POWER UINT32_C(0x20)
#define PMU_GPU_SHUTDOWN UINT32_C(0x02000000)
#define PMU_GPLL_GATE UINT32_C(0xa8)
#define PLL_CONTROL UINT32_C(0x2c)
#define PLL_FRACTION UINT32_C(0x30)
#define PLL_DIVIDER UINT32_C(0x34)
#define PLL_FRACTIONAL UINT32_C(2)
#define PLL_SIGMA_DELTA UINT32_C(8)
#define PLL_BIAS_MASK UINT32_C(0x180)
#define PLL_FRACTION_MASK UINT32_C(0x7fffff)
#define GPU_CLOCK UINT32_C(4)
#define GPU_CLOCK_MASK UINT32_C(0x77)
#define GPU_CLOCK_GPLL UINT32_C(4)
#define GPU_QOS UINT32_C(0x14)
#define GPU_QOS_MASK UINT32_C(0xff00)
#define GPU_QOS_VALUE UINT32_C(0x6600)

uint32_t panfrost_platform_frequency(const struct panfrost_platform_io *io, uint32_t reference_hz)
{
    if (!io || !io->read32 || !reference_hz) { return 0; }
    uint32_t mux = io->read32(io->context, PANFROST_PLATFORM_GPU_APB, GPU_CLOCK);
    if ((mux & 7) != GPU_CLOCK_GPLL) { return 0; }
    uint32_t control = io->read32(io->context, PANFROST_PLATFORM_PLL, PLL_CONTROL);
    uint32_t fraction = io->read32(io->context, PANFROST_PLATFORM_PLL, PLL_FRACTION);
    uint64_t rate;
    if (control & PLL_FRACTIONAL) {
        uint64_t coefficient = ((uint64_t)((fraction >> 23) & 0x3f) << 23);
        if (control & PLL_SIGMA_DELTA) { coefficient |= fraction & PLL_FRACTION_MASK; }
        rate = (coefficient * reference_hz + (UINT64_C(1) << 22)) >> 23;
    } else {
        rate = ((control >> 9) & 0x7ff) * (uint64_t)reference_hz;
    }
    if (io->read32(io->context, PANFROST_PLATFORM_PLL, PLL_DIVIDER) & 1) { rate /= 2; }
    rate /= ((mux >> 4) & 7) + 1;
    return rate <= UINT32_MAX ? (uint32_t)rate : 0;
}

bool panfrost_platform_power_on(const struct panfrost_platform_io *io,
                                 const struct panfrost_platform_config *config)
{
    if (!io || !io->read32 || !io->write32 || !io->minimum_voltage || !io->delay_us ||
        !io->acquire_pll || !io->release_pll || !io->release_voltage || !config ||
        config->reference_hz != 26000000 || config->frequency_hz != 680000000 || config->voltage_uv < 950000) {
        return false;
    }
    if (!io->minimum_voltage(io->context, config->voltage_uv)) { return false; }
    if (!io->acquire_pll(io->context, config->frequency_hz)) {
        io->release_voltage(io->context);
        return false;
    }
    // Isolate the GPU clock while changing its PLL, without changing shared AON gate bits.
    bool enabled = (io->read32(io->context, PANFROST_PLATFORM_AON, AON_ENABLE) & AON_GPU_GATE) != 0;
    io->write32(io->context, PANFROST_PLATFORM_AON, AON_CLEAR + AON_ENABLE, AON_GPU_GATE);
    uint32_t gate = io->read32(io->context, PANFROST_PLATFORM_PMU, PMU_GPLL_GATE);
    uint32_t saved_control = io->read32(io->context, PANFROST_PLATFORM_PLL, PLL_CONTROL);
    uint32_t saved_fraction = io->read32(io->context, PANFROST_PLATFORM_PLL, PLL_FRACTION);
    uint32_t saved_divider = io->read32(io->context, PANFROST_PLATFORM_PLL, PLL_DIVIDER);
    io->write32(io->context, PANFROST_PLATFORM_PMU, AON_SET + PMU_GPLL_GATE, 1);
    io->delay_us(io->context, 240);
    uint32_t divider = io->read32(io->context, PANFROST_PLATFORM_PLL, PLL_DIVIDER);
    io->write32(io->context, PANFROST_PLATFORM_PLL, PLL_DIVIDER, divider & ~UINT32_C(1));
    uint64_t multiplier = ((uint64_t)config->frequency_hz << 23) + config->reference_hz / 2;
    multiplier /= config->reference_hz;
    uint32_t fraction = io->read32(io->context, PANFROST_PLATFORM_PLL, PLL_FRACTION);
    fraction = (fraction & ~UINT32_C(0x1fffffff)) | (uint32_t)multiplier;
    io->write32(io->context, PANFROST_PLATFORM_PLL, PLL_FRACTION, fraction);
    uint32_t control = io->read32(io->context, PANFROST_PLATFORM_PLL, PLL_CONTROL);
    control &= ~PLL_BIAS_MASK;
    control |= PLL_FRACTIONAL | PLL_SIGMA_DELTA;
    io->write32(io->context, PANFROST_PLATFORM_PLL, PLL_CONTROL, control);
    io->delay_us(io->context, 240);
    uint32_t power = io->read32(io->context, PANFROST_PLATFORM_PMU, PMU_GPU_POWER);
    io->write32(io->context, PANFROST_PLATFORM_PMU, PMU_GPU_POWER, power & ~PMU_GPU_SHUTDOWN);
    io->delay_us(io->context, 300);
    io->write32(io->context, PANFROST_PLATFORM_AON, AON_SET + AON_ENABLE, AON_GPU_GATE);
    io->delay_us(io->context, 300);
    uint32_t mux = io->read32(io->context, PANFROST_PLATFORM_GPU_APB, GPU_CLOCK);
    io->write32(io->context, PANFROST_PLATFORM_GPU_APB, GPU_CLOCK, (mux & ~GPU_CLOCK_MASK) | GPU_CLOCK_GPLL);
    uint32_t frequency = panfrost_platform_frequency(io, config->reference_hz);
    uint32_t difference = frequency > config->frequency_hz ? frequency - config->frequency_hz : config->frequency_hz - frequency;
    if (difference > config->reference_hz / (UINT32_C(1) << 22)) {
        io->write32(io->context, PANFROST_PLATFORM_GPU_APB, GPU_CLOCK, mux);
        io->write32(io->context, PANFROST_PLATFORM_AON, AON_CLEAR + AON_ENABLE, AON_GPU_GATE);
        io->write32(io->context, PANFROST_PLATFORM_PMU, PMU_GPU_POWER, power);
        io->write32(io->context, PANFROST_PLATFORM_PLL, PLL_CONTROL, saved_control);
        io->write32(io->context, PANFROST_PLATFORM_PLL, PLL_FRACTION, saved_fraction);
        io->write32(io->context, PANFROST_PLATFORM_PLL, PLL_DIVIDER, saved_divider);
        io->delay_us(io->context, 240);
        if (!(gate & 1)) { io->write32(io->context, PANFROST_PLATFORM_PMU, AON_CLEAR + PMU_GPLL_GATE, 1); }
        if (enabled) { io->write32(io->context, PANFROST_PLATFORM_AON, AON_SET + AON_ENABLE, AON_GPU_GATE); }
        io->release_pll(io->context);
        io->release_voltage(io->context);
        return false;
    }
    uint32_t qos = io->read32(io->context, PANFROST_PLATFORM_GPU_APB, GPU_QOS);
    io->write32(io->context, PANFROST_PLATFORM_GPU_APB, GPU_QOS, (qos & ~GPU_QOS_MASK) | GPU_QOS_VALUE);
    return true;
}

void panfrost_platform_power_off(const struct panfrost_platform_io *io)
{
    if (!io || !io->read32 || !io->write32 || !io->release_pll || !io->release_voltage) { return; }
    io->write32(io->context, PANFROST_PLATFORM_AON, AON_CLEAR + AON_ENABLE, AON_GPU_GATE);
    uint32_t power = io->read32(io->context, PANFROST_PLATFORM_PMU, PMU_GPU_POWER);
    io->write32(io->context, PANFROST_PLATFORM_PMU, PMU_GPU_POWER, power | PMU_GPU_SHUTDOWN);
    io->release_pll(io->context);
    io->release_voltage(io->context);
    // GPLL and the shared supply remain owned by their other consumers.
}
