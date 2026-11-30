#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "cJSON.h"

const char *voice_audio_open(uint16_t id, const cJSON *params, uint32_t buttons);
uint16_t voice_audio_id(void);
void voice_audio_close(bool notify);
void voice_audio_buttons(uint32_t buttons);
void voice_audio_poll(void);
bool voice_audio_feedback(void);
bool voice_audio_busy(void);
bool voice_audio_failed(void);
bool voice_audio_closing(void);
