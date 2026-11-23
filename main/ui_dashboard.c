#include "ui_dashboard.h"
#include "board_audio.h"
#include "board_display.h"
#include "board_sdcard.h"
#include "board_wifi.h"
#include "remote_display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "ui_dashboard";

static lv_obj_t *s_sys_label = NULL;
static lv_obj_t *s_bl_val_label = NULL;
static lv_obj_t *s_vol_val_label = NULL;
static lv_obj_t *s_sd_label = NULL;
static lv_obj_t *s_wifi_status_label = NULL;
static lv_obj_t *s_wifi_ssid_ta = NULL;
static lv_obj_t *s_wifi_pass_ta = NULL;
static lv_obj_t *s_wifi_ap_container = NULL;
static lv_obj_t *s_remote_host_ta = NULL;
static lv_obj_t *s_remote_status_label = NULL;
static lv_obj_t *s_keyboard = NULL;
static lv_display_rotation_t s_rotation = LV_DISPLAY_ROTATION_0;
static volatile bool s_tone_busy = false;
static volatile bool s_scan_busy = false;
static char s_scanned_ssids[6][33] = {{0}};

static lv_obj_t *create_card(lv_obj_t *parent, const char *title)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1B2230), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2D3952), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_pad_all(card, 14, 0);
    lv_obj_set_style_pad_row(card, 10, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *hdr = lv_label_create(card);
    lv_label_set_text(hdr, title);
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x7CC4FA), 0);

    return card;
}

static void refresh_sd_label(void)
{
    board_sdcard_info_t info;
    board_sdcard_get_info(&info);
    if (info.mounted) {
        lv_label_set_text_fmt(s_sd_label,
                              "Mounted (%s)\nFree: %lu MB / %lu MB  |  Root entries: %d",
                              info.card_name[0] ? info.card_name : "SDMMC",
                              (unsigned long)info.free_mb,
                              (unsigned long)info.total_mb,
                              info.root_file_count);
    } else {
        lv_label_set_text(s_sd_label, "Not mounted (insert FAT32 microSD & tap Mount)");
    }
}

static void refresh_wifi_status_label(void)
{
    board_wifi_status_t st;
    board_wifi_get_status(&st);
    if (!st.initialized) {
        lv_label_set_text(s_wifi_status_label, "ESP32-C6 link unavailable (check C6 firmware)");
    } else if (st.connected) {
        lv_label_set_text_fmt(s_wifi_status_label, "Connected: %s  |  IP: %s  |  %d dBm",
                              st.ssid, st.ip_str, st.rssi);
    } else if (st.ssid[0] != '\0') {
        lv_label_set_text_fmt(s_wifi_status_label, "Connecting to %s...", st.ssid);
    } else {
        lv_label_set_text(s_wifi_status_label, "ESP32-C6 Ready — scan or enter Wi-Fi below");
    }
}

static void on_brightness_changed(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    int val = (int)lv_slider_get_value(slider);
    board_display_set_brightness((uint8_t)val);
    lv_label_set_text_fmt(s_bl_val_label, "Brightness: %d%%", val);
}

static void on_rotate_clicked(lv_event_t *e)
{
    (void)e;
    s_rotation = (lv_display_rotation_t)((s_rotation + 1) % 4);
    lv_display_set_rotation(lv_display_get_default(), s_rotation);
}

static void on_volume_changed(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    int val = (int)lv_slider_get_value(slider);
    board_audio_set_volume(val);
    lv_label_set_text_fmt(s_vol_val_label, "Speaker Volume: %d%%", val);
}

static void tone_task(void *arg)
{
    (void)arg;
    board_audio_play_tone(523, 120); /* C5 */
    board_audio_play_tone(659, 120); /* E5 */
    board_audio_play_tone(784, 180); /* G5 */
    s_tone_busy = false;
    vTaskDelete(NULL);
}

static void on_play_tone_clicked(lv_event_t *e)
{
    (void)e;
    if (!board_audio_is_ready() || s_tone_busy) {
        return;
    }
    s_tone_busy = true;
    xTaskCreate(tone_task, "audio_tone", 4096, NULL, 4, NULL);
}

static void on_sd_mount_clicked(lv_event_t *e)
{
    (void)e;
    board_sdcard_unmount();
    board_sdcard_mount();
    refresh_sd_label();
}

static void on_ap_btn_clicked(lv_event_t *e)
{
    const char *ssid = (const char *)lv_event_get_user_data(e);
    if (ssid && s_wifi_ssid_ta) {
        lv_textarea_set_text(s_wifi_ssid_ta, ssid);
    }
}

static void on_wifi_connect_clicked(lv_event_t *e)
{
    (void)e;
    if (s_keyboard) {
        lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    }
    const char *ssid = s_wifi_ssid_ta ? lv_textarea_get_text(s_wifi_ssid_ta) : "";
    const char *pass = s_wifi_pass_ta ? lv_textarea_get_text(s_wifi_pass_ta) : "";
    if (ssid[0] == '\0') {
        lv_label_set_text(s_wifi_status_label, "Enter or tap a Wi-Fi SSID first");
        return;
    }
    esp_err_t err = board_wifi_connect(ssid, pass);
    if (err == ESP_OK) {
        lv_label_set_text_fmt(s_wifi_status_label, "Connecting to %s...", ssid);
    } else {
        lv_label_set_text_fmt(s_wifi_status_label, "Wi-Fi connect failed: %s", esp_err_to_name(err));
    }
}

static void wifi_scan_task(void *arg)
{
    (void)arg;
    board_wifi_ap_t aps[6];
    size_t count = 0;
    esp_err_t err = board_wifi_scan(aps, 6, &count);

    if (board_display_lock(1000)) {
        if (s_wifi_ap_container) {
            lv_obj_clean(s_wifi_ap_container);
            if (err != ESP_OK) {
                lv_obj_t *lbl = lv_label_create(s_wifi_ap_container);
                lv_label_set_text_fmt(lbl, "Scan failed: %s", esp_err_to_name(err));
            } else if (count == 0) {
                lv_obj_t *lbl = lv_label_create(s_wifi_ap_container);
                lv_label_set_text(lbl, "No access points found");
            } else {
                for (size_t i = 0; i < count; i++) {
                    strlcpy(s_scanned_ssids[i], aps[i].ssid, sizeof(s_scanned_ssids[i]));
                    lv_obj_t *btn = lv_button_create(s_wifi_ap_container);
                    lv_obj_set_width(btn, LV_PCT(100));
                    lv_obj_set_style_bg_color(btn, lv_color_hex(0x263147), 0);
                    lv_obj_add_event_cb(btn, on_ap_btn_clicked, LV_EVENT_CLICKED, s_scanned_ssids[i]);
                    lv_obj_t *lbl = lv_label_create(btn);
                    lv_label_set_text_fmt(lbl, "%s  (%d dBm, ch %u)",
                                          aps[i].ssid[0] ? aps[i].ssid : "<hidden>",
                                          aps[i].rssi, aps[i].channel);
                }
            }
        }
        board_display_unlock();
    }
    s_scan_busy = false;
    vTaskDelete(NULL);
}

static void on_wifi_scan_clicked(lv_event_t *e)
{
    (void)e;
    if (s_scan_busy) {
        return;
    }
    s_scan_busy = true;
    if (s_wifi_ap_container) {
        lv_obj_clean(s_wifi_ap_container);
        lv_obj_t *lbl = lv_label_create(s_wifi_ap_container);
        lv_label_set_text(lbl, "Scanning via ESP32-C6...");
    }
    xTaskCreate(wifi_scan_task, "wifi_scan", 6144, NULL, 4, NULL);
}

static void on_remote_status_cb(const char *status_text, bool connected)
{
    (void)connected;
    if (!s_remote_status_label) {
        return;
    }
    if (board_display_lock(200)) {
        lv_label_set_text(s_remote_status_label, status_text);
        board_display_unlock();
    }
}

static void on_host_ta_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *ta = lv_event_get_target(e);
    if (!s_keyboard) {
        return;
    }
    if (code == LV_EVENT_FOCUSED) {
        lv_keyboard_set_textarea(s_keyboard, ta);
        lv_obj_remove_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    } else if (code == LV_EVENT_DEFOCUSED || code == LV_EVENT_READY || code == LV_EVENT_CANCEL) {
        lv_keyboard_set_textarea(s_keyboard, NULL);
        lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_remote_connect_clicked(lv_event_t *e)
{
    (void)e;
    if (s_keyboard) {
        lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    }
    if (remote_display_is_running()) {
        remote_display_stop();
        return;
    }

    const char *raw = s_remote_host_ta ? lv_textarea_get_text(s_remote_host_ta) : CONFIG_STARTER_REMOTE_HOST;
    char host_buf[64];
    strlcpy(host_buf, raw, sizeof(host_buf));

    uint16_t port = CONFIG_STARTER_REMOTE_PORT;
    char *colon = strchr(host_buf, ':');
    if (colon != NULL) {
        *colon = '\0';
        int parsed = atoi(colon + 1);
        if (parsed >= 1 && parsed <= 65535) {
            port = (uint16_t)parsed;
        }
    }

    esp_err_t err = remote_display_start(host_buf, port, on_remote_status_cb);
    if (err != ESP_OK && s_remote_status_label) {
        lv_label_set_text_fmt(s_remote_status_label, "Start failed: %s", esp_err_to_name(err));
    }
}

static void status_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    size_t free_psram_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024U;
    size_t free_int_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U;
    lv_label_set_text_fmt(s_sys_label,
                          "ESP32-P4 + C6  |  PSRAM free: %u KB  |  SRAM free: %u KB",
                          (unsigned)free_psram_kb, (unsigned)free_int_kb);
    refresh_wifi_status_label();
}

void ui_dashboard_create(lv_display_t *disp)
{
#ifdef CONFIG_STARTER_START_LANDSCAPE
    s_rotation = LV_DISPLAY_ROTATION_90;
    lv_display_set_rotation(disp, s_rotation);
#else
    (void)disp;
    s_rotation = LV_DISPLAY_ROTATION_0;
#endif

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0E131D), 0);
    lv_obj_set_style_text_color(scr, lv_color_hex(0xE8EEF8), 0);
    lv_obj_set_style_text_font(scr, &lv_font_montserrat_14, 0);
    lv_obj_set_style_pad_all(scr, 14, 0);
    lv_obj_set_style_pad_row(scr, 12, 0);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);

    /* Title Header */
    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "Guition JC4880P443C Starter");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);

    s_sys_label = lv_label_create(scr);
    lv_label_set_text(s_sys_label, "Initializing telemetry...");
    lv_obj_set_style_text_color(s_sys_label, lv_color_hex(0x94A3B8), 0);

    /* 1. Display & Backlight Card */
    lv_obj_t *disp_card = create_card(scr, "Display (ST7701S 480x800 MIPI-DSI)");

    s_bl_val_label = lv_label_create(disp_card);
    lv_label_set_text_fmt(s_bl_val_label, "Brightness: %d%%", CONFIG_STARTER_DEFAULT_BRIGHTNESS);

    lv_obj_t *bl_slider = lv_slider_create(disp_card);
    lv_obj_set_width(bl_slider, LV_PCT(100));
    lv_slider_set_range(bl_slider, 10, 100);
    lv_slider_set_value(bl_slider, CONFIG_STARTER_DEFAULT_BRIGHTNESS, LV_ANIM_OFF);
    lv_obj_add_event_cb(bl_slider, on_brightness_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *rot_btn = lv_button_create(disp_card);
    lv_obj_add_event_cb(rot_btn, on_rotate_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *rot_lbl = lv_label_create(rot_btn);
    lv_label_set_text(rot_lbl, "Rotate 90 deg");

    /* 2. Linux GUI Remote Display Card (HW JPEG Thin Client + Touch-Back) */
    lv_obj_t *remote_card = create_card(scr, "Linux GUI Thin Client (HW JPEG + Touch)");

    s_remote_status_label = lv_label_create(remote_card);
    lv_label_set_long_mode(s_remote_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_remote_status_label, LV_PCT(100));
    lv_label_set_text(s_remote_status_label, "Run host_streamer/linux_desktop_streamer.py on Linux, then tap Connect");

    s_remote_host_ta = lv_textarea_create(remote_card);
    lv_textarea_set_one_line(s_remote_host_ta, true);
    lv_obj_set_width(s_remote_host_ta, LV_PCT(100));
    char default_endpoint[80];
    snprintf(default_endpoint, sizeof(default_endpoint), "%s:%d",
             CONFIG_STARTER_REMOTE_HOST, CONFIG_STARTER_REMOTE_PORT);
    lv_textarea_set_text(s_remote_host_ta, default_endpoint);
    lv_obj_add_event_cb(s_remote_host_ta, on_host_ta_event, LV_EVENT_ALL, NULL);

    lv_obj_t *remote_btn = lv_button_create(remote_card);
    lv_obj_set_style_bg_color(remote_btn, lv_color_hex(0x0284C7), 0);
    lv_obj_add_event_cb(remote_btn, on_remote_connect_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *remote_btn_lbl = lv_label_create(remote_btn);
    lv_label_set_text(remote_btn_lbl, "Connect Linux GUI");

    /* 3. Audio Card (ES8311 + NS4150) */
    lv_obj_t *audio_card = create_card(scr, "Audio (ES8311 + NS4150)");

    s_vol_val_label = lv_label_create(audio_card);
    lv_label_set_text_fmt(s_vol_val_label, "Speaker Volume: %d%%", CONFIG_STARTER_DEFAULT_VOLUME);

    lv_obj_t *vol_slider = lv_slider_create(audio_card);
    lv_obj_set_width(vol_slider, LV_PCT(100));
    lv_slider_set_range(vol_slider, 0, 100);
    lv_slider_set_value(vol_slider, CONFIG_STARTER_DEFAULT_VOLUME, LV_ANIM_OFF);
    lv_obj_add_event_cb(vol_slider, on_volume_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *tone_btn = lv_button_create(audio_card);
    lv_obj_add_event_cb(tone_btn, on_play_tone_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *tone_lbl = lv_label_create(tone_btn);
    lv_label_set_text(tone_lbl, board_audio_is_ready() ? "Play Test Chime" : "Codec Offline");

    /* 3. microSD Card (SDMMC 4-bit + LDO ch4) */
    lv_obj_t *sd_card = create_card(scr, "microSD Storage (SDMMC 4-bit)");
    s_sd_label = lv_label_create(sd_card);
    lv_label_set_long_mode(s_sd_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_sd_label, LV_PCT(100));
    refresh_sd_label();

    lv_obj_t *sd_btn = lv_button_create(sd_card);
    lv_obj_add_event_cb(sd_btn, on_sd_mount_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sd_btn_lbl = lv_label_create(sd_btn);
    lv_label_set_text(sd_btn_lbl, "Mount / Refresh");

    /* 5. Wi-Fi 6 Card (ESP32-C6 via ESP-Hosted SDIO + Touchscreen Login) */
    lv_obj_t *wifi_card = create_card(scr, "Wi-Fi 6 (ESP32-C6 Co-processor)");
    s_wifi_status_label = lv_label_create(wifi_card);
    lv_label_set_long_mode(s_wifi_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_wifi_status_label, LV_PCT(100));
    refresh_wifi_status_label();

    s_wifi_ssid_ta = lv_textarea_create(wifi_card);
    lv_textarea_set_one_line(s_wifi_ssid_ta, true);
    lv_textarea_set_placeholder_text(s_wifi_ssid_ta, "Wi-Fi SSID (or tap scanned AP)");
    lv_obj_set_width(s_wifi_ssid_ta, LV_PCT(100));
    lv_obj_add_event_cb(s_wifi_ssid_ta, on_host_ta_event, LV_EVENT_ALL, NULL);

    s_wifi_pass_ta = lv_textarea_create(wifi_card);
    lv_textarea_set_one_line(s_wifi_pass_ta, true);
    lv_textarea_set_password_mode(s_wifi_pass_ta, true);
    lv_textarea_set_placeholder_text(s_wifi_pass_ta, "Wi-Fi Password");
    lv_obj_set_width(s_wifi_pass_ta, LV_PCT(100));
    lv_obj_add_event_cb(s_wifi_pass_ta, on_host_ta_event, LV_EVENT_ALL, NULL);

    lv_obj_t *wifi_btn_row = lv_obj_create(wifi_card);
    lv_obj_remove_style_all(wifi_btn_row);
    lv_obj_set_width(wifi_btn_row, LV_PCT(100));
    lv_obj_set_height(wifi_btn_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(wifi_btn_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(wifi_btn_row, 10, 0);

    lv_obj_t *connect_wifi_btn = lv_button_create(wifi_btn_row);
    lv_obj_set_style_bg_color(connect_wifi_btn, lv_color_hex(0x16A34A), 0);
    lv_obj_add_event_cb(connect_wifi_btn, on_wifi_connect_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *connect_wifi_lbl = lv_label_create(connect_wifi_btn);
    lv_label_set_text(connect_wifi_lbl, "Connect Wi-Fi");

    lv_obj_t *scan_btn = lv_button_create(wifi_btn_row);
    lv_obj_add_event_cb(scan_btn, on_wifi_scan_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *scan_lbl = lv_label_create(scan_btn);
    lv_label_set_text(scan_lbl, "Scan Networks");

    s_wifi_ap_container = lv_obj_create(wifi_card);
    lv_obj_remove_style_all(s_wifi_ap_container);
    lv_obj_set_width(s_wifi_ap_container, LV_PCT(100));
    lv_obj_set_height(s_wifi_ap_container, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_wifi_ap_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_wifi_ap_container, 6, 0);

    lv_obj_t *ap_hint = lv_label_create(s_wifi_ap_container);
    lv_label_set_text(ap_hint, "Tap 'Scan Networks' to pick a nearby AP");
    lv_obj_set_style_text_color(ap_hint, lv_color_hex(0x94A3B8), 0);

    /* On-screen keyboard (hidden until host IP box is tapped) */
    s_keyboard = lv_keyboard_create(lv_layer_top());
    lv_obj_set_size(s_keyboard, LV_PCT(100), LV_PCT(35));
    lv_obj_align(s_keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);

    /* Periodic telemetry update (1s) */
    lv_timer_create(status_timer_cb, 1000, NULL);
    status_timer_cb(NULL);

    ESP_LOGI(TAG, "LVGL dashboard created");
}
