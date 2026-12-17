#include <rtthread.h>
#include <string.h>
#include "opus.h"
#include "recorder.h"
#include "board_a0.h"
#include "voice_ble.h"
#include "voice_rpc.h"
#include "voice_audio.h"

enum { SAMPLES = 960, MIN_PAYLOAD = 150, MAX_PAYLOAD = 256, HEADER = 18 };
enum { MIN_BITRATE = 20000, MAX_BITRATE = 28000 };
enum { IMMEDIATE, HOLD, TOGGLE };
static int trigger;
static bool local_feedback;
static uint32_t key, last_buttons, sequence, start_ms, end_ms, sample_position;
static uint16_t stream_id, packet_size, payload_limit;
static bool capturing, ending, closing, start_pending, fault;
static OpusEncoder *encoder;
static uint8_t packet[HEADER + MAX_PAYLOAD];
static int16_t samples[SAMPLES];

static uint32_t now_ms(void)
{
    return (uint64_t)rt_tick_get() * 1000 / RT_TICK_PER_SECOND;
}

static bool field_is(const cJSON *obj, const char *field, const char *value)
{
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, field));
    return text && strcmp(text, value) == 0;
}

static void prepare(uint8_t flags, uint32_t timestamp, uint16_t bytes)
{
    packet[0] = 2;
    packet[1] = 1;
    packet[2] = HEADER;
    packet[3] = packet[7] = 0;
    memcpy(packet + 4, &stream_id, 2);
    packet[6] = flags;
    memcpy(packet + 8, &sequence, 4);
    memcpy(packet + 12, &timestamp, 4);
    memcpy(packet + 16, &bytes, 2);
    packet_size = HEADER + bytes;
}

static bool begin(void)
{
    if (!recorder_stream_begin())
    {
        fault = true;
        return false;
    }
    voice_ble_wake_window(VOICE_WAKE_OFF);
    opus_encoder_ctl(encoder, OPUS_RESET_STATE);
    capturing = start_pending = true;
    start_ms = now_ms();
    sample_position = 0;
    return true;
}

static void finish(void)
{
    if (capturing)
    {
        end_ms = now_ms();
        recorder_stream_stop();
        capturing = false;
        ending = true;
    }
}

const char *voice_audio_open(uint16_t id, const cJSON *params, uint32_t buttons)
{
    const bool reuse = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "reuse_matching"));
    if ((stream_id || recorder_active()) && (!reuse || !stream_id || closing || fault))
        return "busy";
    const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(params, "format");
    const cJSON *tr = cJSON_GetObjectItemCaseSensitive(params, "trigger");
    if (!cJSON_IsObject(fmt) || !cJSON_IsObject(tr))
        return "invalid_params";
    if (!field_is(fmt, "codec", "opus") ||
        cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(fmt, "sample_rate")) != 16000 ||
        cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(fmt, "channels")) != 1 ||
        cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(fmt, "frame_ms")) != 60)
        return "unsupported";
    int requested_trigger;
    uint32_t requested_key = 0;
    if (field_is(tr, "mode", "immediate"))
        requested_trigger = IMMEDIATE;
    else
    {
        if (field_is(tr, "mode", "button_hold"))
            requested_trigger = HOLD;
        else if (field_is(tr, "mode", "button_toggle"))
            requested_trigger = TOGGLE;
        else
            return "unsupported";
        static const char *const keys[] = {"primary", "secondary", "prev", "next"};
        unsigned i = 0;
        while (i < 4 && !field_is(tr, "button", keys[i]))
            ++i;
        if (i >= board_button_count())
            return "invalid_params";
        requested_key = 1u << i;
    }
    const cJSON *feedback = cJSON_GetObjectItemCaseSensitive(params, "local_display_feedback");
    if (feedback && !cJSON_IsBool(feedback))
        return "invalid_params";
    const bool requested_feedback = cJSON_IsTrue(feedback);
    if (stream_id)
        return trigger == requested_trigger && key == requested_key && local_feedback == requested_feedback
            ? NULL : "busy";
    uint16_t max_frame = voice_ble_stream_mtu();
    if (max_frame < HEADER + MIN_PAYLOAD)
        return "busy";
    uint16_t limit = max_frame - HEADER;
    if (limit > MAX_PAYLOAD)
        limit = MAX_PAYLOAD;
    /* Leave ~10% headroom for constrained VBR bursts on plosive consonants. */
    int32_t bitrate = (int32_t)((uint32_t)limit * 90u * 8u / 6u);
    if (bitrate < MIN_BITRATE)
        bitrate = MIN_BITRATE;
    if (bitrate > MAX_BITRATE)
        bitrate = MAX_BITRATE;
    int error;
    encoder = opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &error);
    if (!encoder)
        return "internal";
    opus_encoder_ctl(encoder, OPUS_SET_BITRATE(bitrate));
    opus_encoder_ctl(encoder, OPUS_SET_VBR(1));
    opus_encoder_ctl(encoder, OPUS_SET_VBR_CONSTRAINT(1));
    opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(6));
    opus_encoder_ctl(encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    payload_limit = limit;
    trigger = requested_trigger;
    key = requested_key;
    local_feedback = requested_feedback;
    stream_id = id;
    sequence = 0;
    last_buttons = buttons;
    if ((trigger == IMMEDIATE || (trigger == HOLD && (buttons & key))) && !begin())
    {
        voice_audio_close(false);
        return "internal";
    }
    return NULL;
}

uint16_t voice_audio_id(void)
{
    return stream_id;
}

void voice_audio_close(bool notify)
{
    if (!stream_id)
        return;
    finish();
    if (notify && ending)
    {
        closing = true;
        return;
    }
    opus_encoder_destroy(encoder);
    encoder = NULL;
    stream_id = packet_size = payload_limit = 0;
    start_pending = ending = closing = fault = false;
}

void voice_audio_buttons(uint32_t buttons)
{
    if (!stream_id || closing || trigger == IMMEDIATE)
        return;
    bool down = (buttons & key) != 0;
    bool edge = ((buttons ^ last_buttons) & key) != 0;
    last_buttons = buttons;
    if (edge && (trigger == HOLD || down))
    {
        if (capturing)
            finish();
        else if (down && !ending)
            begin();
    }
}

void voice_audio_poll(void)
{
    if (!stream_id)
        return;
    if (capturing && !recorder_active())
        finish();
    if (!packet_size && start_pending)
    {
        prepare(1, start_ms, 0);
        start_pending = false;
    }
    if (!packet_size && (capturing || ending))
    {
        unsigned count = recorder_stream_samples(samples, SAMPLES, ending);
        if (count)
        {
            uint16_t max_frame = voice_ble_stream_mtu();
            uint16_t limit = payload_limit;
            if (max_frame > HEADER && max_frame - HEADER < limit)
                limit = max_frame - HEADER;
            memset(samples + count, 0, (SAMPLES - count) * sizeof(*samples));
            int len = opus_encode(encoder, samples, SAMPLES, packet + HEADER, limit);
            if (len > 0)
                prepare(0, start_ms + sample_position / 16, len);
            else
            {
                fault = true;
                finish();
            }
            sample_position += count;
        }
        else if (ending)
            prepare(2, end_ms, 0);
    }
    if (packet_size && voice_ble_notify(false, packet, packet_size))
    {
        ++sequence;
        packet_size = 0;
        if (packet[6] == 2)
        {
            ending = false;
            if (!voice_rpc_imu_active())
                voice_ble_wake_window(VOICE_WAKE_AUDIO_END);
            if (closing)
                voice_audio_close(false);
            else if (trigger == HOLD && (key & last_buttons))
                begin();
        }
    }
}

bool voice_audio_busy(void)
{
    return capturing || ending;
}

bool voice_audio_failed(void)
{
    return !closing && (fault || (capturing && !recorder_active()));
}

bool voice_audio_closing(void)
{
    return closing;
}

bool voice_audio_feedback(void)
{
    return capturing && local_feedback;
}
