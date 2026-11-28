#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PY_ENGINE_MAX_SUGGESTIONS   8
#define PY_ENGINE_SUGGESTION_LEN    48

typedef struct {
    char items[PY_ENGINE_MAX_SUGGESTIONS][PY_ENGINE_SUGGESTION_LEN];
    size_t count;
    size_t token_start;     /* byte offset in input where the active word/attr starts */
    size_t token_len;       /* byte length of the prefix being completed */
} py_autocomplete_t;

/** Initialize the embedded Python 3 (PocketPy) VM in PSRAM with p4, machine, os, and SD import support. */
esp_err_t py_engine_init(void);

/** Reset the Python VM cleanly and re-register all built-in board modules. */
esp_err_t py_engine_reset(void);

/**
 * Execute Python code (auto-selects SINGLE_MODE for single-line REPL expressions so
 * expression results print automatically, or EXEC_MODE for multi-line scripts).
 * Captures stdout + expression results + tracebacks into out_buf.
 */
esp_err_t py_engine_exec(const char *code, const char *filename,
                         char *out_buf, size_t out_sz, bool *out_ok);

/**
 * Compute live autocomplete suggestions at cursor_pos (byte offset in input).
 * Inspects __main__ globals, builtins, loaded modules, keywords, and dynamic dir(obj)
 * for dotted expressions like "p4.br" or "math.s".
 */
void py_engine_autocomplete(const char *input, size_t cursor_pos, py_autocomplete_t *out);

bool py_engine_is_busy(void);

#ifdef __cplusplus
}
#endif
