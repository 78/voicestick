#pragma once
#include <stdbool.h>
#include <stdint.h>

bool voice_rpc_init(void);
bool voice_rpc_receive(uint32_t session, const uint8_t *frame, uint16_t length);
void voice_rpc_poll(uint32_t session, uint16_t mtu);
void voice_rpc_buttons(uint32_t mask);
bool voice_rpc_imu_active(void);
bool voice_rpc_game_imu_active(void);
void voice_rpc_close_for(const char *reason);
bool voice_rpc_pending(void);
