#include "board_audio.h"
#include "board_i2c.h"
#include "board_pins.h"

#include <math.h>
#include <stdlib.h>
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8311_codec.h"
#include "esp_log.h"

static const char *TAG = "board_audio";

#define AUDIO_SAMPLE_RATE   16000
#define AUDIO_TWO_PI        6.28318530718f

static i2s_chan_handle_t s_tx_chan = NULL;
static i2s_chan_handle_t s_rx_chan = NULL;
static esp_codec_dev_handle_t s_codec_dev = NULL;
static int s_volume = 65;

esp_err_t board_audio_init(void)
{
    if (s_codec_dev != NULL) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(board_i2c_init(), TAG, "I2C init failed");

    /* 1. Initialize I2S full-duplex standard mode */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(BOARD_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan), TAG, "i2s_new_channel failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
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
        .sample_rate = AUDIO_SAMPLE_RATE,
        .channel = 2,
        .bits_per_sample = 16,
    };
    ESP_RETURN_ON_ERROR(esp_codec_dev_open(s_codec_dev, &fs), TAG, "esp_codec_dev_open failed");
    ESP_RETURN_ON_ERROR(esp_codec_dev_set_out_vol(s_codec_dev, s_volume), TAG, "set volume failed");

    ESP_LOGI(TAG, "ES8311 audio codec initialized (PA GPIO=%d)", BOARD_AUDIO_PA_GPIO);
    return ESP_OK;
}

bool board_audio_is_ready(void)
{
    return s_codec_dev != NULL;
}

esp_err_t board_audio_set_volume(int volume_percent)
{
    if (volume_percent < 0) {
        volume_percent = 0;
    }
    if (volume_percent > 100) {
        volume_percent = 100;
    }
    s_volume = volume_percent;
    if (s_codec_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_codec_dev_set_out_vol(s_codec_dev, s_volume);
}

esp_err_t board_audio_play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    if (s_codec_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const size_t total_frames = (AUDIO_SAMPLE_RATE * duration_ms) / 1000U;
    const size_t chunk_frames = 256;
    int16_t buf[256 * 2];

    size_t sent = 0;
    while (sent < total_frames) {
        size_t n = total_frames - sent;
        if (n > chunk_frames) {
            n = chunk_frames;
        }
        for (size_t i = 0; i < n; i++) {
            size_t idx = sent + i;
            /* Short 10ms fade-in/out envelope to prevent clicks */
            float env = 1.0f;
            const size_t fade = AUDIO_SAMPLE_RATE / 100;
            if (idx < fade) {
                env = (float)idx / (float)fade;
            } else if (total_frames - idx < fade) {
                env = (float)(total_frames - idx) / (float)fade;
            }
            float s = sinf(AUDIO_TWO_PI * (float)freq_hz * (float)idx / (float)AUDIO_SAMPLE_RATE);
            int16_t sample = (int16_t)(s * env * 14000.0f);
            buf[i * 2] = sample;
            buf[i * 2 + 1] = sample;
        }
        ESP_RETURN_ON_ERROR(esp_codec_dev_write(s_codec_dev, buf, (int)(n * 2 * sizeof(int16_t))), TAG, "codec write failed");
        sent += n;
    }

    /* Flush silence to clear DMA ring */
    for (size_t i = 0; i < chunk_frames * 2; i++) {
        buf[i] = 0;
    }
    esp_codec_dev_write(s_codec_dev, buf, sizeof(buf));
    return ESP_OK;
}
