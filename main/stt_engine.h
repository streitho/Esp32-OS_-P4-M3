#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "tts_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

#define STT_MODEL_MAGIC   "P4ST"
#define STT_MODEL_VERSION 1
#define STT_MFCC_DIM      13
#define STT_MAX_FRAMES    300  /* ~3.0 seconds per offline acoustic template */

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint16_t version;
    uint16_t mfcc_dim;
    char     lang[8];
    char     name[32];
    uint32_t sample_rate;
    uint32_t template_count;
} stt_model_header_t;

typedef struct __attribute__((packed)) {
    char     phrase[64];
    uint16_t num_frames;
    uint16_t reserved;
} stt_template_hdr_t;

typedef struct {
    char filename[64];
    char full_path[128];
    char lang[8];
    char name[32];
    uint32_t template_count;
    uint32_t file_size_kb;
    bool loaded_from_sd;
} stt_model_info_t;

typedef struct {
    char text[256];
    float confidence;      /* 0.0 .. 1.0 */
    uint32_t duration_ms;
    bool from_lan_whisper;
} stt_result_t;

typedef struct {
    tts_lang_t lang;
    bool use_lan_bridge;
    char lan_host[64];
    uint16_t lan_port;
    bool save_last_wav;
} stt_config_t;

typedef void (*stt_level_cb_t)(float rms_level, bool speech_detected, const char *status_msg);

esp_err_t stt_engine_init(void);

size_t stt_engine_scan_sd_models(stt_model_info_t *out_list, size_t max_items);
esp_err_t stt_engine_load_model_file(const char *path);
esp_err_t stt_engine_set_language(tts_lang_t lang);
void stt_engine_get_active_model(stt_model_info_t *out_info);

void stt_engine_get_config(stt_config_t *out_cfg);
void stt_engine_set_config(const stt_config_t *cfg);

/* Blocking listen + recognize (call from a FreeRTOS worker task) */
esp_err_t stt_engine_listen_and_recognize(uint32_t max_record_ms,
                                          stt_level_cb_t level_cb,
                                          stt_result_t *out_result);

/* Records a spoken phrase and saves its MFCC template into /sdcard/models/stt/<lang>.p4stt */
esp_err_t stt_engine_enroll_phrase(const char *phrase_utf8,
                                   uint32_t max_record_ms,
                                   stt_level_cb_t level_cb);

void stt_engine_stop(void);
bool stt_engine_is_busy(void);

#ifdef __cplusplus
}
#endif
