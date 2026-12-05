#include <rtthread.h>
#include <rtdevice.h>
#include <board.h>
#include <string.h>
#include "drivers/audio.h"
#include <drivers/pm.h>
#include "drv_io.h"
#include "recorder.h"
#include "board_power.h"

enum { SAMPLE_RATE = 16000, STREAM_BUFFER_SIZE = 32768 };
ALIGN(4) static uint8_t stream_pcm[STREAM_BUFFER_SIZE];
static rt_device_t mic;
static volatile bool recording;
static volatile uint32_t produced, consumed;

static rt_err_t receive_pcm(rt_device_t dev, rt_size_t size)
{
    if (!recording)
        return RT_EOK;
    /* The DMA callback is the sole producer. Publish bytes after both reads. */
    uint32_t head = produced;
    if (size > STREAM_BUFFER_SIZE - (uint32_t)(head - consumed))
    {
        recording = false;
        return RT_EOK;
    }
    uint32_t index = head % STREAM_BUFFER_SIZE;
    uint32_t first = STREAM_BUFFER_SIZE - index;
    if (first > size)
        first = size;
    uint32_t received = rt_device_read(dev, 0, stream_pcm + index, first);
    if (received == first && first < size)
        received += rt_device_read(dev, 0, stream_pcm, size - first);
    __DMB();
    produced = head + received;
    if (received != size)
        recording = false;
    return RT_EOK;
}

void recorder_clock_idle(void)
{
    HAL_PIN_Set(PAD_PA07, GPIO_A7, PIN_NOPULL, 1);
    rt_pin_write(7, PIN_LOW);
    rt_pin_mode(7, PIN_MODE_OUTPUT);
    /* The unpowered microphone leaves PDM data high-impedance. Keep the
     * input at a defined level instead of floating. */
    HAL_PIN_Set(PAD_PA08, GPIO_A8, PIN_PULLDOWN, 1);
    rt_pin_mode(8, PIN_MODE_INPUT_PULLDOWN);
}

bool recorder_active(void)
{
    return recording;
}

void recorder_stream_stop(void)
{
    if (!mic)
        return;
    rt_device_close(mic);
    mic = RT_NULL;
    recording = false;
    recorder_clock_idle();
    board_set_mic_power(false);
    rt_pm_release(PM_SLEEP_MODE_IDLE);
}

bool recorder_stream_begin(void)
{
    if (mic)
        return false;
    produced = consumed = 0;
    rt_device_t dev = rt_device_find("pdm1");
    if (!dev)
        return false;
    rt_pm_request(PM_SLEEP_MODE_IDLE);
    board_set_mic_power(true);
    if (rt_device_open(dev, RT_DEVICE_OFLAG_RDONLY) != RT_EOK)
    {
        board_set_mic_power(false);
        rt_pm_release(PM_SLEEP_MODE_IDLE);
        return false;
    }

    mic = dev;
    HAL_PIN_Set(PAD_PA07, PDM1_CLK, PIN_NOPULL, 1);
    HAL_PIN_Set(PAD_PA08, PDM1_DATA, PIN_PULLDOWN, 1);
    struct rt_audio_caps caps = {
        .main_type = AUDIO_TYPE_INPUT, .sub_type = AUDIO_DSP_PARAM,
        .udata.config = {.channels = 1, .samplefmt = 16, .samplerate = SAMPLE_RATE},
    };
    int stream = AUDIO_STREAM_RECORD;
    if (rt_device_control(mic, AUDIO_CTL_CONFIGURE, &caps) == RT_EOK)
    {
        rt_device_control(mic, AUDIO_CTL_SETVOLUME, (void *)90);
        rt_device_set_rx_indicate(mic, receive_pcm);
        recording = true;
        if (rt_device_control(mic, AUDIO_CTL_START, &stream) == RT_EOK)
            return true;
    }
    recorder_stream_stop();
    return false;
}

uint32_t recorder_stream_samples(int16_t *out, uint32_t samples, bool flush)
{
    uint32_t tail = consumed;
    uint32_t bytes = produced - tail;
    if (!flush && bytes < samples * 2)
        return 0;
    if (bytes > samples * 2)
        bytes = samples * 2;
    bytes &= ~1u;
    uint32_t index = tail % STREAM_BUFFER_SIZE;
    uint32_t first = STREAM_BUFFER_SIZE - index;
    if (first > bytes)
        first = bytes;
    __DMB();
    memcpy(out, stream_pcm + index, first);
    memcpy((uint8_t *)out + first, stream_pcm, bytes - first);
    __DMB();
    consumed = tail + bytes;
    return bytes / 2;
}
