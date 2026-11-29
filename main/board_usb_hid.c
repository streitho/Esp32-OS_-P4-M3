#include "board_usb_hid.h"
#include "board_display.h"
#include "board_pins.h"
#include "remote_display.h"

#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "usb/usb_host.h"
#include "usb/hid_host.h"
#include "usb/hid.h"

#if CONFIG_IDF_TARGET_ESP32P4
#include "hal/usb_dwc_ll.h"
#endif

/* Built-in 20x20 ARGB8888 arrow cursor compiled by esp_lvgl_port when usb_host_hid is present */
LV_IMAGE_DECLARE(img_cursor);

static const char *TAG = "board_usb_hid";

/* Standard USB HID Usage Table (Page 0x07) codes */
#define HID_USAGE_A             0x04
#define HID_USAGE_Z             0x1D
#define HID_USAGE_1             0x1E
#define HID_USAGE_0             0x27
#define HID_USAGE_ENTER         0x28
#define HID_USAGE_ESC           0x29
#define HID_USAGE_BACKSPACE     0x2A
#define HID_USAGE_TAB           0x2B
#define HID_USAGE_SPACE         0x2C
#define HID_USAGE_MINUS         0x2D
#define HID_USAGE_EQUAL         0x2E
#define HID_USAGE_LBRACKET      0x2F
#define HID_USAGE_RBRACKET      0x30
#define HID_USAGE_BACKSLASH     0x31
#define HID_USAGE_NONUS_HASH    0x32
#define HID_USAGE_SEMICOLON     0x33
#define HID_USAGE_APOSTROPHE    0x34
#define HID_USAGE_GRAVE         0x35
#define HID_USAGE_COMMA         0x36
#define HID_USAGE_DOT           0x37
#define HID_USAGE_SLASH         0x38
#define HID_USAGE_CAPS_LOCK     0x39
#define HID_USAGE_HOME          0x4A
#define HID_USAGE_DELETE        0x4C
#define HID_USAGE_END           0x4D
#define HID_USAGE_RIGHT         0x4F
#define HID_USAGE_LEFT          0x50
#define HID_USAGE_DOWN          0x51
#define HID_USAGE_UP            0x52
#define HID_USAGE_NUM_LOCK      0x53
#define HID_USAGE_KP_SLASH      0x54
#define HID_USAGE_KP_ASTERISK   0x55
#define HID_USAGE_KP_MINUS      0x56
#define HID_USAGE_KP_PLUS       0x57
#define HID_USAGE_KP_ENTER      0x58
#define HID_USAGE_KP_1          0x59
#define HID_USAGE_KP_0          0x62
#define HID_USAGE_KP_DOT        0x63
#define HID_USAGE_NONUS_BSLASH  0x64

#define HID_MOD_LCTRL           (1U << 0)
#define HID_MOD_LSHIFT          (1U << 1)
#define HID_MOD_LALT            (1U << 2)
#define HID_MOD_LGUI            (1U << 3)
#define HID_MOD_RCTRL           (1U << 4)
#define HID_MOD_RSHIFT          (1U << 5)
#define HID_MOD_RALT            (1U << 6)
#define HID_MOD_RGUI            (1U << 7)

#define MAX_HID_SLOTS           8
#define LV_KEY_QUEUE_LEN        48
#define HID_EVT_QUEUE_LEN       16

typedef struct {
    bool in_use;
    hid_host_device_handle_t handle;
    uint8_t proto;          /* HID_PROTOCOL_KEYBOARD or HID_PROTOCOL_MOUSE */
    uint8_t sub_class;
    uint8_t prev_mod;
    uint8_t prev_keys[6];
    uint8_t prev_buttons;
} hid_slot_t;

typedef enum {
    HID_TASK_EVT_CONNECTED = 0,
    HID_TASK_EVT_UPDATE_LEDS,
} hid_task_evt_type_t;

typedef struct {
    hid_task_evt_type_t type;
    hid_host_device_handle_t handle;
    uint8_t led_bits;
} hid_task_evt_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static lv_display_t *s_disp = NULL;
static lv_indev_t *s_mouse_indev = NULL;
static lv_indev_t *s_kbd_indev = NULL;
static lv_obj_t *s_cursor_obj = NULL;

static QueueHandle_t s_hid_evt_queue = NULL;
static QueueHandle_t s_lv_key_queue = NULL;
static usb_host_client_handle_t s_scan_client = NULL;

static hid_slot_t s_slots[MAX_HID_SLOTS];
static board_usb_hid_status_t s_status = {0};
static board_usb_kbd_layout_t s_kbd_layout = BOARD_USB_KBD_LAYOUT_CH_DE;
static board_usb_hid_local_key_cb_t s_local_key_cb = NULL;
static board_usb_hid_shortcut_cb_t s_shortcut_cb = NULL;

/* Internal sentinel values queued into s_lv_key_queue so shortcut callbacks run safely in LVGL thread */
#define LV_KEY_SENTINEL_TAB         0x10001U
#define LV_KEY_SENTINEL_CTRL_S      0x10002U
#define LV_KEY_SENTINEL_CTRL_ENTER  0x10003U
#define LV_KEY_SENTINEL_CTRL_C      0x10004U
#define LV_KEY_SENTINEL_CTRL_D      0x10005U
#define LV_KEY_SENTINEL_CTRL_L      0x10006U

/* Mouse logical screen state (protected by s_mux) */
static int32_t s_mouse_x = BOARD_LCD_H_RES / 2;
static int32_t s_mouse_y = BOARD_LCD_V_RES / 2;
static bool s_mouse_left_lvgl = false;
static int16_t s_mouse_wheel_accum = 0;
static bool s_cursor_should_show = false;

/* Cached logical display resolution updated from LVGL task */
static volatile int32_t s_log_w = BOARD_LCD_H_RES;
static volatile int32_t s_log_h = BOARD_LCD_V_RES;

/* Keyboard lock LEDs */
static bool s_caps_lock = false;
static bool s_num_lock = true;

/* LVGL keypad read state machine (press -> release per queued key) */
static uint32_t s_lv_active_key = 0;
static bool s_lv_key_release_pending = false;

/* ============================================================================
 * ESP32-P4 High-Speed OTG -> Full/Low-Speed-Only Mode for External USB Hubs
 *
 * ESP-IDF v5.5's USB Host Hub driver does not implement a Transaction Translator
 * (TT) for split transactions behind a High-Speed hub. Forcing HCFG.fslssupp=1
 * on USB_DWC_HS causes external USB 2.0 hubs to enumerate at Full-Speed (12 Mbps)
 * so downstream Low-Speed & Full-Speed keyboards and mice enumerate cleanly!
 * ============================================================================ */
static inline void ensure_fsls_only_mode(void)
{
#if CONFIG_IDF_TARGET_ESP32P4
    usb_dwc_dev_t *hw = USB_DWC_LL_GET_HW(0);
    if (hw && hw->hcfg_reg.fslssupp == 0) {
        usb_dwc_ll_hcfg_set_fsls_supp_only(hw);
    }
#endif
}

static void set_last_event(const char *msg)
{
    portENTER_CRITICAL(&s_mux);
    strlcpy(s_status.last_event, msg, sizeof(s_status.last_event));
    portEXIT_CRITICAL(&s_mux);
}

static hid_slot_t *find_slot_by_handle(hid_host_device_handle_t handle)
{
    for (int i = 0; i < MAX_HID_SLOTS; i++) {
        if (s_slots[i].in_use && s_slots[i].handle == handle) {
            return &s_slots[i];
        }
    }
    return NULL;
}

static hid_slot_t *alloc_slot(hid_host_device_handle_t handle, uint8_t proto, uint8_t sub_class)
{
    for (int i = 0; i < MAX_HID_SLOTS; i++) {
        if (!s_slots[i].in_use) {
            memset(&s_slots[i], 0, sizeof(s_slots[i]));
            s_slots[i].in_use = true;
            s_slots[i].handle = handle;
            s_slots[i].proto = proto;
            s_slots[i].sub_class = sub_class;
            return &s_slots[i];
        }
    }
    return NULL;
}

static void update_device_counts(void)
{
    uint8_t kbds = 0;
    uint8_t mice = 0;
    uint8_t other = 0;
    for (int i = 0; i < MAX_HID_SLOTS; i++) {
        if (!s_slots[i].in_use) {
            continue;
        }
        if (s_slots[i].proto == HID_PROTOCOL_KEYBOARD) {
            kbds++;
        } else if (s_slots[i].proto == HID_PROTOCOL_MOUSE) {
            mice++;
        } else {
            other++;
        }
    }
    portENTER_CRITICAL(&s_mux);
    s_status.keyboard_count = kbds;
    s_status.mouse_count = mice;
    s_status.other_hid_count = other;
    s_cursor_should_show = (mice > 0);
    if (mice == 0) {
        s_mouse_left_lvgl = false;
    }
    portEXIT_CRITICAL(&s_mux);
}

/* ============================================================================
 * Local P4 LVGL Key Translation (US QWERTY + CH-DE QWERTZ)
 * ============================================================================ */
static uint32_t hid_usage_to_lv_key(uint8_t usage, uint8_t mods)
{
    const bool shift = (mods & (HID_MOD_LSHIFT | HID_MOD_RSHIFT)) != 0;
    const bool upper = shift ^ s_caps_lock;
    const bool ch_de = (s_kbd_layout == BOARD_USB_KBD_LAYOUT_CH_DE);

    /* Special / navigation keys */
    switch (usage) {
    case HID_USAGE_ENTER:
    case HID_USAGE_KP_ENTER:
        return LV_KEY_ENTER;
    case HID_USAGE_ESC:
        return LV_KEY_ESC;
    case HID_USAGE_BACKSPACE:
        return LV_KEY_BACKSPACE;
    case HID_USAGE_DELETE:
        return LV_KEY_DEL;
    case HID_USAGE_TAB:
        return shift ? LV_KEY_PREV : LV_KEY_NEXT;
    case HID_USAGE_SPACE:
        return ' ';
    case HID_USAGE_RIGHT:
        return LV_KEY_RIGHT;
    case HID_USAGE_LEFT:
        return LV_KEY_LEFT;
    case HID_USAGE_DOWN:
        return LV_KEY_DOWN;
    case HID_USAGE_UP:
        return LV_KEY_UP;
    case HID_USAGE_HOME:
        return LV_KEY_HOME;
    case HID_USAGE_END:
        return LV_KEY_END;
    default:
        break;
    }

    /* Letters A..Z (swap Y and Z for CH-DE QWERTZ) */
    if (usage >= HID_USAGE_A && usage <= HID_USAGE_Z) {
        char base = (char)('a' + (usage - HID_USAGE_A));
        if (ch_de) {
            if (base == 'y') base = 'z';
            else if (base == 'z') base = 'y';
        }
        return (uint32_t)(upper ? (base - 'a' + 'A') : base);
    }

    /* Top number row 1..9, 0 */
    if (usage >= HID_USAGE_1 && usage <= HID_USAGE_0) {
        static const char k_us_num[10]    = {'1','2','3','4','5','6','7','8','9','0'};
        static const char k_us_shift[10]  = {'!','@','#','$','%','^','&','*','(',')'};
        static const char k_ch_shift[10]  = {'+','"','*','c','%','&','/','(',')','='};
        int idx = usage - HID_USAGE_1;
        if (!shift) {
            return (uint32_t)k_us_num[idx];
        }
        return (uint32_t)(ch_de ? k_ch_shift[idx] : k_us_shift[idx]);
    }

    /* Punctuation */
    if (ch_de) {
        switch (usage) {
        case HID_USAGE_MINUS:        return shift ? '?' : '\'';
        case HID_USAGE_EQUAL:        return shift ? '`' : '^';
        case HID_USAGE_LBRACKET:     return shift ? 'e' : 'u';
        case HID_USAGE_RBRACKET:     return shift ? '!' : '"';
        case HID_USAGE_BACKSLASH:
        case HID_USAGE_NONUS_HASH:   return shift ? '$' : '$';
        case HID_USAGE_SEMICOLON:    return shift ? 'e' : 'o';
        case HID_USAGE_APOSTROPHE:   return shift ? 'a' : 'a';
        case HID_USAGE_GRAVE:        return shift ? '~' : '#';
        case HID_USAGE_COMMA:        return shift ? ';' : ',';
        case HID_USAGE_DOT:          return shift ? ':' : '.';
        case HID_USAGE_SLASH:        return shift ? '_' : '-';
        case HID_USAGE_NONUS_BSLASH: return shift ? '>' : '<';
        default: break;
        }
    } else {
        switch (usage) {
        case HID_USAGE_MINUS:        return shift ? '_' : '-';
        case HID_USAGE_EQUAL:        return shift ? '+' : '=';
        case HID_USAGE_LBRACKET:     return shift ? '{' : '[';
        case HID_USAGE_RBRACKET:     return shift ? '}' : ']';
        case HID_USAGE_BACKSLASH:
        case HID_USAGE_NONUS_HASH:   return shift ? '|' : '\\';
        case HID_USAGE_SEMICOLON:    return shift ? ':' : ';';
        case HID_USAGE_APOSTROPHE:   return shift ? '"' : '\'';
        case HID_USAGE_GRAVE:        return shift ? '~' : '`';
        case HID_USAGE_COMMA:        return shift ? '<' : ',';
        case HID_USAGE_DOT:          return shift ? '>' : '.';
        case HID_USAGE_SLASH:        return shift ? '?' : '/';
        case HID_USAGE_NONUS_BSLASH: return shift ? '|' : '\\';
        default: break;
        }
    }

    /* Numeric keypad */
    switch (usage) {
    case HID_USAGE_KP_SLASH:    return '/';
    case HID_USAGE_KP_ASTERISK: return '*';
    case HID_USAGE_KP_MINUS:    return '-';
    case HID_USAGE_KP_PLUS:     return '+';
    case HID_USAGE_KP_DOT:      return s_num_lock ? '.' : LV_KEY_DEL;
    default: break;
    }
    if (usage >= HID_USAGE_KP_1 && usage <= HID_USAGE_KP_0) {
        if (s_num_lock) {
            return (usage == HID_USAGE_KP_0) ? '0' : (uint32_t)('1' + (usage - HID_USAGE_KP_1));
        }
        switch (usage) {
        case 0x5A: return LV_KEY_DOWN;
        case 0x5C: return LV_KEY_LEFT;
        case 0x5E: return LV_KEY_RIGHT;
        case 0x60: return LV_KEY_UP;
        case 0x5F: return LV_KEY_HOME;
        case 0x59: return LV_KEY_END;
        default: break;
        }
    }

    return 0;
}

static bool key_in_array(uint8_t key, const uint8_t arr[6])
{
    for (int i = 0; i < 6; i++) {
        if (arr[i] == key) {
            return true;
        }
    }
    return false;
}

/* ============================================================================
 * HID Boot Keyboard & Mouse Report Processing
 * ============================================================================ */
static void process_keyboard_report(hid_slot_t *slot, const uint8_t *data, size_t len)
{
    if (len < 8) {
        return;
    }

    const uint8_t curr_mod = data[0];
    const uint8_t *curr_keys = &data[2];

    /* Rollover error (all 0x01): keep previous state unchanged */
    if (curr_keys[0] == 0x01) {
        return;
    }

    const bool remote = remote_display_is_running();

    /* 1. Modifier edge transitions (Left/Right Ctrl, Shift, Alt, Super -> 0xE0..0xE7) */
    uint8_t mod_diff = curr_mod ^ slot->prev_mod;
    if (mod_diff != 0 && remote) {
        for (uint8_t bit = 0; bit < 8; bit++) {
            if (mod_diff & (1U << bit)) {
                bool pressed = (curr_mod & (1U << bit)) != 0;
                remote_display_send_key((uint8_t)(0xE0 + bit), curr_mod, pressed);
            }
        }
    }

    /* 2. Newly released keys */
    for (int i = 0; i < 6; i++) {
        uint8_t k = slot->prev_keys[i];
        if (k <= 0x03) {
            continue;
        }
        if (!key_in_array(k, curr_keys)) {
            if (remote) {
                remote_display_send_key(k, curr_mod, false);
            }
        }
    }

    /* 3. Newly pressed keys */
    for (int i = 0; i < 6; i++) {
        uint8_t k = curr_keys[i];
        if (k <= 0x03) {
            continue;
        }
        if (key_in_array(k, slot->prev_keys)) {
            continue;
        }

        /* Track Caps/Num Lock LEDs */
        if (k == HID_USAGE_CAPS_LOCK || k == HID_USAGE_NUM_LOCK) {
            if (k == HID_USAGE_CAPS_LOCK) {
                s_caps_lock = !s_caps_lock;
            } else {
                s_num_lock = !s_num_lock;
            }
            if (s_hid_evt_queue) {
                hid_task_evt_t led_evt = {
                    .type = HID_TASK_EVT_UPDATE_LEDS,
                    .handle = slot->handle,
                    .led_bits = (uint8_t)((s_num_lock ? 0x01 : 0x00) | (s_caps_lock ? 0x02 : 0x00)),
                };
                xQueueSend(s_hid_evt_queue, &led_evt, 0);
            }
        }

        if (remote) {
            /* Ctrl + Alt + Esc (or Ctrl + Alt + Q) exits Remote Desktop cleanly */
            bool has_ctrl = (curr_mod & (HID_MOD_LCTRL | HID_MOD_RCTRL)) != 0;
            bool has_alt  = (curr_mod & (HID_MOD_LALT  | HID_MOD_RALT))  != 0;
            if (has_ctrl && has_alt && (k == HID_USAGE_ESC || k == 0x14 /* Q */)) {
                ESP_LOGI(TAG, "Keyboard shortcut Ctrl+Alt+Esc/Q: stopping Remote Desktop");
                remote_display_stop();
                continue;
            }
            remote_display_send_key(k, curr_mod, true);
        } else {
            bool has_ctrl  = (curr_mod & (HID_MOD_LCTRL | HID_MOD_RCTRL)) != 0;
            bool has_shift = (curr_mod & (HID_MOD_LSHIFT | HID_MOD_RSHIFT)) != 0;
            uint32_t lv_key = 0;
            if (has_ctrl && k == 0x16 /* S */) {
                lv_key = LV_KEY_SENTINEL_CTRL_S;
            } else if (has_ctrl && k == 0x06 /* C */) {
                lv_key = LV_KEY_SENTINEL_CTRL_C;
            } else if (has_ctrl && k == 0x07 /* D */) {
                lv_key = LV_KEY_SENTINEL_CTRL_D;
            } else if (has_ctrl && k == 0x0F /* L */) {
                lv_key = LV_KEY_SENTINEL_CTRL_L;
            } else if (has_ctrl && (k == HID_USAGE_ENTER || k == HID_USAGE_KP_ENTER)) {
                lv_key = LV_KEY_SENTINEL_CTRL_ENTER;
            } else if (!has_ctrl && !has_shift && k == HID_USAGE_TAB) {
                lv_key = LV_KEY_SENTINEL_TAB;
            } else {
                lv_key = hid_usage_to_lv_key(k, curr_mod);
            }
            if (lv_key != 0 && s_lv_key_queue != NULL) {
                xQueueSend(s_lv_key_queue, &lv_key, 0);
            }
        }
    }

    slot->prev_mod = curr_mod;
    memcpy(slot->prev_keys, curr_keys, 6);
}

static void process_mouse_report(hid_slot_t *slot, const uint8_t *data, size_t len)
{
    if (len < 3) {
        return;
    }

    const uint8_t btns = data[0];
    const int8_t dx = (int8_t)data[1];
    const int8_t dy = (int8_t)data[2];
    const int8_t wheel = (len >= 4) ? (int8_t)data[3] : 0;

    /* Mild pointer acceleration for comfortable 480x800 navigation */
    int32_t step_x = dx;
    int32_t step_y = dy;
    if (step_x > 10 || step_x < -10) step_x = (step_x * 3) / 2;
    if (step_y > 10 || step_y < -10) step_y = (step_y * 3) / 2;

    int32_t max_w = s_log_w;
    int32_t max_h = s_log_h;
    if (max_w < 1) max_w = BOARD_LCD_H_RES;
    if (max_h < 1) max_h = BOARD_LCD_V_RES;

    const bool remote = remote_display_is_running();

    int32_t new_x, new_y;
    portENTER_CRITICAL(&s_mux);
    new_x = s_mouse_x + step_x;
    new_y = s_mouse_y + step_y;
    if (new_x < 0) new_x = 0;
    if (new_x >= max_w) new_x = max_w - 1;
    if (new_y < 0) new_y = 0;
    if (new_y >= max_h) new_y = max_h - 1;
    s_mouse_x = new_x;
    s_mouse_y = new_y;
    s_cursor_should_show = true;

    bool over_exit = remote && remote_display_point_is_over_exit(new_x, new_y);
    if (!remote || over_exit) {
        s_mouse_left_lvgl = (btns & 0x01) != 0;
        if (!remote && wheel != 0) {
            int32_t acc = (int32_t)s_mouse_wheel_accum + (int32_t)wheel;
            if (acc > 32) acc = 32;
            if (acc < -32) acc = -32;
            s_mouse_wheel_accum = (int16_t)acc;
        }
    } else {
        /* Suppress LVGL click on remote image widget so on_remote_touch doesn't duplicate USB mouse */
        s_mouse_left_lvgl = false;
    }
    portEXIT_CRITICAL(&s_mux);

    if (remote) {
        if (dx != 0 || dy != 0) {
            remote_display_send_mouse_move(new_x, new_y, btns);
        }

        uint8_t btn_diff = btns ^ slot->prev_buttons;
        if (btn_diff != 0 && !over_exit) {
            /* USB HID bits: bit0=Left(X11 1), bit1=Right(X11 3), bit2=Middle(X11 2) */
            static const uint8_t k_hid_bit_to_x11[3] = {1, 3, 2};
            for (int b = 0; b < 3; b++) {
                if (btn_diff & (1U << b)) {
                    bool pressed = (btns & (1U << b)) != 0;
                    remote_display_send_mouse_button(k_hid_bit_to_x11[b], pressed, new_x, new_y);
                }
            }
        }

        if (wheel != 0 && !over_exit) {
            remote_display_send_mouse_wheel(wheel, new_x, new_y);
        }
    }

    slot->prev_buttons = btns;
}

static void release_slot_state(hid_slot_t *slot)
{
    if (!slot || !slot->in_use) {
        return;
    }
    bool remote = remote_display_is_running();
    if (slot->proto == HID_PROTOCOL_KEYBOARD && remote) {
        for (int i = 0; i < 6; i++) {
            if (slot->prev_keys[i] > 0x03) {
                remote_display_send_key(slot->prev_keys[i], 0, false);
            }
        }
        for (uint8_t bit = 0; bit < 8; bit++) {
            if (slot->prev_mod & (1U << bit)) {
                remote_display_send_key((uint8_t)(0xE0 + bit), 0, false);
            }
        }
    } else if (slot->proto == HID_PROTOCOL_MOUSE && remote) {
        static const uint8_t k_hid_bit_to_x11[3] = {1, 3, 2};
        for (int b = 0; b < 3; b++) {
            if (slot->prev_buttons & (1U << b)) {
                remote_display_send_mouse_button(k_hid_bit_to_x11[b], false, s_mouse_x, s_mouse_y);
            }
        }
    }
    memset(slot, 0, sizeof(*slot));
}

/* ============================================================================
 * USB Host HID Callbacks & Background Tasks
 * ============================================================================ */
static void hid_interface_cb(hid_host_device_handle_t handle,
                             const hid_host_interface_event_t event,
                             void *arg)
{
    (void)arg;
    hid_slot_t *slot = find_slot_by_handle(handle);

    switch (event) {
    case HID_HOST_INTERFACE_EVENT_INPUT_REPORT: {
        uint8_t data[64] = {0};
        size_t data_len = 0;
        if (hid_host_device_get_raw_input_report_data(handle, data, sizeof(data), &data_len) == ESP_OK && slot) {
            if (slot->proto == HID_PROTOCOL_KEYBOARD) {
                process_keyboard_report(slot, data, data_len);
            } else if (slot->proto == HID_PROTOCOL_MOUSE) {
                process_mouse_report(slot, data, data_len);
            }
        }
        break;
    }

    case HID_HOST_INTERFACE_EVENT_DISCONNECTED: {
        uint8_t proto = slot ? slot->proto : HID_PROTOCOL_NONE;
        ESP_LOGI(TAG, "USB HID %s disconnected",
                 proto == HID_PROTOCOL_KEYBOARD ? "keyboard" :
                 proto == HID_PROTOCOL_MOUSE ? "mouse" : "device");
        release_slot_state(slot);
        update_device_counts();
        set_last_event(proto == HID_PROTOCOL_KEYBOARD ? "Keyboard disconnected" :
                       proto == HID_PROTOCOL_MOUSE ? "Mouse disconnected" : "HID disconnected");
        esp_err_t err = hid_host_device_close(handle);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "hid_host_device_close returned %s", esp_err_to_name(err));
        }
        break;
    }

    case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
        ESP_LOGD(TAG, "USB HID transfer error");
        break;

    default:
        break;
    }
}

static void hid_driver_cb(hid_host_device_handle_t handle,
                          const hid_host_driver_event_t event,
                          void *arg)
{
    (void)arg;
    if (event == HID_HOST_DRIVER_EVENT_CONNECTED && s_hid_evt_queue) {
        hid_task_evt_t evt = {
            .type = HID_TASK_EVT_CONNECTED,
            .handle = handle,
            .led_bits = 0,
        };
        if (xQueueSend(s_hid_evt_queue, &evt, 0) != pdTRUE) {
            ESP_LOGW(TAG, "HID event queue full, dropping connect event");
        }
    }
}

static void handle_hid_connect(hid_host_device_handle_t handle)
{
    hid_host_dev_params_t params = {0};
    if (hid_host_device_get_params(handle, &params) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to get HID params");
        return;
    }

    ESP_LOGI(TAG, "USB HID interface attached: addr=%u iface=%u sub_class=%u proto=%u",
             params.addr, params.iface_num, params.sub_class, params.proto);

    if (params.proto != HID_PROTOCOL_KEYBOARD && params.proto != HID_PROTOCOL_MOUSE) {
        ESP_LOGD(TAG, "Skipping non-keyboard/mouse HID interface (proto=%u)", params.proto);
        return;
    }

    hid_slot_t *slot = alloc_slot(handle, params.proto, params.sub_class);
    if (!slot) {
        ESP_LOGW(TAG, "No free HID slots (max %d)", MAX_HID_SLOTS);
        return;
    }

    const hid_host_device_config_t dev_cfg = {
        .callback = hid_interface_cb,
        .callback_arg = NULL,
    };

    esp_err_t err = hid_host_device_open(handle, &dev_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "hid_host_device_open failed: %s", esp_err_to_name(err));
        memset(slot, 0, sizeof(*slot));
        return;
    }

    if (params.sub_class == HID_SUBCLASS_BOOT_INTERFACE) {
        /* Request Boot protocol for consistent 8B keyboard / 3-4B mouse reports.
         * Non-fatal: some mice/dongles STALL Set_Protocol or Set_Idle and still work. */
        err = hid_class_request_set_protocol(handle, HID_REPORT_PROTOCOL_BOOT);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Set_Protocol(BOOT) returned %s (continuing)", esp_err_to_name(err));
        }
        if (params.proto == HID_PROTOCOL_KEYBOARD) {
            err = hid_class_request_set_idle(handle, 0, 0);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Set_Idle(0) returned %s (continuing)", esp_err_to_name(err));
            }
        }
    }

    err = hid_host_device_start(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "hid_host_device_start failed: %s", esp_err_to_name(err));
        hid_host_device_close(handle);
        memset(slot, 0, sizeof(*slot));
        return;
    }

    /* Best-effort device info for UI display */
    hid_host_dev_info_t info = {0};
    char desc[96];
    const char *kind = (params.proto == HID_PROTOCOL_KEYBOARD) ? "Keyboard" : "Mouse";
    if (hid_host_get_device_info(handle, &info) == ESP_OK && info.VID != 0) {
        snprintf(desc, sizeof(desc), "%s connected (%04X:%04X)", kind, info.VID, info.PID);
    } else {
        snprintf(desc, sizeof(desc), "%s connected (addr %u)", kind, params.addr);
    }

    update_device_counts();
    set_last_event(desc);
    ESP_LOGI(TAG, "%s", desc);
}

static void hid_event_task(void *arg)
{
    (void)arg;
    hid_task_evt_t evt;
    while (true) {
        if (xQueueReceive(s_hid_evt_queue, &evt, portMAX_DELAY) == pdTRUE) {
            if (evt.type == HID_TASK_EVT_CONNECTED) {
                handle_hid_connect(evt.handle);
            } else if (evt.type == HID_TASK_EVT_UPDATE_LEDS) {
                uint8_t leds = evt.led_bits;
                if (find_slot_by_handle(evt.handle) != NULL) {
                    (void)hid_class_request_set_report(evt.handle, HID_REPORT_TYPE_OUTPUT, 0, &leds, 1);
                }
            }
        }
    }
}

static void scan_client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    (void)event_msg;
    (void)arg;
}

static void usb_str_desc_to_ascii(const usb_str_desc_t *sd, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) return;
    dst[0] = '\0';
    if (!sd || sd->bLength <= 2) return;
    size_t nchars = (size_t)(sd->bLength - 2) / 2;
    size_t out = 0;
    for (size_t i = 0; i < nchars && out + 1 < dst_sz; i++) {
        uint16_t wc = sd->wData[i];
        if (wc == 0) break;
        dst[out++] = (wc >= 0x20 && wc <= 0x7e) ? (char)wc : '?';
    }
    /* Trim trailing whitespace */
    while (out > 0 && dst[out - 1] == ' ') out--;
    dst[out] = '\0';
}

static void usb_host_lib_task(void *arg)
{
    (void)arg;
    while (true) {
        /* Re-assert FS/LS-only mode before/after any root port soft-reset on hot-unplug */
        ensure_fsls_only_mode();
        uint32_t event_flags = 0;
        esp_err_t err = usb_host_lib_handle_events(pdMS_TO_TICKS(50), &event_flags);
        ensure_fsls_only_mode();
        if (s_scan_client) {
            (void)usb_host_client_handle_events(s_scan_client, 0);
        }
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "usb_host_lib_handle_events: %s", esp_err_to_name(err));
        }
    }
}

/* ============================================================================
 * LVGL 9 Input Device Callbacks (run inside LVGL task under LVGL lock)
 * ============================================================================ */
static void lv_mouse_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    lv_display_t *disp = lv_indev_get_display(indev);
    if (!disp) {
        disp = s_disp;
    }

    int32_t log_w = disp ? lv_display_get_horizontal_resolution(disp) : BOARD_LCD_H_RES;
    int32_t log_h = disp ? lv_display_get_vertical_resolution(disp) : BOARD_LCD_V_RES;
    int32_t phys_w = disp ? lv_display_get_physical_horizontal_resolution(disp) : BOARD_LCD_H_RES;
    int32_t phys_h = disp ? lv_display_get_physical_vertical_resolution(disp) : BOARD_LCD_V_RES;
    lv_display_rotation_t rot = disp ? lv_display_get_rotation(disp) : LV_DISPLAY_ROTATION_0;

    s_log_w = log_w;
    s_log_h = log_h;

    int32_t lx, ly;
    bool pressed;
    int16_t wheel;
    bool show_cursor;

    portENTER_CRITICAL(&s_mux);
    if (s_mouse_x >= log_w) s_mouse_x = log_w - 1;
    if (s_mouse_y >= log_h) s_mouse_y = log_h - 1;
    if (s_mouse_x < 0) s_mouse_x = 0;
    if (s_mouse_y < 0) s_mouse_y = 0;
    lx = s_mouse_x;
    ly = s_mouse_y;
    pressed = s_mouse_left_lvgl;
    wheel = s_mouse_wheel_accum;
    s_mouse_wheel_accum = 0;
    show_cursor = s_cursor_should_show;
    portEXIT_CRITICAL(&s_mux);

    /* Update cursor visibility safely inside LVGL task */
    if (s_cursor_obj) {
        bool hidden = lv_obj_has_flag(s_cursor_obj, LV_OBJ_FLAG_HIDDEN);
        if (show_cursor && hidden) {
            lv_obj_remove_flag(s_cursor_obj, LV_OBJ_FLAG_HIDDEN);
        } else if (!show_cursor && !hidden) {
            lv_obj_add_flag(s_cursor_obj, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* Inverse-rotate logical (lx, ly) -> physical (px, py) because LVGL 9 applies
     * lv_display_rotate_point(disp, &data->point) inside indev_pointer_proc(). */
    int32_t px = lx;
    int32_t py = ly;
    switch (rot) {
    case LV_DISPLAY_ROTATION_90:
        px = ly;
        py = phys_h - lx - 1;
        break;
    case LV_DISPLAY_ROTATION_180:
        px = phys_w - lx - 1;
        py = phys_h - ly - 1;
        break;
    case LV_DISPLAY_ROTATION_270:
        px = phys_w - ly - 1;
        py = lx;
        break;
    case LV_DISPLAY_ROTATION_0:
    default:
        break;
    }

    data->point.x = px;
    data->point.y = py;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->enc_diff = wheel;
}

static void lv_kbd_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;

    if (s_lv_key_release_pending) {
        data->key = s_lv_active_key;
        data->state = LV_INDEV_STATE_RELEASED;
        s_lv_key_release_pending = false;
        data->continue_reading = (s_lv_key_queue && uxQueueMessagesWaiting(s_lv_key_queue) > 0);
        return;
    }

    uint32_t next_key = 0;
    while (s_lv_key_queue && xQueueReceive(s_lv_key_queue, &next_key, 0) == pdTRUE) {
        if (next_key == LV_KEY_SENTINEL_TAB) {
            if (s_shortcut_cb && s_shortcut_cb(BOARD_USB_SHORTCUT_TAB)) {
                continue;
            }
            next_key = LV_KEY_NEXT;
        } else if (next_key == LV_KEY_SENTINEL_CTRL_S) {
            if (s_shortcut_cb) {
                (void)s_shortcut_cb(BOARD_USB_SHORTCUT_CTRL_S);
            }
            continue;
        } else if (next_key == LV_KEY_SENTINEL_CTRL_ENTER) {
            if (s_shortcut_cb) {
                (void)s_shortcut_cb(BOARD_USB_SHORTCUT_CTRL_ENTER);
            }
            continue;
        } else if (next_key == LV_KEY_SENTINEL_CTRL_C) {
            if (s_shortcut_cb) {
                (void)s_shortcut_cb(BOARD_USB_SHORTCUT_CTRL_C);
            }
            continue;
        } else if (next_key == LV_KEY_SENTINEL_CTRL_D) {
            if (s_shortcut_cb) {
                (void)s_shortcut_cb(BOARD_USB_SHORTCUT_CTRL_D);
            }
            continue;
        } else if (next_key == LV_KEY_SENTINEL_CTRL_L) {
            if (s_shortcut_cb) {
                (void)s_shortcut_cb(BOARD_USB_SHORTCUT_CTRL_L);
            }
            continue;
        }

        s_lv_active_key = next_key;
        s_lv_key_release_pending = true;
        data->key = next_key;
        data->state = LV_INDEV_STATE_PRESSED;
        data->continue_reading = true;
        if (s_local_key_cb) {
            s_local_key_cb();
        }
        return;
    }

    data->key = s_lv_active_key;
    data->state = LV_INDEV_STATE_RELEASED;
    data->continue_reading = false;
}

/* ============================================================================
 * Public API
 * ============================================================================ */
esp_err_t board_usb_hid_init(lv_display_t *disp)
{
    if (s_status.initialized) {
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(disp != NULL, ESP_ERR_INVALID_ARG, TAG, "disp is NULL");
    s_disp = disp;

    memset(s_slots, 0, sizeof(s_slots));

    s_hid_evt_queue = xQueueCreate(HID_EVT_QUEUE_LEN, sizeof(hid_task_evt_t));
    s_lv_key_queue  = xQueueCreate(LV_KEY_QUEUE_LEN, sizeof(uint32_t));
    ESP_RETURN_ON_FALSE(s_hid_evt_queue && s_lv_key_queue, ESP_ERR_NO_MEM, TAG, "Queue alloc failed");

    /* 1. Install USB Host Library on ESP32-P4 USB3 (High-Speed OTG PHY, BIT0).
     *    Keep root port unpowered until HCFG.fslssupp=1 is set so external USB 2.0
     *    hubs enumerate in Full-Speed mode (allowing downstream LS/FS HID devices!). */
    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .root_port_unpowered = true,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
        .peripheral_map = BOARD_USB_HOST_PERIPH_MAP,
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_cfg), TAG, "usb_host_install failed");

    ensure_fsls_only_mode();
    esp_err_t pwr_err = usb_host_lib_set_root_port_power(true);
    if (pwr_err != ESP_OK) {
        ESP_LOGW(TAG, "usb_host_lib_set_root_port_power failed: %s", esp_err_to_name(pwr_err));
    }

    /* 2. Start USB Host Library daemon task on Core 0 */
    BaseType_t ok = xTaskCreatePinnedToCore(usb_host_lib_task, "usb_host_lib", 4096, NULL, 6, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "usb_host_lib task failed");

    /* 3. Start HID connect/LED worker task */
    ok = xTaskCreatePinnedToCore(hid_event_task, "usb_hid_evt", 4096, NULL, 5, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "usb_hid_evt task failed");

    /* 4. Install USB Host HID Class Driver */
    const hid_host_driver_config_t hid_cfg = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = 0,
        .callback = hid_driver_cb,
        .callback_arg = NULL,
    };
    ESP_RETURN_ON_ERROR(hid_host_install(&hid_cfg), TAG, "hid_host_install failed");

    /* 4b. Register lightweight read-only USB Host client for scanning/listing all USB devices */
    const usb_host_client_config_t scan_cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = {
            .client_event_callback = scan_client_event_cb,
            .callback_arg = NULL,
        },
    };
    esp_err_t sc_err = usb_host_client_register(&scan_cfg, &s_scan_client);
    if (sc_err != ESP_OK) {
        ESP_LOGW(TAG, "USB scanner client register failed: %s", esp_err_to_name(sc_err));
        s_scan_client = NULL;
    }

    /* 5. Register LVGL 9 Mouse Pointer (with arrow cursor on sys layer) + Keypad */
    if (board_display_lock(2000)) {
        lv_group_t *def_grp = lv_group_get_default();
        if (!def_grp) {
            def_grp = lv_group_create();
            lv_group_set_default(def_grp);
        }

        s_mouse_indev = lv_indev_create();
        lv_indev_set_type(s_mouse_indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(s_mouse_indev, lv_mouse_read_cb);
        lv_indev_set_display(s_mouse_indev, disp);

        /* Place cursor on lv_layer_sys() so it stays visible above both dashboard and remote overlay */
        s_cursor_obj = lv_image_create(lv_layer_sys());
        lv_image_set_src(s_cursor_obj, &img_cursor);
        lv_obj_add_flag(s_cursor_obj, LV_OBJ_FLAG_HIDDEN);
        lv_indev_set_cursor(s_mouse_indev, s_cursor_obj);

        s_kbd_indev = lv_indev_create();
        lv_indev_set_type(s_kbd_indev, LV_INDEV_TYPE_KEYPAD);
        lv_indev_set_read_cb(s_kbd_indev, lv_kbd_read_cb);
        lv_indev_set_display(s_kbd_indev, disp);
        lv_indev_set_group(s_kbd_indev, def_grp);

        board_display_unlock();
    }

    portENTER_CRITICAL(&s_mux);
    s_status.initialized = true;
    s_status.fsls_hub_mode = true;
    strlcpy(s_status.last_event, "Ready — plug USB hub/mouse/kbd into High-Speed USB-C", sizeof(s_status.last_event));
    portEXIT_CRITICAL(&s_mux);

    ESP_LOGI(TAG, "USB Host HID initialized (USB3 OTG FS/LS Hub mode, LVGL mouse + keyboard active)");
    return ESP_OK;
}

void board_usb_hid_get_status(board_usb_hid_status_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *out = s_status;
    portEXIT_CRITICAL(&s_mux);
}

static bool addr_has_active_hid_slot(uint8_t addr)
{
    for (int i = 0; i < MAX_HID_SLOTS; i++) {
        if (!s_slots[i].in_use || !s_slots[i].handle) continue;
        hid_host_dev_params_t p = {0};
        if (hid_host_device_get_params(s_slots[i].handle, &p) == ESP_OK && p.addr == addr) {
            return true;
        }
    }
    return false;
}

size_t board_usb_hid_scan_devices(board_usb_dev_info_t *out_list, size_t max_count)
{
    if (!out_list || max_count == 0 || !s_status.initialized || !s_scan_client) {
        return 0;
    }

    uint8_t addr_list[BOARD_USB_MAX_SCAN_DEVICES];
    int list_cap = (int)(max_count < BOARD_USB_MAX_SCAN_DEVICES ? max_count : BOARD_USB_MAX_SCAN_DEVICES);
    int num_dev = 0;
    if (usb_host_device_addr_list_fill(list_cap, addr_list, &num_dev) != ESP_OK || num_dev <= 0) {
        return 0;
    }

    size_t written = 0;
    for (int i = 0; i < num_dev && written < max_count; i++) {
        uint8_t addr = addr_list[i];
        usb_device_handle_t dev_hdl = NULL;
        if (usb_host_device_open(s_scan_client, addr, &dev_hdl) != ESP_OK || !dev_hdl) {
            continue;
        }

        board_usb_dev_info_t *d = &out_list[written];
        memset(d, 0, sizeof(*d));
        d->addr = addr;
        d->hid_active = addr_has_active_hid_slot(addr);

        usb_device_info_t dev_info = {0};
        if (usb_host_device_info(dev_hdl, &dev_info) == ESP_OK) {
            d->speed = (uint8_t)dev_info.speed;
            usb_str_desc_to_ascii(dev_info.str_desc_manufacturer, d->manufacturer, sizeof(d->manufacturer));
            usb_str_desc_to_ascii(dev_info.str_desc_product, d->product, sizeof(d->product));
            usb_str_desc_to_ascii(dev_info.str_desc_serial_num, d->serial, sizeof(d->serial));
        }

        const usb_device_desc_t *dev_desc = NULL;
        if (usb_host_get_device_descriptor(dev_hdl, &dev_desc) == ESP_OK && dev_desc) {
            d->vid = dev_desc->idVendor;
            d->pid = dev_desc->idProduct;
            d->dev_class = dev_desc->bDeviceClass;
            d->dev_subclass = dev_desc->bDeviceSubClass;
            d->dev_proto = dev_desc->bDeviceProtocol;
            if (d->dev_class == 0x09) {
                d->is_hub = true;
            }
        }

        bool has_cdc = false;
        bool has_msc = false;
        bool has_audio = false;
        bool has_video = false;
        bool has_wireless = false;
        bool has_vendor = false;

        const usb_config_desc_t *cfg_desc = NULL;
        if (usb_host_get_active_config_descriptor(dev_hdl, &cfg_desc) == ESP_OK && cfg_desc) {
            const uint8_t *raw = (const uint8_t *)cfg_desc;
            size_t total = cfg_desc->wTotalLength;
            size_t off = 0;
            while (off + 2 <= total) {
                uint8_t blen = raw[off];
                uint8_t btype = raw[off + 1];
                if (blen < 2 || off + blen > total) break;
                if (btype == 0x04 /* INTERFACE */ && blen >= 9) {
                    uint8_t icls = raw[off + 5];
                    uint8_t iproto = raw[off + 7];
                    if (icls == 0x03 /* HID */) {
                        d->is_hid = true;
                        if (iproto == 1) d->is_keyboard = true;
                        else if (iproto == 2) d->is_mouse = true;
                    } else if (icls == 0x09) {
                        d->is_hub = true;
                    } else if (icls == 0x02 || icls == 0x0A) {
                        has_cdc = true;
                    } else if (icls == 0x08) {
                        has_msc = true;
                    } else if (icls == 0x01) {
                        has_audio = true;
                    } else if (icls == 0x0E) {
                        has_video = true;
                    } else if (icls == 0xE0) {
                        has_wireless = true;
                    } else if (icls == 0xFF) {
                        has_vendor = true;
                    }
                }
                off += blen;
            }
        }

        if (d->is_keyboard && d->is_mouse) {
            strlcpy(d->kind, "Keyboard+Mouse", sizeof(d->kind));
        } else if (d->is_keyboard) {
            strlcpy(d->kind, "Keyboard", sizeof(d->kind));
        } else if (d->is_mouse) {
            strlcpy(d->kind, "Mouse", sizeof(d->kind));
        } else if (d->is_hub) {
            strlcpy(d->kind, "USB Hub", sizeof(d->kind));
        } else if (d->is_hid) {
            strlcpy(d->kind, "HID Device", sizeof(d->kind));
        } else if (has_cdc) {
            strlcpy(d->kind, "USB Serial", sizeof(d->kind));
        } else if (has_msc) {
            strlcpy(d->kind, "Mass Storage", sizeof(d->kind));
        } else if (has_audio) {
            strlcpy(d->kind, "USB Audio", sizeof(d->kind));
        } else if (has_video) {
            strlcpy(d->kind, "USB Camera", sizeof(d->kind));
        } else if (has_wireless) {
            strlcpy(d->kind, "Wireless/BT", sizeof(d->kind));
        } else if (has_vendor) {
            strlcpy(d->kind, "Vendor USB", sizeof(d->kind));
        } else {
            snprintf(d->kind, sizeof(d->kind), "USB Class 0x%02X", d->dev_class);
        }

        (void)usb_host_device_close(s_scan_client, dev_hdl);
        written++;
    }

    ESP_LOGI(TAG, "USB bus scan found %u device(s)", (unsigned)written);
    return written;
}

size_t board_usb_hid_rescan_bus(board_usb_dev_info_t *out_list, size_t max_count)
{
    if (!s_status.initialized) {
        return 0;
    }
    set_last_event("Power-cycling USB OTG port to rescan bus...");
    (void)usb_host_lib_set_root_port_power(false);
    vTaskDelay(pdMS_TO_TICKS(250));
    ensure_fsls_only_mode();
    (void)usb_host_lib_set_root_port_power(true);
    vTaskDelay(pdMS_TO_TICKS(1000));
    ensure_fsls_only_mode();

    size_t count = board_usb_hid_scan_devices(out_list, max_count);
    char msg[96];
    snprintf(msg, sizeof(msg), "USB bus rescan complete: %u device(s) found", (unsigned)count);
    set_last_event(msg);
    return count;
}

void board_usb_hid_set_kbd_layout(board_usb_kbd_layout_t layout)
{
    s_kbd_layout = layout;
}

board_usb_kbd_layout_t board_usb_hid_get_kbd_layout(void)
{
    return s_kbd_layout;
}

void board_usb_hid_set_local_key_cb(board_usb_hid_local_key_cb_t cb)
{
    s_local_key_cb = cb;
}

void board_usb_hid_set_shortcut_cb(board_usb_hid_shortcut_cb_t cb)
{
    s_shortcut_cb = cb;
}

lv_indev_t *board_usb_hid_get_mouse_indev(void)
{
    return s_mouse_indev;
}

lv_indev_t *board_usb_hid_get_kbd_indev(void)
{
    return s_kbd_indev;
}
