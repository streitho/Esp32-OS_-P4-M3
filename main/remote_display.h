#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*remote_display_status_cb_t)(const char *status_text, bool connected);

esp_err_t remote_display_start(const char *host, uint16_t port, remote_display_status_cb_t status_cb);
void remote_display_stop(void);
bool remote_display_is_running(void);

#ifdef __cplusplus
}
#endif
