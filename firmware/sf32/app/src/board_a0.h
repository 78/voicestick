#pragma once

void board_a0_init(void);
void board_a0_poll(void);
void board_wait_for_work(void);
void board_signal_work(void);

#include <stdbool.h>
#include <stdint.h>
bool board_has_display(void);
uint32_t board_led_color(void);
bool board_display_scene(const char *scene, const char *text);
void board_note_activity(void);
void board_factory_pass(void);
void board_battery_wait_counts(uint32_t counts[13]);
