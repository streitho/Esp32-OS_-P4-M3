#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*ui_editor_run_py_cb_t)(const char *code, const char *filename);

/** Build the onboard Simple Formatted Text Editor tab (SD load/save, toolbar, formatted preview). */
void ui_editor_build_tab(lv_obj_t *tab, lv_event_cb_t ta_kbd_cb, ui_editor_run_py_cb_t run_py_cb);

/** Save current file to microSD (also invoked by Ctrl+S USB keyboard shortcut). */
bool ui_editor_save_now(void);

/** Copy current filename & draft into app_prefs for NVS persistence. */
void ui_editor_sync_prefs(void);

/** Refresh SD card file list chips. */
void ui_editor_refresh_files(void);

/** Check whether the editor textarea currently holds focus. */
bool ui_editor_is_focused(void);

#ifdef __cplusplus
}
#endif
