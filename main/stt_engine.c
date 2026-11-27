#include "stt_engine.h"
#include "board_audio.h"
#include "board_pins.h"
#include "board_wifi.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

static const char *TAG = "stt_engine";

#define STT_FFT_SIZE        512
#define STT_FRAME_LEN       400  /* 25 ms @ 16 kHz */
#define STT_FRAME_HOP       160  /* 10 ms @ 16 kHz */
#define STT_NUM_MEL_BINS    26
#define STT_MAX_TEMPLATES   192
#define STT_MAX_REC_SAMPLES (BOARD_AUDIO_SAMPLE_RATE * 6U) /* 6 seconds in PSRAM */

typedef struct {
    char phrase[64];
    uint16_t num_frames;
    float *features; /* [num_frames * STT_MFCC_DIM] in PSRAM */
} stt_template_mem_t;

static stt_template_mem_t *s_templates = NULL;
static uint32_t s_template_count = 0;
static bool s_loaded_from_sd = false;
static char s_model_path[128] = {0};
static char s_model_filename[64] = {0};
static char s_model_name[32] = {0};
static uint32_t s_model_size_kb = 0;

static stt_config_t s_cfg = {
    .lang = TTS_LANG_GSW,
    .use_lan_bridge = false,
    .lan_host = CONFIG_STARTER_SPEECH_HOST,
    .lan_port = CONFIG_STARTER_SPEECH_PORT,
    .save_last_wav = true,
};

static SemaphoreHandle_t s_stt_mutex = NULL;
static volatile bool s_busy = false;
static volatile bool s_stop_req = false;

/* Precomputed DSP tables (initialized once) */
static bool s_dsp_ready = false;
static float s_hann[STT_FRAME_LEN];
static float s_mel_weights[STT_NUM_MEL_BINS][STT_FFT_SIZE / 2 + 1];
static float s_dct_cos[STT_MFCC_DIM][STT_NUM_MEL_BINS];

static float hz_to_mel(float hz)
{
    return 2595.0f * log10f(1.0f + hz / 700.0f);
}

static float mel_to_hz(float mel)
{
    return 700.0f * (powf(10.0f, mel / 2595.0f) - 1.0f);
}

static void init_dsp_tables(void)
{
    if (s_dsp_ready) return;

    const float pi = 3.14159265359f;
    for (int i = 0; i < STT_FRAME_LEN; i++) {
        s_hann[i] = 0.5f * (1.0f - cosf(2.0f * pi * (float)i / (float)(STT_FRAME_LEN - 1)));
    }

    /* Triangular Mel filterbank from 80 Hz to 7600 Hz */
    memset(s_mel_weights, 0, sizeof(s_mel_weights));
    float mel_min = hz_to_mel(80.0f);
    float mel_max = hz_to_mel(7600.0f);
    int bin_pts[STT_NUM_MEL_BINS + 2];
    for (int m = 0; m < STT_NUM_MEL_BINS + 2; m++) {
        float mel = mel_min + (mel_max - mel_min) * (float)m / (float)(STT_NUM_MEL_BINS + 1);
        float hz = mel_to_hz(mel);
        int bin = (int)floorf(((float)(STT_FFT_SIZE + 1) * hz) / (float)BOARD_AUDIO_SAMPLE_RATE);
        if (bin < 0) bin = 0;
        if (bin > STT_FFT_SIZE / 2) bin = STT_FFT_SIZE / 2;
        bin_pts[m] = bin;
    }

    for (int m = 1; m <= STT_NUM_MEL_BINS; m++) {
        int left = bin_pts[m - 1];
        int center = bin_pts[m];
        int right = bin_pts[m + 1];
        if (center <= left) center = left + 1;
        if (right <= center) right = center + 1;
        for (int k = left; k < center && k <= STT_FFT_SIZE / 2; k++) {
            s_mel_weights[m - 1][k] = (float)(k - left) / (float)(center - left);
        }
        for (int k = center; k <= right && k <= STT_FFT_SIZE / 2; k++) {
            s_mel_weights[m - 1][k] = (float)(right - k) / (float)(right - center);
        }
    }

    /* DCT-II basis for 13 MFCCs */
    for (int c = 0; c < STT_MFCC_DIM; c++) {
        for (int m = 0; m < STT_NUM_MEL_BINS; m++) {
            s_dct_cos[c][m] = cosf(pi * (float)c * ((float)m + 0.5f) / (float)STT_NUM_MEL_BINS);
        }
    }
    s_dsp_ready = true;
}

/* In-place Radix-2 Cooley-Tukey FFT (N = 512) */
static void fft_512(float *re, float *im)
{
    const int n = STT_FFT_SIZE;
    int j = 0;
    for (int i = 0; i < n; i++) {
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
        int m = n >> 1;
        while (m >= 1 && j >= m) {
            j -= m;
            m >>= 1;
        }
        j += m;
    }

    for (int len = 2; len <= n; len <<= 1) {
        float ang = -6.28318530718f / (float)len;
        float wlen_r = cosf(ang);
        float wlen_i = sinf(ang);
        int half = len >> 1;
        for (int i = 0; i < n; i += len) {
            float wr = 1.0f, wi = 0.0f;
            for (int k = 0; k < half; k++) {
                int u = i + k;
                int v = u + half;
                float vr = re[v] * wr - im[v] * wi;
                float vi = re[v] * wi + im[v] * wr;
                re[v] = re[u] - vr;
                im[v] = im[u] - vi;
                re[u] += vr;
                im[u] += vi;
                float nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }
}

/* Extracts Cepstral-Mean-Normalized (CMVN) 13-dim MFCC sequence into PSRAM */
static esp_err_t extract_mfcc(const int16_t *pcm, size_t num_samples,
                              float **out_feats, uint16_t *out_frames)
{
    init_dsp_tables();
    if (num_samples < STT_FRAME_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }

    size_t n_frames = 1 + (num_samples - STT_FRAME_LEN) / STT_FRAME_HOP;
    if (n_frames > STT_MAX_FRAMES) {
        n_frames = STT_MAX_FRAMES;
    }

    float *feats = (float *)heap_caps_calloc(n_frames * STT_MFCC_DIM, sizeof(float),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!feats) {
        return ESP_ERR_NO_MEM;
    }

    float re[STT_FFT_SIZE];
    float im[STT_FFT_SIZE];
    float pow_spec[STT_FFT_SIZE / 2 + 1];
    float log_mel[STT_NUM_MEL_BINS];

    for (size_t f = 0; f < n_frames; f++) {
        size_t start = f * STT_FRAME_HOP;
        float prev = (start > 0) ? ((float)pcm[start - 1] / 32768.0f) : 0.0f;
        for (int i = 0; i < STT_FRAME_LEN; i++) {
            float cur = (float)pcm[start + i] / 32768.0f;
            float pre = cur - 0.97f * prev;
            prev = cur;
            re[i] = pre * s_hann[i];
            im[i] = 0.0f;
        }
        for (int i = STT_FRAME_LEN; i < STT_FFT_SIZE; i++) {
            re[i] = 0.0f;
            im[i] = 0.0f;
        }

        fft_512(re, im);

        for (int k = 0; k <= STT_FFT_SIZE / 2; k++) {
            pow_spec[k] = (re[k] * re[k] + im[k] * im[k]) / (float)STT_FFT_SIZE;
        }

        for (int m = 0; m < STT_NUM_MEL_BINS; m++) {
            float e = 1e-10f;
            for (int k = 0; k <= STT_FFT_SIZE / 2; k++) {
                float w = s_mel_weights[m][k];
                if (w > 0.0f) {
                    e += pow_spec[k] * w;
                }
            }
            log_mel[m] = logf(e);
        }

        float *dst = &feats[f * STT_MFCC_DIM];
        for (int c = 0; c < STT_MFCC_DIM; c++) {
            float sum = 0.0f;
            for (int m = 0; m < STT_NUM_MEL_BINS; m++) {
                sum += log_mel[m] * s_dct_cos[c][m];
            }
            dst[c] = sum;
        }
    }

    /* Per-utterance Cepstral Mean & Variance Normalization (CMVN) for mic/channel invariance */
    for (int c = 0; c < STT_MFCC_DIM; c++) {
        float mean = 0.0f;
        for (size_t f = 0; f < n_frames; f++) {
            mean += feats[f * STT_MFCC_DIM + c];
        }
        mean /= (float)n_frames;

        float var = 0.0f;
        for (size_t f = 0; f < n_frames; f++) {
            float d = feats[f * STT_MFCC_DIM + c] - mean;
            var += d * d;
        }
        float inv_std = 1.0f / sqrtf(var / (float)n_frames + 1e-5f);
        for (size_t f = 0; f < n_frames; f++) {
            feats[f * STT_MFCC_DIM + c] = (feats[f * STT_MFCC_DIM + c] - mean) * inv_std;
        }
    }

    *out_feats = feats;
    *out_frames = (uint16_t)n_frames;
    return ESP_OK;
}

/* Sakoe-Chiba Banded Dynamic Time Warping distance between two CMVN-MFCC sequences */
static float compute_dtw_distance(const float *a, int na, const float *b, int nb)
{
    if (na <= 0 || nb <= 0) return 1e9f;

    /* Reject extreme length ratio (>2.6x) quickly */
    float ratio = (na > nb) ? ((float)na / (float)nb) : ((float)nb / (float)na);
    if (ratio > 2.6f) {
        return 1e8f;
    }

    float *prev = (float *)heap_caps_malloc((nb + 1) * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    float *curr = (float *)heap_caps_malloc((nb + 1) * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!prev || !curr) {
        if (prev) heap_caps_free(prev);
        if (curr) heap_caps_free(curr);
        return 1e9f;
    }

    const float INF = 1e20f;
    int band = (int)(fmaxf((float)na, (float)nb) * 0.25f) + abs(na - nb) + 4;

    for (int j = 0; j <= nb; j++) prev[j] = INF;
    prev[0] = 0.0f;

    for (int i = 1; i <= na; i++) {
        for (int j = 0; j <= nb; j++) curr[j] = INF;
        int j_center = (i * nb) / na;
        int j_start = j_center - band;
        int j_end = j_center + band;
        if (j_start < 1) j_start = 1;
        if (j_end > nb) j_end = nb;

        const float *fa = &a[(i - 1) * STT_MFCC_DIM];
        for (int j = j_start; j <= j_end; j++) {
            const float *fb = &b[(j - 1) * STT_MFCC_DIM];
            /* Euclidean distance on MFCC coefficients 1..12 (skip c0 energy for robustness) */
            float dist_sq = 0.0f;
            for (int c = 1; c < STT_MFCC_DIM; c++) {
                float diff = fa[c] - fb[c];
                dist_sq += diff * diff;
            }
            float cost = sqrtf(dist_sq);

            float m = prev[j - 1];
            if (prev[j] < m) m = prev[j];
            if (curr[j - 1] < m) m = curr[j - 1];
            curr[j] = cost + m;
        }
        float *tmp = prev;
        prev = curr;
        curr = tmp;
    }

    float final_dist = prev[nb] / (float)(na + nb);
    heap_caps_free(prev);
    heap_caps_free(curr);
    return final_dist;
}

/* ============================================================================
 * Model Management (/sdcard/models/stt/<lang>.p4stt)
 * ============================================================================ */
static void free_templates(void)
{
    if (s_templates) {
        for (uint32_t i = 0; i < s_template_count; i++) {
            if (s_templates[i].features) {
                heap_caps_free(s_templates[i].features);
            }
        }
        heap_caps_free(s_templates);
        s_templates = NULL;
    }
    s_template_count = 0;
    s_loaded_from_sd = false;
    s_model_size_kb = 0;
    s_model_path[0] = '\0';
    s_model_filename[0] = '\0';
    s_model_name[0] = '\0';
}

esp_err_t stt_engine_load_model_file(const char *path)
{
    if (!path || !path[0]) return ESP_ERR_INVALID_ARG;

    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGI(TAG, "No SD STT model at %s yet (enroll phrases or copy .p4stt)", path);
        return ESP_ERR_NOT_FOUND;
    }

    struct stat st = {0};
    uint32_t size_kb = 0;
    if (stat(path, &st) == 0) {
        size_kb = (uint32_t)((st.st_size + 1023) / 1024);
    }

    stt_model_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        memcmp(hdr.magic, STT_MODEL_MAGIC, 4) != 0 ||
        hdr.version != STT_MODEL_VERSION ||
        hdr.mfcc_dim != STT_MFCC_DIM) {
        fclose(f);
        return ESP_ERR_INVALID_ARG;
    }

    if (s_stt_mutex) xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
    free_templates();

    uint32_t cap = hdr.template_count;
    if (cap > STT_MAX_TEMPLATES) cap = STT_MAX_TEMPLATES;
    s_templates = (stt_template_mem_t *)heap_caps_calloc(STT_MAX_TEMPLATES, sizeof(stt_template_mem_t),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_templates) {
        fclose(f);
        if (s_stt_mutex) xSemaphoreGive(s_stt_mutex);
        return ESP_ERR_NO_MEM;
    }

    for (uint32_t i = 0; i < cap; i++) {
        stt_template_hdr_t th;
        if (fread(&th, 1, sizeof(th), f) != sizeof(th)) break;
        if (th.num_frames == 0 || th.num_frames > STT_MAX_FRAMES) break;

        size_t fbytes = (size_t)th.num_frames * STT_MFCC_DIM * sizeof(float);
        float *fbuf = (float *)heap_caps_malloc(fbytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!fbuf || fread(fbuf, 1, fbytes, f) != fbytes) {
            if (fbuf) heap_caps_free(fbuf);
            break;
        }
        strlcpy(s_templates[s_template_count].phrase, th.phrase, sizeof(s_templates[0].phrase));
        s_templates[s_template_count].num_frames = th.num_frames;
        s_templates[s_template_count].features = fbuf;
        s_template_count++;
    }
    fclose(f);

    s_loaded_from_sd = true;
    s_model_size_kb = size_kb;
    strlcpy(s_model_path, path, sizeof(s_model_path));
    const char *slash = strrchr(path, '/');
    strlcpy(s_model_filename, slash ? (slash + 1) : path, sizeof(s_model_filename));
    strlcpy(s_model_name, hdr.name[0] ? hdr.name : s_model_filename, sizeof(s_model_name));

    if (s_stt_mutex) xSemaphoreGive(s_stt_mutex);
    ESP_LOGI(TAG, "Loaded SD STT model '%s' [%s]: %lu templates (%lu KB)",
             s_model_name, hdr.lang, (unsigned long)s_template_count, (unsigned long)size_kb);
    return ESP_OK;
}

static esp_err_t save_active_model_to_sd(void)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/%s.p4stt", BOARD_SD_STT_MODEL_DIR, tts_lang_to_code(s_cfg.lang));

    FILE *f = fopen(path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "Cannot write STT model %s (is microSD mounted?)", path);
        return ESP_FAIL;
    }

    stt_model_header_t hdr = {0};
    memcpy(hdr.magic, STT_MODEL_MAGIC, 4);
    hdr.version = STT_MODEL_VERSION;
    hdr.mfcc_dim = STT_MFCC_DIM;
    strlcpy(hdr.lang, tts_lang_to_code(s_cfg.lang), sizeof(hdr.lang));
    snprintf(hdr.name, sizeof(hdr.name), "SD %s Acoustic STT", tts_lang_to_code(s_cfg.lang));
    hdr.sample_rate = BOARD_AUDIO_SAMPLE_RATE;
    hdr.template_count = s_template_count;

    bool ok = (fwrite(&hdr, 1, sizeof(hdr), f) == sizeof(hdr));
    for (uint32_t i = 0; i < s_template_count && ok; i++) {
        stt_template_hdr_t th = {0};
        strlcpy(th.phrase, s_templates[i].phrase, sizeof(th.phrase));
        th.num_frames = s_templates[i].num_frames;
        size_t fbytes = (size_t)th.num_frames * STT_MFCC_DIM * sizeof(float);
        ok = (fwrite(&th, 1, sizeof(th), f) == sizeof(th)) &&
             (fwrite(s_templates[i].features, 1, fbytes, f) == fbytes);
    }
    fclose(f);

    if (ok) {
        struct stat st = {0};
        if (stat(path, &st) == 0) {
            s_model_size_kb = (uint32_t)((st.st_size + 1023) / 1024);
        }
        s_loaded_from_sd = true;
        strlcpy(s_model_path, path, sizeof(s_model_path));
        snprintf(s_model_filename, sizeof(s_model_filename), "%s.p4stt", tts_lang_to_code(s_cfg.lang));
        strlcpy(s_model_name, hdr.name, sizeof(s_model_name));
        ESP_LOGI(TAG, "Saved STT model %s (%lu templates)", path, (unsigned long)s_template_count);
        return ESP_OK;
    }
    return ESP_FAIL;
}

size_t stt_engine_scan_sd_models(stt_model_info_t *out_list, size_t max_items)
{
    if (!out_list || max_items == 0) return 0;
    DIR *dir = opendir(BOARD_SD_STT_MODEL_DIR);
    if (!dir) return 0;

    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max_items) {
        const char *ext = strrchr(ent->d_name, '.');
        if (!ext || strcmp(ext, ".p4stt") != 0) continue;

        char full[300];
        snprintf(full, sizeof(full), "%s/%.255s", BOARD_SD_STT_MODEL_DIR, ent->d_name);
        FILE *f = fopen(full, "rb");
        if (!f) continue;

        stt_model_header_t hdr;
        bool valid = (fread(&hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
                      memcmp(hdr.magic, STT_MODEL_MAGIC, 4) == 0 &&
                      hdr.version == STT_MODEL_VERSION);
        fclose(f);
        if (!valid) continue;

        struct stat st = {0};
        stt_model_info_t *info = &out_list[count++];
        memset(info, 0, sizeof(*info));
        strlcpy(info->filename, ent->d_name, sizeof(info->filename));
        strlcpy(info->full_path, full, sizeof(info->full_path));
        strlcpy(info->lang, hdr.lang, sizeof(info->lang));
        strlcpy(info->name, hdr.name[0] ? hdr.name : ent->d_name, sizeof(info->name));
        info->template_count = hdr.template_count;
        info->loaded_from_sd = true;
        if (stat(full, &st) == 0) {
            info->file_size_kb = (uint32_t)((st.st_size + 1023) / 1024);
        }
    }
    closedir(dir);
    return count;
}

esp_err_t stt_engine_set_language(tts_lang_t lang)
{
    if (lang >= TTS_LANG_COUNT) lang = TTS_LANG_GSW;
    s_cfg.lang = lang;

    char path[128];
    snprintf(path, sizeof(path), "%s/%s.p4stt", BOARD_SD_STT_MODEL_DIR, tts_lang_to_code(lang));
    if (stt_engine_load_model_file(path) == ESP_OK) {
        return ESP_OK;
    }

    if (s_stt_mutex) xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
    free_templates();
    s_templates = (stt_template_mem_t *)heap_caps_calloc(STT_MAX_TEMPLATES, sizeof(stt_template_mem_t),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_stt_mutex) xSemaphoreGive(s_stt_mutex);
    return ESP_OK;
}

void stt_engine_get_active_model(stt_model_info_t *out_info)
{
    memset(out_info, 0, sizeof(*out_info));
    strlcpy(out_info->lang, tts_lang_to_code(s_cfg.lang), sizeof(out_info->lang));
    if (s_loaded_from_sd) {
        strlcpy(out_info->filename, s_model_filename, sizeof(out_info->filename));
        strlcpy(out_info->full_path, s_model_path, sizeof(out_info->full_path));
        strlcpy(out_info->name, s_model_name, sizeof(out_info->name));
        out_info->template_count = s_template_count;
        out_info->file_size_kb = s_model_size_kb;
        out_info->loaded_from_sd = true;
    } else {
        snprintf(out_info->filename, sizeof(out_info->filename), "%s.p4stt (not created)", tts_lang_to_code(s_cfg.lang));
        snprintf(out_info->name, sizeof(out_info->name), "No SD %s STT model", tts_lang_to_code(s_cfg.lang));
        out_info->template_count = s_template_count;
        out_info->loaded_from_sd = false;
    }
}

void stt_engine_get_config(stt_config_t *out_cfg)
{
    *out_cfg = s_cfg;
}

void stt_engine_set_config(const stt_config_t *cfg)
{
    if (!cfg) return;
    bool lang_changed = (cfg->lang != s_cfg.lang);
    s_cfg = *cfg;
    if (lang_changed) {
        stt_engine_set_language(s_cfg.lang);
    }
}

esp_err_t stt_engine_init(void)
{
    if (!s_stt_mutex) {
        s_stt_mutex = xSemaphoreCreateMutex();
    }
    if (!s_stt_mutex) return ESP_ERR_NO_MEM;
    init_dsp_tables();
    stt_engine_set_language(TTS_LANG_GSW);
    return ESP_OK;
}

/* ============================================================================
 * Voice Activity Detection (VAD) Recording Helper
 * ============================================================================ */
static esp_err_t record_utterance_vad(int16_t *pcm_buf, size_t max_samples,
                                      uint32_t max_ms, stt_level_cb_t level_cb,
                                      size_t *out_samples)
{
    *out_samples = 0;
    const size_t chunk = 480; /* 30 ms @ 16 kHz */
    size_t max_cap = (size_t)(((uint64_t)max_ms * BOARD_AUDIO_SAMPLE_RATE) / 1000ULL);
    if (max_cap > max_samples) max_cap = max_samples;

    /* 1. Quick 180ms ambient noise floor calibration */
    float noise_floor = 0.008f;
    int16_t tmp[480];
    float nf_sum = 0.0f;
    int nf_cnt = 0;
    for (int i = 0; i < 6 && !s_stop_req; i++) {
        size_t got = 0;
        float rms = 0.0f;
        if (board_audio_read_mic_mono(tmp, chunk, &got, &rms) == ESP_OK) {
            nf_sum += rms;
            nf_cnt++;
            if (level_cb) level_cb(rms, false, "Calibrating mic...");
        }
    }
    if (nf_cnt > 0) {
        noise_floor = nf_sum / (float)nf_cnt;
    }
    float vad_thresh = fmaxf(noise_floor * 2.4f, 0.018f);

    bool speech_started = false;
    int silence_chunks = 0;
    int wait_chunks = 0;
    size_t recorded = 0;

    while (recorded + chunk <= max_cap && !s_stop_req) {
        size_t got = 0;
        float rms = 0.0f;
        esp_err_t err = board_audio_read_mic_mono(tmp, chunk, &got, &rms);
        if (err != ESP_OK || got == 0) {
            break;
        }

        bool is_speech = (rms >= vad_thresh);
        if (!speech_started) {
            if (is_speech) {
                speech_started = true;
                silence_chunks = 0;
                memcpy(pcm_buf + recorded, tmp, got * sizeof(int16_t));
                recorded += got;
                if (level_cb) level_cb(rms, true, "Listening (speech detected)...");
            } else {
                wait_chunks++;
                if (level_cb) level_cb(rms, false, "Speak now...");
                if (wait_chunks > (int)(max_ms / 30U)) {
                    break;
                }
            }
        } else {
            memcpy(pcm_buf + recorded, tmp, got * sizeof(int16_t));
            recorded += got;
            if (is_speech) {
                silence_chunks = 0;
                if (level_cb) level_cb(rms, true, "Recording speech...");
            } else {
                silence_chunks++;
                if (level_cb) level_cb(rms, false, "Finishing...");
                /* Stop after ~660 ms of trailing silence */
                if (silence_chunks >= 22 && recorded > BOARD_AUDIO_SAMPLE_RATE / 4U) {
                    break;
                }
            }
        }
    }

    /* Trim trailing silence (keep 120 ms tail) */
    if (silence_chunks > 4) {
        size_t trim = (size_t)(silence_chunks - 4) * chunk;
        if (recorded > trim + STT_FRAME_LEN) {
            recorded -= trim;
        }
    }

    *out_samples = recorded;
    return (recorded >= STT_FRAME_LEN) ? ESP_OK : ESP_ERR_TIMEOUT;
}

/* ============================================================================
 * Optional LAN Neural Whisper STT Bridge (POST 16kHz WAV -> UTF-8 text)
 * ============================================================================ */
static esp_err_t try_lan_whisper_stt(const int16_t *pcm, size_t sample_count,
                                     char *out_text, size_t out_size)
{
    board_wifi_status_t wst;
    board_wifi_get_status(&wst);
    if (!wst.connected || s_cfg.lan_host[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    size_t data_bytes = sample_count * sizeof(int16_t);
    size_t wav_bytes = 44 + data_bytes;
    uint8_t *wav = (uint8_t *)heap_caps_malloc(wav_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!wav) return ESP_ERR_NO_MEM;

    uint32_t chunk_size = 36U + (uint32_t)data_bytes;
    uint32_t fmt_size = 16U;
    uint16_t audio_fmt = 1U;
    uint16_t channels = 1U;
    uint32_t sr = BOARD_AUDIO_SAMPLE_RATE;
    uint32_t byte_rate = sr * 2U;
    uint16_t block_align = 2U;
    uint16_t bps = 16U;
    uint32_t dsize = (uint32_t)data_bytes;

    memcpy(wav + 0, "RIFF", 4);
    memcpy(wav + 4, &chunk_size, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    memcpy(wav + 16, &fmt_size, 4);
    memcpy(wav + 20, &audio_fmt, 2);
    memcpy(wav + 22, &channels, 2);
    memcpy(wav + 24, &sr, 4);
    memcpy(wav + 28, &byte_rate, 4);
    memcpy(wav + 32, &block_align, 2);
    memcpy(wav + 34, &bps, 2);
    memcpy(wav + 36, "data", 4);
    memcpy(wav + 40, &dsize, 4);
    memcpy(wav + 44, pcm, data_bytes);

    char url[160];
    snprintf(url, sizeof(url), "http://%s:%u/stt?lang=%s",
             s_cfg.lan_host, (unsigned)s_cfg.lan_port, tts_lang_to_code(s_cfg.lang));

    esp_http_client_config_t hcfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 15000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) {
        heap_caps_free(wav);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(client, "Content-Type", "audio/wav");
    esp_err_t err = esp_http_client_open(client, (int)wav_bytes);
    if (err == ESP_OK) {
        size_t sent = 0;
        while (sent < wav_bytes) {
            int w = esp_http_client_write(client, (const char *)(wav + sent), (int)(wav_bytes - sent));
            if (w <= 0) {
                err = ESP_FAIL;
                break;
            }
            sent += (size_t)w;
        }
    }
    heap_caps_free(wav);

    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (status == 200) {
            int r = esp_http_client_read(client, out_text, (int)(out_size - 1));
            if (r > 0) {
                out_text[r] = '\0';
                while (r > 0 && (out_text[r - 1] == '\n' || out_text[r - 1] == '\r')) {
                    out_text[--r] = '\0';
                }
            } else {
                err = ESP_FAIL;
            }
        } else {
            err = ESP_FAIL;
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

esp_err_t stt_engine_listen_and_recognize(uint32_t max_record_ms,
                                          stt_level_cb_t level_cb,
                                          stt_result_t *out_result)
{
    if (!out_result) return ESP_ERR_INVALID_ARG;
    memset(out_result, 0, sizeof(*out_result));

    if (!board_audio_is_ready()) return ESP_ERR_INVALID_STATE;
    if (!s_stt_mutex) stt_engine_init();
    if (xSemaphoreTake(s_stt_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return ESP_ERR_TIMEOUT;

    s_busy = true;
    s_stop_req = false;

    int16_t *pcm = (int16_t *)heap_caps_malloc(STT_MAX_REC_SAMPLES * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) {
        s_busy = false;
        xSemaphoreGive(s_stt_mutex);
        return ESP_ERR_NO_MEM;
    }

    size_t sample_count = 0;
    esp_err_t err = record_utterance_vad(pcm, STT_MAX_REC_SAMPLES, max_record_ms, level_cb, &sample_count);
    if (err != ESP_OK || sample_count < STT_FRAME_LEN) {
        heap_caps_free(pcm);
        s_busy = false;
        xSemaphoreGive(s_stt_mutex);
        return ESP_ERR_TIMEOUT;
    }

    out_result->duration_ms = (uint32_t)((sample_count * 1000ULL) / BOARD_AUDIO_SAMPLE_RATE);

    if (s_cfg.save_last_wav) {
        (void)board_audio_save_wav_file(BOARD_SD_RECORDINGS_DIR "/last_stt.wav",
                                        pcm, sample_count, BOARD_AUDIO_SAMPLE_RATE);
    }

    /* 1. Optional LAN Neural Whisper STT (unconstrained Swiss German / German / English) */
    if (s_cfg.use_lan_bridge) {
        if (level_cb) level_cb(0.0f, false, "Transcribing via LAN Whisper...");
        if (try_lan_whisper_stt(pcm, sample_count, out_result->text, sizeof(out_result->text)) == ESP_OK &&
            out_result->text[0] != '\0') {
            out_result->confidence = 0.95f;
            out_result->from_lan_whisper = true;
            heap_caps_free(pcm);
            s_busy = false;
            xSemaphoreGive(s_stt_mutex);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "LAN Whisper STT unavailable; falling back to offline SD MFCC-DTW model");
    }

    /* 2. Offline SD-Card MFCC-DTW Acoustic Recognizer */
    if (level_cb) level_cb(0.0f, false, "Running offline MFCC-DTW...");
    float *feats = NULL;
    uint16_t n_frames = 0;
    err = extract_mfcc(pcm, sample_count, &feats, &n_frames);
    heap_caps_free(pcm);

    if (err != ESP_OK) {
        s_busy = false;
        xSemaphoreGive(s_stt_mutex);
        return err;
    }

    if (s_template_count == 0 || !s_templates) {
        snprintf(out_result->text, sizeof(out_result->text),
                 "[No %s STT templates yet — tap Enroll or load /sdcard/models/stt/%s.p4stt]",
                 tts_lang_to_code(s_cfg.lang), tts_lang_to_code(s_cfg.lang));
        out_result->confidence = 0.0f;
        heap_caps_free(feats);
        s_busy = false;
        xSemaphoreGive(s_stt_mutex);
        return ESP_OK;
    }

    float best_dist = 1e9f;
    int best_idx = -1;
    for (uint32_t i = 0; i < s_template_count; i++) {
        float d = compute_dtw_distance(feats, n_frames, s_templates[i].features, s_templates[i].num_frames);
        if (d < best_dist) {
            best_dist = d;
            best_idx = (int)i;
        }
    }
    heap_caps_free(feats);

    if (best_idx >= 0) {
        strlcpy(out_result->text, s_templates[best_idx].phrase, sizeof(out_result->text));
        /* Convert normalized CMVN DTW distance (typically 0.9..2.6) to confidence [0..1] */
        float conf = 1.0f - (best_dist - 0.85f) / 1.85f;
        if (conf < 0.05f) conf = 0.05f;
        if (conf > 0.99f) conf = 0.99f;
        out_result->confidence = conf;
        ESP_LOGI(TAG, "Offline STT match: '%s' (dist=%.3f, conf=%.0f%%)",
                 out_result->text, best_dist, conf * 100.0f);
    }

    s_busy = false;
    xSemaphoreGive(s_stt_mutex);
    return ESP_OK;
}

esp_err_t stt_engine_enroll_phrase(const char *phrase_utf8,
                                   uint32_t max_record_ms,
                                   stt_level_cb_t level_cb)
{
    if (!phrase_utf8 || phrase_utf8[0] == '\0') return ESP_ERR_INVALID_ARG;
    if (!board_audio_is_ready()) return ESP_ERR_INVALID_STATE;
    if (!s_stt_mutex) stt_engine_init();
    if (xSemaphoreTake(s_stt_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return ESP_ERR_TIMEOUT;

    if (!s_templates) {
        s_templates = (stt_template_mem_t *)heap_caps_calloc(STT_MAX_TEMPLATES, sizeof(stt_template_mem_t),
                                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_templates || s_template_count >= STT_MAX_TEMPLATES) {
        xSemaphoreGive(s_stt_mutex);
        return ESP_ERR_NO_MEM;
    }

    s_busy = true;
    s_stop_req = false;

    int16_t *pcm = (int16_t *)heap_caps_malloc(STT_MAX_REC_SAMPLES * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) {
        s_busy = false;
        xSemaphoreGive(s_stt_mutex);
        return ESP_ERR_NO_MEM;
    }

    size_t sample_count = 0;
    esp_err_t err = record_utterance_vad(pcm, STT_MAX_REC_SAMPLES, max_record_ms, level_cb, &sample_count);
    if (err != ESP_OK || sample_count < STT_FRAME_LEN) {
        heap_caps_free(pcm);
        s_busy = false;
        xSemaphoreGive(s_stt_mutex);
        return ESP_ERR_TIMEOUT;
    }

    if (level_cb) level_cb(0.0f, false, "Extracting MFCC & saving to SD...");

    float *feats = NULL;
    uint16_t n_frames = 0;
    err = extract_mfcc(pcm, sample_count, &feats, &n_frames);
    heap_caps_free(pcm);

    if (err == ESP_OK) {
        strlcpy(s_templates[s_template_count].phrase, phrase_utf8, sizeof(s_templates[0].phrase));
        s_templates[s_template_count].num_frames = n_frames;
        s_templates[s_template_count].features = feats;
        s_template_count++;
        err = save_active_model_to_sd();
    }

    s_busy = false;
    xSemaphoreGive(s_stt_mutex);
    return err;
}

void stt_engine_stop(void)
{
    s_stop_req = true;
}

bool stt_engine_is_busy(void)
{
    return s_busy;
}
