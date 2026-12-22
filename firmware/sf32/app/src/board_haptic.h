#pragma once
#include <stdint.h>

void board_haptic_init(void);
void board_haptic_boot_once(void);
void board_haptic_play(uint16_t freq_hz, uint16_t duty_pct, uint16_t duration_ms,
                       uint16_t brake_half_cycles);
void board_haptic_trigger(uint16_t freq_hz, uint16_t duty_pct, uint16_t duration_ms,
                          uint16_t brake_half_cycles);
