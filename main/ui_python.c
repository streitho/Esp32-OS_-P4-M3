#include "ui_python.h"
#include "app_prefs.h"
#include "board_display.h"
#include "board_pins.h"
#include "board_sdcard.h"
#include "py_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ui_python";

#define PY_CONSOLE_CAP  8192

static lv_obj_t *s_console_box = NULL;
static lv_obj_t *s_console_lbl = NULL;
static lv_obj_t *s_ac_row = NULL;
static lv_obj_t *s_input_ta = NULL;
static lv_obj_t *s_status_lbl = NULL;

static char *s_console_buf = NULL;
static size_t s_console_len = 0;
static py_autocomplete_t s_ac = {0};
static int s_hist_cursor = -1;

static void console_append_locked(const char *text)
{
    if (!text || !text[0] || !s_console_buf) return;
    size_t add = strlen(text);
    if (add >= PY_CONSOLE_CAP - 1) {
        text += add - (PY_CONSOLE_CAP - 1);
        add = PY_CONSOLE_CAP - 1;
        s_console_len = 0;
    } else if (s_console_len + add >= PY_CONSOLE_CAP - 1) {
        /* Trim oldest lines from the front */
        size_t drop = (s_console_len + add) - (PY_CONSOLE_CAP - 1) + 512;
        if (drop > s_console_len) drop = s_console_len;
        const char *nl = strchr(s_console_buf + drop, '\n');
        if (nl && (size_t)(nl - s_console_buf) < s_console_len) {
            drop = (size_t)(nl - s_console_buf) + 1;
        }
        memmove(s_console_buf, s_console_buf + drop, s_console_len - drop);
        s_console_len -= drop;
    }
    memcpy(s_console_buf + s_console_len, text, add);
    s_console_len += add;
    s_console_buf[s_console_len] = '\0';

    if (s_console_lbl) {
        lv_label_set_text(s_console_lbl, s_console_buf);
    }
    if (s_console_box) {
        lv_obj_scroll_to_y(s_console_box, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/* ============================================================================
 * Live Autocomplete UI Bar
 * ============================================================================ */
static void refresh_autocomplete(void);

static void apply_completion(const char *suggestion)
{
    if (!s_input_ta || !suggestion || suggestion[0] == '\0') return;
    const char *cur = lv_textarea_get_text(s_input_ta);
    if (!cur) cur = "";

    size_t cur_len = strlen(cur);
    size_t tok_start = s_ac.token_start;
    size_t tok_end = tok_start + s_ac.token_len;
    if (tok_start > cur_len) tok_start = cur_len;
    if (tok_end > cur_len) tok_end = cur_len;

    char next[512];
    size_t pos = 0;
    if (tok_start > 0 && tok_start < sizeof(next) - 1) {
        memcpy(next, cur, tok_start);
        pos = tok_start;
    }
    size_t slen = strlen(suggestion);
    if (pos + slen >= sizeof(next) - 1) {
        slen = sizeof(next) - 1 - pos;
    }
    memcpy(next + pos, suggestion, slen);
    pos += slen;
    size_t new_cursor_byte = pos;

    size_t tail = cur_len - tok_end;
    if (pos + tail >= sizeof(next) - 1) {
        tail = sizeof(next) - 1 - pos;
    }
    memcpy(next + pos, cur + tok_end, tail);
    pos += tail;
    next[pos] = '\0';

    lv_textarea_set_text(s_input_ta, next);
    lv_textarea_set_cursor_pos(s_input_ta, (int32_t)new_cursor_byte);
    ui_python_sync_prefs();
    refresh_autocomplete();
}

static void on_ac_chip_clicked(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx >= 0 && (size_t)idx < s_ac.count) {
        apply_completion(s_ac.items[idx]);
    }
}

static void refresh_autocomplete(void)
{
    if (!s_ac_row || !s_input_ta) return;
    const char *txt = lv_textarea_get_text(s_input_ta);
    uint32_t cpos = lv_textarea_get_cursor_pos(s_input_ta);
    py_engine_autocomplete(txt ? txt : "", (size_t)cpos, &s_ac);

    lv_obj_clean(s_ac_row);
    if (s_ac.count == 0) {
        lv_obj_t *l = lv_label_create(s_ac_row);
        lv_label_set_text(l, "Autocomplete: type p4., machine., os., math., or any symbol");
        lv_obj_set_style_text_color(l, lv_color_hex(0x64748B), 0);
        return;
    }

    for (size_t i = 0; i < s_ac.count; i++) {
        lv_obj_t *btn = lv_button_create(s_ac_row);
        lv_obj_set_style_bg_color(btn, i == 0 ? lv_color_hex(0x1D4ED8) : lv_color_hex(0x263147), 0);
        lv_obj_set_style_pad_hor(btn, 8, 0);
        lv_obj_set_style_pad_ver(btn, 4, 0);
        lv_obj_set_style_radius(btn, 8, 0);
        lv_obj_add_event_cb(btn, on_ac_chip_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_label_set_text(lv_label_create(btn), s_ac.items[i]);
    }
}

/* ============================================================================
 * Async Python Execution Worker (never blocks LVGL UI thread)
 * ============================================================================ */
typedef struct {
    char *code;
    char filename[64];
} py_run_arg_t;

static void py_exec_task(void *arg)
{
    py_run_arg_t *a = (py_run_arg_t *)arg;
    char *out = (char *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) out = (char *)malloc(4096);

    bool ok = false;
    if (out) {
        out[0] = '\0';
        (void)py_engine_exec(a->code, a->filename, out, 4096, &ok);
    }

    if (board_display_lock(500)) {
        if (out && out[0] != '\0') {
            console_append_locked(out);
            if (out[strlen(out) - 1] != '\n') {
                console_append_locked("\n");
            }
        }
        if (s_status_lbl) {
            lv_label_set_text(s_status_lbl, ok ? "Python Ready (Tab = autocomplete, Ctrl+Enter = Run)"
                                               : "Execution raised an exception (see output)");
        }
        refresh_autocomplete();
        board_display_unlock();
    }

    free(out);
    free(a->code);
    free(a);
    vTaskDelete(NULL);
}

void ui_python_run_script(const char *code, const char *filename)
{
    if (!code || code[0] == '\0') return;
    if (py_engine_is_busy()) {
        if (s_status_lbl) lv_label_set_text(s_status_lbl, "Python VM busy...");
        return;
    }

    /* Echo command to console */
    char hdr[160];
    if (strchr(code, '\n') != NULL) {
        snprintf(hdr, sizeof(hdr), ">>> # Run %s\n", filename ? filename : "<script>");
    } else {
        snprintf(hdr, sizeof(hdr), ">>> %.140s\n", code);
    }
    console_append_locked(hdr);
    if (s_status_lbl) {
        lv_label_set_text(s_status_lbl, "Running Python...");
    }

    py_run_arg_t *a = (py_run_arg_t *)calloc(1, sizeof(py_run_arg_t));
    if (!a) return;
    size_t len = strlen(code);
    a->code = (char *)heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!a->code) a->code = (char *)malloc(len + 1);
    if (!a->code) {
        free(a);
        return;
    }
    memcpy(a->code, code, len + 1);
    strlcpy(a->filename, filename ? filename : "<repl>", sizeof(a->filename));

    if (xTaskCreatePinnedToCore(py_exec_task, "py_run", 16384, a, 4, NULL, 1) != pdPASS) {
        free(a->code);
        free(a);
    }
}

/* ============================================================================
 * Button & Input Event Handlers
 * ============================================================================ */
static void run_current_input(void)
{
    if (!s_input_ta) return;
    const char *code = lv_textarea_get_text(s_input_ta);
    if (!code || code[0] == '\0') return;
    app_prefs_add_py_history(code);
    s_hist_cursor = -1;
    ui_python_run_script(code, "<repl>");
}

static void on_py_run_clicked(lv_event_t *e)
{
    (void)e;
    run_current_input();
}

static void on_py_tab_btn_clicked(lv_event_t *e)
{
    (void)e;
    if (s_ac.count > 0) {
        apply_completion(s_ac.items[0]);
    }
}

static void on_py_hist_prev_clicked(lv_event_t *e)
{
    (void)e;
    app_prefs_t *p = app_prefs_get();
    int next = s_hist_cursor + 1;
    if (next < APP_PREFS_PY_HIST_MAX && p->py_hist[next][0] != '\0') {
        s_hist_cursor = next;
        lv_textarea_set_text(s_input_ta, p->py_hist[s_hist_cursor]);
        lv_textarea_set_cursor_pos(s_input_ta, LV_TEXTAREA_CURSOR_LAST);
        refresh_autocomplete();
    }
}

static void on_py_hist_next_clicked(lv_event_t *e)
{
    (void)e;
    app_prefs_t *p = app_prefs_get();
    if (s_hist_cursor > 0) {
        s_hist_cursor--;
        lv_textarea_set_text(s_input_ta, p->py_hist[s_hist_cursor]);
        lv_textarea_set_cursor_pos(s_input_ta, LV_TEXTAREA_CURSOR_LAST);
        refresh_autocomplete();
    } else if (s_hist_cursor == 0) {
        s_hist_cursor = -1;
        lv_textarea_set_text(s_input_ta, "");
        refresh_autocomplete();
    }
}

static void on_py_clear_clicked(lv_event_t *e)
{
    (void)e;
    if (s_console_buf) {
        s_console_buf[0] = '\0';
        s_console_len = 0;
        if (s_console_lbl) lv_label_set_text(s_console_lbl, "");
    }
}

static void on_py_reset_clicked(lv_event_t *e)
{
    (void)e;
    if (py_engine_is_busy()) return;
    (void)py_engine_reset();
    console_append_locked("--- Python VM reset (p4, machine, os, math, time loaded) ---\n");
    refresh_autocomplete();
}

static void on_py_quick_clicked(lv_event_t *e)
{
    const char *snippet = (const char *)lv_event_get_user_data(e);
    if (!snippet || !s_input_ta) return;
    lv_textarea_set_text(s_input_ta, snippet);
    lv_textarea_set_cursor_pos(s_input_ta, LV_TEXTAREA_CURSOR_LAST);
    ui_python_sync_prefs();
    refresh_autocomplete();
}

static void on_py_input_changed(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_VALUE_CHANGED) {
        ui_python_sync_prefs();
        refresh_autocomplete();
    }
}

/* ============================================================================
 * Public Entry Point & Keyboard Shortcut Hooks
 * ============================================================================ */
void ui_python_build_tab(lv_obj_t *tab, lv_event_cb_t ta_kbd_cb)
{
    if (!s_console_buf) {
        s_console_buf = (char *)heap_caps_calloc(1, PY_CONSOLE_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_console_buf) s_console_buf = (char *)calloc(1, PY_CONSOLE_CAP);
    }

    app_prefs_t *prefs = app_prefs_get();

    lv_obj_set_style_bg_color(tab, lv_color_hex(0x0E131D), 0);
    lv_obj_set_style_pad_all(tab, 8, 0);
    lv_obj_set_style_pad_row(tab, 8, 0);
    lv_obj_set_flex_flow(tab, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *card = lv_obj_create(tab);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1B2230), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2D3952), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 12, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_set_style_pad_row(card, 8, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *hdr = lv_label_create(card);
    lv_label_set_text(hdr, "Local Python / MicroPython REPL (Autocomplete)");
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x7CC4FA), 0);

    s_status_lbl = lv_label_create(card);
    lv_label_set_long_mode(s_status_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_status_lbl, LV_PCT(100));
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(0x94A3B8), 0);
    lv_label_set_text(s_status_lbl, "Tab = autocomplete | Ctrl+Enter = Run | Modules: p4, machine, os, math");

    /* Scrollable REPL Output Console */
    s_console_box = lv_obj_create(card);
    lv_obj_set_width(s_console_box, LV_PCT(100));
    lv_obj_set_height(s_console_box, 190);
    lv_obj_set_style_bg_color(s_console_box, lv_color_hex(0x090D14), 0);
    lv_obj_set_style_border_color(s_console_box, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(s_console_box, 1, 0);
    lv_obj_set_style_radius(s_console_box, 8, 0);
    lv_obj_set_style_pad_all(s_console_box, 8, 0);

    s_console_lbl = lv_label_create(s_console_box);
    lv_label_set_long_mode(s_console_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_console_lbl, LV_PCT(100));
    lv_obj_set_style_text_color(s_console_lbl, lv_color_hex(0x86EFAC), 0);
    console_append_locked("JC-ESP32P4 Python 3 (PocketPy) Ready\n"
                          "Pre-loaded: p4, machine, os, math, time, json, random\n"
                          "Try: p4.mem(), p4.beep(), p4.ls(), math.pi\n");

    /* Live Autocomplete Suggestion Bar */
    s_ac_row = lv_obj_create(card);
    lv_obj_remove_style_all(s_ac_row);
    lv_obj_set_width(s_ac_row, LV_PCT(100));
    lv_obj_set_height(s_ac_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_ac_row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(s_ac_row, 5, 0);
    lv_obj_set_style_pad_row(s_ac_row, 5, 0);

    /* Multi-line REPL Code Input */
    s_input_ta = lv_textarea_create(card);
    lv_obj_set_width(s_input_ta, LV_PCT(100));
    lv_obj_set_height(s_input_ta, 92);
    lv_obj_set_style_bg_color(s_input_ta, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_text_color(s_input_ta, lv_color_hex(0xF8FAFC), 0);
    lv_textarea_set_placeholder_text(s_input_ta, "Type Python expression or script... (Tab completes)");
    lv_textarea_set_text(s_input_ta, prefs->py_input);
    if (ta_kbd_cb) lv_obj_add_event_cb(s_input_ta, ta_kbd_cb, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(s_input_ta, on_py_input_changed, LV_EVENT_VALUE_CHANGED, NULL);

    /* Action buttons */
    lv_obj_t *arow = lv_obj_create(card);
    lv_obj_remove_style_all(arow);
    lv_obj_set_width(arow, LV_PCT(100));
    lv_obj_set_height(arow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(arow, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(arow, 6, 0);
    lv_obj_set_style_pad_row(arow, 6, 0);

    lv_obj_t *run_btn = lv_button_create(arow);
    lv_obj_set_style_bg_color(run_btn, lv_color_hex(0x16A34A), 0);
    lv_obj_add_event_cb(run_btn, on_py_run_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(run_btn), "Run");

    lv_obj_t *tab_btn = lv_button_create(arow);
    lv_obj_set_style_bg_color(tab_btn, lv_color_hex(0x1D4ED8), 0);
    lv_obj_add_event_cb(tab_btn, on_py_tab_btn_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(tab_btn), "Complete");

    lv_obj_t *prev_btn = lv_button_create(arow);
    lv_obj_set_style_bg_color(prev_btn, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(prev_btn, on_py_hist_prev_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(prev_btn), "Hist <");

    lv_obj_t *next_btn = lv_button_create(arow);
    lv_obj_set_style_bg_color(next_btn, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(next_btn, on_py_hist_next_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(next_btn), "Hist >");

    lv_obj_t *clr_btn = lv_button_create(arow);
    lv_obj_set_style_bg_color(clr_btn, lv_color_hex(0x475569), 0);
    lv_obj_add_event_cb(clr_btn, on_py_clear_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(clr_btn), "Clear");

    lv_obj_t *rst_btn = lv_button_create(arow);
    lv_obj_set_style_bg_color(rst_btn, lv_color_hex(0xDC2626), 0);
    lv_obj_add_event_cb(rst_btn, on_py_reset_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(rst_btn), "Reset VM");

    /* Quick example chips */
    lv_obj_t *qrow = lv_obj_create(card);
    lv_obj_remove_style_all(qrow);
    lv_obj_set_width(qrow, LV_PCT(100));
    lv_obj_set_height(qrow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(qrow, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(qrow, 6, 0);
    lv_obj_set_style_pad_row(qrow, 6, 0);

    static const struct { const char *lbl; const char *code; } k_ex[] = {
        {"p4.mem()",  "p4.mem()"},
        {"p4.beep()", "p4.beep(660, 140)"},
        {"p4.ls()",   "p4.ls('/sdcard')"},
        {"Fib",       "a, b = 0, 1\nfor _ in range(10):\n    print(a)\n    a, b = b, a + b"},
        {"dir(p4)",   "dir(p4)"},
    };
    for (size_t i = 0; i < sizeof(k_ex) / sizeof(k_ex[0]); i++) {
        lv_obj_t *b = lv_button_create(qrow);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x263147), 0);
        lv_obj_set_style_pad_hor(b, 8, 0);
        lv_obj_set_style_pad_ver(b, 4, 0);
        lv_obj_add_event_cb(b, on_py_quick_clicked, LV_EVENT_CLICKED, (void *)k_ex[i].code);
        lv_label_set_text(lv_label_create(b), k_ex[i].lbl);
    }

    refresh_autocomplete();
}

bool ui_python_handle_tab(void)
{
    if (!s_input_ta) return false;
    lv_group_t *g = lv_group_get_default();
    if (!g || lv_group_get_focused(g) != s_input_ta) {
        return false;
    }
    if (s_ac.count > 0) {
        apply_completion(s_ac.items[0]);
        return true;
    }
    return false;
}

bool ui_python_handle_run_shortcut(void)
{
    if (!s_input_ta) return false;
    lv_group_t *g = lv_group_get_default();
    if (!g || lv_group_get_focused(g) != s_input_ta) {
        return false;
    }
    run_current_input();
    return true;
}

void ui_python_sync_prefs(void)
{
    if (!s_input_ta) return;
    app_prefs_t *p = app_prefs_get();
    strlcpy(p->py_input, lv_textarea_get_text(s_input_ta), sizeof(p->py_input));
    app_prefs_mark_dirty();
}
