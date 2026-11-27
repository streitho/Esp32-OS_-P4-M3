#include "board_audio.h"
#include "board_i2c.h"
#include "board_pins.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8311_codec.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

static const char *TAG = "board_audio";

#define AUDIO_TWO_PI        6.28318530718f
#define AUDIO_CHUNK_FRAMES  256

static i2s_chan_handle_t s_tx_chan = NULL;
static i2s_chan_handle_t s_rx_chan = NULL;
static esp_codec_dev_handle_t s_codec_dev = NULL;
static SemaphoreHandle_t s_tx_mutex = NULL;
static SemaphoreHandle_t s_rx_mutex = NULL;

static int s_volume = 70;
static float s_mic_gain_db = 24.0f;
static volatile bool s_stop_playback = false;
static volatile bool s_is_playing = false;

static void flush_tx_silence(void)
{
    if (!s_codec_dev) {
        return;
    }
    int16_t zeros[AUDIO_CHUNK_FRAMES * 2];
    memset(zeros, 0, sizeof(zeros));
    esp_codec_dev_write(s_codec_dev, zeros, sizeof(zeros));
}

esp_err_t board_audio_init(void)
{
    if (s_codec_dev != NULL) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(board_i2c_init(), TAG, "I2C init failed");

    if (!s_tx_mutex) {
        s_tx_mutex = xSemaphoreCreateMutex();
    }
    if (!s_rx_mutex) {
        s_rx_mutex = xSemaphoreCreateMutex();
    }
    ESP_RETURN_ON_FALSE(s_tx_mutex && s_rx_mutex, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    /* 1. Initialize I2S full-duplex standard mode at 16 kHz */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(BOARD_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan), TAG, "i2s_new_channel failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(BOARD_AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_I2S_MCLK_GPIO,
            .bclk = BOARD_I2S_SCLK_GPIO,
            .ws = BOARD_I2S_LCLK_GPIO,
            .dout = BOARD_I2S_DOUT_GPIO,
            .din = BOARD_I2S_DIN_GPIO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_chan, &std_cfg), TAG, "I2S TX init failed");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_chan, &std_cfg), TAG, "I2S RX init failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_chan), TAG, "I2S TX enable failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_chan), TAG, "I2S RX enable failed");

    /* 2. Configure ES8311 codec over shared I2C + NS4150 PA on GPIO 11 */
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = BOARD_I2S_PORT,
        .tx_handle = s_tx_chan,
        .rx_handle = s_rx_chan,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    ESP_RETURN_ON_FALSE(data_if != NULL, ESP_FAIL, TAG, "audio_codec_new_i2s_data failed");

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = BOARD_I2C_PORT,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = board_i2c_get_bus(),
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    ESP_RETURN_ON_FALSE(ctrl_if != NULL, ESP_FAIL, TAG, "audio_codec_new_i2c_ctrl failed");

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = BOARD_AUDIO_PA_GPIO,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = {
            .pa_voltage = 5.0f,
            .codec_dac_voltage = 3.3f,
        },
    };
    const audio_codec_if_t *es8311_if = es8311_codec_new(&es8311_cfg);
    ESP_RETURN_ON_FALSE(es8311_if != NULL, ESP_FAIL, TAG, "es8311_codec_new failed");

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = es8311_if,
        .data_if = data_if,
    };
    s_codec_dev = esp_codec_dev_new(&dev_cfg);
    ESP_RETURN_ON_FALSE(s_codec_dev != NULL, ESP_FAIL, TAG, "esp_codec_dev_new failed");

    esp_codec_dev_sample_info_t fs = {
        .sample_rate = BOARD_AUDIO_SAMPLE_RATE,
        .channel = 2,
        .bits_per_sample = 16,
    };
    ESP_RETURN_ON_ERROR(esp_codec_dev_open(s_codec_dev, &fs), TAG, "esp_codec_dev_open failed");

    s_volume = CONFIG_STARTER_DEFAULT_VOLUME;
    s_mic_gain_db = (float)CONFIG_STARTER_DEFAULT_MIC_GAIN_DB;
    ESP_RETURN_ON_ERROR(esp_codec_dev_set_out_vol(s_codec_dev, s_volume), TAG, "set volume failed");
    (void)esp_codec_dev_set_in_gain(s_codec_dev, s_mic_gain_db);

    ESP_LOGI(TAG, "ES8311 full-duplex audio ready (%u Hz, vol=%d%%, mic=%.0f dB, PA GPIO=%d)",
             (unsigned)BOARD_AUDIO_SAMPLE_RATE, s_volume, s_mic_gain_db, BOARD_AUDIO_PA_GPIO);
    return ESP_OK;
}

bool board_audio_is_ready(void)
{
    return s_codec_dev != NULL;
}

esp_err_t board_audio_set_volume(int volume_percent)
{
    if (volume_percent < 0) volume_percent = 0;
    if (volume_percent > 100) volume_percent = 100;
    s_volume = volume_percent;
    if (s_codec_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_codec_dev_set_out_vol(s_codec_dev, s_volume);
}

int board_audio_get_volume(void)
{
    return s_volume;
}

esp_err_t board_audio_set_mic_gain(float gain_db)
{
    if (gain_db < 0.0f) gain_db = 0.0f;
    if (gain_db > 42.0f) gain_db = 42.0f;
    s_mic_gain_db = gain_db;
    if (s_codec_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_codec_dev_set_in_gain(s_codec_dev, s_mic_gain_db);
}

float board_audio_get_mic_gain(void)
{
    return s_mic_gain_db;
}

void board_audio_stop_playback(void)
{
    s_stop_playback = true;
}

bool board_audio_is_playing(void)
{
    return s_is_playing;
}

esp_err_t board_audio_play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    if (s_codec_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    s_stop_playback = false;
    s_is_playing = true;

    const size_t total_frames = (BOARD_AUDIO_SAMPLE_RATE * duration_ms) / 1000U;
    int16_t buf[AUDIO_CHUNK_FRAMES * 2];
    esp_err_t err = ESP_OK;

    size_t sent = 0;
    while (sent < total_frames && !s_stop_playback) {
        size_t n = total_frames - sent;
        if (n > AUDIO_CHUNK_FRAMES) {
            n = AUDIO_CHUNK_FRAMES;
        }
        for (size_t i = 0; i < n; i++) {
            size_t idx = sent + i;
            float env = 1.0f;
            const size_t fade = BOARD_AUDIO_SAMPLE_RATE / 100U;
            if (idx < fade) {
                env = (float)idx / (float)fade;
            } else if (total_frames - idx < fade) {
                env = (float)(total_frames - idx) / (float)fade;
            }
            float s = sinf(AUDIO_TWO_PI * (float)freq_hz * (float)idx / (float)BOARD_AUDIO_SAMPLE_RATE);
            int16_t sample = (int16_t)(s * env * 14000.0f);
            buf[i * 2] = sample;
            buf[i * 2 + 1] = sample;
        }
        err = esp_codec_dev_write(s_codec_dev, buf, (int)(n * 2 * sizeof(int16_t)));
        if (err != ESP_OK) {
            break;
        }
        sent += n;
    }

    flush_tx_silence();
    s_is_playing = false;
    xSemaphoreGive(s_tx_mutex);
    return err;
}

esp_err_t board_audio_play_pcm_mono(const int16_t *samples, size_t sample_count, uint32_t sample_rate)
{
    if (s_codec_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!samples || sample_count == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (sample_rate == 0) {
        sample_rate = BOARD_AUDIO_SAMPLE_RATE;
    }

    if (xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    s_stop_playback = false;
    s_is_playing = true;

    int16_t stereo_buf[AUDIO_CHUNK_FRAMES * 2];
    esp_err_t err = ESP_OK;

    if (sample_rate == BOARD_AUDIO_SAMPLE_RATE) {
        size_t pos = 0;
        while (pos < sample_count && !s_stop_playback) {
            size_t n = sample_count - pos;
            if (n > AUDIO_CHUNK_FRAMES) {
                n = AUDIO_CHUNK_FRAMES;
            }
            for (size_t i = 0; i < n; i++) {
                int16_t v = samples[pos + i];
                stereo_buf[i * 2] = v;
                stereo_buf[i * 2 + 1] = v;
            }
            err = esp_codec_dev_write(s_codec_dev, stereo_buf, (int)(n * 2 * sizeof(int16_t)));
            if (err != ESP_OK) {
                break;
            }
            pos += n;
        }
    } else {
        /* Linear resampling to 16 kHz output */
        const double step = (double)sample_rate / (double)BOARD_AUDIO_SAMPLE_RATE;
        const size_t out_total = (size_t)((double)sample_count / step);
        double src_pos = 0.0;
        size_t out_idx = 0;
        while (out_idx < out_total && !s_stop_playback) {
            size_t n = out_total - out_idx;
            if (n > AUDIO_CHUNK_FRAMES) {
                n = AUDIO_CHUNK_FRAMES;
            }
            for (size_t i = 0; i < n; i++) {
                size_t i0 = (size_t)src_pos;
                size_t i1 = (i0 + 1 < sample_count) ? (i0 + 1) : (sample_count - 1);
                float frac = (float)(src_pos - (double)i0);
                float val = (float)samples[i0] * (1.0f - frac) + (float)samples[i1] * frac;
                int16_t v = (int16_t)val;
                stereo_buf[i * 2] = v;
                stereo_buf[i * 2 + 1] = v;
                src_pos += step;
            }
            err = esp_codec_dev_write(s_codec_dev, stereo_buf, (int)(n * 2 * sizeof(int16_t)));
            if (err != ESP_OK) {
                break;
            }
            out_idx += n;
        }
    }

    flush_tx_silence();
    s_is_playing = false;
    xSemaphoreGive(s_tx_mutex);
    return err;
}

typedef struct __attribute__((packed)) {
    char riff[4];
    uint32_t chunk_size;
    char wave[4];
} wav_riff_hdr_t;

typedef struct __attribute__((packed)) {
    char id[4];
    uint32_t size;
} wav_subchunk_hdr_t;

typedef struct __attribute__((packed)) {
    uint16_t audio_format;
    uint16_t num_channels;
    uint32_t sample_rate;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
} wav_fmt_chunk_t;

esp_err_t board_audio_play_wav_file(const char *wav_path)
{
    if (!wav_path || s_codec_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    FILE *f = fopen(wav_path, "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }

    wav_riff_hdr_t riff;
    if (fread(&riff, 1, sizeof(riff), f) != sizeof(riff) ||
        memcmp(riff.riff, "RIFF", 4) != 0 || memcmp(riff.wave, "WAVE", 4) != 0) {
        fclose(f);
        return ESP_ERR_INVALID_ARG;
    }

    wav_fmt_chunk_t fmt = {0};
    bool has_fmt = false;
    uint32_t data_bytes = 0;

    wav_subchunk_hdr_t sub;
    while (fread(&sub, 1, sizeof(sub), f) == sizeof(sub)) {
        if (memcmp(sub.id, "fmt ", 4) == 0 && sub.size >= sizeof(fmt)) {
            if (fread(&fmt, 1, sizeof(fmt), f) != sizeof(fmt)) {
                break;
            }
            if (sub.size > sizeof(fmt)) {
                fseek(f, (long)(sub.size - sizeof(fmt)), SEEK_CUR);
            }
            has_fmt = true;
        } else if (memcmp(sub.id, "data", 4) == 0) {
            data_bytes = sub.size;
            break;
        } else {
            fseek(f, (long)sub.size, SEEK_CUR);
        }
    }

    if (!has_fmt || fmt.audio_format != 1 || fmt.bits_per_sample != 16 || data_bytes == 0) {
        fclose(f);
        return ESP_ERR_NOT_SUPPORTED;
    }

    size_t num_frames = data_bytes / (fmt.num_channels * sizeof(int16_t));
    int16_t *mono = (int16_t *)malloc(num_frames * sizeof(int16_t));
    if (!mono) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }

    if (fmt.num_channels == 1) {
        size_t got = fread(mono, sizeof(int16_t), num_frames, f);
        num_frames = got;
    } else {
        int16_t frame[2];
        size_t i = 0;
        for (; i < num_frames; i++) {
            if (fread(frame, sizeof(int16_t), 2, f) != 2) {
                break;
            }
            mono[i] = (int16_t)(((int32_t)frame[0] + (int32_t)frame[1]) / 2);
        }
        num_frames = i;
    }
    fclose(f);

    esp_err_t err = board_audio_play_pcm_mono(mono, num_frames, fmt.sample_rate);
    free(mono);
    return err;
}

esp_err_t board_audio_read_mic_mono(int16_t *out_samples, size_t max_samples,
                                    size_t *out_read, float *out_rms)
{
    if (out_read) *out_read = 0;
    if (out_rms) *out_rms = 0.0f;
    if (s_codec_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!out_samples || max_samples == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(s_rx_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    int16_t stereo_tmp[AUDIO_CHUNK_FRAMES * 2];
    size_t total_got = 0;
    double sum_sq = 0.0;
    esp_err_t err = ESP_OK;

    while (total_got < max_samples) {
        size_t chunk = max_samples - total_got;
        if (chunk > AUDIO_CHUNK_FRAMES) {
            chunk = AUDIO_CHUNK_FRAMES;
        }
        int bytes = (int)(chunk * 2 * sizeof(int16_t));
        err = esp_codec_dev_read(s_codec_dev, stereo_tmp, bytes);
        if (err != ESP_OK) {
            break;
        }
        for (size_t i = 0; i < chunk; i++) {
            /* ES8311 ADC is mono duplicated or L-channel active; mix L/R safely */
            int32_t l = stereo_tmp[i * 2];
            int32_t r = stereo_tmp[i * 2 + 1];
            int16_t m = (abs((int)l) >= abs((int)r)) ? (int16_t)l : (int16_t)r;
            out_samples[total_got + i] = m;
            double norm = (double)m / 32768.0;
            sum_sq += norm * norm;
        }
        total_got += chunk;
    }

    xSemaphoreGive(s_rx_mutex);

    if (out_read) {
        *out_read = total_got;
    }
    if (out_rms && total_got > 0) {
        *out_rms = (float)sqrt(sum_sq / (double)total_got);
    }
    return err;
}

esp_err_t board_audio_save_wav_file(const char *wav_path, const int16_t *samples,
                                    size_t sample_count, uint32_t sample_rate)
{
    if (!wav_path || !samples || sample_count == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    FILE *f = fopen(wav_path, "wb");
    if (!f) {
        return ESP_FAIL;
    }

    uint32_t data_size = (uint32_t)(sample_count * sizeof(int16_t));
    wav_riff_hdr_t riff = {
        .riff = {'R', 'I', 'F', 'F'},
        .chunk_size = 36U + data_size,
        .wave = {'W', 'A', 'V', 'E'},
    };
    wav_subchunk_hdr_t fmt_hdr = {
        .id = {'f', 'm', 't', ' '},
        .size = sizeof(wav_fmt_chunk_t),
    };
    wav_fmt_chunk_t fmt = {
        .audio_format = 1,
        .num_channels = 1,
        .sample_rate = sample_rate,
        .byte_rate = sample_rate * sizeof(int16_t),
        .block_align = sizeof(int16_t),
        .bits_per_sample = 16,
    };
    wav_subchunk_hdr_t data_hdr = {
        .id = {'d', 'a', 't', 'a'},
        .size = data_size,
    };

    bool ok = fwrite(&riff, 1, sizeof(riff), f) == sizeof(riff) &&
              fwrite(&fmt_hdr, 1, sizeof(fmt_hdr), f) == sizeof(fmt_hdr) &&
              fwrite(&fmt, 1, sizeof(fmt), f) == sizeof(fmt) &&
              fwrite(&data_hdr, 1, sizeof(data_hdr), f) == sizeof(data_hdr) &&
              fwrite(samples, sizeof(int16_t), sample_count, f) == sample_count;
    fclose(f);
    return ok ? ESP_OK : ESP_FAIL;
}
