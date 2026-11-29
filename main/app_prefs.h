#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_PREFS_REMOTE_HIST_MAX   4
#define APP_PREFS_PY_HIST_MAX       6
#define APP_PREFS_SSH_HIST_MAX      4
#define APP_PREFS_SSH_CMD_HIST_MAX  6

typedef struct {
    /* Last typed / connected form text */
    char remote_host[80];
    char remote_hist[APP_PREFS_REMOTE_HIST_MAX][80];
    char speech_host[80];
    char wifi_ssid[64];
    char wifi_pass[64];
    char tts_text[256];

    /* Notes / formatted text editor memory */
    char editor_file[64];
    char editor_draft[512];
    uint8_t editor_font;    /* 0=14px, 1=18px, 2=24px */

    /* Python REPL memory & command history */
    char py_input[256];
    char py_hist[APP_PREFS_PY_HIST_MAX][128];

    /* SSH Terminal connection & command history */
    char ssh_host[80];
    char ssh_user[48];
    char ssh_pass[64];
    char ssh_hist[APP_PREFS_SSH_HIST_MAX][96];
    char ssh_cmd_hist[APP_PREFS_SSH_CMD_HIST_MAX][128];

    /* Last UI / peripheral settings */
    uint8_t tts_lang;       /* 0=gsw, 1=de, 2=en */
    uint16_t tts_pitch;     /* 80..220 Hz */
    uint16_t tts_speed;     /* 70..150 % */
    bool lan_speech;
    bool ble_adv;
    uint8_t brightness;     /* 10..100 % */
    uint8_t volume;         /* 0..100 % */
    uint8_t mic_gain;       /* 0..42 dB */
    uint8_t rotation;       /* 0..3 (lv_display_rotation_t) */
    uint8_t kbd_layout;     /* 0=CH-DE, 1=US */
    uint8_t remote_codec;   /* 0=HW JPEG Dirty-Tiles, 1=H.264 Baseline (SW) */
    uint8_t active_tab;     /* 0..7 */
} app_prefs_t;

/** Load saved preferences and form text from NVS (falling back to Kconfig defaults). */
esp_err_t app_prefs_load(void);

/** Access mutable in-memory preferences struct (call app_prefs_mark_dirty / app_prefs_save after edits). */
app_prefs_t *app_prefs_get(void);

/** Mark preferences dirty so app_prefs_flush_if_dirty() will commit only changed keys. */
void app_prefs_mark_dirty(void);

/** Commit only changed keys to NVS immediately. */
esp_err_t app_prefs_save(void);

/** Flush pending changes if dirty and at least debounce_ms have elapsed since last edit. */
void app_prefs_flush_if_dirty(uint32_t debounce_ms);

/** Insert a Remote Desktop host:port into the MRU recent-connections history (deduplicated) and save. */
void app_prefs_add_remote_history(const char *endpoint);

/** Insert a Python command into the MRU command history (deduplicated) and save. */
void app_prefs_add_py_history(const char *cmd);

/** Insert an SSH endpoint (user@host:port) into MRU history and save. */
void app_prefs_add_ssh_history(const char *endpoint);

/** Insert an SSH terminal command into MRU history and save. */
void app_prefs_add_ssh_cmd_history(const char *cmd);

#ifdef __cplusplus
}
#endif
