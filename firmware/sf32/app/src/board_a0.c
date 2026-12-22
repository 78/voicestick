#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <rtthread.h>
#include <rtdevice.h>
#include <board.h>
#include "drv_io.h"
#include "bf0_pm.h"
#include "status_led.h"
#include "board_a0.h"
#include "board_haptic.h"
#include "board_sensor.h"
#include "board_power.h"
#include "recorder.h"
#include "voice_ble.h"
#include "voice_rpc.h"
#include "voice_audio.h"
#include "voice_ota.h"

struct button
{
    const char *name;
    rt_base_t pin;
    bool active_high;
    bool sample;
    bool pressed;
    rt_tick_t changed_at;
};

static struct button buttons[] = {
    {.name = "primary", .pin = 43},
    {.name = "cancel", .pin = 34, .active_high = true},
    {.name = "previous", .pin = 42},
    {.name = "next", .pin = 41},
};

static struct status_led led;
static uint32_t buttons_mask;
static bool pair_hold_sent;
static struct rt_event work;
static bool wake_pins_configured, wake_pins_ready;
static uint32_t fast_waits, idle_waits, last_wait_ms;
static uint32_t idle_timeouts, idle_events, idle_errors;
static volatile uint32_t pin_interrupts[5], protocol_wakes;
static enum led_scene display_scene = LED_READY;
static bool was_ble_ready;
static volatile rt_tick_t factory_started;
static volatile bool factory_light;

void board_signal_work(void)
{
    ++protocol_wakes;
    rt_event_send(&work, 1);
}

static void pin_changed(void *arg)
{
    ++pin_interrupts[(uintptr_t)arg];
    rt_event_send(&work, 1);
}

static bool enable_pin_wake(rt_base_t pin, unsigned slot)
{
    if (pin == 41 || pin == 42)
    {
        /* Both side keys share pads with the I2C board probe. The GPIO1
         * edge detector can fire repeatedly in DEEP with either key up.
         * Use the always-on falling edge for a press and poll for release. */
        int channel = HAL_HPAON_QueryWakeupPin(hwp_gpio1, pin);
        if (pin == 41)
            HAL_PIN_Set(PAD_PA41, GPIO_A41, PIN_PULLUP, 1);
        else
            HAL_PIN_Set(PAD_PA42, GPIO_A42, PIN_PULLUP, 1);
        rt_pin_mode(pin, PIN_MODE_INPUT_PULLUP);
        return channel >= 0 &&
               rt_pin_attach_irq(pin, PIN_IRQ_MODE_FALLING, pin_changed, (void *)(uintptr_t)slot) == RT_EOK &&
               pm_enable_pin_wakeup(channel, AON_PIN_MODE_NEG_EDGE) == RT_EOK;
    }
    return rt_pin_attach_irq(pin, PIN_IRQ_MODE_RISING_FALLING, pin_changed, (void *)(uintptr_t)slot) == RT_EOK &&
           rt_pin_irq_enable(pin, PIN_IRQ_ENABLE) == RT_EOK;
}

void board_factory_pass(void)
{
    rt_enter_critical();
    factory_started = rt_tick_get();
    factory_light = true;
    rt_exit_critical();
    board_signal_work();
}

bool board_has_display(void)
{
    return led.device != RT_NULL;
}

uint32_t board_led_color(void)
{
    return led.shown;
}

void board_display_rgb(uint32_t rgb, uint32_t period_ms)
{
    uint32_t color = status_led_scale_rgb(rgb);
    if (led.scene == LED_HOST && (led.host_period_ms != period_ms || led.host_rgb != color))
        led.started = rt_tick_get();
    led.host_period_ms = period_ms;
    led.host_rgb = color;
    display_scene = LED_HOST;
    board_signal_work();
}

bool board_display_scene(const char *scene, const char *text)
{
    if (strcmp(scene, "idle") == 0)
        display_scene = LED_READY;
    else if (strcmp(scene, "recording") == 0)
        display_scene = LED_RECORDING;
    else if (strcmp(scene, "busy") == 0)
        display_scene = text && text[0] ? LED_OFF : LED_THINKING;
    else if (strcmp(scene, "error") == 0)
        display_scene = LED_ERROR;
    else
        return false;
    if (!strcmp(scene, "idle") || !strcmp(scene, "error"))
        voice_ble_wake_window(VOICE_WAKE_OFF);
    return true;
}

bool board_random_words(uint32_t *words, unsigned count)
{
    RNG_HandleTypeDef rng = {.Instance = TRNG};
    if (HAL_RNG_Init(&rng) != HAL_OK)
        return false;
    bool valid = true;
    for (unsigned i = 0; valid && i < count; ++i)
    {
        uint32_t seed;
        valid = HAL_RNG_Generate(&rng, &seed, 1) == HAL_OK &&
                HAL_RNG_Generate(&rng, &words[i], 0) == HAL_OK;
    }
    HAL_RNG_DeInit(&rng);
    return valid;
}

static void render_board_led(enum led_scene scene, rt_tick_t now)
{
    if (!board_is_a3())
    {
        status_led_render(&led, scene, now);
        return;
    }
    static bool holding;
    if (!led.device)
        return;
    /* Keep the supply through dark frames of a blink or breathing effect. */
    bool active = scene != LED_OFF && scene != LED_READY &&
                  (scene != LED_HOST || led.host_rgb != 0);
    if (active && !holding)
    {
        board_set_led_power(true);
        holding = true;
        rt_thread_mdelay(1);
        /* A power cycle clears the pixel even if the requested color is unchanged. */
        led.shown = UINT32_MAX;
    }
    status_led_render(&led, scene, now);
    if (!active && holding && led.shown == 0)
    {
        /* The synchronous PWM driver has finished sending black. */
        board_set_led_power(false);
        holding = false;
    }
}

void board_a0_init(void)
{
    /* Seed ordinary rand() users before starting application services. */
    uint32_t seed;
    if (board_random_words(&seed, 1))
        srand(seed);
    else
        rt_kprintf("VoiceStick random seed unavailable\n");

    rt_event_init(&work, "vs_work", RT_IPC_FLAG_FIFO);
    /* Older installed bootloaders may hand off with MPI1 and PSRAM powered.
     * Only MPI2 (NOR flash) is used by the application. */
    HAL_RCC_DisableModule(RCC_MOD_MPI1);
    for (int pad = PAD_SA00; pad <= PAD_SA12; ++pad)
        HAL_PIN_Set_Analog(pad, 1);
    HAL_PMU_ConfigPeriLdo(PMU_PERI_LDO_1V8, false, false);
    HAL_PMU_ConfigPeriLdo(PMU_PERI_LDO3_3V3, true, true);
    HAL_PIN_Set(PAD_PA43, GPIO_A43, PIN_PULLUP, 1);
    HAL_PIN_Set(PAD_PA42, GPIO_A42, PIN_PULLUP, 1);
    HAL_PIN_Set(PAD_PA41, GPIO_A41, PIN_PULLUP, 1);
    HAL_PIN_Set(PAD_PA34, GPIO_A34, PIN_NOPULL, 1);
    for (unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i)
        rt_pin_mode(buttons[i].pin, buttons[i].active_high ? PIN_MODE_INPUT : PIN_MODE_INPUT_PULLUP);

    rt_thread_mdelay(3);
    board_probe();
    board_power_init();
    board_haptic_init();
    recorder_clock_idle();
    status_led_init(&led);
    if (!led.device)
        rt_kprintf("SF32 rgbled unavailable\n");
    else
        render_board_led(LED_BOOT, rt_tick_get());
}

unsigned board_button_count(void)
{
    return board_revision() == BOARD_A0 ? sizeof(buttons) / sizeof(buttons[0]) : 2;
}

void board_a0_poll(void)
{
    board_refresh_peripheral_power();
    if (!wake_pins_configured && board_revision() != BOARD_PENDING)
    {
        /* Both USB edges and the two common buttons wake either assembly. */
        wake_pins_configured = true;
        wake_pins_ready = enable_pin_wake(44, 4);
        for (unsigned i = 0; i < board_button_count(); ++i)
            if (!enable_pin_wake(buttons[i].pin, i))
                wake_pins_ready = false;
    }
    rt_tick_t now = rt_tick_get();
    for (unsigned i = 0; i < board_button_count(); ++i)
    {
        struct button *button = &buttons[i];
        bool pressed = (rt_pin_read(button->pin) == PIN_HIGH) == button->active_high;
        if (button->sample != pressed)
        {
            button->sample = pressed;
            button->changed_at = now;
        }
        if (button->pressed != pressed && (rt_tick_t)(now - button->changed_at) >= rt_tick_from_millisecond(30))
        {
            button->pressed = pressed;
            if (pressed)
                buttons_mask |= 1u << i;
            else
                buttons_mask &= ~(1u << i);
            if (!pressed && button->pin == 43)
                board_imu_retry_on_release();
            if (!pressed && !voice_audio_busy() && !voice_rpc_imu_active())
                voice_ble_wake_window(VOICE_WAKE_BUTTON);
            voice_rpc_buttons(buttons_mask);
            if (button->pin == 43 && pressed)
                voice_ble_pair();
            rt_kprintf("SF32 button %s %s\n", button->name, pressed ? "down" : "up");
        }
    }
    struct button *secondary = &buttons[1];
    if (!secondary->pressed)
        pair_hold_sent = false;
    else if (!pair_hold_sent && now - secondary->changed_at >= 3 * RT_TICK_PER_SECOND)
    {
        pair_hold_sent = true;
        voice_ble_pair_button();
    }
    rt_enter_critical();
    now = rt_tick_get();
    if (factory_light && now - factory_started >= 2 * RT_TICK_PER_SECOND)
        factory_light = false;
    bool factory_pass = factory_light;
    rt_exit_critical();
    bool ready = voice_ble_ready();
    bool show_connected = ready && (!was_ble_ready ||
        (led.scene == LED_CONNECTED && now - led.started < rt_tick_from_millisecond(LED_CONNECTED_MS)));
    was_ble_ready = ready;
    enum led_scene scene = LED_OFF;
    if (voice_ota_committed())
        scene = LED_REBOOT;
    else if (voice_ota_active())
        scene = LED_UPDATE;
    else if (factory_pass)
        scene = LED_FACTORY_PASS;
    else if (voice_audio_feedback() && display_scene != LED_HOST)
        scene = LED_RECORDING;
    else if (led.scene == LED_BOOT && now - led.started < rt_tick_from_millisecond(LED_BOOT_MS))
        scene = LED_BOOT;
    else if (voice_ble_pairing())
        scene = LED_PAIRING;
    else if (ready)
    {
        scene = display_scene;
        if (show_connected && (scene == LED_READY || (scene == LED_HOST && !led.host_rgb)))
            scene = LED_CONNECTED;
    }
    render_board_led(scene, now);
}

static unsigned board_poll_interval(void)
{
    if (voice_rpc_imu_active() || voice_ota_active())
        return 2;
    if (!wake_pins_ready || (!voice_ble_connected() && !voice_ble_advertising_idle()) || buttons_mask || voice_audio_busy() ||
        (voice_ble_connected() && voice_rpc_pending()))
        return 10;
    if (led.scene == LED_HOST && led.host_period_ms)
        return 40;
    if (factory_light || led.scene == LED_THINKING ||
        (led.scene == LED_ERROR && rt_tick_get() - led.started < 3 * RT_TICK_PER_SECOND))
        return 10;
    for (unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i)
        if (buttons[i].sample != buttons[i].pressed)
            return 10;
    return 0; /* Idle: wait for an event or a real deadline. */
}

void board_wait_for_work(void)
{
    unsigned ms = board_poll_interval();
    bool usb = board_usb_powered();
    rt_int32_t timeout = rt_tick_from_millisecond(ms);
    if (!ms)
    {
        timeout = voice_ble_setup_wait();
        rt_int32_t nop_wait = voice_ble_window_wait();
        if (nop_wait != RT_WAITING_FOREVER && (timeout == RT_WAITING_FOREVER || nop_wait < timeout))
            timeout = nop_wait;
        if (led.scene == LED_BOOT || led.scene == LED_CONNECTED || led.scene == LED_PAIRING)
        {
            rt_tick_t elapsed = rt_tick_get() - led.started;
            rt_int32_t remaining;
            if (led.scene == LED_BOOT)
                remaining = (rt_int32_t)rt_tick_from_millisecond(LED_BOOT_MS) - (rt_int32_t)elapsed;
            else if (led.scene == LED_CONNECTED)
                remaining = (rt_int32_t)rt_tick_from_millisecond(LED_CONNECTED_MS) - (rt_int32_t)elapsed;
            else
            {
                rt_tick_t period = rt_tick_from_millisecond(LED_PAIR_PERIOD_MS);
                rt_tick_t phase = elapsed % period;
                rt_tick_t on = rt_tick_from_millisecond(LED_PAIR_ON_MS);
                /* If an edge passed since render, service it on the next tick. */
                bool lit = phase < on;
                remaining = lit != (led.shown != 0) ? 1 : (lit ? on : period) - phase;
            }
            if (remaining < 1)
                remaining = 1;
            if (timeout == RT_WAITING_FOREVER || remaining < timeout)
                timeout = remaining;
        }
        if (!usb)
            ++idle_waits;
    }
    else if (!usb)
        ++fast_waits;
    int32_t retry = board_imu_retry_ticks();
    if (retry != RT_WAITING_FOREVER && (timeout == RT_WAITING_FOREVER || retry < timeout))
        timeout = retry;
    last_wait_ms = timeout == RT_WAITING_FOREVER ? UINT32_MAX :
                   (uint64_t)timeout * 1000 / RT_TICK_PER_SECOND;
    rt_uint32_t received;
    rt_err_t result = rt_event_recv(&work, 1, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR, timeout, &received);
    if (!ms)
    {
        if (result == -RT_ETIMEOUT)
            ++idle_timeouts;
        else if (result == RT_EOK)
            ++idle_events;
        else
            ++idle_errors;
    }
}

void board_battery_wait_counts(uint32_t counts[13])
{
    counts[2] = last_wait_ms;
    counts[3] = buttons_mask | (wake_pins_ready << 4) | (led.scene << 8);
    counts[0] = fast_waits;
    counts[1] = idle_waits;
    counts[4] = idle_timeouts;
    counts[5] = idle_events;
    counts[6] = idle_errors;
    counts[7] = protocol_wakes;
    for (unsigned i = 0; i < 5; ++i)
        counts[8 + i] = pin_interrupts[i];
}
