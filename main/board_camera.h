#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BOARD_CAM_PREVIEW_W 320
#define BOARD_CAM_PREVIEW_H 240

typedef struct {
    bool initialized;
    bool streaming;
    bool http_running;
    uint16_t sensor_w;
    uint16_t sensor_h;
    uint16_t http_port;
    uint32_t fps;
    uint32_t captures_saved;
    char status_msg[96];
} board_camera_status_t;

typedef void (*board_camera_frame_cb_t)(const uint8_t *rgb565_buf, uint16_t w, uint16_t h, uint32_t fps);

esp_err_t board_camera_init(void);
esp_err_t board_camera_start(board_camera_frame_cb_t preview_cb);
void board_camera_stop(void);

/* Captures next camera frame as HW-encoded JPEG to /sdcard/captures/cam_XXXX.jpg */
esp_err_t board_camera_capture_to_sd(char *out_path, size_t out_path_size);

/* Starts/stops HTTP MJPEG stream server at http://<ip>:<port>/stream */
esp_err_t board_camera_start_http_server(uint16_t port);
void board_camera_stop_http_server(void);

void board_camera_get_status(board_camera_status_t *out_status);

#ifdef __cplusplus
}
#endif
