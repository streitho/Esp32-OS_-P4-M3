#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

#include "cst_file.h"
#include "cst_alloc.h"
#include "cst_error.h"

void *cst_safe_alloc(int size)
{
    void *p = NULL;
    if (size < 0) {
        cst_errmsg("alloc: asked for negative size %d\n", size);
        cst_error();
    } else if (size == 0) {
        size = 1;
    }

#ifdef ESP_PLATFORM
    p = heap_caps_calloc(1, (size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = calloc(1, (size_t)size);
    }
#else
    p = calloc(1, (size_t)size);
#endif

    if (p == NULL) {
        cst_errmsg("alloc: can't alloc %d bytes\n", size);
        cst_error();
    }
    return p;
}

void *cst_safe_calloc(int size)
{
    return cst_safe_alloc(size);
}

void *cst_safe_realloc(void *p, int size)
{
    void *np = NULL;
    if (size <= 0) {
        size = 1;
    }

    if (p == NULL) {
        np = cst_safe_alloc(size);
    } else {
#ifdef ESP_PLATFORM
        np = heap_caps_realloc(p, (size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!np) {
            np = realloc(p, (size_t)size);
        }
#else
        np = realloc(p, (size_t)size);
#endif
    }

    if (np == NULL) {
        cst_errmsg("CST_REALLOC failed for %d bytes\n", size);
        cst_error();
    }
    return np;
}

void cst_free(void *p)
{
    if (p != NULL) {
        free(p);
    }
}
