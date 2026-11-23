#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t board_audio_init(void);
bool board_audio_is_ready(void);
esp_err_t board_audio_set_volume(int volume_percent);
esp_err_t board_audio_play_tone(uint32_t freq_hz, uint32_t duration_ms);

#ifdef __cplusplus
}
#endif
