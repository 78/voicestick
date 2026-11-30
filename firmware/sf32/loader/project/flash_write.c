#include <string.h>
#include <board.h>
#include <flashdb.h>
#include "drv_flash.h"
#include "runtime_layout.h"
#include "flash_write.h"

enum { SECTOR = 4096, BASE = 0x12000000u, LIMIT = 0x800000u };
enum write_state { IDLE, RECEIVING, QUEUED, DONE, BAD_CRC, FAILED };
static volatile enum write_state state;
static uint8_t sector[SECTOR] __attribute__((aligned(32)));
static uint32_t offset, checksum, received;

extern bool vs_loader_flash_idle(void);

bool flash_write_active(void)
{
    return state == RECEIVING || state == QUEUED;
}

void flash_write_disconnect(void)
{
    if (state == RECEIVING)
        state = IDLE;
}

int flash_write_packet(bool first, const uint8_t *packet, unsigned size, uint8_t *reply)
{
    if (state == RECEIVING)
    {
        if (size > SECTOR - received)
        {
            state = FAILED;
            return 0;
        }
        memcpy(sector + received, packet, size);
        received += size;
        if (received == SECTOR)
        {
            state = QUEUED;
            memcpy(reply, "RCVD", 4);
            return 4;
        }
        return 0;
    }
    if (first && size == 4 && !memcmp(packet, "WSTA", 4))
    {
        const char * const codes[] = {"IDLE", "RECV", "BUSY", "DONE", "CRC!", "FAIL"};
        memcpy(reply, codes[state], 4);
        return 4;
    }
    if (state == QUEUED)
    {
        memcpy(reply, "BUSY", 4);
        return 4;
    }
    if (!first || size < 4 || memcmp(packet, "WRIT", 4))
        return -1;
    if (size != 12)
    {
        memcpy(reply, "RANG", 4);
        return 4;
    }
    if (!vs_loader_flash_idle())
    {
        memcpy(reply, "BUSY", 4);
        return 4;
    }
    uint32_t target;
    memcpy(&target, packet + 4, 4);
    /* The table, executing XIP loader and bootloader require the ROM UART. */
    if (target % SECTOR || target > LIMIT - SECTOR ||
        !layout_writable(BASE + target, SECTOR))
    {
        memcpy(reply, "RANG", 4);
        return 4;
    }
    offset = target;
    memcpy(&checksum, packet + 8, 4);
    received = 0;
    state = RECEIVING;
    memcpy(reply, "PLAN", 4);
    memcpy(reply + 4, &target, 4);
    uint32_t length = SECTOR;
    memcpy(reply + 8, &length, 4);
    return 12;
}

void flash_write_poll(void)
{
    if (state != QUEUED)
        return;
    if (fdb_calc_crc32(0, sector, SECTOR) != checksum)
    {
        state = BAD_CRC;
        return;
    }
    uint32_t addr = BASE + offset;
    if (!vs_loader_flash_idle())
        state = FAILED;
    else if (!memcmp((const void *)addr, sector, SECTOR))
        state = DONE;
    else if (rt_flash_erase(addr, SECTOR) != RT_EOK ||
             rt_flash_write(addr, sector, SECTOR) != SECTOR ||
             memcmp((const void *)addr, sector, SECTOR))
        state = FAILED;
    else
        state = DONE;
}
