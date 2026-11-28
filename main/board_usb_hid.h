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

/**
 * Initialize USB Host stack (USB3 High-Speed OTG port forced to Full/Low-Speed
 * so external USB 2.0 hubs + LS/FS HID mice & keyboards enumerate reliably on ESP32-P4)
 * and register LVGL mouse pointer (with cursor) and keypad input devices.
 */
esp_err_t board_usb_hid_init(lv_display_t *disp);

/** Copy live USB HID host status snapshot (thread-safe). */
void board_usb_hid_get_status(board_usb_hid_status_t *out);

/** Select local P4 LVGL keyboard layout (US QWERTY or Swiss/German QWERTZ). */
void board_usb_hid_set_kbd_layout(board_usb_kbd_layout_t layout);
board_usb_kbd_layout_t board_usb_hid_get_kbd_layout(void);

/** Optional callback invoked from LVGL context when a physical USB keyboard key is typed locally. */
typedef void (*board_usb_hid_local_key_cb_t)(void);
void board_usb_hid_set_local_key_cb(board_usb_hid_local_key_cb_t cb);

/** Access LVGL input device handles (may be NULL before init). */
lv_indev_t *board_usb_hid_get_mouse_indev(void);
lv_indev_t *board_usb_hid_get_kbd_indev(void);

#ifdef __cplusplus
}
#endif
