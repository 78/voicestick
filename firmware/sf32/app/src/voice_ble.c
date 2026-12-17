#include <rtthread.h>
#include <board.h>
#include <string.h>
#include <flashdb.h>
#include "bf0_ble_common.h"
#include "bf0_ble_gap.h"
#include "bf0_hal_efuse.h"
#include "board_power.h"
#include "bf0_sibles.h"
#include "bf0_sibles_advertising.h"
#include "voice_ble.h"
#include "voice_rpc.h"
#include "voice_ota.h"
#include "ble_connection_manager.h"
#include "bf0_sibles_nvds.h"
#include "bf0_sibles_svc_change.h"
#include "board_a0.h"

/* Advertising data uses the Bluetooth little-endian representation of the UUID. */
static const uint8_t pairing_uuid[16] = {
    0x06, 0x51, 0xfc, 0xea, 0x3c, 0x3a, 0xf7, 0x88,
    0x23, 0x4b, 0x6f, 0x6e, 0x84, 0x0b, 0x2f, 0x8f,
};

/* Legacy advertising intervals use 0.625 ms units. */
enum { ADV_FAST_INTERVAL = 160, ADV_RECONNECT_INTERVAL = 2880 };
enum { ADV_BOOT_DURATION_10MS = 6000 };

SIBLES_ADVERTISING_CONTEXT_DECLAR(advertising);
static volatile bool power_on;

#define SERIAL_UUID_16(id) {(id) & 0xff, (id) >> 8}
#define VS_UUID(id) {id, 0x51, 0xfc, 0xea, 0x3c, 0x3a, 0xf7, 0x88, 0x23, 0x4b, 0x6f, 0x6e, 0x84, 0x0b, 0x2f, 0x8f}
#define UUID_TAG (NVDS_STACK_TAG_APP_SPECIFIC_FIRST + 4)
#define OWNER_TAG (NVDS_STACK_TAG_APP_SPECIFIC_FIRST + 3)
#define GATT_LAYOUT_TAG (NVDS_STACK_TAG_APP_SPECIFIC_FIRST + 5)

static uint8_t service_uuid[] = VS_UUID(0);
enum { SERVICE, AUTH_CHAR, AUTH, STREAM_CHAR, STREAM_TX, STREAM_CCC,
       CONTROL_CHAR, CONTROL_TX, CONTROL_CCC, WRITE_CHAR, CONTROL_RX, OTA_WRITE_CHAR, OTA_RX,
       OTA_NOTIFY_CHAR, OTA_TX, OTA_CCC };

#define DECL(idx) BLE_GATT_CHAR_DECLARE(idx, SERIAL_UUID_16_CHARACTERISTIC, BLE_GATT_PERM_READ_ENABLE)
#define NOTIFY(idx, id) BLE_GATT_CHAR_VALUE_DECLARE(idx, VS_UUID(id), BLE_GATT_PERM_NOTIFY_ENABLE | BLE_GATT_PERM_NOTIFY_PERMISSION_UNAUTH, BLE_GATT_VALUE_PERM_UUID_128, 244)
#define CCC(idx) BLE_GATT_DESCRIPTOR_DECLARE(idx, SERIAL_UUID_16_CLIENT_CHAR_CFG, BLE_GATT_PERM_READ_ENABLE | BLE_GATT_PERM_WRITE_REQ_ENABLE, BLE_GATT_VALUE_PERM_RI_ENABLE, 2)

static sibles_hdl service;
static volatile uint32_t session;
static volatile uint16_t link_mtu = 23;
static uint16_t stream_ccc, control_ccc, ota_ccc;
static BLE_GATT_SERVICE_DEFINE_128(attributes)
{
    BLE_GATT_SERVICE_DECLARE(SERVICE, SERIAL_UUID_16_PRI_SERVICE, BLE_GATT_PERM_READ_ENABLE),
    DECL(AUTH_CHAR),
    BLE_GATT_CHAR_VALUE_DECLARE(AUTH, VS_UUID(8),
        BLE_GATT_PERM_READ_ENABLE | BLE_GATT_PERM_READ_PERMISSION_UNAUTH,
        BLE_GATT_VALUE_PERM_UUID_128 | BLE_GATT_VALUE_PERM_RI_ENABLE, 1),
    DECL(STREAM_CHAR), NOTIFY(STREAM_TX, 1), CCC(STREAM_CCC),
    DECL(CONTROL_CHAR), NOTIFY(CONTROL_TX, 2), CCC(CONTROL_CCC),
    DECL(WRITE_CHAR),
    BLE_GATT_CHAR_VALUE_DECLARE(CONTROL_RX, VS_UUID(3), BLE_GATT_PERM_WRITE_REQ_ENABLE |
        BLE_GATT_PERM_WRITE_COMMAND_ENABLE | BLE_GATT_PERM_WRITE_PERMISSION_UNAUTH,
        BLE_GATT_VALUE_PERM_UUID_128 | BLE_GATT_VALUE_PERM_RI_ENABLE, 244),
    DECL(OTA_WRITE_CHAR),
    BLE_GATT_CHAR_VALUE_DECLARE(OTA_RX, VS_UUID(4), BLE_GATT_PERM_WRITE_REQ_ENABLE |
        BLE_GATT_PERM_WRITE_COMMAND_ENABLE | BLE_GATT_PERM_WRITE_PERMISSION_UNAUTH,
        BLE_GATT_VALUE_PERM_UUID_128 | BLE_GATT_VALUE_PERM_RI_ENABLE, VOICE_OTA_MAX_FRAME),
    DECL(OTA_NOTIFY_CHAR), NOTIFY(OTA_TX, 5), CCC(OTA_CCC),
};

static bool stack_ready;
static uint32_t gatt_layout;
static bool save_gatt_layout;
static uint8_t last_pair_error, last_disconnect;
static bool has_owner;
static ble_gap_addr_t owner;
static bool pair_window;
static rt_tick_t pair_start;
static bool low_battery;
static rt_tick_t low_disconnect_at;
#define PAIR_WINDOW_TICKS (60 * RT_TICK_PER_SECOND)
static volatile uint8_t connected = 0xff;
static rt_tick_t connected_at, wake_start, last_tx;
static rt_tick_t wake_duration, wake_interval, wake_attempt;
static bool app_controls_wake;

void voice_ble_reset_window(void)
{
    app_controls_wake = false;
    wake_duration = 0;
}

bool voice_ble_set_window(unsigned interval_ms, unsigned lease_ms)
{
    if (lease_ms && (!voice_ble_stream_ready(4) || voice_ota_active()))
        return false;
    app_controls_wake = true;
    wake_start = wake_attempt = rt_tick_get();
    wake_duration = rt_tick_from_millisecond(lease_ms);
    wake_interval = rt_tick_from_millisecond(interval_ms);
    return true;
}
static bool idle_params_requested, pair_after_disconnect;
enum link_profile { LINK_DEFAULT, LINK_NORMAL, LINK_OTA, LINK_GAME };
static enum link_profile requested_profile;
static unsigned parameter_attempts;
static rt_tick_t parameter_check;
static uint8_t parameter_result;
static char device_uuid[37];
static bool adv_pairing;
static bool first_advertisement = true;
static volatile enum { ADV_ABSENT, ADV_BUSY, ADV_RUNNING, ADV_STOPPED } adv_state;

static bool store_tag(uint8_t id, const void *data, uint8_t length, uint8_t update)
{
    uint8_t buffer[sizeof(sifli_nvds_write_tag_t) + 16] __attribute__((aligned(4))) = {0};
    if (length > 16)
        return false;
    sifli_nvds_write_tag_t *tag = (void *)buffer;
    tag->is_flush = 1;
    tag->type = update;
    tag->value.tag = id;
    tag->value.len = length;
    memcpy(tag->value.value, data, length);
    return sifli_nvds_write_tag_value(tag) == NVDS_OK;
}

/* Override the SDK's rand()-based generator. Never derive a BLE identity
 * key from libc PRNG state or overwrite an existing pairing identity. */
ble_common_update_type_t ble_request_local_irk(ble_gap_sec_key_t *local_irk)
{
    if (!local_irk || ble_get_local_irk(local_irk) == HL_ERR_NO_ERROR)
        return BLE_UPDATE_NO_UPDATE;

    uint32_t words[GAP_KEY_LEN / sizeof(uint32_t)];
    if (!board_random_words(words, sizeof(words) / sizeof(words[0])))
        return BLE_UPDATE_NO_UPDATE;
    memcpy(local_irk->key, words, GAP_KEY_LEN);
    return BLE_UPDATE_ONCE;
}

static bool migrated_default_mac;

/* Override the SDK weak hook so boards without an OTP-burned FACTORY_CFG_ID_MAC
 * replace the shared default 12:34:56:78:AB:CD (VS-3412) address once in NVDS. */
ble_common_update_type_t ble_request_public_address(bd_addr_t *addr)
{
    static const uint8_t default_nvds_mac[6] = {0x12, 0x34, 0x56, 0x78, 0xab, 0xcd};
    if (!addr)
        return BLE_UPDATE_NO_UPDATE;

    bd_addr_t current;
    if (ble_get_public_address(&current) == HL_ERR_NO_ERROR &&
        memcmp(current.addr, default_nvds_mac, sizeof(default_nvds_mac)) == 0)
        migrated_default_mac = true;

    uint8_t uid[16];
    bool has_uid = HAL_EFUSE_Read(0, uid, sizeof(uid)) == sizeof(uid) &&
                   !((uid[0] == 0 || uid[0] == 0xff) &&
                     memcmp(uid, uid + 1, sizeof(uid) - 1) == 0);
    if (has_uid)
    {
        uint64_t h = 0xcbf29ce484222325ULL;
        for (unsigned i = 0; i < sizeof(uid); ++i)
        {
            h ^= uid[i];
            h *= 0x100000001b3ULL;
        }
        for (unsigned i = 0; i < sizeof(addr->addr); ++i)
            addr->addr[i] = (uint8_t)(h >> (i * 8));
    }
    else
    {
        uint32_t words[2];
        if (!board_random_words(words, 2))
            return BLE_UPDATE_NO_UPDATE;
        memcpy(addr->addr, words, sizeof(addr->addr));
    }
    /* Unicast (bit 0 = 0), locally administered (bit 1 = 1), static-compatible MSB (bits 7:6 = 11). */
    addr->addr[5] = (uint8_t)((addr->addr[5] & 0xfe) | 0xc2);
    return BLE_UPDATE_ONCE;
}

static bool load_uuid(void)
{
    uint32_t words[4];
    uint8_t *uuid = (uint8_t *)words;
    sifli_nvds_read_tag_t read = {.tag = UUID_TAG, .length = sizeof(words)};
    if (sifli_nvds_read_tag_value(&read, uuid) != NVDS_OK)
    {
        if (!board_random_words(words, 4))
            return false;
        uuid[6] = (uuid[6] & 0x0f) | 0x40;
        uuid[8] = (uuid[8] & 0x3f) | 0x80;
        if (!store_tag(UUID_TAG, uuid, sizeof(words), BLE_UPDATE_ONCE))
            return false;
        read.length = sizeof(words);
        if (sifli_nvds_read_tag_value(&read, uuid) != NVDS_OK)
            return false;
    }
    if (read.length != sizeof(words))
        return false;
    rt_snprintf(device_uuid, sizeof(device_uuid),
                "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                uuid[0], uuid[1], uuid[2], uuid[3], uuid[4], uuid[5], uuid[6], uuid[7],
                uuid[8], uuid[9], uuid[10], uuid[11], uuid[12], uuid[13], uuid[14], uuid[15]);
    return true;
}

const char *voice_ble_uuid(void)
{
    return device_uuid;
}

static bool encrypted_bond(uint8_t link)
{
    return link == connected && connection_manager_get_enc_state(link) == ENC_STATE_ON &&
           connection_manager_get_bond_state(link) == BOND_STATE_BONDED;
}

bool voice_ble_is_owner_addr(const ble_gap_addr_t *peer)
{
    return has_owner && peer->addr_type == owner.addr_type &&
           memcmp(peer->addr.addr, owner.addr.addr, sizeof(owner.addr.addr)) == 0;
}

static bool authorized(uint8_t link)
{
    ble_gap_addr_t peer;
    if (!encrypted_bond(link) || connection_manager_get_addr_by_conn_idx(link, &peer) != CM_STATUS_OK)
        return false;
    return voice_ble_is_owner_addr(&peer);
}

static void authorize_peer(uint8_t link)
{
    ble_gap_addr_t peer;
    if (!pair_window || !encrypted_bond(link) ||
        connection_manager_get_addr_by_conn_idx(link, &peer) != CM_STATUS_OK)
        return;
    bool same = authorized(link);
    if (!same)
    {
        if (!store_tag(OWNER_TAG, &peer, sizeof(peer), BLE_UPDATE_ALWAYS))
            return;
        owner = peer;
        has_owner = true;
    }
    pair_window = false;
    connection_manager_set_bond_ack(BOND_REJECT);
}

static uint16_t *ccc(uint8_t index)
{
    switch (index)
    {
    case CONTROL_CCC: return &control_ccc;
    case STREAM_CCC: return &stream_ccc;
    case OTA_CCC: return &ota_ccc;
    default: return NULL;
    }
}

static uint8_t *gatt_read(uint8_t link, uint8_t index, uint16_t *length)
{
    static uint8_t value;
    *length = 0;
    if (ccc(index))
    {
        *length = 2;
        return (uint8_t *)ccc(index);
    }
    if (index != AUTH)
        return NULL;
    value = authorized(link);
    *length = 1;
    return &value;
}

static uint8_t gatt_write(uint8_t link, sibles_set_cbk_t *write)
{
    if (link != connected || write->offset)
        return SIBLES_ATT_ERR_WRITE_NOT_PERMITTED;
    if (ccc(write->idx))
    {
        if (write->len != 2 || write->value[1] || write->value[0] > 1)
            return SIBLES_ATT_ERR_INVALID_ATTRIBUTE_VAL_LEN;
        *ccc(write->idx) = write->value[0];
        if (write->idx == STREAM_CCC && !stream_ccc)
            wake_duration = 0;
        else if (write->value[0])
            voice_ble_wake_window(VOICE_WAKE_BUTTON);
        board_signal_work();
        return 0;
    }
    if (!authorized(link))
        return SIBLES_ATT_ERR_INSUFF_AUTHOR;
    if (write->idx == OTA_RX && ota_ccc && link_mtu >= 128 &&
        voice_ota_receive(session, write->value, write->len))
    {
        board_signal_work();
        return 0;
    }
    if (write->idx == CONTROL_RX && voice_rpc_receive(session, write->value, write->len))
    {
        board_signal_work();
        return 0;
    }
    return SIBLES_ATT_ERR_WRITE_NOT_PERMITTED;
}

bool voice_ble_pairing(void)
{
    return pair_window;
}

bool voice_ble_connected(void)
{
    return connected != 0xff;
}

static bool advertising_wanted(void)
{
    return !low_battery && (pair_window || has_owner);
}

bool voice_ble_advertising_idle(void)
{
    if (!advertising_wanted())
        return adv_state == ADV_ABSENT;
    return adv_pairing == pair_window && adv_state == ADV_RUNNING;
}

bool voice_ble_ready(void)
{
    uint8_t link = connected;
    return link != 0xff && authorized(link);
}

bool voice_ble_stream_ready(uint16_t size)
{
    return connected != 0xff && stream_ccc && size <= link_mtu - 3;
}

uint16_t voice_ble_stream_mtu(void)
{
    uint16_t mtu = link_mtu;
    return connected != 0xff && stream_ccc && mtu > 3 ? (uint16_t)(mtu - 3) : 0;
}

static bool notify(uint8_t index, uint16_t enabled, const uint8_t *frame, uint16_t length)
{
    uint8_t link = connected;
    if (link == 0xff || !enabled || !authorized(link) || length > link_mtu - 3)
        return false;
    sibles_value_t value = {.hdl = service, .idx = index,
                            .len = length, .value = (uint8_t *)frame};
    if (sibles_write_value(link, &value) != length)
        return false;
    last_tx = rt_tick_get();
    return true;
}

bool voice_ble_notify(bool control, const uint8_t *frame, uint16_t length)
{
    if (!control)
    {
        /* Keep a controller credit for RPC, and a second credit for input/audio
         * ahead of best-effort sensor samples and link wake-up packets. */
        unsigned reserve = frame[1] == 3 || frame[1] == 0 ? 2 : 1;
        if (sibles_get_tx_pkts() <= reserve)
            return false;
    }
    return notify(control ? CONTROL_TX : STREAM_TX, control ? control_ccc : stream_ccc, frame, length);
}

void voice_ble_wake_window(enum voice_wake_window window)
{
    if (app_controls_wake)
        return;
    if (window == VOICE_WAKE_OFF || !board_has_display() || !idle_params_requested || voice_ota_active())
    {
        wake_duration = 0;
        return;
    }
    rt_tick_t now = rt_tick_get();
    rt_tick_t duration = rt_tick_from_millisecond(window == VOICE_WAKE_AUDIO_END ? 5000 : 1500);
    /* Keep the original voice deadline when a button is released during recognition. */
    if (window == VOICE_WAKE_BUTTON && wake_duration > duration && now - wake_start < wake_duration)
        return;
    wake_interval = rt_tick_from_millisecond(180);
    wake_attempt = wake_start = now;
    wake_duration = duration;
}

rt_int32_t voice_ble_window_wait(void)
{
    if (!wake_duration)
        return RT_WAITING_FOREVER;
    rt_tick_t now = rt_tick_get();
    rt_tick_t elapsed = now - wake_start;
    if (elapsed >= wake_duration)
        return 1;
    rt_tick_t idle = now - last_tx;
    rt_tick_t since_attempt = now - wake_attempt;
    if (since_attempt < idle)
        idle = since_attempt;
    rt_tick_t due = idle < wake_interval ? wake_interval - idle : 1;
    return due < wake_duration - elapsed ? due : wake_duration - elapsed;
}

static void poll_wake_window(uint8_t link, rt_tick_t now)
{
    if (voice_ota_active())
    {
        wake_duration = 0;
        cm_conneciont_parameter_value_t current = {0};
        if (connection_manager_get_connetion_parameter(link, (uint8_t *)&current) == CM_STATUS_OK &&
            current.slave_latency > 0 &&
            now - wake_attempt >= rt_tick_from_millisecond(50) &&
            now - last_tx >= rt_tick_from_millisecond(50))
        {
            static const uint8_t nop[] = {2, 0, 0, 0};
            wake_attempt = now;
            voice_ble_notify(false, nop, sizeof(nop));
        }
        return;
    }
    if (!wake_duration)
        return;
    rt_tick_t elapsed = now - wake_start;
    if (elapsed >= wake_duration)
        wake_duration = 0;
    else if (now - wake_attempt >= wake_interval && now - last_tx >= wake_interval)
    {
        static const uint8_t nop[] = {2, 0, 0, 0};
        wake_attempt = now;
        voice_ble_notify(false, nop, sizeof(nop));
    }
}

bool voice_ble_notify_ota(const uint8_t *frame, uint16_t length)
{
    return notify(OTA_TX, ota_ccc, frame, length);
}

static void poll_link_parameters(uint8_t link, rt_tick_t now)
{
    bool ota = voice_ota_active();
    bool game = voice_rpc_game_imu_active();
    bool normal = !ota && !game;
    if (normal && (!control_ccc || !stream_ccc ||
                   (requested_profile == LINK_DEFAULT && now - connected_at < 3 * RT_TICK_PER_SECOND)))
        return;
    enum link_profile profile = ota ? LINK_OTA : (game ? LINK_GAME : LINK_NORMAL);
    if (requested_profile != profile)
    {
        requested_profile = profile;
        parameter_attempts = 0;
        parameter_check = now;
        idle_params_requested = false;
    }
    if ((int32_t)(now - parameter_check) < 0)
        return;
    if (parameter_attempts)
    {
        if (normal || parameter_attempts >= 8)
            return;
        cm_conneciont_parameter_value_t current = {0};
        if (connection_manager_get_connetion_parameter(link, (uint8_t *)&current) == CM_STATUS_OK &&
            current.interval > 0 && current.interval <= 16 && current.slave_latency == 0)
            return;
    }
    if (!authorized(link))
        return;

    /* Without the A3 fast-TX fix, an idle link can queue both edges of a
     * short press for 1.86 s. Limit that fallback to one skipped event. */
    uint16_t latency = voice_controller_fast_tx_installed() ? 30 : 1;
    /* Apple centrals reject requests unless min + 15 ms <= max (or both are
     * 15 ms), and max * (latency + 1) must stay within 2 s. */
    cm_customize_parameter params = {
        .connection_interval_min = normal ? 36 : 12,
        .connection_interval_max = normal ? 48 : 12,
        .connection_latency = normal ? latency : 0,
        .supervision_timeout = normal ? 600 : 400,
    };
    /* Use the same L2CAP procedure as C3. A central may choose a
     * different latency. Retry fast profiles if rejected during cooldown. */
    parameter_result = connection_manager_update_parameter(link, CONNECTION_MANAGER_INTERVAL_CUSTOMIZE,
                                                           (uint8_t *)&params);
    if (parameter_result == CM_PARAMETER_UPDATING)
    {
        parameter_check = now + 2 * RT_TICK_PER_SECOND;
        return;
    }
    ++parameter_attempts;
    if (!normal)
        parameter_check = now + 5 * RT_TICK_PER_SECOND;
    idle_params_requested = normal && (parameter_result == CM_STATUS_OK || parameter_result == CM_PARAMETER_SAME);
}

rt_int32_t voice_ble_setup_wait(void)
{
    uint8_t link = connected;
    if (link == 0xff)
    {
        if (!pair_window)
            return RT_WAITING_FOREVER;
        rt_int32_t left = (rt_int32_t)(pair_start + PAIR_WINDOW_TICKS - rt_tick_get());
        return left > 0 ? left : 1;
    }
    if (low_battery)
    {
        rt_int32_t left = (rt_int32_t)(low_disconnect_at - rt_tick_get());
        return left > 0 ? left : 1;
    }
    rt_tick_t deadline;
    if (control_ccc && stream_ccc && authorized(link) && requested_profile == LINK_DEFAULT)
        deadline = connected_at + 3 * RT_TICK_PER_SECOND;
    else if (requested_profile == LINK_NORMAL && !parameter_attempts && control_ccc && stream_ccc && authorized(link))
        deadline = parameter_check;
    else
        return RT_WAITING_FOREVER;
    rt_int32_t left = (rt_int32_t)(deadline - rt_tick_get());
    return left > 0 ? left : 1;
}

static int ble_event(uint16_t event, uint8_t *data, uint16_t len, uint32_t context)
{
    if (event == BLE_POWER_ON_IND)
    {
        power_on = true;
        board_signal_work();
    }
    else if (event == BLE_GAP_CONNECTED_IND)
    {
        ++session;
        stream_ccc = control_ccc = ota_ccc = 0;
        link_mtu = 23;
        connected_at = rt_tick_get();
        idle_params_requested = false;
        requested_profile = LINK_DEFAULT;
        connected = ((ble_gap_connect_ind_t *)data)->conn_idx;
        board_signal_work();
    }
    else if (event == BLE_GAP_DISCONNECTED_IND && connected == ((ble_gap_disconnected_ind_t *)data)->conn_idx)
    {
        last_disconnect = ((ble_gap_disconnected_ind_t *)data)->reason;
        connected = 0xff;
        voice_ble_reset_window();
        ++session;
        stream_ccc = control_ccc = ota_ccc = 0;
        board_signal_work();
    }
    else if (event == SIBLES_MTU_EXCHANGE_IND)
    {
        sibles_mtu_exchange_ind_t *ind = (void *)data;
        if (ind->conn_idx == connected && ind->mtu >= 23)
            link_mtu = ind->mtu;
    }
    else if (event == SIBLES_WRITE_VALUE_RSP || event == CONNECTION_MANAGER_ENCRYPT_IND_EVENT ||
             event == CONNECTION_MANAGER_PAIRING_SUCCEED)
        board_signal_work();
    else if (event == CONNECTION_MANAGER_PAIRING_FAILED)
        last_pair_error = ((ble_gap_bond_ind_t *)data)->data.reason;
    return 0;
}
BLE_EVENT_REGISTER(ble_event, NULL);

uint8_t sibles_advertising_disc_mode_get(void)
{
    return pair_window ? GAPM_ADV_MODE_GEN_DISC : GAPM_ADV_MODE_NON_DISC;
}

void voice_ble_pair(void)
{
    if (!stack_ready || connected != 0xff || board_low_battery())
        return;
    pair_start = rt_tick_get();
    pair_window = true;
    connection_manager_set_bond_ack(BOND_ACCEPT);
}

void voice_ble_pair_button(void)
{
    if (connected == 0xff)
        voice_ble_pair();
    else
    {
        ble_gap_disconnect_t req = {.conn_idx = connected, .reason = CO_ERROR_REMOTE_USER_TERM_CON};
        pair_after_disconnect = ble_gap_disconnect(&req) == HL_ERR_NO_ERROR;
    }
}

static uint8_t advertising_event(uint8_t event, void *context, void *data)
{
    if (event == SIBLES_ADV_EVT_ADV_STARTED)
    {
        sibles_adv_evt_startted_t *started = data;
        adv_state = started->status == 0 ? ADV_RUNNING : ADV_ABSENT;
        rt_kprintf("VoiceStick advertising status %u\n", started->status);
    }
    if (event == SIBLES_ADV_EVT_ADV_STOPPED)
        adv_state = ADV_STOPPED;
    if (event == SIBLES_ADV_EVT_ADV_DELETED)
        adv_state = ADV_ABSENT;
    board_signal_work();
    return 0;
}

static void advertise(void)
{
    bd_addr_t address;
    if (ble_get_public_address(&address) != HL_ERR_NO_ERROR)
        return;
    char name[8];
    rt_snprintf(name, sizeof(name), "VS-%02X%02X", address.addr[1], address.addr[0]);
    uint8_t gap_buffer[sizeof(ble_gap_dev_name_t) + sizeof(name)] __attribute__((aligned(4)));
    ble_gap_dev_name_t *gap_name = (void *)gap_buffer;
    gap_name->len = strlen(name);
    memcpy(gap_name->name, name, gap_name->len);
    ble_gap_set_dev_name(gap_name);

    uint8_t scan_buffer[sizeof(sibles_adv_type_name_t) + sizeof(name)];
    sibles_adv_type_name_t *scan_name = (void *)scan_buffer;
    scan_name->name_len = gap_name->len;
    memcpy(scan_name->name, name, scan_name->name_len);
    uint8_t pair_buffer[sizeof(sibles_adv_type_srv_uuid_t) + sizeof(sibles_adv_uuid_t)] = {0};
    sibles_adv_type_srv_uuid_t *pair = (void *)pair_buffer;
    pair->count = 1;
    pair->uuid_list[0].uuid_len = sizeof(pairing_uuid);
    memcpy(pair->uuid_list[0].uuid.uuid_128, pairing_uuid, sizeof(pairing_uuid));
    uint8_t reconnect_buffer[sizeof(pair_buffer)];
    memcpy(reconnect_buffer, pair_buffer, sizeof(pair_buffer));
    sibles_adv_type_srv_uuid_t *reconnect = (void *)reconnect_buffer;
    reconnect->uuid_list[0].uuid.uuid_128[0] = 7;

    adv_pairing = pair_window;
    sibles_advertising_para_t params = {0};
    params.own_addr_type = GAPM_STATIC_ADDR;
    params.config.adv_mode = SIBLES_ADV_CONNECT_MODE;
    params.config.mode_config.conn_config.interval = adv_pairing ? ADV_FAST_INTERVAL : ADV_RECONNECT_INTERVAL;
    if (first_advertisement && !adv_pairing)
    {
        /* On expiry the controller reports ADV_STOPPED. The normal restart
         * path then creates the low-power reconnect advertisement. */
        params.config.mode_config.conn_config.interval = ADV_FAST_INTERVAL;
        params.config.mode_config.conn_config.duration = ADV_BOOT_DURATION_10MS;
    }
    params.config.max_tx_pwr = 0x7f;
    params.evt_handler = advertising_event;
    if (adv_pairing && has_owner)
    {
        /* Keep both the pairing dialog and the saved host's scanner working.
         * The two 128-bit IDs must be split across the legacy ADV and SCAN_RSP. */
        params.adv_data.incompleted_uuid = pair;
        params.rsp_data.incompleted_uuid = reconnect;
    }
    else
        params.adv_data.completed_uuid = adv_pairing ? pair : reconnect;
    params.rsp_data.completed_name = scan_name;
    if (sibles_advertising_init(advertising, &params) == SIBLES_ADV_NO_ERR)
    {
        adv_state = ADV_BUSY;
        if (sibles_advertising_start(advertising) != SIBLES_ADV_NO_ERR)
            adv_state = ADV_ABSENT;
        else
            first_advertisement = false;
    }
}

void voice_ble_init(void)
{
    if (voice_rpc_init() && voice_ota_init())
    {
        sifli_ble_enable();
    }
}

void voice_ble_poll(void)
{
    if (power_on)
    {
        power_on = false;
        /* The SDK pairing path assumes the NVDS read always succeeds. */
        ble_gap_sec_key_t irk;
        if (ble_get_local_irk(&irk) != HL_ERR_NO_ERROR)
        {
            rt_kprintf("VoiceStick BLE identity unavailable\n");
            return;
        }
        sifli_nvds_read_tag_t read = {.tag = OWNER_TAG, .length = sizeof(owner)};
        if (!load_uuid())
            rt_kprintf("VoiceStick UUID storage failed\n");
        has_owner = sifli_nvds_read_tag_value(&read, (uint8_t *)&owner) == NVDS_OK && read.length == sizeof(owner);
        /* A full-range Service Changed on every boot interrupts discovery even
         * with an unchanged database. Record the layout after the owner uses it. */
        gatt_layout = fdb_calc_crc32(0, service_uuid, sizeof(service_uuid));
        gatt_layout = fdb_calc_crc32(gatt_layout, (const uint8_t *)attributes, sizeof(attributes));
        uint32_t previous_layout = 0;
        sifli_nvds_read_tag_t layout = {.tag = GATT_LAYOUT_TAG, .length = sizeof(previous_layout)};
        bool known = sifli_nvds_read_tag_value(&layout, (uint8_t *)&previous_layout) == NVDS_OK &&
                     layout.length == sizeof(previous_layout);
        save_gatt_layout = !known || previous_layout != gatt_layout;
        ble_svc_changed_send_set(known && save_gatt_layout ? SVC_CHANGE_IND_SEND_TYPE_ONCE
                                                          : SVC_CHANGE_IND_SEND_TYPE_NEVER);
        connection_manager_set_security_level(2);
        connection_manager_set_bond_cnf_iocap(GAP_IO_CAP_NO_INPUT_NO_OUTPUT);
        connection_manager_set_bond_ack(BOND_REJECT);
        BLE_GATT_SERVICE_INIT_128(svc, attributes, sizeof(attributes) / sizeof(attributes[0]),
            BLE_GATT_SERVICE_PERM_NOAUTH | BLE_GATT_SERVICE_PERM_UUID_128, service_uuid);
        service = sibles_register_svc_128(&svc);
        if (!service)
            return;
        sibles_register_cbk(service, gatt_read, gatt_write);
        stack_ready = true;
        if (!has_owner || migrated_default_mac)
        {
            migrated_default_mac = false;
            voice_ble_pair();
        }
    }
    if (!stack_ready)
        return;
    rt_tick_t now = rt_tick_get();
    bool low = board_low_battery();
    if (low && !low_battery)
    {
        voice_rpc_close_for("low_battery");
        low_disconnect_at = now + RT_TICK_PER_SECOND;
    }
    low_battery = low;

    if (pair_window && (low || (rt_tick_t)(now - pair_start) >= PAIR_WINDOW_TICKS))
    {
        pair_window = false;
        connection_manager_set_bond_ack(BOND_REJECT);
    }
    voice_ota_poll(session);
    voice_rpc_poll(session, link_mtu);
    uint8_t link = connected;
    if (link != 0xff)
    {
        if (low)
        {
            if ((rt_int32_t)(now - low_disconnect_at) >= 0)
            {
                ble_gap_disconnect_t req = {.conn_idx = link, .reason = CO_ERROR_REMOTE_USER_TERM_CON};
                ble_gap_disconnect(&req);
                low_disconnect_at = now + RT_TICK_PER_SECOND;
            }
            return;
        }
        authorize_peer(link);
        if (save_gatt_layout && control_ccc && stream_ccc && authorized(link))
        {
            save_gatt_layout = false;
            if (!store_tag(GATT_LAYOUT_TAG, &gatt_layout, sizeof(gatt_layout), BLE_UPDATE_ALWAYS))
                rt_kprintf("VoiceStick GATT layout storage failed\n");
        }
        poll_wake_window(link, rt_tick_get());
        poll_link_parameters(link, now);
        return;
    }
    if (pair_after_disconnect)
    {
        pair_after_disconnect = false;
        voice_ble_pair();
    }
    bool wanted = advertising_wanted();
    if (adv_state == ADV_RUNNING && (!wanted || adv_pairing != pair_window))
    {
        adv_state = ADV_BUSY;
        if (sibles_advertising_stop(advertising) != SIBLES_ADV_NO_ERR)
            adv_state = ADV_RUNNING;
    }
    else if (adv_state == ADV_STOPPED)
    {
        adv_state = ADV_BUSY;
        if (sibles_advertising_delete(advertising) != SIBLES_ADV_NO_ERR)
            adv_state = ADV_STOPPED;
    }
    else if (wanted && adv_state == ADV_ABSENT)
        advertise();
}

/* Read-only CDC production diagnostics. No identities or bond keys leave the device. */
void voice_ble_status(uint8_t status[12])
{
    uint8_t snapshot[] = {1, stack_ready, has_owner, pair_window, adv_state, adv_pairing,
                          connected, session, link_mtu & 255, last_pair_error, last_disconnect,
                          device_uuid[0] != 0};
    memcpy(status, snapshot, sizeof(snapshot));
}

void voice_ble_link_parameters(uint16_t out[5])
{
    cm_conneciont_parameter_value_t params = {0};
    uint8_t link = connected;
    if (link != 0xff)
        connection_manager_get_connetion_parameter(link, (uint8_t *)&params);
    out[0] = params.interval;
    out[1] = params.slave_latency;
    out[2] = params.supervision_timeout;
    out[3] = requested_profile | (parameter_attempts << 8);
    out[4] = parameter_result;
}
