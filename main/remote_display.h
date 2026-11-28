#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*remote_display_status_cb_t)(const char *status_text, bool connected);

esp_err_t remote_display_start(const char *host, uint16_t port, remote_display_status_cb_t status_cb);
void remote_display_stop(void);
bool remote_display_is_running(void);

/* USB HID forwarding helpers (called by board_usb_hid when remote session is active) */
bool remote_display_point_is_over_exit(int32_t x, int32_t y);
void remote_display_send_mouse_move(int32_t x, int32_t y, uint8_t buttons_mask);
void remote_display_send_mouse_button(uint8_t x11_button, bool pressed, int32_t x, int32_t y);
void remote_display_send_mouse_wheel(int8_t wheel_delta, int32_t x, int32_t y);
void remote_display_send_key(uint8_t hid_usage, uint8_t hid_mods, bool pressed);

#ifdef __cplusplus
}
#endif
