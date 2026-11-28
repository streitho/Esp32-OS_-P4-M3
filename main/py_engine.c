#include "py_engine.h"
#include "board_audio.h"
#include "board_display.h"
#include "board_pins.h"
#include "board_sdcard.h"
#include "board_wifi.h"
#include "tts_engine.h"
#include "pocketpy.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "py_engine";

#define PY_WATCHDOG_TIMEOUT_MS  8000

static SemaphoreHandle_t s_py_mutex = NULL;
static bool s_initialized = false;
static volatile bool s_busy = false;

/* Active output capture target during py_engine_exec() */
static char *s_out_buf = NULL;
static size_t s_out_cap = 0;
static size_t s_out_len = 0;

static void out_append(const char *s)
{
    if (!s || !s_out_buf || s_out_cap == 0) {
        return;
    }
    size_t n = strlen(s);
    if (s_out_len + 1 >= s_out_cap) {
        return;
    }
    size_t avail = s_out_cap - 1 - s_out_len;
    if (n > avail) {
        n = avail;
    }
    memcpy(s_out_buf + s_out_len, s, n);
    s_out_len += n;
    s_out_buf[s_out_len] = '\0';
}

static void py_print_cb(const char *text)
{
    out_append(text);
}

static void py_flush_cb(void)
{
}

static char *py_importfile_cb(const char *path, int *data_size)
{
    if (!path || !data_size) {
        return NULL;
    }
    *data_size = 0;

    static const char *k_dirs[] = {
        BOARD_SD_SCRIPTS_DIR,
        BOARD_SD_NOTES_DIR,
        BOARD_SD_MOUNT_POINT,
    };

    char full[192];
    for (size_t i = 0; i < sizeof(k_dirs) / sizeof(k_dirs[0]); i++) {
        snprintf(full, sizeof(full), "%s/%s", k_dirs[i], path);
        FILE *f = fopen(full, "rb");
        if (!f) {
            continue;
        }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0 || sz > 65536) {
            fclose(f);
            return NULL;
        }
        char *buf = (char *)py_malloc((size_t)sz + 1);
        if (!buf) {
            fclose(f);
            return NULL;
        }
        size_t rd = fread(buf, 1, (size_t)sz, f);
        fclose(f);
        buf[rd] = '\0';
        *data_size = (int)rd;
        return buf;
    }
    return NULL;
}

/* ============================================================================
 * Built-in Board Module: `p4`
 * ============================================================================ */
static bool p4_say(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char *text = py_tostr(py_arg(0));
    esp_err_t err = tts_engine_speak(text);
    py_newbool(py_retval(), err == ESP_OK);
    return true;
}

static bool p4_beep(int argc, py_StackRef argv)
{
    py_i64 freq = 660;
    py_i64 ms = 120;
    if (argc >= 1) {
        if (!py_castint(py_arg(0), &freq)) return false;
    }
    if (argc >= 2) {
        if (!py_castint(py_arg(1), &ms)) return false;
    }
    if (freq < 100) freq = 100;
    if (freq > 8000) freq = 8000;
    if (ms < 10) ms = 10;
    if (ms > 2000) ms = 2000;
    esp_err_t err = board_audio_play_tone((uint32_t)freq, (uint32_t)ms);
    py_newbool(py_retval(), err == ESP_OK);
    return true;
}

static bool p4_brightness(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    py_i64 pct = 80;
    if (!py_castint(py_arg(0), &pct)) return false;
    if (pct < 10) pct = 10;
    if (pct > 100) pct = 100;
    board_display_set_brightness((uint8_t)pct);
    py_newint(py_retval(), pct);
    return true;
}

static bool p4_volume(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    py_i64 pct = 70;
    if (!py_castint(py_arg(0), &pct)) return false;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    board_audio_set_volume((int)pct);
    py_newint(py_retval(), pct);
    return true;
}

static bool p4_mem(int argc, py_StackRef argv)
{
    (void)argv;
    PY_CHECK_ARGC(0);
    size_t psram_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024U;
    size_t sram_kb  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U;
    py_newdict(py_r0());
    py_newint(py_r1(), (py_i64)psram_kb);
    py_dict_setitem_by_str(py_r0(), "psram_kb", py_r1());
    py_newint(py_r1(), (py_i64)sram_kb);
    py_dict_setitem_by_str(py_r0(), "sram_kb", py_r1());
    py_assign(py_retval(), py_r0());
    return true;
}

static bool p4_ip(int argc, py_StackRef argv)
{
    (void)argv;
    PY_CHECK_ARGC(0);
    board_wifi_status_t st;
    board_wifi_get_status(&st);
    py_newstr(py_retval(), st.connected ? st.ip_str : "");
    return true;
}

static bool p4_uptime_ms(int argc, py_StackRef argv)
{
    (void)argv;
    PY_CHECK_ARGC(0);
    py_newint(py_retval(), esp_timer_get_time() / 1000LL);
    return true;
}

static bool p4_sleep_ms(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    py_i64 ms = 0;
    if (!py_castint(py_arg(0), &ms)) return false;
    if (ms < 0) ms = 0;
    if (ms > 5000) ms = 5000;
    vTaskDelay(pdMS_TO_TICKS((uint32_t)ms));
    py_newnone(py_retval());
    return true;
}

static bool sd_listdir_impl(const char *path)
{
    if (!path || path[0] == '\0') {
        path = BOARD_SD_MOUNT_POINT;
    }
    DIR *d = opendir(path);
    if (!d) {
        return OSError("cannot open directory '%s' (is microSD mounted?)", path);
    }
    py_newlist(py_r0());
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        py_newstr(py_r1(), ent->d_name);
        py_list_append(py_r0(), py_r1());
    }
    closedir(d);
    py_assign(py_retval(), py_r0());
    return true;
}

static bool p4_ls(int argc, py_StackRef argv)
{
    const char *path = BOARD_SD_MOUNT_POINT;
    if (argc >= 1) {
        PY_CHECK_ARG_TYPE(0, tp_str);
        path = py_tostr(py_arg(0));
    }
    return sd_listdir_impl(path);
}

static bool p4_read_file(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char *path = py_tostr(py_arg(0));
    FILE *f = fopen(path, "rb");
    if (!f) {
        return OSError("cannot open '%s' for reading", path);
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > 65536) {
        fclose(f);
        return OSError("file '%s' invalid size (%ld)", path, sz);
    }
    char *dst = py_newstrn(py_retval(), (int)sz);
    if (sz > 0) {
        size_t rd = fread(dst, 1, (size_t)sz, f);
        dst[rd] = '\0';
    }
    fclose(f);
    return true;
}

static bool p4_write_file(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(0, tp_str);
    PY_CHECK_ARG_TYPE(1, tp_str);
    const char *path = py_tostr(py_arg(0));
    int len = 0;
    const char *content = py_tostrn(py_arg(1), &len);
    FILE *f = fopen(path, "wb");
    if (!f) {
        return OSError("cannot open '%s' for writing", path);
    }
    size_t wr = (len > 0) ? fwrite(content, 1, (size_t)len, f) : 0;
    fclose(f);
    py_newint(py_retval(), (py_i64)wr);
    return true;
}

/* ============================================================================
 * MicroPython-Compatible `machine` & `os` & `time.sleep` Helpers
 * ============================================================================ */
static py_Type s_pin_type = 0;

typedef struct {
    int gpio_num;
    int mode;
} py_pin_ud_t;

static bool pin_new(int argc, py_StackRef argv)
{
    if (argc < 2 || argc > 3) {
        return TypeError("Pin(num, mode=Pin.IN)");
    }
    py_i64 num = -1;
    py_i64 mode = 0;
    if (!py_castint(py_arg(1), &num)) return false;
    if (argc == 3) {
        if (!py_castint(py_arg(2), &mode)) return false;
    }
    if (num < 0 || num > 54) {
        return ValueError("GPIO pin %lld out of range (0..54)", (long long)num);
    }
    py_pin_ud_t *ud = (py_pin_ud_t *)py_newobject(py_retval(), s_pin_type, 0, sizeof(py_pin_ud_t));
    ud->gpio_num = (int)num;
    ud->mode = (int)mode;

    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << num,
        .mode = (mode == 1) ? GPIO_MODE_INPUT_OUTPUT : GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    return true;
}

static bool pin_value(int argc, py_StackRef argv)
{
    py_pin_ud_t *ud = (py_pin_ud_t *)py_touserdata(py_arg(0));
    if (argc == 1) {
        py_newint(py_retval(), gpio_get_level((gpio_num_t)ud->gpio_num));
        return true;
    }
    if (argc == 2) {
        py_i64 v = 0;
        if (!py_castint(py_arg(1), &v)) return false;
        gpio_set_level((gpio_num_t)ud->gpio_num, v ? 1 : 0);
        py_newnone(py_retval());
        return true;
    }
    return TypeError("Pin.value([v]) takes 0 or 1 argument");
}

static bool pin_on(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    py_pin_ud_t *ud = (py_pin_ud_t *)py_touserdata(py_arg(0));
    gpio_set_level((gpio_num_t)ud->gpio_num, 1);
    py_newnone(py_retval());
    return true;
}

static bool pin_off(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    py_pin_ud_t *ud = (py_pin_ud_t *)py_touserdata(py_arg(0));
    gpio_set_level((gpio_num_t)ud->gpio_num, 0);
    py_newnone(py_retval());
    return true;
}

static bool machine_freq(int argc, py_StackRef argv)
{
    (void)argv;
    PY_CHECK_ARGC(0);
    py_newint(py_retval(), 360000000LL);
    return true;
}

static bool machine_reset(int argc, py_StackRef argv)
{
    (void)argv;
    PY_CHECK_ARGC(0);
    esp_restart();
    py_newnone(py_retval());
    return true;
}

static bool os_listdir(int argc, py_StackRef argv)
{
    const char *path = BOARD_SD_MOUNT_POINT;
    if (argc >= 1) {
        PY_CHECK_ARG_TYPE(0, tp_str);
        path = py_tostr(py_arg(0));
    }
    return sd_listdir_impl(path);
}

static bool os_mkdir(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    if (mkdir(py_tostr(py_arg(0)), 0755) != 0) {
        return OSError("mkdir failed");
    }
    py_newnone(py_retval());
    return true;
}

static bool os_remove(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    if (remove(py_tostr(py_arg(0))) != 0) {
        return OSError("remove failed");
    }
    py_newnone(py_retval());
    return true;
}

static bool time_sleep_sec(int argc, py_StackRef argv)
{
    PY_CHECK_ARGC(1);
    py_f64 sec = 0.0;
    if (!py_castfloat(py_arg(0), &sec)) return false;
    if (sec < 0.0) sec = 0.0;
    if (sec > 5.0) sec = 5.0;
    vTaskDelay(pdMS_TO_TICKS((uint32_t)(sec * 1000.0)));
    py_newnone(py_retval());
    return true;
}

static void register_board_modules(void)
{
    /* Callbacks */
    py_Callbacks *cb = py_callbacks();
    cb->print = py_print_cb;
    cb->flush = py_flush_cb;
    cb->importfile = py_importfile_cb;

    /* `p4` board module */
    py_GlobalRef p4_mod = py_newmodule("p4");
    py_bindfunc(p4_mod, "say",        p4_say);
    py_bindfunc(p4_mod, "beep",       p4_beep);
    py_bindfunc(p4_mod, "brightness", p4_brightness);
    py_bindfunc(p4_mod, "volume",     p4_volume);
    py_bindfunc(p4_mod, "mem",        p4_mem);
    py_bindfunc(p4_mod, "ip",         p4_ip);
    py_bindfunc(p4_mod, "uptime_ms",  p4_uptime_ms);
    py_bindfunc(p4_mod, "sleep_ms",   p4_sleep_ms);
    py_bindfunc(p4_mod, "ls",         p4_ls);
    py_bindfunc(p4_mod, "read_file",  p4_read_file);
    py_bindfunc(p4_mod, "write_file", p4_write_file);

    /* `machine` MicroPython-compatible module */
    py_GlobalRef m_mod = py_newmodule("machine");
    s_pin_type = py_newtype("Pin", tp_object, m_mod, NULL);
    py_bindmagic(s_pin_type, py_name("__new__"), pin_new);
    py_bindmethod(s_pin_type, "value", pin_value);
    py_bindmethod(s_pin_type, "on",    pin_on);
    py_bindmethod(s_pin_type, "off",   pin_off);
    py_newint(py_r0(), 0);
    py_setdict(py_tpobject(s_pin_type), py_name("IN"), py_r0());
    py_newint(py_r0(), 1);
    py_setdict(py_tpobject(s_pin_type), py_name("OUT"), py_r0());
    py_bindfunc(m_mod, "freq",  machine_freq);
    py_bindfunc(m_mod, "reset", machine_reset);

    /* `os` SD card filesystem module */
    py_GlobalRef os_mod = py_newmodule("os");
    py_bindfunc(os_mod, "listdir", os_listdir);
    py_bindfunc(os_mod, "mkdir",   os_mkdir);
    py_bindfunc(os_mod, "remove",  os_remove);

    /* Enhance built-in `time` module with MicroPython-style sleep & sleep_ms */
    py_GlobalRef time_mod = py_getmodule("time");
    if (time_mod) {
        py_bindfunc(time_mod, "sleep",    time_sleep_sec);
        py_bindfunc(time_mod, "sleep_ms", p4_sleep_ms);
    }

    /* Pre-import p4, machine, os, math, time into __main__ for instant REPL & autocomplete */
    (void)py_exec("import p4, machine, os, math, time, json, random", "<boot>", EXEC_MODE, NULL);
    if (py_checkexc()) {
        py_clearexc(NULL);
    }
}

/* ============================================================================
 * Public Lifecycle & Execution API
 * ============================================================================ */
esp_err_t py_engine_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }
    s_py_mutex = xSemaphoreCreateMutex();
    if (!s_py_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_py_mutex, portMAX_DELAY);
    py_initialize();
    register_board_modules();
    s_initialized = true;
    xSemaphoreGive(s_py_mutex);

    ESP_LOGI(TAG, "Onboard Python 3 (PocketPy %s) VM ready in PSRAM", PK_VERSION);
    return ESP_OK;
}

esp_err_t py_engine_reset(void)
{
    if (!s_initialized) {
        return py_engine_init();
    }
    if (xSemaphoreTake(s_py_mutex, pdMS_TO_TICKS(3000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    py_resetvm();
    register_board_modules();
    xSemaphoreGive(s_py_mutex);
    return ESP_OK;
}

esp_err_t py_engine_exec(const char *code, const char *filename,
                         char *out_buf, size_t out_sz, bool *out_ok)
{
    if (out_ok) *out_ok = false;
    if (out_buf && out_sz > 0) out_buf[0] = '\0';
    if (!code || code[0] == '\0') {
        if (out_ok) *out_ok = true;
        return ESP_OK;
    }
    if (!s_initialized && py_engine_init() != ESP_OK) {
        return ESP_FAIL;
    }
    if (xSemaphoreTake(s_py_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        if (out_buf && out_sz > 0) strlcpy(out_buf, "Python VM busy\n", out_sz);
        return ESP_ERR_TIMEOUT;
    }

    s_busy = true;
    s_out_buf = out_buf;
    s_out_cap = out_sz;
    s_out_len = 0;

    bool multiline = (strchr(code, '\n') != NULL);
    enum py_CompileMode mode = multiline ? EXEC_MODE : SINGLE_MODE;

    py_watchdog_begin(PY_WATCHDOG_TIMEOUT_MS);
    bool ok = py_exec(code, filename ? filename : "<repl>", mode, NULL);
    py_watchdog_end();

    if (!ok) {
        char *exc = py_formatexc();
        if (exc) {
            out_append(exc);
            py_free(exc);
        } else {
            out_append("Error executing Python code\n");
        }
        py_clearexc(NULL);
    }

    s_out_buf = NULL;
    s_out_cap = 0;
    s_busy = false;
    xSemaphoreGive(s_py_mutex);

    if (out_ok) *out_ok = ok;
    return ESP_OK;
}

/* ============================================================================
 * Live Runtime + Keyword Autocomplete
 * ============================================================================ */
typedef struct {
    py_autocomplete_t *out;
    const char *prefix;
    size_t prefix_len;
} ac_ctx_t;

static void ac_add_candidate(py_autocomplete_t *out, const char *prefix, size_t prefix_len, const char *cand)
{
    if (!cand || cand[0] == '\0' || out->count >= PY_ENGINE_MAX_SUGGESTIONS) {
        return;
    }
    /* Hide dunder internals unless user explicitly typed '_' */
    if (cand[0] == '_' && (prefix_len == 0 || prefix[0] != '_')) {
        return;
    }
    if (prefix_len > 0 && strncmp(cand, prefix, prefix_len) != 0) {
        return;
    }
    /* Deduplicate */
    for (size_t i = 0; i < out->count; i++) {
        if (strcmp(out->items[i], cand) == 0) {
            return;
        }
    }
    strlcpy(out->items[out->count], cand, PY_ENGINE_SUGGESTION_LEN);
    out->count++;
}

static bool ac_dict_visitor(py_Name name, py_Ref val, void *ctx)
{
    (void)val;
    ac_ctx_t *c = (ac_ctx_t *)ctx;
    ac_add_candidate(c->out, c->prefix, c->prefix_len, py_name2str(name));
    return c->out->count < PY_ENGINE_MAX_SUGGESTIONS;
}

static bool is_ident_char(char ch)
{
    return isalnum((unsigned char)ch) || ch == '_';
}

void py_engine_autocomplete(const char *input, size_t cursor_pos, py_autocomplete_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!input) {
        return;
    }

    size_t len = strlen(input);
    if (cursor_pos > len) {
        cursor_pos = len;
    }

    /* Scan backwards for current identifier prefix */
    size_t tok_start = cursor_pos;
    while (tok_start > 0 && is_ident_char(input[tok_start - 1])) {
        tok_start--;
    }
    size_t tok_len = cursor_pos - tok_start;
    char prefix[PY_ENGINE_SUGGESTION_LEN];
    size_t copy_n = tok_len < sizeof(prefix) - 1 ? tok_len : sizeof(prefix) - 1;
    memcpy(prefix, input + tok_start, copy_n);
    prefix[copy_n] = '\0';

    out->token_start = tok_start;
    out->token_len = tok_len;

    /* Check if preceded by '.' (dotted attribute completion like "p4.br" or "math.s") */
    char obj_expr[64] = {0};
    if (tok_start >= 2 && input[tok_start - 1] == '.') {
        size_t obj_end = tok_start - 1;
        size_t obj_start = obj_end;
        while (obj_start > 0 && (is_ident_char(input[obj_start - 1]) || input[obj_start - 1] == '.')) {
            obj_start--;
        }
        size_t obj_len = obj_end - obj_start;
        if (obj_len > 0 && obj_len < sizeof(obj_expr)) {
            memcpy(obj_expr, input + obj_start, obj_len);
            obj_expr[obj_len] = '\0';
        }
    }

    /* If nothing typed and not after a dot, suggest popular quick starters */
    if (tok_len == 0 && obj_expr[0] == '\0') {
        static const char *k_starters[] = {
            "p4.", "machine.", "os.", "math.", "print(", "for ", "def ", "import "
        };
        for (size_t i = 0; i < sizeof(k_starters) / sizeof(k_starters[0]); i++) {
            ac_add_candidate(out, "", 0, k_starters[i]);
        }
        return;
    }

    if (s_initialized && !s_busy && xSemaphoreTake(s_py_mutex, pdMS_TO_TICKS(40)) == pdTRUE) {
        ac_ctx_t ctx = {
            .out = out,
            .prefix = prefix,
            .prefix_len = copy_n,
        };

        if (obj_expr[0] != '\0') {
            /* Dynamic dir(obj) attribute completion in live VM */
            char expr[96];
            snprintf(expr, sizeof(expr), "dir(%s)", obj_expr);
            py_watchdog_begin(200);
            bool ok = py_eval(expr, NULL);
            py_watchdog_end();
            if (ok && py_islist(py_retval())) {
                int n = py_list_len(py_retval());
                for (int i = 0; i < n && out->count < PY_ENGINE_MAX_SUGGESTIONS; i++) {
                    py_Ref item = py_list_getitem(py_retval(), i);
                    if (py_isstr(item)) {
                        ac_add_candidate(out, prefix, copy_n, py_tostr(item));
                    }
                }
            } else if (py_checkexc()) {
                py_clearexc(NULL);
            }
        } else {
            /* Globals in __main__ */
            py_GlobalRef main_mod = py_getmodule("__main__");
            if (main_mod) {
                (void)py_applydict(main_mod, ac_dict_visitor, &ctx);
                if (py_checkexc()) py_clearexc(NULL);
            }
            /* Builtins */
            py_GlobalRef bi_mod = py_getmodule("builtins");
            if (bi_mod && out->count < PY_ENGINE_MAX_SUGGESTIONS) {
                (void)py_applydict(bi_mod, ac_dict_visitor, &ctx);
                if (py_checkexc()) py_clearexc(NULL);
            }
        }
        xSemaphoreGive(s_py_mutex);
    }

    /* Static Python keywords & stdlib module completions when not completing after '.' */
    if (obj_expr[0] == '\0' && out->count < PY_ENGINE_MAX_SUGGESTIONS) {
        static const char *k_keywords[] = {
            "print", "range", "len", "dir", "def", "class", "for", "while",
            "if", "elif", "else", "return", "import", "from", "as", "try",
            "except", "finally", "with", "lambda", "pass", "break", "continue",
            "True", "False", "None", "and", "or", "not", "in", "is",
            "p4", "machine", "os", "math", "time", "json", "random", "gc", "sys", "re"
        };
        for (size_t i = 0; i < sizeof(k_keywords) / sizeof(k_keywords[0]); i++) {
            ac_add_candidate(out, prefix, copy_n, k_keywords[i]);
        }
    }
}

bool py_engine_is_busy(void)
{
    return s_busy;
}
