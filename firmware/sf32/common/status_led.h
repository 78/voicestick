#pragma once

#include "../../common/rgb_breathe.h"

#include <rtthread.h>
#include <rtdevice.h>
#include <board.h>
#include "drivers/rt_drv_pwm.h"

enum led_scene {
    LED_OFF, LED_PAIRING, LED_READY, LED_RECORDING, LED_THINKING,
    LED_UPDATE, LED_REBOOT, LED_ERROR, LED_LOW_BATTERY, LED_FACTORY_PASS, LED_BOOT, LED_HOST, LED_DFU_WAIT,
    LED_CONNECTED
};

enum { LED_BOOT_MS = 100, LED_CONNECTED_MS = 300, LED_PAIR_ON_MS = 80, LED_PAIR_PERIOD_MS = 1600 };

struct status_led {
    rt_device_t device;
    enum led_scene scene;
    rt_tick_t started;
    uint32_t shown;
    uint32_t host_rgb;
    uint32_t host_period_ms;
};

/* Map a full-range RGB color to the status LED's per-channel peak. */
static inline uint32_t status_led_scale_rgb(uint32_t rgb)
{
    uint32_t r = (((rgb >> 16) & 255) * RGB_LED_PEAK + 127) / 255;
    uint32_t g = (((rgb >> 8) & 255) * RGB_LED_PEAK + 127) / 255;
    uint32_t b = ((rgb & 255) * RGB_LED_PEAK + 127) / 255;
    return (r << 16) | (g << 8) | b;
}

static inline uint32_t status_led_color(enum led_scene scene, uint32_t ms)
{
    switch (scene) {
    case LED_BOOT:         return ms < LED_BOOT_MS ? status_led_scale_rgb(0xFFFFFF) : 0;
    case LED_CONNECTED:    return ms < LED_CONNECTED_MS ? status_led_scale_rgb(0x00FF00) : 0;
    case LED_PAIRING:      return ms % LED_PAIR_PERIOD_MS < LED_PAIR_ON_MS ? status_led_scale_rgb(0x0000FF) : 0;
    case LED_READY:        return 0;
    case LED_RECORDING:    return status_led_scale_rgb(0xFF0000);
    case LED_THINKING:     return ms % 1000 < 500 ? status_led_scale_rgb(0x8000FF) : 0;
    case LED_DFU_WAIT: {
        uint32_t phase = ms % 2000;
        return phase < 80 || (phase >= 200 && phase < 280) ? status_led_scale_rgb(0x00FF00) : 0;
    }
    case LED_UPDATE:       return ms % 500 < 250 ? status_led_scale_rgb(0x00FF00) : 0;
    case LED_REBOOT:       return status_led_scale_rgb(0xFFFFFF);
    case LED_ERROR:        return ms >= 3000 || ms % 300 < 150 ? status_led_scale_rgb(0xFF0000) : 0;
    case LED_LOW_BATTERY:  return status_led_scale_rgb(0xFF5000);
    case LED_FACTORY_PASS: return 0x000300;
    default:               return 0;
    }
}

static inline void status_led_render(struct status_led *led, enum led_scene scene, rt_tick_t now)
{
    if (!led->device)
        return;
    if (scene != led->scene) {
        led->scene = scene;
        led->started = now;
    }
    rt_tick_t elapsed = now - led->started;
    uint32_t ms = (uint64_t)elapsed * 1000 / RT_TICK_PER_SECOND;
    uint32_t color = scene == LED_HOST ? led->host_rgb : status_led_color(scene, ms);
    if (scene == LED_HOST && led->host_period_ms) {
        uint32_t r = rgb_breathe_channel(color >> 16, ms, led->host_period_ms);
        uint32_t g = rgb_breathe_channel(color >> 8, ms, led->host_period_ms);
        uint32_t b = rgb_breathe_channel(color, ms, led->host_period_ms);
        color = (r << 16) | (g << 8) | b;
    }
    if (led->shown == color)
        return;
    struct rt_rgbled_configuration config = {.color_rgb = color};
    if (rt_device_control(led->device, PWM_CMD_SET_COLOR, &config) == RT_EOK)
        led->shown = color;
}

static inline void status_led_init(struct status_led *led)
{
    HAL_PIN_Set(PAD_PA32, GPTIM2_CH1, PIN_NOPULL, 1);
    led->device = rt_device_find("rgbled");
    led->shown = UINT32_MAX;
    status_led_render(led, LED_OFF, rt_tick_get());
}
