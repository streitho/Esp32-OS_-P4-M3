#include "board_camera.h"
#include "board_i2c.h"
#include "board_pins.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "driver/jpeg_encode.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#if defined(CONFIG_ESP_VIDEO_ENABLE_MIPI_CSI_VIDEO_DEVICE)
#include "linux/videodev2.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#ifndef MAP_FAILED
#define MAP_FAILED ((void *)-1)
#endif
#endif

static const char *TAG = "board_camera";

#define CAM_MMAP_BUFFERS    2
#define CAM_JPEG_OUT_BYTES  (256 * 1024)

static board_camera_status_t s_status = {
    .status_msg = "Idle (connect MIPI-CSI camera & tap Start)",
};
static board_camera_frame_cb_t s_preview_cb = NULL;
static volatile bool s_stop_req = false;
static SemaphoreHandle_t s_jpeg_mutex = NULL;

static uint8_t *s_preview_buf = NULL; /* 320x240 RGB565 in PSRAM */
static jpeg_encoder_handle_t s_jpeg_enc = NULL;
static uint8_t *s_jpeg_in_buf = NULL;
static size_t s_jpeg_in_cap = 0;
static uint8_t *s_jpeg_out_buf = NULL;
static size_t s_jpeg_out_cap = 0;
static uint8_t *s_latest_jpg = NULL;
static uint32_t s_latest_jpg_len = 0;
static httpd_handle_t s_httpd = NULL;

#if defined(CONFIG_ESP_VIDEO_ENABLE_MIPI_CSI_VIDEO_DEVICE)
static bool s_video_inited = false;
#endif

static esp_err_t ensure_jpeg_encoder(size_t frame_bytes)
{
    if (!s_jpeg_mutex) {
        s_jpeg_mutex = xSemaphoreCreateMutex();
    }
    if (!s_jpeg_mutex) return ESP_ERR_NO_MEM;

    if (!s_jpeg_enc) {
        const jpeg_encode_engine_cfg_t eng_cfg = {
            .intr_priority = 0,
            .timeout_ms = 200,
        };
        esp_err_t err = jpeg_new_encoder_engine(&eng_cfg, &s_jpeg_enc);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "jpeg_new_encoder_engine failed: %s", esp_err_to_name(err));
            return err;
        }
    }

    if (!s_jpeg_in_buf || s_jpeg_in_cap < frame_bytes) {
        if (s_jpeg_in_buf) {
            free(s_jpeg_in_buf);
            s_jpeg_in_buf = NULL;
            s_jpeg_in_cap = 0;
        }
        const jpeg_encode_memory_alloc_cfg_t in_cfg = {
            .buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER,
        };
        s_jpeg_in_buf = (uint8_t *)jpeg_alloc_encoder_mem(frame_bytes, &in_cfg, &s_jpeg_in_cap);
        if (!s_jpeg_in_buf) return ESP_ERR_NO_MEM;
    }

    if (!s_jpeg_out_buf) {
        const jpeg_encode_memory_alloc_cfg_t out_cfg = {
            .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
        };
        s_jpeg_out_buf = (uint8_t *)jpeg_alloc_encoder_mem(CAM_JPEG_OUT_BYTES, &out_cfg, &s_jpeg_out_cap);
        if (!s_jpeg_out_buf) return ESP_ERR_NO_MEM;
    }

    if (!s_latest_jpg) {
        s_latest_jpg = (uint8_t *)heap_caps_malloc(CAM_JPEG_OUT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_latest_jpg) return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void downscale_rgb565(const uint16_t *src, uint16_t sw, uint16_t sh,
                             uint16_t *dst, uint16_t dw, uint16_t dh)
{
    for (uint16_t y = 0; y < dh; y++) {
        uint32_t sy = ((uint32_t)y * sh) / dh;
        const uint16_t *src_row = src + sy * sw;
        uint16_t *dst_row = dst + (uint32_t)y * dw;
        for (uint16_t x = 0; x < dw; x++) {
            uint32_t sx = ((uint32_t)x * sw) / dw;
            dst_row[x] = src_row[sx];
        }
    }
}

static void encode_latest_jpeg(const uint8_t *rgb565, uint16_t w, uint16_t h)
{
    size_t in_bytes = (size_t)w * (size_t)h * 2U;
    if (ensure_jpeg_encoder(in_bytes) != ESP_OK) {
        return;
    }
    if (xSemaphoreTake(s_jpeg_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    memcpy(s_jpeg_in_buf, rgb565, in_bytes);
    const jpeg_encode_cfg_t enc_cfg = {
        .height = h,
        .width = w,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
        .image_quality = 75,
    };

    uint32_t out_len = 0;
    esp_err_t err = jpeg_encoder_process(
        s_jpeg_enc, &enc_cfg,
        s_jpeg_in_buf, (uint32_t)in_bytes,
        s_jpeg_out_buf, (uint32_t)s_jpeg_out_cap,
        &out_len);
    if (err == ESP_OK && out_len > 0 && out_len <= CAM_JPEG_OUT_BYTES) {
        memcpy(s_latest_jpg, s_jpeg_out_buf, out_len);
        s_latest_jpg_len = out_len;
    }

    xSemaphoreGive(s_jpeg_mutex);
}

esp_err_t board_camera_init(void)
{
    if (!s_jpeg_mutex) {
        s_jpeg_mutex = xSemaphoreCreateMutex();
    }
    if (!s_preview_buf) {
        s_preview_buf = (uint8_t *)heap_caps_calloc(
            BOARD_CAM_PREVIEW_W * BOARD_CAM_PREVIEW_H * 2, 1,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

#if defined(CONFIG_ESP_VIDEO_ENABLE_MIPI_CSI_VIDEO_DEVICE)
    if (s_video_inited) {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Initializing MIPI-CSI esp_video on shared I2C...");
    esp_err_t i2c_err = board_i2c_init();
    if (i2c_err != ESP_OK) {
        snprintf(s_status.status_msg, sizeof(s_status.status_msg), "I2C init failed");
        return i2c_err;
    }

    esp_video_init_csi_config_t csi_cfg = {
        .sccb_config = {
            .init_sccb = false,
            .i2c_handle = board_i2c_get_bus(),
            .freq = BOARD_CAM_SCCB_FREQ_HZ,
        },
        .reset_pin = BOARD_CAM_RST_GPIO,
        .pwdn_pin = BOARD_CAM_PWDN_GPIO,
    };
    esp_video_init_config_t vid_cfg = {
        .csi = &csi_cfg,
    };

    esp_err_t err = esp_video_init(&vid_cfg);
    if (err != ESP_OK) {
        snprintf(s_status.status_msg, sizeof(s_status.status_msg),
                 "No MIPI-CSI sensor detected (%s)", esp_err_to_name(err));
        ESP_LOGW(TAG, "%s", s_status.status_msg);
        return err;
    }

    s_video_inited = true;
    s_status.initialized = true;
    snprintf(s_status.status_msg, sizeof(s_status.status_msg), "MIPI-CSI ready — tap Start Preview");
    ESP_LOGI(TAG, "MIPI-CSI esp_video initialized");
    return ESP_OK;
#else
    snprintf(s_status.status_msg, sizeof(s_status.status_msg), "MIPI-CSI disabled in sdkconfig");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

#if defined(CONFIG_ESP_VIDEO_ENABLE_MIPI_CSI_VIDEO_DEVICE)
typedef struct {
    void *start;
    size_t length;
} cam_mmap_buf_t;

static void camera_capture_task(void *arg)
{
    (void)arg;

    int fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDWR);
    if (fd < 0) {
        snprintf(s_status.status_msg, sizeof(s_status.status_msg),
                 "Failed to open %s (errno=%d)", ESP_VIDEO_MIPI_CSI_DEVICE_NAME, errno);
        s_status.streaming = false;
        vTaskDelete(NULL);
        return;
    }

    struct v4l2_format fmt = {0};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_G_FMT, &fmt) < 0) {
        fmt.fmt.pix.width = 640;
        fmt.fmt.pix.height = 480;
    }
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        ESP_LOGW(TAG, "VIDIOC_S_FMT RGB565 failed; reading sensor default format");
        ioctl(fd, VIDIOC_G_FMT, &fmt);
    }

    s_status.sensor_w = (uint16_t)fmt.fmt.pix.width;
    s_status.sensor_h = (uint16_t)fmt.fmt.pix.height;
    ESP_LOGI(TAG, "MIPI-CSI stream %ux%u (pixfmt=0x%08lx)",
             s_status.sensor_w, s_status.sensor_h, (unsigned long)fmt.fmt.pix.pixelformat);

    struct v4l2_requestbuffers req = {0};
    req.count = CAM_MMAP_BUFFERS;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0 || req.count == 0) {
        snprintf(s_status.status_msg, sizeof(s_status.status_msg), "V4L2 REQBUFS failed");
        close(fd);
        s_status.streaming = false;
        vTaskDelete(NULL);
        return;
    }

    cam_mmap_buf_t bufs[CAM_MMAP_BUFFERS] = {0};
    uint32_t mapped = 0;
    for (uint32_t i = 0; i < req.count && i < CAM_MMAP_BUFFERS; i++) {
        struct v4l2_buffer b = {0};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        if (ioctl(fd, VIDIOC_QUERYBUF, &b) < 0) break;
        bufs[i].length = b.length;
        bufs[i].start = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        if (!bufs[i].start || bufs[i].start == MAP_FAILED) {
            bufs[i].start = NULL;
            break;
        }
        if (ioctl(fd, VIDIOC_QBUF, &b) < 0) break;
        mapped++;
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (mapped == 0 || ioctl(fd, VIDIOC_STREAMON, &type) < 0) {
        snprintf(s_status.status_msg, sizeof(s_status.status_msg), "V4L2 STREAMON failed");
        for (uint32_t i = 0; i < mapped; i++) {
            munmap(bufs[i].start, bufs[i].length);
        }
        close(fd);
        s_status.streaming = false;
        vTaskDelete(NULL);
        return;
    }

    snprintf(s_status.status_msg, sizeof(s_status.status_msg),
             "Streaming %ux%u RGB565", s_status.sensor_w, s_status.sensor_h);

    uint32_t frames = 0;
    int64_t t0 = esp_timer_get_time();

    while (!s_stop_req) {
        struct v4l2_buffer b = {0};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &b) < 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        const uint8_t *frame_ptr = (const uint8_t *)bufs[b.index].start;
        if (s_preview_buf && s_status.sensor_w > 0 && s_status.sensor_h > 0) {
            downscale_rgb565((const uint16_t *)frame_ptr, s_status.sensor_w, s_status.sensor_h,
                             (uint16_t *)s_preview_buf, BOARD_CAM_PREVIEW_W, BOARD_CAM_PREVIEW_H);

            /* Hardware-encode preview frame for HTTP MJPEG / SD capture */
            if (s_status.http_running || (frames % 3 == 0)) {
                encode_latest_jpeg(s_preview_buf, BOARD_CAM_PREVIEW_W, BOARD_CAM_PREVIEW_H);
            }

            frames++;
            int64_t now = esp_timer_get_time();
            if (now - t0 >= 1000000LL) {
                s_status.fps = frames;
                frames = 0;
                t0 = now;
            }

            if (s_preview_cb) {
                s_preview_cb(s_preview_buf, BOARD_CAM_PREVIEW_W, BOARD_CAM_PREVIEW_H, s_status.fps);
            }
        }

        ioctl(fd, VIDIOC_QBUF, &b);
    }

    ioctl(fd, VIDIOC_STREAMOFF, &type);
    for (uint32_t i = 0; i < mapped; i++) {
        munmap(bufs[i].start, bufs[i].length);
    }
    close(fd);

    s_status.streaming = false;
    s_status.fps = 0;
    snprintf(s_status.status_msg, sizeof(s_status.status_msg), "Camera stopped");
    vTaskDelete(NULL);
}
#endif

esp_err_t board_camera_start(board_camera_frame_cb_t preview_cb)
{
    if (s_status.streaming) {
        return ESP_OK;
    }
    if (!s_status.initialized) {
        esp_err_t err = board_camera_init();
        if (err != ESP_OK) return err;
    }

#if defined(CONFIG_ESP_VIDEO_ENABLE_MIPI_CSI_VIDEO_DEVICE)
    s_preview_cb = preview_cb;
    s_stop_req = false;
    s_status.streaming = true;
    BaseType_t ok = xTaskCreatePinnedToCore(camera_capture_task, "cam_csi", 8192, NULL, 5, NULL, 1);
    if (ok != pdPASS) {
        s_status.streaming = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    (void)preview_cb;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void board_camera_stop(void)
{
    s_stop_req = true;
}

esp_err_t board_camera_capture_to_sd(char *out_path, size_t out_path_size)
{
    if (!s_latest_jpg || s_latest_jpg_len == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_jpeg_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    char path[128];
    snprintf(path, sizeof(path), "%s/cam_%04lu.jpg",
             BOARD_SD_CAPTURES_DIR, (unsigned long)(s_status.captures_saved + 1));
    FILE *f = fopen(path, "wb");
    if (!f) {
        xSemaphoreGive(s_jpeg_mutex);
        return ESP_FAIL;
    }

    bool ok = (fwrite(s_latest_jpg, 1, s_latest_jpg_len, f) == s_latest_jpg_len);
    fclose(f);
    xSemaphoreGive(s_jpeg_mutex);

    if (ok) {
        s_status.captures_saved++;
        if (out_path && out_path_size > 0) {
            strlcpy(out_path, path, out_path_size);
        }
        ESP_LOGI(TAG, "Saved JPEG snapshot to %s (%lu bytes)", path, (unsigned long)s_latest_jpg_len);
        return ESP_OK;
    }
    return ESP_FAIL;
}

/* ============================================================================
 * HTTP MJPEG Live Stream Server (http://<ip>:8080/stream)
 * ============================================================================ */
static esp_err_t http_index_handler(httpd_req_t *req)
{
    static const char *html =
        "<!doctype html><html><head><meta charset='utf-8'><title>JC4880P443C Camera</title>"
        "<style>body{background:#0e131d;color:#e8eef8;font-family:sans-serif;text-align:center;}"
        "img{max-width:95%;border:2px solid #2d3952;border-radius:12px;}</style></head>"
        "<body><h2>JC4880P443C MIPI-CSI Live Stream</h2>"
        "<p><img src='/stream'></p>"
        "<p><a href='/capture' style='color:#7cc4fa'>Download JPEG Snapshot</a></p></body></html>";
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_capture_handler(httpd_req_t *req)
{
    if (!s_latest_jpg || s_latest_jpg_len == 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    if (xSemaphoreTake(s_jpeg_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "image/jpeg");
    esp_err_t res = httpd_resp_send(req, (const char *)s_latest_jpg, (ssize_t)s_latest_jpg_len);
    xSemaphoreGive(s_jpeg_mutex);
    return res;
}

static esp_err_t http_stream_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=p4frame");
    char part_hdr[96];

    while (s_status.streaming && s_status.http_running) {
        if (!s_latest_jpg || s_latest_jpg_len == 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (xSemaphoreTake(s_jpeg_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            int hlen = snprintf(part_hdr, sizeof(part_hdr),
                                "\r\n--p4frame\r\nContent-Type: image/jpeg\r\nContent-Length: %lu\r\n\r\n",
                                (unsigned long)s_latest_jpg_len);
            esp_err_t res = httpd_resp_send_chunk(req, part_hdr, hlen);
            if (res == ESP_OK) {
                res = httpd_resp_send_chunk(req, (const char *)s_latest_jpg, (ssize_t)s_latest_jpg_len);
            }
            xSemaphoreGive(s_jpeg_mutex);
            if (res != ESP_OK) {
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(60));
    }
    return ESP_OK;
}

esp_err_t board_camera_start_http_server(uint16_t port)
{
    if (s_httpd) return ESP_OK;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = port;
    cfg.stack_size = 6144;
    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uri_idx = {.uri = "/", .method = HTTP_GET, .handler = http_index_handler};
    const httpd_uri_t uri_cap = {.uri = "/capture", .method = HTTP_GET, .handler = http_capture_handler};
    const httpd_uri_t uri_str = {.uri = "/stream", .method = HTTP_GET, .handler = http_stream_handler};
    httpd_register_uri_handler(s_httpd, &uri_idx);
    httpd_register_uri_handler(s_httpd, &uri_cap);
    httpd_register_uri_handler(s_httpd, &uri_str);

    s_status.http_running = true;
    s_status.http_port = port;
    ESP_LOGI(TAG, "Camera HTTP MJPEG server started on port %u", (unsigned)port);
    return ESP_OK;
}

void board_camera_stop_http_server(void)
{
    s_status.http_running = false;
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
}

void board_camera_get_status(board_camera_status_t *out_status)
{
    *out_status = s_status;
}
