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
static bool ready, with_gyro, init_pending, needs_init;
static rt_tick_t last_probe;
static bool probed;

enum board_revision board_revision(void)
{
    return revision;
}

struct rt_i2c_bus_device *board_i2c2_bus(void)
{
    if (revision != BOARD_A1 || !bus)
        return NULL;
    HAL_PIN_Set(PAD_PA41, I2C2_SCL, PIN_PULLUP, 1);
    HAL_PIN_Set(PAD_PA42, I2C2_SDA, PIN_PULLUP, 1);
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

void board_probe(void)
{
    if (revision || (probed && rt_tick_get() - last_probe < RT_TICK_PER_SECOND))
        return;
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
    if (ack == 1)
    {
        bus = rt_i2c_bus_device_find("i2c2");
        struct rt_i2c_configuration config = {.max_hz = 400000, .timeout = 200};
        if (!bus || rt_device_open((rt_device_t)bus, RT_DEVICE_FLAG_RDWR) != RT_EOK)
            return;
        if (rt_i2c_configure(bus, &config) != RT_EOK)
        {
            rt_device_close((rt_device_t)bus);
            return;
        }
        HAL_PIN_Set(PAD_PA41, I2C2_SCL, PIN_PULLUP, 1);
        HAL_PIN_Set(PAD_PA42, I2C2_SDA, PIN_PULLUP, 1);
        uint8_t id;
        if (read_reg(0x00, &id, 1, NULL) == 0 && id == BMI270_CHIP_ID)
        {
            if (!i2c2_mutex_ready && rt_mutex_init(&i2c2_mutex, "vs_i2c2", RT_IPC_FLAG_PRIO) == RT_EOK)
                i2c2_mutex_ready = true;
            revision = BOARD_A1;
            sensor.intf = BMI2_I2C_INTF;
            sensor.intf_ptr = bus;
            sensor.read = read_reg;
            sensor.write = write_reg;
            sensor.delay_us = delay_us;
            sensor.read_write_len = 32;
            init_pending = true;
        }
        else
        {
            rt_device_close((rt_device_t)bus);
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

/* Load the BMI270 configuration from the app loop, after USB startup. */
void board_imu_init_pending(void)
{
    if (!init_pending)
        return;
    init_pending = false;
    board_set_imu_power(true);
    ready = configure_imu();
    board_imu_stop();
    rt_kprintf("VoiceStick IMU ready %u\n", ready);
}

bool board_imu_ready(void)
{
    return ready;
}

void board_imu_power_down(void)
{
    if (revision != BOARD_A1)
        return;
    board_i2c2_lock();
    /* Release the I2C pull-ups before removing the sensor supply. */
    HAL_PIN_Set_Analog(PAD_PA41, 1);
    HAL_PIN_Set_Analog(PAD_PA42, 1);
    needs_init = true;
    board_i2c2_unlock();
}

static bool start_imu_locked(unsigned hz, bool gyro)
{
    if (needs_init && !configure_imu())
        return false;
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
    board_set_imu_power(true);
    board_i2c2_lock();
    bool tried_reinit = needs_init;
    bool ok = start_imu_locked(hz, gyro);
    if (!ok && !tried_reinit)
    {
        /* Recover from an unexpected BMI270 reset or transient I2C glitch. */
        needs_init = true;
        ok = start_imu_locked(hz, gyro);
    }
    if (!ok)
        needs_init = true;
    board_i2c2_unlock();
    if (ok)
        return true;
    board_imu_stop();
    return false;
}

/* Standard handheld right-handed frame: +X right, +Y up (away from USB), +Z out
 * of the front face. On SF32, raw BMI270 +X points up, +Y points left, +Z points
 * out of the front, so handheld = (-raw_y, raw_x, raw_z). */
static void to_handheld_axes(int16_t out[3], const struct bmi2_sens_axes_data *raw)
{
    out[0] = raw->y == INT16_MIN ? INT16_MAX : (int16_t)(-raw->y);
    out[1] = raw->x;
    out[2] = raw->z;
}

bool board_imu_sample(int16_t axes[6])
{
    struct bmi2_sens_data data;
    board_i2c2_lock();
    bool ok = bmi2_get_sensor_data(&data, &sensor) == BMI2_OK && (data.status & BMI2_DRDY_ACC);
    board_i2c2_unlock();
    if (!ok)
        return false;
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
