#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t board_display_init(lv_display_t **out_disp);
esp_err_t board_display_set_brightness(uint8_t percent);
void board_display_set_rotation(lv_display_rotation_t rotation);
bool board_display_lock(uint32_t timeout_ms);
void board_display_unlock(void);

#ifdef __cplusplus
}
#endif
