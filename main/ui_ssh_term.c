/*
 * Interactive SSH-2 Terminal + Python Autocomplete UI Tab for JC4880P443C
 * (JC-ESP32P4-M3 + LVGL 9 + USB Host Keyboard/Mouse + Wi-Fi 6)
 *
 * Features:
 *   - Real SSH-2 connection (Curve25519 + AES-CTR + HMAC-SHA2-256 + PTY shell)
 *   - ANSI/VT100 terminal emulator with 16 KB PSRAM scrollback
 *   - 1-tap "Py3" launcher starting remote python3 with rlcompleter Tab-autocomplete
 *   - Live Python 3 + Linux shell autocomplete suggestion chips (with dynamic symbol learning)
 *   - Direct remote Tab completion (\t over PTY) + Ctrl+C / Ctrl+D / Ctrl+L / Up / Down
 *   - NVS persistence of SSH host:port, username, password, recent hosts, and command history
 */

#include "ui_ssh_term.h"
#include "app_prefs.h"
#include "board_display.h"
#include "board_usb_hid.h"
#include "ssh_client.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "ui_ssh_term";

#define SSH_TERM_CAP        16384
#define SSH_RX_RING_CAP     8192
#define SSH_AC_MAX_ITEMS    8
#define SSH_AC_ITEM_LEN     48
#define SSH_DYN_SYM_MAX     32
#define SSH_DYN_SYM_LEN     32

/* Remote Python 3 launcher enabling built-in readline + rlcompleter Tab completion */
static const char *k_remote_py3_cmd =
    "python3 -q -i -c \"import rlcompleter,readline;"
    "readline.parse_and_bind('tab: complete');"
    "print('Python3 + Tab autocomplete ready')\"\r";

/* ============================================================================
 * Terminal & Autocomplete State
 * ============================================================================ */
typedef struct {
    char items[SSH_AC_MAX_ITEMS][SSH_AC_ITEM_LEN];
    size_t count;
    size_t token_start;
    size_t token_len;
} ssh_ac_t;

typedef enum {
    ANSI_NORMAL = 0,
    ANSI_ESC,
    ANSI_CSI,
    ANSI_OSC,
    ANSI_OSC_ESC,
} ansi_state_t;

static lv_obj_t *s_conn_card = NULL;
static lv_obj_t *s_host_ta = NULL;
static lv_obj_t *s_user_ta = NULL;
static lv_obj_t *s_pass_ta = NULL;
static lv_obj_t *s_hist_row = NULL;
static lv_obj_t *s_conn_btn = NULL;
static lv_obj_t *s_conn_btn_lbl = NULL;
static lv_obj_t *s_toggle_conn_lbl = NULL;
static lv_obj_t *s_status_lbl = NULL;
static lv_obj_t *s_term_box = NULL;
static lv_obj_t *s_term_lbl = NULL;
static lv_obj_t *s_ac_row = NULL;
static lv_obj_t *s_input_ta = NULL;

static char *s_term_buf = NULL;
static size_t s_term_len = 0;
static size_t s_term_cursor = 0; /* cursor index inside s_term_buf */

static ansi_state_t s_ansi_state = ANSI_NORMAL;
static char s_csi_params[32];
static size_t s_csi_len = 0;

/* Thread-safe RX ring from ssh_client worker task -> LVGL timer */
static uint8_t *s_rx_ring = NULL;
static size_t s_rx_head = 0;
static size_t s_rx_tail = 0;
static SemaphoreHandle_t s_rx_mux = NULL;

static volatile bool s_state_dirty = false;
static ssh_state_t s_last_state = SSH_STATE_DISCONNECTED;
static char s_last_state_msg[128] = "Disconnected — enter host:port, user, password & tap Connect";

static ssh_ac_t s_ac = {0};
static int s_hist_cursor = -1;
static bool s_conn_collapsed = false;
static uint16_t s_pty_cols = 56;
static uint16_t s_pty_rows = 24;

/* Session-learned Python identifiers (from assignments, defs, imports) */
static char s_dyn_syms[SSH_DYN_SYM_MAX][SSH_DYN_SYM_LEN];
static size_t s_dyn_sym_count = 0;

/* ============================================================================
 * Built-in Python 3 + Linux Shell Autocomplete Tables
 * ============================================================================ */
typedef struct {
    const char *prefix;
    const char *members[16];
} py_member_table_t;

static const py_member_table_t k_py_members[] = {
    {"os", {"getcwd()", "listdir()", "path.", "environ", "system(", "makedirs(", "remove(",
            "rename(", "walk(", "cpu_count()", "chdir(", "getenv(", NULL}},
    {"os.path", {"exists(", "join(", "isfile(", "isdir(", "basename(", "dirname(",
                 "abspath(", "getsize(", "splitext(", "expanduser(", NULL}},
    {"sys", {"version", "argv", "path", "platform", "exit(", "stdout", "stderr",
             "modules", "executable", "getsizeof(", NULL}},
    {"math", {"pi", "e", "tau", "sqrt(", "sin(", "cos(", "tan(", "log(", "log10(",
              "exp(", "pow(", "floor(", "ceil(", "fabs(", "radians(", "degrees("}},
    {"json", {"loads(", "dumps(", "load(", "dump(", NULL}},
    {"time", {"time()", "sleep(", "monotonic()", "strftime(", "localtime()", "perf_counter()", NULL}},
    {"random", {"random()", "randint(", "choice(", "shuffle(", "uniform(", "sample(", "seed(", NULL}},
    {"re", {"search(", "match(", "findall(", "sub(", "compile(", "split(", NULL}},
    {"subprocess", {"run(", "check_output(", "Popen(", "PIPE", "call(", NULL}},
    {"socket", {"socket(", "AF_INET", "SOCK_STREAM", "gethostname()", "gethostbyname(",
                "create_connection(", NULL}},
    {"pathlib", {"Path(", NULL}},
    {"datetime", {"datetime.now()", "date.today()", "timedelta(", NULL}},
    {"collections", {"Counter(", "defaultdict(", "deque(", "namedtuple(", NULL}},
    {"itertools", {"chain(", "combinations(", "permutations(", "product(", "islice(", NULL}},
    {"np", {"array(", "zeros(", "ones(", "arange(", "linspace(", "mean(", "sum(",
            "dot(", "reshape(", "linalg.", "random.", NULL}},
    {"numpy", {"array(", "zeros(", "ones(", "arange(", "linspace(", "mean(", "sum(",
               "dot(", "reshape(", "linalg.", "random.", NULL}},
    {"requests", {"get(", "post(", "put(", "delete(", "Session()", NULL}},
    {"asyncio", {"run(", "sleep(", "gather(", "create_task(", NULL}},
    {"readline", {"parse_and_bind(", "get_completer()", "set_completer(", NULL}},
};

static const char *k_common_dot_methods[] = {
    "append(", "clear()", "copy()", "count(", "decode(", "encode(",
    "endswith(", "extend(", "find(", "format(", "get(", "index(",
    "insert(", "items()", "join(", "keys()", "lower()", "pop(",
    "read()", "readlines()", "remove(", "replace(", "reverse()",
    "sort()", "split(", "startswith(", "strip()", "update(",
    "upper()", "values()", "write(",
    NULL
};

static const char *k_py_and_shell_words[] = {
    /* Python keywords & builtins */
    "import ", "from ", "def ", "class ", "return ", "yield ", "lambda ",
    "for ", "while ", "if ", "elif ", "else:", "try:", "except ", "finally:",
    "with ", "as ", "in ", "not ", "and ", "or ", "async ", "await ",
    "True", "False", "None",
    "print(", "len(", "range(", "enumerate(", "zip(", "map(", "filter(",
    "list(", "dict(", "set(", "tuple(", "str(", "int(", "float(", "bool(",
    "type(", "isinstance(", "dir(", "help(", "open(", "sorted(", "reversed(",
    "sum(", "min(", "max(", "abs(", "round(", "hex(", "bin(", "chr(", "ord(",
    "input(", "globals()", "locals()", "vars(", "getattr(", "setattr(", "hasattr(",
    /* Common Python modules */
    "os", "sys", "math", "json", "time", "random", "re", "subprocess",
    "socket", "pathlib", "datetime", "collections", "itertools", "asyncio",
    "numpy", "requests", "rlcompleter", "readline",
    /* Common Linux / SSH shell commands */
    "python3", "python3 -i", "pip install ", "pip list", "ipython",
    "ls -la", "cd ", "pwd", "cat ", "head ", "tail -f ", "grep ", "find ",
    "mkdir ", "rm ", "cp ", "mv ", "chmod ", "nano ", "vim ",
    "git status", "git pull", "git diff", "git log -n 5",
    "ps aux", "top", "htop", "df -h", "free -h", "uname -a", "ip addr",
    "tmux", "clear", "exit", "exit()", "whoami", "which ",
    NULL
};

static bool is_ident_char(char c)
{
    return isalnum((unsigned char)c) || c == '_';
}

static bool is_expr_char(char c)
{
    return isalnum((unsigned char)c) || c == '_' || c == '.';
}

static void learn_symbol(const char *sym)
{
    if (!sym || (!isalpha((unsigned char)sym[0]) && sym[0] != '_')) return;
    size_t slen = strlen(sym);
    if (slen < 2 || slen >= SSH_DYN_SYM_LEN) return;
    for (size_t i = 0; i < s_dyn_sym_count; i++) {
        if (strcmp(s_dyn_syms[i], sym) == 0) return;
    }
    if (s_dyn_sym_count < SSH_DYN_SYM_MAX) {
        strlcpy(s_dyn_syms[s_dyn_sym_count++], sym, SSH_DYN_SYM_LEN);
    } else {
        memmove(s_dyn_syms[0], s_dyn_syms[1], (SSH_DYN_SYM_MAX - 1) * SSH_DYN_SYM_LEN);
        strlcpy(s_dyn_syms[SSH_DYN_SYM_MAX - 1], sym, SSH_DYN_SYM_LEN);
    }
}

/* Learn variable/function/module names typed by the user (e.g., "x = 1", "def foo(", "import bar") */
static void learn_symbols_from_line(const char *line)
{
    if (!line) return;
    while (*line == ' ' || *line == '\t') line++;
    if (strncmp(line, "def ", 4) == 0 || strncmp(line, "class ", 6) == 0) {
        const char *p = (line[0] == 'd') ? (line + 4) : (line + 6);
        while (*p == ' ') p++;
        char sym[SSH_DYN_SYM_LEN];
        size_t n = 0;
        while (is_ident_char(p[n]) && n < sizeof(sym) - 1) { sym[n] = p[n]; n++; }
        sym[n] = '\0';
        learn_symbol(sym);
    } else if (strncmp(line, "import ", 7) == 0) {
        const char *p = line + 7;
        while (*p == ' ') p++;
        char sym[SSH_DYN_SYM_LEN];
        size_t n = 0;
        while (is_ident_char(p[n]) && n < sizeof(sym) - 1) { sym[n] = p[n]; n++; }
        sym[n] = '\0';
        learn_symbol(sym);
    } else {
        /* Check "name = ..." assignment */
        size_t n = 0;
        while (is_ident_char(line[n]) && n < SSH_DYN_SYM_LEN - 1) n++;
        if (n >= 2) {
            const char *q = line + n;
            while (*q == ' ') q++;
            if (*q == '=' && q[1] != '=') {
                char sym[SSH_DYN_SYM_LEN];
                memcpy(sym, line, n);
                sym[n] = '\0';
                learn_symbol(sym);
            }
        }
    }
}

static void ac_add_unique(ssh_ac_t *ac, const char *cand)
{
    if (!cand || cand[0] == '\0' || ac->count >= SSH_AC_MAX_ITEMS) return;
    for (size_t i = 0; i < ac->count; i++) {
        if (strcmp(ac->items[i], cand) == 0) return;
    }
    strlcpy(ac->items[ac->count], cand, SSH_AC_ITEM_LEN);
    ac->count++;
}

static bool starts_with_ci(const char *str, const char *prefix, size_t plen)
{
    for (size_t i = 0; i < plen; i++) {
        if (str[i] == '\0') return false;
        if (tolower((unsigned char)str[i]) != tolower((unsigned char)prefix[i])) return false;
    }
    return true;
}

static void compute_autocomplete(const char *input, size_t cursor_pos, ssh_ac_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!input) return;
    size_t len = strlen(input);
    if (cursor_pos > len) cursor_pos = len;

    size_t expr_start = cursor_pos;
    while (expr_start > 0 && is_expr_char(input[expr_start - 1])) {
        expr_start--;
    }
    size_t expr_len = cursor_pos - expr_start;
    if (expr_len == 0) return;

    char expr[96];
    if (expr_len >= sizeof(expr)) expr_len = sizeof(expr) - 1;
    memcpy(expr, input + expr_start, expr_len);
    expr[expr_len] = '\0';

    /* Check for dotted attribute access: e.g. "math.s" or "os.path.ex" or "my_list.ap" */
    char *last_dot = strrchr(expr, '.');
    if (last_dot) {
        size_t obj_len = (size_t)(last_dot - expr);
        const char *attr_prefix = last_dot + 1;
        size_t attr_plen = strlen(attr_prefix);

        out->token_start = expr_start + obj_len + 1;
        out->token_len = attr_plen;

        char obj_name[64];
        if (obj_len >= sizeof(obj_name)) obj_len = sizeof(obj_name) - 1;
        memcpy(obj_name, expr, obj_len);
        obj_name[obj_len] = '\0';

        bool matched_known_mod = false;
        for (size_t i = 0; i < sizeof(k_py_members) / sizeof(k_py_members[0]); i++) {
            if (strcmp(k_py_members[i].prefix, obj_name) == 0) {
                matched_known_mod = true;
                for (size_t m = 0; m < 16 && k_py_members[i].members[m] != NULL; m++) {
                    const char *mem = k_py_members[i].members[m];
                    if (attr_plen == 0 || starts_with_ci(mem, attr_prefix, attr_plen)) {
                        ac_add_unique(out, mem);
                    }
                }
                break;
            }
        }
        if (!matched_known_mod) {
            for (size_t m = 0; k_common_dot_methods[m] != NULL; m++) {
                const char *mem = k_common_dot_methods[m];
                if (attr_plen == 0 || starts_with_ci(mem, attr_prefix, attr_plen)) {
                    ac_add_unique(out, mem);
                }
            }
        }
        return;
    }

    /* Plain identifier / keyword / shell command completion */
    out->token_start = expr_start;
    out->token_len = expr_len;

    /* 1. Session-learned symbols first */
    for (size_t i = 0; i < s_dyn_sym_count; i++) {
        if (starts_with_ci(s_dyn_syms[i], expr, expr_len)) {
            ac_add_unique(out, s_dyn_syms[i]);
        }
    }
    /* 2. Exact case-sensitive matches from Python/shell table */
    for (size_t i = 0; k_py_and_shell_words[i] != NULL; i++) {
        if (strncmp(k_py_and_shell_words[i], expr, expr_len) == 0) {
            ac_add_unique(out, k_py_and_shell_words[i]);
        }
    }
    /* 3. Case-insensitive fallback */
    for (size_t i = 0; k_py_and_shell_words[i] != NULL && out->count < SSH_AC_MAX_ITEMS; i++) {
        if (starts_with_ci(k_py_and_shell_words[i], expr, expr_len)) {
            ac_add_unique(out, k_py_and_shell_words[i]);
        }
    }
}

/* ============================================================================
 * ANSI / VT100 Terminal Buffer Processor (runs inside LVGL timer)
 * ============================================================================ */
static void term_clear_locked(void)
{
    if (!s_term_buf) return;
    s_term_buf[0] = '\0';
    s_term_len = 0;
    s_term_cursor = 0;
}

static void term_trim_if_needed(void)
{
    if (!s_term_buf || s_term_len < SSH_TERM_CAP - 512) return;
    size_t drop = 2048;
    if (drop > s_term_len) drop = s_term_len;
    const char *nl = strchr(s_term_buf + drop, '\n');
    if (nl && (size_t)(nl - s_term_buf) < s_term_len) {
        drop = (size_t)(nl - s_term_buf) + 1;
    }
    memmove(s_term_buf, s_term_buf + drop, s_term_len - drop);
    s_term_len -= drop;
    s_term_buf[s_term_len] = '\0';
    if (s_term_cursor > drop) s_term_cursor -= drop;
    else s_term_cursor = 0;
}

static size_t term_line_start(size_t pos)
{
    while (pos > 0 && s_term_buf[pos - 1] != '\n') pos--;
    return pos;
}

static void term_put_char(char ch)
{
    if (!s_term_buf) return;
    term_trim_if_needed();

    if (ch == '\r') {
        s_term_cursor = term_line_start(s_term_cursor);
        return;
    }
    if (ch == '\n') {
        /* Always append newline at end of current line */
        while (s_term_cursor < s_term_len && s_term_buf[s_term_cursor] != '\n') {
            s_term_cursor++;
        }
        if (s_term_cursor == s_term_len) {
            if (s_term_len + 1 < SSH_TERM_CAP) {
                s_term_buf[s_term_len++] = '\n';
                s_term_buf[s_term_len] = '\0';
                s_term_cursor = s_term_len;
            }
        } else {
            s_term_cursor++;
        }
        return;
    }
    if (ch == '\b' || ch == 0x7f) {
        size_t ls = term_line_start(s_term_cursor);
        if (s_term_cursor > ls) {
            s_term_cursor--;
            if (s_term_cursor + 1 == s_term_len) {
                s_term_len--;
                s_term_buf[s_term_len] = '\0';
            }
        }
        return;
    }
    if (ch == '\t') {
        size_t col = s_term_cursor - term_line_start(s_term_cursor);
        size_t spaces = 4 - (col & 3);
        for (size_t i = 0; i < spaces; i++) term_put_char(' ');
        return;
    }
    if ((unsigned char)ch < 0x20) {
        return; /* ignore other control chars (BEL, etc.) */
    }

    if (s_term_cursor < s_term_len && s_term_buf[s_term_cursor] != '\n') {
        /* Overwrite character on current line */
        s_term_buf[s_term_cursor++] = ch;
    } else if (s_term_cursor == s_term_len) {
        if (s_term_len + 1 < SSH_TERM_CAP) {
            s_term_buf[s_term_len++] = ch;
            s_term_buf[s_term_len] = '\0';
            s_term_cursor = s_term_len;
        }
    } else {
        /* Insert before '\n' */
        if (s_term_len + 1 < SSH_TERM_CAP) {
            memmove(s_term_buf + s_term_cursor + 1, s_term_buf + s_term_cursor,
                    s_term_len - s_term_cursor + 1);
            s_term_buf[s_term_cursor++] = ch;
            s_term_len++;
        }
    }
}

static void term_handle_csi(char final_ch)
{
    int p1 = 0;
    if (s_csi_len > 0) {
        p1 = atoi(s_csi_params);
    }

    if (final_ch == 'J' && (p1 == 2 || p1 == 3)) {
        term_clear_locked();
    } else if (final_ch == 'K' && (p1 == 0 || p1 == 2)) {
        /* Erase from cursor to end of line */
        if (p1 == 2) s_term_cursor = term_line_start(s_term_cursor);
        size_t eol = s_term_cursor;
        while (eol < s_term_len && s_term_buf[eol] != '\n') eol++;
        if (eol > s_term_cursor) {
            memmove(s_term_buf + s_term_cursor, s_term_buf + eol, s_term_len - eol + 1);
            s_term_len -= (eol - s_term_cursor);
        }
    } else if (final_ch == 'D') {
        /* Cursor left N (used by bash/readline during Tab completion) */
        int n = (p1 > 0) ? p1 : 1;
        size_t ls = term_line_start(s_term_cursor);
        while (n-- > 0 && s_term_cursor > ls) s_term_cursor--;
    } else if (final_ch == 'C') {
        /* Cursor right N */
        int n = (p1 > 0) ? p1 : 1;
        while (n-- > 0 && s_term_cursor < s_term_len && s_term_buf[s_term_cursor] != '\n') {
            s_term_cursor++;
        }
    } else if (final_ch == 'P') {
        /* Delete N chars at cursor */
        int n = (p1 > 0) ? p1 : 1;
        size_t eol = s_term_cursor;
        while (eol < s_term_len && s_term_buf[eol] != '\n') eol++;
        size_t del = (size_t)n;
        if (s_term_cursor + del > eol) del = eol - s_term_cursor;
        if (del > 0) {
            memmove(s_term_buf + s_term_cursor, s_term_buf + s_term_cursor + del,
                    s_term_len - (s_term_cursor + del) + 1);
            s_term_len -= del;
        }
    }
}

static void term_feed_bytes(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        switch (s_ansi_state) {
        case ANSI_NORMAL:
            if (b == 0x1b) {
                s_ansi_state = ANSI_ESC;
            } else {
                term_put_char((char)b);
            }
            break;

        case ANSI_ESC:
            if (b == '[') {
                s_ansi_state = ANSI_CSI;
                s_csi_len = 0;
                s_csi_params[0] = '\0';
            } else if (b == ']') {
                s_ansi_state = ANSI_OSC;
            } else if (b == '(' || b == ')' || b == '*' || b == '+') {
                /* 2-byte charset designate: consume next byte via short CSI ignore */
                s_ansi_state = ANSI_NORMAL;
            } else {
                s_ansi_state = ANSI_NORMAL;
            }
            break;

        case ANSI_CSI:
            if (b >= 0x40 && b <= 0x7e) {
                s_csi_params[s_csi_len] = '\0';
                term_handle_csi((char)b);
                s_ansi_state = ANSI_NORMAL;
            } else if (s_csi_len + 1 < sizeof(s_csi_params)) {
                s_csi_params[s_csi_len++] = (char)b;
            }
            break;

        case ANSI_OSC:
            if (b == 0x07) {
                s_ansi_state = ANSI_NORMAL;
            } else if (b == 0x1b) {
                s_ansi_state = ANSI_OSC_ESC;
            }
            break;

        case ANSI_OSC_ESC:
            s_ansi_state = ANSI_NORMAL;
            break;
        }
    }
}

static void term_append_local_line(const char *msg)
{
    if (!msg) return;
    term_feed_bytes((const uint8_t *)msg, strlen(msg));
    if (s_term_lbl && s_term_buf) {
        lv_label_set_text(s_term_lbl, s_term_buf);
    }
    if (s_term_box) {
        lv_obj_scroll_to_y(s_term_box, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/* ============================================================================
 * SSH Worker Callbacks (called from SSH task — never touch LVGL directly!)
 * ============================================================================ */
static void on_ssh_rx_cb(const uint8_t *data, size_t len, void *ctx)
{
    (void)ctx;
    if (!s_rx_ring || !s_rx_mux || !data || len == 0) return;
    if (xSemaphoreTake(s_rx_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
        for (size_t i = 0; i < len; i++) {
            size_t next = (s_rx_head + 1) % SSH_RX_RING_CAP;
            if (next == s_rx_tail) {
                /* Drop oldest byte on overflow */
                s_rx_tail = (s_rx_tail + 1) % SSH_RX_RING_CAP;
            }
            s_rx_ring[s_rx_head] = data[i];
            s_rx_head = next;
        }
        xSemaphoreGive(s_rx_mux);
    }
}

static void on_ssh_state_cb(ssh_state_t state, const char *msg, void *ctx)
{
    (void)ctx;
    if (s_rx_mux && xSemaphoreTake(s_rx_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_last_state = state;
        snprintf(s_last_state_msg, sizeof(s_last_state_msg), "%s", msg ? msg : "");
        s_state_dirty = true;
        xSemaphoreGive(s_rx_mux);
    }
}

/* ============================================================================
 * UI Helpers (Connection Collapse, Recent Chips, Autocomplete Bar)
 * ============================================================================ */
static void set_conn_collapsed(bool collapsed)
{
    s_conn_collapsed = collapsed;
    if (s_conn_card) {
        if (collapsed) lv_obj_add_flag(s_conn_card, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(s_conn_card, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_toggle_conn_lbl) {
        lv_label_set_text(s_toggle_conn_lbl, collapsed ? "Host v" : "Host ^");
    }
    if (s_term_box) {
        lv_obj_set_height(s_term_box, collapsed ? 330 : 185);
    }
}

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

    char next[256];
    size_t pos = 0;
    if (tok_start > 0 && tok_start < sizeof(next) - 1) {
        memcpy(next, cur, tok_start);
        pos = tok_start;
    }
    size_t slen = strlen(suggestion);
    if (pos + slen >= sizeof(next) - 1) slen = sizeof(next) - 1 - pos;
    memcpy(next + pos, suggestion, slen);
    pos += slen;
    size_t new_cursor = pos;

    size_t tail = cur_len - tok_end;
    if (pos + tail >= sizeof(next) - 1) tail = sizeof(next) - 1 - pos;
    memcpy(next + pos, cur + tok_end, tail);
    pos += tail;
    next[pos] = '\0';

    lv_textarea_set_text(s_input_ta, next);
    lv_textarea_set_cursor_pos(s_input_ta, (int32_t)new_cursor);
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
    compute_autocomplete(txt ? txt : "", (size_t)cpos, &s_ac);

    lv_obj_clean(s_ac_row);
    if (s_ac.count == 0) {
        lv_obj_t *l = lv_label_create(s_ac_row);
        lv_label_set_text(l, "Tab = Python/shell autocomplete  |  Tap Py3 for remote Python REPL");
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

static void on_ssh_hist_chip_clicked(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    app_prefs_t *p = app_prefs_get();
    if (idx >= 0 && idx < APP_PREFS_SSH_HIST_MAX && p->ssh_hist[idx][0] != '\0') {
        /* Format stored as "user@host:port" or "host:port" */
        const char *entry = p->ssh_hist[idx];
        const char *at = strchr(entry, '@');
        if (at && s_user_ta && s_host_ta) {
            char user[48];
            size_t ulen = (size_t)(at - entry);
            if (ulen >= sizeof(user)) ulen = sizeof(user) - 1;
            memcpy(user, entry, ulen);
            user[ulen] = '\0';
            lv_textarea_set_text(s_user_ta, user);
            lv_textarea_set_text(s_host_ta, at + 1);
        } else if (s_host_ta) {
            lv_textarea_set_text(s_host_ta, entry);
        }
        ui_ssh_term_sync_prefs();
    }
}

static void refresh_ssh_hist_chips(void)
{
    if (!s_hist_row) return;
    lv_obj_clean(s_hist_row);
    const app_prefs_t *p = app_prefs_get();
    bool any = false;
    for (int i = 0; i < APP_PREFS_SSH_HIST_MAX; i++) {
        if (p->ssh_hist[i][0] == '\0') continue;
        any = true;
        lv_obj_t *btn = lv_button_create(s_hist_row);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x263147), 0);
        lv_obj_set_style_pad_hor(btn, 8, 0);
        lv_obj_set_style_pad_ver(btn, 4, 0);
        lv_obj_set_style_radius(btn, 8, 0);
        lv_obj_add_event_cb(btn, on_ssh_hist_chip_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_label_set_text(lv_label_create(btn), p->ssh_hist[i]);
    }
    if (!any) {
        lv_obj_t *l = lv_label_create(s_hist_row);
        lv_label_set_text(l, "Recent SSH hosts appear here after connecting (e.g. 10.0.56.173:8022)");
        lv_obj_set_style_text_color(l, lv_color_hex(0x64748B), 0);
    }
}

/* ============================================================================
 * Terminal Drain Timer (40 ms, LVGL thread)
 * ============================================================================ */
static void ssh_term_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    uint8_t chunk[512];
    size_t got = 0;
    bool state_changed = false;
    ssh_state_t st = SSH_STATE_DISCONNECTED;
    char smsg[128] = {0};

    if (s_rx_mux && xSemaphoreTake(s_rx_mux, 0) == pdTRUE) {
        while (got < sizeof(chunk) && s_rx_tail != s_rx_head) {
            chunk[got++] = s_rx_ring[s_rx_tail];
            s_rx_tail = (s_rx_tail + 1) % SSH_RX_RING_CAP;
        }
        if (s_state_dirty) {
            state_changed = true;
            st = s_last_state;
            strlcpy(smsg, s_last_state_msg, sizeof(smsg));
            s_state_dirty = false;
        }
        xSemaphoreGive(s_rx_mux);
    }

    if (got > 0) {
        term_feed_bytes(chunk, got);
        if (s_term_lbl && s_term_buf) {
            lv_label_set_text(s_term_lbl, s_term_buf);
        }
        if (s_term_box) {
            lv_obj_scroll_to_y(s_term_box, LV_COORD_MAX, LV_ANIM_OFF);
        }
    }

    if (state_changed) {
        if (s_status_lbl) {
            ssh_status_t info;
            ssh_client_get_status(&info);
            if (st == SSH_STATE_CONNECTED && info.host_fp_short[0] != '\0') {
                lv_label_set_text_fmt(s_status_lbl, "%s  [fp:%s]", smsg, info.host_fp_short);
            } else {
                lv_label_set_text(s_status_lbl, smsg);
            }
            lv_color_t col = lv_color_hex(0x94A3B8);
            if (st == SSH_STATE_CONNECTED) col = lv_color_hex(0x4ADE80);
            else if (st == SSH_STATE_ERROR) col = lv_color_hex(0xF87171);
            else if (st == SSH_STATE_CONNECTING || st == SSH_STATE_HANDSHAKE || st == SSH_STATE_AUTH) {
                col = lv_color_hex(0xFACC15);
            }
            lv_obj_set_style_text_color(s_status_lbl, col, 0);
        }
        if (s_conn_btn_lbl && s_conn_btn) {
            bool active = (st == SSH_STATE_CONNECTED || st == SSH_STATE_CONNECTING ||
                           st == SSH_STATE_HANDSHAKE || st == SSH_STATE_AUTH);
            lv_label_set_text(s_conn_btn_lbl, active ? "Disconnect" : "Connect SSH");
            lv_obj_set_style_bg_color(s_conn_btn,
                                      active ? lv_color_hex(0xDC2626) : lv_color_hex(0x16A34A), 0);
        }
        if (st == SSH_STATE_CONNECTED) {
            set_conn_collapsed(true);
            if (s_input_ta && lv_group_get_default()) {
                lv_group_focus_obj(s_input_ta);
            }
        } else if (st == SSH_STATE_ERROR) {
            char err_line[160];
            snprintf(err_line, sizeof(err_line), "\n[SSH] %s\n", smsg);
            term_append_local_line(err_line);
        }
    }
}

/* ============================================================================
 * Action Handlers
 * ============================================================================ */
static void parse_host_port(const char *raw, char *out_host, size_t host_sz,
                            uint16_t default_port, uint16_t *out_port)
{
    strlcpy(out_host, raw ? raw : "", host_sz);
    *out_port = default_port;
    char *colon = strrchr(out_host, ':');
    if (colon) {
        *colon = '\0';
        int p = atoi(colon + 1);
        if (p >= 1 && p <= 65535) *out_port = (uint16_t)p;
    }
}

static void on_connect_clicked(lv_event_t *e)
{
    (void)e;
    if (ssh_client_is_active()) {
        ssh_client_disconnect();
        set_conn_collapsed(false);
        return;
    }

    ui_ssh_term_sync_prefs();
    app_prefs_save();

    const char *raw_host = s_host_ta ? lv_textarea_get_text(s_host_ta) : "";
    const char *user = s_user_ta ? lv_textarea_get_text(s_user_ta) : "";
    const char *pass = s_pass_ta ? lv_textarea_get_text(s_pass_ta) : "";

    ssh_connect_cfg_t cfg = {0};
    parse_host_port(raw_host, cfg.host, sizeof(cfg.host), 22, &cfg.port);
    strlcpy(cfg.username, user ? user : "", sizeof(cfg.username));
    strlcpy(cfg.password, pass ? pass : "", sizeof(cfg.password));
    cfg.cols = s_pty_cols;
    cfg.rows = s_pty_rows;

    if (cfg.host[0] == '\0' || cfg.username[0] == '\0') {
        if (s_status_lbl) {
            lv_label_set_text(s_status_lbl, "Enter both Host:Port and Username first");
            lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(0xF87171), 0);
        }
        return;
    }

    char hist_entry[96];
    snprintf(hist_entry, sizeof(hist_entry), "%.32s@%.48s:%u", cfg.username, cfg.host, (unsigned)cfg.port);
    app_prefs_add_ssh_history(hist_entry);
    refresh_ssh_hist_chips();

    term_clear_locked();
    char banner[160];
    snprintf(banner, sizeof(banner), "[SSH] Connecting to %.32s@%.48s:%u ...\n",
             cfg.username, cfg.host, (unsigned)cfg.port);
    term_append_local_line(banner);

    esp_err_t err = ssh_client_connect(&cfg);
    if (err != ESP_OK) {
        term_append_local_line("[SSH] Failed to start SSH worker task\n");
    }
}

static void send_current_input(void)
{
    if (!s_input_ta) return;
    const char *txt = lv_textarea_get_text(s_input_ta);
    if (!txt) txt = "";

    if (!ssh_client_is_connected()) {
        term_append_local_line("[SSH] Not connected. Tap 'Host' -> 'Connect SSH' first.\n");
        return;
    }

    if (txt[0] != '\0') {
        learn_symbols_from_line(txt);
        app_prefs_add_ssh_cmd_history(txt);
        s_hist_cursor = -1;
        (void)ssh_client_send_str(txt);
    }
    (void)ssh_client_send((const uint8_t *)"\r", 1);

    lv_textarea_set_text(s_input_ta, "");
    refresh_autocomplete();
}

static void on_send_clicked(lv_event_t *e)
{
    (void)e;
    send_current_input();
}

static void on_tab_clicked(lv_event_t *e)
{
    (void)e;
    if (s_ac.count > 0) {
        apply_completion(s_ac.items[0]);
    } else if (ssh_client_is_connected()) {
        if (s_input_ta) {
            const char *txt = lv_textarea_get_text(s_input_ta);
            if (txt && txt[0] != '\0') {
                (void)ssh_client_send_str(txt);
                lv_textarea_set_text(s_input_ta, "");
                refresh_autocomplete();
            }
        }
        (void)ssh_client_send((const uint8_t *)"\t", 1);
    }
}

static void on_remote_tab_clicked(lv_event_t *e)
{
    (void)e;
    if (!ssh_client_is_connected()) {
        term_append_local_line("[SSH] Connect first to use remote Tab completion.\n");
        return;
    }
    /* Push any typed prefix to remote PTY followed by \t so remote readline/bash completes it */
    if (s_input_ta) {
        const char *txt = lv_textarea_get_text(s_input_ta);
        if (txt && txt[0] != '\0') {
            (void)ssh_client_send_str(txt);
            lv_textarea_set_text(s_input_ta, "");
            refresh_autocomplete();
        }
    }
    (void)ssh_client_send((const uint8_t *)"\t", 1);
}

static void on_py3_clicked(lv_event_t *e)
{
    (void)e;
    if (!ssh_client_is_connected()) {
        term_append_local_line("[SSH] Connect to a host first, then tap Py3 to start remote Python 3.\n");
        return;
    }
    (void)ssh_client_send_str(k_remote_py3_cmd);
}

static void on_ctrl_c_clicked(lv_event_t *e)
{
    (void)e;
    if (ssh_client_is_connected()) {
        uint8_t c = 0x03;
        (void)ssh_client_send(&c, 1);
    }
}

static void on_ctrl_d_clicked(lv_event_t *e)
{
    (void)e;
    if (ssh_client_is_connected()) {
        uint8_t c = 0x04;
        (void)ssh_client_send(&c, 1);
    }
}

static void on_hist_up_clicked(lv_event_t *e)
{
    (void)e;
    const char *cur = s_input_ta ? lv_textarea_get_text(s_input_ta) : "";
    app_prefs_t *p = app_prefs_get();
    if (s_hist_cursor == -1 && cur[0] == '\0' && ssh_client_is_connected() &&
        p->ssh_cmd_hist[0][0] == '\0') {
        (void)ssh_client_send((const uint8_t *)"\x1b[A", 3);
        return;
    }
    int next = s_hist_cursor + 1;
    if (next < APP_PREFS_SSH_CMD_HIST_MAX && p->ssh_cmd_hist[next][0] != '\0') {
        s_hist_cursor = next;
        lv_textarea_set_text(s_input_ta, p->ssh_cmd_hist[s_hist_cursor]);
        lv_textarea_set_cursor_pos(s_input_ta, LV_TEXTAREA_CURSOR_LAST);
        refresh_autocomplete();
    } else if (ssh_client_is_connected()) {
        (void)ssh_client_send((const uint8_t *)"\x1b[A", 3);
    }
}

static void on_hist_down_clicked(lv_event_t *e)
{
    (void)e;
    app_prefs_t *p = app_prefs_get();
    if (s_hist_cursor > 0) {
        s_hist_cursor--;
        lv_textarea_set_text(s_input_ta, p->ssh_cmd_hist[s_hist_cursor]);
        lv_textarea_set_cursor_pos(s_input_ta, LV_TEXTAREA_CURSOR_LAST);
        refresh_autocomplete();
    } else if (s_hist_cursor == 0) {
        s_hist_cursor = -1;
        lv_textarea_set_text(s_input_ta, "");
        refresh_autocomplete();
    } else if (ssh_client_is_connected()) {
        (void)ssh_client_send((const uint8_t *)"\x1b[B", 3);
    }
}

static void on_clear_clicked(lv_event_t *e)
{
    (void)e;
    term_clear_locked();
    if (s_term_lbl) lv_label_set_text(s_term_lbl, "");
    if (ssh_client_is_connected()) {
        uint8_t c = 0x0c; /* Ctrl+L to refresh remote prompt */
        (void)ssh_client_send(&c, 1);
    }
}

static void on_toggle_conn_clicked(lv_event_t *e)
{
    (void)e;
    set_conn_collapsed(!s_conn_collapsed);
}

static void on_input_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_VALUE_CHANGED) {
        refresh_autocomplete();
    } else if (code == LV_EVENT_READY) {
        send_current_input();
    }
}

/* ============================================================================
 * Public Entry Point & Keyboard Shortcut Hooks
 * ============================================================================ */
void ui_ssh_term_build_tab(lv_obj_t *tab, lv_event_cb_t ta_kbd_cb)
{
    (void)ssh_client_init();
    if (!s_rx_mux) s_rx_mux = xSemaphoreCreateMutex();
    if (!s_rx_ring) {
        s_rx_ring = (uint8_t *)heap_caps_calloc(1, SSH_RX_RING_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rx_ring) s_rx_ring = (uint8_t *)calloc(1, SSH_RX_RING_CAP);
    }
    if (!s_term_buf) {
        s_term_buf = (char *)heap_caps_calloc(1, SSH_TERM_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_term_buf) s_term_buf = (char *)calloc(1, SSH_TERM_CAP);
    }
    ssh_client_set_callbacks(on_ssh_rx_cb, on_ssh_state_cb, NULL);

    app_prefs_t *prefs = app_prefs_get();

    lv_obj_set_style_bg_color(tab, lv_color_hex(0x0E131D), 0);
    lv_obj_set_style_pad_all(tab, 8, 0);
    lv_obj_set_style_pad_row(tab, 6, 0);
    lv_obj_set_flex_flow(tab, LV_FLEX_FLOW_COLUMN);

    /* 1. Collapsible SSH Connection Card */
    s_conn_card = lv_obj_create(tab);
    lv_obj_set_width(s_conn_card, LV_PCT(100));
    lv_obj_set_height(s_conn_card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_conn_card, lv_color_hex(0x1B2230), 0);
    lv_obj_set_style_border_color(s_conn_card, lv_color_hex(0x2D3952), 0);
    lv_obj_set_style_border_width(s_conn_card, 1, 0);
    lv_obj_set_style_radius(s_conn_card, 12, 0);
    lv_obj_set_style_pad_all(s_conn_card, 10, 0);
    lv_obj_set_style_pad_row(s_conn_card, 6, 0);
    lv_obj_set_flex_flow(s_conn_card, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *chdr = lv_label_create(s_conn_card);
    lv_label_set_text(chdr, "SSH-2 Terminal (Curve25519 + Python Autocomplete)");
    lv_obj_set_style_text_font(chdr, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(chdr, lv_color_hex(0x7CC4FA), 0);

    /* Host:Port */
    s_host_ta = lv_textarea_create(s_conn_card);
    lv_textarea_set_one_line(s_host_ta, true);
    lv_obj_set_width(s_host_ta, LV_PCT(100));
    lv_textarea_set_placeholder_text(s_host_ta, "Host:Port (e.g. 192.168.1.100:22 or 10.0.56.173:8022)");
    lv_textarea_set_text(s_host_ta, prefs->ssh_host);
    if (ta_kbd_cb) lv_obj_add_event_cb(s_host_ta, ta_kbd_cb, LV_EVENT_ALL, NULL);

    /* User + Password row */
    lv_obj_t *cred_row = lv_obj_create(s_conn_card);
    lv_obj_remove_style_all(cred_row);
    lv_obj_set_width(cred_row, LV_PCT(100));
    lv_obj_set_height(cred_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(cred_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(cred_row, 6, 0);

    s_user_ta = lv_textarea_create(cred_row);
    lv_textarea_set_one_line(s_user_ta, true);
    lv_obj_set_flex_grow(s_user_ta, 1);
    lv_textarea_set_placeholder_text(s_user_ta, "Username");
    lv_textarea_set_text(s_user_ta, prefs->ssh_user);
    if (ta_kbd_cb) lv_obj_add_event_cb(s_user_ta, ta_kbd_cb, LV_EVENT_ALL, NULL);

    s_pass_ta = lv_textarea_create(cred_row);
    lv_textarea_set_one_line(s_pass_ta, true);
    lv_textarea_set_password_mode(s_pass_ta, true);
    lv_obj_set_flex_grow(s_pass_ta, 1);
    lv_textarea_set_placeholder_text(s_pass_ta, "Password");
    lv_textarea_set_text(s_pass_ta, prefs->ssh_pass);
    if (ta_kbd_cb) lv_obj_add_event_cb(s_pass_ta, ta_kbd_cb, LV_EVENT_ALL, NULL);

    /* Recent SSH hosts chips */
    s_hist_row = lv_obj_create(s_conn_card);
    lv_obj_remove_style_all(s_hist_row);
    lv_obj_set_width(s_hist_row, LV_PCT(100));
    lv_obj_set_height(s_hist_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_hist_row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(s_hist_row, 5, 0);
    lv_obj_set_style_pad_row(s_hist_row, 5, 0);
    refresh_ssh_hist_chips();

    /* Connect button row */
    lv_obj_t *brow = lv_obj_create(s_conn_card);
    lv_obj_remove_style_all(brow);
    lv_obj_set_width(brow, LV_PCT(100));
    lv_obj_set_height(brow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(brow, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(brow, 8, 0);

    s_conn_btn = lv_button_create(brow);
    lv_obj_set_style_bg_color(s_conn_btn, lv_color_hex(0x16A34A), 0);
    lv_obj_add_event_cb(s_conn_btn, on_connect_clicked, LV_EVENT_CLICKED, NULL);
    s_conn_btn_lbl = lv_label_create(s_conn_btn);
    lv_label_set_text(s_conn_btn_lbl, "Connect SSH");

    /* 2. Interactive Terminal Card */
    lv_obj_t *tcard = lv_obj_create(tab);
    lv_obj_set_width(tcard, LV_PCT(100));
    lv_obj_set_height(tcard, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(tcard, lv_color_hex(0x1B2230), 0);
    lv_obj_set_style_border_color(tcard, lv_color_hex(0x2D3952), 0);
    lv_obj_set_style_border_width(tcard, 1, 0);
    lv_obj_set_style_radius(tcard, 12, 0);
    lv_obj_set_style_pad_all(tcard, 8, 0);
    lv_obj_set_style_pad_row(tcard, 6, 0);
    lv_obj_set_flex_flow(tcard, LV_FLEX_FLOW_COLUMN);

    /* Status + Host panel collapse button */
    lv_obj_t *srow = lv_obj_create(tcard);
    lv_obj_remove_style_all(srow);
    lv_obj_set_width(srow, LV_PCT(100));
    lv_obj_set_height(srow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(srow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(srow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(srow, 6, 0);

    s_status_lbl = lv_label_create(srow);
    lv_label_set_long_mode(s_status_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_flex_grow(s_status_lbl, 1);
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(0x94A3B8), 0);
    lv_label_set_text(s_status_lbl, s_last_state_msg);

    lv_obj_t *tog_btn = lv_button_create(srow);
    lv_obj_set_style_bg_color(tog_btn, lv_color_hex(0x334155), 0);
    lv_obj_set_style_pad_hor(tog_btn, 8, 0);
    lv_obj_set_style_pad_ver(tog_btn, 4, 0);
    lv_obj_add_event_cb(tog_btn, on_toggle_conn_clicked, LV_EVENT_CLICKED, NULL);
    s_toggle_conn_lbl = lv_label_create(tog_btn);
    lv_label_set_text(s_toggle_conn_lbl, "Host ^");

    /* Scrollable Terminal Output Box */
    s_term_box = lv_obj_create(tcard);
    lv_obj_set_width(s_term_box, LV_PCT(100));
    lv_obj_set_height(s_term_box, 185);
    lv_obj_set_style_bg_color(s_term_box, lv_color_hex(0x090D14), 0);
    lv_obj_set_style_border_color(s_term_box, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(s_term_box, 1, 0);
    lv_obj_set_style_radius(s_term_box, 8, 0);
    lv_obj_set_style_pad_all(s_term_box, 8, 0);

    s_term_lbl = lv_label_create(s_term_box);
    lv_label_set_long_mode(s_term_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_term_lbl, LV_PCT(100));
    lv_obj_set_style_text_color(s_term_lbl, lv_color_hex(0x86EFAC), 0);
    term_append_local_line(
        "JC-ESP32P4 SSH-2 Terminal Ready\n"
        "1. Connect Wi-Fi in Net tab, then Connect SSH above.\n"
        "2. Tap 'Py3' to launch remote Python 3 with Tab autocomplete.\n"
        "3. Use USB keyboard or touch: Tab completes, Ctrl+C interrupts.\n");

    /* Live Python + Shell Autocomplete Bar */
    s_ac_row = lv_obj_create(tcard);
    lv_obj_remove_style_all(s_ac_row);
    lv_obj_set_width(s_ac_row, LV_PCT(100));
    lv_obj_set_height(s_ac_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_ac_row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(s_ac_row, 5, 0);
    lv_obj_set_style_pad_row(s_ac_row, 5, 0);

    /* Command Input Box */
    s_input_ta = lv_textarea_create(tcard);
    lv_textarea_set_one_line(s_input_ta, true);
    lv_obj_set_width(s_input_ta, LV_PCT(100));
    lv_obj_set_style_bg_color(s_input_ta, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_text_color(s_input_ta, lv_color_hex(0xF8FAFC), 0);
    lv_textarea_set_placeholder_text(s_input_ta, "Type shell or Python command... (Enter=Send, Tab=Complete)");
    if (ta_kbd_cb) lv_obj_add_event_cb(s_input_ta, ta_kbd_cb, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(s_input_ta, on_input_event, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_input_ta, on_input_event, LV_EVENT_READY, NULL);

    /* Terminal Control & Python Toolbar */
    lv_obj_t *arow = lv_obj_create(tcard);
    lv_obj_remove_style_all(arow);
    lv_obj_set_width(arow, LV_PCT(100));
    lv_obj_set_height(arow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(arow, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(arow, 5, 0);
    lv_obj_set_style_pad_row(arow, 5, 0);

    static const struct {
        const char *lbl;
        uint32_t bg;
        lv_event_cb_t cb;
    } k_btns[] = {
        {"Send",     0x16A34A, on_send_clicked},
        {"Tab",      0x1D4ED8, on_tab_clicked},
        {"Tab>SSH",  0x0369A1, on_remote_tab_clicked},
        {"Py3",      0x7C3AED, on_py3_clicked},
        {"Ctrl+C",   0xDC2626, on_ctrl_c_clicked},
        {"Ctrl+D",   0xB45309, on_ctrl_d_clicked},
        {"Up",       0x334155, on_hist_up_clicked},
        {"Dn",       0x334155, on_hist_down_clicked},
        {"Clear",    0x475569, on_clear_clicked},
    };
    for (size_t i = 0; i < sizeof(k_btns) / sizeof(k_btns[0]); i++) {
        lv_obj_t *b = lv_button_create(arow);
        lv_obj_set_style_bg_color(b, lv_color_hex(k_btns[i].bg), 0);
        lv_obj_set_style_pad_hor(b, 8, 0);
        lv_obj_set_style_pad_ver(b, 5, 0);
        lv_obj_add_event_cb(b, k_btns[i].cb, LV_EVENT_CLICKED, NULL);
        lv_label_set_text(lv_label_create(b), k_btns[i].lbl);
    }

    refresh_autocomplete();
    lv_timer_create(ssh_term_timer_cb, 40, NULL);
    ESP_LOGI(TAG, "SSH-2 Terminal tab initialized");
}

bool ui_ssh_term_handle_tab(void)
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
    if (ssh_client_is_connected()) {
        const char *txt = lv_textarea_get_text(s_input_ta);
        if (txt && txt[0] != '\0') {
            (void)ssh_client_send_str(txt);
            lv_textarea_set_text(s_input_ta, "");
            refresh_autocomplete();
        }
        (void)ssh_client_send((const uint8_t *)"\t", 1);
        return true;
    }
    return false;
}

bool ui_ssh_term_handle_run_shortcut(void)
{
    if (!s_input_ta) return false;
    lv_group_t *g = lv_group_get_default();
    if (!g || lv_group_get_focused(g) != s_input_ta) {
        return false;
    }
    send_current_input();
    return true;
}

bool ui_ssh_term_handle_ctrl(uint8_t ctrl_char)
{
    if (!s_input_ta) return false;
    lv_group_t *g = lv_group_get_default();
    if (!g || lv_group_get_focused(g) != s_input_ta) {
        return false;
    }
    if (ctrl_char == 0x0c) {
        term_clear_locked();
        if (s_term_lbl) lv_label_set_text(s_term_lbl, "");
    }
    if (ssh_client_is_connected()) {
        (void)ssh_client_send(&ctrl_char, 1);
        return true;
    }
    return (ctrl_char == 0x0c);
}

void ui_ssh_term_sync_prefs(void)
{
    app_prefs_t *p = app_prefs_get();
    if (s_host_ta) strlcpy(p->ssh_host, lv_textarea_get_text(s_host_ta), sizeof(p->ssh_host));
    if (s_user_ta) strlcpy(p->ssh_user, lv_textarea_get_text(s_user_ta), sizeof(p->ssh_user));
    if (s_pass_ta) strlcpy(p->ssh_pass, lv_textarea_get_text(s_pass_ta), sizeof(p->ssh_pass));
    app_prefs_mark_dirty();
}

void ui_ssh_term_on_rotation(lv_display_rotation_t rot)
{
    bool landscape = (rot == LV_DISPLAY_ROTATION_90 || rot == LV_DISPLAY_ROTATION_270);
    s_pty_cols = landscape ? 94 : 56;
    s_pty_rows = landscape ? 18 : 24;
    if (ssh_client_is_connected()) {
        (void)ssh_client_resize(s_pty_cols, s_pty_rows);
    }
}
