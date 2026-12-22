#include <rtthread.h>
#include <drivers/pm.h>
#include "board_a0.h"
#include "board_haptic.h"
#include "board_sensor.h"
#include "usb_dfu.h"
#include "voice_ble.h"

int main(void)
{
    /* Let HCPU sleep between button samples; LCPU maintains the BLE link. */
    static const pm_policy_t battery_policy[] = {{5, PM_SLEEP_MODE_DEEP}};
    rt_pm_request(PM_SLEEP_MODE_IDLE);
    rt_kprintf("VoiceStick SF32 startup\n");
    board_a0_init();
    usb_dfu_poll();
    voice_ble_init();
    rt_pm_policy_register(1, battery_policy);
    rt_pm_release(PM_SLEEP_MODE_IDLE);
    while (1)
    {
        board_probe();
        usb_dfu_poll();
        board_imu_init_pending();
        /* A3 opens the shared I2C bus during the first IMU probe. */
        board_haptic_boot_once();
        voice_ble_poll();
        board_a0_poll();
        board_wait_for_work();
    }
}
