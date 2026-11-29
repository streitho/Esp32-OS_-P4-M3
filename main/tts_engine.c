#include "tts_engine.h"
#include "board_audio.h"
#include "board_pins.h"
#include "board_wifi.h"
#include "flite_esp.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

static const char *TAG = "tts_engine";

#define TTS_TWO_PI 6.28318530718f
#define TTS_MAX_PHONEMES_SEQ 512

/* ============================================================================
 * Phoneme IDs (shared between built-in engine & .p4tts SD-card voice models)
 * ============================================================================ */
enum {
    PH_SIL = 0,
    PH_PAUSE_SHORT = 1,
    PH_PAUSE_LONG  = 2,
    /* Vowels (including Swiss German & German umlauts / diphthongs) */
    PH_A   = 3,   /* a  (Vater / ha) */
    PH_AA  = 4,   /* a: (long a) */
    PH_AE  = 5,   /* ä  (Chäschtli / cat) */
    PH_E   = 6,   /* e  (Bett / bed) */
    PH_EE  = 7,   /* e: (See) */
    PH_SCHWA = 8, /* ə  (bitte / Grüezi) */
    PH_I   = 9,   /* ɪ  (mit / bit) */
    PH_II  = 10,  /* i: (wie / see) */
    PH_O   = 11,  /* ɔ  (offen / hot) */
    PH_OO  = 12,  /* o: (so / go) */
    PH_OE  = 13,  /* ø  (schön / schöni) */
    PH_U   = 14,  /* ʊ  (und / put) */
    PH_UU  = 15,  /* u: (gut / boot) */
    PH_UE  = 16,  /* y  (Grüezi / über) */
    /* Consonants: Nasals & Liquids */
    PH_M   = 17,
    PH_N   = 18,
    PH_NG  = 19,  /* ŋ (sing / lang) */
    PH_L   = 20,
    PH_R   = 21,  /* alveolar/uvular r */
    PH_J   = 22,  /* j / y (ja / yes) */
    PH_W   = 23,  /* English w */
    /* Consonants: Fricatives */
    PH_F   = 24,
    PH_V   = 25,
    PH_S   = 26,
    PH_Z   = 27,
    PH_SH  = 28,  /* ʃ (sch / sh) */
    PH_CH_VEL = 29, /* x (Swiss German hard ch / German ach-Laut) */
    PH_CH_PAL = 30, /* ç (German ich-Laut) */
    PH_H   = 31,
    PH_TH  = 32,  /* θ (English think) */
    PH_DH  = 33,  /* ð (English this) */
    /* Consonants: Stops */
    PH_P   = 34,
    PH_B   = 35,
    PH_T   = 36,
    PH_D   = 37,
    PH_K   = 38,
    PH_G   = 39,
    PH_COUNT = 40
};

/* Default 4-Formant Klatt Phoneme Inventory (16 kHz tuned) */
static const tts_phoneme_def_t s_builtin_phonemes[PH_COUNT] = {
    /* id, voiced, stop, dur,   f1, bw1,   f2, bw2,   f3, bw3,   f4, bw4,  nf,   nbw, vamp, namp */
    {PH_SIL,         0, 0,  40,   0,  80,    0, 100,    0, 120,    0, 200,    0,  400,  0,  0},
    {PH_PAUSE_SHORT, 0, 0, 110,   0,  80,    0, 100,    0, 120,    0, 200,    0,  400,  0,  0},
    {PH_PAUSE_LONG,  0, 0, 240,   0,  80,    0, 100,    0, 120,    0, 200,    0,  400,  0,  0},

    /* Vowels */
    {PH_A,           1, 0,  95, 730,  85, 1180, 110, 2500, 160, 3500, 250,    0,  400, 95,  0},
    {PH_AA,          1, 0, 145, 720,  80, 1140, 105, 2520, 150, 3500, 250,    0,  400, 95,  0},
    {PH_AE,          1, 0, 110, 660,  85, 1740, 120, 2480, 160, 3500, 250,    0,  400, 94,  0},
    {PH_E,           1, 0,  90, 530,  75, 1840, 115, 2520, 150, 3500, 250,    0,  400, 93,  0},
    {PH_EE,          1, 0, 140, 410,  70, 2080, 110, 2650, 150, 3550, 250,    0,  400, 93,  0},
    {PH_SCHWA,       1, 0,  65, 500,  90, 1500, 120, 2480, 160, 3450, 250,    0,  400, 82,  0},
    {PH_I,           1, 0,  85, 390,  70, 1990, 115, 2550, 155, 3550, 250,    0,  400, 92,  0},
    {PH_II,          1, 0, 135, 280,  65, 2290, 110, 3010, 160, 3650, 250,    0,  400, 92,  0},
    {PH_O,           1, 0,  95, 570,  80,  890, 100, 2450, 155, 3450, 250,    0,  400, 94,  0},
    {PH_OO,          1, 0, 140, 430,  75,  780,  95, 2420, 155, 3400, 250,    0,  400, 94,  0},
    {PH_OE,          1, 0, 115, 420,  75, 1580, 110, 2320, 155, 3400, 250,    0,  400, 92,  0},
    {PH_U,           1, 0,  90, 420,  75, 1020, 105, 2320, 155, 3400, 250,    0,  400, 92,  0},
    {PH_UU,          1, 0, 140, 310,  70,  840,  95, 2260, 150, 3350, 250,    0,  400, 92,  0},
    {PH_UE,          1, 0, 120, 290,  65, 1820, 110, 2280, 150, 3450, 250,    0,  400, 92,  0},

    /* Nasals & Liquids */
    {PH_M,           1, 0,  75, 280,  90, 1100, 160, 2200, 200, 3300, 260,    0,  400, 68,  0},
    {PH_N,           1, 0,  70, 290,  90, 1550, 160, 2500, 200, 3400, 260,    0,  400, 68,  0},
    {PH_NG,          1, 0,  80, 280,  95, 1950, 180, 2600, 220, 3400, 260,    0,  400, 66,  0},
    {PH_L,           1, 0,  70, 360,  85, 1380, 120, 2650, 170, 3500, 250,    0,  400, 82,  0},
    {PH_R,           1, 0,  65, 450,  95, 1320, 135, 1780, 170, 3350, 250, 1600,  700, 76, 12},
    {PH_J,           1, 0,  65, 290,  70, 2200, 115, 2950, 160, 3600, 250,    0,  400, 84,  0},
    {PH_W,           1, 0,  65, 320,  75,  760, 100, 2250, 160, 3350, 250,    0,  400, 84,  0},

    /* Fricatives (including Swiss German hard uvular/velar /x/) */
    {PH_F,           0, 0,  85, 400, 150, 1200, 200, 2400, 250, 3500, 300, 4200, 1600,  0, 52},
    {PH_V,           2, 0,  75, 340, 120, 1250, 180, 2400, 220, 3500, 260, 3600, 1400, 58, 30},
    {PH_S,           0, 0,  95, 350, 150, 1600, 200, 2700, 250, 3600, 300, 5600, 1300,  0, 62},
    {PH_Z,           2, 0,  80, 320, 110, 1600, 170, 2650, 210, 3600, 260, 5000, 1300, 56, 36},
    {PH_SH,          0, 0, 105, 350, 150, 1900, 200, 2600, 220, 3500, 280, 2750,  950,  0, 66},
    {PH_CH_VEL,      0, 0, 115, 480, 160, 1250, 200, 2350, 250, 3400, 300, 1650,  750,  0, 74},
    {PH_CH_PAL,      0, 0,  95, 350, 150, 2150, 200, 2900, 240, 3600, 300, 3300, 1050,  0, 58},
    {PH_H,           0, 0,  65, 500, 150, 1500, 200, 2500, 250, 3500, 300, 1900, 1400,  0, 44},
    {PH_TH,          0, 0,  85, 380, 150, 1450, 200, 2550, 250, 3500, 300, 4800, 1800,  0, 42},
    {PH_DH,          2, 0,  70, 340, 120, 1450, 180, 2550, 220, 3500, 260, 4000, 1600, 58, 24},

    /* Stops / Plosives */
    {PH_P,           0, 1,  65, 300, 150, 1000, 200, 2200, 250, 3300, 300, 1200,  900,  0, 58},
    {PH_B,           2, 1,  60, 250, 110, 1000, 180, 2200, 220, 3300, 260, 1100,  800, 52, 26},
    {PH_T,           0, 1,  65, 320, 150, 1750, 200, 2650, 250, 3500, 300, 3800, 1200,  0, 62},
    {PH_D,           2, 1,  60, 280, 110, 1700, 180, 2600, 220, 3500, 260, 3200, 1000, 54, 28},
    {PH_K,           0, 1,  70, 320, 150, 1400, 200, 2400, 250, 3400, 300, 2100,  950,  0, 64},
    {PH_G,           2, 1,  60, 280, 110, 1450, 180, 2400, 220, 3400, 260, 1900,  850, 54, 28},
};

/* ============================================================================
 * Built-in Lexicons (Swiss German, German, English) for instant out-of-box TTS
 * ============================================================================ */
static const tts_lex_entry_t s_lex_gsw[] = {
    {"gr\xc3\xbc" "ezi", 7, {PH_G, PH_R, PH_UE, PH_SCHWA, PH_T, PH_S, PH_I}},
    {"gruezi",        7, {PH_G, PH_R, PH_UE, PH_SCHWA, PH_T, PH_S, PH_I}},
    {"gr\xc3\xbc" "essech", 7, {PH_G, PH_R, PH_UE, PH_SCHWA, PH_S, PH_SCHWA, PH_CH_VEL}},
    {"hoi",           3, {PH_H, PH_O, PH_I}},
    {"sali",          4, {PH_S, PH_A, PH_L, PH_I}},
    {"sal\xc3\xbc",   4, {PH_S, PH_A, PH_L, PH_UE}},
    {"merci",         5, {PH_M, PH_E, PH_R, PH_S, PH_I}},
    {"vilmal",        6, {PH_F, PH_I, PH_L, PH_M, PH_A, PH_L}},
    {"mitenand",      8, {PH_M, PH_I, PH_T, PH_SCHWA, PH_N, PH_A, PH_N, PH_D}},
    {"z\xc3\xa4me",   5, {PH_T, PH_S, PH_AE, PH_M, PH_SCHWA}},
    {"chuchich\xc3\xa4schtli", 11, {PH_CH_VEL, PH_U, PH_CH_VEL, PH_I, PH_CH_VEL, PH_AE, PH_SH, PH_T, PH_L, PH_I, PH_SIL}},
    {"schwiizerd\xc3\xbctsch", 11, {PH_SH, PH_V, PH_II, PH_T, PH_S, PH_SCHWA, PH_R, PH_D, PH_UE, PH_T, PH_SH}},
    {"z\xc3\xbcri",   5, {PH_T, PH_S, PH_UE, PH_R, PH_I}},
    {"b\xc3\xa4rn",   4, {PH_B, PH_AE, PH_R, PH_N}},
    {"guete",         5, {PH_G, PH_U, PH_SCHWA, PH_T, PH_SCHWA}},
    {"morge",         5, {PH_M, PH_O, PH_R, PH_G, PH_SCHWA}},
    {"abig",          4, {PH_AA, PH_B, PH_I, PH_G}},
    {"widerluege",   10, {PH_V, PH_I, PH_D, PH_SCHWA, PH_R, PH_L, PH_U, PH_SCHWA, PH_G, PH_SCHWA}},
    {"gahts",         5, {PH_G, PH_AA, PH_T, PH_S, PH_SIL}},
    {"isch",          2, {PH_I, PH_SH}},
    {"n\xc3\xb6" "d",    3, {PH_N, PH_OE, PH_D}},
    {"n\xc3\xbct",    3, {PH_N, PH_UE, PH_T}},
    {"chli",          4, {PH_CH_VEL, PH_L, PH_II, PH_SIL}},
    {"esp32",         8, {PH_EE, PH_E, PH_S, PH_P, PH_EE, PH_D, PH_R, PH_UE}},
};

static const tts_lex_entry_t s_lex_de[] = {
    {"hallo",         4, {PH_H, PH_A, PH_L, PH_OO}},
    {"welt",          4, {PH_V, PH_E, PH_L, PH_T}},
    {"guten",         5, {PH_G, PH_UU, PH_T, PH_SCHWA, PH_N}},
    {"morgen",        6, {PH_M, PH_O, PH_R, PH_G, PH_SCHWA, PH_N}},
    {"danke",         5, {PH_D, PH_A, PH_NG, PH_K, PH_SCHWA}},
    {"bitte",         4, {PH_B, PH_I, PH_T, PH_SCHWA}},
    {"deutsch",       5, {PH_D, PH_O, PH_I, PH_T, PH_SH}},
    {"sprache",       6, {PH_SH, PH_P, PH_R, PH_AA, PH_CH_VEL, PH_SCHWA}},
    {"ich",           2, {PH_I, PH_CH_PAL}},
    {"nicht",         4, {PH_N, PH_I, PH_CH_PAL, PH_T}},
    {"tsch\xc3\xbcss", 4, {PH_T, PH_SH, PH_UE, PH_S}},
    {"wie",           2, {PH_V, PH_II}},
    {"geht",          3, {PH_G, PH_EE, PH_T}},
    {"es",            2, {PH_E, PH_S}},
    {"dir",           3, {PH_D, PH_II, PH_R}},
    {"bereit",        6, {PH_B, PH_SCHWA, PH_R, PH_A, PH_I, PH_T}},
};

static const tts_lex_entry_t s_lex_en[] = {
    {"hello",         4, {PH_H, PH_E, PH_L, PH_OO}},
    {"world",         5, {PH_W, PH_OE, PH_R, PH_L, PH_D}},
    {"the",           2, {PH_DH, PH_SCHWA}},
    {"this",          3, {PH_DH, PH_I, PH_S}},
    {"that",          3, {PH_DH, PH_AE, PH_T}},
    {"you",           2, {PH_J, PH_UU}},
    {"are",           2, {PH_AA, PH_R}},
    {"is",            2, {PH_I, PH_Z}},
    {"ready",         4, {PH_R, PH_E, PH_D, PH_II}},
    {"speech",        5, {PH_S, PH_P, PH_II, PH_T, PH_SH}},
    {"voice",         4, {PH_V, PH_O, PH_I, PH_S}},
    {"swiss",         4, {PH_S, PH_W, PH_I, PH_S}},
    {"german",        6, {PH_D, PH_SH, PH_OE, PH_R, PH_M, PH_N}},
    {"english",       6, {PH_I, PH_NG, PH_G, PH_L, PH_I, PH_SH}},
    {"thank",         4, {PH_TH, PH_AE, PH_NG, PH_K}},
    {"camera",        6, {PH_K, PH_AE, PH_M, PH_SCHWA, PH_R, PH_A}},
    {"system",        6, {PH_S, PH_I, PH_S, PH_T, PH_SCHWA, PH_M}},
    {"offline",       6, {PH_O, PH_F, PH_L, PH_A, PH_I, PH_N}},
    {"model",         5, {PH_M, PH_O, PH_D, PH_SCHWA, PH_L}},
};

/* ============================================================================
 * Loaded SD-Card Model State (allocated in 32 MB PSRAM)
 * ============================================================================ */
typedef struct {
    bool loaded_from_sd;
    char full_path[128];
    char filename[64];
    tts_model_header_t hdr;
    tts_phoneme_def_t *phonemes;
    tts_g2p_rule_t *rules;
    tts_lex_entry_t *lexicon;
    tts_pcm_unit_t *units;
    int16_t *pcm_pool;
    uint32_t file_size_kb;
} tts_loaded_model_t;

static tts_loaded_model_t s_model = {0};

/* CMU Flite state (all heap allocations routed to 32 MB PSRAM via cst_alloc_esp.c) */
static cst_voice *s_flite_builtin = NULL;
static cst_voice *s_flite_sd = NULL;
static char s_flite_sd_path[128] = {0};
static char s_flite_sd_filename[64] = {0};
static char s_flite_sd_name[32] = {0};
static char s_flite_sd_lang[8] = {0};
static uint32_t s_flite_sd_size_kb = 0;

static tts_config_t s_cfg = {
    .lang = TTS_LANG_GSW,
    .pitch_hz = 128,
    .speed_pct = 100,
    .use_flite = true,
    .use_lan_bridge = false,
    .lan_host = CONFIG_STARTER_SPEECH_HOST,
    .lan_port = CONFIG_STARTER_SPEECH_PORT,
};
static SemaphoreHandle_t s_tts_mutex = NULL;
static volatile bool s_busy = false;
static volatile bool s_abort = false;

static int flite_audio_stream_cb(const cst_wave *w, int start, int size,
                                 int last, cst_audio_streaming_info *asi)
{
    (void)last;
    (void)asi;
    if (s_abort) {
        return CST_AUDIO_STREAM_STOP;
    }
    if (w && w->samples && size > 0) {
        uint32_t sr = (w->sample_rate > 0) ? (uint32_t)w->sample_rate : 8000U;
        if (board_audio_play_pcm_mono(&w->samples[start], (size_t)size, sr) != ESP_OK || s_abort) {
            return CST_AUDIO_STREAM_STOP;
        }
    }
    return s_abort ? CST_AUDIO_STREAM_STOP : CST_AUDIO_STREAM_CONT;
}

static void flite_attach_streaming(cst_voice *v)
{
    if (!v) return;
    cst_audio_streaming_info *asi = new_audio_streaming_info();
    if (!asi) return;
    asi->min_buffsize = 1024;
    asi->asc = flite_audio_stream_cb;
    asi->userdata = NULL;
    feat_set(v->features, "streaming_info", audio_streaming_info_val(asi));
}

static void ensure_flite_initialized(void)
{
    flite_esp_init();
    if (!s_flite_builtin) {
        s_flite_builtin = register_cmu_us_kal(NULL);
        if (s_flite_builtin) {
            flite_attach_streaming(s_flite_builtin);
            ESP_LOGI(TAG, "CMU Flite built-in voice 'cmu_us_kal' ready");
        }
    }
}

static void free_flite_sd_voice(void)
{
    if (s_flite_sd) {
        delete_voice(s_flite_sd);
        s_flite_sd = NULL;
    }
    s_flite_sd_path[0] = '\0';
    s_flite_sd_filename[0] = '\0';
    s_flite_sd_name[0] = '\0';
    s_flite_sd_lang[0] = '\0';
    s_flite_sd_size_kb = 0;
}

static void free_loaded_model(void)
{
    if (s_model.phonemes) { heap_caps_free(s_model.phonemes); s_model.phonemes = NULL; }
    if (s_model.rules)    { heap_caps_free(s_model.rules);    s_model.rules = NULL; }
    if (s_model.lexicon)  { heap_caps_free(s_model.lexicon);  s_model.lexicon = NULL; }
    if (s_model.units)    { heap_caps_free(s_model.units);    s_model.units = NULL; }
    if (s_model.pcm_pool) { heap_caps_free(s_model.pcm_pool); s_model.pcm_pool = NULL; }
    memset(&s_model, 0, sizeof(s_model));
}

const char *tts_lang_to_code(tts_lang_t lang)
{
    switch (lang) {
        case TTS_LANG_GSW: return "gsw";
        case TTS_LANG_DE:  return "de";
        case TTS_LANG_EN:  return "en";
        default:           return "gsw";
    }
}

const char *tts_lang_to_label(tts_lang_t lang)
{
    switch (lang) {
        case TTS_LANG_GSW: return "Schwiizerdütsch (gsw)";
        case TTS_LANG_DE:  return "Deutsch (de)";
        case TTS_LANG_EN:  return "English (en)";
        default:           return "Schwiizerdütsch (gsw)";
    }
}

static tts_lang_t code_to_lang(const char *code)
{
    if (!code) return TTS_LANG_GSW;
    if (strncmp(code, "de", 2) == 0 && strcmp(code, "de-ch") != 0 && strcmp(code, "de_CH") != 0) {
        return TTS_LANG_DE;
    }
    if (strncmp(code, "en", 2) == 0) {
        return TTS_LANG_EN;
    }
    return TTS_LANG_GSW;
}

static bool is_flitevox_path(const char *path)
{
    if (!path) return false;
    const char *ext = strrchr(path, '.');
    return ext && strcasecmp(ext, ".flitevox") == 0;
}

static bool has_flitevox_magic(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char hdr[32] = {0};
    size_t n = fread(hdr, 1, 25, f);
    fclose(f);
    return (n >= 20 && strncmp(hdr, "CMU_FLITE_CG_VOXDATA", 20) == 0);
}

static esp_err_t load_flitevox_file(const char *path)
{
    struct stat st = {0};
    uint32_t size_kb = 0;
    if (stat(path, &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    size_kb = (uint32_t)((st.st_size + 1023) / 1024);

    if (!has_flitevox_magic(path)) {
        ESP_LOGW(TAG, "Invalid .flitevox header in %s", path);
        return ESP_ERR_INVALID_ARG;
    }

    if (s_tts_mutex) xSemaphoreTake(s_tts_mutex, portMAX_DELAY);
    ensure_flite_initialized();

    cst_voice * volatile loaded = NULL;
    jmp_buf jb;
    jmp_buf * volatile prev_jmp = cst_errjmp;
    cst_errjmp = &jb;
    if (setjmp(jb) == 0) {
        loaded = flite_voice_load(path);
    } else {
        ESP_LOGE(TAG, "Flite error while loading %s", path);
        loaded = NULL;
    }
    cst_errjmp = prev_jmp;

    if (!loaded) {
        if (s_tts_mutex) xSemaphoreGive(s_tts_mutex);
        return ESP_FAIL;
    }

    free_flite_sd_voice();
    s_flite_sd = loaded;
    flite_attach_streaming(s_flite_sd);
    s_flite_sd_size_kb = size_kb;
    strlcpy(s_flite_sd_path, path, sizeof(s_flite_sd_path));
    const char *slash = strrchr(path, '/');
    strlcpy(s_flite_sd_filename, slash ? (slash + 1) : path, sizeof(s_flite_sd_filename));
    const char *vname = flite_get_param_string(s_flite_sd->features, "name", s_flite_sd_filename);
    snprintf(s_flite_sd_name, sizeof(s_flite_sd_name), "Flite: %.24s", vname ? vname : s_flite_sd_filename);
    const char *vlang = flite_get_param_string(s_flite_sd->features, "language", "en");
    strlcpy(s_flite_sd_lang, (vlang && vlang[0]) ? vlang : "en", sizeof(s_flite_sd_lang));
    s_cfg.use_flite = true;

    if (s_tts_mutex) xSemaphoreGive(s_tts_mutex);
    ESP_LOGI(TAG, "Loaded SD Flite voice '%s' [%s] (%lu KB in PSRAM)",
             s_flite_sd_name, s_flite_sd_lang, (unsigned long)size_kb);
    return ESP_OK;
}

esp_err_t tts_engine_load_model_file(const char *path)
{
    if (!path || !path[0]) {
        return ESP_ERR_INVALID_ARG;
    }

    if (is_flitevox_path(path)) {
        return load_flitevox_file(path);
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGI(TAG, "No SD TTS model at %s", path);
        return ESP_ERR_NOT_FOUND;
    }

    struct stat st = {0};
    uint32_t size_kb = 0;
    if (stat(path, &st) == 0) {
        size_kb = (uint32_t)((st.st_size + 1023) / 1024);
    }

    tts_model_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        memcmp(hdr.magic, TTS_MODEL_MAGIC, 4) != 0 ||
        hdr.version != TTS_MODEL_VERSION) {
        ESP_LOGW(TAG, "Invalid .p4tts header in %s", path);
        fclose(f);
        return ESP_ERR_INVALID_ARG;
    }

    if (hdr.pcm_pool_bytes > (20U * 1024U * 1024U)) {
        ESP_LOGE(TAG, "TTS model PCM pool too large (%lu bytes)", (unsigned long)hdr.pcm_pool_bytes);
        fclose(f);
        return ESP_ERR_NO_MEM;
    }

    if (s_tts_mutex) xSemaphoreTake(s_tts_mutex, portMAX_DELAY);
    free_loaded_model();

    bool ok = true;
    if (hdr.phoneme_count > 0) {
        size_t bytes = hdr.phoneme_count * sizeof(tts_phoneme_def_t);
        s_model.phonemes = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ok = ok && s_model.phonemes && fread(s_model.phonemes, 1, bytes, f) == bytes;
    }
    if (ok && hdr.rule_count > 0) {
        size_t bytes = hdr.rule_count * sizeof(tts_g2p_rule_t);
        s_model.rules = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ok = ok && s_model.rules && fread(s_model.rules, 1, bytes, f) == bytes;
    }
    if (ok && hdr.lexicon_count > 0) {
        size_t bytes = hdr.lexicon_count * sizeof(tts_lex_entry_t);
        s_model.lexicon = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ok = ok && s_model.lexicon && fread(s_model.lexicon, 1, bytes, f) == bytes;
    }
    if (ok && hdr.unit_count > 0) {
        size_t bytes = hdr.unit_count * sizeof(tts_pcm_unit_t);
        s_model.units = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ok = ok && s_model.units && fread(s_model.units, 1, bytes, f) == bytes;
    }
    if (ok && hdr.pcm_pool_bytes > 0) {
        s_model.pcm_pool = heap_caps_malloc(hdr.pcm_pool_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ok = ok && s_model.pcm_pool && fread(s_model.pcm_pool, 1, hdr.pcm_pool_bytes, f) == hdr.pcm_pool_bytes;
    }
    fclose(f);

    if (!ok) {
        free_loaded_model();
        if (s_tts_mutex) xSemaphoreGive(s_tts_mutex);
        ESP_LOGE(TAG, "Failed to read TTS model %s into PSRAM", path);
        return ESP_FAIL;
    }

    s_model.loaded_from_sd = true;
    s_model.hdr = hdr;
    s_model.file_size_kb = size_kb;
    strlcpy(s_model.full_path, path, sizeof(s_model.full_path));
    const char *slash = strrchr(path, '/');
    strlcpy(s_model.filename, slash ? (slash + 1) : path, sizeof(s_model.filename));

    s_cfg.lang = code_to_lang(hdr.lang);
    if (hdr.default_pitch_hz >= 70 && hdr.default_pitch_hz <= 260) {
        s_cfg.pitch_hz = hdr.default_pitch_hz;
    }
    if (hdr.default_speed_pct >= 60 && hdr.default_speed_pct <= 170) {
        s_cfg.speed_pct = hdr.default_speed_pct;
    }

    if (s_tts_mutex) xSemaphoreGive(s_tts_mutex);
    ESP_LOGI(TAG, "Loaded SD TTS model '%s' [%s] (%lu KB in PSRAM, %lu lex, %lu PCM units)",
             s_model.hdr.name, s_model.hdr.lang, (unsigned long)size_kb,
             (unsigned long)hdr.lexicon_count, (unsigned long)hdr.unit_count);
    return ESP_OK;
}

size_t tts_engine_scan_sd_models(tts_model_info_t *out_list, size_t max_items)
{
    if (!out_list || max_items == 0) {
        return 0;
    }
    DIR *dir = opendir(BOARD_SD_TTS_MODEL_DIR);
    if (!dir) {
        return 0;
    }

    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max_items) {
        const char *ext = strrchr(ent->d_name, '.');
        if (!ext) {
            continue;
        }
        char full[300];
        snprintf(full, sizeof(full), "%s/%.255s", BOARD_SD_TTS_MODEL_DIR, ent->d_name);

        if (strcasecmp(ext, ".flitevox") == 0) {
            if (!has_flitevox_magic(full)) continue;
            struct stat st = {0};
            tts_model_info_t *info = &out_list[count++];
            memset(info, 0, sizeof(*info));
            strlcpy(info->filename, ent->d_name, sizeof(info->filename));
            strlcpy(info->full_path, full, sizeof(info->full_path));
            strlcpy(info->lang, "en", sizeof(info->lang));
            char stem[28];
            size_t slen = (size_t)(ext - ent->d_name);
            if (slen >= sizeof(stem)) slen = sizeof(stem) - 1;
            memcpy(stem, ent->d_name, slen);
            stem[slen] = '\0';
            snprintf(info->name, sizeof(info->name), "Flite: %.24s", stem);
            info->sample_rate = BOARD_AUDIO_SAMPLE_RATE;
            info->loaded_from_sd = true;
            info->is_flite = true;
            if (stat(full, &st) == 0) {
                info->file_size_kb = (uint32_t)((st.st_size + 1023) / 1024);
            }
            continue;
        }

        if (strcasecmp(ext, ".p4tts") != 0) {
            continue;
        }
        FILE *f = fopen(full, "rb");
        if (!f) continue;

        tts_model_header_t hdr;
        bool valid = (fread(&hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
                      memcmp(hdr.magic, TTS_MODEL_MAGIC, 4) == 0 &&
                      hdr.version == TTS_MODEL_VERSION);
        fclose(f);
        if (!valid) continue;

        struct stat st = {0};
        tts_model_info_t *info = &out_list[count++];
        memset(info, 0, sizeof(*info));
        strlcpy(info->filename, ent->d_name, sizeof(info->filename));
        strlcpy(info->full_path, full, sizeof(info->full_path));
        strlcpy(info->lang, hdr.lang, sizeof(info->lang));
        strlcpy(info->name, hdr.name[0] ? hdr.name : ent->d_name, sizeof(info->name));
        info->sample_rate = hdr.sample_rate;
        info->unit_count = hdr.unit_count;
        info->loaded_from_sd = true;
        info->is_flite = false;
        if (stat(full, &st) == 0) {
            info->file_size_kb = (uint32_t)((st.st_size + 1023) / 1024);
        }
    }
    closedir(dir);
    return count;
}

esp_err_t tts_engine_set_language(tts_lang_t lang)
{
    if (lang >= TTS_LANG_COUNT) {
        lang = TTS_LANG_GSW;
    }
    s_cfg.lang = lang;

    /* Auto-load /sdcard/models/tts/<lang>.flitevox (or first *.flitevox if none loaded yet) */
    char flite_path[128];
    snprintf(flite_path, sizeof(flite_path), "%s/%s.flitevox", BOARD_SD_TTS_MODEL_DIR, tts_lang_to_code(lang));
    if (load_flitevox_file(flite_path) != ESP_OK && !s_flite_sd) {
        tts_model_info_t found[8];
        size_t n = tts_engine_scan_sd_models(found, 8);
        for (size_t i = 0; i < n; i++) {
            if (found[i].is_flite) {
                if (load_flitevox_file(found[i].full_path) == ESP_OK) {
                    break;
                }
            }
        }
    }

    /* Also try auto-loading /sdcard/models/tts/<lang>.p4tts for formant/clip fallback */
    char expected[128];
    snprintf(expected, sizeof(expected), "%s/%s.p4tts", BOARD_SD_TTS_MODEL_DIR, tts_lang_to_code(lang));
    if (tts_engine_load_model_file(expected) == ESP_OK) {
        return ESP_OK;
    }

    /* Fall back cleanly to built-in language voice */
    if (s_tts_mutex) xSemaphoreTake(s_tts_mutex, portMAX_DELAY);
    free_loaded_model();
    if (s_tts_mutex) xSemaphoreGive(s_tts_mutex);
    return ESP_OK;
}

tts_lang_t tts_engine_get_language(void)
{
    return s_cfg.lang;
}

void tts_engine_get_active_model(tts_model_info_t *out_info)
{
    memset(out_info, 0, sizeof(*out_info));
    if (s_cfg.use_flite) {
        out_info->is_flite = true;
        if (s_flite_sd) {
            strlcpy(out_info->filename, s_flite_sd_filename, sizeof(out_info->filename));
            strlcpy(out_info->full_path, s_flite_sd_path, sizeof(out_info->full_path));
            strlcpy(out_info->lang, s_flite_sd_lang[0] ? s_flite_sd_lang : "en", sizeof(out_info->lang));
            strlcpy(out_info->name, s_flite_sd_name, sizeof(out_info->name));
            out_info->sample_rate = (uint32_t)flite_get_param_int(s_flite_sd->features, "sample_rate", BOARD_AUDIO_SAMPLE_RATE);
            out_info->file_size_kb = s_flite_sd_size_kb;
            out_info->loaded_from_sd = true;
        } else {
            strlcpy(out_info->filename, "cmu_us_kal", sizeof(out_info->filename));
            strlcpy(out_info->lang, "en", sizeof(out_info->lang));
            strlcpy(out_info->name, "CMU Flite (cmu_us_kal)", sizeof(out_info->name));
            out_info->sample_rate = 8000U;
            out_info->loaded_from_sd = false;
        }
        return;
    }
    if (s_model.loaded_from_sd) {
        strlcpy(out_info->filename, s_model.filename, sizeof(out_info->filename));
        strlcpy(out_info->full_path, s_model.full_path, sizeof(out_info->full_path));
        strlcpy(out_info->lang, s_model.hdr.lang, sizeof(out_info->lang));
        strlcpy(out_info->name, s_model.hdr.name, sizeof(out_info->name));
        out_info->sample_rate = s_model.hdr.sample_rate;
        out_info->file_size_kb = s_model.file_size_kb;
        out_info->unit_count = s_model.hdr.unit_count;
        out_info->loaded_from_sd = true;
        out_info->is_flite = false;
    } else {
        strlcpy(out_info->filename, "builtin", sizeof(out_info->filename));
        strlcpy(out_info->lang, tts_lang_to_code(s_cfg.lang), sizeof(out_info->lang));
        snprintf(out_info->name, sizeof(out_info->name), "Built-in %s Formant", tts_lang_to_code(s_cfg.lang));
        out_info->sample_rate = BOARD_AUDIO_SAMPLE_RATE;
        out_info->loaded_from_sd = false;
        out_info->is_flite = false;
    }
}

void tts_engine_get_config(tts_config_t *out_cfg)
{
    *out_cfg = s_cfg;
}

void tts_engine_set_config(const tts_config_t *cfg)
{
    if (!cfg) return;
    bool lang_changed = (cfg->lang != s_cfg.lang);
    s_cfg = *cfg;
    if (s_cfg.pitch_hz < 70) s_cfg.pitch_hz = 70;
    if (s_cfg.pitch_hz > 260) s_cfg.pitch_hz = 260;
    if (s_cfg.speed_pct < 60) s_cfg.speed_pct = 60;
    if (s_cfg.speed_pct > 170) s_cfg.speed_pct = 170;
    if (lang_changed) {
        tts_engine_set_language(s_cfg.lang);
    }
}

esp_err_t tts_engine_init(void)
{
    if (!s_tts_mutex) {
        s_tts_mutex = xSemaphoreCreateMutex();
    }
    if (!s_tts_mutex) {
        return ESP_ERR_NO_MEM;
    }
    ensure_flite_initialized();
    /* Auto-load SD .flitevox / .p4tts models if present */
    tts_engine_set_language(s_cfg.lang);
    return ESP_OK;
}

/* ============================================================================
 * UTF-8 Lowercasing & Language-Specific Grapheme-to-Phoneme (G2P)
 * ============================================================================ */
static void utf8_to_lower(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 3 < dst_size; ) {
        unsigned char c = (unsigned char)src[i];
        if (c == 0xC3 && src[i + 1] != '\0') {
            unsigned char c2 = (unsigned char)src[i + 1];
            /* Ä (0x84)->ä (0xA4), Ö (0x96)->ö (0xB6), Ü (0x9C)->ü (0xBC) */
            if (c2 >= 0x80 && c2 <= 0x9E) {
                dst[j++] = (char)0xC3;
                dst[j++] = (char)(c2 + 0x20);
                i += 2;
                continue;
            }
            /* ß (0x9F) -> ss */
            if (c2 == 0x9F) {
                dst[j++] = 's';
                dst[j++] = 's';
                i += 2;
                continue;
            }
            dst[j++] = (char)c;
            dst[j++] = (char)c2;
            i += 2;
        } else if (c < 128) {
            dst[j++] = (char)tolower(c);
            i++;
        } else {
            dst[j++] = (char)c;
            i++;
        }
    }
    dst[j] = '\0';
}

static bool lookup_lexicon(const char *word, uint8_t *out_ph, size_t *out_len, size_t max_len)
{
    /* 1. Check SD-card model lexicon first */
    if (s_model.loaded_from_sd && s_model.lexicon && s_model.hdr.lexicon_count > 0) {
        for (uint32_t i = 0; i < s_model.hdr.lexicon_count; i++) {
            if (strcmp(s_model.lexicon[i].word, word) == 0) {
                size_t n = s_model.lexicon[i].phoneme_len;
                if (n > max_len) n = max_len;
                memcpy(out_ph, s_model.lexicon[i].phonemes, n);
                *out_len = n;
                return true;
            }
        }
    }

    /* 2. Built-in lexicon for active language */
    const tts_lex_entry_t *tbl = NULL;
    size_t tbl_len = 0;
    if (s_cfg.lang == TTS_LANG_GSW) {
        tbl = s_lex_gsw;
        tbl_len = sizeof(s_lex_gsw) / sizeof(s_lex_gsw[0]);
    } else if (s_cfg.lang == TTS_LANG_DE) {
        tbl = s_lex_de;
        tbl_len = sizeof(s_lex_de) / sizeof(s_lex_de[0]);
    } else {
        tbl = s_lex_en;
        tbl_len = sizeof(s_lex_en) / sizeof(s_lex_en[0]);
    }

    for (size_t i = 0; i < tbl_len; i++) {
        if (strcmp(tbl[i].word, word) == 0) {
            size_t n = tbl[i].phoneme_len;
            if (n > max_len) n = max_len;
            memcpy(out_ph, tbl[i].phonemes, n);
            *out_len = n;
            return true;
        }
    }
    return false;
}

static void append_ph(uint8_t *seq, size_t *len, size_t max_len, uint8_t ph)
{
    if (*len < max_len) {
        seq[(*len)++] = ph;
    }
}

static bool match_str(const char *s, const char *lit)
{
    return strncmp(s, lit, strlen(lit)) == 0;
}

static void word_to_phonemes(const char *word, uint8_t *seq, size_t *len, size_t max_len)
{
    size_t lex_n = 0;
    if (lookup_lexicon(word, seq + *len, &lex_n, max_len - *len)) {
        *len += lex_n;
        return;
    }

    /* Digits 0..9 spoken in active language */
    if (strlen(word) == 1 && word[0] >= '0' && word[0] <= '9') {
        static const char *digits_gsw[10] = {"null","eis","zwei","dr\xc3\xbc","vier","f\xc3\xb6if","s\xc3\xa4" "chs","sibe","acht","n\xc3\xbcn"};
        static const char *digits_de[10]  = {"null","eins","zwei","drei","vier","f\xc3\xbcnf","sechs","sieben","acht","neun"};
        static const char *digits_en[10]  = {"zero","one","two","three","four","five","six","seven","eight","nine"};
        int d = word[0] - '0';
        const char *dw = (s_cfg.lang == TTS_LANG_GSW) ? digits_gsw[d]
                       : (s_cfg.lang == TTS_LANG_DE)  ? digits_de[d] : digits_en[d];
        word_to_phonemes(dw, seq, len, max_len);
        return;
    }

    size_t i = 0;
    size_t wlen = strlen(word);
    while (i < wlen && *len < max_len) {
        const char *p = word + i;

        /* 1. SD-card custom G2P rules (highest priority) */
        if (s_model.loaded_from_sd && s_model.rules && s_model.hdr.rule_count > 0) {
            bool matched = false;
            for (uint16_t r = 0; r < s_model.hdr.rule_count; r++) {
                size_t gl = strlen(s_model.rules[r].grapheme);
                if (gl > 0 && strncmp(p, s_model.rules[r].grapheme, gl) == 0) {
                    for (uint8_t k = 0; k < s_model.rules[r].phoneme_len; k++) {
                        append_ph(seq, len, max_len, s_model.rules[r].phonemes[k]);
                    }
                    i += gl;
                    matched = true;
                    break;
                }
            }
            if (matched) continue;
        }

        /* 2. Language-specific multi-character rules */
        if (s_cfg.lang == TTS_LANG_GSW || s_cfg.lang == TTS_LANG_DE) {
            if (match_str(p, "sch")) { append_ph(seq, len, max_len, PH_SH); i += 3; continue; }
            if (match_str(p, "tsch")) { append_ph(seq, len, max_len, PH_T); append_ph(seq, len, max_len, PH_SH); i += 4; continue; }
            if (match_str(p, "ch")) {
                /* Swiss German uses hard velar/uvular /x/ everywhere; German splits ich/ach */
                if (s_cfg.lang == TTS_LANG_GSW) {
                    append_ph(seq, len, max_len, PH_CH_VEL);
                } else {
                    bool back = (i > 0 && (word[i - 1] == 'a' || word[i - 1] == 'o' || word[i - 1] == 'u'));
                    append_ph(seq, len, max_len, back ? PH_CH_VEL : PH_CH_PAL);
                }
                i += 2;
                continue;
            }
            if (match_str(p, "ck")) { append_ph(seq, len, max_len, PH_K); i += 2; continue; }
            if (match_str(p, "tz")) { append_ph(seq, len, max_len, PH_T); append_ph(seq, len, max_len, PH_S); i += 2; continue; }
            if (match_str(p, "pf")) { append_ph(seq, len, max_len, PH_P); append_ph(seq, len, max_len, PH_F); i += 2; continue; }
            if (match_str(p, "ng")) { append_ph(seq, len, max_len, PH_NG); i += 2; continue; }
            if (match_str(p, "qu")) { append_ph(seq, len, max_len, PH_K); append_ph(seq, len, max_len, PH_V); i += 2; continue; }
            if (i == 0 && (match_str(p, "st") || match_str(p, "sp"))) {
                append_ph(seq, len, max_len, PH_SH);
                append_ph(seq, len, max_len, p[1] == 't' ? PH_T : PH_P);
                i += 2;
                continue;
            }
            /* Swiss German diphthongs: üe, ue, ie */
            if (s_cfg.lang == TTS_LANG_GSW && match_str(p, "\xc3\xbc" "e")) {
                append_ph(seq, len, max_len, PH_UE); append_ph(seq, len, max_len, PH_SCHWA); i += 3; continue;
            }
            if (s_cfg.lang == TTS_LANG_GSW && match_str(p, "ue")) {
                append_ph(seq, len, max_len, PH_U); append_ph(seq, len, max_len, PH_SCHWA); i += 2; continue;
            }
            if (match_str(p, "ie")) {
                if (s_cfg.lang == TTS_LANG_GSW) {
                    append_ph(seq, len, max_len, PH_I); append_ph(seq, len, max_len, PH_SCHWA);
                } else {
                    append_ph(seq, len, max_len, PH_II);
                }
                i += 2; continue;
            }
            if (match_str(p, "ei") || match_str(p, "ai")) {
                append_ph(seq, len, max_len, PH_A); append_ph(seq, len, max_len, PH_I); i += 2; continue;
            }
            if (match_str(p, "eu") || match_str(p, "\xc3\xa4u")) {
                append_ph(seq, len, max_len, PH_O); append_ph(seq, len, max_len, PH_I);
                i += (p[0] == 'e') ? 2 : 3; continue;
            }
            if (match_str(p, "au")) {
                append_ph(seq, len, max_len, PH_A); append_ph(seq, len, max_len, PH_U); i += 2; continue;
            }
            if (match_str(p, "ii")) { append_ph(seq, len, max_len, PH_II); i += 2; continue; }
            if (match_str(p, "aa")) { append_ph(seq, len, max_len, PH_AA); i += 2; continue; }
            if (match_str(p, "ee")) { append_ph(seq, len, max_len, PH_EE); i += 2; continue; }
            if (match_str(p, "oo")) { append_ph(seq, len, max_len, PH_OO); i += 2; continue; }
            if (match_str(p, "uu")) { append_ph(seq, len, max_len, PH_UU); i += 2; continue; }
        } else {
            /* English digraphs */
            if (match_str(p, "tion")) {
                append_ph(seq, len, max_len, PH_SH); append_ph(seq, len, max_len, PH_SCHWA); append_ph(seq, len, max_len, PH_N);
                i += 4; continue;
            }
            if (match_str(p, "sh")) { append_ph(seq, len, max_len, PH_SH); i += 2; continue; }
            if (match_str(p, "ch")) { append_ph(seq, len, max_len, PH_T); append_ph(seq, len, max_len, PH_SH); i += 2; continue; }
            if (match_str(p, "th")) { append_ph(seq, len, max_len, PH_TH); i += 2; continue; }
            if (match_str(p, "ph")) { append_ph(seq, len, max_len, PH_F); i += 2; continue; }
            if (match_str(p, "ng")) { append_ph(seq, len, max_len, PH_NG); i += 2; continue; }
            if (match_str(p, "ee") || match_str(p, "ea")) { append_ph(seq, len, max_len, PH_II); i += 2; continue; }
            if (match_str(p, "oo")) { append_ph(seq, len, max_len, PH_UU); i += 2; continue; }
            if (match_str(p, "ou") || match_str(p, "ow")) { append_ph(seq, len, max_len, PH_A); append_ph(seq, len, max_len, PH_U); i += 2; continue; }
            if (match_str(p, "ai") || match_str(p, "ay")) { append_ph(seq, len, max_len, PH_EE); append_ph(seq, len, max_len, PH_I); i += 2; continue; }
            if (match_str(p, "ck")) { append_ph(seq, len, max_len, PH_K); i += 2; continue; }
        }

        /* 3. UTF-8 umlauts (ä, ö, ü) */
        if ((unsigned char)p[0] == 0xC3 && p[1] != '\0') {
            unsigned char c2 = (unsigned char)p[1];
            if (c2 == 0xA4)      append_ph(seq, len, max_len, PH_AE); /* ä */
            else if (c2 == 0xB6) append_ph(seq, len, max_len, PH_OE); /* ö */
            else if (c2 == 0xBC) append_ph(seq, len, max_len, PH_UE); /* ü */
            else if (c2 == 0xA9 || c2 == 0xA8) append_ph(seq, len, max_len, PH_E); /* é, è */
            else if (c2 == 0xA0) append_ph(seq, len, max_len, PH_A);  /* à */
            i += 2;
            continue;
        }

        /* 4. Single ASCII character fallback */
        char c = p[0];
        bool is_de_gsw = (s_cfg.lang != TTS_LANG_EN);
        switch (c) {
            case 'a': append_ph(seq, len, max_len, is_de_gsw ? PH_A : PH_AE); break;
            case 'e':
                if (i == wlen - 1 && wlen > 2) {
                    if (is_de_gsw) append_ph(seq, len, max_len, PH_SCHWA);
                } else {
                    append_ph(seq, len, max_len, PH_E);
                }
                break;
            case 'i': append_ph(seq, len, max_len, PH_I); break;
            case 'o': append_ph(seq, len, max_len, PH_O); break;
            case 'u': append_ph(seq, len, max_len, PH_U); break;
            case 'y': append_ph(seq, len, max_len, is_de_gsw ? PH_UE : PH_I); break;
            case 'b': append_ph(seq, len, max_len, PH_B); break;
            case 'c': append_ph(seq, len, max_len, PH_K); break;
            case 'd': append_ph(seq, len, max_len, PH_D); break;
            case 'f': append_ph(seq, len, max_len, PH_F); break;
            case 'g': append_ph(seq, len, max_len, PH_G); break;
            case 'h':
                /* Silent stretching h after vowel in German/Swiss German */
                if (!is_de_gsw || i == 0) append_ph(seq, len, max_len, PH_H);
                break;
            case 'j': append_ph(seq, len, max_len, is_de_gsw ? PH_J : PH_D); break;
            case 'k':
                append_ph(seq, len, max_len, PH_K);
                /* Swiss German initial k often affricated to /kx/ */
                if (s_cfg.lang == TTS_LANG_GSW && i == 0) append_ph(seq, len, max_len, PH_CH_VEL);
                break;
            case 'l': append_ph(seq, len, max_len, PH_L); break;
            case 'm': append_ph(seq, len, max_len, PH_M); break;
            case 'n': append_ph(seq, len, max_len, PH_N); break;
            case 'p': append_ph(seq, len, max_len, PH_P); break;
            case 'q': append_ph(seq, len, max_len, PH_K); break;
            case 'r': append_ph(seq, len, max_len, PH_R); break;
            case 's': append_ph(seq, len, max_len, PH_S); break;
            case 't': append_ph(seq, len, max_len, PH_T); break;
            case 'v': append_ph(seq, len, max_len, is_de_gsw ? PH_F : PH_V); break;
            case 'w': append_ph(seq, len, max_len, is_de_gsw ? PH_V : PH_W); break;
            case 'x': append_ph(seq, len, max_len, PH_K); append_ph(seq, len, max_len, PH_S); break;
            case 'z':
                if (is_de_gsw) { append_ph(seq, len, max_len, PH_T); append_ph(seq, len, max_len, PH_S); }
                else { append_ph(seq, len, max_len, PH_Z); }
                break;
            default:
                break;
        }
        i++;
    }
}

/* ============================================================================
 * 4-Formant Klatt Resonator + Rosenberg Glottal Pulse Synthesizer
 * ============================================================================ */
typedef struct {
    float a1, a2, b0;
    float y1, y2;
} klatt_res_t;

static void res_update(klatt_res_t *r, float freq_hz, float bw_hz, float fs)
{
    if (freq_hz <= 40.0f || freq_hz >= fs * 0.45f) {
        r->b0 = 0.0f; r->a1 = 0.0f; r->a2 = 0.0f;
        return;
    }
    if (bw_hz < 30.0f) bw_hz = 30.0f;
    float radius = expf(-3.14159265f * bw_hz / fs);
    float omega = TTS_TWO_PI * freq_hz / fs;
    r->a2 = -(radius * radius);
    r->a1 = 2.0f * radius * cosf(omega);
    r->b0 = 1.0f - r->a1 - r->a2;
}

static inline float res_step(klatt_res_t *r, float x)
{
    float y = r->b0 * x + r->a1 * r->y1 + r->a2 * r->y2;
    r->y2 = r->y1;
    r->y1 = y;
    return y;
}

static const tts_phoneme_def_t *get_phoneme_def(uint8_t id)
{
    if (s_model.loaded_from_sd && s_model.phonemes && id < s_model.hdr.phoneme_count) {
        return &s_model.phonemes[id];
    }
    if (id < PH_COUNT) {
        return &s_builtin_phonemes[id];
    }
    return &s_builtin_phonemes[PH_SIL];
}

static const tts_pcm_unit_t *find_pcm_unit(const char *key)
{
    if (!s_model.loaded_from_sd || !s_model.units || !s_model.pcm_pool) {
        return NULL;
    }
    for (uint32_t i = 0; i < s_model.hdr.unit_count; i++) {
        if (strcmp(s_model.units[i].key, key) == 0) {
            return &s_model.units[i];
        }
    }
    return NULL;
}

static esp_err_t synthesize_and_play_phonemes(const uint8_t *seq, size_t seq_len, bool is_question)
{
    if (seq_len == 0) {
        return ESP_OK;
    }

    const float fs = (float)BOARD_AUDIO_SAMPLE_RATE;
    const float speed_scale = 100.0f / (float)s_cfg.speed_pct;
    const float base_f0 = (float)s_cfg.pitch_hz;

    /* Compute total output sample count */
    size_t total_samples = 0;
    for (size_t i = 0; i < seq_len; i++) {
        const tts_phoneme_def_t *p = get_phoneme_def(seq[i]);
        size_t n = (size_t)((p->duration_ms * speed_scale * fs) / 1000.0f);
        if (n < 160) n = 160;
        total_samples += n;
    }

    /* Cap single utterance buffer to 15 seconds (480 KB in PSRAM) */
    if (total_samples > BOARD_AUDIO_SAMPLE_RATE * 15U) {
        total_samples = BOARD_AUDIO_SAMPLE_RATE * 15U;
    }

    int16_t *pcm = (int16_t *)heap_caps_malloc(total_samples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) {
        return ESP_ERR_NO_MEM;
    }

    klatt_res_t r1 = {0}, r2 = {0}, r3 = {0}, r4 = {0}, rn = {0};
    float glottal_phase = 0.0f;
    float prev_glottal = 0.0f;
    uint32_t rng = 0x12345678U;

    /* Smooth coarticulation state */
    float cur_f1 = 500.0f, cur_bw1 = 90.0f;
    float cur_f2 = 1500.0f, cur_bw2 = 120.0f;
    float cur_f3 = 2500.0f, cur_bw3 = 160.0f;
    float cur_f4 = 3500.0f, cur_bw4 = 250.0f;
    float cur_vamp = 0.0f, cur_namp = 0.0f;
    float cur_nf = 2000.0f, cur_nbw = 1000.0f;

    size_t out_idx = 0;
    for (size_t p_idx = 0; p_idx < seq_len && out_idx < total_samples && !s_abort; p_idx++) {
        const tts_phoneme_def_t *p = get_phoneme_def(seq[p_idx]);
        size_t n = (size_t)((p->duration_ms * speed_scale * fs) / 1000.0f);
        if (n < 160) n = 160;
        if (out_idx + n > total_samples) n = total_samples - out_idx;

        float tgt_f1 = (float)p->f1;
        float tgt_bw1 = (float)p->bw1;
        float tgt_f2 = (float)p->f2;
        float tgt_bw2 = (float)p->bw2;
        float tgt_f3 = (float)p->f3;
        float tgt_bw3 = (float)p->bw3;
        float tgt_f4 = (float)p->f4;
        float tgt_bw4 = (float)p->bw4;
        float tgt_vamp = (float)p->voice_amp * 0.01f;
        float tgt_namp = (float)p->noise_amp * 0.01f;
        float tgt_nf = (float)p->noise_freq;
        float tgt_nbw = (float)p->noise_bw;

        const float smooth = 0.018f; /* ~3.5 ms coarticulation glide */

        for (size_t k = 0; k < n; k++) {
            float utt_pos = (float)(out_idx + k) / (float)total_samples;
            float ph_pos = (float)k / (float)n;

            /* Natural prosodic F0 contour: gentle rise-fall, or rising tail for questions */
            float f0 = base_f0 * (1.06f - 0.14f * utt_pos + 0.03f * sinf(utt_pos * 12.56f));
            if (is_question && utt_pos > 0.75f) {
                f0 *= 1.0f + 0.28f * ((utt_pos - 0.75f) / 0.25f);
            }

            /* Interpolate formant targets every 16 samples for speed */
            if ((k & 15) == 0) {
                cur_f1 += (tgt_f1 - cur_f1) * (smooth * 16.0f);
                cur_bw1 += (tgt_bw1 - cur_bw1) * (smooth * 16.0f);
                cur_f2 += (tgt_f2 - cur_f2) * (smooth * 16.0f);
                cur_bw2 += (tgt_bw2 - cur_bw2) * (smooth * 16.0f);
                cur_f3 += (tgt_f3 - cur_f3) * (smooth * 16.0f);
                cur_bw3 += (tgt_bw3 - cur_bw3) * (smooth * 16.0f);
                cur_f4 += (tgt_f4 - cur_f4) * (smooth * 16.0f);
                cur_bw4 += (tgt_bw4 - cur_bw4) * (smooth * 16.0f);
                cur_vamp += (tgt_vamp - cur_vamp) * (smooth * 16.0f);
                cur_namp += (tgt_namp - cur_namp) * (smooth * 16.0f);
                cur_nf += (tgt_nf - cur_nf) * (smooth * 16.0f);
                cur_nbw += (tgt_nbw - cur_nbw) * (smooth * 16.0f);

                res_update(&r1, cur_f1, cur_bw1, fs);
                res_update(&r2, cur_f2, cur_bw2, fs);
                res_update(&r3, cur_f3, cur_bw3, fs);
                res_update(&r4, cur_f4, cur_bw4, fs);
                res_update(&rn, cur_nf, cur_nbw, fs);
            }

            /* Rosenberg glottal pulse + radiation derivative */
            glottal_phase += f0 / fs;
            if (glottal_phase >= 1.0f) glottal_phase -= 1.0f;
            float g = 0.0f;
            const float open_q = 0.45f;
            const float close_q = 0.16f;
            if (glottal_phase < open_q) {
                float t = glottal_phase / open_q;
                g = 0.5f * (1.0f - cosf(3.14159265f * t));
            } else if (glottal_phase < open_q + close_q) {
                float t = (glottal_phase - open_q) / close_q;
                g = cosf(1.57079632f * t);
            }
            float glottal_deriv = (g - prev_glottal) * 6.0f;
            prev_glottal = g;

            /* Fast xorshift32 white noise for fricatives/plosives */
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            float white = ((float)(int32_t)rng) * (1.0f / 2147483648.0f);

            /* Plosive closure -> release burst shaping */
            float stop_env = 1.0f;
            float burst_boost = 1.0f;
            if (p->is_stop) {
                if (ph_pos < 0.55f) {
                    stop_env = 0.12f;
                    burst_boost = 0.05f;
                } else {
                    burst_boost = 1.8f * (1.0f - (ph_pos - 0.55f) / 0.45f);
                }
            }

            /* Parallel/cascade formant excitation */
            float voiced_src = glottal_deriv * cur_vamp * stop_env;
            float f_out = res_step(&r1, voiced_src) * 1.15f
                        + res_step(&r2, voiced_src) * 0.75f
                        + res_step(&r3, voiced_src) * 0.35f
                        + res_step(&r4, voiced_src) * 0.18f;

            float noise_out = res_step(&rn, white) * cur_namp * burst_boost * 0.85f;
            float sample = f_out + noise_out;

            /* Soft clip & scale to int16 */
            sample = tanhf(sample * 1.35f) * 23000.0f;
            pcm[out_idx + k] = (int16_t)sample;
        }
        out_idx += n;
    }

    esp_err_t err = ESP_OK;
    if (!s_abort && out_idx > 0) {
        err = board_audio_play_pcm_mono(pcm, out_idx, BOARD_AUDIO_SAMPLE_RATE);
    }
    heap_caps_free(pcm);
    return err;
}

/* ============================================================================
 * Optional LAN Neural TTS Bridge (http://<host>:<port>/tts?lang=gsw|de|en)
 * ============================================================================ */
static esp_err_t try_lan_neural_tts(const char *utf8_text)
{
    board_wifi_status_t wst;
    board_wifi_get_status(&wst);
    if (!wst.connected || s_cfg.lan_host[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    char url[160];
    snprintf(url, sizeof(url), "http://%s:%u/tts?lang=%s",
             s_cfg.lan_host, (unsigned)s_cfg.lan_port, tts_lang_to_code(s_cfg.lang));

    esp_http_client_config_t hcfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 12000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) {
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(client, "Content-Type", "text/plain; charset=utf-8");
    size_t body_len = strlen(utf8_text);
    esp_err_t err = esp_http_client_open(client, (int)body_len);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return err;
    }

    if (esp_http_client_write(client, utf8_text, (int)body_len) < 0) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    int content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    size_t cap = (content_len > 0 && content_len < 2 * 1024 * 1024) ? (size_t)content_len : (512 * 1024);
    uint8_t *buf = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }

    size_t total = 0;
    while (!s_abort && total < cap) {
        int r = esp_http_client_read(client, (char *)(buf + total), (int)(cap - total));
        if (r <= 0) break;
        total += (size_t)r;
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (total < 64 || s_abort) {
        heap_caps_free(buf);
        return ESP_FAIL;
    }

    /* Handle either raw 16kHz int16 PCM or standard 44-byte WAV header */
    const int16_t *pcm_ptr = (const int16_t *)buf;
    size_t sample_cnt = total / sizeof(int16_t);
    uint32_t sr = BOARD_AUDIO_SAMPLE_RATE;
    if (total > 44 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WAVE", 4) == 0) {
        memcpy(&sr, buf + 24, sizeof(uint32_t));
        pcm_ptr = (const int16_t *)(buf + 44);
        sample_cnt = (total - 44) / sizeof(int16_t);
    }

    err = board_audio_play_pcm_mono(pcm_ptr, sample_cnt, sr);
    heap_caps_free(buf);
    return err;
}

static void flite_transliterate_ascii(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 2 < dst_size; ) {
        unsigned char c = (unsigned char)src[i];
        if (c == 0xC3 && src[i + 1] != '\0') {
            unsigned char c2 = (unsigned char)src[i + 1];
            const char *rep = NULL;
            switch (c2) {
                case 0x84: rep = "Ae"; break; /* Ä */
                case 0xA4: rep = "ae"; break; /* ä */
                case 0x96: rep = "Oe"; break; /* Ö */
                case 0xB6: rep = "oe"; break; /* ö */
                case 0x9C: rep = "Ue"; break; /* Ü */
                case 0xBC: rep = "ue"; break; /* ü */
                case 0x9F: rep = "ss"; break; /* ß */
                case 0xA9: case 0xA8: case 0xAA: rep = "e"; break;
                case 0xA0: case 0xA1: case 0xA2: rep = "a"; break;
                default: break;
            }
            if (rep) {
                while (*rep && j + 1 < dst_size) dst[j++] = *rep++;
                i += 2;
                continue;
            }
            i += 2;
            continue;
        }
        if (c < 128) {
            dst[j++] = (char)c;
            i++;
        } else {
            i++;
        }
    }
    dst[j] = '\0';
}

static esp_err_t speak_with_flite(const char *utf8_text)
{
    ensure_flite_initialized();
    cst_voice *v = s_flite_sd ? s_flite_sd : s_flite_builtin;
    if (!v) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Apply speed & pitch sliders to the active Flite voice */
    float stretch = 100.0f / (float)(s_cfg.speed_pct > 0 ? s_cfg.speed_pct : 100);
    if (stretch < 0.5f) stretch = 0.5f;
    if (stretch > 2.0f) stretch = 2.0f;
    flite_feat_set_float(v->features, "duration_stretch", stretch);
    flite_feat_set_float(v->features, "int_f0_target_mean", (float)s_cfg.pitch_hz);

    /* Transliterate umlauts to ASCII for usenglish voices; preserve UTF-8 for grapheme voices */
    const char *vlang = flite_get_param_string(v->features, "language", "eng");
    bool is_grapheme = (vlang && strstr(vlang, "grapheme") != NULL);
    char ascii_buf[512];
    const char *speak_str = utf8_text;
    if (!is_grapheme) {
        flite_transliterate_ascii(utf8_text, ascii_buf, sizeof(ascii_buf));
        if (ascii_buf[0] != '\0') {
            speak_str = ascii_buf;
        }
    }

    volatile esp_err_t res = ESP_OK;
    jmp_buf jb;
    jmp_buf * volatile prev_jmp = cst_errjmp;
    cst_errjmp = &jb;
    if (setjmp(jb) == 0) {
        flite_text_to_speech(speak_str, v, "stream");
    } else {
        ESP_LOGE(TAG, "CMU Flite synthesis aborted on internal error");
        res = ESP_FAIL;
    }
    cst_errjmp = prev_jmp;
    return res;
}

esp_err_t tts_engine_speak(const char *utf8_text)
{
    if (!utf8_text || utf8_text[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!board_audio_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_tts_mutex) {
        tts_engine_init();
    }

    if (xSemaphoreTake(s_tts_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    s_busy = true;
    s_abort = false;

    /* 1. Optional LAN neural TTS bridge (falls back to offline Flite/SD model on error) */
    if (s_cfg.use_lan_bridge) {
        if (try_lan_neural_tts(utf8_text) == ESP_OK) {
            s_busy = false;
            xSemaphoreGive(s_tts_mutex);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "LAN Neural TTS unavailable; falling back to offline TTS");
    }

    /* 2. Offline CMU Flite synthesis (SD .flitevox ClusterGen or built-in cmu_us_kal) */
    if (s_cfg.use_flite) {
        esp_err_t ferr = speak_with_flite(utf8_text);
        if (ferr == ESP_OK || s_abort) {
            s_busy = false;
            xSemaphoreGive(s_tts_mutex);
            return ferr;
        }
        ESP_LOGW(TAG, "Flite TTS failed; falling back to .p4tts formant engine");
    }

    /* 3. Offline synthesis fallback: SD-card .p4tts PCM word units + 4-formant Klatt */
    char lower[384];
    utf8_to_lower(utf8_text, lower, sizeof(lower));
    bool is_question = (strchr(lower, '?') != NULL);

    uint8_t ph_seq[TTS_MAX_PHONEMES_SEQ];
    size_t ph_len = 0;

    size_t i = 0;
    size_t len = strlen(lower);
    esp_err_t err = ESP_OK;

    while (i < len && !s_abort) {
        /* Skip whitespace & insert punctuation pauses */
        while (i < len && (lower[i] == ' ' || lower[i] == '\t' || lower[i] == '\n' || lower[i] == '\r')) {
            i++;
        }
        if (i >= len) break;

        if (lower[i] == ',' || lower[i] == ';') {
            append_ph(ph_seq, &ph_len, TTS_MAX_PHONEMES_SEQ, PH_PAUSE_SHORT);
            i++;
            continue;
        }
        if (lower[i] == '.' || lower[i] == '!' || lower[i] == '?') {
            append_ph(ph_seq, &ph_len, TTS_MAX_PHONEMES_SEQ, PH_PAUSE_LONG);
            i++;
            continue;
        }

        /* Extract next UTF-8 word token */
        char word[48];
        size_t wl = 0;
        while (i < len && lower[i] != ' ' && lower[i] != '\t' && lower[i] != '\n' &&
               lower[i] != ',' && lower[i] != '.' && lower[i] != '!' && lower[i] != '?' &&
               lower[i] != ';' && lower[i] != ':' && wl + 1 < sizeof(word)) {
            word[wl++] = lower[i++];
        }
        word[wl] = '\0';
        if (wl == 0) {
            i++;
            continue;
        }

        /* Check if SD-card .p4tts model has a pre-recorded/neural PCM unit for this word */
        const tts_pcm_unit_t *unit = find_pcm_unit(word);
        if (unit && (unit->offset_bytes + unit->byte_len) <= s_model.hdr.pcm_pool_bytes) {
            /* Flush any pending formant phonemes first */
            if (ph_len > 0) {
                err = synthesize_and_play_phonemes(ph_seq, ph_len, false);
                ph_len = 0;
                if (err != ESP_OK || s_abort) break;
            }
            const int16_t *u_pcm = (const int16_t *)((const uint8_t *)s_model.pcm_pool + unit->offset_bytes);
            size_t u_samples = unit->byte_len / sizeof(int16_t);
            uint32_t u_sr = s_model.hdr.sample_rate ? s_model.hdr.sample_rate : BOARD_AUDIO_SAMPLE_RATE;
            /* Apply speed scaling cleanly via sample rate adjustment */
            uint32_t eff_sr = (uint32_t)((u_sr * s_cfg.speed_pct) / 100U);
            err = board_audio_play_pcm_mono(u_pcm, u_samples, eff_sr);
            if (err != ESP_OK || s_abort) break;
        } else {
            word_to_phonemes(word, ph_seq, &ph_len, TTS_MAX_PHONEMES_SEQ);
            append_ph(ph_seq, &ph_len, TTS_MAX_PHONEMES_SEQ, PH_SIL);
        }
    }

    if (ph_len > 0 && !s_abort && err == ESP_OK) {
        err = synthesize_and_play_phonemes(ph_seq, ph_len, is_question);
    }

    s_busy = false;
    xSemaphoreGive(s_tts_mutex);
    return err;
}

void tts_engine_stop(void)
{
    s_abort = true;
    board_audio_stop_playback();
}

bool tts_engine_is_busy(void)
{
    return s_busy;
}
