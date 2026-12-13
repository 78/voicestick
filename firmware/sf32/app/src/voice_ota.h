#pragma once

#include <stdint.h>
#include <stdbool.h>

/* Desktop clients send up to 244 image bytes after a 12-byte DATA header,
 * streaming up to one 4 KiB flash sector before awaiting progress confirmation. */
enum {
    VOICE_OTA_CHUNK_BYTES = 244,
    VOICE_OTA_MAX_FRAME = 12 + VOICE_OTA_CHUNK_BYTES,
    VOICE_OTA_WINDOW_BYTES = 4096,
};

bool voice_ota_init(void);
bool voice_ota_receive(uint32_t session, const uint8_t *data, uint16_t len);
bool voice_ota_active(void);
bool voice_ota_committed(void);
void voice_ota_poll(uint32_t session);
