#include <rtthread.h>
#include <rthw.h>
#include <string.h>
#include <stdio.h>
#include "cJSON.h"
#include "../../../common/rgb_effect_params.h"
#include "voice_ble.h"
#include "voice_rpc.h"
#include "voice_audio.h"
#include "voice_ota.h"
#include "board_sensor.h"
#include "board_power.h"
#include "board_haptic.h"
#include "board_a0.h"

#define MAX_JSON 1024
struct request
{
    uint32_t session;
    char text[MAX_JSON + 1];
};

static rt_mq_t requests;
static struct request incoming;
static size_t assembled;
static uint8_t rx_message, next_index, rx_count;
static rt_tick_t last_slice;
static char response[MAX_JSON + 1];
static size_t response_size, sent;
static uint8_t message_id, tx_index;
static uint16_t tx_mtu, input_id, next_id, input_seq;
static uint32_t current_session, buttons_mask, event_seq;
static uint16_t imu_id, imu_seq;
static unsigned imu_rate_hz;
static bool imu_gyro, imu_hold_mode, imu_streaming;
static uint32_t imu_hold_key, imu_last_buttons;
static rt_tick_t imu_sample_at;
static struct rt_event imu_event;
static bool imu_worker_started;
static volatile bool imu_want_hw, imu_hw_running, imu_hw_failed, imu_worker_busy;
static volatile unsigned imu_want_hz;
static volatile bool imu_want_gyro;
static volatile uint32_t imu_want_gen;
static uint32_t audio_lease_ms, audio_renewed;
enum { INPUT_SNAPSHOTS = 16 };
static uint8_t input_frames[INPUT_SNAPSHOTS][16];
static unsigned input_head, input_count;
static rt_tick_t imu_last, imu_interval, imu_renewed, imu_lease;
static char event_pending[256];
struct stream_closure { uint16_t id; const char *reason; };
static struct stream_closure closures[3];
static unsigned closure_count;
static bool battery_reported;
static struct battery_state previous_battery;

static void battery_json(char *out, size_t size, struct battery_state battery)
{
    if (!battery.valid)
        snprintf(out, size, "null");
    else
        snprintf(out, size, "{\"percent\":%u,\"charging\":%s,\"usb_powered\":%s}",
                 battery.percent, battery.charging ? "true" : "false", battery.usb ? "true" : "false");
}


static uint32_t now_ms(void)
{
    return (uint64_t)rt_tick_get() * 1000 / RT_TICK_PER_SECOND;
}

/* Dedicated low-priority worker so BMI270 cold config upload (~300 ms on battery)
 * never blocks voice_rpc_buttons(), AudioStreamFrame(START), or Opus encoding. */
static void imu_worker(void *arg)
{
    (void)arg;
    bool hw_on = false;
    uint32_t started_gen = 0;
    uint32_t failed_gen = 0;
    while (1)
    {
        rt_uint32_t recved = 0;
        rt_event_recv(&imu_event, 1, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR, RT_WAITING_FOREVER, &recved);

        for (;;)
        {
            rt_base_t irq = rt_hw_interrupt_disable();
            bool want = imu_want_hw;
            unsigned hz = imu_want_hz;
            bool gyro = imu_want_gyro;
            uint32_t gen = imu_want_gen;
            bool need_stop = hw_on && !want;
            bool need_start = want && (!hw_on || gen != started_gen) && gen != failed_gen;
            imu_worker_busy = need_stop || need_start;
            rt_hw_interrupt_enable(irq);

            if (need_stop)
            {
                board_imu_stop();
                hw_on = false;
                started_gen = 0;
                continue;
            }
            if (need_start)
            {
                bool ok = board_imu_start(hz, gyro);
                if (ok)
                {
                    hw_on = true;
                    started_gen = gen;
                    failed_gen = 0;
                }
                else
                {
                    hw_on = false;
                    started_gen = 0;
                    failed_gen = gen;
                }
                irq = rt_hw_interrupt_disable();
                bool still_current = imu_want_hw && imu_want_gen == gen;
                if (ok && still_current)
                {
                    imu_hw_running = true;
                    imu_hw_failed = false;
                    imu_sample_at = imu_last = rt_tick_get();
                }
                else if (!ok && still_current)
                {
                    imu_hw_failed = true;
                }
                rt_hw_interrupt_enable(irq);
                if (still_current)
                    board_signal_work();
                continue;
            }
            break;
        }
    }
}

static bool imu_begin_streaming(void)
{
    if (imu_streaming)
        return true;
    voice_ble_wake_window(VOICE_WAKE_OFF);
    imu_streaming = true;
    imu_sample_at = imu_last = rt_tick_get();
    if (!imu_worker_started)
    {
        if (!board_imu_start(imu_rate_hz, imu_gyro))
        {
            imu_streaming = false;
            return false;
        }
        imu_hw_running = true;
        return true;
    }
    rt_base_t irq = rt_hw_interrupt_disable();
    imu_want_hz = imu_rate_hz;
    imu_want_gyro = imu_gyro;
    if (++imu_want_gen == 0)
        ++imu_want_gen;
    imu_hw_running = false;
    imu_hw_failed = false;
    imu_want_hw = true;
    imu_worker_busy = true;
    rt_hw_interrupt_enable(irq);
    rt_event_send(&imu_event, 1);
    return true;
}

static void imu_stop_streaming(void)
{
    if (!imu_streaming)
        return;
    imu_streaming = false;
    if (!imu_worker_started)
    {
        imu_hw_running = false;
        board_imu_stop();
        return;
    }
    rt_base_t irq = rt_hw_interrupt_disable();
    imu_want_hw = false;
    imu_hw_running = false;
    imu_hw_failed = false;
    if (++imu_want_gen == 0)
        ++imu_want_gen;
    imu_worker_busy = true;
    rt_hw_interrupt_enable(irq);
    rt_event_send(&imu_event, 1);
}

static void close_imu(void)
{
    imu_stop_streaming();
    imu_id = 0;
    imu_hold_mode = false;
    imu_hold_key = 0;
}

bool voice_rpc_game_imu_active(void)
{
    return imu_streaming && imu_rate_hz == 100;
}

bool voice_rpc_imu_active(void)
{
    return imu_streaming || imu_worker_busy;
}

/* Each hardware resource has at most one live stream. New opens wait for
 * pending closure events so the three slots also cover overlapping causes. */
static void closed(uint16_t id, const char *reason)
{
    if (!id)
        return;
    for (unsigned i = 0; i < closure_count; ++i)
        if (closures[i].id == id)
            return;
    RT_ASSERT(closure_count < sizeof(closures) / sizeof(closures[0]));
    closures[closure_count++] = (struct stream_closure){id, reason};
}

void voice_rpc_close_for(const char *reason)
{
    closed(input_id, reason);
    closed(imu_id, reason);
    closed(voice_audio_id(), reason);
    input_id = 0;
    close_imu();
    audio_lease_ms = 0;
    voice_audio_close(true);
}

static const char *string_field(const cJSON *obj, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

static const char *open_imu(uint16_t id, const cJSON *params)
{
    if (!board_imu_ready())
        return "unsupported";
    const bool reuse = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "reuse_matching"));
    const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(params, "format");
    const cJSON *channels = cJSON_GetObjectItemCaseSensitive(fmt, "channels");
    const char *accel = cJSON_GetStringValue(cJSON_GetArrayItem(channels, 0));
    const char *gyro = cJSON_GetStringValue(cJSON_GetArrayItem(channels, 1));
    int count = cJSON_GetArraySize(channels);
    double hz = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(fmt, "rate_hz"));
    const cJSON *tr = cJSON_GetObjectItemCaseSensitive(params, "trigger");
    bool requested_hold = false;
    uint32_t requested_key = 0;
    if (tr != NULL)
    {
        if (!cJSON_IsObject(tr))
            return "invalid_params";
        const char *mode = string_field(tr, "mode");
        if (strcmp(mode, "button_hold") == 0)
        {
            static const char *const keys[] = {"primary", "secondary", "prev", "next"};
            const char *btn = string_field(tr, "button");
            unsigned i = 0;
            while (i < 4 && strcmp(btn, keys[i]) != 0)
                ++i;
            if (i >= board_button_count())
                return "invalid_params";
            requested_hold = true;
            requested_key = 1u << i;
        }
        else if (strcmp(mode, "immediate") != 0)
            return "unsupported";
    }
    double lease = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(params, "lease_ms"));
    if (!cJSON_IsArray(channels))
        return "invalid_params";
    if (!requested_hold && (!(lease >= 500 && lease <= 5000) || lease != (uint32_t)lease))
        return "invalid_params";
    if ((hz != 50 && hz != 100) || !accel || strcmp(accel, "accel") ||
        (count != 1 && !(count == 2 && gyro && strcmp(gyro, "gyro") == 0)))
        return "unsupported";
    const bool requested_gyro = count == 2;
    if (imu_id)
    {
        if (reuse && imu_hold_mode == requested_hold && imu_hold_key == requested_key &&
            imu_rate_hz == (unsigned)hz && imu_gyro == requested_gyro)
        {
            if (!imu_hold_mode)
            {
                imu_renewed = rt_tick_get();
                imu_lease = rt_tick_from_millisecond((uint32_t)lease);
            }
            return NULL;
        }
        /* Allow an immediate game/shake IMU request to supersede a button_hold stream
         * even if the user is currently holding the primary button to claim the device. */
        if (imu_hold_mode && !requested_hold)
            close_imu();
        else
            return "busy";
    }
    if (!voice_ble_stream_ready(requested_gyro ? 24 : 18))
        return "busy";
    imu_id = id;
    imu_seq = 0;
    imu_gyro = requested_gyro;
    imu_rate_hz = (unsigned)hz;
    imu_interval = rt_tick_from_millisecond(1000 / imu_rate_hz);
    imu_hold_mode = requested_hold;
    imu_hold_key = requested_key;
    imu_last_buttons = buttons_mask;
    if (!imu_hold_mode)
    {
        imu_renewed = rt_tick_get();
        imu_lease = rt_tick_from_millisecond((uint32_t)lease);
        if (!imu_begin_streaming())
        {
            close_imu();
            return "internal";
        }
    }
    else if ((buttons_mask & imu_hold_key) != 0)
    {
        if (!imu_begin_streaming())
        {
            close_imu();
            return "internal";
        }
    }
    return NULL;
}

static void imu_buttons(uint32_t mask)
{
    if (!imu_id || !imu_hold_mode)
        return;
    bool down = (mask & imu_hold_key) != 0;
    bool edge = ((mask ^ imu_last_buttons) & imu_hold_key) != 0;
    imu_last_buttons = mask;
    if (!edge)
        return;
    if (down)
    {
        if (!imu_begin_streaming())
        {
            closed(imu_id, "error");
            close_imu();
        }
    }
    else
        imu_stop_streaming();
}

static void poll_imu(void)
{
    if (!imu_id || !imu_streaming)
        return;
    rt_tick_t tick = rt_tick_get();
    if (!imu_hold_mode && tick - imu_renewed >= imu_lease)
    {
        closed(imu_id, "lease_expired");
        close_imu();
        return;
    }
    if (imu_hw_failed)
    {
        closed(imu_id, "error");
        close_imu();
        return;
    }
    if (!imu_hw_running)
        return;
    if (tick - imu_last < imu_interval)
        return;
    imu_last = tick;
    int16_t axes[6];
    if (!board_imu_sample(axes))
    {
        if (tick - imu_sample_at >= RT_TICK_PER_SECOND)
        {
            closed(imu_id, "error");
            close_imu();
        }
        return;
    }
    imu_sample_at = tick;
    uint8_t frame[24] = {2, 3, imu_gyro ? 20 : 14};
    uint32_t timestamp = now_ms();
    memcpy(frame + 4, &imu_id, 2);
    memcpy(frame + 6, &imu_seq, 2);
    memcpy(frame + 8, &timestamp, 4);
    memcpy(frame + 12, axes, imu_gyro ? 12 : 6);
    ++imu_seq;
    voice_ble_notify(false, frame, 4 + frame[2]);
}

bool voice_rpc_init(void)
{
    requests = rt_mq_create("vs_rpc", sizeof(struct request), 4, RT_IPC_FLAG_FIFO);
    if (requests == RT_NULL)
        return false;
    if (!imu_worker_started)
    {
        rt_event_init(&imu_event, "vs_imue", RT_IPC_FLAG_FIFO);
        rt_thread_t thread = rt_thread_create("vs_imu", imu_worker, RT_NULL,
                                              2048, RT_MAIN_THREAD_PRIORITY, 5);
        if (thread)
        {
            imu_worker_started = true;
            rt_thread_startup(thread);
        }
    }
    return true;
}

/* Called serially by the BLE stack. Queue complete requests to the app thread. */
bool voice_rpc_receive(uint32_t session, const uint8_t *frame, uint16_t length)
{
    if (length < 4 || frame[0] != 2 || (frame[2] | (frame[3] << 8)) != length - 4)
        return false;
    if (frame[1] == 0x10)
    {
        assembled = 0;
        if (length - 4 > MAX_JSON)
            return false;
        memcpy(incoming.text, frame + 4, length - 4);
        incoming.text[length - 4] = 0;
    }
    else if (frame[1] == 0x1f && length > 7)
    {
        uint8_t index = frame[5], count = frame[6];
        if (index == 0)
        {
            rx_message = frame[4];
            rx_count = count;
            next_index = 0;
            assembled = 0;
            incoming.session = session;
        }
        if (count < 2 || index >= count || count != rx_count || index != next_index ||
            frame[4] != rx_message || incoming.session != session ||
            (index && (!assembled || rt_tick_get() - last_slice >= 2 * RT_TICK_PER_SECOND)) ||
            assembled + length - 7 > MAX_JSON)
        {
            assembled = 0;
            return false;
        }
        memcpy(incoming.text + assembled, frame + 7, length - 7);
        assembled += length - 7;
        last_slice = rt_tick_get();
        if (++next_index < count)
            return true;
        incoming.text[assembled] = 0;
        assembled = 0;
    }
    else
        return false;
    incoming.session = session;
    return requests && rt_mq_send(requests, &incoming, sizeof(incoming)) == RT_EOK;
}

static void dispatch(const char *text)
{
    cJSON *req = cJSON_ParseWithOpts(text, NULL, 1);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(req, "id");
    bool notification = id == NULL;
    const char *method = string_field(req, "method");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(req, "params");
    if (notification && strcmp(method, "display.set") && strcmp(method, "stream.renew") &&
        strcmp(method, "output.set"))
    {
        cJSON_Delete(req);
        return;
    }
    if (!notification && (!cJSON_IsNumber(id) || id->valuedouble < 1 || id->valuedouble > UINT32_MAX ||
        id->valuedouble != (uint32_t)id->valuedouble))
    {
        cJSON_Delete(req);
        return;
    }
    static char result[MAX_JSON - 64];
    strcpy(result, "{}");
    const char *error = NULL;
    if (strcmp(method, "device.get_info") == 0)
    {
        char battery[64];
        previous_battery = board_battery();
        battery_reported = true;
        battery_json(battery, sizeof(battery), previous_battery);
        snprintf(result, sizeof(result), "{\"protocol_version\":2,\"hardware\":\"voicestick_sf32\","
               "\"firmware_version\":\"" VOICESTICK_VERSION "\",\"device_uuid\":\"%s\",\"max_message_bytes\":1024,"
               "\"ota\":{\"max_chunk_bytes\":%u,\"window_bytes\":%u},"
               "\"nop_window\":{\"min_interval_ms\":100,\"max_interval_ms\":1000,\"max_lease_ms\":10000},"
               "\"buttons\":[\"primary\",\"secondary\"%s],"
               "\"streams\":{\"input\":{},\"audio_in\":{\"codecs\":[\"opus\"],\"sample_rates\":[16000],"
               "\"channels\":[1],\"frame_ms\":[60],\"triggers\":[\"button_hold\",\"button_toggle\",\"immediate\"]}%s},"
               "\"display\":%s,\"outputs\":{\"haptic\":{\"max_duration_ms\":2000,\"freq_hz\":[50,500]}},\"battery\":%s}", voice_ble_uuid(),
               (unsigned)VOICE_OTA_CHUNK_BYTES, (unsigned)VOICE_OTA_WINDOW_BYTES,
               board_button_count() == 4 ? ",\"prev\",\"next\"" : "",
               board_imu_ready() ? ",\"imu\":{\"channels\":[\"accel\",\"gyro\"],\"coordinate_frame\":\"right_up_front\","
                   "\"rates_hz\":[50,100],\"accel_lsb_per_g\":8192,\"gyro_lsb_per_dps\":16.384,"
                   "\"max_lease_ms\":5000,\"triggers\":[\"immediate\",\"button_hold\"]}" : "",
               board_has_display() ? "{\"output\":\"rgb\",\"effects\":[\"breathe\"],\"scenes\":[\"idle\",\"recording\",\"busy\",\"error\"]}" : "null",
               battery);
    }
    else if (strcmp(method, "output.set") == 0)
    {
        const char *kind = string_field(params, "kind");
        if (strcmp(kind, "haptic") == 0)
        {
            const cJSON *intensity = cJSON_GetObjectItemCaseSensitive(params, "intensity");
            const cJSON *duty = cJSON_GetObjectItemCaseSensitive(params, "duty_pct");
            const cJSON *dur = cJSON_GetObjectItemCaseSensitive(params, "duration_ms");
            const cJSON *freq = cJSON_GetObjectItemCaseSensitive(params, "freq_hz");
            const cJSON *brake = cJSON_GetObjectItemCaseSensitive(params, "brake");
            double inten = cJSON_IsNumber(intensity) ? intensity->valuedouble : 0.85;
            if (inten < 0.0)
                inten = 0.0;
            else if (inten > 1.0)
                inten = 1.0;
            uint16_t duty_pct = cJSON_IsNumber(duty)
                ? (uint16_t)(duty->valueint < 0 ? 0 : (duty->valueint > 100 ? 100 : duty->valueint))
                : (inten <= 0.0 ? 0 : (uint16_t)(45.0 + inten * 55.0 + 0.5));
            uint16_t duration_ms = cJSON_IsNumber(dur)
                ? (uint16_t)(dur->valueint < 1 ? 1 : (dur->valueint > 2000 ? 2000 : dur->valueint))
                : 12;
            uint16_t freq_hz = cJSON_IsNumber(freq)
                ? (uint16_t)(freq->valueint < 50 ? 50 : (freq->valueint > 500 ? 500 : freq->valueint))
                : 170;
            /* Remap legacy host/game Z-axis (235 Hz) & VL120628H (190-215 Hz)
             * presets to the 170 Hz X-axis LRA natural resonance. */
            if (freq_hz >= 188 && freq_hz <= 245)
                freq_hz = 170;
            uint16_t brake_hc = cJSON_IsNumber(brake)
                ? (uint16_t)(brake->valueint < 0 ? 0 : (brake->valueint > 10 ? 10 : brake->valueint))
                : 1;
            if (duration_ms == 35 && brake_hc == 3 && !cJSON_IsNumber(duty))
            {
                duration_ms = 12;
                brake_hc = 1;
            }
            board_haptic_trigger(freq_hz, duty_pct, duration_ms, brake_hc);
        }
        else
        {
            const cJSON *rgb = cJSON_GetObjectItemCaseSensitive(params, "rgb");
            const cJSON *hint = cJSON_GetObjectItemCaseSensitive(params, "low_battery_hint");
            uint32_t period_ms;
            if (!board_has_display() || strcmp(kind, "rgb"))
                error = "unsupported";
            else if (!cJSON_IsNumber(rgb) || rgb->valuedouble != rgb->valueint ||
                     rgb->valueint < 0 || rgb->valueint > 0xffffff || (hint && !cJSON_IsBool(hint)) ||
                     !rgb_effect_period(params, &period_ms))
                error = "invalid_params";
            else
                board_display_rgb(rgb->valueint, period_ms);
        }
    }
    else if (strcmp(method, "display.set") == 0)
    {
        const cJSON *label = cJSON_GetObjectItemCaseSensitive(params, "text");
        if (!board_has_display())
            error = "unsupported";
        else if ((label && !cJSON_IsString(label)) ||
                 !board_display_scene(string_field(params, "scene"), string_field(params, "text")))
            error = "invalid_params";
    }
    else if (strcmp(method, "link.set_nop_window") == 0)
    {
        const cJSON *interval = cJSON_GetObjectItemCaseSensitive(params, "interval_ms");
        const cJSON *lease = cJSON_GetObjectItemCaseSensitive(params, "lease_ms");
        if (!cJSON_IsNumber(lease) || lease->valuedouble != lease->valueint ||
            lease->valueint < 0 || lease->valueint > 10000 ||
            (lease->valueint == 0 ? interval != NULL :
             (!cJSON_IsNumber(interval) || interval->valuedouble != interval->valueint ||
              interval->valueint < 100 || interval->valueint > 1000)))
            error = "invalid_params";
        else if (!voice_ble_set_window(interval ? interval->valueint : 0, lease->valueint))
            error = "busy";
    }
    else if (strcmp(method, "device.reset") == 0)
    {
        voice_ble_reset_window();
        input_id = audio_lease_ms = 0;
        board_display_scene("idle", NULL);
        voice_audio_close(true);
        close_imu();
    }
    else if (strcmp(method, "stream.start") == 0 && (board_low_battery() || voice_ota_active() || closure_count))
        error = "busy";
    else if (strcmp(method, "stream.start") == 0)
    {
        bool audio = strcmp(string_field(params, "kind"), "audio_in") == 0;
        bool imu = strcmp(string_field(params, "kind"), "imu") == 0;
        if (!imu && !audio && strcmp(string_field(params, "kind"), "input") != 0)
            error = "unsupported";
        else if (!imu && !audio && (input_id || !voice_ble_stream_ready(16)))
            error = "busy";
        else
        {
            const uint16_t existing_audio = audio ? voice_audio_id() : 0;
            if (!existing_audio && ++next_id == 0)
                ++next_id;
            if (audio || imu)
            {
                if (audio)
                {
                    const cJSON *lease = cJSON_GetObjectItemCaseSensitive(params, "lease_ms");
                    double ms = cJSON_GetNumberValue(lease);
                    if (lease && (!(ms >= 1 && ms <= INT32_MAX) || ms != (uint32_t)ms ||
                        strcmp(string_field(cJSON_GetObjectItemCaseSensitive(params, "trigger"), "mode"), "immediate")))
                        error = "invalid_params";
                    else if (existing_audio && audio_lease_ms != (lease ? (uint32_t)ms : 0))
                        error = "busy";
                    else
                        error = voice_audio_open(existing_audio ? existing_audio : next_id, params, buttons_mask);
                    if (!error && !existing_audio)
                    {
                        audio_lease_ms = lease ? (uint32_t)ms : 0;
                        audio_renewed = now_ms();
                    }
                }
                else
                    error = open_imu(next_id, params);
                snprintf(result, sizeof(result), "{\"stream_id\":%u}", audio ? voice_audio_id() : imu_id);
            }
            else
            {
                input_id = next_id;
                input_seq = input_head = input_count = 0;
                snprintf(result, sizeof(result), "{\"stream_id\":%u,\"buttons_mask\":%lu}",
                         input_id, (unsigned long)buttons_mask);
            }
        }
    }
    else if (strcmp(method, "stream.stop") == 0 || strcmp(method, "stream.renew") == 0)
    {
        const cJSON *stream = cJSON_GetObjectItemCaseSensitive(params, "stream_id");
        if (!cJSON_IsNumber(stream) || stream->valuedouble < 1 || stream->valuedouble > 65535 || stream->valuedouble != stream->valueint)
            error = "invalid_params";
        else if (stream->valueint == imu_id)
        {
            if (strcmp(method, "stream.renew") == 0)
            {
                if (!imu_hold_mode)
                    imu_renewed = rt_tick_get();
            }
            else
                close_imu();
        }
        else if (stream->valueint == voice_audio_id())
        {
            if (strcmp(method, "stream.stop") == 0)
            {
                audio_lease_ms = 0;
                voice_audio_close(true);
            }
            else if (audio_lease_ms)
                audio_renewed = now_ms();
            else
                error = "not_found";
        }
        else if (stream->valueint != input_id || !strcmp(method, "stream.renew"))
            error = "not_found";
        else if (strcmp(method, "stream.stop") == 0)
            input_id = 0;
    }
    else
        error = "unsupported";
    if (notification)
    {
        cJSON_Delete(req);
        return;
    }
    unsigned long request_id = (uint32_t)id->valuedouble;
    if (error)
        snprintf(response, sizeof(response), "{\"id\":%lu,\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}", request_id, error, error);
    else
        snprintf(response, sizeof(response), "{\"id\":%lu,\"result\":%s}", request_id, result);
    cJSON_Delete(req);
    response_size = strlen(response);
    sent = tx_index = 0;
    ++message_id;
}

bool voice_rpc_pending(void)
{
    return response_size || input_count || closure_count || event_pending[0] ||
           (requests && requests->entry);
}

void voice_rpc_poll(uint32_t session, uint16_t mtu)
{
    if (session != current_session)
    {
        current_session = session;
        board_display_scene("idle", NULL);
        response_size = input_id = next_id = 0;
        voice_audio_close(false);
        close_imu();
        closure_count = audio_lease_ms = event_seq = 0;
        battery_reported = false;
        event_pending[0] = 0;
    }
    bool expired = audio_lease_ms && now_ms() - audio_renewed >= audio_lease_ms;
    if (voice_audio_failed() || expired)
    {
        closed(voice_audio_id(), expired ? "lease_expired" : "error");
        audio_lease_ms = 0;
        voice_audio_close(true);
    }
    if (input_id && input_count && voice_ble_notify(false, input_frames[input_head], 16))
    {
        input_head = (input_head + 1) % INPUT_SNAPSHOTS;
        --input_count;
    }
    voice_audio_poll();
    poll_imu();
    if (closure_count && !event_pending[0] && !voice_audio_closing())
    {
        struct stream_closure event = closures[--closure_count];
        snprintf(event_pending, sizeof(event_pending),
                 "{\"event\":\"stream.closed\",\"seq\":%lu,\"timestamp_ms\":%lu,"
                 "\"data\":{\"stream_id\":%u,\"reason\":\"%s\"}}",
                 (unsigned long)++event_seq, (unsigned long)now_ms(), event.id, event.reason);
    }
    struct battery_state battery = board_battery();
    if (!event_pending[0] && battery_reported && battery.valid &&
        (!previous_battery.valid || battery.usb != previous_battery.usb || battery.charging != previous_battery.charging ||
         battery.percent != previous_battery.percent))
    {
        char fields[64];
        battery_json(fields, sizeof(fields), battery);
        snprintf(event_pending, sizeof(event_pending), "{\"event\":\"battery.changed\","
                 "\"seq\":%lu,\"timestamp_ms\":%lu,\"data\":%s}",
                 (unsigned long)++event_seq, (unsigned long)now_ms(), fields);
        previous_battery = battery;
    }
    if (!response_size && event_pending[0])
    {
        strcpy(response, event_pending);
        response_size = strlen(response);
        event_pending[0] = 0;
        sent = tx_index = 0;
        ++message_id;
        tx_mtu = mtu > 247 ? 247 : mtu;
    }
    if (!response_size)
    {
        static struct request pending;
        if (rt_mq_recv(requests, &pending, sizeof(pending), 0) != RT_EOK || pending.session != session)
            return;
        dispatch(pending.text);
        tx_mtu = mtu > 247 ? 247 : mtu;
    }
    if (!response_size)
        return;
    uint8_t frame[244] = {2, 0x10};
    unsigned header = 4;
    size_t chunk = response_size;
    if (response_size > tx_mtu - 7)
    {
        header = 7;
        size_t capacity = tx_mtu - 10;
        frame[1] = 0x1f;
        frame[4] = message_id;
        frame[5] = tx_index;
        frame[6] = (response_size + capacity - 1) / capacity;
        chunk = response_size - sent;
        if (chunk > capacity)
            chunk = capacity;
    }
    frame[2] = chunk + header - 4;
    memcpy(frame + header, response + sent, chunk);
    if (voice_ble_notify(true, frame, header + chunk))
    {
        sent += chunk;
        ++tx_index;
        if (sent == response_size)
            response_size = 0;
    }
}

void voice_rpc_buttons(uint32_t mask)
{
    buttons_mask = mask;
    voice_audio_buttons(mask);
    imu_buttons(mask);
    if (!input_id)
        return;
    /* Preserve debounced edges through temporary controller congestion.
     * A sustained outage discards the oldest snapshot, with a sequence gap. */
    if (input_count == INPUT_SNAPSHOTS)
    {
        input_head = (input_head + 1) % INPUT_SNAPSHOTS;
        --input_count;
    }
    uint8_t *frame = input_frames[(input_head + input_count++) % INPUT_SNAPSHOTS];
    uint32_t ms = now_ms();
    memcpy(frame, (const uint8_t[]){2, 4, 12, 0}, 4);
    memcpy(frame + 4, &input_id, 2);
    memcpy(frame + 6, &input_seq, 2);
    memcpy(frame + 8, &ms, 4);
    memcpy(frame + 12, &mask, 4);
    ++input_seq;
    board_signal_work();
}
