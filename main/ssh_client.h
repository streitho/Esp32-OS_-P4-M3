#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifndef SSH_CLIENT_HOST_TEST
#include "esp_err.h"
#else
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NO_MEM 0x101
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SSH_STATE_DISCONNECTED = 0,
    SSH_STATE_CONNECTING,
    SSH_STATE_HANDSHAKE,
    SSH_STATE_AUTH,
    SSH_STATE_CONNECTED,
    SSH_STATE_ERROR,
} ssh_state_t;

typedef struct {
    char host[64];
    uint16_t port;
    char username[48];
    char password[64];
    uint16_t cols;
    uint16_t rows;
} ssh_connect_cfg_t;

typedef struct {
    ssh_state_t state;
    char host[64];
    uint16_t port;
    char username[48];
    char server_banner[80];
    char status_msg[128];
    char host_fp_short[32];
    uint32_t rx_bytes;
    uint32_t tx_bytes;
} ssh_status_t;

typedef void (*ssh_rx_cb_t)(const uint8_t *data, size_t len, void *user_ctx);
typedef void (*ssh_state_cb_t)(ssh_state_t state, const char *msg, void *user_ctx);

/** Initialize SSH client subsystem (safe to call once at startup or lazily). */
esp_err_t ssh_client_init(void);

/** Register callbacks invoked from the SSH worker task (not LVGL thread). */
void ssh_client_set_callbacks(ssh_rx_cb_t rx_cb, ssh_state_cb_t state_cb, void *user_ctx);

/** Start an async SSH-2 session (Curve25519 + AES-128/256-CTR + HMAC-SHA2-256 + PTY shell). */
esp_err_t ssh_client_connect(const ssh_connect_cfg_t *cfg);

/** Disconnect active SSH session cleanly. */
void ssh_client_disconnect(void);

/** Send raw bytes (keystrokes / commands / Tab / Ctrl+C) over the active SSH shell channel. */
esp_err_t ssh_client_send(const uint8_t *data, size_t len);

/** Convenience helper to send a NUL-terminated string over the active SSH shell channel. */
esp_err_t ssh_client_send_str(const char *s);

/** Request PTY window resize (cols x rows). */
esp_err_t ssh_client_resize(uint16_t cols, uint16_t rows);

/** True if SSH shell channel is active and ready for I/O. */
bool ssh_client_is_connected(void);

/** True if SSH client is connecting, handshaking, authenticating, or connected. */
bool ssh_client_is_active(void);

/** Copy thread-safe status snapshot. */
void ssh_client_get_status(ssh_status_t *out);

#ifdef __cplusplus
}
#endif
