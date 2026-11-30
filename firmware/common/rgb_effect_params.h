#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "cJSON.h"

/* Zero selects a steady color. Validate before replacing the active output. */
static inline bool rgb_effect_period(const cJSON *params, uint32_t *period_ms)
{
    const cJSON *effect = cJSON_GetObjectItemCaseSensitive(params, "effect");
    const cJSON *period = cJSON_GetObjectItemCaseSensitive(params, "period_ms");
    *period_ms = 0;
    if (!effect)
        return period == NULL;
    if (!cJSON_IsString(effect) || strcmp(effect->valuestring, "breathe") ||
        !cJSON_IsNumber(period) || period->valuedouble != period->valueint ||
        period->valueint < 500 || period->valueint > 10000)
        return false;
    *period_ms = (uint32_t)period->valueint;
    return true;
}
