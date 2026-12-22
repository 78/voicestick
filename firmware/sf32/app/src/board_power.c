#include <rtthread.h>
#include <rtdevice.h>
#include <board.h>
#include <drivers/pm.h>
#include "board_power.h"
#include "board_a0.h"
#include "board_sensor.h"

static struct battery_state latest;
static struct rt_event power_change;

void board_power_usb_changed(void)
{
    rt_event_send(&power_change, 1);
}
static volatile unsigned low_readings;
static volatile rt_tick_t deep_ticks;

static void sleep_notify(uint8_t event, uint8_t mode, void *ctx)
{
    static rt_tick_t start;
    if (mode != PM_SLEEP_MODE_DEEP)
        return;
    if (event == RT_PM_ENTER_SLEEP)
        start = rt_tick_get();
    else if (event == RT_PM_EXIT_SLEEP)
        deep_ticks += rt_tick_get() - start;
}

uint32_t board_deep_sleep_ticks(void)
{
    return deep_ticks;
}

/* Resting single-cell LiPo curve used by VoiceStick C3. Voltages in millivolts. */
static unsigned capacity(unsigned mv)
{
    static const struct { uint16_t mv; uint8_t percent; } points[] = {
        {3500, 0}, {3600, 8}, {3680, 20}, {3740, 35}, {3800, 50},
        {3870, 62}, {3950, 75}, {4050, 88}, {4150, 100},
    };
    if (mv <= points[0].mv)
        return 0;
    for (unsigned i = 1; i < sizeof(points) / sizeof(points[0]); ++i)
    {
        if (mv <= points[i].mv)
        {
            unsigned span = points[i].mv - points[i - 1].mv;
            return points[i - 1].percent + ((mv - points[i - 1].mv) *
                 (points[i].percent - points[i - 1].percent) + span / 2) / span;
        }
    }
    return 100;
}

bool board_usb_powered(void)
{
    enum board_revision rev = board_revision();
    return rev == BOARD_PENDING || (rt_pin_read(44) == PIN_HIGH) == (rev == BOARD_A0);
}

/* VOUT2 supplies the probe, microphone, optional IMU and charger status pull-ups. */
static struct rt_mutex power_mutex;
static bool power_mutex_ready;
static bool peripheral_powered = true;
static bool mic_needs_power, haptic_needs_power, led_needs_power;
static bool imu_needs_power;

static void power_lock(void)
{
    if (power_mutex_ready)
        rt_mutex_take(&power_mutex, RT_WAITING_FOREVER);
}

static void power_unlock(void)
{
    if (power_mutex_ready)
        rt_mutex_release(&power_mutex);
}

static void refresh_peripheral_power_locked(void)
{
    bool needed = mic_needs_power || haptic_needs_power || led_needs_power || board_usb_powered();
    needed = needed || imu_needs_power;
    if (needed != peripheral_powered)
    {
        if (!needed)
            board_imu_power_down();
        HAL_PMU_ConfigPeriLdo(PMU_PERI_LDO3_3V3, needed, true);
        peripheral_powered = needed;
    }
}

void board_refresh_peripheral_power(void)
{
    power_lock();
    refresh_peripheral_power_locked();
    power_unlock();
}

void board_set_imu_power(bool active)
{
    if (board_imu_on_vout1())
        return;
    power_lock();
    imu_needs_power = active;
    refresh_peripheral_power_locked();
    power_unlock();
}

void board_set_mic_power(bool active)
{
    power_lock();
    mic_needs_power = active;
    refresh_peripheral_power_locked();
    power_unlock();
}

void board_set_haptic_power(bool active)
{
    power_lock();
    haptic_needs_power = active;
    refresh_peripheral_power_locked();
    power_unlock();
}

void board_set_led_power(bool active)
{
    power_lock();
    led_needs_power = active;
    refresh_peripheral_power_locked();
    power_unlock();
}

struct battery_state board_battery(void)
{
    rt_enter_critical();
    struct battery_state value = latest;
    rt_exit_critical();
    return value;
}

bool board_low_battery(void)
{
    return low_readings >= 3 && !board_usb_powered();
}

static uint32_t read_battery_mv(rt_adc_device_t adc)
{
    static bool parked;
    if (parked)
    {
        HAL_RCC_EnableModule(RCC_MOD_GPADC);
        if (adc->ops->init(adc) != RT_EOK)
            return 0;
        parked = false;
    }
    uint32_t mv = 0;
    if (rt_adc_enable(adc, 7) == RT_EOK)
    {
        uint32_t sample = 0;
        if (adc->ops->convert(adc, 7, &sample) == RT_EOK)
            mv = sample / 10;
        rt_adc_disable(adc, 7);
    }
    /* After a conversion the GPADC can keep drawing about 1 mA in deep sleep
     * even with every enable bit cleared. Hold the block in reset with its
     * clock gated until the next sample. */
    HAL_RCC_ResetModule(RCC_MOD_GPADC);
    HAL_RCC_DisableModule(RCC_MOD_GPADC);
    parked = true;
    return mv;
}

static void monitor(void *ctx)
{
    rt_adc_device_t adc = (rt_adc_device_t)rt_device_find("bat1");
    if (!adc)
        return;
    unsigned previous = 8;
    rt_tick_t next = 0;
    unsigned stable = 0, candidate = 8;
    while (true)
    {
        /* A1..A2.2 use BQ25185 dual status pins (PA39=STAT1_N, PA40=STAT2_N ->
         * charging when PA39=1 && PA40=0). A2.3 repurposes PA39 for BMI270.INT1
         * and drives PA40 solely from MSTP4056H CHRG# (active low when charging). */
        /* R11 PA39 is INT1 even if the IMU fails to respond. */
        bool single_chg_pin = board_is_a3() || board_imu_int1_connected();
        unsigned status = board_usb_powered()
                              ? (single_chg_pin ? (4 | (rt_pin_read(40) == PIN_LOW ? 2 : 0))
                                                : (4 | (rt_pin_read(39) << 1) | rt_pin_read(40)))
                              : 0;
        if (status != candidate)
        {
            stable = 0;
            candidate = status;
        }
        else if (stable < 3)
            ++stable;
        if (board_revision() != BOARD_PENDING && stable == 3 &&
            (status != previous || (int32_t)(rt_tick_get() - next) >= 0))
        {
            previous = status;
            uint32_t mv = read_battery_mv(adc);
            bool valid = mv >= 2000 && mv <= 4400;
            bool usb = status & 4;
            struct battery_state value = {.usb = usb, .charging = usb && (status & 3) == 2,
                                          .valid = valid, .percent = valid ? capacity(mv) : 0};
            rt_enter_critical();
            bool changed = latest.valid != valid || latest.usb != usb ||
                           latest.charging != value.charging || latest.percent != value.percent;
            bool was_low = low_readings >= 3;
            latest = value;
            if (valid && !usb && mv < 3500)
            {
                if (low_readings < 3)
                    ++low_readings;
            }
            else
                low_readings = 0;
            changed |= was_low != (low_readings >= 3);
            rt_exit_critical();
            if (changed)
                board_signal_work();
            next = rt_tick_get() + (low_readings || !valid ? 2 : 60) * RT_TICK_PER_SECOND;
        }
        rt_int32_t delay = rt_tick_from_millisecond(stable == 3 && !(status & 4) ? 1000 : 100);
        if (stable == 3 && !(status & 4))
        {
            delay = (rt_int32_t)(next - rt_tick_get());
            if (delay < 1)
                delay = 1;
        }
        rt_uint32_t bits;
        rt_event_recv(&power_change, 1, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR, delay, &bits);
    }
}

void board_power_init(void)
{
    if (!power_mutex_ready && rt_mutex_init(&power_mutex, "vs_pwr", RT_IPC_FLAG_PRIO) == RT_EOK)
        power_mutex_ready = true;
    rt_event_init(&power_change, "vs_vbus", RT_IPC_FLAG_FIFO);
    rt_pm_notify_set(sleep_notify, NULL);
    HAL_PIN_Set(PAD_PA39, GPIO_A39, PIN_NOPULL, 1);
    HAL_PIN_Set(PAD_PA40, GPIO_A40, PIN_NOPULL, 1);
    rt_pin_mode(39, PIN_MODE_INPUT);
    rt_pin_mode(40, PIN_MODE_INPUT);
    rt_thread_t worker = rt_thread_create("vs_batt", monitor, NULL, 2048,
                                          RT_THREAD_PRIORITY_MAX - 3, 10);
    if (worker)
        rt_thread_startup(worker);
}
