#include "ui_editor.h"
#include "app_prefs.h"
#include "board_pins.h"
#include "board_sdcard.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "ui_editor";

#define MAX_EDITOR_FILE_BYTES   (32 * 1024)
#define MAX_LISTED_FILES        12

static lv_obj_t *s_file_ta = NULL;
static lv_obj_t *s_editor_ta = NULL;
static lv_obj_t *s_preview_box = NULL;
static lv_obj_t *s_status_lbl = NULL;
static lv_obj_t *s_files_row = NULL;
static lv_obj_t *s_mode_btn_lbl = NULL;
static lv_obj_t *s_font_btn_lbl = NULL;

static bool s_preview_mode = false;
static uint8_t s_font_idx = 0; /* 0=14px, 1=18px, 2=24px */
static char s_file_entries[MAX_LISTED_FILES][160];
static ui_editor_run_py_cb_t s_run_py_cb = NULL;

static const lv_font_t *font_for_idx(uint8_t idx)
{
    if (idx == 2) return &lv_font_montserrat_24;
    if (idx == 1) return &lv_font_montserrat_18;
    return &lv_font_montserrat_14;
}

static const char *font_label_for_idx(uint8_t idx)
{
    if (idx == 2) return "Font: L";
    if (idx == 1) return "Font: M";
    return "Font: S";
}

static void resolve_full_path(const char *name, char *out, size_t out_sz)
{
    if (!name || name[0] == '\0') {
        snprintf(out, out_sz, "%s/note1.md", BOARD_SD_NOTES_DIR);
        return;
    }
    if (name[0] == '/') {
        strlcpy(out, name, out_sz);
        return;
    }
    /* Route .py files to /sdcard/scripts unless path already has a folder */
    const char *ext = strrchr(name, '.');
    if (ext && strcasecmp(ext, ".py") == 0 && strchr(name, '/') == NULL) {
        snprintf(out, out_sz, "%s/%s", BOARD_SD_SCRIPTS_DIR, name);
    } else {
        snprintf(out, out_sz, "%s/%s", BOARD_SD_NOTES_DIR, name);
    }
}

static void update_status_counts(const char *prefix)
{
    if (!s_status_lbl || !s_editor_ta) return;
    const char *txt = lv_textarea_get_text(s_editor_ta);
    size_t bytes = txt ? strlen(txt) : 0;
    size_t lines = 1;
    if (txt) {
        for (const char *p = txt; *p; p++) {
            if (*p == '\n') lines++;
        }
    }
    lv_label_set_text_fmt(s_status_lbl, "%s  |  %u chars, %u lines",
                          prefix ? prefix : "Ready", (unsigned)bytes, (unsigned)lines);
}

/* ============================================================================
 * Simple Formatted Text (Markdown-Lite) Preview Renderer using lv_spangroup
 * Supports: # H1, ## H2, ### H3, - bullets, - [ ] / - [x] tasks, > quotes,
 *           --- horizontal dividers, inline **bold**, *italic*, `code`.
 * ============================================================================ */
static void add_styled_span(lv_obj_t *sg, const char *start, size_t len,
                            lv_color_t color, const lv_font_t *font, bool underline)
{
    if (len == 0) return;
    char tmp[192];
    while (len > 0) {
        size_t chunk = len < (sizeof(tmp) - 1) ? len : (sizeof(tmp) - 1);
        memcpy(tmp, start, chunk);
        tmp[chunk] = '\0';
        lv_span_t *sp = lv_spangroup_add_span(sg);
        lv_span_set_text(sp, tmp);
        lv_style_t *st = lv_span_get_style(sp);
        lv_style_set_text_color(st, color);
        lv_style_set_text_font(st, font);
        if (underline) {
            lv_style_set_text_decor(st, LV_TEXT_DECOR_UNDERLINE);
        }
        start += chunk;
        len -= chunk;
    }
}

static void render_inline_formatted(lv_obj_t *parent, const char *line, size_t len,
                                    const lv_font_t *base_font, lv_color_t base_color)
{
    lv_obj_t *sg = lv_spangroup_create(parent);
    lv_obj_set_width(sg, LV_PCT(100));
    lv_spangroup_set_mode(sg, LV_SPAN_MODE_BREAK);

    size_t i = 0;
    size_t plain_start = 0;
    while (i < len) {
        /* **bold** */
        if (i + 1 < len && line[i] == '*' && line[i + 1] == '*') {
            const char *end = NULL;
            for (size_t j = i + 2; j + 1 < len; j++) {
                if (line[j] == '*' && line[j + 1] == '*') {
                    end = line + j;
                    break;
                }
            }
            if (end) {
                add_styled_span(sg, line + plain_start, i - plain_start, base_color, base_font, false);
                add_styled_span(sg, line + i + 2, (size_t)(end - (line + i + 2)),
                                lv_color_hex(0xFDE68A),
                                base_font == &lv_font_montserrat_14 ? &lv_font_montserrat_18 : base_font,
                                false);
                i = (size_t)(end - line) + 2;
                plain_start = i;
                continue;
            }
        }
        /* *italic* or _italic_ */
        if (line[i] == '*' || line[i] == '_') {
            char delim = line[i];
            const char *end = NULL;
            for (size_t j = i + 1; j < len; j++) {
                if (line[j] == delim) {
                    end = line + j;
                    break;
                }
            }
            if (end && end > line + i + 1) {
                add_styled_span(sg, line + plain_start, i - plain_start, base_color, base_font, false);
                add_styled_span(sg, line + i + 1, (size_t)(end - (line + i + 1)),
                                lv_color_hex(0x7DD3FC), base_font, true);
                i = (size_t)(end - line) + 1;
                plain_start = i;
                continue;
            }
        }
        /* `code` */
        if (line[i] == '`') {
            const char *end = NULL;
            for (size_t j = i + 1; j < len; j++) {
                if (line[j] == '`') {
                    end = line + j;
                    break;
                }
            }
            if (end && end > line + i + 1) {
                add_styled_span(sg, line + plain_start, i - plain_start, base_color, base_font, false);
                add_styled_span(sg, line + i + 1, (size_t)(end - (line + i + 1)),
                                lv_color_hex(0x4ADE80), base_font, false);
                i = (size_t)(end - line) + 1;
                plain_start = i;
                continue;
            }
        }
        i++;
    }
    add_styled_span(sg, line + plain_start, len - plain_start, base_color, base_font, false);
}

static void render_formatted_preview(void)
{
    if (!s_preview_box || !s_editor_ta) return;
    lv_obj_clean(s_preview_box);

    const char *src = lv_textarea_get_text(s_editor_ta);
    if (!src || src[0] == '\0') {
        lv_obj_t *empty = lv_label_create(s_preview_box);
        lv_label_set_text(empty, "(Empty document — switch to Edit to write)");
        lv_obj_set_style_text_color(empty, lv_color_hex(0x64748B), 0);
        return;
    }

    const lv_font_t *body_font = font_for_idx(s_font_idx);
    const char *p = src;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && p[len - 1] == '\r') len--;

        if (len == 0) {
            lv_obj_t *sp = lv_obj_create(s_preview_box);
            lv_obj_remove_style_all(sp);
            lv_obj_set_size(sp, LV_PCT(100), 6);
        } else if (len >= 3 && p[0] == '-' && p[1] == '-' && p[2] == '-') {
            lv_obj_t *hr = lv_obj_create(s_preview_box);
            lv_obj_remove_style_all(hr);
            lv_obj_set_size(hr, LV_PCT(100), 2);
            lv_obj_set_style_bg_color(hr, lv_color_hex(0x334155), 0);
            lv_obj_set_style_bg_opa(hr, LV_OPA_COVER, 0);
            lv_obj_set_style_margin_ver(hr, 4, 0);
        } else if (len > 2 && p[0] == '#' && p[1] == ' ') {
            render_inline_formatted(s_preview_box, p + 2, len - 2,
                                    &lv_font_montserrat_24, lv_color_hex(0x7CC4FA));
        } else if (len > 3 && p[0] == '#' && p[1] == '#' && p[2] == ' ') {
            render_inline_formatted(s_preview_box, p + 3, len - 3,
                                    &lv_font_montserrat_18, lv_color_hex(0xBAE6FD));
        } else if (len > 4 && p[0] == '#' && p[1] == '#' && p[2] == '#' && p[3] == ' ') {
            render_inline_formatted(s_preview_box, p + 4, len - 4,
                                    &lv_font_montserrat_18, lv_color_hex(0xE2E8F0));
        } else if (len >= 6 && strncmp(p, "- [x] ", 6) == 0) {
            char buf[220];
            snprintf(buf, sizeof(buf), "[x] %.*s", (int)(len - 6), p + 6);
            render_inline_formatted(s_preview_box, buf, strlen(buf),
                                    body_font, lv_color_hex(0x4ADE80));
        } else if (len >= 6 && strncmp(p, "- [ ] ", 6) == 0) {
            char buf[220];
            snprintf(buf, sizeof(buf), "[ ] %.*s", (int)(len - 6), p + 6);
            render_inline_formatted(s_preview_box, buf, strlen(buf),
                                    body_font, lv_color_hex(0xF8FAFC));
        } else if (len > 2 && (p[0] == '-' || p[0] == '*') && p[1] == ' ') {
            char buf[220];
            snprintf(buf, sizeof(buf), "  * %.*s", (int)(len - 2), p + 2);
            render_inline_formatted(s_preview_box, buf, strlen(buf),
                                    body_font, lv_color_hex(0xE2E8F0));
        } else if (len > 2 && p[0] == '>' && p[1] == ' ') {
            lv_obj_t *q = lv_obj_create(s_preview_box);
            lv_obj_set_width(q, LV_PCT(100));
            lv_obj_set_height(q, LV_SIZE_CONTENT);
            lv_obj_set_style_bg_color(q, lv_color_hex(0x131C2B), 0);
            lv_obj_set_style_border_color(q, lv_color_hex(0x38BDF8), 0);
            lv_obj_set_style_border_side(q, LV_BORDER_SIDE_LEFT, 0);
            lv_obj_set_style_border_width(q, 3, 0);
            lv_obj_set_style_radius(q, 4, 0);
            lv_obj_set_style_pad_all(q, 6, 0);
            render_inline_formatted(q, p + 2, len - 2, body_font, lv_color_hex(0xCBD5E1));
        } else {
            render_inline_formatted(s_preview_box, p, len, body_font, lv_color_hex(0xE8EEF8));
        }

        if (!nl) break;
        p = nl + 1;
    }
}

/* ============================================================================
 * SD Card Load / Save / File Browser
 * ============================================================================ */
static bool load_file_path(const char *path)
{
    board_sdcard_mount();
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (s_status_lbl) lv_label_set_text_fmt(s_status_lbl, "Not found: %s", path);
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) sz = 0;
    if (sz > MAX_EDITOR_FILE_BYTES) sz = MAX_EDITOR_FILE_BYTES;

    char *buf = (char *)heap_caps_malloc((size_t)sz + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        if (s_status_lbl) lv_label_set_text(s_status_lbl, "Out of memory loading file");
        return false;
    }

    size_t rd = (sz > 0) ? fread(buf, 1, (size_t)sz, f) : 0;
    fclose(f);
    buf[rd] = '\0';

    if (s_editor_ta) {
        lv_textarea_set_text(s_editor_ta, buf);
    }
    free(buf);

    if (s_preview_mode) {
        render_formatted_preview();
    }
    ui_editor_sync_prefs();
    app_prefs_save();

    char msg[160];
    snprintf(msg, sizeof(msg), "Loaded %.140s", path);
    update_status_counts(msg);
    ESP_LOGI(TAG, "Loaded %u bytes from %s", (unsigned)rd, path);
    return true;
}

bool ui_editor_save_now(void)
{
    if (!s_file_ta || !s_editor_ta) return false;
    board_sdcard_mount();
    mkdir(BOARD_SD_NOTES_DIR, 0755);
    mkdir(BOARD_SD_SCRIPTS_DIR, 0755);

    char path[128];
    resolve_full_path(lv_textarea_get_text(s_file_ta), path, sizeof(path));

    const char *txt = lv_textarea_get_text(s_editor_ta);
    size_t len = txt ? strlen(txt) : 0;

    FILE *f = fopen(path, "wb");
    if (!f) {
        if (s_status_lbl) {
            lv_label_set_text_fmt(s_status_lbl, "Save failed (%s) — check FAT32 microSD", path);
        }
        return false;
    }
    size_t wr = (len > 0) ? fwrite(txt, 1, len, f) : 0;
    fclose(f);

    ui_editor_sync_prefs();
    app_prefs_save();
    ui_editor_refresh_files();

    char msg[160];
    snprintf(msg, sizeof(msg), "Saved %.140s", path);
    update_status_counts(msg);
    ESP_LOGI(TAG, "Saved %u bytes to %s", (unsigned)wr, path);
    return true;
}

static void on_file_chip_clicked(lv_event_t *e)
{
    const char *entry = (const char *)lv_event_get_user_data(e);
    if (!entry || entry[0] == '\0') return;
    if (s_file_ta) {
        const char *slash = strrchr(entry, '/');
        lv_textarea_set_text(s_file_ta, slash ? (slash + 1) : entry);
    }
    load_file_path(entry);
}

static bool is_text_filename(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    return strcasecmp(dot, ".md") == 0 ||
           strcasecmp(dot, ".txt") == 0 ||
           strcasecmp(dot, ".py") == 0 ||
           strcasecmp(dot, ".note") == 0 ||
           strcasecmp(dot, ".json") == 0 ||
           strcasecmp(dot, ".csv") == 0;
}

void ui_editor_refresh_files(void)
{
    if (!s_files_row) return;
    lv_obj_clean(s_files_row);

    static const char *k_scan_dirs[] = {
        BOARD_SD_NOTES_DIR,
        BOARD_SD_SCRIPTS_DIR,
        BOARD_SD_MOUNT_POINT,
    };

    int found = 0;
    for (size_t d = 0; d < sizeof(k_scan_dirs) / sizeof(k_scan_dirs[0]) && found < MAX_LISTED_FILES; d++) {
        DIR *dir = opendir(k_scan_dirs[d]);
        if (!dir) continue;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL && found < MAX_LISTED_FILES) {
            if (ent->d_name[0] == '.') continue;
            if (!is_text_filename(ent->d_name)) continue;
            snprintf(s_file_entries[found], sizeof(s_file_entries[found]),
                     "%s/%.120s", k_scan_dirs[d], ent->d_name);

            lv_obj_t *btn = lv_button_create(s_files_row);
            lv_obj_set_style_bg_color(btn, lv_color_hex(0x263147), 0);
            lv_obj_set_style_pad_hor(btn, 8, 0);
            lv_obj_set_style_pad_ver(btn, 4, 0);
            lv_obj_add_event_cb(btn, on_file_chip_clicked, LV_EVENT_CLICKED, s_file_entries[found]);
            lv_label_set_text(lv_label_create(btn), ent->d_name);
            found++;
        }
        closedir(dir);
    }

    if (found == 0) {
        lv_obj_t *lbl = lv_label_create(s_files_row);
        lv_label_set_text(lbl, "No SD files yet (.md/.txt/.py in /sdcard/notes or /sdcard/scripts)");
        lv_obj_set_style_text_color(lbl, lv_color_hex(0x64748B), 0);
    }
}

/* ============================================================================
 * Toolbar & Editor Callbacks
 * ============================================================================ */
static void on_fmt_insert_clicked(lv_event_t *e)
{
    const char *snippet = (const char *)lv_event_get_user_data(e);
    if (!snippet || !s_editor_ta) return;
    lv_textarea_add_text(s_editor_ta, snippet);
    ui_editor_sync_prefs();
    if (s_preview_mode) {
        render_formatted_preview();
    }
    update_status_counts("Edited");
}

static void on_toggle_preview_clicked(lv_event_t *e)
{
    (void)e;
    s_preview_mode = !s_preview_mode;
    if (s_preview_mode) {
        render_formatted_preview();
        lv_obj_add_flag(s_editor_ta, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_preview_box, LV_OBJ_FLAG_HIDDEN);
        if (s_mode_btn_lbl) lv_label_set_text(s_mode_btn_lbl, "Edit");
    } else {
        lv_obj_add_flag(s_preview_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_editor_ta, LV_OBJ_FLAG_HIDDEN);
        if (s_mode_btn_lbl) lv_label_set_text(s_mode_btn_lbl, "Preview");
    }
}

static void on_cycle_font_clicked(lv_event_t *e)
{
    (void)e;
    s_font_idx = (uint8_t)((s_font_idx + 1) % 3);
    const lv_font_t *f = font_for_idx(s_font_idx);
    if (s_editor_ta) {
        lv_obj_set_style_text_font(s_editor_ta, f, 0);
    }
    if (s_font_btn_lbl) {
        lv_label_set_text(s_font_btn_lbl, font_label_for_idx(s_font_idx));
    }
    if (s_preview_mode) {
        render_formatted_preview();
    }
    app_prefs_get()->editor_font = s_font_idx;
    app_prefs_save();
}

static void on_load_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_file_ta) return;
    char path[128];
    resolve_full_path(lv_textarea_get_text(s_file_ta), path, sizeof(path));
    load_file_path(path);
}

static void on_save_clicked(lv_event_t *e)
{
    (void)e;
    ui_editor_save_now();
}

static void on_new_clicked(lv_event_t *e)
{
    (void)e;
    if (s_editor_ta) {
        lv_textarea_set_text(s_editor_ta, "");
    }
    if (s_preview_mode) {
        render_formatted_preview();
    }
    ui_editor_sync_prefs();
    app_prefs_save();
    update_status_counts("New document");
}

static void on_files_clicked(lv_event_t *e)
{
    (void)e;
    board_sdcard_mount();
    ui_editor_refresh_files();
}

static void on_run_py_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_run_py_cb || !s_editor_ta) return;
    const char *code = lv_textarea_get_text(s_editor_ta);
    const char *fname = s_file_ta ? lv_textarea_get_text(s_file_ta) : "editor.py";
    s_run_py_cb(code, fname);
}

static void on_editor_changed(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        ui_editor_sync_prefs();
        update_status_counts("Modified (Ctrl+S to save)");
    }
}

/* ============================================================================
 * Public Entry Point
 * ============================================================================ */
void ui_editor_build_tab(lv_obj_t *tab, lv_event_cb_t ta_kbd_cb, ui_editor_run_py_cb_t run_py_cb)
{
    s_run_py_cb = run_py_cb;
    app_prefs_t *prefs = app_prefs_get();
    s_font_idx = prefs->editor_font <= 2 ? prefs->editor_font : 0;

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
    lv_label_set_text(hdr, "Onboard Formatted Text Editor (SD Card + USB Kbd/Mouse)");
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x7CC4FA), 0);

    s_status_lbl = lv_label_create(card);
    lv_label_set_long_mode(s_status_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_status_lbl, LV_PCT(100));
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(0x94A3B8), 0);

    /* Filename input + File action buttons */
    s_file_ta = lv_textarea_create(card);
    lv_textarea_set_one_line(s_file_ta, true);
    lv_textarea_set_placeholder_text(s_file_ta, "note1.md or script.py (saved to /sdcard/notes)");
    lv_textarea_set_text(s_file_ta, prefs->editor_file);
    lv_obj_set_width(s_file_ta, LV_PCT(100));
    if (ta_kbd_cb) lv_obj_add_event_cb(s_file_ta, ta_kbd_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *frow = lv_obj_create(card);
    lv_obj_remove_style_all(frow);
    lv_obj_set_width(frow, LV_PCT(100));
    lv_obj_set_height(frow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(frow, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(frow, 6, 0);
    lv_obj_set_style_pad_row(frow, 6, 0);

    lv_obj_t *load_btn = lv_button_create(frow);
    lv_obj_set_style_bg_color(load_btn, lv_color_hex(0x0284C7), 0);
    lv_obj_add_event_cb(load_btn, on_load_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(load_btn), "Load SD");

    lv_obj_t *save_btn = lv_button_create(frow);
    lv_obj_set_style_bg_color(save_btn, lv_color_hex(0x16A34A), 0);
    lv_obj_add_event_cb(save_btn, on_save_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(save_btn), "Save SD");

    lv_obj_t *new_btn = lv_button_create(frow);
    lv_obj_set_style_bg_color(new_btn, lv_color_hex(0x475569), 0);
    lv_obj_add_event_cb(new_btn, on_new_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(new_btn), "New");

    lv_obj_t *files_btn = lv_button_create(frow);
    lv_obj_set_style_bg_color(files_btn, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(files_btn, on_files_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(files_btn), "Files");

    lv_obj_t *mode_btn = lv_button_create(frow);
    lv_obj_set_style_bg_color(mode_btn, lv_color_hex(0x7C3AED), 0);
    lv_obj_add_event_cb(mode_btn, on_toggle_preview_clicked, LV_EVENT_CLICKED, NULL);
    s_mode_btn_lbl = lv_label_create(mode_btn);
    lv_label_set_text(s_mode_btn_lbl, "Preview");

    lv_obj_t *run_btn = lv_button_create(frow);
    lv_obj_set_style_bg_color(run_btn, lv_color_hex(0xD97706), 0);
    lv_obj_add_event_cb(run_btn, on_run_py_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(run_btn), "Run .py");

    /* SD card files quick-picker row */
    s_files_row = lv_obj_create(card);
    lv_obj_remove_style_all(s_files_row);
    lv_obj_set_width(s_files_row, LV_PCT(100));
    lv_obj_set_height(s_files_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_files_row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(s_files_row, 6, 0);
    lv_obj_set_style_pad_row(s_files_row, 6, 0);
    ui_editor_refresh_files();

    /* Formatting toolbar */
    lv_obj_t *tbar = lv_obj_create(card);
    lv_obj_remove_style_all(tbar);
    lv_obj_set_width(tbar, LV_PCT(100));
    lv_obj_set_height(tbar, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(tbar, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(tbar, 5, 0);
    lv_obj_set_style_pad_row(tbar, 5, 0);

    static const struct { const char *lbl; const char *ins; } k_fmt[] = {
        {"H1",   "# "},
        {"H2",   "## "},
        {"B",    "**bold**"},
        {"I",    "*italic*"},
        {"Code", "`code`"},
        {"*",    "- "},
        {"[ ]",  "- [ ] "},
        {"---",  "\n---\n"},
        {">",    "> "},
    };
    for (size_t i = 0; i < sizeof(k_fmt) / sizeof(k_fmt[0]); i++) {
        lv_obj_t *b = lv_button_create(tbar);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x263147), 0);
        lv_obj_set_style_pad_hor(b, 8, 0);
        lv_obj_set_style_pad_ver(b, 4, 0);
        lv_obj_add_event_cb(b, on_fmt_insert_clicked, LV_EVENT_CLICKED, (void *)k_fmt[i].ins);
        lv_label_set_text(lv_label_create(b), k_fmt[i].lbl);
    }

    lv_obj_t *font_btn = lv_button_create(tbar);
    lv_obj_set_style_bg_color(font_btn, lv_color_hex(0x1E3A5F), 0);
    lv_obj_set_style_pad_hor(font_btn, 8, 0);
    lv_obj_set_style_pad_ver(font_btn, 4, 0);
    lv_obj_add_event_cb(font_btn, on_cycle_font_clicked, LV_EVENT_CLICKED, NULL);
    s_font_btn_lbl = lv_label_create(font_btn);
    lv_label_set_text(s_font_btn_lbl, font_label_for_idx(s_font_idx));

    /* Main multi-line text editor */
    s_editor_ta = lv_textarea_create(card);
    lv_obj_set_width(s_editor_ta, LV_PCT(100));
    lv_obj_set_height(s_editor_ta, 280);
    lv_obj_set_style_bg_color(s_editor_ta, lv_color_hex(0x0B101A), 0);
    lv_obj_set_style_text_color(s_editor_ta, lv_color_hex(0xF8FAFC), 0);
    lv_obj_set_style_text_font(s_editor_ta, font_for_idx(s_font_idx), 0);
    lv_obj_set_style_border_color(s_editor_ta, lv_color_hex(0x334155), 0);
    lv_textarea_set_text(s_editor_ta, prefs->editor_draft);
    if (ta_kbd_cb) lv_obj_add_event_cb(s_editor_ta, ta_kbd_cb, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(s_editor_ta, on_editor_changed, LV_EVENT_VALUE_CHANGED, NULL);

    /* Formatted Preview container (hidden until Preview toggled) */
    s_preview_box = lv_obj_create(card);
    lv_obj_set_width(s_preview_box, LV_PCT(100));
    lv_obj_set_height(s_preview_box, 280);
    lv_obj_set_style_bg_color(s_preview_box, lv_color_hex(0x0B101A), 0);
    lv_obj_set_style_border_color(s_preview_box, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_border_width(s_preview_box, 1, 0);
    lv_obj_set_style_radius(s_preview_box, 8, 0);
    lv_obj_set_style_pad_all(s_preview_box, 10, 0);
    lv_obj_set_style_pad_row(s_preview_box, 4, 0);
    lv_obj_set_flex_flow(s_preview_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_preview_box, LV_OBJ_FLAG_HIDDEN);

    update_status_counts("Draft restored from memory");
}

void ui_editor_sync_prefs(void)
{
    app_prefs_t *p = app_prefs_get();
    if (s_file_ta) {
        strlcpy(p->editor_file, lv_textarea_get_text(s_file_ta), sizeof(p->editor_file));
    }
    if (s_editor_ta) {
        strlcpy(p->editor_draft, lv_textarea_get_text(s_editor_ta), sizeof(p->editor_draft));
    }
    app_prefs_mark_dirty();
}

bool ui_editor_is_focused(void)
{
    if (!s_editor_ta) return false;
    lv_group_t *g = lv_group_get_default();
    if (!g) return false;
    lv_obj_t *foc = lv_group_get_focused(g);
    return (foc == s_editor_ta || foc == s_file_ta);
}
