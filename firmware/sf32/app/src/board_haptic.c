#include <stdbool.h>
#include <stdint.h>
#include <rtthread.h>
#include <rtdevice.h>
#include <rthw.h>
#include <board.h>
#include "board_haptic.h"
#include "board_power.h"
#include "board_sensor.h"

/* A3 U8 A1 is INTN. B2 (RSTN) is tied to MOTOR_VM, not to PA06. */
#define HAPTIC_PIN_INTN   6

/* A2.1 Haptic Pins:
 * - Legacy DRV8837 H-bridge: PA06 = nSLEEP, PA24 = IN1, PA25 = IN2
 * - Upgraded AW86224AFCR closed-loop LRA driver: I2C2 (PA41/PA42, addr 0x58) + PA24 = TRIG/INTN
 * Target actuator: 170 Hz X-axis LRA (HQ-DJ0619X, ~13 ohm). */
#define HAPTIC_PIN_NSLEEP 6
#define HAPTIC_PIN_IN1    24
#define HAPTIC_PIN_IN2    25

#define AW86224_I2C_ADDR  0x58

enum { HAPTIC_PLAY = 1, HAPTIC_BOOT = 2 };

struct haptic_cmd
{
    uint16_t freq_hz;
    uint16_t duty_pct;
    uint16_t duration_ms;
    uint16_t brake_half_cycles;
    uint32_t generation;
};

static struct rt_event haptic_event;
static struct haptic_cmd pending_cmd;
static volatile uint32_t cmd_generation;
static bool worker_started;

enum haptic_driver_kind
{
    HAPTIC_DRV_UNKNOWN = 0,
    HAPTIC_DRV_DRV8837,
    HAPTIC_DRV_AW86224,
};

static enum haptic_driver_kind drv_kind;
static uint16_t aw_calibrated_f0_hz = 170;

static bool aw_write_u8(struct rt_i2c_bus_device *bus, uint8_t reg, uint8_t val)
{
    return rt_i2c_mem_write(bus, AW86224_I2C_ADDR, reg, 8, &val, 1) == 1;
}

static bool aw_read(struct rt_i2c_bus_device *bus, uint8_t reg, uint8_t *buf, uint32_t len)
{
    return rt_i2c_mem_read(bus, AW86224_I2C_ADDR, reg, 8, buf, len) == (rt_size_t)len;
}

static void aw86224_stop_and_wait_standby(struct rt_i2c_bus_device *bus)
{
    uint8_t glb = 0;
    board_i2c2_lock();
    bus = board_i2c2_bus();
    if (bus)
    {
        aw_write_u8(bus, 0x09, 0x02); /* STOP */
        if (aw_read(bus, 0x3F, &glb, 1) && (glb & 0x0F) == 0)
        {
            board_i2c2_unlock();
            return;
        }
    }
    board_i2c2_unlock();

    for (int i = 0; i < 10; ++i)
    {
        rt_thread_mdelay(2);
        board_i2c2_lock();
        bus = board_i2c2_bus();
        bool standby = !bus || (aw_read(bus, 0x3F, &glb, 1) && (glb & 0x0F) == 0);
        if (!standby && i == 4)
            aw_write_u8(bus, 0x09, 0x02); /* Retry STOP if still busy */
        board_i2c2_unlock();
        if (standby)
            return;
    }
}

/* Probe and initialize AW86224AFCR on I2C2 (0x58), including one-time BEMF F0 calibration. */
static bool aw86224_probe_and_init(void)
{
    board_i2c2_lock();
    struct rt_i2c_bus_device *bus = board_i2c2_bus();
    if (!bus)
    {
        board_i2c2_unlock();
        return false;
    }

    uint8_t sysst2 = 0, chipid = 0xFF;
    if (!aw_read(bus, 0x04, &sysst2, 1) || !aw_read(bus, 0x64, &chipid, 1))
    {
        board_i2c2_unlock();
        return false;
    }

    /* Soft reset all configuration registers to known state. */
    aw_write_u8(bus, 0x00, 0xAA);
    board_i2c2_unlock();
    rt_thread_mdelay(2);

    board_i2c2_lock();
    bus = board_i2c2_bus();
    if (!bus)
    {
        board_i2c2_unlock();
        return false;
    }
    /* D2S_GAIN = 20 (b110) for 2~30 ohm LRA + GAIN_BYPASS = 1 -> 0x56. */
    aw_write_u8(bus, 0x49, 0x56);
    /* VBAT_MODE = 1 (hardware VBAT compensation) + EN_FIR = 1 -> 0x84. */
    aw_write_u8(bus, 0x43, 0x84);
    /* Mask INTN outputs and keep TRIG1 input ready if needed. */
    aw_write_u8(bus, 0x03, 0x3F);

    /* Quick power-on BEMF F0 detection burst (~25 ms) so every monomer locks to +-2 Hz. */
    aw_write_u8(bus, 0x08, 0x06); /* BRK_EN=1, PLAY_MODE=2 (CONT) */
    aw_write_u8(bus, 0x18, 0xE9); /* EDGE_FRE=14, EN_F0_DET=1, SIN_MODE=1 */
    aw_write_u8(bus, 0x19, (uint8_t)(24000U / 170U)); /* F_PRE = 141 (~170 Hz) */
    aw_write_u8(bus, 0x1A, 0x6E); /* DRV_WIDTH */
    aw_write_u8(bus, 0x1C, 0x08); /* BRK_GAIN = 8 */
    aw_write_u8(bus, 0x22, 0x0F); /* TRACK_MARGIN = 15 */
    aw_write_u8(bus, 0x1D, 0x80 | 0x48); /* TRACK_EN=1, moderate calibration level */
    aw_write_u8(bus, 0x1E, 0x38);
    aw_write_u8(bus, 0x1F, 0x04); /* 4 half-cycles */
    aw_write_u8(bus, 0x20, 0x06); /* 6 half-cycles */
    aw_write_u8(bus, 0x21, 0x08); /* 8 brake half-cycles */
    aw_write_u8(bus, 0x09, 0x01); /* GO = 1 */
    board_i2c2_unlock();

    bool cal_stopped = false;
    for (int i = 0; i < 20; ++i)
    {
        rt_thread_mdelay(4);
        uint8_t glb = 0;
        board_i2c2_lock();
        bus = board_i2c2_bus();
        cal_stopped = bus && aw_read(bus, 0x3F, &glb, 1) && (glb & 0x0F) == 0;
        board_i2c2_unlock();
        if (cal_stopped)
            break;
    }
    if (!cal_stopped)
        aw86224_stop_and_wait_standby(bus);

    uint8_t f0_buf[2] = {0, 0};
    board_i2c2_lock();
    bus = board_i2c2_bus();
    bool f0_ok = bus && aw_read(bus, 0x25, f0_buf, 2);
    board_i2c2_unlock();
    if (f0_ok)
    {
        uint32_t raw = ((uint32_t)f0_buf[0] << 8) | f0_buf[1];
        if (raw > 0)
        {
            uint32_t f0 = 384000UL / raw;
            if (f0 >= 130 && f0 <= 230)
                aw_calibrated_f0_hz = (uint16_t)f0;
        }
    }

    if (!board_is_a3())
        rt_pin_write(HAPTIC_PIN_NSLEEP, PIN_LOW);
    rt_kprintf("VoiceStick AW86224 haptic ready (chipid=0x%02x, f0=%u Hz)\n",
               chipid, aw_calibrated_f0_hz);
    return true;
}

static void aw86224_execute(uint16_t freq_hz, uint16_t duty_pct, uint16_t duration_ms,
                            uint32_t generation)
{
    uint16_t target_f0 = (freq_hz == 170) ? aw_calibrated_f0_hz : freq_hz;
    if (target_f0 < 110)
        target_f0 = 110;
    else if (target_f0 > 260)
        target_f0 = 260;

    uint16_t f_pre = (uint16_t)((24000U + target_f0 / 2U) / target_f0);
    if (f_pre > 255)
        f_pre = 255;
    int32_t drv_w = (int32_t)f_pre - 8 - 15 - 8;
    if (drv_w < 16)
        drv_w = 16;

    uint32_t total_hc = ((uint32_t)duration_ms * target_f0 * 2UL + 500UL) / 1000UL;
    if (total_hc < 4)
        total_hc = 4;
    else if (total_hc > 250)
        total_hc = 250;

    /* Overdrive kick for first 2 half-cycles, then sustain level, then closed-loop Auto-Brake! */
    uint8_t drv2_lvl = (uint8_t)((127U * duty_pct + 50U) / 100U);
    if (drv2_lvl < 20)
        drv2_lvl = 20;
    uint8_t drv1_lvl = (duty_pct >= 65) ? 0x7F : (uint8_t)(drv2_lvl + 24 > 0x7F ? 0x7F : drv2_lvl + 24);
    uint8_t drv1_hc = 2;
    uint8_t drv2_hc = (uint8_t)(total_hc - drv1_hc);

    /* Always bring AW86224 cleanly to STANDBY before reprogramming CONT wave registers. */
    aw86224_stop_and_wait_standby(NULL);

    board_i2c2_lock();
    struct rt_i2c_bus_device *bus = board_i2c2_bus();
    if (!bus)
    {
        board_i2c2_unlock();
        return;
    }
    aw_write_u8(bus, 0x08, 0x06); /* BRK_EN = 1, PLAY_MODE = CONT (2) */
    aw_write_u8(bus, 0x18, 0xE1); /* EDGE_FRE=14 cosine-smoothed, EN_F0_DET=0 so Auto-Brake runs! */
    aw_write_u8(bus, 0x19, (uint8_t)f_pre);
    aw_write_u8(bus, 0x1A, (uint8_t)drv_w);
    aw_write_u8(bus, 0x1C, 0x0A); /* Strong closed-loop brake gain */
    aw_write_u8(bus, 0x22, 0x0C); /* Tight cycle-by-cycle F0 tracking margin */
    aw_write_u8(bus, 0x1D, (uint8_t)(0x80U | drv1_lvl)); /* TRACK_EN = 1 */
    aw_write_u8(bus, 0x1E, drv2_lvl);
    aw_write_u8(bus, 0x1F, drv1_hc);
    aw_write_u8(bus, 0x20, drv2_hc);
    aw_write_u8(bus, 0x21, 0x08); /* Auto-brake window up to 8 half-cycles (stops automatically at 0 BEMF) */
    aw_write_u8(bus, 0x09, 0x01); /* GO = 1 */
    board_i2c2_unlock();

    bool stopped_cleanly = false;
    uint32_t wait_ms = duration_ms + 24;
    for (uint32_t ms = 0; ms < wait_ms; ms += 4)
    {
        if (generation && cmd_generation != generation)
            break;
        rt_thread_mdelay(4);
        if (ms >= duration_ms)
        {
            uint8_t glb = 0;
            board_i2c2_lock();
            bus = board_i2c2_bus();
            stopped_cleanly = !bus || (aw_read(bus, 0x3F, &glb, 1) && (glb & 0x0F) == 0);
            board_i2c2_unlock();
            if (stopped_cleanly)
                break;
        }
    }
    /* Guarantee AW86224 never remains oscillating on timeout or preemption while LDO3 stays on. */
    if (!stopped_cleanly)
        aw86224_stop_and_wait_standby(NULL);
}

static void haptic_coast(void)
{
    rt_pin_write(HAPTIC_PIN_IN1, PIN_LOW);
    rt_pin_write(HAPTIC_PIN_IN2, PIN_LOW);
}

static void haptic_brake(void)
{
    rt_pin_write(HAPTIC_PIN_IN1, PIN_HIGH);
    rt_pin_write(HAPTIC_PIN_IN2, PIN_HIGH);
}

static void haptic_half_cycle(bool positive, uint32_t on_us, uint32_t off_us)
{
    if (on_us > 0)
    {
        if (positive)
        {
            rt_pin_write(HAPTIC_PIN_IN2, PIN_LOW);
            rt_pin_write(HAPTIC_PIN_IN1, PIN_HIGH);
        }
        else
        {
            rt_pin_write(HAPTIC_PIN_IN1, PIN_LOW);
            rt_pin_write(HAPTIC_PIN_IN2, PIN_HIGH);
        }
        HAL_Delay_us(on_us);
    }
    if (off_us > 0)
    {
        /* Active eddy-current clamp during PWM off-time instead of floating Hi-Z coast. */
        haptic_brake();
        HAL_Delay_us(off_us);
    }
}

static void drv8837_execute(uint16_t freq_hz, uint16_t duty_pct, uint16_t duration_ms,
                            uint16_t brake_half_cycles, uint32_t generation)
{
    uint32_t half_us = 500000UL / freq_hz;
    uint32_t on_us = (half_us * duty_pct) / 100UL;
    uint32_t off_us = half_us - on_us;

    uint32_t drive_hc = ((uint32_t)duration_ms * freq_hz * 2UL + 500UL) / 1000UL;
    if (duration_ms <= 7)
    {
        if (drive_hc < 3)
            drive_hc = 3; /* ~8.8 ms crisp light tap at 170 Hz */
    }
    else if (drive_hc < 4)
    {
        drive_hc = 4; /* ~11.8 ms crisp impact knock at 170 Hz */
    }

    haptic_coast();
    rt_pin_write(HAPTIC_PIN_NSLEEP, PIN_HIGH);
    /* DRV8837 wake time t_WAKE <= 1 ms. */
    HAL_Delay_us(1000);

    bool last_pol = false;
    for (uint32_t hc = 0; hc < drive_hc; ++hc)
    {
        if (generation && cmd_generation != generation)
            break;
        bool pol = (hc & 1U) == 0;
        last_pol = pol;
        /* Full 100% Overdrive kick on the first cycle (2 half-cycles) for fast Taptic rise! */
        if (hc < 2 && duty_pct >= 65)
            haptic_half_cycle(pol, half_us, 0);
        else
            haptic_half_cycle(pol, on_us, off_us);
    }

    if (!generation || cmd_generation == generation)
    {
        /* Tapered 180-degree phase-reversed active braking:
         * After driving half-cycle `last_pol`, spring rebound reverses velocity to `!last_pol`.
         * Repeating `last_pol` at ~75% impulse cancels rebound momentum without reverse overshoot! */
        if (brake_half_cycles >= 1)
        {
            uint32_t brk1_us = (on_us * 78UL) / 100UL;
            if (duty_pct >= 80 && drive_hc <= 5)
                brk1_us = (half_us * 82UL) / 100UL;
            haptic_half_cycle(last_pol, brk1_us, half_us - brk1_us);
        }
        if (brake_half_cycles >= 2 && drive_hc >= 6)
        {
            uint32_t brk2_us = (on_us * 32UL) / 100UL;
            haptic_half_cycle(!last_pol, brk2_us, half_us - brk2_us);
        }

        /* Hold low-impedance short-circuit coil brake (IN1=1, IN2=1) for 35 ms so any
         * residual velocity is magnetically damped to dead zero. */
        haptic_brake();
        for (int ms = 0; ms < 35; ms += 5)
        {
            if (generation && cmd_generation != generation)
                break;
            rt_thread_mdelay(5);
        }
    }

    haptic_coast();
    rt_pin_write(HAPTIC_PIN_NSLEEP, PIN_LOW);
}

static void haptic_execute(uint16_t freq_hz, uint16_t duty_pct, uint16_t duration_ms,
                           uint16_t brake_half_cycles, uint32_t generation)
{
    if (duration_ms == 0 || duty_pct == 0)
        return;

    if (freq_hz < 50)
        freq_hz = 50;
    else if (freq_hz > 500)
        freq_hz = 500;

    if (duty_pct > 100)
        duty_pct = 100;

    if (duration_ms > 2000)
        duration_ms = 2000;

    if (brake_half_cycles > 10)
        brake_half_cycles = 10;

    board_set_haptic_power(true);

    if (drv_kind == HAPTIC_DRV_UNKNOWN)
    {
        if (!board_is_a3())
            rt_pin_write(HAPTIC_PIN_NSLEEP, PIN_HIGH);
        rt_thread_mdelay(4);
        if (aw86224_probe_and_init())
            drv_kind = HAPTIC_DRV_AW86224;
        else if (!board_is_a3())
            drv_kind = HAPTIC_DRV_DRV8837;
        /* On A3 a failed probe skips this hit. Retry on the next request. */
    }

    if (drv_kind == HAPTIC_DRV_AW86224)
    {
        aw86224_execute(freq_hz, duty_pct, duration_ms, generation);
    }
    else if (!board_is_a3())
    {
        drv8837_execute(freq_hz, duty_pct, duration_ms, brake_half_cycles, generation);
    }

    board_set_haptic_power(false);
}

static void haptic_boot_tap(void)
{
    if (drv_kind != HAPTIC_DRV_UNKNOWN || board_low_battery())
        return;

    board_set_haptic_power(true);
    rt_thread_mdelay(4);
    /* The AW86224 F0 measurement itself drives the LRA for ten half-cycles.
     * Do not follow it with a second pulse or cache a failed boot probe. */
    if (aw86224_probe_and_init())
        drv_kind = HAPTIC_DRV_AW86224;
    else if (!board_is_a3())
        drv8837_execute(170, 60, 30, 2, 0);
    board_set_haptic_power(false);
}

void board_haptic_boot_once(void)
{
    /* Called only from the main loop. Ignore repeat probes and deep sleep wakes. */
    static bool requested;
    if (requested || !board_i2c2_ready())
        return;
    requested = true;
    if (worker_started)
        rt_event_send(&haptic_event, HAPTIC_BOOT);
    else
        haptic_boot_tap();
}

static void haptic_worker(void *arg)
{
    (void)arg;
    while (true)
    {
        rt_uint32_t flags = 0;
        if (rt_event_recv(&haptic_event, HAPTIC_PLAY | HAPTIC_BOOT, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                          RT_WAITING_FOREVER, &flags) != RT_EOK)
            continue;
        /* A real command arriving at startup takes precedence over the boot tap. */
        if (!(flags & HAPTIC_PLAY))
        {
            haptic_boot_tap();
            continue;
        }
        while (true)
        {
            rt_base_t irq = rt_hw_interrupt_disable();
            struct haptic_cmd cmd = pending_cmd;
            rt_hw_interrupt_enable(irq);
            haptic_execute(cmd.freq_hz, cmd.duty_pct, cmd.duration_ms,
                           cmd.brake_half_cycles, cmd.generation);
            if (cmd_generation == cmd.generation)
                break;
        }
    }
}

void board_haptic_init(void)
{
    if (board_is_a3())
    {
        /* Disconnect the unused SPI/legacy motor pads alongside XTAL32_OUT. */
        HAL_PIN_Set_Analog(PAD_PA24, 1);
        HAL_PIN_Set_Analog(PAD_PA25, 1);
        HAL_PIN_Set(PAD_PA06, GPIO_A6, PIN_PULLUP, 1);
        rt_pin_mode(HAPTIC_PIN_INTN, PIN_MODE_INPUT_PULLUP);
    }
    else
    {
        HAL_PIN_Set(PAD_PA06, GPIO_A6, PIN_NOPULL, 1);
        HAL_PIN_Set(PAD_PA24, GPIO_A24, PIN_NOPULL, 1);
        HAL_PIN_Set(PAD_PA25, GPIO_A25, PIN_NOPULL, 1);
        rt_pin_mode(HAPTIC_PIN_NSLEEP, PIN_MODE_OUTPUT);
        rt_pin_mode(HAPTIC_PIN_IN1, PIN_MODE_OUTPUT);
        rt_pin_mode(HAPTIC_PIN_IN2, PIN_MODE_OUTPUT);
        rt_pin_write(HAPTIC_PIN_NSLEEP, PIN_LOW);
        haptic_coast();
    }

    if (!worker_started)
    {
        rt_event_init(&haptic_event, "vs_hap", RT_IPC_FLAG_FIFO);
        rt_thread_t thread = rt_thread_create("vs_haptic", haptic_worker, RT_NULL,
                                              1536, RT_MAIN_THREAD_PRIORITY + 1, 10);
        if (thread)
        {
            worker_started = true;
            rt_thread_startup(thread);
        }
    }
}

void board_haptic_play(uint16_t freq_hz, uint16_t duty_pct, uint16_t duration_ms,
                       uint16_t brake_half_cycles)
{
    haptic_execute(freq_hz, duty_pct, duration_ms, brake_half_cycles, 0);
}

void board_haptic_trigger(uint16_t freq_hz, uint16_t duty_pct, uint16_t duration_ms,
                          uint16_t brake_half_cycles)
{
    if (!worker_started)
    {
        board_haptic_play(freq_hz, duty_pct, duration_ms, brake_half_cycles);
        return;
    }
    rt_base_t irq = rt_hw_interrupt_disable();
    uint32_t gen = ++cmd_generation;
    if (gen == 0)
        gen = ++cmd_generation;
    pending_cmd.freq_hz = freq_hz;
    pending_cmd.duty_pct = duty_pct;
    pending_cmd.duration_ms = duration_ms;
    pending_cmd.brake_half_cycles = brake_half_cycles;
    pending_cmd.generation = gen;
    rt_hw_interrupt_enable(irq);
    rt_event_send(&haptic_event, HAPTIC_PLAY);
}
