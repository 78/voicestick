#pragma once
#include <stdbool.h>
#include <stdint.h>

void recorder_stream_stop(void);
bool recorder_active(void);
bool recorder_stream_begin(void);
uint32_t recorder_stream_samples(int16_t *out, uint32_t samples, bool flush);
void recorder_clock_idle(void);
