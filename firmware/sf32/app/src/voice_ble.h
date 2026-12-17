#pragma once

void voice_ble_init(void);
/* Set by the SDK overlay after installing the matching A3 controller fix. */
int voice_controller_fast_tx_installed(void);
void voice_ble_reset_window(void);
#include <rtthread.h>
void voice_ble_poll(void);
rt_int32_t voice_ble_setup_wait(void);
void voice_ble_pair(void);

#include <stdbool.h>
#include <stdint.h>
bool voice_ble_set_window(unsigned interval_ms, unsigned lease_ms);
bool voice_ble_notify(bool control, const uint8_t *frame, uint16_t length);
bool voice_ble_notify_ota(const uint8_t *frame, uint16_t length);
enum voice_wake_window { VOICE_WAKE_OFF, VOICE_WAKE_BUTTON, VOICE_WAKE_AUDIO_END };
void voice_ble_wake_window(enum voice_wake_window window);
bool voice_ble_stream_ready(uint16_t size);
uint16_t voice_ble_stream_mtu(void);
bool voice_ble_connected(void);
bool voice_ble_advertising_idle(void);
bool voice_ble_ready(void);
void voice_ble_pair_button(void);
const char *voice_ble_uuid(void);
void voice_ble_status(uint8_t status[12]);
bool voice_ble_pairing(void);
void voice_ble_link_parameters(uint16_t out[5]);
rt_int32_t voice_ble_window_wait(void);
