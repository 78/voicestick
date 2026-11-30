#include <board.h>
#include <fal.h>
#include "runtime_layout.h"
#include "engine/dfu_engine.h"

const struct vs_layout *board_layout;
static struct fal_partition db[] = FAL_PART_TABLE;

bool layout_writable(uint32_t address, uint32_t length)
{
    if (!board_layout || !length || address < VS_NOR || address >= VS_END || length > VS_END - address)
        return false;
    for (unsigned i = 0; i < board_layout->count; i++)
    {
        const struct vs_region *r = &board_layout->entries[i];
        if (r->flags && address < r->base + r->size && r->base < address + length)
            return false;
    }
    return true;
}

dfu_engine_err_t __real_dfu_engine_init(const dfu_engine_config_t *config);
dfu_engine_err_t __wrap_dfu_engine_init(const dfu_engine_config_t *config)
{
    board_layout = vs_load_layout();
    if (!board_layout || fal_init() <= 0)
        return DFU_ENGINE_ERR_INVALID_PARAM;
    for (unsigned i = 0; i < 2; i++)
    {
        const struct vs_region *r = &board_layout->entries[VS_DFU_KV - 1 + i];
        db[i].offset = r->base - VS_NOR;
        db[i].len = r->size;
    }
    fal_set_partition_table_temp(db, 2);
    return __real_dfu_engine_init(config);
}

dfu_engine_err_t __real_dfu_engine_begin_session(const dfu_file_info_t *, const char *, const char *, dfu_resume_info_t *);
dfu_engine_err_t __wrap_dfu_engine_begin_session(const dfu_file_info_t *info, const char *mode,
                                                  const char *transport, dfu_resume_info_t *resume)
{
    if (!board_layout || !info || info->img_count != 1)
        return DFU_ENGINE_ERR_INVALID_PARAM;
    const struct vs_region *app = &board_layout->entries[VS_APP-1];
    const dfu_image_info_t *img = &info->images[0];
    if (app->flags || img->flash_addr != app->base || !img->img_length ||
        img->img_length != info->total_length || img->img_length > img->flash_size ||
        img->flash_size > app->size)
        return DFU_ENGINE_ERR_INVALID_PARAM;
    dfu_file_info_t keyed = *info;
    uint32_t crc;
    memcpy(&crc, &board_layout->entries[board_layout->count], sizeof(crc));
    keyed.file_crc ^= crc; /* Never resume a snapshot from a different layout. */
    return __real_dfu_engine_begin_session(&keyed, mode, transport, resume);
}
