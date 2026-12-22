#pragma once
#include <stdbool.h>
#include <stdint.h>

struct battery_state
{
    uint8_t percent;
    bool charging;
    bool usb;
    bool valid;
};

void board_power_init(void);
void board_power_usb_changed(void);
uint32_t board_deep_sleep_ticks(void);
struct battery_state board_battery(void);
bool board_usb_powered(void);
bool board_low_battery(void);
void board_refresh_peripheral_power(void);
void board_set_mic_power(bool active);
void board_set_imu_power(bool active);
void board_set_haptic_power(bool active);
void board_set_led_power(bool active);
