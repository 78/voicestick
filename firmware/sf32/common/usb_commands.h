#pragma once

#include <stdint.h>
#include <string.h>
#include "ptab.h"

/* PART returns this array of little-endian uint32 base/length pairs. */
static const uint32_t vs_usb_partitions[][2] = {
    {FLASH_TABLE_START_ADDR, FLASH_TABLE_SIZE},
    {DFU_V2_LOADER_START_ADDR, DFU_V2_LOADER_SIZE},
    {VOICESTICK_BOOT_STORAGE_START_ADDR, VOICESTICK_BOOT_STORAGE_SIZE},
    {KVDB_DFU_REGION_START_ADDR, KVDB_DFU_REGION_SIZE},
    {KVDB_BLE_REGION_START_ADDR, KVDB_BLE_REGION_SIZE},
    {HCPU_FLASH_CODE_START_ADDR, HCPU_FLASH_CODE_SIZE},
    {APP_SLOT_B_START_ADDR, APP_SLOT_B_SIZE},
};

#define VS_HELP_COMMON "\"HELP\":\"JSON line; send each command as one write on a fresh CDC open (DTR on), no newline\"," \
    "\"VER?\":\"running version, ASCII line\",\"UID?\":\"mode tag + 32 hex chip ID\"," \
    "\"PART\":\"7 LE u32 base,size pairs: table,loader,boot,dfu_kv,ble_kv,app_a,app_b\","
