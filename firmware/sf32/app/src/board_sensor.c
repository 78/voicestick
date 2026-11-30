#include <rtthread.h>
#include <rtdevice.h>
#include <board.h>
#include "bmi270.h"
#include "board_sensor.h"

enum { SCL = 41, SDA = 42, ADDRESS = 0x68 };
static enum board_revision revision;
static struct rt_i2c_bus_device *bus;
static struct bmi2_dev sensor;
static const uint8_t sensors[] = { BMI2_ACCEL, BMI2_GYRO };
static bool ready, with_gyro;
static rt_tick_t last_probe;
static bool probed;

enum board_revision board_revision(void)
{
    return revision;
}

/* During detection each pin is either grounded or released with a weak pull-up.
 * On A0 both wires can be connected directly to ground by the side buttons. */
static void line(int pin, bool release)
{
    if (!release)
        rt_pin_write(pin, PIN_LOW);
    rt_pin_mode(pin, release ? PIN_MODE_INPUT_PULLUP : PIN_MODE_OUTPUT_OD);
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
        revision = BOARD_A0;
    if (ack == 1)
    {
        bus = rt_i2c_bus_device_find("i2c2");
        struct rt_i2c_configuration config = {.max_hz = 400000, .timeout = 20};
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
            revision = BOARD_A1;
            sensor.intf = BMI2_I2C_INTF;
            sensor.intf_ptr = bus;
            sensor.read = read_reg;
            sensor.write = write_reg;
            sensor.delay_us = delay_us;
            sensor.read_write_len = 32;
            ready = bmi270_init(&sensor) == BMI2_OK;
            if (ready)
                board_imu_stop();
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
        rt_kprintf("VoiceStick board A%u, imu %u\n", revision == BOARD_A1, ready);
    }
}

bool board_imu_ready(void)
{
    return ready;
}

bool board_imu_start(unsigned hz, bool gyro)
{
    if (!ready)
        return false;
    with_gyro = gyro;
    uint8_t count = gyro ? 2 : 1;
    struct bmi2_sens_config cfg[2] = {{.type = BMI2_ACCEL}, {.type = BMI2_GYRO}};
    if (bmi2_set_adv_power_save(0, &sensor) != BMI2_OK ||
        bmi270_get_sensor_config(cfg, count, &sensor) != BMI2_OK)
        goto fail;
    cfg[0].cfg.acc.range = BMI2_ACC_RANGE_4G;
    cfg[0].cfg.acc.odr = hz == 50 ? BMI2_ACC_ODR_50HZ : BMI2_ACC_ODR_100HZ;
    cfg[1].cfg.gyr.range = BMI2_GYR_RANGE_2000;
    cfg[1].cfg.gyr.odr = hz == 50 ? BMI2_GYR_ODR_50HZ : BMI2_GYR_ODR_100HZ;
    if (bmi270_set_sensor_config(cfg, count, &sensor) == BMI2_OK &&
        bmi270_sensor_enable(sensors, count, &sensor) == BMI2_OK)
        return true;
fail:
    board_imu_stop();
    return false;
}

bool board_imu_sample(int16_t axes[6])
{
    struct bmi2_sens_data data;
    if (bmi2_get_sensor_data(&data, &sensor) != BMI2_OK || !(data.status & BMI2_DRDY_ACC))
        return false;
    axes[0] = data.acc.x;
    axes[1] = data.acc.y;
    axes[2] = data.acc.z;
    if (with_gyro)
    {
        axes[3] = data.gyr.x;
        axes[4] = data.gyr.y;
        axes[5] = data.gyr.z;
    }
    return true;
}

void board_imu_stop(void)
{
    if (ready)
    {
        bmi270_sensor_disable(sensors, 2, &sensor);
        bmi2_set_adv_power_save(1, &sensor);
    }
}
