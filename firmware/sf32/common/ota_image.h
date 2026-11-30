#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "ptab.h"
#include "flash_layout.h"

/* These constants bind BLE updates to a VoiceStick binary built for this
 * flash layout. Host-side release hashes still verify the download. */
struct vs_image_tag
{
    char signature[20];
    uint32_t app_base, app_limit, store_base, store_limit;
};
#define VS_TAG(kind) {kind, HCPU_FLASH_CODE_START_ADDR, HCPU_FLASH_CODE_SIZE, APP_SLOT_B_START_ADDR, APP_SLOT_B_SIZE}
#define VS_RUNTIME_LOADER_TAG {"VS-SF32-loader-map1", 0, 0, 0, 0}
#define VS_INSTALL_NAME "VoiceStick-staged-v1"

static inline bool vs_find_tag(const uint8_t *image, uint32_t len, const struct vs_image_tag *tag)
{
    /* All descriptors are word-aligned in the linked image. */
    for (uint32_t offset = 0; offset + sizeof(*tag) <= len; offset += 4)
        if (image[offset] == 'V' && !memcmp(image + offset, tag, sizeof(*tag)))
            return true;
    return false;
}

static inline bool vs_vectors_valid(const uint8_t *image, uint32_t linked_base, uint32_t size)
{
    if (size < 8)
        return false;
    uint32_t vectors[2];
    memcpy(vectors, image, sizeof(vectors));
    return !(vectors[0] & 7) && vectors[0] > HCPU_RAM_DATA_START_ADDR &&
           vectors[0] <= HCPU_RAM_DATA_START_ADDR + HCPU_RAM_DATA_SIZE &&
           (vectors[1] & 1) && vectors[1] - 1 >= linked_base &&
           vectors[1] - 1 < linked_base + size;
}

static inline bool vs_loader_supports_install(void)
{
    static const struct vs_image_tag expected = VS_TAG("VS-SF32-loader-v1");
    const uint8_t *image = (const uint8_t *)DFU_V2_LOADER_START_ADDR;
    uint32_t length = DFU_V2_LOADER_SIZE - 4096;
    if (!vs_vectors_valid(image, DFU_V2_LOADER_START_ADDR, length))
        return false;
    static const struct vs_image_tag dynamic = VS_RUNTIME_LOADER_TAG;
    if (vs_find_tag(image, length, &dynamic))
    {
        const struct vs_layout *map = vs_load_layout();
        return map && !map->entries[VS_APP-1].flags && !map->entries[VS_STAGE-1].flags &&
               map->entries[VS_APP-1].base == expected.app_base &&
               map->entries[VS_APP-1].size == expected.app_limit &&
               map->entries[VS_STAGE-1].base == expected.store_base &&
               map->entries[VS_STAGE-1].size == expected.store_limit;
    }
    return vs_find_tag(image, length, &expected);
}

static inline bool vs_app_image_valid(const uint8_t *image, uint32_t size)
{
    static const struct vs_image_tag expected = VS_TAG("VS-SF32-app-v1");
    return size <= HCPU_FLASH_CODE_SIZE && size <= APP_SLOT_B_SIZE &&
           vs_vectors_valid(image, HCPU_FLASH_CODE_START_ADDR, size) &&
           vs_find_tag(image, size, &expected);
}
