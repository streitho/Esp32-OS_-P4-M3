#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[32];
    char addr[18];
    int8_t rssi;
} board_ble_dev_t;

typedef struct {
    bool initialized;
    bool synced;
    bool advertising;
    bool scanning;
    char device_name[32];
    char status_msg[64];
} board_ble_status_t;

esp_err_t board_ble_init(void);
esp_err_t board_ble_set_advertising(bool enable);
esp_err_t board_ble_scan(board_ble_dev_t *out_devs, size_t max_devs, size_t *out_count, uint32_t duration_ms);
void board_ble_get_status(board_ble_status_t *out_status);

#ifdef __cplusplus
}
#endif
