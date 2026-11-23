#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool initialized;
    bool connected;
    char ssid[33];
    char ip_str[16];
    int8_t rssi;
} board_wifi_status_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t channel;
} board_wifi_ap_t;

esp_err_t board_wifi_init(void);
esp_err_t board_wifi_connect(const char *ssid, const char *password);
void board_wifi_get_status(board_wifi_status_t *out_status);
esp_err_t board_wifi_scan(board_wifi_ap_t *out_aps, size_t max_aps, size_t *out_count);

#ifdef __cplusplus
}
#endif
