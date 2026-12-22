"""Host regression for the A3 rail policy and rear IMU transform."""
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1] / "app/src/board_sensor.c").read_text()
stub = r"""
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
static bool board_imu_on_vout1(void) {
#ifdef VS_IMU_ON_VOUT1
    return true;
#else
    return false;
#endif
}
#ifdef VS_A3_BOTTOM_IMU
static bool a3 = true;
#else
static bool a3;
#endif
enum { BOARD_A1, PAD_PA41, PAD_PA42 };
static int revision = BOARD_A1, pins, locked;
static bool imu_int1_wired, needs_init, i2c_parked;
static void board_i2c2_lock(void) { assert(!locked++); }
static void board_i2c2_unlock(void) { assert(locked-- == 1); }
static void HAL_PIN_Set_Analog(int pin, int bank) {
    assert(locked && bank == 1);
    pins |= (1 << pin);
}
#ifdef VS_IMU_ON_VOUT1
typedef unsigned rt_tick_t;
static rt_tick_t imu_started;
static bool first_sample_pending, reloaded, ready = true;
static int reads, attempts, reloads, read_error, sensor, fail_once;
static uint8_t internal_status = 1;
enum { BMI2_OK=0, BMI2_INTERNAL_STATUS_ADDR=0x21,
       BMI2_CONFIG_LOAD_STATUS_MASK=15, BMI2_CONFIG_LOAD_SUCCESS=1 };
static int bmi2_get_regs(int reg, uint8_t *value, int size, int *device) {
    assert(locked && reg == 0x21 && size == 1 && device == &sensor);
    ++reads;
    *value = internal_status;
    return read_error;
}
static bool start_imu_locked(unsigned hz, bool gyro) {
    assert(locked);
    ++attempts;
    if (needs_init) ++reloads;
    needs_init = false;
    if (fail_once) { fail_once = 0; return false; }
    return true;
}
static void board_set_imu_power(bool active) { assert(active); }
static void board_imu_stop(void) { assert(false); }
static unsigned rt_tick_get(void) { return 123; }
#endif
struct bmi2_sens_axes_data { int16_t x,y,z; };
"""
test = r"""
int main(void) {
    int16_t out[3];
    struct bmi2_sens_axes_data v = {11,22,33};
    to_handheld_axes(out,&v);
    assert(out[1] == 11);
#ifdef VS_A3_BOTTOM_IMU
    assert(out[0] == 22 && out[2] == -33);
#else
    assert(out[0] == -22 && out[2] == 33);
#endif
    v.y = v.z = INT16_MIN;
    to_handheld_axes(out,&v);
#ifdef VS_A3_BOTTOM_IMU
    assert(out[0] == INT16_MIN && out[2] == INT16_MAX);
#else
    assert(out[0] == INT16_MAX && out[2] == INT16_MIN);
#endif
    for (int wired=0; wired<=1; ++wired) {
        imu_int1_wired = wired;
        needs_init = i2c_parked = false;
        pins = 0;
        board_imu_power_down();
#ifdef VS_IMU_ON_VOUT1
        assert(!i2c_parked && !locked && !pins && !needs_init);
        needs_init = true;
        board_imu_power_down();
        assert(needs_init);
#else
        assert(i2c_parked && !locked && pins == 6);
#ifdef VS_A3_BOTTOM_IMU
        assert(needs_init);
#else
        assert(needs_init == !wired);
#endif
#endif
    }
#ifdef VS_IMU_ON_VOUT1
    needs_init = false;
    assert(board_imu_start(100,true) && !reloaded && reads == 1 && reloads == 0);
    internal_status = 0;
    assert(board_imu_start(100,true) && reloaded && reloads == 1);
    internal_status = 1;
    read_error = -1;
    assert(board_imu_start(100,true) && reloaded && reloads == 2);
    read_error = 0;
    fail_once = 1;
    assert(board_imu_start(50,false) && reloaded && reloads == 3 && attempts == 5);
    needs_init = true;
    assert(board_imu_start(100,true) && reloaded && reloads == 4 && reads == 4);
    assert(!locked && first_sample_pending);
#endif
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "imu.c"
    path.write_text(stub + src[src.index("void board_imu_power_down("):src.index("static bool imu_config_retained(")]
                    + "#ifdef VS_IMU_ON_VOUT1\n" + src[src.index("static bool imu_config_retained("):src.index("static bool start_imu_locked(")]
                    + src[src.index("bool board_imu_start("):src.index("/* +X right")] + "#endif\n"
                    + src[src.index("static void to_handheld_axes("):src.index("bool board_imu_sample(")] + test)
    exe = path.with_suffix("")
    for flags in ([], ["-DVS_A3_BOTTOM_IMU=1"], ["-DVS_A3_BOTTOM_IMU=1", "-DVS_IMU_ON_VOUT1=1"]):
        subprocess.run(["cc", "-std=c11", *flags, str(path), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
print("PASS: R11 retention, reset, read error and retry, old switched and legacy IMU, axes and saturation")
