#pragma once
#include <stdbool.h>
#include <stdint.h>

bool flash_write_active(void);
void flash_write_disconnect(void);
void flash_write_poll(void);
/* Return -1 for non-maintenance traffic, 0 if consumed without a reply. */
int flash_write_packet(bool first, const uint8_t *packet, unsigned size, uint8_t *reply);
