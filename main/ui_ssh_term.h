#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Build the interactive SSH Terminal + Python Autocomplete tab. */
void ui_ssh_term_build_tab(lv_obj_t *tab, lv_event_cb_t ta_kbd_cb);

/** Trigger Tab-autocomplete (local Python/shell chips or remote SSH Tab) when SSH input is focused. */
bool ui_ssh_term_handle_tab(void);

/** Trigger Ctrl+Enter send when SSH input is focused. */
bool ui_ssh_term_handle_run_shortcut(void);

/** Trigger Ctrl+C / Ctrl+D / Ctrl+L when SSH input is focused (ctrl_char = 0x03, 0x04, 0x0c). */
bool ui_ssh_term_handle_ctrl(uint8_t ctrl_char);

/** Copy current SSH host/user/pass form fields into app_prefs for NVS persistence. */
void ui_ssh_term_sync_prefs(void);

/** Notify SSH terminal of display rotation so PTY cols/rows update cleanly. */
void ui_ssh_term_on_rotation(lv_display_rotation_t rot);

#ifdef __cplusplus
}
#endif
