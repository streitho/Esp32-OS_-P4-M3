#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BOARD_AUDIO_SAMPLE_RATE 16000U

esp_err_t board_audio_init(void);
bool board_audio_is_ready(void);

esp_err_t board_audio_set_volume(int volume_percent);
int board_audio_get_volume(void);

esp_err_t board_audio_set_mic_gain(float gain_db);
float board_audio_get_mic_gain(void);

esp_err_t board_audio_play_tone(uint32_t freq_hz, uint32_t duration_ms);

/* Plays mono 16-bit PCM (linearly resampled to 16 kHz if sample_rate != 16000).
 * Thread-safe and interruptible via board_audio_stop_playback(). */
esp_err_t board_audio_play_pcm_mono(const int16_t *samples, size_t sample_count, uint32_t sample_rate);
void board_audio_stop_playback(void);
bool board_audio_is_playing(void);

/* Plays a 16-bit PCM mono/stereo WAV file from /sdcard */
esp_err_t board_audio_play_wav_file(const char *wav_path);

/* Reads mono 16-bit PCM frames from the ES8311 microphone at 16 kHz.
 * Returns normalized RMS energy [0.0..1.0] in *out_rms if non-NULL. */
esp_err_t board_audio_read_mic_mono(int16_t *out_samples, size_t max_samples,
                                    size_t *out_read, float *out_rms);

/* Saves mono 16-bit PCM as a standard RIFF/WAV file (e.g., /sdcard/recordings/...) */
esp_err_t board_audio_save_wav_file(const char *wav_path, const int16_t *samples,
                                    size_t sample_count, uint32_t sample_rate);

#ifdef __cplusplus
}
#endif
