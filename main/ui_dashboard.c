#include "ui_dashboard.h"
#include "app_prefs.h"
#include "board_audio.h"
#include "board_ble.h"
#include "board_camera.h"
#include "board_display.h"
#include "board_pins.h"
#include "board_sdcard.h"
#include "board_usb_hid.h"
#include "board_wifi.h"
#include "remote_display.h"
#include "stt_engine.h"
#include "tts_engine.h"
#include "ui_editor.h"
#include "ui_python.h"
#include "ui_ssh_term.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "ui_dashboard";

/* Header & System widgets */
static lv_obj_t *s_sys_label = NULL;
static lv_obj_t *s_bl_val_label = NULL;
static lv_obj_t *s_vol_val_label = NULL;
static lv_obj_t *s_mic_val_label = NULL;
static lv_obj_t *s_sd_label = NULL;
static lv_obj_t *s_usb_hid_sys_label = NULL;
static lv_obj_t *s_usb_hid_remote_label = NULL;
static lv_obj_t *s_usb_search_ta = NULL;
static lv_obj_t *s_usb_dev_list_container = NULL;
static volatile bool s_usb_scan_busy = false;
static board_usb_dev_info_t s_usb_scanned_devs[BOARD_USB_MAX_SCAN_DEVICES];
static size_t s_usb_scanned_count = 0;

/* Speech (TTS + STT) widgets */
static lv_obj_t *s_lang_dd = NULL;
static lv_obj_t *s_model_status_label = NULL;
static lv_obj_t *s_tts_ta = NULL;
static lv_obj_t *s_tts_status_label = NULL;
static lv_obj_t *s_pitch_label = NULL;
static lv_obj_t *s_speed_label = NULL;
static lv_obj_t *s_lan_speech_sw = NULL;
static lv_obj_t *s_flite_tts_sw = NULL;
static lv_obj_t *s_stt_vu_bar = NULL;
static lv_obj_t *s_stt_status_label = NULL;
static lv_obj_t *s_stt_result_label = NULL;
static char s_last_stt_text[256] = {0};

/* Camera widgets */
static lv_obj_t *s_cam_status_label = NULL;
static lv_obj_t *s_cam_url_label = NULL;
static lv_obj_t *s_cam_img = NULL;
static lv_image_dsc_t s_cam_img_dsc = {0};

/* Linux Remote Display widgets */
static lv_obj_t *s_remote_host_ta = NULL;
static lv_obj_t *s_remote_codec_dd = NULL;
static lv_obj_t *s_remote_status_label = NULL;
static lv_obj_t *s_remote_hist_row = NULL;

/* Network (Wi-Fi + Speech Host + BLE) widgets */
static lv_obj_t *s_wifi_status_label = NULL;
static lv_obj_t *s_wifi_ssid_ta = NULL;
static lv_obj_t *s_wifi_pass_ta = NULL;
static lv_obj_t *s_wifi_ap_container = NULL;
static lv_obj_t *s_speech_host_ta = NULL;
static lv_obj_t *s_ble_status_label = NULL;
static lv_obj_t *s_ble_list_container = NULL;

/* Global keyboard & state */
static lv_obj_t *s_tabview = NULL;
static lv_obj_t *s_keyboard = NULL;
static lv_display_rotation_t s_rotation = LV_DISPLAY_ROTATION_0;
static volatile bool s_tone_busy = false;
static volatile bool s_scan_busy = false;
static volatile bool s_ble_scan_busy = false;
static char s_scanned_ssids[6][33] = {{0}};

/* ============================================================================
 * UI Styling Helpers
 * ============================================================================ */
static lv_obj_t *create_card(lv_obj_t *parent, const char *title)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1B2230), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2D3952), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 12, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_set_style_pad_row(card, 8, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *hdr = lv_label_create(card);
    lv_label_set_text(hdr, title);
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x7CC4FA), 0);
    return card;
}

static lv_obj_t *create_row(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_set_style_pad_row(row, 8, 0);
    return row;
}

static void save_form_texts_to_prefs(bool flush_now)
{
    app_prefs_t *p = app_prefs_get();
    if (s_remote_host_ta) strlcpy(p->remote_host, lv_textarea_get_text(s_remote_host_ta), sizeof(p->remote_host));
    if (s_speech_host_ta) strlcpy(p->speech_host, lv_textarea_get_text(s_speech_host_ta), sizeof(p->speech_host));
    if (s_wifi_ssid_ta)   strlcpy(p->wifi_ssid,   lv_textarea_get_text(s_wifi_ssid_ta),   sizeof(p->wifi_ssid));
    if (s_wifi_pass_ta)   strlcpy(p->wifi_pass,   lv_textarea_get_text(s_wifi_pass_ta),   sizeof(p->wifi_pass));
    if (s_tts_ta)         strlcpy(p->tts_text,    lv_textarea_get_text(s_tts_ta),         sizeof(p->tts_text));
    ui_editor_sync_prefs();
    ui_python_sync_prefs();
    ui_ssh_term_sync_prefs();
    if (flush_now) {
        app_prefs_save();
    } else {
        app_prefs_mark_dirty();
    }
}

static void on_ta_keyboard_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *ta = lv_event_get_target(e);
    if (!s_keyboard) return;
    if (code == LV_EVENT_VALUE_CHANGED) {
        save_form_texts_to_prefs(false);
        return;
    }
    if (code == LV_EVENT_FOCUSED) {
        if (lv_group_get_default()) {
            lv_group_focus_obj(ta);
        }
        /* Skip popping up the on-screen touch keyboard if clicked with a USB mouse while a USB keyboard is attached */
        board_usb_hid_status_t ust;
        board_usb_hid_get_status(&ust);
        lv_indev_t *act = lv_indev_active();
        bool from_usb_hid = (act != NULL) &&
                            (act == board_usb_hid_get_mouse_indev() || act == board_usb_hid_get_kbd_indev());
        if (ust.keyboard_count > 0 && from_usb_hid) {
            lv_keyboard_set_textarea(s_keyboard, NULL);
            lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_keyboard_set_textarea(s_keyboard, ta);
            lv_obj_remove_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
        }
    } else if (code == LV_EVENT_DEFOCUSED || code == LV_EVENT_READY || code == LV_EVENT_CANCEL) {
        lv_keyboard_set_textarea(s_keyboard, NULL);
        lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
        if (code == LV_EVENT_DEFOCUSED || code == LV_EVENT_READY) {
            save_form_texts_to_prefs(true);
        }
    }
}

static void hide_keyboard(void)
{
    if (s_keyboard) {
        lv_keyboard_set_textarea(s_keyboard, NULL);
        lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    }
}

static void parse_host_port(const char *raw, char *out_host, size_t host_sz,
                            uint16_t default_port, uint16_t *out_port)
{
    strlcpy(out_host, raw ? raw : "", host_sz);
    *out_port = default_port;
    char *colon = strchr(out_host, ':');
    if (colon) {
        *colon = '\0';
        int p = atoi(colon + 1);
        if (p >= 1 && p <= 65535) {
            *out_port = (uint16_t)p;
        }
    }
}

/* ============================================================================
 * Status Refresh Helpers
 * ============================================================================ */
static void refresh_model_labels(void)
{
    if (!s_model_status_label) return;
    tts_model_info_t tmi;
    stt_model_info_t smi;
    tts_engine_get_active_model(&tmi);
    stt_engine_get_active_model(&smi);

    tts_model_info_t sd_tts[10];
    stt_model_info_t sd_stt[6];
    size_t n_tts = tts_engine_scan_sd_models(sd_tts, 10);
    size_t n_stt = stt_engine_scan_sd_models(sd_stt, 6);
    size_t n_flite = 0, n_p4tts = 0;
    for (size_t i = 0; i < n_tts; i++) {
        if (sd_tts[i].is_flite) n_flite++;
        else n_p4tts++;
    }

    if (tmi.is_flite) {
        lv_label_set_text_fmt(
            s_model_status_label,
            "TTS: %s (%s, %lu Hz)\n"
            "STT: %s (%lu templates)\n"
            "SD card: %u .flitevox  |  %u .p4tts  |  %u .p4stt",
            tmi.name,
            tmi.loaded_from_sd ? "SD PSRAM" : "Built-in",
            (unsigned long)tmi.sample_rate,
            smi.filename,
            (unsigned long)smi.template_count,
            (unsigned)n_flite, (unsigned)n_p4tts, (unsigned)n_stt);
    } else {
        lv_label_set_text_fmt(
            s_model_status_label,
            "TTS: %s (%s, %lu PCM units)\n"
            "STT: %s (%lu templates)\n"
            "SD card: %u .flitevox  |  %u .p4tts  |  %u .p4stt",
            tmi.name,
            tmi.loaded_from_sd ? "SD PSRAM" : "Built-in",
            (unsigned long)tmi.unit_count,
            smi.filename,
            (unsigned long)smi.template_count,
            (unsigned)n_flite, (unsigned)n_p4tts, (unsigned)n_stt);
    }
}

static void refresh_sd_label(void)
{
    if (!s_sd_label) return;
    board_sdcard_info_t info;
    board_sdcard_get_info(&info);
    if (info.mounted) {
        lv_label_set_text_fmt(s_sd_label,
                              "Mounted (%s)\nFree: %lu MB / %lu MB  |  Root entries: %d\n"
                              "Models: /sdcard/models/{tts,stt}",
                              info.card_name[0] ? info.card_name : "SDMMC",
                              (unsigned long)info.free_mb,
                              (unsigned long)info.total_mb,
                              info.root_file_count);
    } else {
        lv_label_set_text(s_sd_label, "Not mounted (insert FAT32 microSD & tap Mount)");
    }
}

static void refresh_wifi_and_ble_labels(void)
{
    board_wifi_status_t st;
    board_wifi_get_status(&st);
    if (s_wifi_status_label) {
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

    if (s_ble_status_label) {
        board_ble_status_t bst;
        board_ble_get_status(&bst);
        lv_label_set_text_fmt(s_ble_status_label, "BLE: %s", bst.status_msg);
    }

    if (s_cam_status_label && s_cam_url_label) {
        board_camera_status_t cst;
        board_camera_get_status(&cst);
        lv_label_set_text_fmt(s_cam_status_label, "%s  |  %lu FPS  |  Saved: %lu",
                              cst.status_msg, (unsigned long)cst.fps, (unsigned long)cst.captures_saved);
        if (cst.http_running && st.connected) {
            lv_label_set_text_fmt(s_cam_url_label, "MJPEG Stream: http://%s:%u/stream",
                                  st.ip_str, (unsigned)cst.http_port);
        } else if (cst.http_running) {
            lv_label_set_text_fmt(s_cam_url_label, "HTTP running on port %u (connect Wi-Fi)",
                                  (unsigned)cst.http_port);
        } else {
            lv_label_set_text(s_cam_url_label, "HTTP MJPEG Stream: stopped");
        }
    }
}

/* ============================================================================
 * Speech Tab Callbacks (TTS + STT)
 * ============================================================================ */
static void sync_speech_host_cfg(void)
{
    if (!s_speech_host_ta) return;
    char host[64];
    uint16_t port = CONFIG_STARTER_SPEECH_PORT;
    parse_host_port(lv_textarea_get_text(s_speech_host_ta), host, sizeof(host),
                    CONFIG_STARTER_SPEECH_PORT, &port);

    tts_config_t tcfg;
    tts_engine_get_config(&tcfg);
    strlcpy(tcfg.lan_host, host, sizeof(tcfg.lan_host));
    tcfg.lan_port = port;
    tcfg.use_lan_bridge = s_lan_speech_sw && lv_obj_has_state(s_lan_speech_sw, LV_STATE_CHECKED);
    if (s_flite_tts_sw) {
        tcfg.use_flite = lv_obj_has_state(s_flite_tts_sw, LV_STATE_CHECKED);
    }
    tts_engine_set_config(&tcfg);

    stt_config_t scfg;
    stt_engine_get_config(&scfg);
    strlcpy(scfg.lan_host, host, sizeof(scfg.lan_host));
    scfg.lan_port = port;
    scfg.use_lan_bridge = tcfg.use_lan_bridge;
    stt_engine_set_config(&scfg);
}

static void on_lang_changed(lv_event_t *e)
{
    lv_obj_t *dd = lv_event_get_target(e);
    uint32_t sel = lv_dropdown_get_selected(dd);
    tts_lang_t lang = (sel < TTS_LANG_COUNT) ? (tts_lang_t)sel : TTS_LANG_GSW;
    tts_engine_set_language(lang);
    stt_engine_set_language(lang);
    refresh_model_labels();

    app_prefs_t *p = app_prefs_get();
    p->tts_lang = (uint8_t)lang;

    if (s_tts_ta) {
        if (lang == TTS_LANG_GSW) {
            lv_textarea_set_text(s_tts_ta, "Gr\xc3\xbc" "ezi mitenand! Schwiizerd\xc3\xbctsch lauft direkt ab SD Charte.");
        } else if (lang == TTS_LANG_DE) {
            lv_textarea_set_text(s_tts_ta, "Hallo Welt! Die deutsche Sprachausgabe ist bereit.");
        } else {
            lv_textarea_set_text(s_tts_ta, "Hello! Offline English speech on ESP32 P4 is ready.");
        }
        strlcpy(p->tts_text, lv_textarea_get_text(s_tts_ta), sizeof(p->tts_text));
    }
    app_prefs_save();
}

static void on_reload_models_clicked(lv_event_t *e)
{
    (void)e;
    board_sdcard_mount();
    tts_lang_t lang = tts_engine_get_language();
    tts_engine_set_language(lang);
    stt_engine_set_language(lang);
    refresh_sd_label();
    refresh_model_labels();
}

static void on_lan_bridge_toggled(lv_event_t *e)
{
    (void)e;
    sync_speech_host_cfg();
    app_prefs_t *p = app_prefs_get();
    p->lan_speech = s_lan_speech_sw && lv_obj_has_state(s_lan_speech_sw, LV_STATE_CHECKED);
    save_form_texts_to_prefs(true);
}

static void on_flite_tts_toggled(lv_event_t *e)
{
    (void)e;
    tts_config_t cfg;
    tts_engine_get_config(&cfg);
    cfg.use_flite = s_flite_tts_sw && lv_obj_has_state(s_flite_tts_sw, LV_STATE_CHECKED);
    tts_engine_set_config(&cfg);
    refresh_model_labels();
}

static void on_pitch_changed(lv_event_t *e)
{
    int val = (int)lv_slider_get_value(lv_event_get_target(e));
    tts_config_t cfg;
    tts_engine_get_config(&cfg);
    cfg.pitch_hz = (uint16_t)val;
    tts_engine_set_config(&cfg);
    if (s_pitch_label) {
        lv_label_set_text_fmt(s_pitch_label, "Pitch: %d Hz", val);
    }
    app_prefs_get()->tts_pitch = (uint16_t)val;
    app_prefs_mark_dirty();
}

static void on_speed_changed(lv_event_t *e)
{
    int val = (int)lv_slider_get_value(lv_event_get_target(e));
    tts_config_t cfg;
    tts_engine_get_config(&cfg);
    cfg.speed_pct = (uint16_t)val;
    tts_engine_set_config(&cfg);
    if (s_speed_label) {
        lv_label_set_text_fmt(s_speed_label, "Speed: %d%%", val);
    }
    app_prefs_get()->tts_speed = (uint16_t)val;
    app_prefs_mark_dirty();
}

static void on_quick_phrase_clicked(lv_event_t *e)
{
    const char *phrase = (const char *)lv_event_get_user_data(e);
    if (phrase && s_tts_ta) {
        lv_textarea_set_text(s_tts_ta, phrase);
        save_form_texts_to_prefs(true);
    }
}

typedef struct {
    char text[256];
} tts_task_arg_t;

static void tts_speak_task(void *arg)
{
    tts_task_arg_t *a = (tts_task_arg_t *)arg;
    if (board_display_lock(300)) {
        if (s_tts_status_label) lv_label_set_text(s_tts_status_label, "Speaking...");
        board_display_unlock();
    }

    esp_err_t err = tts_engine_speak(a->text);

    if (board_display_lock(300)) {
        if (s_tts_status_label) {
            lv_label_set_text(s_tts_status_label,
                              err == ESP_OK ? "Done speaking" : "TTS error (check audio codec)");
        }
        board_display_unlock();
    }
    free(a);
    vTaskDelete(NULL);
}

static void start_tts_speak(const char *text)
{
    if (!text || text[0] == '\0' || tts_engine_is_busy() || stt_engine_is_busy()) {
        return;
    }
    sync_speech_host_cfg();
    tts_task_arg_t *arg = (tts_task_arg_t *)calloc(1, sizeof(tts_task_arg_t));
    if (!arg) return;
    strlcpy(arg->text, text, sizeof(arg->text));
    if (xTaskCreatePinnedToCore(tts_speak_task, "tts_spk", 24576, arg, 4, NULL, 1) != pdPASS) {
        free(arg);
    }
}

static void on_tts_speak_clicked(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
    save_form_texts_to_prefs(true);
    if (s_tts_ta) {
        start_tts_speak(lv_textarea_get_text(s_tts_ta));
    }
}

static void on_tts_stop_clicked(lv_event_t *e)
{
    (void)e;
    tts_engine_stop();
    if (s_tts_status_label) lv_label_set_text(s_tts_status_label, "Stopped");
}

static void stt_level_cb(float rms_level, bool speech_detected, const char *status_msg)
{
    int pct = (int)(rms_level * 450.0f);
    if (pct > 100) pct = 100;
    if (pct < 0) pct = 0;

    if (board_display_lock(50)) {
        if (s_stt_vu_bar) {
            lv_bar_set_value(s_stt_vu_bar, pct, LV_ANIM_OFF);
            lv_obj_set_style_bg_color(s_stt_vu_bar,
                                      speech_detected ? lv_color_hex(0x22C55E) : lv_color_hex(0x38BDF8),
                                      LV_PART_INDICATOR);
        }
        if (s_stt_status_label && status_msg) {
            lv_label_set_text(s_stt_status_label, status_msg);
        }
        board_display_unlock();
    }
}

static void stt_listen_task(void *arg)
{
    (void)arg;
    stt_result_t res;
    esp_err_t err = stt_engine_listen_and_recognize(5000, stt_level_cb, &res);

    if (board_display_lock(500)) {
        if (s_stt_vu_bar) lv_bar_set_value(s_stt_vu_bar, 0, LV_ANIM_OFF);
        if (err == ESP_OK) {
            strlcpy(s_last_stt_text, res.text, sizeof(s_last_stt_text));
            if (s_stt_status_label) {
                lv_label_set_text_fmt(s_stt_status_label, "%s (%lu ms, %.0f%% conf)",
                                      res.from_lan_whisper ? "LAN Whisper" : "Offline SD STT",
                                      (unsigned long)res.duration_ms, res.confidence * 100.0f);
            }
            if (s_stt_result_label) {
                lv_label_set_text(s_stt_result_label, res.text);
            }
        } else {
            if (s_stt_status_label) {
                lv_label_set_text(s_stt_status_label, "No speech detected (speak closer or raise mic gain)");
            }
        }
        board_display_unlock();
    }
    vTaskDelete(NULL);
}

static void on_stt_listen_clicked(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
    if (stt_engine_is_busy() || tts_engine_is_busy()) return;
    sync_speech_host_cfg();
    xTaskCreatePinnedToCore(stt_listen_task, "stt_rec", 16384, NULL, 4, NULL, 1);
}

static void on_stt_stop_clicked(lv_event_t *e)
{
    (void)e;
    stt_engine_stop();
}

static void stt_enroll_task(void *arg)
{
    tts_task_arg_t *a = (tts_task_arg_t *)arg;
    esp_err_t err = stt_engine_enroll_phrase(a->text, 4500, stt_level_cb);

    if (board_display_lock(500)) {
        if (s_stt_vu_bar) lv_bar_set_value(s_stt_vu_bar, 0, LV_ANIM_OFF);
        if (s_stt_status_label) {
            if (err == ESP_OK) {
                lv_label_set_text_fmt(s_stt_status_label, "Enrolled '%s' -> SD card!", a->text);
            } else {
                lv_label_set_text_fmt(s_stt_status_label, "Enroll failed (%s)", esp_err_to_name(err));
            }
        }
        refresh_model_labels();
        board_display_unlock();
    }
    free(a);
    vTaskDelete(NULL);
}

static void on_stt_enroll_clicked(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
    if (stt_engine_is_busy() || tts_engine_is_busy() || !s_tts_ta) return;
    const char *phrase = lv_textarea_get_text(s_tts_ta);
    if (!phrase || phrase[0] == '\0') {
        if (s_stt_status_label) lv_label_set_text(s_stt_status_label, "Type a phrase in box above first");
        return;
    }
    tts_task_arg_t *arg = (tts_task_arg_t *)calloc(1, sizeof(tts_task_arg_t));
    if (!arg) return;
    strlcpy(arg->text, phrase, sizeof(arg->text));
    if (xTaskCreatePinnedToCore(stt_enroll_task, "stt_enr", 16384, arg, 4, NULL, 1) != pdPASS) {
        free(arg);
    }
}

static void on_speak_stt_result_clicked(lv_event_t *e)
{
    (void)e;
    if (s_last_stt_text[0] != '\0') {
        start_tts_speak(s_last_stt_text);
    }
}

/* ============================================================================
 * Camera Tab Callbacks
 * ============================================================================ */
static void on_camera_frame_cb(const uint8_t *rgb565_buf, uint16_t w, uint16_t h, uint32_t fps)
{
    (void)fps;
    if (!s_cam_img) return;
    if (board_display_lock(40)) {
        s_cam_img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_cam_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_cam_img_dsc.header.flags = 0;
        s_cam_img_dsc.header.w = w;
        s_cam_img_dsc.header.h = h;
        s_cam_img_dsc.header.stride = w * 2;
        s_cam_img_dsc.data_size = w * h * 2;
        s_cam_img_dsc.data = rgb565_buf;
        lv_image_set_src(s_cam_img, &s_cam_img_dsc);
        lv_obj_invalidate(s_cam_img);
        board_display_unlock();
    }
}

static void on_cam_toggle_clicked(lv_event_t *e)
{
    (void)e;
    board_camera_status_t st;
    board_camera_get_status(&st);
    if (st.streaming) {
        board_camera_stop();
    } else {
        esp_err_t err = board_camera_start(on_camera_frame_cb);
        if (err != ESP_OK && s_cam_status_label) {
            lv_label_set_text_fmt(s_cam_status_label, "Camera start failed: %s", esp_err_to_name(err));
        }
    }
}

static void on_cam_capture_clicked(lv_event_t *e)
{
    (void)e;
    char path[128] = {0};
    esp_err_t err = board_camera_capture_to_sd(path, sizeof(path));
    if (s_cam_status_label) {
        if (err == ESP_OK) {
            lv_label_set_text_fmt(s_cam_status_label, "Saved snapshot: %s", path);
        } else {
            lv_label_set_text(s_cam_status_label, "Start preview & insert SD card first");
        }
    }
}

static void on_cam_http_clicked(lv_event_t *e)
{
    (void)e;
    board_camera_status_t st;
    board_camera_get_status(&st);
    if (st.http_running) {
        board_camera_stop_http_server();
    } else {
        board_camera_start_http_server(CONFIG_STARTER_CAMERA_HTTP_PORT);
    }
    refresh_wifi_and_ble_labels();
}

/* ============================================================================
 * Linux Thin Client, Network (Wi-Fi + BLE), and System Callbacks
 * ============================================================================ */
static void on_remote_status_cb(const char *status_text, bool connected)
{
    (void)connected;
    if (!s_remote_status_label) return;
    if (board_display_lock(200)) {
        lv_label_set_text(s_remote_status_label, status_text);
        board_display_unlock();
    }
}

static void on_remote_hist_chip_clicked(lv_event_t *e)
{
    const char *ep = (const char *)lv_event_get_user_data(e);
    if (ep && ep[0] != '\0' && s_remote_host_ta) {
        lv_textarea_set_text(s_remote_host_ta, ep);
        save_form_texts_to_prefs(true);
    }
}

static void refresh_remote_hist_chips(void)
{
    if (!s_remote_hist_row) return;
    lv_obj_clean(s_remote_hist_row);
    app_prefs_t *p = app_prefs_get();
    for (int i = 0; i < APP_PREFS_REMOTE_HIST_MAX; i++) {
        if (p->remote_hist[i][0] == '\0') {
            continue;
        }
        lv_obj_t *btn = lv_button_create(s_remote_hist_row);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x263147), 0);
        lv_obj_set_style_pad_hor(btn, 10, 0);
        lv_obj_set_style_pad_ver(btn, 6, 0);
        lv_obj_add_event_cb(btn, on_remote_hist_chip_clicked, LV_EVENT_CLICKED, p->remote_hist[i]);
        lv_label_set_text(lv_label_create(btn), p->remote_hist[i]);
    }
}

static void on_remote_codec_changed(lv_event_t *e)
{
    lv_obj_t *dd = lv_event_get_target(e);
    uint32_t sel = lv_dropdown_get_selected(dd);
    remote_codec_t codec = (sel == 1) ? REMOTE_CODEC_H264_SW : REMOTE_CODEC_HW_JPEG_TILES;
    remote_display_set_codec(codec);
    app_prefs_get()->remote_codec = (uint8_t)codec;
    app_prefs_save();
}

static void on_remote_usb_clicked(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
    if (remote_display_is_running()) {
        remote_display_stop();
        return;
    }
    esp_err_t err = remote_display_start_usb(on_remote_status_cb);
    if (err != ESP_OK && s_remote_status_label) {
        lv_label_set_text_fmt(s_remote_status_label, "USB-CDC start failed: %s", esp_err_to_name(err));
    }
}

static void on_remote_connect_clicked(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
    if (remote_display_is_running()) {
        remote_display_stop();
        return;
    }
    const char *raw = s_remote_host_ta ? lv_textarea_get_text(s_remote_host_ta) : CONFIG_STARTER_REMOTE_HOST;
    app_prefs_add_remote_history(raw);
    refresh_remote_hist_chips();

    char host[64];
    uint16_t port = CONFIG_STARTER_REMOTE_PORT;
    parse_host_port(raw, host, sizeof(host), CONFIG_STARTER_REMOTE_PORT, &port);

    esp_err_t err = remote_display_start(host, port, on_remote_status_cb);
    if (err != ESP_OK && s_remote_status_label) {
        lv_label_set_text_fmt(s_remote_status_label, "Start failed: %s", esp_err_to_name(err));
    }
}

static void on_ap_btn_clicked(lv_event_t *e)
{
    const char *ssid = (const char *)lv_event_get_user_data(e);
    if (ssid && s_wifi_ssid_ta) {
        lv_textarea_set_text(s_wifi_ssid_ta, ssid);
        save_form_texts_to_prefs(true);
    }
}

static void on_wifi_connect_clicked(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
    save_form_texts_to_prefs(true);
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
    if (s_scan_busy) return;
    s_scan_busy = true;
    if (s_wifi_ap_container) {
        lv_obj_clean(s_wifi_ap_container);
        lv_obj_t *lbl = lv_label_create(s_wifi_ap_container);
        lv_label_set_text(lbl, "Scanning Wi-Fi via ESP32-C6...");
    }
    xTaskCreate(wifi_scan_task, "wifi_scan", 6144, NULL, 4, NULL);
}

static void on_ble_adv_toggled(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool en = lv_obj_has_state(sw, LV_STATE_CHECKED);
    board_ble_set_advertising(en);
    app_prefs_get()->ble_adv = en;
    app_prefs_save();
    refresh_wifi_and_ble_labels();
}

static void ble_scan_task(void *arg)
{
    (void)arg;
    board_ble_dev_t devs[6];
    size_t count = 0;
    esp_err_t err = board_ble_scan(devs, 6, &count, 3500);

    if (board_display_lock(1000)) {
        if (s_ble_list_container) {
            lv_obj_clean(s_ble_list_container);
            if (err != ESP_OK) {
                lv_obj_t *l = lv_label_create(s_ble_list_container);
                lv_label_set_text_fmt(l, "BLE scan failed: %s", esp_err_to_name(err));
            } else if (count == 0) {
                lv_obj_t *l = lv_label_create(s_ble_list_container);
                lv_label_set_text(l, "No BLE peripherals found");
            } else {
                for (size_t i = 0; i < count; i++) {
                    lv_obj_t *l = lv_label_create(s_ble_list_container);
                    lv_label_set_text_fmt(l, "%s  [%s]  %d dBm",
                                          devs[i].name, devs[i].addr, devs[i].rssi);
                }
            }
        }
        board_display_unlock();
    }
    s_ble_scan_busy = false;
    vTaskDelete(NULL);
}

static void on_ble_scan_clicked(lv_event_t *e)
{
    (void)e;
    if (s_ble_scan_busy) return;
    s_ble_scan_busy = true;
    if (s_ble_list_container) {
        lv_obj_clean(s_ble_list_container);
        lv_obj_t *l = lv_label_create(s_ble_list_container);
        lv_label_set_text(l, "Scanning BLE devices (3.5s)...");
    }
    xTaskCreate(ble_scan_task, "ble_scan", 6144, NULL, 4, NULL);
}

static void on_brightness_changed(lv_event_t *e)
{
    int val = (int)lv_slider_get_value(lv_event_get_target(e));
    board_display_set_brightness((uint8_t)val);
    lv_label_set_text_fmt(s_bl_val_label, "Brightness: %d%%", val);
    app_prefs_get()->brightness = (uint8_t)val;
    app_prefs_mark_dirty();
}

static void on_rotate_clicked(lv_event_t *e)
{
    (void)e;
    s_rotation = (lv_display_rotation_t)((s_rotation + 1) % 4);
    lv_display_set_rotation(lv_display_get_default(), s_rotation);
    ui_ssh_term_on_rotation(s_rotation);
    app_prefs_get()->rotation = (uint8_t)s_rotation;
    app_prefs_save();
}

static void on_volume_changed(lv_event_t *e)
{
    int val = (int)lv_slider_get_value(lv_event_get_target(e));
    board_audio_set_volume(val);
    lv_label_set_text_fmt(s_vol_val_label, "Speaker Volume: %d%%", val);
    app_prefs_get()->volume = (uint8_t)val;
    app_prefs_mark_dirty();
}

static void on_mic_gain_changed(lv_event_t *e)
{
    int val = (int)lv_slider_get_value(lv_event_get_target(e));
    board_audio_set_mic_gain((float)val);
    lv_label_set_text_fmt(s_mic_val_label, "Microphone Gain: %d dB", val);
    app_prefs_get()->mic_gain = (uint8_t)val;
    app_prefs_mark_dirty();
}

static void tone_task(void *arg)
{
    (void)arg;
    board_audio_play_tone(523, 120);
    board_audio_play_tone(659, 120);
    board_audio_play_tone(784, 180);
    s_tone_busy = false;
    vTaskDelete(NULL);
}

static void on_play_tone_clicked(lv_event_t *e)
{
    (void)e;
    if (!board_audio_is_ready() || s_tone_busy || tts_engine_is_busy()) return;
    s_tone_busy = true;
    xTaskCreate(tone_task, "audio_tone", 4096, NULL, 4, NULL);
}

static void on_sd_mount_clicked(lv_event_t *e)
{
    (void)e;
    board_sdcard_unmount();
    board_sdcard_mount();
    tts_engine_set_language(tts_engine_get_language());
    stt_engine_set_language(tts_engine_get_language());
    refresh_sd_label();
    refresh_model_labels();
    ui_editor_refresh_files();
}

static void refresh_usb_hid_labels(void)
{
    board_usb_hid_status_t ust;
    board_usb_hid_get_status(&ust);

    if (s_usb_hid_sys_label) {
        if (!ust.initialized) {
            lv_label_set_text(s_usb_hid_sys_label, "USB Host initializing...");
        } else {
            lv_label_set_text_fmt(
                s_usb_hid_sys_label,
                "Port: High-Speed USB-C (USB3, FS/LS Hub Mode)\n"
                "Connected: %u Keyboard(s)  |  %u Mouse(s)\n"
                "Last: %s",
                (unsigned)ust.keyboard_count,
                (unsigned)ust.mouse_count,
                ust.last_event[0] ? ust.last_event : "Waiting for hub/devices");
        }
    }

    if (s_usb_hid_remote_label) {
        if (ust.keyboard_count > 0 || ust.mouse_count > 0) {
            lv_label_set_text_fmt(
                s_usb_hid_remote_label,
                "USB HID Active: %u Keyboard, %u Mouse (Ctrl+Alt+Esc exits stream)",
                (unsigned)ust.keyboard_count,
                (unsigned)ust.mouse_count);
            lv_obj_set_style_text_color(s_usb_hid_remote_label, lv_color_hex(0x4ADE80), 0);
        } else {
            lv_label_set_text(
                s_usb_hid_remote_label,
                "USB HID: Plug USB hub + mouse/keyboard into High-Speed USB-C port");
            lv_obj_set_style_text_color(s_usb_hid_remote_label, lv_color_hex(0x94A3B8), 0);
        }
    }
}

static bool str_contains_ci(const char *hay, const char *needle)
{
    if (!needle || needle[0] == '\0') return true;
    if (!hay || hay[0] == '\0') return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool usb_dev_matches_query(const board_usb_dev_info_t *d, const char *q)
{
    if (!q || q[0] == '\0') return true;
    if (str_contains_ci(d->kind, q) ||
        str_contains_ci(d->product, q) ||
        str_contains_ci(d->manufacturer, q) ||
        str_contains_ci(d->serial, q)) {
        return true;
    }
    char vidpid[24];
    snprintf(vidpid, sizeof(vidpid), "%04X:%04X", d->vid, d->pid);
    if (str_contains_ci(vidpid, q)) return true;
    if (str_contains_ci("other", q) && !d->is_keyboard && !d->is_mouse && !d->is_hub) return true;
    if (str_contains_ci("hid", q) && d->is_hid) return true;
    return false;
}

static void render_usb_device_list(void)
{
    if (!s_usb_dev_list_container) return;
    lv_obj_clean(s_usb_dev_list_container);

    const char *q = s_usb_search_ta ? lv_textarea_get_text(s_usb_search_ta) : "";
    size_t shown = 0;

    for (size_t i = 0; i < s_usb_scanned_count; i++) {
        const board_usb_dev_info_t *d = &s_usb_scanned_devs[i];
        if (!usb_dev_matches_query(d, q)) continue;
        shown++;

        lv_obj_t *item = lv_obj_create(s_usb_dev_list_container);
        lv_obj_set_width(item, LV_PCT(100));
        lv_obj_set_height(item, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(item, lv_color_hex(0x111827), 0);
        lv_obj_set_style_border_color(item, d->hid_active ? lv_color_hex(0x22C55E) : lv_color_hex(0x334155), 0);
        lv_obj_set_style_border_width(item, 1, 0);
        lv_obj_set_style_radius(item, 8, 0);
        lv_obj_set_style_pad_all(item, 8, 0);
        lv_obj_set_style_pad_row(item, 2, 0);
        lv_obj_set_flex_flow(item, LV_FLEX_FLOW_COLUMN);

        const char *spd = (d->speed == 0) ? "LS" : (d->speed == 1) ? "FS" : "HS";
        const char *name = d->product[0] ? d->product :
                           (d->manufacturer[0] ? d->manufacturer : "Unnamed USB Device");

        lv_obj_t *l1 = lv_label_create(item);
        lv_label_set_long_mode(l1, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l1, LV_PCT(100));
        lv_obj_set_style_text_color(l1, d->hid_active ? lv_color_hex(0x86EFAC) : lv_color_hex(0xE2E8F0), 0);
        lv_label_set_text_fmt(l1, "[%s] %s%s",
                              d->kind, name, d->hid_active ? "  (ACTIVE)" : "");

        lv_obj_t *l2 = lv_label_create(item);
        lv_label_set_long_mode(l2, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l2, LV_PCT(100));
        lv_obj_set_style_text_color(l2, lv_color_hex(0x94A3B8), 0);
        if (d->manufacturer[0] && d->product[0]) {
            lv_label_set_text_fmt(l2, "Addr #%u  |  %04X:%04X  |  %s  |  Mfr: %s",
                                  (unsigned)d->addr, d->vid, d->pid, spd, d->manufacturer);
        } else {
            lv_label_set_text_fmt(l2, "Addr #%u  |  %04X:%04X  |  %s  |  Class: 0x%02X",
                                  (unsigned)d->addr, d->vid, d->pid, spd, (unsigned)d->dev_class);
        }
    }

    if (shown == 0) {
        lv_obj_t *l = lv_label_create(s_usb_dev_list_container);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, LV_PCT(100));
        lv_obj_set_style_text_color(l, lv_color_hex(0x94A3B8), 0);
        if (s_usb_scanned_count == 0) {
            lv_label_set_text(l, "No USB devices detected. Plug mouse/keyboard/hub into High-Speed USB-C OTG port and tap Scan USB.");
        } else {
            lv_label_set_text_fmt(l, "No USB devices match filter '%s' (%u attached total).",
                                  q ? q : "", (unsigned)s_usb_scanned_count);
        }
    }
}

static void usb_scan_task(void *arg)
{
    bool power_cycle = (arg != NULL);
    board_usb_dev_info_t devs[BOARD_USB_MAX_SCAN_DEVICES];
    size_t count = power_cycle
        ? board_usb_hid_rescan_bus(devs, BOARD_USB_MAX_SCAN_DEVICES)
        : board_usb_hid_scan_devices(devs, BOARD_USB_MAX_SCAN_DEVICES);

    if (board_display_lock(500)) {
        s_usb_scanned_count = count;
        if (count > 0) {
            memcpy(s_usb_scanned_devs, devs, count * sizeof(board_usb_dev_info_t));
        }
        render_usb_device_list();
        board_display_unlock();
    }
    s_usb_scan_busy = false;
    vTaskDelete(NULL);
}

static void start_usb_scan(bool power_cycle)
{
    if (s_usb_scan_busy) return;
    s_usb_scan_busy = true;
    if (s_usb_dev_list_container) {
        lv_obj_clean(s_usb_dev_list_container);
        lv_obj_t *l = lv_label_create(s_usb_dev_list_container);
        lv_label_set_text(l, power_cycle
                              ? "Power-cycling USB OTG port & scanning all USB devices..."
                              : "Scanning USB bus for attached devices...");
        lv_obj_set_style_text_color(l, lv_color_hex(0xFACC15), 0);
    }
    xTaskCreate(usb_scan_task, "usb_scan", 6144, power_cycle ? (void *)1 : NULL, 4, NULL);
}

static void on_usb_scan_clicked(lv_event_t *e)
{
    (void)e;
    start_usb_scan(false);
}

static void on_usb_rescan_bus_clicked(lv_event_t *e)
{
    (void)e;
    start_usb_scan(true);
}

static void on_usb_search_changed(lv_event_t *e)
{
    (void)e;
    render_usb_device_list();
}

static void on_usb_filter_chip_clicked(lv_event_t *e)
{
    const char *flt = (const char *)lv_event_get_user_data(e);
    if (s_usb_search_ta) {
        lv_textarea_set_text(s_usb_search_ta, flt ? flt : "");
    }
    if (s_usb_scanned_count == 0) {
        start_usb_scan(false);
    } else {
        render_usb_device_list();
    }
}

static void on_kbd_layout_changed(lv_event_t *e)
{
    lv_obj_t *dd = lv_event_get_target(e);
    uint32_t sel = lv_dropdown_get_selected(dd);
    board_usb_hid_set_kbd_layout(sel == 0 ? BOARD_USB_KBD_LAYOUT_CH_DE : BOARD_USB_KBD_LAYOUT_US);
    app_prefs_get()->kbd_layout = (uint8_t)(sel == 0 ? 0 : 1);
    app_prefs_save();
}

static void on_tab_changed(lv_event_t *e)
{
    lv_obj_t *tv = lv_event_get_target(e);
    uint32_t idx = lv_tabview_get_tab_active(tv);
    app_prefs_get()->active_tab = (uint8_t)idx;
    app_prefs_save();
}

static bool on_usb_shortcut_cb(board_usb_shortcut_t shortcut)
{
    if (shortcut == BOARD_USB_SHORTCUT_TAB) {
        return ui_python_handle_tab() || ui_ssh_term_handle_tab();
    }
    if (shortcut == BOARD_USB_SHORTCUT_CTRL_S) {
        return ui_editor_save_now();
    }
    if (shortcut == BOARD_USB_SHORTCUT_CTRL_ENTER) {
        return ui_python_handle_run_shortcut() || ui_ssh_term_handle_run_shortcut();
    }
    if (shortcut == BOARD_USB_SHORTCUT_CTRL_C) {
        return ui_ssh_term_handle_ctrl(0x03);
    }
    if (shortcut == BOARD_USB_SHORTCUT_CTRL_D) {
        return ui_ssh_term_handle_ctrl(0x04);
    }
    if (shortcut == BOARD_USB_SHORTCUT_CTRL_L) {
        return ui_ssh_term_handle_ctrl(0x0c);
    }
    return false;
}

static void on_editor_run_py(const char *code, const char *filename)
{
    if (s_tabview) {
        lv_tabview_set_active(s_tabview, 4, LV_ANIM_OFF); /* Switch to Py tab */
        app_prefs_get()->active_tab = 4;
        app_prefs_save();
    }
    ui_python_run_script(code, filename);
}

static void status_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    size_t free_psram_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024U;
    size_t free_int_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U;
    if (s_sys_label) {
        lv_label_set_text_fmt(s_sys_label,
                              "ESP32-P4 (32MB PSRAM)  |  PSRAM: %u KB  |  SRAM: %u KB",
                              (unsigned)free_psram_kb, (unsigned)free_int_kb);
    }
    refresh_wifi_and_ble_labels();
    refresh_usb_hid_labels();
    app_prefs_flush_if_dirty(1000);
}

/* ============================================================================
 * Tab Builders
 * ============================================================================ */
static void style_tab_page(lv_obj_t *page)
{
    lv_obj_set_style_bg_color(page, lv_color_hex(0x0E131D), 0);
    lv_obj_set_style_pad_all(page, 10, 0);
    lv_obj_set_style_pad_row(page, 10, 0);
    lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
}

static void build_speech_tab(lv_obj_t *tab)
{
    style_tab_page(tab);
    const app_prefs_t *prefs = app_prefs_get();

    /* Restore saved TTS/STT language, pitch, and speed */
    tts_lang_t saved_lang = (prefs->tts_lang < TTS_LANG_COUNT) ? (tts_lang_t)prefs->tts_lang : TTS_LANG_GSW;
    tts_engine_set_language(saved_lang);
    stt_engine_set_language(saved_lang);

    tts_config_t tcfg;
    tts_engine_get_config(&tcfg);
    tcfg.pitch_hz = prefs->tts_pitch;
    tcfg.speed_pct = prefs->tts_speed;
    tcfg.use_lan_bridge = prefs->lan_speech;
    tts_engine_set_config(&tcfg);

    /* 1. Language & SD-Card Models Card */
    lv_obj_t *mcard = create_card(tab, "Speech Models (SD Card / PSRAM)");

    s_lang_dd = lv_dropdown_create(mcard);
    lv_dropdown_set_options(s_lang_dd,
                            "Schwiizerd\xc3\xbctsch (gsw)\n"
                            "Deutsch (de)\n"
                            "English (en)");
    lv_dropdown_set_selected(s_lang_dd, (uint32_t)saved_lang);
    lv_obj_set_width(s_lang_dd, LV_PCT(100));
    lv_obj_add_event_cb(s_lang_dd, on_lang_changed, LV_EVENT_VALUE_CHANGED, NULL);

    s_model_status_label = lv_label_create(mcard);
    lv_label_set_long_mode(s_model_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_model_status_label, LV_PCT(100));
    lv_obj_set_style_text_color(s_model_status_label, lv_color_hex(0xCBD5E1), 0);
    refresh_model_labels();

    lv_obj_t *mrow = create_row(mcard);
    lv_obj_t *reload_btn = lv_button_create(mrow);
    lv_obj_add_event_cb(reload_btn, on_reload_models_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(reload_btn), "Reload SD");

    lv_obj_t *flite_lbl = lv_label_create(mrow);
    lv_label_set_text(flite_lbl, "Flite:");
    lv_obj_set_style_pad_top(flite_lbl, 8, 0);

    s_flite_tts_sw = lv_switch_create(mrow);
    if (tcfg.use_flite) {
        lv_obj_add_state(s_flite_tts_sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(s_flite_tts_sw, on_flite_tts_toggled, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *lan_lbl = lv_label_create(mrow);
    lv_label_set_text(lan_lbl, "LAN:");
    lv_obj_set_style_pad_top(lan_lbl, 8, 0);

    s_lan_speech_sw = lv_switch_create(mrow);
    if (prefs->lan_speech) {
        lv_obj_add_state(s_lan_speech_sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(s_lan_speech_sw, on_lan_bridge_toggled, LV_EVENT_VALUE_CHANGED, NULL);

    /* 2. Text-to-Speech (TTS) Card */
    lv_obj_t *tcard = create_card(tab, "Text-to-Speech (gsw / de / en)");

    s_tts_ta = lv_textarea_create(tcard);
    lv_obj_set_width(s_tts_ta, LV_PCT(100));
    lv_obj_set_height(s_tts_ta, 74);
    lv_textarea_set_text(s_tts_ta, prefs->tts_text);
    lv_obj_add_event_cb(s_tts_ta, on_ta_keyboard_event, LV_EVENT_ALL, NULL);

    /* Quick test chips */
    lv_obj_t *qrow = create_row(tcard);
    static const char *k_q1 = "Gr\xc3\xbc" "ezi mitenand! Wie gahts?";
    static const char *k_q2 = "Chuchich\xc3\xa4schtli us Z\xc3\xbcri";
    static const char *k_q3 = "Guten Morgen, alles bereit.";
    static const char *k_q4 = "Hello ESP32 P4 speech ready.";

    lv_obj_t *b1 = lv_button_create(qrow);
    lv_obj_set_style_bg_color(b1, lv_color_hex(0x263147), 0);
    lv_obj_add_event_cb(b1, on_quick_phrase_clicked, LV_EVENT_CLICKED, (void *)k_q1);
    lv_label_set_text(lv_label_create(b1), "Gr\xc3\xbc" "ezi");

    lv_obj_t *b2 = lv_button_create(qrow);
    lv_obj_set_style_bg_color(b2, lv_color_hex(0x263147), 0);
    lv_obj_add_event_cb(b2, on_quick_phrase_clicked, LV_EVENT_CLICKED, (void *)k_q2);
    lv_label_set_text(lv_label_create(b2), "Chuchich\xc3\xa4schtli");

    lv_obj_t *b3 = lv_button_create(qrow);
    lv_obj_set_style_bg_color(b3, lv_color_hex(0x263147), 0);
    lv_obj_add_event_cb(b3, on_quick_phrase_clicked, LV_EVENT_CLICKED, (void *)k_q3);
    lv_label_set_text(lv_label_create(b3), "Deutsch");

    lv_obj_t *b4 = lv_button_create(qrow);
    lv_obj_set_style_bg_color(b4, lv_color_hex(0x263147), 0);
    lv_obj_add_event_cb(b4, on_quick_phrase_clicked, LV_EVENT_CLICKED, (void *)k_q4);
    lv_label_set_text(lv_label_create(b4), "English");

    tts_engine_get_config(&tcfg);

    s_pitch_label = lv_label_create(tcard);
    lv_label_set_text_fmt(s_pitch_label, "Pitch: %u Hz", (unsigned)tcfg.pitch_hz);
    lv_obj_t *pitch_sl = lv_slider_create(tcard);
    lv_obj_set_width(pitch_sl, LV_PCT(100));
    lv_slider_set_range(pitch_sl, 80, 220);
    lv_slider_set_value(pitch_sl, tcfg.pitch_hz, LV_ANIM_OFF);
    lv_obj_add_event_cb(pitch_sl, on_pitch_changed, LV_EVENT_VALUE_CHANGED, NULL);

    s_speed_label = lv_label_create(tcard);
    lv_label_set_text_fmt(s_speed_label, "Speed: %u%%", (unsigned)tcfg.speed_pct);
    lv_obj_t *speed_sl = lv_slider_create(tcard);
    lv_obj_set_width(speed_sl, LV_PCT(100));
    lv_slider_set_range(speed_sl, 70, 150);
    lv_slider_set_value(speed_sl, tcfg.speed_pct, LV_ANIM_OFF);
    lv_obj_add_event_cb(speed_sl, on_speed_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *trow = create_row(tcard);
    lv_obj_t *spk_btn = lv_button_create(trow);
    lv_obj_set_style_bg_color(spk_btn, lv_color_hex(0x16A34A), 0);
    lv_obj_add_event_cb(spk_btn, on_tts_speak_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(spk_btn), "Speak (TTS)");

    lv_obj_t *stp_btn = lv_button_create(trow);
    lv_obj_set_style_bg_color(stp_btn, lv_color_hex(0xDC2626), 0);
    lv_obj_add_event_cb(stp_btn, on_tts_stop_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(stp_btn), "Stop");

    s_tts_status_label = lv_label_create(tcard);
    lv_label_set_text(s_tts_status_label, "Ready");
    lv_obj_set_style_text_color(s_tts_status_label, lv_color_hex(0x94A3B8), 0);

    /* 3. Speech-to-Text (STT) Card */
    lv_obj_t *scard = create_card(tab, "Speech-to-Text (Mic VAD + SD Model)");

    s_stt_vu_bar = lv_bar_create(scard);
    lv_obj_set_width(s_stt_vu_bar, LV_PCT(100));
    lv_obj_set_height(s_stt_vu_bar, 14);
    lv_bar_set_range(s_stt_vu_bar, 0, 100);
    lv_bar_set_value(s_stt_vu_bar, 0, LV_ANIM_OFF);

    s_stt_status_label = lv_label_create(scard);
    lv_label_set_long_mode(s_stt_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_stt_status_label, LV_PCT(100));
    lv_label_set_text(s_stt_status_label, "Tap Listen to transcribe, or type phrase above & tap Enroll");
    lv_obj_set_style_text_color(s_stt_status_label, lv_color_hex(0x94A3B8), 0);

    lv_obj_t *srow = create_row(scard);
    lv_obj_t *lst_btn = lv_button_create(srow);
    lv_obj_set_style_bg_color(lst_btn, lv_color_hex(0x0284C7), 0);
    lv_obj_add_event_cb(lst_btn, on_stt_listen_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(lst_btn), "Listen (STT)");

    lv_obj_t *sstp_btn = lv_button_create(srow);
    lv_obj_set_style_bg_color(sstp_btn, lv_color_hex(0xDC2626), 0);
    lv_obj_add_event_cb(sstp_btn, on_stt_stop_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(sstp_btn), "Stop");

    lv_obj_t *enr_btn = lv_button_create(srow);
    lv_obj_set_style_bg_color(enr_btn, lv_color_hex(0xD97706), 0);
    lv_obj_add_event_cb(enr_btn, on_stt_enroll_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(enr_btn), "Enroll Phrase");

    lv_obj_t *echo_btn = lv_button_create(srow);
    lv_obj_set_style_bg_color(echo_btn, lv_color_hex(0x4F46E5), 0);
    lv_obj_add_event_cb(echo_btn, on_speak_stt_result_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(echo_btn), "Speak Result");

    s_stt_result_label = lv_label_create(scard);
    lv_label_set_long_mode(s_stt_result_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_stt_result_label, LV_PCT(100));
    lv_obj_set_style_text_font(s_stt_result_label, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(s_stt_result_label, lv_color_hex(0xF8FAFC), 0);
    lv_label_set_text(s_stt_result_label, "Transcript will appear here...");
}

static void build_camera_tab(lv_obj_t *tab)
{
    style_tab_page(tab);

    lv_obj_t *card = create_card(tab, "MIPI-CSI Camera & HW JPEG Stream");

    s_cam_status_label = lv_label_create(card);
    lv_label_set_long_mode(s_cam_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_cam_status_label, LV_PCT(100));
    lv_label_set_text(s_cam_status_label, "Checking MIPI-CSI camera...");

    s_cam_url_label = lv_label_create(card);
    lv_label_set_long_mode(s_cam_url_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_cam_url_label, LV_PCT(100));
    lv_obj_set_style_text_color(s_cam_url_label, lv_color_hex(0x38BDF8), 0);
    lv_label_set_text(s_cam_url_label, "HTTP MJPEG Stream: stopped");

    lv_obj_t *frame_box = lv_obj_create(card);
    lv_obj_set_size(frame_box, BOARD_CAM_PREVIEW_W + 6, BOARD_CAM_PREVIEW_H + 6);
    lv_obj_set_style_bg_color(frame_box, lv_color_hex(0x090D14), 0);
    lv_obj_set_style_border_color(frame_box, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(frame_box, 2, 0);
    lv_obj_set_style_pad_all(frame_box, 0, 0);
    lv_obj_set_align(frame_box, LV_ALIGN_CENTER);

    s_cam_img = lv_image_create(frame_box);
    lv_obj_center(s_cam_img);

    lv_obj_t *row = create_row(card);
    lv_obj_t *start_btn = lv_button_create(row);
    lv_obj_set_style_bg_color(start_btn, lv_color_hex(0x0284C7), 0);
    lv_obj_add_event_cb(start_btn, on_cam_toggle_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(start_btn), "Start / Stop Preview");

    lv_obj_t *cap_btn = lv_button_create(row);
    lv_obj_set_style_bg_color(cap_btn, lv_color_hex(0x16A34A), 0);
    lv_obj_add_event_cb(cap_btn, on_cam_capture_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(cap_btn), "Snapshot -> SD");

    lv_obj_t *http_btn = lv_button_create(row);
    lv_obj_set_style_bg_color(http_btn, lv_color_hex(0x7C3AED), 0);
    lv_obj_add_event_cb(http_btn, on_cam_http_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(http_btn), "HTTP MJPEG On/Off");
}

static void build_linux_tab(lv_obj_t *tab)
{
    style_tab_page(tab);
    const app_prefs_t *prefs = app_prefs_get();

    remote_codec_t saved_codec = (prefs->remote_codec == 1) ? REMOTE_CODEC_H264_SW : REMOTE_CODEC_HW_JPEG_TILES;
    remote_display_set_codec(saved_codec);

    lv_obj_t *remote_card = create_card(tab, "Linux GUI Thin Client (HW JPEG Tiles / H.264)");

    s_remote_status_label = lv_label_create(remote_card);
    lv_label_set_long_mode(s_remote_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_remote_status_label, LV_PCT(100));
    lv_label_set_text(s_remote_status_label,
                      "Run host_streamer/linux_desktop_streamer.py on Linux, then tap Connect");

    s_usb_hid_remote_label = lv_label_create(remote_card);
    lv_label_set_long_mode(s_usb_hid_remote_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_usb_hid_remote_label, LV_PCT(100));
    lv_label_set_text(s_usb_hid_remote_label,
                      "USB HID: Plug USB hub + mouse/keyboard into High-Speed USB-C port");
    lv_obj_set_style_text_color(s_usb_hid_remote_label, lv_color_hex(0x94A3B8), 0);

    s_remote_host_ta = lv_textarea_create(remote_card);
    lv_textarea_set_one_line(s_remote_host_ta, true);
    lv_obj_set_width(s_remote_host_ta, LV_PCT(100));
    lv_textarea_set_text(s_remote_host_ta, prefs->remote_host);
    lv_obj_add_event_cb(s_remote_host_ta, on_ta_keyboard_event, LV_EVENT_ALL, NULL);

    lv_obj_t *crow = create_row(remote_card);
    lv_obj_t *clbl = lv_label_create(crow);
    lv_label_set_text(clbl, "Codec:");
    lv_obj_set_style_pad_top(clbl, 8, 0);

    s_remote_codec_dd = lv_dropdown_create(crow);
    lv_dropdown_set_options(s_remote_codec_dd,
                            "HW JPEG (Dirty Tiles - Fast)\n"
                            "H.264 Baseline (SW Dec - High Comp)");
    lv_dropdown_set_selected(s_remote_codec_dd, saved_codec == REMOTE_CODEC_H264_SW ? 1 : 0);
    lv_obj_set_width(s_remote_codec_dd, 270);
    lv_obj_add_event_cb(s_remote_codec_dd, on_remote_codec_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *rbtns = create_row(remote_card);
    lv_obj_t *remote_btn = lv_button_create(rbtns);
    lv_obj_set_style_bg_color(remote_btn, lv_color_hex(0x0284C7), 0);
    lv_obj_add_event_cb(remote_btn, on_remote_connect_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(remote_btn), "Connect Wi-Fi");

    lv_obj_t *usb_btn = lv_button_create(rbtns);
    lv_obj_set_style_bg_color(usb_btn, lv_color_hex(0x16A34A), 0);
    lv_obj_add_event_cb(usb_btn, on_remote_usb_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(usb_btn), "Connect USB-CDC");

    /* Recent saved Linux connections quick-tap chips */
    s_remote_hist_row = create_row(remote_card);
    refresh_remote_hist_chips();
}

static void build_network_tab(lv_obj_t *tab)
{
    style_tab_page(tab);
    const app_prefs_t *prefs = app_prefs_get();

    /* 1. Wi-Fi 6 Card */
    lv_obj_t *wifi_card = create_card(tab, "Wi-Fi 6 (ESP32-C6 SDIO)");
    s_wifi_status_label = lv_label_create(wifi_card);
    lv_label_set_long_mode(s_wifi_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_wifi_status_label, LV_PCT(100));

    s_wifi_ssid_ta = lv_textarea_create(wifi_card);
    lv_textarea_set_one_line(s_wifi_ssid_ta, true);
    lv_textarea_set_placeholder_text(s_wifi_ssid_ta, "Wi-Fi SSID (or tap scanned AP)");
    lv_textarea_set_text(s_wifi_ssid_ta, prefs->wifi_ssid);
    lv_obj_set_width(s_wifi_ssid_ta, LV_PCT(100));
    lv_obj_add_event_cb(s_wifi_ssid_ta, on_ta_keyboard_event, LV_EVENT_ALL, NULL);

    s_wifi_pass_ta = lv_textarea_create(wifi_card);
    lv_textarea_set_one_line(s_wifi_pass_ta, true);
    lv_textarea_set_password_mode(s_wifi_pass_ta, true);
    lv_textarea_set_placeholder_text(s_wifi_pass_ta, "Wi-Fi Password");
    lv_textarea_set_text(s_wifi_pass_ta, prefs->wifi_pass);
    lv_obj_set_width(s_wifi_pass_ta, LV_PCT(100));
    lv_obj_add_event_cb(s_wifi_pass_ta, on_ta_keyboard_event, LV_EVENT_ALL, NULL);

    lv_obj_t *wrow = create_row(wifi_card);
    lv_obj_t *c_btn = lv_button_create(wrow);
    lv_obj_set_style_bg_color(c_btn, lv_color_hex(0x16A34A), 0);
    lv_obj_add_event_cb(c_btn, on_wifi_connect_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(c_btn), "Connect Wi-Fi");

    lv_obj_t *s_btn = lv_button_create(wrow);
    lv_obj_add_event_cb(s_btn, on_wifi_scan_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(s_btn), "Scan APs");

    s_wifi_ap_container = lv_obj_create(wifi_card);
    lv_obj_remove_style_all(s_wifi_ap_container);
    lv_obj_set_width(s_wifi_ap_container, LV_PCT(100));
    lv_obj_set_height(s_wifi_ap_container, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_wifi_ap_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_wifi_ap_container, 6, 0);

    /* 2. Optional LAN Neural Speech Server Card */
    lv_obj_t *srv_card = create_card(tab, "LAN Neural Speech Bridge (Optional)");
    lv_obj_t *srv_hint = lv_label_create(srv_card);
    lv_label_set_long_mode(srv_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(srv_hint, LV_PCT(100));
    lv_label_set_text(srv_hint, "Run host_streamer/speech_server.py for neural Whisper STT + Piper TTS over Wi-Fi:");

    s_speech_host_ta = lv_textarea_create(srv_card);
    lv_textarea_set_one_line(s_speech_host_ta, true);
    lv_obj_set_width(s_speech_host_ta, LV_PCT(100));
    lv_textarea_set_text(s_speech_host_ta, prefs->speech_host);
    lv_obj_add_event_cb(s_speech_host_ta, on_ta_keyboard_event, LV_EVENT_ALL, NULL);

    /* 3. BLE (ESP32-C6 NimBLE) Card */
    lv_obj_t *ble_card = create_card(tab, "Bluetooth LE (ESP32-C6 NimBLE)");
    s_ble_status_label = lv_label_create(ble_card);
    lv_label_set_long_mode(s_ble_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_ble_status_label, LV_PCT(100));

    lv_obj_t *brow = create_row(ble_card);
    lv_obj_t *adv_lbl = lv_label_create(brow);
    lv_label_set_text(adv_lbl, "Advertise:");
    lv_obj_set_style_pad_top(adv_lbl, 8, 0);

    lv_obj_t *adv_sw = lv_switch_create(brow);
    if (prefs->ble_adv) {
        lv_obj_add_state(adv_sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(adv_sw, on_ble_adv_toggled, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *bscan_btn = lv_button_create(brow);
    lv_obj_add_event_cb(bscan_btn, on_ble_scan_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(bscan_btn), "Scan BLE");

    s_ble_list_container = lv_obj_create(ble_card);
    lv_obj_remove_style_all(s_ble_list_container);
    lv_obj_set_width(s_ble_list_container, LV_PCT(100));
    lv_obj_set_height(s_ble_list_container, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_ble_list_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ble_list_container, 4, 0);
}

static void build_system_tab(lv_obj_t *tab)
{
    style_tab_page(tab);
    const app_prefs_t *prefs = app_prefs_get();

    /* Display Card */
    lv_obj_t *disp_card = create_card(tab, "Display (ST7701S 480x800 MIPI-DSI)");
    s_bl_val_label = lv_label_create(disp_card);
    lv_label_set_text_fmt(s_bl_val_label, "Brightness: %u%%", (unsigned)prefs->brightness);

    lv_obj_t *bl_slider = lv_slider_create(disp_card);
    lv_obj_set_width(bl_slider, LV_PCT(100));
    lv_slider_set_range(bl_slider, 10, 100);
    lv_slider_set_value(bl_slider, prefs->brightness, LV_ANIM_OFF);
    lv_obj_add_event_cb(bl_slider, on_brightness_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *rot_btn = lv_button_create(disp_card);
    lv_obj_add_event_cb(rot_btn, on_rotate_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(rot_btn), "Rotate 90 deg");

    /* Audio Card */
    lv_obj_t *audio_card = create_card(tab, "Audio (ES8311 Full-Duplex + NS4150)");
    s_vol_val_label = lv_label_create(audio_card);
    lv_label_set_text_fmt(s_vol_val_label, "Speaker Volume: %u%%", (unsigned)prefs->volume);

    lv_obj_t *vol_slider = lv_slider_create(audio_card);
    lv_obj_set_width(vol_slider, LV_PCT(100));
    lv_slider_set_range(vol_slider, 0, 100);
    lv_slider_set_value(vol_slider, prefs->volume, LV_ANIM_OFF);
    lv_obj_add_event_cb(vol_slider, on_volume_changed, LV_EVENT_VALUE_CHANGED, NULL);

    s_mic_val_label = lv_label_create(audio_card);
    lv_label_set_text_fmt(s_mic_val_label, "Microphone Gain: %u dB", (unsigned)prefs->mic_gain);

    lv_obj_t *mic_slider = lv_slider_create(audio_card);
    lv_obj_set_width(mic_slider, LV_PCT(100));
    lv_slider_set_range(mic_slider, 0, 42);
    lv_slider_set_value(mic_slider, prefs->mic_gain, LV_ANIM_OFF);
    lv_obj_add_event_cb(mic_slider, on_mic_gain_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *tone_btn = lv_button_create(audio_card);
    lv_obj_add_event_cb(tone_btn, on_play_tone_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(tone_btn), board_audio_is_ready() ? "Play Test Chime" : "Codec Offline");

    /* microSD Card */
    lv_obj_t *sd_card = create_card(tab, "microSD Storage (SDMMC 4-bit + LDO ch4)");
    s_sd_label = lv_label_create(sd_card);
    lv_label_set_long_mode(s_sd_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_sd_label, LV_PCT(100));
    refresh_sd_label();

    lv_obj_t *sd_btn = lv_button_create(sd_card);
    lv_obj_add_event_cb(sd_btn, on_sd_mount_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(sd_btn), "Mount / Refresh SD");

    /* USB Host (Hub + Mouse + Keyboard + USB Device Search) Card */
    lv_obj_t *usb_card = create_card(tab, "USB Host & Device Search (Mouse / Kbd / Any USB)");
    s_usb_hid_sys_label = lv_label_create(usb_card);
    lv_label_set_long_mode(s_usb_hid_sys_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_usb_hid_sys_label, LV_PCT(100));
    lv_obj_set_style_text_color(s_usb_hid_sys_label, lv_color_hex(0xCBD5E1), 0);
    lv_label_set_text(s_usb_hid_sys_label, "Initializing USB Host...");

    /* USB Device Search / Filter box */
    s_usb_search_ta = lv_textarea_create(usb_card);
    lv_textarea_set_one_line(s_usb_search_ta, true);
    lv_obj_set_width(s_usb_search_ta, LV_PCT(100));
    lv_textarea_set_placeholder_text(s_usb_search_ta, "Search USB device (mouse, keyboard, hub, VID:PID, name)...");
    lv_obj_add_event_cb(s_usb_search_ta, on_ta_keyboard_event, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(s_usb_search_ta, on_usb_search_changed, LV_EVENT_VALUE_CHANGED, NULL);

    /* Quick filter chips + Scan / Rescan buttons */
    lv_obj_t *urow = create_row(usb_card);
    lv_obj_t *uscan_btn = lv_button_create(urow);
    lv_obj_set_style_bg_color(uscan_btn, lv_color_hex(0x1D4ED8), 0);
    lv_obj_add_event_cb(uscan_btn, on_usb_scan_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(uscan_btn), "Scan USB");

    lv_obj_t *urescan_btn = lv_button_create(urow);
    lv_obj_set_style_bg_color(urescan_btn, lv_color_hex(0xB45309), 0);
    lv_obj_add_event_cb(urescan_btn, on_usb_rescan_bus_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(urescan_btn), "Rescan Bus");

    static const struct { const char *lbl; const char *flt; } k_usb_filters[] = {
        {"All",      ""},
        {"Mouse",    "mouse"},
        {"Keyboard", "keyboard"},
        {"Hub",      "hub"},
        {"HID",      "hid"},
        {"Other",    "other"},
    };
    lv_obj_t *ufrow = create_row(usb_card);
    for (size_t i = 0; i < sizeof(k_usb_filters) / sizeof(k_usb_filters[0]); i++) {
        lv_obj_t *fb = lv_button_create(ufrow);
        lv_obj_set_style_bg_color(fb, lv_color_hex(0x263147), 0);
        lv_obj_set_style_pad_hor(fb, 8, 0);
        lv_obj_set_style_pad_ver(fb, 4, 0);
        lv_obj_set_style_radius(fb, 8, 0);
        lv_obj_add_event_cb(fb, on_usb_filter_chip_clicked, LV_EVENT_CLICKED, (void *)k_usb_filters[i].flt);
        lv_label_set_text(lv_label_create(fb), k_usb_filters[i].lbl);
    }

    s_usb_dev_list_container = lv_obj_create(usb_card);
    lv_obj_remove_style_all(s_usb_dev_list_container);
    lv_obj_set_width(s_usb_dev_list_container, LV_PCT(100));
    lv_obj_set_height(s_usb_dev_list_container, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_usb_dev_list_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_usb_dev_list_container, 6, 0);
    render_usb_device_list();

    lv_obj_t *krow = create_row(usb_card);
    lv_obj_t *klbl = lv_label_create(krow);
    lv_label_set_text(klbl, "Local Kbd Layout:");
    lv_obj_set_style_pad_top(klbl, 8, 0);

    lv_obj_t *kbd_dd = lv_dropdown_create(krow);
    lv_dropdown_set_options(kbd_dd, "CH-DE (QWERTZ)\nUS (QWERTY)");
    lv_dropdown_set_selected(kbd_dd, board_usb_hid_get_kbd_layout() == BOARD_USB_KBD_LAYOUT_CH_DE ? 0 : 1);
    lv_obj_add_event_cb(kbd_dd, on_kbd_layout_changed, LV_EVENT_VALUE_CHANGED, NULL);
}

/* ============================================================================
 * Public Entry Point
 * ============================================================================ */
void ui_dashboard_create(lv_display_t *disp)
{
    const app_prefs_t *prefs = app_prefs_get();
    s_rotation = (lv_display_rotation_t)(prefs->rotation % 4);
    if (disp && s_rotation != LV_DISPLAY_ROTATION_0) {
        lv_display_set_rotation(disp, s_rotation);
    }

    /* Ensure a default LVGL input group exists before creating interactive widgets
     * so physical USB keyboards can type directly into any focused textarea or control. */
    if (!lv_group_get_default()) {
        lv_group_set_default(lv_group_create());
    }
    board_usb_hid_set_local_key_cb(hide_keyboard);
    board_usb_hid_set_shortcut_cb(on_usb_shortcut_cb);

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0E131D), 0);
    lv_obj_set_style_text_color(scr, lv_color_hex(0xE8EEF8), 0);
    lv_obj_set_style_text_font(scr, &lv_font_montserrat_14, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);

    /* Compact Header Bar */
    lv_obj_t *hdr = lv_obj_create(scr);
    lv_obj_set_width(hdr, LV_PCT(100));
    lv_obj_set_height(hdr, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x141B29), 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_radius(hdr, 0, 0);
    lv_obj_set_style_pad_hor(hdr, 12, 0);
    lv_obj_set_style_pad_ver(hdr, 8, 0);
    lv_obj_set_style_pad_row(hdr, 2, 0);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *title = lv_label_create(hdr);
    lv_label_set_text(title, "JC-ESP32P4-M3  |  Voice & Vision OS");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);

    s_sys_label = lv_label_create(hdr);
    lv_label_set_text(s_sys_label, "Initializing telemetry...");
    lv_obj_set_style_text_color(s_sys_label, lv_color_hex(0x94A3B8), 0);

    /* Main 8-Tab Interface */
    s_tabview = lv_tabview_create(scr);
    lv_tabview_set_tab_bar_size(s_tabview, 42);
    lv_obj_set_width(s_tabview, LV_PCT(100));
    lv_obj_set_flex_grow(s_tabview, 1);
    lv_obj_set_style_bg_color(s_tabview, lv_color_hex(0x0E131D), 0);
    lv_obj_add_event_cb(s_tabview, on_tab_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *tab_speech = lv_tabview_add_tab(s_tabview, "Spch");
    lv_obj_t *tab_cam    = lv_tabview_add_tab(s_tabview, "Cam");
    lv_obj_t *tab_linux  = lv_tabview_add_tab(s_tabview, "Linux");
    lv_obj_t *tab_notes  = lv_tabview_add_tab(s_tabview, "Notes");
    lv_obj_t *tab_py     = lv_tabview_add_tab(s_tabview, "Py");
    lv_obj_t *tab_ssh    = lv_tabview_add_tab(s_tabview, "SSH");
    lv_obj_t *tab_net    = lv_tabview_add_tab(s_tabview, "Net");
    lv_obj_t *tab_sys    = lv_tabview_add_tab(s_tabview, "Sys");

    build_speech_tab(tab_speech);
    build_camera_tab(tab_cam);
    build_linux_tab(tab_linux);
    ui_editor_build_tab(tab_notes, on_ta_keyboard_event, on_editor_run_py);
    ui_python_build_tab(tab_py, on_ta_keyboard_event);
    ui_ssh_term_build_tab(tab_ssh, on_ta_keyboard_event);
    ui_ssh_term_on_rotation(s_rotation);
    build_network_tab(tab_net);
    build_system_tab(tab_sys);

    sync_speech_host_cfg();

    if (prefs->active_tab < 8) {
        lv_tabview_set_active(s_tabview, prefs->active_tab, LV_ANIM_OFF);
    }

    /* Shared on-screen keyboard on top layer */
    s_keyboard = lv_keyboard_create(lv_layer_top());
    lv_group_remove_obj(s_keyboard);
    lv_obj_set_size(s_keyboard, LV_PCT(100), LV_PCT(35));
    lv_obj_align(s_keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);

    /* Periodic telemetry & status update (1s) */
    lv_timer_create(status_timer_cb, 1000, NULL);
    status_timer_cb(NULL);

    ESP_LOGI(TAG, "Tabbed LVGL 9 Voice & Vision dashboard created");
}
