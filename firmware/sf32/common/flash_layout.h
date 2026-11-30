#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <flashdb.h>

enum { VS_NOR = 0x12000000u, VS_END = 0x12800000u, VS_LAYOUT_ADDR = VS_NOR + 0x7000 };
enum { VS_TABLE = 1, VS_LOADER, VS_BOOT, VS_DFU_KV, VS_BLE_KV, VS_APP, VS_STAGE };
struct vs_region { uint32_t role, flags, base, size; };
struct vs_layout { char magic[4]; uint16_t version, count; struct vs_region entries[]; };

static inline const struct vs_layout *vs_load_layout(void)
{
    const struct vs_layout *map = (const void *)VS_LAYOUT_ADDR;
    if (memcmp(map->magic, "VSM1", 4) || map->version != 1 || map->count < 7 || map->count > 32)
        return NULL;
    unsigned length = sizeof(*map) + map->count * sizeof(struct vs_region);
    uint32_t stored;
    memcpy(&stored, (const uint8_t *)map + length, sizeof(stored));
    if (fdb_calc_crc32(0, (const uint8_t *)map, length) != stored)
        return NULL;
    for (unsigned i = 0; i < map->count; i++)
    {
        const struct vs_region *r = &map->entries[i];
        if ((i < 7 && r->role != i + 1) || (i && r->role <= map->entries[i-1].role) ||
            r->flags > 1 || (i < 3 && !r->flags) || !r->size || ((r->base | r->size) % 4096) ||
            r->base < VS_NOR || r->base >= VS_END || r->size > VS_END - r->base)
            return NULL;
        for (unsigned j = 0; j < i; j++)
        {
            const struct vs_region *s = &map->entries[j];
            if (r->base < s->base + s->size && s->base < r->base + r->size)
                return NULL;
        }
    }
    /* SF32LB52 boot ABI: compare base/size with the SDK ftab used at reset. */
    const uint32_t *ftab = (const uint32_t *)VS_NOR;
    if (*ftab != 0x53454346 || map->entries[0].base != VS_NOR || map->entries[0].size < 0x8000 ||
        map->entries[1].base != DFU_V2_LOADER_START_ADDR || map->entries[1].size != DFU_V2_LOADER_SIZE)
        return NULL;
    const unsigned roles[] = {VS_TABLE, VS_LOADER, VS_BOOT, VS_APP};
    const unsigned slots[] = {0, 2, 3, 4};
    for (unsigned i = 0; i < 4; i++)
        if (memcmp(&map->entries[roles[i]-1].base, ftab + 1 + 4 * slots[i], 8))
            return NULL;
    return map;
}
