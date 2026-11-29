#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    REMOTE_CODEC_HW_JPEG_TILES = 0, /* 100% HW-accelerated JPEG decoder + 16px dirty-region tiles */
    REMOTE_CODEC_H264_SW       = 1, /* H.264 Baseline stream (ffmpeg libx264 -> esp_h264_dec_sw) */
} remote_codec_t;

typedef void (*remote_display_status_cb_t)(const char *status_text, bool connected);

esp_err_t remote_display_start(const char *host, uint16_t port, remote_display_status_cb_t status_cb);
/** Start direct USB-CDC stream over the ESP32-P4 built-in USB-Serial/JTAG (303a:1001) port (no Wi-Fi needed). */
esp_err_t remote_display_start_usb(remote_display_status_cb_t status_cb);
void remote_display_stop(void);
bool remote_display_is_running(void);
bool remote_display_is_usb_mode(void);

/** Select preferred stream codec (can also be toggled live while streaming). */
void remote_display_set_codec(remote_codec_t codec);
remote_codec_t remote_display_get_codec(void);

/* USB HID forwarding helpers (called by board_usb_hid when remote session is active) */
bool remote_display_point_is_over_exit(int32_t x, int32_t y);
void remote_display_send_mouse_move(int32_t x, int32_t y, uint8_t buttons_mask);
void remote_display_send_mouse_button(uint8_t x11_button, bool pressed, int32_t x, int32_t y);
void remote_display_send_mouse_wheel(int8_t wheel_delta, int32_t x, int32_t y);
void remote_display_send_key(uint8_t hid_usage, uint8_t hid_mods, bool pressed);

#ifdef __cplusplus
}
#endif
