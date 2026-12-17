#pragma once

void board_a0_init(void);
void board_a0_poll(void);
unsigned board_button_count(void);
void board_wait_for_work(void);
void board_signal_work(void);

#include <stdbool.h>
#include <stdint.h>
bool board_random_words(uint32_t *words, unsigned count);
bool board_has_display(void);
uint32_t board_led_color(void);
void board_display_rgb(uint32_t rgb, uint32_t period_ms);
bool board_display_scene(const char *scene, const char *text);
void board_factory_pass(void);
void board_battery_wait_counts(uint32_t counts[13]);
