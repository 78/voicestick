#pragma once

#include "bf0_hal.h"
#include "bf0_hal_efuse.h"
#include <string.h>

/* SF32LB52 chip UID: sixteen bytes at bit offset zero in eFuse bank 0.
 * Prepare the string before USB interrupts start. Never invent an identity
 * on read failure; the browser can still use manual port selection. */
static char voice_usb_serial[33];

static void voice_usb_init_serial(void)
{
    static const char hex[] = "0123456789ABCDEF";
    uint8_t uid[16];
    if (voice_usb_serial[0] || HAL_EFUSE_Read(0, uid, sizeof(uid)) != sizeof(uid))
        return;
    if ((uid[0] == 0 || uid[0] == 0xff) && memcmp(uid, uid + 1, sizeof(uid) - 1) == 0)
        return;
    for (unsigned i = 0; i < sizeof(uid); i++)
    {
        voice_usb_serial[2*i] = hex[uid[i] >> 4];
        voice_usb_serial[2*i + 1] = hex[uid[i] & 15];
    }
}

/* Web Serial exposes VID/PID but not iSerialNumber to JavaScript. */
static void voice_usb_identity_reply(uint8_t *out, const char mode[4])
{
    memcpy(out, mode, 4);
    memcpy(out + 4, voice_usb_serial, 32);
}
