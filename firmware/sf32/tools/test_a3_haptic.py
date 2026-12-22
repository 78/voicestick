"""Run the actual haptic dispatch against a failed probe, then a recovery."""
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
struct rt_event { int dummy; };
enum { PAD_PA06=6, GPIO_A6=6, PAD_PA24=24, GPIO_A24=24, PAD_PA25=25,
       GPIO_A25=25, PIN_LOW=0, PIN_HIGH=1, PIN_NOPULL, PIN_PULLUP,
       PIN_MODE_INPUT_PULLUP, PIN_MODE_OUTPUT };
static unsigned probes, legacy, hits, power, modes, parked, writes;
static bool aw86224_probe_and_init(void) { return ++probes > 1; }
static void rt_thread_mdelay(int ms) { assert(ms == 4); }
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
static void drv8837_execute(int f,int d,int t,int b,int g) { assert(power); ++legacy; }
"""
test = r"""
int main(void) {
    board_haptic_init();
    haptic_execute(170, 80, 20, 2, 0);
    assert(probes == 1 && !power && !hits);
#ifdef VS_A3_AW86224_ONLY
    assert(modes == 1 && parked == ((1u<<24) | (1u<<25)) && !writes && !legacy);
    assert(drv_kind == HAPTIC_DRV_UNKNOWN);
    haptic_execute(170, 80, 20, 2, 0);
    haptic_execute(170, 80, 20, 2, 0);
    assert(probes == 2 && hits == 2 && !legacy && !power);
#else
    assert(modes == 3 && !parked && writes && legacy == 1 && !power);
#endif
}
"""
code = (stub + src[src.index("#define HAPTIC_PIN_INTN"):src.index("static bool aw_write_u8")]
        + src[src.index("static void haptic_execute("):src.index("static void haptic_worker(")]
        + src[src.index("void board_haptic_init("):src.index("    if (!worker_started)")]
        + "}\n" + test)
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / "haptic"
    for flags in ([], ["-DVS_A3_AW86224_ONLY=1"]):
        subprocess.run(["cc", "-std=c11", "-Werror", *flags, "-x", "c", "-", "-o", exe],
                       input=code, text=True, check=True)
        subprocess.run([exe], check=True)
print("Haptic probe, retry, pin configuration and legacy fallback passed")
