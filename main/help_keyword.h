#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t voice_help_start(void);
esp_err_t voice_help_register_console(void);
bool voice_help_capture_begin(void);
void voice_help_capture_end(void);
void voice_help_tone_active(bool active);
void voice_help_tone_done(const uint8_t *data, bool completed);

#ifdef __cplusplus
}
#endif
