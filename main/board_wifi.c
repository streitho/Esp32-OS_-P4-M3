#include "board_wifi.h"

#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "board_wifi";

#define WIFI_NVS_NS "wifi_cfg"

static board_wifi_status_t s_status = {0};
static bool s_auto_reconnect = false;

static void save_creds_to_nvs(const char *ssid, const char *password)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", password ? password : "");
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool load_creds_from_nvs(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    esp_err_t e1 = nvs_get_str(h, "ssid", ssid, &ssid_len);
    esp_err_t e2 = nvs_get_str(h, "pass", pass, &pass_len);
    nvs_close(h);
    if (e1 == ESP_OK && ssid[0] != '\0') {
        if (e2 != ESP_OK) {
            pass[0] = '\0';
        }
        return true;
    }
    return false;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (s_auto_reconnect && s_status.ssid[0] != '\0') {
            ESP_LOGI(TAG, "Connecting to SSID '%s' via ESP32-C6...", s_status.ssid);
            esp_wifi_connect();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_status.connected = false;
        s_status.ip_str[0] = '\0';
        ESP_LOGW(TAG, "Wi-Fi disconnected");
        if (s_auto_reconnect && s_status.ssid[0] != '\0') {
            esp_wifi_connect();
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_status.connected = true;
        snprintf(s_status.ip_str, sizeof(s_status.ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Got IP: %s", s_status.ip_str);
    }
}

esp_err_t board_wifi_init(void)
{
    if (s_status.initialized) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) {
        return loop_err;
    }

    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init (ESP-Hosted C6) failed");

    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL), TAG, "reg wifi evt");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL), TAG, "reg ip evt");

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set STA mode failed");

    char ssid[33] = {0};
    char pass[65] = {0};
    bool has_creds = load_creds_from_nvs(ssid, sizeof(ssid), pass, sizeof(pass));
    if (!has_creds && strlen(CONFIG_STARTER_WIFI_SSID) > 0) {
        strlcpy(ssid, CONFIG_STARTER_WIFI_SSID, sizeof(ssid));
        strlcpy(pass, CONFIG_STARTER_WIFI_PASSWORD, sizeof(pass));
        has_creds = true;
    }

    if (has_creds) {
        wifi_config_t wifi_cfg = {0};
        strlcpy((char *)wifi_cfg.sta.ssid, ssid, sizeof(wifi_cfg.sta.ssid));
        strlcpy((char *)wifi_cfg.sta.password, pass, sizeof(wifi_cfg.sta.password));
        strlcpy(s_status.ssid, ssid, sizeof(s_status.ssid));
        s_auto_reconnect = true;
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg), TAG, "set wifi cfg failed");
    }

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");
    s_status.initialized = true;
    ESP_LOGI(TAG, "Wi-Fi 6 (ESP32-C6 via ESP-Hosted SDIO) started");
    return ESP_OK;
}

esp_err_t board_wifi_connect(const char *ssid, const char *password)
{
    if (!s_status.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    s_auto_reconnect = false;
    s_status.connected = false;
    s_status.ip_str[0] = '\0';
    esp_wifi_disconnect();

    wifi_config_t wifi_cfg = {0};
    strlcpy((char *)wifi_cfg.sta.ssid, ssid, sizeof(wifi_cfg.sta.ssid));
    if (password) {
        strlcpy((char *)wifi_cfg.sta.password, password, sizeof(wifi_cfg.sta.password));
    }

    strlcpy(s_status.ssid, ssid, sizeof(s_status.ssid));
    save_creds_to_nvs(ssid, password);

    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg), TAG, "set wifi cfg failed");
    s_auto_reconnect = true;
    ESP_LOGI(TAG, "Connecting to '%s' (saved to NVS)...", ssid);
    return esp_wifi_connect();
}

void board_wifi_get_status(board_wifi_status_t *out_status)
{
    if (s_status.connected) {
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            s_status.rssi = ap_info.rssi;
            strlcpy(s_status.ssid, (const char *)ap_info.ssid, sizeof(s_status.ssid));
        }
    }
    *out_status = s_status;
}

esp_err_t board_wifi_scan(board_wifi_ap_t *out_aps, size_t max_aps, size_t *out_count)
{
    *out_count = 0;
    if (!s_status.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    const wifi_scan_config_t scan_cfg = {
        .show_hidden = false,
    };
    ESP_RETURN_ON_ERROR(esp_wifi_scan_start(&scan_cfg, true), TAG, "wifi scan failed");

    uint16_t ap_num = 0;
    ESP_RETURN_ON_ERROR(esp_wifi_scan_get_ap_num(&ap_num), TAG, "get ap num failed");
    if (ap_num == 0) {
        return ESP_OK;
    }

    uint16_t fetch_num = ap_num > max_aps ? (uint16_t)max_aps : ap_num;
    wifi_ap_record_t records[12];
    if (fetch_num > 12) {
        fetch_num = 12;
    }

    ESP_RETURN_ON_ERROR(esp_wifi_scan_get_ap_records(&fetch_num, records), TAG, "get ap records failed");
    for (uint16_t i = 0; i < fetch_num; i++) {
        strlcpy(out_aps[i].ssid, (const char *)records[i].ssid, sizeof(out_aps[i].ssid));
        out_aps[i].rssi = records[i].rssi;
        out_aps[i].channel = records[i].primary;
    }
    *out_count = fetch_num;
    return ESP_OK;
}
