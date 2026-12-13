#include <rtthread.h>
#include <board.h>
#include <flashdb.h>
#include <stdio.h>
#include <string.h>
#include "drv_flash.h"
#include "dfu_fwinfo.h"
#include "ota_image.h"
#include "voice_ota.h"
#include "voice_ble.h"
#include "voice_rpc.h"
#include "board_power.h"

enum { BEGIN = 0x20, DATA, END, ABORT, SECTOR = VOICE_OTA_WINDOW_BYTES };
enum ota_phase { IDLE, RECEIVING, COMMITTED };

struct write_request
{
    uint32_t session;
    uint16_t length;
    uint8_t data[VOICE_OTA_MAX_FRAME];
};
static rt_mq_t writes;
static volatile enum ota_phase phase;
static uint32_t transfer, total, received, written, checksum, next_progress, owner_session;
static rt_tick_t last_write, committed_at;
static bool done_sent;
static volatile bool queue_full;
/* The BLE callback only queues frames. The app thread programs slot B in
 * sector-sized writes, including a short final sector. */
static uint8_t sector[SECTOR] __attribute__((aligned(32)));
static uint8_t report[168];
static uint16_t report_size;

bool voice_ota_init(void)
{
    writes = rt_mq_create("vs_ota", sizeof(struct write_request), 64, RT_IPC_FLAG_FIFO);
    return writes != RT_NULL;
}

bool voice_ota_receive(uint32_t session, const uint8_t *data, uint16_t len)
{
    if (!writes || len < 8 || len > VOICE_OTA_MAX_FRAME || data[0] != 1)
        return false;
    struct write_request req = {.session = session, .length = len};
    memcpy(req.data, data, len);
    if (rt_mq_send(writes, &req, sizeof(req)) == RT_EOK)
        return true;
    queue_full = true;
    return false;
}

bool voice_ota_active(void)
{
    return phase != IDLE;
}

bool voice_ota_committed(void)
{
    return phase == COMMITTED;
}

static uint32_t get_u32(const uint8_t *p)
{
    uint32_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}

static void state(const char *json)
{
    size_t n = strlen(json);
    if (n > sizeof(report) - 4)
        return;
    report[0] = 1;
    report[1] = 0x30;
    report[2] = n;
    report[3] = 0;
    memcpy(report + 4, json, n);
    report_size = n + 4;
}

static void stop(void)
{
    phase = IDLE;
}

static void fail(const char *code)
{
    char json[112];
    snprintf(json, sizeof(json), "{\"event\":\"error\",\"code\":\"%s\",\"esp_err\":258}", code);
    stop();
    state(json);
}

static void begin(uint32_t id, uint32_t size)
{
    if (phase != IDLE)
    {
        fail("busy");
        return;
    }
    if (!vs_loader_supports_install())
    {
        fail("incompatible_loader");
        return;
    }
    if (size < sizeof(struct vs_image_tag) || size > HCPU_FLASH_CODE_SIZE || size > APP_SLOT_B_SIZE)
    {
        fail("bad_size");
        return;
    }
    if (board_low_battery())
    {
        fail("low_battery");
        return;
    }
    received = written = checksum = 0;
    next_progress = SECTOR;
    transfer = id;
    total = size;
    phase = RECEIVING;
    voice_rpc_close_for("ota");
    last_write = rt_tick_get();
    char json[128];
    snprintf(json, sizeof(json), "{\"event\":\"ready\",\"transfer_id\":%lu,\"size\":%lu,\"partition\":\"app_b\"}",
             (unsigned long)id, (unsigned long)size);
    state(json);
}

static void append(const uint8_t *data, unsigned length)
{
    checksum = fdb_calc_crc32(checksum, data, length);
    while (length)
    {
        unsigned used = received - written;
        unsigned count = SECTOR - used;
        if (count > length)
            count = length;
        memcpy(sector + used, data, count);
        received += count;
        data += count;
        length -= count;
        used += count;
        if (used == SECTOR || received == total)
        {
            uint32_t addr = APP_SLOT_B_START_ADDR + written;
            if (rt_flash_erase(addr, SECTOR) != RT_EOK || rt_flash_write(addr, sector, used) != (int)used)
            {
                fail("flash_write");
                return;
            }
            written += used;
        }
    }
    if (written >= next_progress || written == total)
    {
        char json[136];
        snprintf(json, sizeof(json), "{\"event\":\"progress\",\"transfer_id\":%lu,\"written\":%lu,\"size\":%lu}",
                 (unsigned long)transfer, (unsigned long)written, (unsigned long)total);
        state(json);
        next_progress = written + SECTOR;
    }
}

static void commit(void)
{
    const uint8_t *image = (const uint8_t *)APP_SLOT_B_START_ADDR;
    if (!vs_app_image_valid(image, total) || fdb_calc_crc32(0, image, total) != checksum)
    {
        fail("invalid_image");
        return;
    }
    struct dfu_fw_info marker = {.name = VS_INSTALL_NAME, .addr = HCPU_FLASH_CODE_START_ADDR,
                                 .size = total, .crc32 = checksum, .region_size = HCPU_FLASH_CODE_SIZE,
                                 .magic = DFU_FW_MAGIC, .needs_update = 1};
    struct dfu_fw_info saved;
    if (dfu_fwinfo_set(0, &marker) || dfu_fwinfo_get(0, &saved) || memcmp(&marker, &saved, sizeof(saved)))
    {
        fail("install_marker");
        return;
    }
    char json[96];
    snprintf(json, sizeof(json), "{\"event\":\"done\",\"transfer_id\":%lu,\"reboot_ms\":500}",
             (unsigned long)transfer);
    state(json);
    phase = COMMITTED;
    done_sent = false;
    committed_at = rt_tick_get();
}

static void consume(const struct write_request *req)
{
    const uint8_t *p = req->data;
    unsigned len = req->length;
    unsigned header = p[2] | ((unsigned)p[3] << 8);
    if (p[1] == BEGIN && header == 12 && len == 12)
    {
        begin(get_u32(p + 8), get_u32(p + 4));
        return;
    }
    if (phase != RECEIVING)
    {
        fail("no_transfer");
        return;
    }
    if (get_u32(p + 4) != transfer)
    {
        fail("bad_transfer");
        return;
    }
    last_write = rt_tick_get();
    if (p[1] == ABORT && len == 8 && header == 8)
    {
        stop();
        state("{\"event\":\"aborted\"}");
    }
    else if (p[1] == DATA && header == 12 && len > 12)
    {
        if (get_u32(p + 8) != received || len - 12 > total - received)
            fail("bad_offset");
        else
            append(p + 12, len - 12);
    }
    else if (p[1] == END && header == 12 && len == 12)
    {
        if (get_u32(p + 8) != total || written != total)
            fail("bad_size");
        else
            commit();
    }
    else
        fail("bad_frame");
}

void voice_ota_poll(uint32_t session)
{
    if (phase == COMMITTED)
    {
        if (session != owner_session)
            report_size = 0;
        /* Give the connected sender time to receive done; a disconnected
         * sender must not strand a committed update in the old application. */
        unsigned delay = done_sent || session != owner_session ? 500 : 5000;
        if (rt_tick_get() - committed_at >= rt_tick_from_millisecond(delay))
            drv_reboot();
    }
    else if (session != owner_session)
    {
        if (phase == RECEIVING)
            stop();
        report_size = 0;
        owner_session = session;
        queue_full = false;
    }
    if (queue_full && phase != COMMITTED)
    {
        queue_full = false;
        fail("queue_full");
    }
    if (phase == RECEIVING && board_low_battery())
        fail("low_battery");
    if (phase == RECEIVING && rt_tick_get() - last_write >= 30 * RT_TICK_PER_SECOND)
        fail("timeout");
    struct write_request req;
    for (unsigned i = 0; i < 32; ++i)
    {
        if (report_size)
        {
            if (!voice_ble_notify_ota(report, report_size))
                break;
            report_size = 0;
            if (phase == COMMITTED)
            {
                done_sent = true;
                committed_at = rt_tick_get();
            }
        }
        if (phase == COMMITTED || rt_mq_recv(writes, &req, sizeof(req), 0) != RT_EOK)
            break;
        if (req.session == session)
            consume(&req);
    }
}
