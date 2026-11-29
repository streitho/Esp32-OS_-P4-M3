#include "remote_display.h"
#include "app_prefs.h"
#include "board_display.h"
#include "board_pins.h"
#include "board_usb_hid.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <unistd.h>

#include "driver/jpeg_decode.h"
#include "driver/usb_serial_jtag.h"
#include "esp_h264_dec.h"
#include "esp_h264_dec_sw.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"

static const char *TAG = "remote_display";

#define MAX_FRAME_IN_BYTES      (256 * 1024)
#define MAX_FB_BYTES            (BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2)

/* Wire protocol:
 *   Host -> ESP32-P4 (12B base header):
 *     "P4FR" | uint16 width | uint16 height | uint32 payload_len  -> Full-frame HW JPEG
 *     "P4TL" | uint16 fw    | uint16 fh     | uint32 payload_len  -> + 8B (tx,ty,tw,th) + HW JPEG tile
 *     "P4H2" | uint16 width | uint16 height | uint32 payload_len  -> H.264 Baseline Annex-B AU (SW dec)
 *   ESP32-P4 -> Host (12B input/control packet):
 *     "P4IN" | uint8 type | uint8 flags | uint16 x | uint16 y | uint16 keycode
 *
 *   type:
 *     1 = TOUCH_DOWN   (x, y)
 *     2 = TOUCH_MOVE   (x, y)
 *     3 = TOUCH_UP     (x, y)
 *     4 = MOUSE_MOVE   (x, y, flags=hid_buttons_mask)
 *     5 = MOUSE_BTN    (x, y, flags=(pressed?0x80:0x00) | x11_btn[1=L,2=M,3=R])
 *     6 = KEY_DOWN     (flags=hid_modifiers, keycode=hid_usage_id)
 *     7 = KEY_UP       (flags=hid_modifiers, keycode=hid_usage_id)
 *     8 = MOUSE_WHEEL  (x, y, flags=(uint8_t)(int8_t)wheel_delta)
 *     9 = SET_CODEC    (flags=0: HW JPEG Dirty-Tiles, flags=1: H.264 Baseline)
 */
#define P4_IN_TOUCH_DOWN    1
#define P4_IN_TOUCH_MOVE    2
#define P4_IN_TOUCH_UP      3
#define P4_IN_MOUSE_MOVE    4
#define P4_IN_MOUSE_BTN     5
#define P4_IN_KEY_DOWN      6
#define P4_IN_KEY_UP        7
#define P4_IN_MOUSE_WHEEL   8
#define P4_IN_SET_CODEC     9

typedef struct __attribute__((packed)) {
    char magic[4];
    uint16_t width;
    uint16_t height;
    uint32_t payload_len;
} p4_frame_hdr_t;

typedef struct __attribute__((packed)) {
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
} p4_tile_rect_t;

typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t type;
    uint8_t flags;
    uint16_t x;
    uint16_t y;
    uint16_t keycode;
} p4_input_pkt_t;

static volatile bool s_running = false;
static volatile bool s_stop_req = false;
static volatile bool s_usb_mode = false;
static volatile remote_codec_t s_codec = REMOTE_CODEC_HW_JPEG_TILES;
static int s_sock = -1;
static SemaphoreHandle_t s_tx_mux = NULL;
static char s_host[64] = {0};
static uint16_t s_port = 5909;
static remote_display_status_cb_t s_status_cb = NULL;

static jpeg_decoder_handle_t s_jpeg_dec = NULL;
static esp_h264_dec_handle_t s_h264_dec = NULL;
static uint8_t *s_in_buf = NULL;
static size_t s_in_cap = 0;
static uint8_t *s_fb[2] = {NULL, NULL};
static size_t s_fb_cap[2] = {0, 0};
static int s_front_idx = 0;
static lv_image_dsc_t s_img_dsc = {0};

static lv_obj_t *s_overlay = NULL;
static lv_obj_t *s_img_obj = NULL;
static lv_obj_t *s_hud_row = NULL;
static lv_obj_t *s_codec_btn = NULL;
static lv_obj_t *s_codec_lbl = NULL;
static lv_obj_t *s_exit_btn = NULL;
static lv_obj_t *s_hud_label = NULL;

/* Lock-free cached geometry for USB HID coordinate mapping & HUD hit-testing */
static volatile int32_t s_hud_x1 = 0;
static volatile int32_t s_hud_y1 = 0;
static volatile int32_t s_hud_x2 = 0;
static volatile int32_t s_hud_y2 = 0;
static volatile bool s_hud_bounds_valid = false;
static volatile int32_t s_disp_w = BOARD_LCD_H_RES;
static volatile int32_t s_disp_h = BOARD_LCD_V_RES;
static volatile int32_t s_remote_w = BOARD_LCD_H_RES;
static volatile int32_t s_remote_h = BOARD_LCD_V_RES;
static volatile int64_t s_last_mouse_move_us = 0;

static void notify_status(const char *msg, bool connected)
{
    if (s_status_cb) {
        s_status_cb(msg, connected);
    }
}

static bool transport_recv_exact(void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    if (s_usb_mode) {
        while (got < len && !s_stop_req) {
            int r = usb_serial_jtag_read_bytes(p + got, (uint32_t)(len - got), pdMS_TO_TICKS(50));
            if (r > 0) {
                got += (size_t)r;
            }
        }
        return got == len;
    }

    int fd = s_sock;
    while (got < len && !s_stop_req && fd >= 0) {
        ssize_t r = recv(fd, p + got, len - got, 0);
        if (r > 0) {
            got += (size_t)r;
        } else if (r == 0) {
            return false;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            return false;
        }
    }
    return got == len;
}

/* Read next 12B frame header; on USB-CDC, scan forward to resync on P4FR / P4TL / P4H2 magic. */
static bool transport_recv_frame_hdr(p4_frame_hdr_t *out_hdr, bool *sent_first_frame)
{
    if (!s_usb_mode) {
        return transport_recv_exact(out_hdr, sizeof(*out_hdr));
    }

    uint8_t m[4] = {0, 0, 0, 0};
    int64_t last_beacon = esp_timer_get_time();
    while (!s_stop_req) {
        uint8_t b = 0;
        int r = usb_serial_jtag_read_bytes(&b, 1, pdMS_TO_TICKS(50));
        if (r <= 0) {
            if (!(*sent_first_frame)) {
                int64_t now = esp_timer_get_time();
                if (now - last_beacon >= 800000LL) {
                    last_beacon = now;
                    /* Periodically announce preferred codec so USB bridge knows we're ready */
                    p4_input_pkt_t pkt = {
                        .magic = {'P', '4', 'I', 'N'},
                        .type = P4_IN_SET_CODEC,
                        .flags = (uint8_t)s_codec,
                        .x = 0, .y = 0, .keycode = 0,
                    };
                    if (!s_tx_mux || xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(10)) == pdTRUE) {
                        (void)usb_serial_jtag_write_bytes(&pkt, sizeof(pkt), pdMS_TO_TICKS(20));
                        if (s_tx_mux) xSemaphoreGive(s_tx_mux);
                    }
                }
            }
            continue;
        }
        m[0] = m[1];
        m[1] = m[2];
        m[2] = m[3];
        m[3] = b;
        if (m[0] == 'P' && m[1] == '4' &&
            ((m[2] == 'F' && m[3] == 'R') ||
             (m[2] == 'T' && m[3] == 'L') ||
             (m[2] == 'H' && m[3] == '2'))) {
            memcpy(out_hdr->magic, m, 4);
            return transport_recv_exact(((uint8_t *)out_hdr) + 4, sizeof(*out_hdr) - 4);
        }
    }
    return false;
}

static void map_screen_to_remote(int32_t sx, int32_t sy, uint16_t *out_x, uint16_t *out_y)
{
    int32_t dw = s_disp_w;
    int32_t dh = s_disp_h;
    int32_t rw = s_remote_w;
    int32_t rh = s_remote_h;

    if (rw <= 0) rw = dw;
    if (rh <= 0) rh = dh;

    int32_t off_x = (dw - rw) / 2;
    int32_t off_y = (dh - rh) / 2;
    int32_t rx = sx - off_x;
    int32_t ry = sy - off_y;

    if (rx < 0) rx = 0;
    if (rx >= rw) rx = rw - 1;
    if (ry < 0) ry = 0;
    if (ry >= rh) ry = rh - 1;

    *out_x = (uint16_t)rx;
    *out_y = (uint16_t)ry;
}

static void send_input_packet(uint8_t type, uint8_t flags, uint16_t x, uint16_t y, uint16_t keycode)
{
    if (!s_running) {
        return;
    }

    p4_input_pkt_t pkt = {
        .magic = {'P', '4', 'I', 'N'},
        .type = type,
        .flags = flags,
        .x = x,
        .y = y,
        .keycode = keycode,
    };

    if (s_usb_mode) {
        if (!s_tx_mux || xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(10)) == pdTRUE) {
            (void)usb_serial_jtag_write_bytes(&pkt, sizeof(pkt), pdMS_TO_TICKS(15));
            if (s_tx_mux) xSemaphoreGive(s_tx_mux);
        }
        return;
    }

    int fd = s_sock;
    if (fd >= 0) {
        (void)send(fd, &pkt, sizeof(pkt), MSG_DONTWAIT);
    }
}

static void update_codec_pill_locked(void)
{
    if (!s_codec_lbl || !s_codec_btn) return;
    bool is_h264 = (s_codec == REMOTE_CODEC_H264_SW);
    lv_label_set_text(s_codec_lbl, is_h264 ? "H.264" : "HW JPEG");
    lv_obj_set_style_bg_color(s_codec_btn,
                              is_h264 ? lv_color_hex(0x7C3AED) : lv_color_hex(0x0284C7), 0);
}

static void on_codec_toggle_clicked(lv_event_t *e)
{
    (void)e;
    remote_codec_t next = (s_codec == REMOTE_CODEC_HW_JPEG_TILES)
                          ? REMOTE_CODEC_H264_SW
                          : REMOTE_CODEC_HW_JPEG_TILES;
    remote_display_set_codec(next);
    app_prefs_get()->remote_codec = (uint8_t)next;
    app_prefs_save();
    update_codec_pill_locked();
}

static void on_exit_clicked(lv_event_t *e)
{
    (void)e;
    remote_display_stop();
}

static void on_remote_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) {
        return;
    }
    if (indev == board_usb_hid_get_mouse_indev()) {
        return;
    }

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    uint16_t rx = 0, ry = 0;
    map_screen_to_remote(pt.x, pt.y, &rx, &ry);

    if (code == LV_EVENT_PRESSED) {
        send_input_packet(P4_IN_TOUCH_DOWN, 0, rx, ry, 0);
    } else if (code == LV_EVENT_PRESSING) {
        send_input_packet(P4_IN_TOUCH_MOVE, 0, rx, ry, 0);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        send_input_packet(P4_IN_TOUCH_UP, 0, rx, ry, 0);
    }
}

static void refresh_cached_geometry_locked(void)
{
    lv_display_t *disp = lv_display_get_default();
    if (disp) {
        s_disp_w = lv_display_get_horizontal_resolution(disp);
        s_disp_h = lv_display_get_vertical_resolution(disp);
    }
    if (s_hud_row) {
        lv_area_t area;
        lv_obj_get_coords(s_hud_row, &area);
        s_hud_x1 = area.x1;
        s_hud_y1 = area.y1;
        s_hud_x2 = area.x2;
        s_hud_y2 = area.y2;
        s_hud_bounds_valid = true;
    } else {
        s_hud_bounds_valid = false;
    }
}

static void create_remote_overlay(void)
{
    if (!board_display_lock(1000)) {
        return;
    }

    s_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_size(s_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);

    s_img_obj = lv_image_create(s_overlay);
    lv_obj_set_size(s_img_obj, LV_PCT(100), LV_PCT(100));
    lv_obj_center(s_img_obj);
    lv_obj_add_flag(s_img_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_img_obj, on_remote_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_img_obj, on_remote_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_img_obj, on_remote_touch, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_img_obj, on_remote_touch, LV_EVENT_PRESS_LOST, NULL);

    /* Top-right floating HUD bar: [HW JPEG / H.264] + [FPS · KB/s | Exit] */
    s_hud_row = lv_obj_create(s_overlay);
    lv_obj_remove_style_all(s_hud_row);
    lv_obj_set_size(s_hud_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(s_hud_row, LV_ALIGN_TOP_RIGHT, -8, 8);
    lv_obj_set_flex_flow(s_hud_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(s_hud_row, 6, 0);

    s_codec_btn = lv_button_create(s_hud_row);
    lv_obj_set_style_bg_opa(s_codec_btn, LV_OPA_80, 0);
    lv_obj_set_style_radius(s_codec_btn, 16, 0);
    lv_obj_set_style_pad_hor(s_codec_btn, 10, 0);
    lv_obj_set_style_pad_ver(s_codec_btn, 6, 0);
    lv_obj_add_event_cb(s_codec_btn, on_codec_toggle_clicked, LV_EVENT_CLICKED, NULL);
    s_codec_lbl = lv_label_create(s_codec_btn);
    lv_obj_set_style_text_color(s_codec_lbl, lv_color_hex(0xFFFFFF), 0);
    update_codec_pill_locked();

    s_exit_btn = lv_button_create(s_hud_row);
    lv_obj_set_style_bg_color(s_exit_btn, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(s_exit_btn, LV_OPA_80, 0);
    lv_obj_set_style_radius(s_exit_btn, 16, 0);
    lv_obj_set_style_pad_hor(s_exit_btn, 10, 0);
    lv_obj_set_style_pad_ver(s_exit_btn, 6, 0);
    lv_obj_add_event_cb(s_exit_btn, on_exit_clicked, LV_EVENT_CLICKED, NULL);

    s_hud_label = lv_label_create(s_exit_btn);
    lv_label_set_text(s_hud_label, "Connecting... | Exit");
    lv_obj_set_style_text_color(s_hud_label, lv_color_hex(0xF8FAFC), 0);

    lv_obj_update_layout(s_overlay);
    refresh_cached_geometry_locked();

    board_display_unlock();
}

static void destroy_remote_overlay(void)
{
    s_hud_bounds_valid = false;
    if (!board_display_lock(1000)) {
        return;
    }
    if (s_overlay) {
        lv_obj_delete(s_overlay);
        s_overlay = NULL;
        s_img_obj = NULL;
        s_hud_row = NULL;
        s_codec_btn = NULL;
        s_codec_lbl = NULL;
        s_exit_btn = NULL;
        s_hud_label = NULL;
    }
    board_display_unlock();
}

static esp_err_t ensure_decoder_resources(void)
{
    if (s_jpeg_dec == NULL) {
        const jpeg_decode_engine_cfg_t eng_cfg = {
            .intr_priority = 0,
            .timeout_ms = 100,
        };
        esp_err_t err = jpeg_new_decoder_engine(&eng_cfg, &s_jpeg_dec);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "jpeg_new_decoder_engine failed: %s", esp_err_to_name(err));
            return err;
        }
    }

    if (s_in_buf == NULL) {
        const jpeg_decode_memory_alloc_cfg_t in_cfg = {
            .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER,
        };
        s_in_buf = (uint8_t *)jpeg_alloc_decoder_mem(MAX_FRAME_IN_BYTES, &in_cfg, &s_in_cap);
        if (!s_in_buf) {
            ESP_LOGE(TAG, "Failed to alloc stream input buffer");
            return ESP_ERR_NO_MEM;
        }
    }

    const jpeg_decode_memory_alloc_cfg_t out_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER,
    };
    for (int i = 0; i < 2; i++) {
        if (s_fb[i] == NULL) {
            s_fb[i] = (uint8_t *)jpeg_alloc_decoder_mem(MAX_FB_BYTES, &out_cfg, &s_fb_cap[i]);
            if (!s_fb[i]) {
                ESP_LOGE(TAG, "Failed to alloc RGB565 framebuffer %d", i);
                return ESP_ERR_NO_MEM;
            }
        }
    }
    return ESP_OK;
}

static bool ensure_h264_decoder(void)
{
    if (s_h264_dec != NULL) {
        return true;
    }
    esp_h264_dec_cfg_sw_t cfg = {
        .pic_type = ESP_H264_RAW_FMT_I420,
    };
    esp_h264_err_t err = esp_h264_dec_sw_new(&cfg, &s_h264_dec);
    if (err != ESP_H264_ERR_OK || !s_h264_dec) {
        ESP_LOGE(TAG, "esp_h264_dec_sw_new failed: %d", (int)err);
        s_h264_dec = NULL;
        return false;
    }
    err = esp_h264_dec_open(s_h264_dec);
    if (err != ESP_H264_ERR_OK) {
        ESP_LOGE(TAG, "esp_h264_dec_open failed: %d", (int)err);
        esp_h264_dec_del(s_h264_dec);
        s_h264_dec = NULL;
        return false;
    }
    ESP_LOGI(TAG, "TinyH264 SW decoder initialized (I420 -> RGB565)");
    return true;
}

static void release_h264_decoder(void)
{
    if (s_h264_dec) {
        esp_h264_dec_close(s_h264_dec);
        esp_h264_dec_del(s_h264_dec);
        s_h264_dec = NULL;
    }
}

/* Fast integer BT.601 YUV420 (I420) -> little-endian RGB565 converter (2x2 block unrolled) */
static inline uint16_t yuv_to_rgb565_px(int y, int r_off, int g_off, int b_off)
{
    int c = (y - 16) * 298;
    int r = (c + r_off) >> 8;
    int g = (c + g_off) >> 8;
    int b = (c + b_off) >> 8;
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static void i420_to_rgb565(const uint8_t *i420, int w, int h, uint16_t *dst)
{
    const uint8_t *y_plane = i420;
    const uint8_t *u_plane = y_plane + (size_t)w * (size_t)h;
    const uint8_t *v_plane = u_plane + ((size_t)w * (size_t)h) / 4;
    const int half_w = w >> 1;

    for (int y = 0; y < h; y += 2) {
        const uint8_t *y0 = y_plane + (size_t)y * (size_t)w;
        const uint8_t *y1 = y0 + w;
        const uint8_t *u_row = u_plane + (size_t)(y >> 1) * (size_t)half_w;
        const uint8_t *v_row = v_plane + (size_t)(y >> 1) * (size_t)half_w;
        uint16_t *d0 = dst + (size_t)y * (size_t)w;
        uint16_t *d1 = d0 + w;

        for (int x = 0; x < w; x += 2) {
            int d = (int)u_row[x >> 1] - 128;
            int e = (int)v_row[x >> 1] - 128;
            int r_off = 409 * e + 128;
            int g_off = -100 * d - 208 * e + 128;
            int b_off = 516 * d + 128;

            d0[x]     = yuv_to_rgb565_px(y0[x],     r_off, g_off, b_off);
            d0[x + 1] = yuv_to_rgb565_px(y0[x + 1], r_off, g_off, b_off);
            d1[x]     = yuv_to_rgb565_px(y1[x],     r_off, g_off, b_off);
            d1[x + 1] = yuv_to_rgb565_px(y1[x + 1], r_off, g_off, b_off);
        }
    }
}

static int connect_tcp(const char *host, uint16_t port)
{
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", port);

    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd >= 0) {
        struct timeval tv = {.tv_sec = 4, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        int nodelay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(res);
    return fd;
}

static void remote_client_task(void *arg)
{
    (void)arg;

    if (ensure_decoder_resources() != ESP_OK) {
        notify_status("Decoder memory init failed", false);
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    create_remote_overlay();

    if (s_usb_mode) {
        if (!s_tx_mux) {
            s_tx_mux = xSemaphoreCreateMutex();
        }
        if (!usb_serial_jtag_is_driver_installed()) {
            usb_serial_jtag_driver_config_t usj_cfg = {
                .tx_buffer_size = 4096,
                .rx_buffer_size = 65536,
            };
            esp_err_t uerr = usb_serial_jtag_driver_install(&usj_cfg);
            if (uerr != ESP_OK) {
                destroy_remote_overlay();
                notify_status("USB-CDC driver install failed", false);
                s_running = false;
                vTaskDelete(NULL);
                return;
            }
        }
        /* Silence console logs so binary P4IN/P4FR packets never collide with ASCII logs */
        esp_log_level_set("*", ESP_LOG_NONE);
        uint8_t drain[256];
        while (usb_serial_jtag_read_bytes(drain, sizeof(drain), 0) > 0) {}

        notify_status("USB-CDC Active — run start_usb_p4.sh on Termux (303a:1001)", true);
        if (board_display_lock(100)) {
            if (s_hud_label) {
                lv_label_set_text(s_hud_label, "USB-CDC Waiting... | Exit");
            }
            board_display_unlock();
        }
        send_input_packet(P4_IN_SET_CODEC, (uint8_t)s_codec, 0, 0, 0);
    } else {
        notify_status("Connecting to Linux host...", false);

        s_sock = connect_tcp(s_host, s_port);
        if (s_sock < 0) {
            ESP_LOGW(TAG, "Failed to connect to %s:%u", s_host, s_port);
            destroy_remote_overlay();
            notify_status("Connection failed (check IP/port & streamer)", false);
            s_running = false;
            vTaskDelete(NULL);
            return;
        }

        /* Immediately tell host which codec mode is active */
        send_input_packet(P4_IN_SET_CODEC, (uint8_t)s_codec, 0, 0, 0);

        ESP_LOGI(TAG, "Connected to Linux streamer %s:%u (codec=%u)", s_host, s_port, (unsigned)s_codec);
        notify_status(s_codec == REMOTE_CODEC_H264_SW
                          ? "Streaming Linux GUI (H.264 Baseline SW + Touch/USB HID)"
                          : "Streaming Linux GUI (HW JPEG Dirty-Tiles + Touch/USB HID)",
                      true);
    }

    const jpeg_decode_cfg_t dec_cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };

    uint32_t frame_count = 0;
    uint32_t bytes_window = 0;
    int64_t stat_window_start = esp_timer_get_time();
    uint32_t fps_display = 0;
    uint32_t kbps_display = 0;
    bool have_full_canvas = false;
    bool got_first_frame = false;

    while (!s_stop_req) {
        p4_frame_hdr_t hdr;
        if (!transport_recv_frame_hdr(&hdr, &got_first_frame)) {
            if (!s_usb_mode) ESP_LOGW(TAG, "Stream header recv ended");
            break;
        }

        bool is_full_jpeg = (memcmp(hdr.magic, "P4FR", 4) == 0);
        bool is_tile_jpeg = (memcmp(hdr.magic, "P4TL", 4) == 0);
        bool is_h264_au   = (memcmp(hdr.magic, "P4H2", 4) == 0);

        if (!is_full_jpeg && !is_tile_jpeg && !is_h264_au) {
            if (s_usb_mode) continue;
            ESP_LOGE(TAG, "Invalid frame magic");
            break;
        }

        p4_tile_rect_t trect = {0};
        if (is_tile_jpeg) {
            if (!transport_recv_exact(&trect, sizeof(trect))) {
                break;
            }
            if (hdr.payload_len == 0) {
                /* Idle heartbeat — update KB/s HUD to show 0 KB/s when desktop is static */
                int64_t now = esp_timer_get_time();
                if (now - stat_window_start >= 1000000LL) {
                    fps_display = frame_count;
                    kbps_display = bytes_window / 1024U;
                    frame_count = 0;
                    bytes_window = 0;
                    stat_window_start = now;
                    if (board_display_lock(30)) {
                        if (s_hud_label) {
                            lv_label_set_text_fmt(s_hud_label, "%s%lu FPS · %lu KB/s | Exit",
                                                  s_usb_mode ? "USB " : "",
                                                  (unsigned long)fps_display, (unsigned long)kbps_display);
                        }
                        board_display_unlock();
                    }
                }
                continue;
            }
        }

        if (hdr.payload_len == 0 || hdr.payload_len > s_in_cap) {
            if (s_usb_mode) continue;
            ESP_LOGE(TAG, "Frame too large: %lu bytes", (unsigned long)hdr.payload_len);
            break;
        }
        if (!transport_recv_exact(s_in_buf, hdr.payload_len)) {
            if (!s_usb_mode) ESP_LOGW(TAG, "Stream payload recv ended");
            break;
        }
        got_first_frame = true;
        bytes_window += hdr.payload_len + (uint32_t)sizeof(hdr) + (is_tile_jpeg ? (uint32_t)sizeof(trect) : 0U);

        int back_idx = 1 - s_front_idx;
        bool updated = false;
        bool swap_buffers = false;

        if (is_full_jpeg) {
            uint32_t decoded_bytes = 0;
            esp_err_t dec_err = jpeg_decoder_process(
                s_jpeg_dec, &dec_cfg,
                s_in_buf, hdr.payload_len,
                s_fb[back_idx], (uint32_t)s_fb_cap[back_idx],
                &decoded_bytes);
            if (dec_err != ESP_OK) {
                ESP_LOGW(TAG, "HW JPEG decode error: %s", esp_err_to_name(dec_err));
                continue;
            }
            updated = true;
            swap_buffers = true;
            have_full_canvas = true;
        } else if (is_tile_jpeg) {
            if (!have_full_canvas ||
                (uint32_t)trect.x + trect.w > hdr.width ||
                (uint32_t)trect.y + trect.h > hdr.height ||
                (size_t)hdr.width * (size_t)hdr.height * 2 > s_fb_cap[s_front_idx]) {
                continue;
            }
            uint32_t decoded_bytes = 0;
            esp_err_t dec_err = jpeg_decoder_process(
                s_jpeg_dec, &dec_cfg,
                s_in_buf, hdr.payload_len,
                s_fb[back_idx], (uint32_t)s_fb_cap[back_idx],
                &decoded_bytes);
            if (dec_err != ESP_OK) {
                ESP_LOGW(TAG, "HW JPEG tile decode error: %s", esp_err_to_name(dec_err));
                continue;
            }
            /* Blit decoded tile rows into active front RGB565 canvas under display lock */
            if (board_display_lock(50)) {
                uint8_t *dst_base = s_fb[s_front_idx];
                const uint8_t *src_base = s_fb[back_idx];
                const size_t dst_stride = (size_t)hdr.width * 2U;
                const size_t tile_stride = (size_t)trect.w * 2U;
                for (uint16_t row = 0; row < trect.h; row++) {
                    memcpy(dst_base + ((size_t)(trect.y + row) * dst_stride) + ((size_t)trect.x * 2U),
                           src_base + ((size_t)row * tile_stride),
                           tile_stride);
                }
                updated = true;
                swap_buffers = false;
                board_display_unlock();
            }
        } else if (is_h264_au) {
            if (!ensure_h264_decoder()) {
                continue;
            }
            if ((size_t)hdr.width * (size_t)hdr.height * 2 > s_fb_cap[back_idx]) {
                continue;
            }
            esp_h264_dec_in_frame_t in_f = {
                .raw_data = {.buffer = s_in_buf, .len = hdr.payload_len},
                .consume = 0,
                .dts = 0,
                .pts = 0,
            };
            esp_h264_dec_out_frame_t out_f = {0};
            while (in_f.raw_data.len > 0) {
                esp_h264_err_t herr = esp_h264_dec_process(s_h264_dec, &in_f, &out_f);
                if (herr != ESP_H264_ERR_OK) {
                    ESP_LOGW(TAG, "H.264 SW decode err=%d (waiting for next IDR)", (int)herr);
                    break;
                }
                if (in_f.consume == 0) {
                    break;
                }
                in_f.raw_data.buffer += in_f.consume;
                in_f.raw_data.len -= in_f.consume;
                if (out_f.out_size > 0 && out_f.outbuf != NULL) {
                    i420_to_rgb565(out_f.outbuf, (int)hdr.width, (int)hdr.height, (uint16_t *)s_fb[back_idx]);
                    updated = true;
                    swap_buffers = true;
                    have_full_canvas = true;
                }
            }
        }

        if (!updated) {
            continue;
        }

        s_remote_w = hdr.width;
        s_remote_h = hdr.height;

        frame_count++;
        int64_t now = esp_timer_get_time();
        if (now - stat_window_start >= 1000000LL) {
            fps_display = frame_count;
            kbps_display = bytes_window / 1024U;
            frame_count = 0;
            bytes_window = 0;
            stat_window_start = now;
        }

        if (board_display_lock(50)) {
            if (swap_buffers) {
                s_front_idx = back_idx;
            }
            s_img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            s_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
            s_img_dsc.header.flags = 0;
            s_img_dsc.header.w = hdr.width;
            s_img_dsc.header.h = hdr.height;
            s_img_dsc.header.stride = hdr.width * 2;
            s_img_dsc.data_size = hdr.width * hdr.height * 2;
            s_img_dsc.data = s_fb[s_front_idx];

            if (s_img_obj) {
                lv_image_set_src(s_img_obj, &s_img_dsc);
                lv_obj_invalidate(s_img_obj);
            }
            if (s_hud_label) {
                lv_label_set_text_fmt(s_hud_label, "%s%lu FPS · %lu KB/s | Exit",
                                      s_usb_mode ? "USB " : "",
                                      (unsigned long)fps_display, (unsigned long)kbps_display);
            }
            refresh_cached_geometry_locked();
            board_display_unlock();
        }
    }

    release_h264_decoder();

    if (s_usb_mode) {
        esp_log_level_set("*", ESP_LOG_INFO);
        s_usb_mode = false;
    }

    if (s_sock >= 0) {
        shutdown(s_sock, SHUT_RDWR);
        close(s_sock);
        s_sock = -1;
    }

    destroy_remote_overlay();
    notify_status("Disconnected", false);
    s_running = false;
    s_stop_req = false;
    vTaskDelete(NULL);
}

esp_err_t remote_display_start(const char *host, uint16_t port, remote_display_status_cb_t status_cb)
{
    if (s_running) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!host || host[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    strlcpy(s_host, host, sizeof(s_host));
    s_port = port;
    s_status_cb = status_cb;
    s_usb_mode = false;
    s_stop_req = false;
    s_running = true;

    BaseType_t ok = xTaskCreatePinnedToCore(remote_client_task, "remote_disp", 12288, NULL, 5, NULL, 1);
    if (ok != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t remote_display_start_usb(remote_display_status_cb_t status_cb)
{
    if (s_running) {
        return ESP_ERR_INVALID_STATE;
    }

    s_host[0] = '\0';
    s_port = 0;
    s_status_cb = status_cb;
    s_usb_mode = true;
    s_stop_req = false;
    s_running = true;

    BaseType_t ok = xTaskCreatePinnedToCore(remote_client_task, "remote_disp", 12288, NULL, 5, NULL, 1);
    if (ok != pdPASS) {
        s_usb_mode = false;
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void remote_display_stop(void)
{
    s_stop_req = true;
    int fd = s_sock;
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
}

bool remote_display_is_running(void)
{
    return s_running;
}

bool remote_display_is_usb_mode(void)
{
    return s_running && s_usb_mode;
}

void remote_display_set_codec(remote_codec_t codec)
{
    s_codec = (codec == REMOTE_CODEC_H264_SW) ? REMOTE_CODEC_H264_SW : REMOTE_CODEC_HW_JPEG_TILES;
    if (s_running && (s_sock >= 0 || s_usb_mode)) {
        send_input_packet(P4_IN_SET_CODEC, (uint8_t)s_codec, 0, 0, 0);
    }
}

remote_codec_t remote_display_get_codec(void)
{
    return s_codec;
}

bool remote_display_point_is_over_exit(int32_t x, int32_t y)
{
    if (!s_running || !s_hud_bounds_valid) {
        return false;
    }
    return (x >= s_hud_x1 && x <= s_hud_x2 && y >= s_hud_y1 && y <= s_hud_y2);
}

void remote_display_send_mouse_move(int32_t x, int32_t y, uint8_t buttons_mask)
{
    if (!s_running || (!s_usb_mode && s_sock < 0)) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now - s_last_mouse_move_us < 16000LL) {
        return;
    }
    s_last_mouse_move_us = now;

    uint16_t rx = 0, ry = 0;
    map_screen_to_remote(x, y, &rx, &ry);
    send_input_packet(P4_IN_MOUSE_MOVE, buttons_mask, rx, ry, 0);
}

void remote_display_send_mouse_button(uint8_t x11_button, bool pressed, int32_t x, int32_t y)
{
    if (!s_running || (!s_usb_mode && s_sock < 0)) {
        return;
    }
    uint16_t rx = 0, ry = 0;
    map_screen_to_remote(x, y, &rx, &ry);
    uint8_t flags = (uint8_t)((pressed ? 0x80U : 0x00U) | (x11_button & 0x0FU));
    send_input_packet(P4_IN_MOUSE_BTN, flags, rx, ry, 0);
}

void remote_display_send_mouse_wheel(int8_t wheel_delta, int32_t x, int32_t y)
{
    if (!s_running || (!s_usb_mode && s_sock < 0) || wheel_delta == 0) {
        return;
    }
    uint16_t rx = 0, ry = 0;
    map_screen_to_remote(x, y, &rx, &ry);
    send_input_packet(P4_IN_MOUSE_WHEEL, (uint8_t)wheel_delta, rx, ry, 0);
}

void remote_display_send_key(uint8_t hid_usage, uint8_t hid_mods, bool pressed)
{
    if (!s_running || (!s_usb_mode && s_sock < 0) || hid_usage == 0) {
        return;
    }
    send_input_packet(pressed ? P4_IN_KEY_DOWN : P4_IN_KEY_UP, hid_mods, 0, 0, hid_usage);
}
