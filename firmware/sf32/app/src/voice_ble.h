#pragma once

void voice_ble_init(void);
#include <rtthread.h>
void voice_ble_poll(void);
rt_int32_t voice_ble_setup_wait(void);
void voice_ble_pair(void);

#include <stdbool.h>
#include <stdint.h>
bool voice_ble_notify(bool control, const uint8_t *frame, uint16_t length);
bool voice_ble_notify_ota(const uint8_t *frame, uint16_t length);
void voice_ble_wake_window(bool enable);
bool voice_ble_stream_ready(uint16_t size);
bool voice_ble_connected(void);
bool voice_ble_advertising_idle(void);
bool voice_ble_ready(void);
void voice_ble_pair_button(void);
const char *voice_ble_uuid(void);
void voice_ble_status(uint8_t status[12]);
bool voice_ble_pairing(void);
void voice_ble_link_parameters(uint16_t out[5]);
bool voice_ble_waking_link(void);
