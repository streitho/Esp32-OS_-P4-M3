#include "app_prefs.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "app_prefs";

#define PREFS_NVS_NS    "ui_mem"
#define WIFI_NVS_NS     "wifi_cfg"

static app_prefs_t s_prefs;
static app_prefs_t s_committed;
static bool s_loaded = false;
static bool s_dirty = false;
static int64_t s_last_dirty_us = 0;

static void init_defaults(app_prefs_t *p)
{
    memset(p, 0, sizeof(*p));
    snprintf(p->remote_host, sizeof(p->remote_host), "%s:%d",
             CONFIG_STARTER_REMOTE_HOST, CONFIG_STARTER_REMOTE_PORT);
    snprintf(p->speech_host, sizeof(p->speech_host), "%s:%d",
             CONFIG_STARTER_SPEECH_HOST, CONFIG_STARTER_SPEECH_PORT);
    strlcpy(p->wifi_ssid, CONFIG_STARTER_WIFI_SSID, sizeof(p->wifi_ssid));
    strlcpy(p->wifi_pass, CONFIG_STARTER_WIFI_PASSWORD, sizeof(p->wifi_pass));
    strlcpy(p->tts_text, "Gr\xc3\xbc" "ezi mitenand! Schwiizerd\xc3\xbctsch lauft direkt ab SD Charte.",
            sizeof(p->tts_text));

    strlcpy(p->editor_file, "note1.md", sizeof(p->editor_file));
    strlcpy(p->editor_draft,
            "# JC-ESP32P4 Notes\n\n"
            "## Quick Formatting\n"
            "- **Bold**, *italic*, and `code`\n"
            "- [x] USB Hub Mouse & Keyboard\n"
            "- [ ] Edit and save to `/sdcard/notes/`\n\n"
            "---\n"
            "> Tip: Press Ctrl+S to save, or tap Preview!",
            sizeof(p->editor_draft));
    p->editor_font = 0;

    strlcpy(p->py_input, "p4.mem()", sizeof(p->py_input));

    snprintf(p->ssh_host, sizeof(p->ssh_host), "%s:%d",
             CONFIG_STARTER_SSH_HOST, CONFIG_STARTER_SSH_PORT);
    strlcpy(p->ssh_user, CONFIG_STARTER_SSH_USER, sizeof(p->ssh_user));
    p->ssh_pass[0] = '\0';

    p->tts_lang = 0;
    p->tts_pitch = 130;
    p->tts_speed = 100;
    p->lan_speech = false;
    p->ble_adv = true;
    p->brightness = (uint8_t)CONFIG_STARTER_DEFAULT_BRIGHTNESS;
    p->volume = (uint8_t)CONFIG_STARTER_DEFAULT_VOLUME;
    p->mic_gain = (uint8_t)CONFIG_STARTER_DEFAULT_MIC_GAIN_DB;
#ifdef CONFIG_STARTER_START_LANDSCAPE
    p->rotation = 1;
#else
    p->rotation = 0;
#endif
    p->kbd_layout = 0; /* CH-DE (QWERTZ) */
    p->remote_codec = 0; /* HW JPEG Dirty-Tiles */
    p->active_tab = 0;
}

static void read_str_key(nvs_handle_t h, const char *key, char *dst, size_t dst_sz)
{
    size_t len = dst_sz;
    if (nvs_get_str(h, key, dst, &len) == ESP_OK) {
        dst[dst_sz - 1] = '\0';
    }
}

static void read_u8_key(nvs_handle_t h, const char *key, uint8_t *dst, uint8_t min_v, uint8_t max_v)
{
    uint8_t v = 0;
    if (nvs_get_u8(h, key, &v) == ESP_OK) {
        if (v < min_v) v = min_v;
        if (v > max_v) v = max_v;
        *dst = v;
    }
}

static void read_u16_key(nvs_handle_t h, const char *key, uint16_t *dst, uint16_t min_v, uint16_t max_v)
{
    uint16_t v = 0;
    if (nvs_get_u16(h, key, &v) == ESP_OK) {
        if (v < min_v) v = min_v;
        if (v > max_v) v = max_v;
        *dst = v;
    }
}

esp_err_t app_prefs_load(void)
{
    init_defaults(&s_prefs);

    /* Fallback seed Wi-Fi SSID/password from board_wifi's namespace if saved there */
    nvs_handle_t wh = 0;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &wh) == ESP_OK) {
        read_str_key(wh, "ssid", s_prefs.wifi_ssid, sizeof(s_prefs.wifi_ssid));
        read_str_key(wh, "pass", s_prefs.wifi_pass, sizeof(s_prefs.wifi_pass));
        nvs_close(wh);
    }

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(PREFS_NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        read_str_key(h, "remote_ep", s_prefs.remote_host,  sizeof(s_prefs.remote_host));
        read_str_key(h, "speech_ep", s_prefs.speech_host,  sizeof(s_prefs.speech_host));
        read_str_key(h, "wifi_ssid", s_prefs.wifi_ssid,    sizeof(s_prefs.wifi_ssid));
        read_str_key(h, "wifi_pass", s_prefs.wifi_pass,    sizeof(s_prefs.wifi_pass));
        read_str_key(h, "tts_text",  s_prefs.tts_text,     sizeof(s_prefs.tts_text));
        read_str_key(h, "ed_file",   s_prefs.editor_file,  sizeof(s_prefs.editor_file));
        read_str_key(h, "ed_draft",  s_prefs.editor_draft, sizeof(s_prefs.editor_draft));
        read_str_key(h, "py_input",  s_prefs.py_input,     sizeof(s_prefs.py_input));
        read_str_key(h, "ssh_host",  s_prefs.ssh_host,     sizeof(s_prefs.ssh_host));
        read_str_key(h, "ssh_user",  s_prefs.ssh_user,     sizeof(s_prefs.ssh_user));
        read_str_key(h, "ssh_pass",  s_prefs.ssh_pass,     sizeof(s_prefs.ssh_pass));

        for (int i = 0; i < APP_PREFS_REMOTE_HIST_MAX; i++) {
            char k[12];
            snprintf(k, sizeof(k), "rem_h%d", i);
            read_str_key(h, k, s_prefs.remote_hist[i], sizeof(s_prefs.remote_hist[i]));
        }
        for (int i = 0; i < APP_PREFS_PY_HIST_MAX; i++) {
            char k[12];
            snprintf(k, sizeof(k), "py_h%d", i);
            read_str_key(h, k, s_prefs.py_hist[i], sizeof(s_prefs.py_hist[i]));
        }
        for (int i = 0; i < APP_PREFS_SSH_HIST_MAX; i++) {
            char k[12];
            snprintf(k, sizeof(k), "ssh_h%d", i);
            read_str_key(h, k, s_prefs.ssh_hist[i], sizeof(s_prefs.ssh_hist[i]));
        }
        for (int i = 0; i < APP_PREFS_SSH_CMD_HIST_MAX; i++) {
            char k[12];
            snprintf(k, sizeof(k), "ssh_c%d", i);
            read_str_key(h, k, s_prefs.ssh_cmd_hist[i], sizeof(s_prefs.ssh_cmd_hist[i]));
        }

        read_u8_key(h, "ed_font",    &s_prefs.editor_font, 0, 2);
        read_u8_key(h, "lang",       &s_prefs.tts_lang,    0, 2);
        read_u16_key(h, "tts_pitch", &s_prefs.tts_pitch,   80, 220);
        read_u16_key(h, "tts_speed", &s_prefs.tts_speed,   70, 150);

        uint8_t b = 0;
        if (nvs_get_u8(h, "lan_speech", &b) == ESP_OK) s_prefs.lan_speech = (b != 0);
        if (nvs_get_u8(h, "ble_adv", &b) == ESP_OK)    s_prefs.ble_adv = (b != 0);

        read_u8_key(h, "brightness", &s_prefs.brightness, 10, 100);
        read_u8_key(h, "volume",     &s_prefs.volume,     0, 100);
        read_u8_key(h, "mic_gain",   &s_prefs.mic_gain,   0, 42);
        read_u8_key(h, "rotation",   &s_prefs.rotation,   0, 3);
        read_u8_key(h, "kbd_layout", &s_prefs.kbd_layout, 0, 1);
        read_u8_key(h, "rem_codec",  &s_prefs.remote_codec, 0, 1);
        read_u8_key(h, "active_tab", &s_prefs.active_tab, 0, 7);

        nvs_close(h);
        ESP_LOGI(TAG, "Restored form & connection memory (remote=%s, ssid=%s, file=%s, tab=%u)",
                 s_prefs.remote_host, s_prefs.wifi_ssid, s_prefs.editor_file, s_prefs.active_tab);
    } else {
        ESP_LOGI(TAG, "No saved ui_mem yet; using defaults");
    }

    s_committed = s_prefs;
    s_loaded = true;
    s_dirty = false;
    return ESP_OK;
}

app_prefs_t *app_prefs_get(void)
{
    if (!s_loaded) {
        app_prefs_load();
    }
    return &s_prefs;
}

void app_prefs_mark_dirty(void)
{
    s_dirty = true;
    s_last_dirty_us = esp_timer_get_time();
}

static bool write_str_if_changed(nvs_handle_t h, const char *key, const char *cur, const char *prev)
{
    if (strcmp(cur, prev) != 0) {
        if (nvs_set_str(h, key, cur) == ESP_OK) {
            return true;
        }
    }
    return false;
}

static bool write_u8_if_changed(nvs_handle_t h, const char *key, uint8_t cur, uint8_t prev)
{
    if (cur != prev) {
        if (nvs_set_u8(h, key, cur) == ESP_OK) {
            return true;
        }
    }
    return false;
}

static bool write_u16_if_changed(nvs_handle_t h, const char *key, uint16_t cur, uint16_t prev)
{
    if (cur != prev) {
        if (nvs_set_u16(h, key, cur) == ESP_OK) {
            return true;
        }
    }
    return false;
}

esp_err_t app_prefs_save(void)
{
    if (!s_loaded) {
        return ESP_ERR_INVALID_STATE;
    }

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(PREFS_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(%s) failed: %s", PREFS_NVS_NS, esp_err_to_name(err));
        return err;
    }

    bool changed = false;
    changed |= write_str_if_changed(h, "remote_ep", s_prefs.remote_host,  s_committed.remote_host);
    changed |= write_str_if_changed(h, "speech_ep", s_prefs.speech_host,  s_committed.speech_host);
    changed |= write_str_if_changed(h, "wifi_ssid", s_prefs.wifi_ssid,    s_committed.wifi_ssid);
    changed |= write_str_if_changed(h, "wifi_pass", s_prefs.wifi_pass,    s_committed.wifi_pass);
    changed |= write_str_if_changed(h, "tts_text",  s_prefs.tts_text,     s_committed.tts_text);
    changed |= write_str_if_changed(h, "ed_file",   s_prefs.editor_file,  s_committed.editor_file);
    changed |= write_str_if_changed(h, "ed_draft",  s_prefs.editor_draft, s_committed.editor_draft);
    changed |= write_str_if_changed(h, "py_input",  s_prefs.py_input,     s_committed.py_input);
    changed |= write_str_if_changed(h, "ssh_host",  s_prefs.ssh_host,     s_committed.ssh_host);
    changed |= write_str_if_changed(h, "ssh_user",  s_prefs.ssh_user,     s_committed.ssh_user);
    changed |= write_str_if_changed(h, "ssh_pass",  s_prefs.ssh_pass,     s_committed.ssh_pass);

    for (int i = 0; i < APP_PREFS_REMOTE_HIST_MAX; i++) {
        char k[12];
        snprintf(k, sizeof(k), "rem_h%d", i);
        changed |= write_str_if_changed(h, k, s_prefs.remote_hist[i], s_committed.remote_hist[i]);
    }
    for (int i = 0; i < APP_PREFS_PY_HIST_MAX; i++) {
        char k[12];
        snprintf(k, sizeof(k), "py_h%d", i);
        changed |= write_str_if_changed(h, k, s_prefs.py_hist[i], s_committed.py_hist[i]);
    }
    for (int i = 0; i < APP_PREFS_SSH_HIST_MAX; i++) {
        char k[12];
        snprintf(k, sizeof(k), "ssh_h%d", i);
        changed |= write_str_if_changed(h, k, s_prefs.ssh_hist[i], s_committed.ssh_hist[i]);
    }
    for (int i = 0; i < APP_PREFS_SSH_CMD_HIST_MAX; i++) {
        char k[12];
        snprintf(k, sizeof(k), "ssh_c%d", i);
        changed |= write_str_if_changed(h, k, s_prefs.ssh_cmd_hist[i], s_committed.ssh_cmd_hist[i]);
    }

    changed |= write_u8_if_changed(h, "ed_font",    s_prefs.editor_font,          s_committed.editor_font);
    changed |= write_u8_if_changed(h, "lang",       s_prefs.tts_lang,             s_committed.tts_lang);
    changed |= write_u16_if_changed(h, "tts_pitch", s_prefs.tts_pitch,            s_committed.tts_pitch);
    changed |= write_u16_if_changed(h, "tts_speed", s_prefs.tts_speed,            s_committed.tts_speed);
    changed |= write_u8_if_changed(h, "lan_speech", s_prefs.lan_speech ? 1 : 0,   s_committed.lan_speech ? 1 : 0);
    changed |= write_u8_if_changed(h, "ble_adv",    s_prefs.ble_adv ? 1 : 0,      s_committed.ble_adv ? 1 : 0);
    changed |= write_u8_if_changed(h, "brightness", s_prefs.brightness,           s_committed.brightness);
    changed |= write_u8_if_changed(h, "volume",     s_prefs.volume,               s_committed.volume);
    changed |= write_u8_if_changed(h, "mic_gain",   s_prefs.mic_gain,             s_committed.mic_gain);
    changed |= write_u8_if_changed(h, "rotation",   s_prefs.rotation,             s_committed.rotation);
    changed |= write_u8_if_changed(h, "kbd_layout", s_prefs.kbd_layout,           s_committed.kbd_layout);
    changed |= write_u8_if_changed(h, "rem_codec",  s_prefs.remote_codec,         s_committed.remote_codec);
    changed |= write_u8_if_changed(h, "active_tab", s_prefs.active_tab,           s_committed.active_tab);

    if (changed) {
        err = nvs_commit(h);
        if (err == ESP_OK) {
            s_committed = s_prefs;
            ESP_LOGD(TAG, "Committed updated form & connection memory to NVS");
        }
    }
    nvs_close(h);
    s_dirty = false;
    return err;
}

void app_prefs_flush_if_dirty(uint32_t debounce_ms)
{
    if (!s_dirty) {
        return;
    }
    int64_t elapsed_ms = (esp_timer_get_time() - s_last_dirty_us) / 1000LL;
    if (elapsed_ms >= (int64_t)debounce_ms) {
        (void)app_prefs_save();
    }
}

void app_prefs_add_remote_history(const char *endpoint)
{
    if (!endpoint || endpoint[0] == '\0') {
        return;
    }
    app_prefs_t *p = app_prefs_get();
    strlcpy(p->remote_host, endpoint, sizeof(p->remote_host));

    int existing = -1;
    for (int i = 0; i < APP_PREFS_REMOTE_HIST_MAX; i++) {
        if (strcmp(p->remote_hist[i], endpoint) == 0) {
            existing = i;
            break;
        }
    }
    int shift_from = (existing >= 0) ? existing : (APP_PREFS_REMOTE_HIST_MAX - 1);
    for (int i = shift_from; i > 0; i--) {
        strlcpy(p->remote_hist[i], p->remote_hist[i - 1], sizeof(p->remote_hist[i]));
    }
    strlcpy(p->remote_hist[0], endpoint, sizeof(p->remote_hist[0]));
    (void)app_prefs_save();
}

void app_prefs_add_py_history(const char *cmd)
{
    if (!cmd || cmd[0] == '\0') {
        return;
    }
    app_prefs_t *p = app_prefs_get();
    strlcpy(p->py_input, cmd, sizeof(p->py_input));

    int existing = -1;
    for (int i = 0; i < APP_PREFS_PY_HIST_MAX; i++) {
        if (strcmp(p->py_hist[i], cmd) == 0) {
            existing = i;
            break;
        }
    }
    int shift_from = (existing >= 0) ? existing : (APP_PREFS_PY_HIST_MAX - 1);
    for (int i = shift_from; i > 0; i--) {
        strlcpy(p->py_hist[i], p->py_hist[i - 1], sizeof(p->py_hist[i]));
    }
    strlcpy(p->py_hist[0], cmd, sizeof(p->py_hist[0]));
    (void)app_prefs_save();
}

void app_prefs_add_ssh_history(const char *endpoint)
{
    if (!endpoint || endpoint[0] == '\0') {
        return;
    }
    app_prefs_t *p = app_prefs_get();
    int existing = -1;
    for (int i = 0; i < APP_PREFS_SSH_HIST_MAX; i++) {
        if (strcmp(p->ssh_hist[i], endpoint) == 0) {
            existing = i;
            break;
        }
    }
    int shift_from = (existing >= 0) ? existing : (APP_PREFS_SSH_HIST_MAX - 1);
    for (int i = shift_from; i > 0; i--) {
        strlcpy(p->ssh_hist[i], p->ssh_hist[i - 1], sizeof(p->ssh_hist[i]));
    }
    strlcpy(p->ssh_hist[0], endpoint, sizeof(p->ssh_hist[0]));
    (void)app_prefs_save();
}

void app_prefs_add_ssh_cmd_history(const char *cmd)
{
    if (!cmd || cmd[0] == '\0') {
        return;
    }
    app_prefs_t *p = app_prefs_get();
    int existing = -1;
    for (int i = 0; i < APP_PREFS_SSH_CMD_HIST_MAX; i++) {
        if (strcmp(p->ssh_cmd_hist[i], cmd) == 0) {
            existing = i;
            break;
        }
    }
    int shift_from = (existing >= 0) ? existing : (APP_PREFS_SSH_CMD_HIST_MAX - 1);
    for (int i = shift_from; i > 0; i--) {
        strlcpy(p->ssh_cmd_hist[i], p->ssh_cmd_hist[i - 1], sizeof(p->ssh_cmd_hist[i]));
    }
    strlcpy(p->ssh_cmd_hist[0], cmd, sizeof(p->ssh_cmd_hist[0]));
    (void)app_prefs_save();
}
