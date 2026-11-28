#include "app_prefs.h"
#include "board_audio.h"
#include "board_ble.h"
#include "board_camera.h"
#include "board_display.h"
#include "board_i2c.h"
#include "board_sdcard.h"
#include "board_usb_hid.h"
#include "board_wifi.h"
#include "py_engine.h"
#include "stt_engine.h"
#include "tts_engine.h"
#include "ui_dashboard.h"

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "app_main";

static void bg_peripherals_task(void *arg)
{
    (void)arg;

    /* Initialize onboard Python 3 VM in PSRAM (non-blocking) */
    (void)py_engine_init();

    /* Probe MIPI-CSI camera sensor (non-fatal if no camera ribbon attached) */
    (void)board_camera_init();

    /* Wi-Fi 6 + BLE via ESP32-C6 co-processor (ESP-Hosted SDIO Slot 1).
     * Runs asynchronously so UI/Audio/SD/TTS/STT are never blocked by C6 handshake. */
    if (board_wifi_init() != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi (ESP32-C6) init failed (non-fatal — verify C6 ESP-Hosted firmware)");
    }
    if (board_ble_init() != ESP_OK) {
        ESP_LOGW(TAG, "BLE (ESP32-C6 NimBLE VHCI) init failed (non-fatal)");
    } else {
        board_ble_set_advertising(app_prefs_get()->ble_adv);
    }

    vTaskDelete(NULL);
}

void app_main(void)
{
    /* 1. Initialize NVS (required for Wi-Fi / BLE / ESP-Hosted / saved forms) */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    (void)app_prefs_load();
    const app_prefs_t *prefs = app_prefs_get();

    /* 2. Shared I2C bus (GT911 Touch + ES8311 Codec + MIPI-CSI SCCB) */
    ESP_ERROR_CHECK(board_i2c_init());

    /* 3. Display (ST7701S 480x800 MIPI-DSI) + GT911 Touch + LVGL v9 */
    lv_display_t *disp = NULL;
    ESP_ERROR_CHECK(board_display_init(&disp));

    /* 4. Full-duplex Audio (ES8311 speaker + mic, NS4150 PA) */
    if (board_audio_init() == ESP_OK) {
        board_audio_set_volume(prefs->volume);
        board_audio_set_mic_gain((float)prefs->mic_gain);
    } else {
        ESP_LOGW(TAG, "Audio codec init failed (non-fatal)");
    }

    /* 5. microSD (4-bit SDMMC Slot 0 + LDO ch4) — mount before loading SD speech models */
    (void)board_sdcard_mount();

    /* 6. Offline SD-Card Speech Engines (TTS & STT: Swiss German, German, English) */
    (void)tts_engine_init();
    (void)stt_engine_init();

    /* 7. Build tabbed LVGL 9 dashboard & turn on backlight immediately (~1.6s from boot) */
    board_usb_hid_set_kbd_layout(prefs->kbd_layout == 1 ? BOARD_USB_KBD_LAYOUT_US : BOARD_USB_KBD_LAYOUT_CH_DE);
    if (board_display_lock(2000)) {
        ui_dashboard_create(disp);
        board_display_unlock();
    }
    ESP_ERROR_CHECK(board_display_set_brightness(prefs->brightness));
    ESP_LOGI(TAG, "JC4880P443C (JC-ESP32P4-M3 32MB PSRAM / 16MB Flash) UI live!");

    /* 7b. Initialize USB Host (Hub + HID Mouse & Keyboard on USB3 High-Speed OTG port) */
    if (board_usb_hid_init(disp) != ESP_OK) {
        ESP_LOGW(TAG, "USB Host HID init failed (non-fatal)");
    }

    /* 8. Bring up Camera, Wi-Fi 6 & BLE asynchronously on Core 1 */
    xTaskCreatePinnedToCore(bg_peripherals_task, "bg_periph", 8192, NULL, 4, NULL, 1);
}
