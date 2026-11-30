#pragma once

#include <stdint.h>

/* Leave enough PWM steps above the visible floor at normal board brightness. */
enum { RGB_BREATHE_FLOOR = 2, RGB_BREATHE_PEAK = 8 };
static inline uint8_t rgb_breathe_channel(uint8_t peak, uint32_t elapsed_ms, uint32_t period_ms)
{
    if (!period_ms || !peak)
        return peak;
    uint32_t phase = elapsed_ms % period_ms;
    uint32_t floor = (peak * RGB_BREATHE_FLOOR + RGB_BREATHE_PEAK - 1u) / RGB_BREATHE_PEAK;
    uint32_t rise = peak - floor;
    uint32_t steps = 2u * rise;
    uint32_t step = phase * steps / period_ms;
    return floor + (step <= rise ? step : steps - step);
}
