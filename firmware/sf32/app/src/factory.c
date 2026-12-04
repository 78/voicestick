#include <rtthread.h>
#include <stdlib.h>
#include <string.h>
#include <finsh.h>
#include <board.h>
#include <flashdb.h>
#include "board_a0.h"
#include "board_sensor.h"
#include "voice_ble.h"

/* Probe the four immutable image ranges. The loader's mutable DFU control
 * sector and the application databases are outside these ranges. */
static const struct { uint32_t address; uint32_t limit; } images[] = {
    {VOICESTICK_BOOT_STORAGE_START_ADDR, VOICESTICK_BOOT_STORAGE_SIZE},
    {DFU_V2_LOADER_START_ADDR, DFU_V2_LOADER_SIZE - 4096},
    {HCPU_FLASH_CODE_START_ADDR, HCPU_FLASH_CODE_SIZE},
    {FLASH_TABLE_START_ADDR, FLASH_TABLE_SIZE},
};
static char last_probe[9];

static void vs_check(int argc, char **argv)
{
    if (argc != 6 || strlen(argv[1]) != 8 || strspn(argv[1], "0123456789abcdef") != 8)
        return;
    last_probe[0] = 0;
    board_note_activity();
    uint8_t status[12];
    voice_ble_status(status);
    enum board_revision board = board_revision();
    if (!status[1] || !status[11] || board == BOARD_PENDING || !board_has_display())
    {
        rt_kprintf("VS_WAIT %s\n", argv[1]);
        return;
    }
    if (board == BOARD_A1 && !board_imu_ready())
    {
        rt_kprintf("VS_FAULT %s imu\n", argv[1]);
        return;
    }
    uint32_t checksums[4];
    for (unsigned i = 0; i < 4; ++i)
    {
        char *end;
        unsigned long length = strtoul(argv[i + 2], &end, 10);
        if (*end || !length || length > images[i].limit)
        {
            rt_kprintf("VS_LAYOUT %s\n", argv[1]);
            return;
        }
        checksums[i] = fdb_calc_crc32(0, (const void *)images[i].address, length);
    }
    unsigned fast_tx = voice_controller_fast_tx_installed() != 0;
    if (fast_tx)
        memcpy(last_probe, argv[1], sizeof(last_probe));
    rt_kprintf("TXFIX=%u VS_CHECK %s A%u %s %08x %08x %08x %08x %08x\n", fast_tx, argv[1],
               board == BOARD_A1, voice_ble_uuid(), HCPU_FLASH_CODE_START_ADDR,
               checksums[0], checksums[1], checksums[2], checksums[3]);
}
MSH_CMD_EXPORT(vs_check, check flashed VoiceStick images);

static void vs_pass(int argc, char **argv)
{
    if (argc == 2 && last_probe[0] && !strcmp(argv[1], last_probe))
    {
        last_probe[0] = 0;
        board_factory_pass();
        rt_kprintf("VS_PASS %s\n", argv[1]);
    }
}
MSH_CMD_EXPORT(vs_pass, show commissioning success);
