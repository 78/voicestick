"""Exercise the actual A3 LED and peripheral power logic with a host PWM stub."""
from pathlib import Path
import subprocess
import tempfile

sf = Path(__file__).resolve().parents[1]
def excerpt(file, start, end):
    src = (sf / file).read_text()
    return src[src.index(start):src.index(end, src.index(start))]

stub = r'''
#include <stdint.h>
struct rt_mutex {int held;};
#define RT_WAITING_FOREVER -1
#define rt_mutex_take(p,t) assert(!(p)->held++)
#define rt_mutex_release(p) assert((p)->held-- == 1)
#include <stdbool.h>
#include <assert.h>
#include <stdio.h>
#include "rgb_breathe.h"
static bool board_is_a3(void) { return true; }
static bool board_imu_on_vout1(void) {
#ifdef VS_IMU_ON_VOUT1
    return true;
#else
    return false;
#endif
}

typedef int rt_device_t;
typedef unsigned rt_tick_t;
enum { RT_TICK_PER_SECOND=1000, PMU_PERI_LDO3_3V3, PWM_CMD_SET_COLOR, RT_EOK=0 };
static bool usb, out = true;
static int frames;
static uint32_t pixel;
static bool board_usb_powered(void){return usb;}
static void board_imu_power_down(void){}
static void HAL_PMU_ConfigPeriLdo(int rail, bool on, bool wait){
    assert(rail==PMU_PERI_LDO3_3V3);
    out=on;
    if (!on) pixel=0;
}
static void rt_thread_mdelay(int ms){assert(ms>=1 && out);}
struct rt_rgbled_configuration {uint32_t color_rgb;};
static int rt_device_control(rt_device_t dev, int cmd, struct rt_rgbled_configuration *c){
    assert(out && dev && cmd==PWM_CMD_SET_COLOR);
    ++frames;
    pixel=c->color_rgb;
    return RT_EOK;
}
'''
test = r'''
int main(void){
    power_mutex_ready=true;
    for (int i=0;i<32;++i){
        usb=!!(i&1);
        board_set_mic_power(i&2);
        board_set_imu_power(i&4);
        board_set_haptic_power(i&8);
        board_set_led_power(i&16);
#ifdef VS_IMU_ON_VOUT1
        assert(out==((i & ~4)!=0));
#else
        assert(out==(i!=0));
#endif
    }
    usb=false;
    board_set_mic_power(false);
    board_set_imu_power(false);
    board_set_haptic_power(false);
    board_set_led_power(false);
    assert(!out);
    led.shown=0;
    render_board_led(LED_PAIRING,0);
    assert(pixel && out);
    render_board_led(LED_PAIRING,100);
    assert(out && !pixel);
    render_board_led(LED_PAIRING,1600);
    assert(out && pixel);
    render_board_led(LED_READY,1700);
    assert(!out);
    led.host_rgb=0x070000;
    led.shown=led.host_rgb;
    int old=frames;
    render_board_led(LED_HOST,1800);
    assert(out && frames==old+1 && pixel==led.host_rgb);
    render_board_led(LED_HOST,1801);
    assert(frames==old+1);
    board_set_mic_power(true);
    led.host_rgb=0;
    render_board_led(LED_HOST,1900);
    assert(out && !pixel);
    board_set_mic_power(false);
    assert(!out);
    render_board_led(LED_BOOT,2000);
    assert(out && pixel);
    render_board_led(LED_OFF,2101);
    assert(!out && !pixel);
    puts("PASS: 32 supply combinations, dark frames, cached color, shared microphone power, boot and off.");
}
'''
with tempfile.TemporaryDirectory() as directory:
    c = Path(directory)/'test.c'
    c.write_text(stub + excerpt('app/src/board_power.c', 'static struct rt_mutex power_mutex', 'struct battery_state board_battery(')
                 + excerpt('common/status_led.h', 'enum led_scene', 'static inline void status_led_init')
                 + 'static struct status_led led = {.device=1};\n'
                 + excerpt('app/src/board_a0.c', 'static void render_board_led(', 'void board_a0_init(') + test)
    exe=c.with_suffix('')
    for flags in ([], ['-DVS_IMU_ON_VOUT1=1']):
        subprocess.run(['cc','-std=c11',*flags,'-I',str(sf.parent/'common'),str(c),'-o',str(exe)],check=True)
        subprocess.run([str(exe)],check=True)
