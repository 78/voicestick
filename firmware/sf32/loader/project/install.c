#include <rtthread.h>
#include <board.h>
#include <flashdb.h>
#include "drv_flash.h"
#include "dfu_fwinfo.h"
#include "ota_image.h"
#include "status_led.h"
#include "engine/dfu_engine.h"

/* The app checks this descriptor before accepting a BLE update. The SDK
 * loader continues to serve USB if the candidate or its installation fails. */
static const struct vs_image_tag loader_tag = VS_TAG("VS-SF32-loader-v1");
static volatile bool installing;

static void dfu_led_thread(void *unused)
{
    struct status_led led = {0};
    HAL_PMU_ConfigPeriLdo(PMU_PERI_LDO3_3V3, true, true);
    status_led_init(&led);
    for (;;)
    {
        dfu_engine_status_t status;
        dfu_engine_get_status(&status);
        enum led_scene scene = LED_OFF;
        if (installing || (status.state >= DFU_ENGINE_SESSION && status.state <= DFU_ENGINE_COMMITTING))
            scene = LED_UPDATE;
        else if (status.state == DFU_ENGINE_COMPLETE)
            scene = LED_REBOOT;
        else if (status.state == DFU_ENGINE_ERROR)
            scene = LED_ERROR;
        status_led_render(&led, scene, rt_tick_get());
        rt_thread_mdelay(40);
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

static int install_candidate(struct dfu_fw_info info)
{
    static uint8_t sector[4096] __attribute__((aligned(32)));
    const uint8_t *staged = (const uint8_t *)APP_SLOT_B_START_ADDR;
    if (info.addr != HCPU_FLASH_CODE_START_ADDR || !vs_app_image_valid(staged, info.size) ||
        fdb_calc_crc32(0, staged, info.size) != info.crc32)
    {
        rt_kprintf("VoiceStick staged image invalid; USB recovery ready\n");
        return -1;
    }
    rt_kprintf("%s installing %u bytes\n", loader_tag.signature, (unsigned)info.size);
    for (uint32_t pos = 0; pos < info.size; pos += sizeof(sector))
    {
        uint32_t addr = HCPU_FLASH_CODE_START_ADDR + pos;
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
    if (fdb_calc_crc32(0, (const void *)HCPU_FLASH_CODE_START_ADDR, info.size) != info.crc32)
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
    if (dfu_fwinfo_get(0, &info) != 0)
        return -1;
    if (info.magic != DFU_FW_MAGIC || info.needs_update != 1 ||
        memcmp(info.name, VS_INSTALL_NAME, sizeof(VS_INSTALL_NAME)) != 0)
        return __real_dfu_check_install();

    installing = true;
    int result = install_candidate(info);
    installing = false;
    return result;
}
