#pragma once

#include <stdint.h>
#include <stdbool.h>

/* Desktop clients send up to 244 image bytes after a 12-byte DATA header. */
enum { VOICE_OTA_MAX_FRAME = 12 + 244 };

bool voice_ota_init(void);
bool voice_ota_receive(uint32_t session, const uint8_t *data, uint16_t len);
bool voice_ota_active(void);
bool voice_ota_committed(void);
void voice_ota_poll(uint32_t session);
