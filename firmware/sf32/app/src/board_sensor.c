#include <rtthread.h>
#include <rtdevice.h>
#include <board.h>
#include "bmi270.h"
#include "board_sensor.h"
#include "board_power.h"

enum { SCL = 41, SDA = 42, ADDRESS = 0x68 };
static enum board_revision revision;
static struct rt_i2c_bus_device *bus;
static struct rt_mutex i2c2_mutex;
static bool i2c2_mutex_ready;
static struct bmi2_dev sensor;
static const uint8_t sensors[] = { BMI2_ACCEL, BMI2_GYRO };
static bool ready, with_gyro, init_pending, needs_init, imu_int1_wired, i2c_parked;
static rt_tick_t imu_started;
static bool first_sample_pending, reloaded;
static bool a3;
static unsigned retry_count;
static rt_tick_t retry_at;
static rt_tick_t last_probe;
static bool probed;

enum board_revision board_revision(void)
{
    return revision;
}

bool board_i2c2_ready(void)
{
    return revision == BOARD_A1 && bus && i2c2_mutex_ready;
}

struct rt_i2c_bus_device *board_i2c2_bus(void)
{
    if (revision != BOARD_A1 || !bus)
        return NULL;
    HAL_PIN_Set(PAD_PA41, I2C2_SCL, PIN_PULLUP, 1);
    HAL_PIN_Set(PAD_PA42, I2C2_SDA, PIN_PULLUP, 1);
    i2c_parked = false;
    return bus;
}

void board_i2c2_lock(void)
{
    if (i2c2_mutex_ready)
        rt_mutex_take(&i2c2_mutex, RT_WAITING_FOREVER);
}

void board_i2c2_unlock(void)
{
    if (i2c2_mutex_ready)
        rt_mutex_release(&i2c2_mutex);
}

/* During detection each pin is either grounded or released with a weak pull-up.
 * On A0 both wires can be connected directly to ground by the side buttons. */
static void line(int pin, bool release)
{
    rt_pin_mode(pin, release ? PIN_MODE_INPUT_PULLUP : PIN_MODE_OUTPUT_OD);
    /* SiFli enables the low-side driver only on a write in open-drain mode. */
    if (!release)
        rt_pin_write(pin, PIN_LOW);
    HAL_Delay_us(5);
}

static bool clock_high(void)
{
    line(SCL, true);
    for (int i = 0; i < 20; ++i)
    {
        if (rt_pin_read(SCL))
            return true;
        HAL_Delay_us(5);
    }
    return false;
}

/* Distinguish an address NACK from a wire held low or a failed transaction. */
static int address_ack(void)
{
    line(SDA, true);
    if (!clock_high() || !rt_pin_read(SDA))
        return -1;
    line(SDA, false);
    for (unsigned mask = 0x80; mask; mask >>= 1)
    {
        line(SCL, false);
        line(SDA, (ADDRESS << 1) & mask);
        if (!clock_high())
            goto fault;
    }
    line(SCL, false);
    line(SDA, true);
    if (!clock_high())
        goto fault;
    int ack = !rt_pin_read(SDA);
    line(SCL, false);
    line(SDA, false);
    if (!clock_high())
        goto fault;
    line(SDA, true);
    return rt_pin_read(SDA) ? ack : -1;
fault:
    line(SCL, true);
    line(SDA, true);
    return -1;
}

static int8_t read_reg(uint8_t reg, uint8_t *data, uint32_t size, void *ctx)
{
    return rt_i2c_mem_read(bus, ADDRESS, reg, 8, data, size) == size ? 0 : -1;
}

static int8_t write_reg(uint8_t reg, const uint8_t *data, uint32_t size, void *ctx)
{
    return rt_i2c_mem_write(bus, ADDRESS, reg, 8, (void *)data, size) == size ? 0 : -1;
}

static void delay_us(uint32_t us, void *ctx)
{
    if (us >= 2000)
        rt_thread_mdelay((us + 999) / 1000);
    else
        HAL_Delay_us(us);
}

bool board_is_a3(void)
{
    return a3;
}

bool board_imu_on_vout1(void)
{
#ifdef VS_FIXED_A3_VOUT2
    return false;
#else
    return a3;
#endif
}

static bool read_a3_strap(void)
{
#if defined(VS_FIXED_A3_VOUT2) || defined(VS_FIXED_A3_VOUT1)
    return true; /* Pre-strap engineering samples only. */
#else
    /* R11 samples PA33 as an input against the 1 kOhm pull-down R26.
     * A2.x leaves it open. Remove the weak pull-up after sampling. */
    HAL_PIN_Set(PAD_PA33, GPIO_A33, PIN_PULLUP, 1);
    rt_pin_mode(33, PIN_MODE_INPUT_PULLUP);
    bool low = true;
    for (int i = 0; i < 3; ++i)
    {
        HAL_Delay_us(50);
        if (rt_pin_read(33) != PIN_LOW)
            low = false;
    }
    HAL_PIN_Set_Analog(PAD_PA33, 1);
    return low;
#endif
}

static bool open_i2c2(void)
{
    if (bus)
        return true;
    struct rt_i2c_bus_device *dev = rt_i2c_bus_device_find("i2c2");
    struct rt_i2c_configuration config = {.max_hz = 400000, .timeout = 200};
    if (!dev || rt_device_open((rt_device_t)dev, RT_DEVICE_FLAG_RDWR) != RT_EOK)
        return false;
    if (rt_i2c_configure(dev, &config) != RT_EOK)
    {
        rt_device_close((rt_device_t)dev);
        return false;
    }
    HAL_PIN_Set(PAD_PA41, I2C2_SCL, PIN_PULLUP, 1);
    HAL_PIN_Set(PAD_PA42, I2C2_SDA, PIN_PULLUP, 1);
    bus = dev;
    return true;
}

static bool identify_imu(void)
{
    uint8_t id;
    if (read_reg(0x00, &id, 1, NULL) != 0 || id != BMI270_CHIP_ID)
        return false;
    sensor.intf = BMI2_I2C_INTF;
    sensor.intf_ptr = bus;
    sensor.read = read_reg;
    sensor.write = write_reg;
    sensor.delay_us = delay_us;
    sensor.read_write_len = 32;
    return true;
}

void board_probe(void)
{
    if (revision || (probed && rt_tick_get() - last_probe < RT_TICK_PER_SECOND))
        return;
    if (!probed)
        a3 = read_a3_strap();
    if (a3)
    {
        /* A1 denotes the two-button, active-low USB family. No I2C dependency. */
        revision = BOARD_A1;
        HAL_PIN_Set(PAD_PA44, GPIO_A44, PIN_PULLUP, 1);
        rt_pin_mode(44, PIN_MODE_INPUT_PULLUP);
        i2c2_mutex_ready = rt_mutex_init(&i2c2_mutex, "vs_i2c2", RT_IPC_FLAG_PRIO) == RT_EOK;
        init_pending = true;
        rt_kprintf("VoiceStick board A3, USB active low\n");
        return;
    }
    probed = true;
    last_probe = rt_tick_get();
    HAL_PIN_Set(PAD_PA41, GPIO_A41, PIN_PULLUP, 1);
    HAL_PIN_Set(PAD_PA42, GPIO_A42, PIN_PULLUP, 1);
    int ack = -1;
    for (int i = 0; i < 3; ++i)
    {
        ack = address_ack();
        if (ack != 0)
            break;
        rt_thread_mdelay(1);
    }
    if (!ack)
    {
        /* A grounded open-drain USB detector stays low against the internal
         * pull-up. The side-key board's 100k/120k divider does not. If USB
         * is attached but the IMU missed its address, keep CDC available
         * and retry rather than permanently selecting the wrong polarity. */
        HAL_PIN_Set(PAD_PA44, GPIO_A44, PIN_PULLUP, 1);
        rt_pin_mode(44, PIN_MODE_INPUT_PULLUP);
        HAL_Delay_us(50);
        if (rt_pin_read(44) == PIN_HIGH)
            revision = BOARD_A0;
    }
    if (ack == 1 && open_i2c2())
    {
        if (identify_imu())
        {
            if (!i2c2_mutex_ready && rt_mutex_init(&i2c2_mutex, "vs_i2c2", RT_IPC_FLAG_PRIO) == RT_EOK)
                i2c2_mutex_ready = true;
            revision = BOARD_A1;
            init_pending = true;
        }
        else
        {
            rt_device_close((rt_device_t)bus);
            bus = NULL;
            HAL_PIN_Set(PAD_PA41, GPIO_A41, PIN_PULLUP, 1);
            HAL_PIN_Set(PAD_PA42, GPIO_A42, PIN_PULLUP, 1);
            line(SCL, true);
            line(SDA, true);
        }
    }
    if (revision)
    {
        HAL_PIN_Set(PAD_PA44, GPIO_A44, revision == BOARD_A1 ? PIN_PULLUP : PIN_NOPULL, 1);
        rt_pin_mode(44, revision == BOARD_A1 ? PIN_MODE_INPUT_PULLUP : PIN_MODE_INPUT);
        rt_kprintf("VoiceStick board A%u, USB active %s\n", revision == BOARD_A1,
                   revision == BOARD_A1 ? "low" : "high");
    }
}

static bool configure_imu(void)
{
    if (needs_init)
    {
        rt_thread_mdelay(5);
        HAL_PIN_Set(PAD_PA41, I2C2_SCL, PIN_PULLUP, 1);
        HAL_PIN_Set(PAD_PA42, I2C2_SDA, PIN_PULLUP, 1);
    }
    needs_init = bmi270_init(&sensor) != BMI2_OK;
    return !needs_init;
}

static bool set_int1_level(uint8_t lvl, uint8_t output_en)
{
    struct bmi2_int_pin_config cfg = {
        .pin_type = BMI2_INT1,
        .int_latch = BMI2_INT_NON_LATCH,
        .pin_cfg = {{
            .lvl = lvl,
            .od = BMI2_INT_PUSH_PULL,
            .output_en = output_en,
            .input_en = BMI2_INT_INPUT_DISABLE,
        }},
    };
    return bmi2_set_int_pin_config(&cfg, &sensor) == BMI2_OK;
}

/* On A2.3, BMI270.INT1 is wired directly to PA39 (replacing BQ25185 STAT1_N)
 * and BMI270 is supplied from always-on VOUT1_3V3. Toggle INT1 idle polarity
 * with no interrupt mapped so PA39 tracks 0 -> 1 -> 0 on boards with INT1 wired. */
static bool probe_imu_int1(void)
{
    if (!set_int1_level(BMI2_INT_ACTIVE_HIGH, BMI2_INT_OUTPUT_ENABLE))
        return false;
    HAL_Delay_us(50);
    bool low1 = rt_pin_read(39) == PIN_LOW;
    if (!set_int1_level(BMI2_INT_ACTIVE_LOW, BMI2_INT_OUTPUT_ENABLE))
        return false;
    HAL_Delay_us(50);
    bool high = rt_pin_read(39) == PIN_HIGH;
    bool wired = low1 && high;
    if (wired)
    {
        set_int1_level(BMI2_INT_ACTIVE_HIGH, BMI2_INT_OUTPUT_ENABLE);
        HAL_Delay_us(50);
        wired = rt_pin_read(39) == PIN_LOW;
    }
    if (!wired)
        set_int1_level(BMI2_INT_ACTIVE_LOW, BMI2_INT_OUTPUT_DISABLE);
    return wired;
}

/* Wake the main loop for finite retries, even if USB and BLE are idle. */
int32_t board_imu_retry_ticks(void)
{
    if (!init_pending || !retry_count)
        return RT_WAITING_FOREVER;
    int32_t left = (int32_t)(retry_at - rt_tick_get());
    return left > 0 ? left : 0;
}

/* After exhausting the boot retries, one new attempt per PTT release.
 * Run on the same thread as board_imu_init_pending, never in the pin ISR. */
void board_imu_retry_on_release(void)
{
    if (a3 && !ready && !init_pending && retry_count)
    {
        retry_at = rt_tick_get() + rt_tick_from_millisecond(100);
        init_pending = true;
    }
}

/* Load the BMI270 configuration from the app loop, after USB startup. */
void board_imu_init_pending(void)
{
    static const unsigned backoff_ms[] = {100, 500, 2000};
    if (!init_pending || (retry_count && board_imu_retry_ticks() > 0))
        return;
    init_pending = false;
    board_set_imu_power(true);
    board_i2c2_lock();
    bool found = !a3 || (i2c2_mutex_ready && open_i2c2() && identify_imu());
    ready = found && configure_imu();
    if (ready)
        imu_int1_wired = probe_imu_int1();
    board_i2c2_unlock();
    if (ready && imu_int1_wired)
        board_power_usb_changed();
    board_imu_stop();
    if (!ready && a3 && retry_count < sizeof(backoff_ms) / sizeof(backoff_ms[0]))
    {
        retry_at = rt_tick_get() + rt_tick_from_millisecond(backoff_ms[retry_count]);
        ++retry_count;
        init_pending = true;
    }
    rt_kprintf("VoiceStick IMU ready %u (INT1->PA39 %u)\n", ready, imu_int1_wired);
}

bool board_imu_ready(void)
{
    return ready;
}

bool board_imu_int1_connected(void)
{
    return imu_int1_wired;
}

void board_imu_power_down(void)
{
    if (revision != BOARD_A1 || board_imu_on_vout1())
        return;
    board_i2c2_lock();
    /* Release the I2C pull-ups before removing the peripheral supply. */
    HAL_PIN_Set_Analog(PAD_PA41, 1);
    HAL_PIN_Set_Analog(PAD_PA42, 1);
    i2c_parked = true;
    /* INT1 wiring is independent of the power domain. */
    if (a3 || !imu_int1_wired)
        needs_init = true;
    board_i2c2_unlock();
}

static bool imu_config_retained(void)
{
    /* A single status read catches a reset even when I2C still responds.
     * The initialization path itself handles the post-upload wait. */
    uint8_t status = 0;
    return bmi2_get_regs(BMI2_INTERNAL_STATUS_ADDR, &status, 1, &sensor) == BMI2_OK &&
           (status & BMI2_CONFIG_LOAD_STATUS_MASK) == BMI2_CONFIG_LOAD_SUCCESS;
}

static bool start_imu_locked(unsigned hz, bool gyro)
{
    if (i2c_parked && !needs_init)
    {
        HAL_PIN_Set(PAD_PA41, I2C2_SCL, PIN_PULLUP, 1);
        HAL_PIN_Set(PAD_PA42, I2C2_SDA, PIN_PULLUP, 1);
        i2c_parked = false;
    }
    if (needs_init && !configure_imu())
        return false;
    i2c_parked = false;
    with_gyro = gyro;
    uint8_t count = gyro ? 2 : 1;
    struct bmi2_sens_config cfg[2] = {{.type = BMI2_ACCEL}, {.type = BMI2_GYRO}};
    if (bmi2_set_adv_power_save(0, &sensor) != BMI2_OK ||
        bmi270_get_sensor_config(cfg, count, &sensor) != BMI2_OK)
        return false;
    cfg[0].cfg.acc.range = BMI2_ACC_RANGE_4G;
    cfg[0].cfg.acc.odr = hz == 50 ? BMI2_ACC_ODR_50HZ : BMI2_ACC_ODR_100HZ;
    cfg[1].cfg.gyr.range = BMI2_GYR_RANGE_2000;
    cfg[1].cfg.gyr.odr = hz == 50 ? BMI2_GYR_ODR_50HZ : BMI2_GYR_ODR_100HZ;
    return bmi270_set_sensor_config(cfg, count, &sensor) == BMI2_OK &&
           bmi270_sensor_enable(sensors, count, &sensor) == BMI2_OK;
}

bool board_imu_start(unsigned hz, bool gyro)
{
    if (!ready)
        return false;
    rt_tick_t started = rt_tick_get();
    board_set_imu_power(true);
    board_i2c2_lock();
    if (board_imu_on_vout1() && !needs_init && !imu_config_retained())
        needs_init = true;
    bool tried_reinit = needs_init;
    bool ok = start_imu_locked(hz, gyro);
    imu_started = started;
    reloaded = tried_reinit || !ok;
    if (!ok && !tried_reinit)
    {
        /* Recover from an unexpected BMI270 reset or transient I2C glitch. */
        needs_init = true;
        ok = start_imu_locked(hz, gyro);
    }
    if (!ok)
        needs_init = true;
    first_sample_pending = a3 && ok;
    board_i2c2_unlock();
    if (ok)
        return true;
    board_imu_stop();
    return false;
}

/* +X right, +Y away from USB, +Z out of the front face. Moving U7 to
 * the back mirrors the footprint across handheld X and reverses Z. */
static void to_handheld_axes(int16_t out[3], const struct bmi2_sens_axes_data *raw)
{
    out[0] = a3 ? raw->y : (raw->y == INT16_MIN ? INT16_MAX : (int16_t)(-raw->y));
    out[1] = raw->x;
    out[2] = !a3 ? raw->z : (raw->z == INT16_MIN ? INT16_MAX : (int16_t)(-raw->z));
}

bool board_imu_sample(int16_t axes[6])
{
    struct bmi2_sens_data data;
    board_i2c2_lock();
    bool ok = bmi2_get_sensor_data(&data, &sensor) == BMI2_OK && (data.status & BMI2_DRDY_ACC);
    bool first = ok && first_sample_pending;
    bool cold = reloaded;
    rt_tick_t elapsed = first ? rt_tick_get() - imu_started : 0;
    if (first)
        first_sample_pending = false;
    board_i2c2_unlock();
    if (!ok)
        return false;
    if (first)
        rt_kprintf("VoiceStick IMU first acc %u ticks at %u Hz reload=%u\n",
                   (unsigned)elapsed, (unsigned)RT_TICK_PER_SECOND, (unsigned)cold);
    to_handheld_axes(axes, &data.acc);
    if (with_gyro)
        to_handheld_axes(axes + 3, &data.gyr);
    return true;
}

void board_imu_stop(void)
{
    if (ready)
    {
        board_i2c2_lock();
        if (!needs_init)
        {
            bmi270_sensor_disable(sensors, 2, &sensor);
            bmi2_set_adv_power_save(1, &sensor);
        }
        board_i2c2_unlock();
    }
    board_set_imu_power(false);
}
