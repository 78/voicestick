#include <rtthread.h>
#include <board.h>
#include <flashdb.h>
#include "drv_flash.h"
#include "flash_write.h"
#include "runtime_layout.h"
#include "dfu_fwinfo.h"
#include "ota_image.h"
#include "status_led.h"
#include "engine/dfu_engine.h"

/* The app checks this descriptor before accepting a BLE update. The SDK
 * loader continues to serve USB if the candidate or its installation fails. */
static const struct vs_image_tag loader_tag = VS_TAG("VS-SF32-loader-v1");
static const struct vs_image_tag runtime_tag = VS_RUNTIME_LOADER_TAG;
static volatile bool installing;
static volatile bool can_exit;
static volatile bool exit_requested;

bool vs_loader_flash_idle(void)
{
    dfu_engine_status_t status;
    dfu_engine_get_status(&status);
    return !installing && status.state == DFU_ENGINE_IDLE;
}

/* READ offsets are relative to the product's 8 MiB NOR window, never
 * CPU addresses. Keep the wire interface independent of the partition map. */
size_t vs_loader_flash_read(const uint8_t *args, uint8_t *out, size_t capacity)
{
    const uint32_t flash_size = 8u * 1024 * 1024;
    uint32_t offset, length;
    memcpy(&offset, args, 4);
    memcpy(&length, args + 4, 4);
    if (!length || length > capacity - 4 || offset >= flash_size || length > flash_size - offset)
    {
        memcpy(out, "RANG", 4);
        return 4;
    }
    dfu_engine_status_t status;
    dfu_engine_get_status(&status);
    if (installing || status.state != DFU_ENGINE_IDLE)
    {
        memcpy(out, "BUSY", 4);
        return 4;
    }
    memcpy(out, "DATA", 4);
    memcpy(out + 4, (const void *)(0x12000000u + offset), length);
    return 4 + length;
}

bool vs_loader_exit_allowed(void)
{
    dfu_engine_status_t status;
    dfu_engine_get_status(&status);
    return can_exit && !flash_write_active() && status.state == DFU_ENGINE_IDLE;
}

void vs_loader_request_exit(void)
{
    exit_requested = true;
}

static volatile bool recovery_needed;
#define USB_WRITING "VoiceStick-usb-write"

/* Once slot A might be incomplete, even a hardware reset must return to DFU.
 * The bootloader already understands this pending flag. */
dfu_engine_err_t __real_dfu_engine_erase(void);
dfu_engine_err_t __wrap_dfu_engine_erase(void)
{
    can_exit = false;
    recovery_needed = true;
    struct dfu_fw_info marker = {.magic = DFU_FW_MAGIC, .needs_update = 1, .name = USB_WRITING};
    struct dfu_fw_info saved;
    if (dfu_fwinfo_set(0, &marker) || dfu_fwinfo_get(0, &saved) ||
        memcmp(&marker, &saved, sizeof(marker)))
        return DFU_ENGINE_ERR_FLASH_WRITE;
    return __real_dfu_engine_erase();
}

dfu_engine_err_t __real_dfu_engine_commit(void);
dfu_engine_err_t __wrap_dfu_engine_commit(void)
{
    dfu_engine_err_t result = __real_dfu_engine_commit();
    if (result != DFU_ENGINE_ERR_NONE)
        return result;
    dfu_fwinfo_clear();
    struct dfu_fw_info saved;
    if (dfu_fwinfo_get(0, &saved) || (saved.magic == DFU_FW_MAGIC && saved.needs_update))
        return DFU_ENGINE_ERR_FLASH_WRITE;
    return DFU_ENGINE_ERR_NONE;
}

static void dfu_led_thread(void *unused)
{
    struct status_led led = {0};
    HAL_PMU_ConfigPeriLdo(PMU_PERI_LDO3_3V3, true, true);
    status_led_init(&led);
    HAL_PIN_Set(PAD_PA34, GPIO_A34, PIN_NOPULL, 1);
    rt_pin_mode(34, PIN_MODE_INPUT);
    bool armed = false;
    unsigned down = 0, up = 0;
    for (;;)
    {
        flash_write_poll();
        dfu_engine_status_t status;
        dfu_engine_get_status(&status);
        if (exit_requested)
        {
            exit_requested = false;
            if (vs_loader_exit_allowed())
                drv_reboot();
        }
        enum led_scene scene = LED_DFU_WAIT;
        if (installing || (status.state >= DFU_ENGINE_SESSION && status.state <= DFU_ENGINE_COMMITTING))
            scene = LED_UPDATE;
        else if (status.state == DFU_ENGINE_COMPLETE)
            scene = LED_REBOOT;
        else if (status.state == DFU_ENGINE_ERROR || (recovery_needed && status.state == DFU_ENGINE_IDLE))
            scene = LED_ERROR;
        /* Sample at 20 ms; require two released samples before arming.
         * Discard a gesture that overlaps a transfer, including its release. */
        if (!can_exit || flash_write_active() || status.state != DFU_ENGINE_IDLE)
        {
            armed = false;
            down = up = 0;
        }
        else if (rt_pin_read(34))
        {
            up = 0;
            if (down < 32)
                ++down;
        }
        else if (up < 2 && ++up == 2)
        {
            if (armed && down >= 2 && down < 32)
                drv_reboot();
            armed = true;
            down = 0;
        }
        status_led_render(&led, scene, rt_tick_get());
        rt_thread_mdelay(20);
    }
}

static int start_dfu_led(void)
{
    rt_thread_t thread = rt_thread_create("dfu_led", dfu_led_thread, RT_NULL, 2048, RT_MAIN_THREAD_PRIORITY - 1, 10);
    if (thread)
        rt_thread_startup(thread);
    return RT_EOK;
}
INIT_APP_EXPORT(start_dfu_led);

static bool runtime_app_valid(const uint8_t *image, uint32_t size)
{
    const struct vs_region *a = &board_layout->entries[VS_APP-1], *b = &board_layout->entries[VS_STAGE-1];
    struct vs_image_tag tag = {"VS-SF32-app-v1", a->base, a->size, b->base, b->size};
    return size <= a->size && vs_vectors_valid(image, a->base, size) && vs_find_tag(image, size, &tag);
}

static int install_candidate(struct dfu_fw_info info)
{
    static uint8_t sector[4096] __attribute__((aligned(32)));
    const struct vs_region *a = &board_layout->entries[VS_APP-1], *b = &board_layout->entries[VS_STAGE-1];
    const uint8_t *staged = (const uint8_t *)b->base;
    if (a->flags || info.addr != a->base || info.size > b->size || !runtime_app_valid(staged, info.size) ||
        fdb_calc_crc32(0, staged, info.size) != info.crc32)
    {
        rt_kprintf("VoiceStick staged image invalid; USB recovery ready\n");
        return -1;
    }
    rt_kprintf("%s %s installing %u bytes\n", loader_tag.signature, runtime_tag.signature, (unsigned)info.size);
    for (uint32_t pos = 0; pos < info.size; pos += sizeof(sector))
    {
        uint32_t addr = a->base + pos;
        uint32_t count = info.size - pos;
        if (count > sizeof(sector))
            count = sizeof(sector);
        /* A restart can skip sectors already verified on a previous boot. */
        memcpy(sector, staged + pos, count);
        if (!memcmp((const void *)addr, sector, count))
            continue;
        if (rt_flash_erase(addr, sizeof(sector)) != RT_EOK ||
            rt_flash_write(addr, sector, count) != (int)count ||
            memcmp((const void *)addr, sector, count))
        {
            rt_kprintf("VoiceStick install failed at %08x; USB recovery ready\n", addr);
            return -1;
        }
    }
    if (fdb_calc_crc32(0, (const void *)a->base, info.size) != info.crc32)
        return -1;
    /* Only clear the bootloader's pending marker after verifying all of A. */
    dfu_fwinfo_clear();
    if (dfu_fwinfo_get(0, &info) == 0 && !(info.magic == DFU_FW_MAGIC && info.needs_update))
        drv_reboot();
    return -1;
}

int __real_dfu_check_install(void);
int __wrap_dfu_check_install(void)
{
    struct dfu_fw_info info;
    recovery_needed = true;
    if (!board_layout || dfu_fwinfo_get(0, &info) != 0)
        return -1;
    if (info.magic == DFU_FW_MAGIC && info.needs_update &&
        !memcmp(info.name, USB_WRITING, sizeof(USB_WRITING)))
        return 0;  /* Interrupted USB write: keep marker and wait for recovery. */
    if (info.magic != DFU_FW_MAGIC || info.needs_update != 1 ||
        memcmp(info.name, VS_INSTALL_NAME, sizeof(VS_INSTALL_NAME)) != 0)
    {
        int result = __real_dfu_check_install();
        can_exit = result == 0 && runtime_app_valid((const uint8_t *)board_layout->entries[VS_APP-1].base,
                                                          board_layout->entries[VS_APP-1].size);
        recovery_needed = !can_exit;
        return result;
    }

    installing = true;
    int result = install_candidate(info);
    installing = false;
    return result;
}
