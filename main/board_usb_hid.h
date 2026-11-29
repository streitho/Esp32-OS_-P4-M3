#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BOARD_USB_KBD_LAYOUT_US = 0,
    BOARD_USB_KBD_LAYOUT_CH_DE = 1,
} board_usb_kbd_layout_t;

typedef struct {
    bool initialized;
    uint8_t keyboard_count;
    uint8_t mouse_count;
    uint8_t other_hid_count;
    bool fsls_hub_mode;
    char last_event[96];
} board_usb_hid_status_t;

#define BOARD_USB_MAX_SCAN_DEVICES  12

typedef struct {
    uint8_t addr;
    uint16_t vid;
    uint16_t pid;
    uint8_t speed;          /* 0=LS, 1=FS, 2=HS */
    uint8_t dev_class;
    uint8_t dev_subclass;
    uint8_t dev_proto;
    bool is_keyboard;
    bool is_mouse;
    bool is_hid;
    bool is_hub;
    bool hid_active;        /* currently bound & active in LVGL/Remote HID driver */
    char kind[24];          /* e.g. "Keyboard", "Mouse", "Keyboard+Mouse", "USB Hub", "USB Serial" */
    char manufacturer[48];
    char product[64];
    char serial[32];
} board_usb_dev_info_t;

/**
 * Initialize USB Host stack (USB3 High-Speed OTG port forced to Full/Low-Speed
 * so external USB 2.0 hubs + LS/FS HID mice & keyboards enumerate reliably on ESP32-P4)
 * and register LVGL mouse pointer (with cursor) and keypad input devices.
 */
esp_err_t board_usb_hid_init(lv_display_t *disp);

/** Copy live USB HID host status snapshot (thread-safe). */
void board_usb_hid_get_status(board_usb_hid_status_t *out);

/**
 * Enumerate ALL USB devices currently attached to the USB Host bus (keyboards, mice,
 * hubs, gamepads, serial adapters, storage, etc.) with VID:PID, speed, class, and strings.
 * Returns number of devices written into out_list (up to max_count).
 */
size_t board_usb_hid_scan_devices(board_usb_dev_info_t *out_list, size_t max_count);

/**
 * Power-cycle the USB-C OTG root port to force re-enumeration of hubs/mice/keyboards,
 * then wait briefly and scan all attached USB devices. Call from a worker task (blocks ~1.2s).
 */
size_t board_usb_hid_rescan_bus(board_usb_dev_info_t *out_list, size_t max_count);

/** Select local P4 LVGL keyboard layout (US QWERTY or Swiss/German QWERTZ). */
void board_usb_hid_set_kbd_layout(board_usb_kbd_layout_t layout);
board_usb_kbd_layout_t board_usb_hid_get_kbd_layout(void);

/** Optional callback invoked from LVGL context when a physical USB keyboard key is typed locally. */
typedef void (*board_usb_hid_local_key_cb_t)(void);
void board_usb_hid_set_local_key_cb(board_usb_hid_local_key_cb_t cb);

/** Optional callback invoked from LVGL context for special local shortcuts (e.g. Tab, Ctrl+S, Ctrl+Enter).
 *  Return true if consumed (suppresses default LVGL key delivery). */
typedef enum {
    BOARD_USB_SHORTCUT_TAB = 1,
    BOARD_USB_SHORTCUT_CTRL_S = 2,
    BOARD_USB_SHORTCUT_CTRL_ENTER = 3,
    BOARD_USB_SHORTCUT_CTRL_C = 4,
    BOARD_USB_SHORTCUT_CTRL_D = 5,
    BOARD_USB_SHORTCUT_CTRL_L = 6,
} board_usb_shortcut_t;
typedef bool (*board_usb_hid_shortcut_cb_t)(board_usb_shortcut_t shortcut);
void board_usb_hid_set_shortcut_cb(board_usb_hid_shortcut_cb_t cb);

/** Access LVGL input device handles (may be NULL before init). */
lv_indev_t *board_usb_hid_get_mouse_indev(void);
lv_indev_t *board_usb_hid_get_kbd_indev(void);

#ifdef __cplusplus
}
#endif
