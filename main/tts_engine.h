#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TTS_LANG_GSW = 0, /* Swiss German (Schwiizerdütsch) */
    TTS_LANG_DE  = 1, /* Standard German (Deutsch) */
    TTS_LANG_EN  = 2, /* English */
    TTS_LANG_COUNT
} tts_lang_t;

typedef struct {
    char filename[64];
    char full_path[128];
    char lang[8];
    char name[32];
    uint32_t sample_rate;
    uint32_t file_size_kb;
    uint32_t unit_count;
    bool loaded_from_sd;
    bool is_flite;
} tts_model_info_t;

typedef struct {
    tts_lang_t lang;
    uint16_t pitch_hz;    /* 70 .. 260 Hz */
    uint16_t speed_pct;   /* 60 .. 170 % */
    bool use_flite;       /* CMU Flite offline TTS (built-in cmu_us_kal + SD .flitevox) */
    bool use_lan_bridge;  /* Optional LAN neural TTS server */
    char lan_host[64];
    uint16_t lan_port;
} tts_config_t;

/* Binary SD-card model format ("P4TT" v1) loaded into PSRAM */
#define TTS_MODEL_MAGIC "P4TT"
#define TTS_MODEL_VERSION 1

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint16_t version;
    uint16_t flags;
    char     lang[8];
    char     name[32];
    uint32_t sample_rate;
    uint16_t default_pitch_hz;
    uint16_t default_speed_pct;
    uint16_t phoneme_count;
    uint16_t rule_count;
    uint32_t lexicon_count;
    uint32_t unit_count;
    uint32_t pcm_pool_bytes;
} tts_model_header_t;

typedef struct __attribute__((packed)) {
    uint8_t  id;
    uint8_t  voiced;       /* 0=unvoiced, 1=voiced, 2=mixed */
    uint8_t  is_stop;      /* 1=plosive burst */
    uint8_t  duration_ms;
    uint16_t f1;
    uint16_t bw1;
    uint16_t f2;
    uint16_t bw2;
    uint16_t f3;
    uint16_t bw3;
    uint16_t f4;
    uint16_t bw4;
    uint16_t noise_freq;   /* center freq for fricative/burst noise */
    uint16_t noise_bw;
    uint8_t  voice_amp;    /* 0..100 */
    uint8_t  noise_amp;    /* 0..100 */
} tts_phoneme_def_t;

typedef struct __attribute__((packed)) {
    char    grapheme[12];  /* UTF-8 lowercase match */
    uint8_t phoneme_len;
    uint8_t phonemes[11];
} tts_g2p_rule_t;

typedef struct __attribute__((packed)) {
    char    word[32];      /* UTF-8 lowercase exact word */
    uint8_t phoneme_len;
    uint8_t phonemes[23];
} tts_lex_entry_t;

typedef struct __attribute__((packed)) {
    char     key[24];      /* word or "p:<id>" diphone/phoneme PCM key */
    uint32_t offset_bytes; /* offset into pcm_pool (int16 samples) */
    uint32_t byte_len;
} tts_pcm_unit_t;

esp_err_t tts_engine_init(void);

// Scans /sdcard/models/tts/ for *.flitevox and *.p4tts and populates list
size_t tts_engine_scan_sd_models(tts_model_info_t *out_list, size_t max_items);

/* Loads a .flitevox or .p4tts model file from SD card into PSRAM; falls back to built-in if unavailable */
esp_err_t tts_engine_load_model_file(const char *path);

/* Switches active language and auto-loads /sdcard/models/tts/<lang>.p4tts if present */
esp_err_t tts_engine_set_language(tts_lang_t lang);
tts_lang_t tts_engine_get_language(void);
const char *tts_lang_to_code(tts_lang_t lang);
const char *tts_lang_to_label(tts_lang_t lang);

void tts_engine_get_active_model(tts_model_info_t *out_info);
void tts_engine_get_config(tts_config_t *out_cfg);
void tts_engine_set_config(const tts_config_t *cfg);

/* Blocking speak call (call from a FreeRTOS worker task, not LVGL thread) */
esp_err_t tts_engine_speak(const char *utf8_text);
void tts_engine_stop(void);
bool tts_engine_is_busy(void);

#ifdef __cplusplus
}
#endif
