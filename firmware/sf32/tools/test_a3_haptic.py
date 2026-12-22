"""Exercise boot feedback, AW86224 calibration, probe recovery and legacy dispatch."""
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1] / "app/src/board_haptic.c").read_text()
# Keep the board-specific pins, driver selection, initialization and play path.
# Stub the bus, timing and RTOS, and skip starting the background worker.
stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
typedef size_t rt_size_t;
struct rt_event { int dummy; };
struct rt_i2c_bus_device { int dummy; };
enum { PAD_PA06=6, GPIO_A6=6, PAD_PA24=24, GPIO_A24=24, PAD_PA25=25,
       GPIO_A25=25, PIN_LOW=0, PIN_HIGH=1, PIN_NOPULL, PIN_PULLUP,
       PIN_MODE_INPUT_PULLUP, PIN_MODE_OUTPUT };
static unsigned probes, legacy, hits, power, modes, parked, writes;
static bool available, low, present, locked;
static unsigned bursts, events;
static bool board_i2c2_ready(void) { return available; }
static bool board_low_battery(void) { return low; }
static void board_i2c2_lock(void) { assert(!locked); locked = true; }
static void board_i2c2_unlock(void) { assert(locked); locked = false; }
static struct rt_i2c_bus_device dev;
static struct rt_i2c_bus_device *board_i2c2_bus(void) { assert(locked && power); return &dev; }
static int rt_i2c_mem_read(void *bus,int addr,int reg,int bits,uint8_t *buf,int len) {
    assert(locked && addr == 0x58);
    if (reg == 0x04) ++probes;
    if (!present) return 0;
    for (int i=0;i<len;++i) buf[i]=0;
    return len;
}
static int rt_i2c_mem_write(void *bus,int addr,int reg,int bits,uint8_t *buf,int len) {
    assert(locked && addr == 0x58 && present);
    if (reg == 0x09 && *buf == 1) ++bursts;
    return len;
}
static void rt_event_send(struct rt_event *event, unsigned flags) { assert(flags == 2); ++events; }
#define rt_kprintf(...) ((void)0)
static void rt_thread_mdelay(int ms) { assert(ms == 4 || ms == 2); }
static void board_set_haptic_power(bool on) { assert(power != on); power = on; }
static void aw86224_execute(int f, int d, int t, int g) { assert(power); ++hits; }
#ifdef VS_A3_AW86224_ONLY
static bool board_is_a3(void) {return true;}
static void HAL_PIN_Set_Analog(int pin,int bank) {
    assert(bank == 1 && (pin == 24 || pin == 25)); parked |= 1u << pin;
}
static void HAL_PIN_Set(int pin,int mux,int pull,int bank) {
    assert(pin == 6 && mux == GPIO_A6 && pull == PIN_PULLUP && bank == 1);
}
static void rt_pin_mode(int pin,int mode) {
    assert(pin == 6 && mode == PIN_MODE_INPUT_PULLUP); ++modes;
}
#else
static bool board_is_a3(void) {return false;}
static void HAL_PIN_Set_Analog(int pin,int bank) {assert(false);}
static void HAL_PIN_Set(int pin,int mux,int pull,int bank) { assert(pin == mux); }
static void rt_pin_mode(int pin,int mode) { assert(mode == PIN_MODE_OUTPUT); ++modes; }
#endif
static void rt_pin_write(int pin,int level) { ++writes; }
static void haptic_coast(void) {}
static void drv8837_execute(int f,int d,int t,int b,int g) {
    assert(power && f == 170 && b == 2);
    assert((d == 60 && t == 30) || (d == 80 && t == 20));
    ++legacy;
}
"""
test = r"""
int main(int argc, char **argv) {
    board_haptic_init();
    if (argc > 1) {
        present = argv[1][0] == 'a';
        low = argv[1][0] == 'l';
        worker_started = argv[1][0] == 'w';
        board_haptic_boot_once();
        assert(!events && !power && !probes);
        available = true;
        for (int i=0;i<10;++i) board_haptic_boot_once();
        if (worker_started) {
            assert(events == 1 && !probes);
            return 0;
        }
        assert(!power && !locked && !hits && probes == !low);
        assert(bursts == present);
        assert(legacy == (!present && !low && !board_is_a3()));
        if (!low) {
            present = true;
            haptic_execute(170, 80, 20, 2, 0);
            assert(hits == 1 && bursts == 1 && !power && !locked);
        }
        return 0;
    }
    haptic_execute(170, 80, 20, 2, 0);
    assert(probes == 1 && !power && !hits);
#ifdef VS_A3_AW86224_ONLY
    assert(modes == 1 && parked == ((1u<<24) | (1u<<25)) && !writes && !legacy);
    assert(drv_kind == HAPTIC_DRV_UNKNOWN);
    present = true;
    haptic_execute(170, 80, 20, 2, 0);
    haptic_execute(170, 80, 20, 2, 0);
    assert(probes == 2 && hits == 2 && !legacy && !power);
#else
    assert(modes == 3 && !parked && writes && legacy == 1 && !power);
#endif
}
"""
code = (stub + src[src.index("#define HAPTIC_PIN_INTN"):src.index("static void aw86224_execute(")]
        + src[src.index("static void haptic_execute("):src.index("static void haptic_worker(")]
        + src[src.index("void board_haptic_init("):src.index("    if (!worker_started)")]
        + "}\n" + test)
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / "haptic"
    for flags in ([], ["-DVS_A3_AW86224_ONLY=1"]):
        subprocess.run(["cc", "-std=c11", "-Werror", *flags, "-x", "c", "-", "-o", exe],
                       input=code, text=True, check=True)
        subprocess.run([exe], check=True)
        for scenario in ("aw", "missing", "low", "worker"):
            subprocess.run([exe, scenario], check=True)
print("PASS: single boot tap, calibration, low battery, probe retry, pin configuration and legacy fallback")
