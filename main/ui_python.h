#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Build the onboard Python 3 / MicroPython REPL tab with live autocomplete & SD script runner. */
void ui_python_build_tab(lv_obj_t *tab, lv_event_cb_t ta_kbd_cb);

/** Execute a multi-line Python script (e.g., triggered from Notes Editor's "Run .py" button). */
void ui_python_run_script(const char *code, const char *filename);

/** Trigger Tab-autocomplete when focused on the Python input box (returns true if consumed). */
bool ui_python_handle_tab(void);

/** Trigger Ctrl+Enter execution when focused on the Python input box (returns true if consumed). */
bool ui_python_handle_run_shortcut(void);

/** Copy current REPL input into app_prefs for NVS persistence. */
void ui_python_sync_prefs(void);

#ifdef __cplusplus
}
#endif
