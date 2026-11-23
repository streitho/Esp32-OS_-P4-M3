#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool mounted;
    char card_name[16];
    uint32_t total_mb;
    uint32_t free_mb;
    int root_file_count;
} board_sdcard_info_t;

esp_err_t board_sdcard_mount(void);
esp_err_t board_sdcard_unmount(void);
void board_sdcard_get_info(board_sdcard_info_t *out_info);

#ifdef __cplusplus
}
#endif
