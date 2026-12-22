"""Exercise the shared 8 MiB board detector and retry deadlines without a board."""
from pathlib import Path
import subprocess
import tempfile

src = Path(__file__).resolve().parents[1] / 'app/src'


def excerpt(name, first, end=None):
    code = (src / ('board_' + name)).read_text()
    start = code.index(first)
    stop = code.index(end, start) if end else code.index('\n}', start) + 2
    return code[start:stop] + '\n'


stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t rt_tick_t;
typedef struct rt_i2c_bus_device *rt_device_t;
struct rt_i2c_bus_device { int dummy; };
struct rt_i2c_configuration { int max_hz, timeout; };
struct rt_mutex { int dummy; };
enum { PIN_LOW=0, PIN_HIGH=1, PIN_MODE_INPUT_PULLUP, PIN_MODE_INPUT,
       PAD_PA33, PIN_PULLUP, PIN_NOPULL, RT_TICK_PER_SECOND=1000,
       BMI270_CHIP_ID=36, BMI2_I2C_INTF, RT_WAITING_FOREVER=-1, RT_EOK=0 };
static bool strap, parked, cable, locked, ready, imu_int1_wired;
static bool i2c2_mutex_ready, init_pending, supply, config_ok;
static int mock_ack, ack_calls, samples, pa44_mode, reads, attempts, buttons[4];
static struct rt_i2c_bus_device mock_device, *bus;
static uint32_t tick;
static int write_reg, delay_us;
static struct { int intf, write, delay_us, read_write_len; void *intf_ptr;
    int (*read)(int,uint8_t*,int,void*); } sensor;
static int read_reg(int reg, uint8_t *id, int len, void *ctx) {
    assert(bus && (!strap || locked));
    ++reads;
    *id = BMI270_CHIP_ID;
    return mock_ack == 1 ? 0 : -1;
}
static int rt_pin_read(int pin) {
    if (pin == 33) {assert(!parked); ++samples; return !strap;}
    assert(pin == 44);
    return !cable;
}
static void rt_pin_mode(int pin, int mode) {
    if (pin == 33) assert(mode == PIN_MODE_INPUT_PULLUP);
    else {assert(pin == 44); pa44_mode = mode;}
}
#define HAL_PIN_Set(...) ((void)0)
#define HAL_PIN_Set_Analog(p,b) do {assert((p)==PAD_PA33 && samples==3); parked=true;} while(0)
#define HAL_Delay_us(n) ((void)0)
#define rt_tick_get() tick
#define rt_tick_from_millisecond(ms) (ms)
#define rt_thread_mdelay(ms) (tick+=(ms))
#define address_ack() (++ack_calls,mock_ack)
#define rt_i2c_bus_device_find(n) (&mock_device)
#define rt_device_open(...) RT_EOK
#define rt_device_close(...) ((void)0)
#define rt_i2c_configure(...) RT_EOK
#define rt_mutex_init(...) RT_EOK
#define rt_kprintf(...) ((void)0)
#define line(...) ((void)0)
#define board_i2c2_lock() do {assert(!locked); locked=true;} while(0)
#define board_i2c2_unlock() do {assert(locked); locked=false;} while(0)
#define probe_imu_int1() true
#define board_power_usb_changed() ((void)0)
#define rt_mutex_take(...) ((void)0)
#define rt_mutex_release(...) ((void)0)
#define board_imu_power_down() ((void)0)
#define HAL_PMU_ConfigPeriLdo(rail,on,wait) (supply=(on))
static bool configure_imu(void) { assert(locked); ++attempts; return config_ok; }
"""
parts = [
    excerpt('sensor.h', 'enum board_revision {', 'enum board_revision board_revision('),
    'static enum board_revision revision;\n',
    excerpt('sensor.c', 'static bool a3;', 'struct rt_i2c_bus_device *board_i2c2_bus'),
    excerpt('sensor.c', 'bool board_is_a3(', 'static bool configure_imu('),
    excerpt('power.c', 'bool board_usb_powered(', 'void board_set_mic_power('),
    'static void board_imu_stop(void) {board_set_imu_power(false);}\n',
    excerpt('sensor.c', 'int32_t board_imu_retry_ticks(', 'bool board_imu_ready('),
    excerpt('a0.c', 'unsigned board_button_count('),
]
test = r"""
static void boot(bool id, int response, bool usb) {
    strap=id; mock_ack=response; cable=usb;
    parked=ready=imu_int1_wired=init_pending=i2c2_mutex_ready=probed=false;
    config_ok=peripheral_powered=supply=true;
    retry_count=ack_calls=samples=reads=attempts=pa44_mode=0;
    bus=NULL; revision=BOARD_PENDING; tick=UINT32_MAX-75;
    board_probe();
    assert(parked && board_is_a3()==strap);
    board_refresh_peripheral_power();
}
int main(void) {
    for (int usb=0; usb<2; ++usb) for (int response=-1; response<=1; ++response) {
        boot(true,response,usb);
        assert(!ack_calls && !reads && board_button_count()==2);
        assert(pa44_mode==PIN_MODE_INPUT_PULLUP && board_imu_on_vout1());
        assert(board_usb_powered()==usb && supply==usb);
        board_imu_init_pending();
        assert(ready==(response==1) && reads==1 && !locked);
        cable=!usb;
        board_refresh_peripheral_power();
        assert(board_usb_powered()==!usb && supply==!usb);
        if (!ready) {
            assert(board_imu_retry_ticks()==100);
            mock_ack=1; tick+=99; board_imu_init_pending(); assert(reads==1);
            ++tick; board_imu_init_pending(); assert(ready && reads==2);
        }
        board_probe();
        assert(!ack_calls && samples==3 && board_imu_retry_ticks()==-1);
    }
    boot(true,1,false);
    config_ok=false;
    int delays[]={100,500,2000};
    for(int i=0;i<3;++i) {
        board_imu_init_pending();
        assert(board_imu_retry_ticks()==delays[i] && !ready);
        tick+=delays[i];
    }
    for(int i=0;i<10;++i) {board_imu_init_pending(); tick+=5000;}
    assert(attempts==4 && !supply && board_imu_retry_ticks()==-1);
    config_ok=true; board_imu_retry_on_release(); tick+=100;
    board_imu_init_pending();
    assert(attempts==5 && ready && !supply);
    boot(false,1,false);
    assert(!board_imu_on_vout1() && revision==BOARD_A1 && ack_calls==1);
    board_imu_init_pending(); assert(ready && board_button_count()==2);
    boot(false,0,false);
    assert(revision==BOARD_A0 && board_button_count()==4 && pa44_mode==PIN_MODE_INPUT);
    puts("PASS: PA33 ID, USB polarity and idle rail, missing/stuck IMU, recovery, tick wrap, retry limit, legacy paths");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'probe'
    subprocess.run(['cc', '-std=c11', '-Werror', '-x', 'c', '-', '-o', exe],
                   input=stub + ''.join(parts) + test, text=True, check=True)
    subprocess.run([exe], check=True)
