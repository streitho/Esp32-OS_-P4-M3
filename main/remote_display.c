#include "remote_display.h"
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
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

static const char *TAG = "remote_display";

#define MAX_JPEG_FRAME_BYTES    (256 * 1024)
#define MAX_FB_BYTES            (BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2)

/* Wire protocol:
 *   Host -> ESP32-P4 (12B header + JPEG payload):
 *     "P4FR" | uint16 width | uint16 height | uint32 payload_len
 *   ESP32-P4 -> Host (12B input packet):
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
 */
#define P4_IN_TOUCH_DOWN    1
#define P4_IN_TOUCH_MOVE    2
#define P4_IN_TOUCH_UP      3
#define P4_IN_MOUSE_MOVE    4
#define P4_IN_MOUSE_BTN     5
#define P4_IN_KEY_DOWN      6
#define P4_IN_KEY_UP        7
#define P4_IN_MOUSE_WHEEL   8

typedef struct __attribute__((packed)) {
    char magic[4];
    uint16_t width;
    uint16_t height;
    uint32_t payload_len;
} p4_frame_hdr_t;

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
static int s_sock = -1;
static char s_host[64] = {0};
static uint16_t s_port = 5909;
static remote_display_status_cb_t s_status_cb = NULL;

static jpeg_decoder_handle_t s_jpeg_dec = NULL;
static uint8_t *s_jpeg_in_buf = NULL;
static size_t s_jpeg_in_cap = 0;
static uint8_t *s_fb[2] = {NULL, NULL};
static size_t s_fb_cap[2] = {0, 0};
static int s_front_idx = 0;
static lv_image_dsc_t s_img_dsc = {0};

static lv_obj_t *s_overlay = NULL;
static lv_obj_t *s_img_obj = NULL;
static lv_obj_t *s_exit_btn = NULL;
static lv_obj_t *s_hud_label = NULL;

/* Lock-free cached geometry for USB HID coordinate mapping & Exit pill hit-testing */
static volatile int32_t s_exit_x1 = 0;
static volatile int32_t s_exit_y1 = 0;
static volatile int32_t s_exit_x2 = 0;
static volatile int32_t s_exit_y2 = 0;
static volatile bool s_exit_bounds_valid = false;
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

static bool recv_exact(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len && !s_stop_req) {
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

static void map_screen_to_remote(int32_t sx, int32_t sy, uint16_t *out_x, uint16_t *out_y)
{
    int32_t dw = s_disp_w;
    int32_t dh = s_disp_h;
    int32_t rw = s_remote_w;
    int32_t rh = s_remote_h;

    if (rw <= 0) rw = dw;
    if (rh <= 0) rh = dh;

    /* Centered lv_image inside full-screen s_img_obj */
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
    int fd = s_sock;
    if (fd < 0 || !s_running) {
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
    send(fd, &pkt, sizeof(pkt), MSG_DONTWAIT);
}

static void send_touch_packet(uint8_t type, int32_t x, int32_t y)
{
    uint16_t rx = 0, ry = 0;
    map_screen_to_remote(x, y, &rx, &ry);
    send_input_packet(type, 0, rx, ry, 0);
}

static void on_remote_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) {
        return;
    }

    /* USB mouse events are forwarded directly via remote_display_send_mouse_* */
    if (indev == board_usb_hid_get_mouse_indev()) {
        return;
    }

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (code == LV_EVENT_PRESSED) {
        send_touch_packet(P4_IN_TOUCH_DOWN, pt.x, pt.y);
    } else if (code == LV_EVENT_PRESSING) {
        send_touch_packet(P4_IN_TOUCH_MOVE, pt.x, pt.y);
    } else if (code == LV_EVENT_RELEASED) {
        send_touch_packet(P4_IN_TOUCH_UP, pt.x, pt.y);
    }
}

static void on_exit_clicked(lv_event_t *e)
{
    (void)e;
    remote_display_stop();
}

static void refresh_cached_geometry_locked(void)
{
    lv_display_t *disp = lv_display_get_default();
    if (disp) {
        s_disp_w = lv_display_get_horizontal_resolution(disp);
        s_disp_h = lv_display_get_vertical_resolution(disp);
    }
    if (s_exit_btn) {
        lv_area_t a;
        lv_obj_get_coords(s_exit_btn, &a);
        if (a.x2 > a.x1 && a.y2 > a.y1) {
            s_exit_x1 = a.x1;
            s_exit_y1 = a.y1;
            s_exit_x2 = a.x2;
            s_exit_y2 = a.y2;
            s_exit_bounds_valid = true;
        }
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
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);

    s_img_obj = lv_image_create(s_overlay);
    lv_obj_set_size(s_img_obj, LV_PCT(100), LV_PCT(100));
    lv_obj_align(s_img_obj, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(s_img_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_img_obj, on_remote_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_img_obj, on_remote_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_img_obj, on_remote_touch, LV_EVENT_RELEASED, NULL);

    /* Floating top-right exit & FPS pill */
    s_exit_btn = lv_button_create(s_overlay);
    lv_obj_align(s_exit_btn, LV_ALIGN_TOP_RIGHT, -10, 10);
    lv_obj_set_style_bg_color(s_exit_btn, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(s_exit_btn, LV_OPA_70, 0);
    lv_obj_set_style_radius(s_exit_btn, 18, 0);
    lv_obj_set_style_pad_hor(s_exit_btn, 12, 0);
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
    s_exit_bounds_valid = false;
    if (!board_display_lock(1000)) {
        return;
    }
    if (s_overlay) {
        lv_obj_delete(s_overlay);
        s_overlay = NULL;
        s_img_obj = NULL;
        s_exit_btn = NULL;
        s_hud_label = NULL;
    }
    board_display_unlock();
}

static esp_err_t ensure_jpeg_resources(void)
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

    if (s_jpeg_in_buf == NULL) {
        const jpeg_decode_memory_alloc_cfg_t in_cfg = {
            .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER,
        };
        s_jpeg_in_buf = (uint8_t *)jpeg_alloc_decoder_mem(MAX_JPEG_FRAME_BYTES, &in_cfg, &s_jpeg_in_cap);
        if (!s_jpeg_in_buf) {
            ESP_LOGE(TAG, "Failed to alloc JPEG input buffer");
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
        struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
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

    if (ensure_jpeg_resources() != ESP_OK) {
        notify_status("HW JPEG decoder init failed", false);
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    create_remote_overlay();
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

    ESP_LOGI(TAG, "Connected to Linux streamer %s:%u", s_host, s_port);
    notify_status("Streaming Linux GUI (HW JPEG + Touch/USB HID)", true);

    const jpeg_decode_cfg_t dec_cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };

    uint32_t frame_count = 0;
    int64_t fps_window_start = esp_timer_get_time();
    uint32_t fps_display = 0;

    while (!s_stop_req) {
        p4_frame_hdr_t hdr;
        if (!recv_exact(s_sock, &hdr, sizeof(hdr))) {
            ESP_LOGW(TAG, "Stream header recv ended");
            break;
        }
        if (memcmp(hdr.magic, "P4FR", 4) != 0) {
            ESP_LOGE(TAG, "Invalid frame magic");
            break;
        }
        if (hdr.payload_len == 0 || hdr.payload_len > s_jpeg_in_cap) {
            ESP_LOGE(TAG, "Frame too large: %lu bytes", (unsigned long)hdr.payload_len);
            break;
        }
        if (!recv_exact(s_sock, s_jpeg_in_buf, hdr.payload_len)) {
            ESP_LOGW(TAG, "Stream payload recv ended");
            break;
        }

        int back_idx = 1 - s_front_idx;
        uint32_t decoded_bytes = 0;
        esp_err_t dec_err = jpeg_decoder_process(
            s_jpeg_dec, &dec_cfg,
            s_jpeg_in_buf, hdr.payload_len,
            s_fb[back_idx], (uint32_t)s_fb_cap[back_idx],
            &decoded_bytes);

        if (dec_err != ESP_OK) {
            ESP_LOGW(TAG, "HW JPEG decode error: %s", esp_err_to_name(dec_err));
            continue;
        }

        s_remote_w = hdr.width;
        s_remote_h = hdr.height;

        frame_count++;
        int64_t now = esp_timer_get_time();
        if (now - fps_window_start >= 1000000LL) {
            fps_display = frame_count;
            frame_count = 0;
            fps_window_start = now;
        }

        if (board_display_lock(50)) {
            s_front_idx = back_idx;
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
                lv_label_set_text_fmt(s_hud_label, "%lu FPS | Exit", (unsigned long)fps_display);
            }
            refresh_cached_geometry_locked();
            board_display_unlock();
        }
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
    s_stop_req = false;
    s_running = true;

    BaseType_t ok = xTaskCreatePinnedToCore(remote_client_task, "remote_disp", 8192, NULL, 5, NULL, 1);
    if (ok != pdPASS) {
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

bool remote_display_point_is_over_exit(int32_t x, int32_t y)
{
    if (!s_running || !s_exit_bounds_valid) {
        return false;
    }
    return (x >= s_exit_x1 && x <= s_exit_x2 && y >= s_exit_y1 && y <= s_exit_y2);
}

void remote_display_send_mouse_move(int32_t x, int32_t y, uint8_t buttons_mask)
{
    if (!s_running || s_sock < 0) {
        return;
    }
    int64_t now = esp_timer_get_time();
    /* Throttle hover/move stream to ~60 Hz so TCP stays smooth without saturating Wi-Fi */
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
    if (!s_running || s_sock < 0) {
        return;
    }
    uint16_t rx = 0, ry = 0;
    map_screen_to_remote(x, y, &rx, &ry);
    uint8_t flags = (uint8_t)((pressed ? 0x80U : 0x00U) | (x11_button & 0x0FU));
    send_input_packet(P4_IN_MOUSE_BTN, flags, rx, ry, 0);
}

void remote_display_send_mouse_wheel(int8_t wheel_delta, int32_t x, int32_t y)
{
    if (!s_running || s_sock < 0 || wheel_delta == 0) {
        return;
    }
    uint16_t rx = 0, ry = 0;
    map_screen_to_remote(x, y, &rx, &ry);
    send_input_packet(P4_IN_MOUSE_WHEEL, (uint8_t)wheel_delta, rx, ry, 0);
}

void remote_display_send_key(uint8_t hid_usage, uint8_t hid_mods, bool pressed)
{
    if (!s_running || s_sock < 0 || hid_usage == 0) {
        return;
    }
    send_input_packet(pressed ? P4_IN_KEY_DOWN : P4_IN_KEY_UP, hid_mods, 0, 0, hid_usage);
}
