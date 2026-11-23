#include "board_audio.h"
#include "board_display.h"
#include "board_i2c.h"
#include "board_sdcard.h"
#include "board_wifi.h"
#include "ui_dashboard.h"

#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "app_main";

void app_main(void)
{
    /* 1. Initialize NVS (required for Wi-Fi / ESP-Hosted) */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 2. Shared I2C bus (GT911 Touch + ES8311 Codec) */
    ESP_ERROR_CHECK(board_i2c_init());

    /* 3. Display (ST7701S MIPI-DSI) + GT911 Touch + LVGL v9 */
    lv_display_t *disp = NULL;
    ESP_ERROR_CHECK(board_display_init(&disp));

    /* 4. Audio (ES8311 + NS4150 amplifier) */
    if (board_audio_init() == ESP_OK) {
        board_audio_set_volume(CONFIG_STARTER_DEFAULT_VOLUME);
    } else {
        ESP_LOGW(TAG, "Audio codec init failed (non-fatal)");
    }

    /* 5. microSD (4-bit SDMMC + LDO ch4) */
    (void)board_sdcard_mount();

    /* 6. Wi-Fi 6 via ESP32-C6 co-processor (ESP-Hosted SDIO) */
    if (board_wifi_init() != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi (ESP32-C6) init failed (non-fatal — verify C6 ESP-Hosted firmware)");
    }

    /* 7. Build LVGL dashboard & turn on backlight */
    if (board_display_lock(2000)) {
        ui_dashboard_create(disp);
        board_display_unlock();
    }
    ESP_ERROR_CHECK(board_display_set_brightness(CONFIG_STARTER_DEFAULT_BRIGHTNESS));

    ESP_LOGI(TAG, "JC4880P443C full-board starter running");
}
