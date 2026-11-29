/*
 * Minimal, standards-compliant SSH-2 Client (RFC 4251 - 4254, RFC 8731)
 * for ESP32-P4 (ESP-IDF v5.4+ / v5.5+) using pure-C RFC 7748 X25519 + mbedTLS
 * AES-128/256-CTR + HMAC-SHA2-256.
 *
 * Designed for interactive remote shell & Python 3 REPL with Tab-autocomplete
 * over Wi-Fi 6 on the Guition JC4880P443C (JC-ESP32P4-M3).
 */

#include "ssh_client.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef SSH_CLIENT_HOST_TEST
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <openssl/aes.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#define SSH_LOGI(fmt, ...) fprintf(stderr, "[ssh_client I] " fmt "\n", ##__VA_ARGS__)
#define SSH_LOGW(fmt, ...) fprintf(stderr, "[ssh_client W] " fmt "\n", ##__VA_ARGS__)
#define SSH_LOGE(fmt, ...) fprintf(stderr, "[ssh_client E] " fmt "\n", ##__VA_ARGS__)
static void *ssh_alloc_psram(size_t sz) { return calloc(1, sz); }
static void ssh_fill_random(void *buf, size_t len) { RAND_bytes((unsigned char *)buf, (int)len); }
#else
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mbedtls/aes.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
static const char *TAG = "ssh_client";
#define SSH_LOGI(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define SSH_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#define SSH_LOGE(fmt, ...) ESP_LOGE(TAG, fmt, ##__VA_ARGS__)
static void *ssh_alloc_psram(size_t sz)
{
    void *p = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(1, sz);
}
static void ssh_fill_random(void *buf, size_t len) { esp_fill_random(buf, len); }
#endif

/* SSH-2 Message Types (RFC 4253 / 4252 / 4254) */
#define SSH_MSG_DISCONNECT                1
#define SSH_MSG_IGNORE                    2
#define SSH_MSG_UNIMPLEMENTED             3
#define SSH_MSG_DEBUG                     4
#define SSH_MSG_SERVICE_REQUEST           5
#define SSH_MSG_SERVICE_ACCEPT            6
#define SSH_MSG_EXT_INFO                  7
#define SSH_MSG_KEXINIT                  20
#define SSH_MSG_NEWKEYS                  21
#define SSH_MSG_KEX_ECDH_INIT            30
#define SSH_MSG_KEX_ECDH_REPLY           31
#define SSH_MSG_USERAUTH_REQUEST         50
#define SSH_MSG_USERAUTH_FAILURE         51
#define SSH_MSG_USERAUTH_SUCCESS         52
#define SSH_MSG_USERAUTH_BANNER          53
#define SSH_MSG_USERAUTH_INFO_REQUEST    60
#define SSH_MSG_USERAUTH_INFO_RESPONSE   61
#define SSH_MSG_GLOBAL_REQUEST           80
#define SSH_MSG_REQUEST_SUCCESS          81
#define SSH_MSG_REQUEST_FAILURE          82
#define SSH_MSG_CHANNEL_OPEN             90
#define SSH_MSG_CHANNEL_OPEN_CONFIRM     91
#define SSH_MSG_CHANNEL_OPEN_FAILURE     92
#define SSH_MSG_CHANNEL_WINDOW_ADJUST    93
#define SSH_MSG_CHANNEL_DATA             94
#define SSH_MSG_CHANNEL_EXTENDED_DATA    95
#define SSH_MSG_CHANNEL_EOF              96
#define SSH_MSG_CHANNEL_CLOSE            97
#define SSH_MSG_CHANNEL_REQUEST          98
#define SSH_MSG_CHANNEL_SUCCESS          99
#define SSH_MSG_CHANNEL_FAILURE         100

#define SSH_CLIENT_BANNER         "SSH-2.0-JC_ESP32P4_SSH_1.0"
#define SSH_MAX_PACKET_SIZE       35000
#define SSH_LOCAL_WINDOW_INIT     (256 * 1024)
#define SSH_LOCAL_MAX_PACKET      16384
#define SSH_TX_QUEUE_CAP          4096

/* ============================================================================
 * Pure-C RFC 7748 X25519 Scalar Multiplication (constant-time Montgomery ladder)
 * ============================================================================ */
typedef int64_t gf25519[16];

static void gf_car(gf25519 o)
{
    for (int i = 0; i < 16; i++) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}

static void gf_sel(gf25519 p, gf25519 q, int b)
{
    int64_t c = ~(b - 1);
    for (int i = 0; i < 16; i++) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void gf_unpack(gf25519 o, const uint8_t n[32])
{
    for (int i = 0; i < 16; i++) {
        o[i] = (int64_t)n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    }
    o[15] &= 0x7fff;
}

static void gf_pack(uint8_t o[32], const gf25519 n)
{
    gf25519 m, t;
    for (int i = 0; i < 16; i++) t[i] = n[i];
    gf_car(t);
    gf_car(t);
    gf_car(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        gf_sel(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i]     = (uint8_t)(t[i] & 0xff);
        o[2 * i + 1] = (uint8_t)(t[i] >> 8);
    }
}

static void gf_add(gf25519 o, const gf25519 a, const gf25519 b)
{
    for (int i = 0; i < 16; i++) o[i] = a[i] + b[i];
}

static void gf_sub(gf25519 o, const gf25519 a, const gf25519 b)
{
    for (int i = 0; i < 16; i++) o[i] = a[i] - b[i];
}

static void gf_mul(gf25519 o, const gf25519 a, const gf25519 b)
{
    int64_t t[31];
    for (int i = 0; i < 31; i++) t[i] = 0;
    for (int i = 0; i < 16; i++) {
        for (int j = 0; j < 16; j++) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (int i = 0; i < 15; i++) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++) o[i] = t[i];
    gf_car(o);
    gf_car(o);
}

static void gf_sqr(gf25519 o, const gf25519 a)
{
    gf_mul(o, a, a);
}

static void gf_inv(gf25519 o, const gf25519 i)
{
    gf25519 c;
    for (int a = 0; a < 16; a++) c[a] = i[a];
    for (int a = 253; a >= 0; a--) {
        gf_sqr(c, c);
        if (a != 2 && a != 4) gf_mul(c, c, i);
    }
    for (int a = 0; a < 16; a++) o[a] = c[a];
}

static void x25519_scalarmult(uint8_t q[32], const uint8_t n[32], const uint8_t p[32])
{
    static const gf25519 k_121665 = {0xdb41, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t z[32];
    memcpy(z, n, 32);
    z[31] = (uint8_t)((z[31] & 127) | 64);
    z[0] &= 248;

    gf25519 x, a, b, c, d, e, f;
    gf_unpack(x, p);
    for (int i = 0; i < 16; i++) {
        b[i] = x[i];
        d[i] = a[i] = c[i] = 0;
    }
    a[0] = d[0] = 1;

    for (int i = 254; i >= 0; --i) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        gf_sel(a, b, r);
        gf_sel(c, d, r);
        gf_add(e, a, c);
        gf_sub(a, a, c);
        gf_add(c, b, d);
        gf_sub(b, b, d);
        gf_sqr(d, e);
        gf_sqr(f, a);
        gf_mul(a, c, a);
        gf_mul(c, b, e);
        gf_add(e, a, c);
        gf_sub(a, a, c);
        gf_sqr(b, a);
        gf_sub(c, d, f);
        gf_mul(a, c, k_121665);
        gf_add(a, a, d);
        gf_mul(c, c, a);
        gf_mul(a, d, f);
        gf_mul(d, b, x);
        gf_sqr(b, e);
        gf_sel(a, b, r);
        gf_sel(c, d, r);
    }
    gf_inv(c, c);
    gf_mul(a, a, c);
    gf_pack(q, a);
}

static void x25519_scalarmult_base(uint8_t q[32], const uint8_t n[32])
{
    static const uint8_t k_base[32] = {9};
    x25519_scalarmult(q, n, k_base);
}

/* ============================================================================
 * Crypto Abstraction (mbedTLS on ESP-IDF / OpenSSL in Host Test)
 * ============================================================================ */
typedef struct {
#ifdef SSH_CLIENT_HOST_TEST
    AES_KEY aes;
    uint8_t iv[16];
    uint8_t ecount[16];
    unsigned int num;
#else
    mbedtls_aes_context aes;
    uint8_t iv[16];
    uint8_t stream_block[16];
    size_t nc_off;
#endif
    uint8_t mac_key[32];
    bool active;
} ssh_cipher_state_t;

static void ssh_cipher_init(ssh_cipher_state_t *st, const uint8_t *key, size_t key_len,
                            const uint8_t iv[16], const uint8_t mac_key[32])
{
    memset(st, 0, sizeof(*st));
    memcpy(st->iv, iv, 16);
    memcpy(st->mac_key, mac_key, 32);
#ifdef SSH_CLIENT_HOST_TEST
    AES_set_encrypt_key(key, (int)(key_len * 8), &st->aes);
    st->num = 0;
#else
    mbedtls_aes_init(&st->aes);
    mbedtls_aes_setkey_enc(&st->aes, key, (unsigned int)(key_len * 8));
    st->nc_off = 0;
#endif
    st->active = true;
}

static void ssh_cipher_free(ssh_cipher_state_t *st)
{
    if (!st) return;
#ifndef SSH_CLIENT_HOST_TEST
    if (st->active) {
        mbedtls_aes_free(&st->aes);
    }
#endif
    memset(st, 0, sizeof(*st));
}

static void ssh_cipher_ctr(ssh_cipher_state_t *st, const uint8_t *in, uint8_t *out, size_t len)
{
#ifdef SSH_CLIENT_HOST_TEST
    /* OpenSSL manual big-endian 128-bit CTR matching RFC 4344 */
    for (size_t i = 0; i < len; i++) {
        if (st->num == 0) {
            AES_encrypt(st->iv, st->ecount, &st->aes);
            for (int c = 15; c >= 0; c--) {
                if (++st->iv[c] != 0) break;
            }
        }
        out[i] = in[i] ^ st->ecount[st->num];
        st->num = (st->num + 1) & 15;
    }
#else
    mbedtls_aes_crypt_ctr(&st->aes, len, &st->nc_off, st->iv, st->stream_block, in, out);
#endif
}

static void ssh_hmac_sha256_pkt(const uint8_t key[32], uint32_t seq,
                                const uint8_t *pkt, size_t pkt_len, uint8_t out[32])
{
    uint8_t seq_be[4] = {
        (uint8_t)(seq >> 24), (uint8_t)(seq >> 16),
        (uint8_t)(seq >> 8),  (uint8_t)(seq & 0xff)
    };
#ifdef SSH_CLIENT_HOST_TEST
    HMAC_CTX *ctx = HMAC_CTX_new();
    unsigned int out_len = 32;
    HMAC_Init_ex(ctx, key, 32, EVP_sha256(), NULL);
    HMAC_Update(ctx, seq_be, 4);
    HMAC_Update(ctx, pkt, pkt_len);
    HMAC_Final(ctx, out, &out_len);
    HMAC_CTX_free(ctx);
#else
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
    mbedtls_md_hmac_starts(&ctx, key, 32);
    mbedtls_md_hmac_update(&ctx, seq_be, 4);
    mbedtls_md_hmac_update(&ctx, pkt, pkt_len);
    mbedtls_md_hmac_finish(&ctx, out);
    mbedtls_md_free(&ctx);
#endif
}

typedef struct {
#ifdef SSH_CLIENT_HOST_TEST
    SHA256_CTX ctx;
#else
    mbedtls_sha256_context ctx;
#endif
} ssh_sha256_t;

static void ssh_sha256_start(ssh_sha256_t *s)
{
#ifdef SSH_CLIENT_HOST_TEST
    SHA256_Init(&s->ctx);
#else
    mbedtls_sha256_init(&s->ctx);
    mbedtls_sha256_starts(&s->ctx, 0);
#endif
}

static void ssh_sha256_update(ssh_sha256_t *s, const void *data, size_t len)
{
#ifdef SSH_CLIENT_HOST_TEST
    SHA256_Update(&s->ctx, data, len);
#else
    mbedtls_sha256_update(&s->ctx, (const unsigned char *)data, len);
#endif
}

static void ssh_sha256_finish(ssh_sha256_t *s, uint8_t out[32])
{
#ifdef SSH_CLIENT_HOST_TEST
    SHA256_Final(out, &s->ctx);
#else
    mbedtls_sha256_finish(&s->ctx, out);
    mbedtls_sha256_free(&s->ctx);
#endif
}

/* ============================================================================
 * Wire Encoding / Decoding Helpers
 * ============================================================================ */
static uint32_t rd_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xff);
}

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool err;
} ssh_buf_t;

static void buf_init(ssh_buf_t *b, uint8_t *mem, size_t cap)
{
    b->buf = mem;
    b->cap = cap;
    b->len = 0;
    b->err = false;
}

static void buf_put_u8(ssh_buf_t *b, uint8_t v)
{
    if (b->err || b->len + 1 > b->cap) { b->err = true; return; }
    b->buf[b->len++] = v;
}

static void buf_put_u32(ssh_buf_t *b, uint32_t v)
{
    if (b->err || b->len + 4 > b->cap) { b->err = true; return; }
    wr_u32(b->buf + b->len, v);
    b->len += 4;
}

static void buf_put_raw(ssh_buf_t *b, const void *data, size_t len)
{
    if (b->err || b->len + len > b->cap) { b->err = true; return; }
    if (len > 0) memcpy(b->buf + b->len, data, len);
    b->len += len;
}

static void buf_put_str(ssh_buf_t *b, const void *data, size_t len)
{
    buf_put_u32(b, (uint32_t)len);
    buf_put_raw(b, data, len);
}

static void buf_put_cstr(ssh_buf_t *b, const char *s)
{
    buf_put_str(b, s, s ? strlen(s) : 0);
}

static void buf_put_mpint_be(ssh_buf_t *b, const uint8_t *num, size_t len)
{
    while (len > 0 && *num == 0) {
        num++;
        len--;
    }
    if (len == 0) {
        buf_put_u32(b, 0);
        return;
    }
    bool need_pad = (num[0] & 0x80) != 0;
    buf_put_u32(b, (uint32_t)(len + (need_pad ? 1 : 0)));
    if (need_pad) buf_put_u8(b, 0);
    buf_put_raw(b, num, len);
}

static bool rd_str(const uint8_t *buf, size_t len, size_t *off,
                   const uint8_t **out_ptr, size_t *out_len)
{
    if (*off + 4 > len) return false;
    uint32_t slen = rd_u32(buf + *off);
    *off += 4;
    if (*off + slen > len) return false;
    if (out_ptr) *out_ptr = buf + *off;
    if (out_len) *out_len = slen;
    *off += slen;
    return true;
}

static bool namelist_contains(const uint8_t *list, size_t list_len, const char *target)
{
    size_t tlen = strlen(target);
    size_t i = 0;
    while (i <= list_len) {
        size_t start = i;
        while (i < list_len && list[i] != ',') i++;
        if (i - start == tlen && memcmp(list + start, target, tlen) == 0) {
            return true;
        }
        i++;
    }
    return false;
}

static void sha256_put_str(ssh_sha256_t *h, const void *data, size_t len)
{
    uint8_t lbuf[4];
    wr_u32(lbuf, (uint32_t)len);
    ssh_sha256_update(h, lbuf, 4);
    if (len > 0) ssh_sha256_update(h, data, len);
}

/* ============================================================================
 * SSH Client Session & Global State
 * ============================================================================ */
typedef struct {
    int sock;
    ssh_connect_cfg_t cfg;
    uint32_t seq_tx;
    uint32_t seq_rx;
    ssh_cipher_state_t c2s;
    ssh_cipher_state_t s2c;
    size_t key_len_c2s;
    size_t key_len_s2c;
    uint8_t session_id[32];
    bool has_session_id;
    char server_banner[80];

    uint32_t local_chan;
    uint32_t remote_chan;
    uint32_t local_window;
    uint32_t remote_window;
    uint32_t remote_max_pkt;
    uint32_t consumed_since_adj;
    bool channel_open;

    uint8_t *rx_buf;   /* SSH_MAX_PACKET_SIZE + 64 */
    uint8_t *tx_buf;   /* SSH_MAX_PACKET_SIZE + 64 */
    uint8_t *pay_buf;  /* SSH_MAX_PACKET_SIZE */
} ssh_sess_t;

static bool s_inited = false;
static volatile bool s_stop_req = false;
static volatile bool s_running = false;
static ssh_status_t s_status;
static ssh_connect_cfg_t s_pending_cfg;
static ssh_rx_cb_t s_rx_cb = NULL;
static ssh_state_cb_t s_state_cb = NULL;
static void *s_cb_ctx = NULL;

/* Outbound byte ring + pending resize protected by mutex */
static uint8_t s_tx_ring[SSH_TX_QUEUE_CAP];
static size_t s_tx_head = 0;
static size_t s_tx_tail = 0;
static bool s_resize_pending = false;
static uint16_t s_resize_cols = 56;
static uint16_t s_resize_rows = 24;

#ifdef SSH_CLIENT_HOST_TEST
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t s_thread;
static void lock_state(void)   { pthread_mutex_lock(&s_lock); }
static void unlock_state(void) { pthread_mutex_unlock(&s_lock); }
#else
static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t s_task = NULL;
static void lock_state(void)   { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock_state(void) { if (s_lock) xSemaphoreGive(s_lock); }
#endif

static void set_state(ssh_state_t st, const char *msg)
{
    ssh_state_cb_t cb;
    void *ctx;
    char msg_copy[128];
    lock_state();
    s_status.state = st;
    if (msg) {
        snprintf(s_status.status_msg, sizeof(s_status.status_msg), "%s", msg);
    }
    snprintf(msg_copy, sizeof(msg_copy), "%s", s_status.status_msg);
    cb = s_state_cb;
    ctx = s_cb_ctx;
    unlock_state();
    if (cb) {
        cb(st, msg_copy, ctx);
    }
}

/* ============================================================================
 * Socket I/O Helpers
 * ============================================================================ */
static int sock_send_all(int fd, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len && !s_stop_req) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct timeval tv = {.tv_sec = 0, .tv_usec = 100000};
            select(fd + 1, NULL, &wfds, NULL, &tv);
        } else {
            return -1;
        }
    }
    return (sent == len) ? 0 : -1;
}

static int sock_recv_exact(int fd, uint8_t *buf, size_t len, int timeout_ms)
{
    size_t got = 0;
    int waited = 0;
    while (got < len && !s_stop_req) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        int slice = 100;
        if (timeout_ms >= 0) {
            int rem = timeout_ms - waited;
            if (rem <= 0) return -2; /* timeout */
            if (rem < slice) slice = rem;
        }
        struct timeval tv = {.tv_sec = slice / 1000, .tv_usec = (slice % 1000) * 1000};
        int r = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (r == 0) {
            if (timeout_ms >= 0) waited += slice;
            continue;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n > 0) {
            got += (size_t)n;
        } else if (n == 0) {
            return -1; /* EOF */
        } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
            return -1;
        }
    }
    return (got == len) ? 0 : -1;
}

static int tcp_connect_host(const char *host, uint16_t port)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[12];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);

    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }

    if (rc != 0) {
        int waited = 0;
        while (waited < 8000 && !s_stop_req) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct timeval tv = {.tv_sec = 0, .tv_usec = 100000};
            int sr = select(fd + 1, NULL, &wfds, NULL, &tv);
            if (sr > 0) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    rc = 0;
                }
                break;
            }
            if (sr < 0 && errno != EINTR) break;
            waited += 100;
        }
        if (rc != 0) {
            close(fd);
            return -1;
        }
    }

    if (flags >= 0) fcntl(fd, F_SETFL, flags);
    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    return fd;
}

/* ============================================================================
 * SSH Binary Packet Layer (RFC 4253 §6)
 * ============================================================================ */
static int ssh_send_packet(ssh_sess_t *s, const uint8_t *payload, size_t payload_len)
{
    if (payload_len > SSH_MAX_PACKET_SIZE - 64) return -1;

    size_t block_sz = s->c2s.active ? 16 : 8;
    size_t rem = (4 + 1 + payload_len) % block_sz;
    size_t pad_len = block_sz - rem;
    if (pad_len < 4) pad_len += block_sz;

    uint32_t pkt_len = (uint32_t)(1 + payload_len + pad_len);
    size_t plain_len = 4 + (size_t)pkt_len;

    wr_u32(s->tx_buf, pkt_len);
    s->tx_buf[4] = (uint8_t)pad_len;
    if (payload_len > 0) memcpy(s->tx_buf + 5, payload, payload_len);
    ssh_fill_random(s->tx_buf + 5 + payload_len, pad_len);

    size_t wire_len = plain_len;
    if (s->c2s.active) {
        uint8_t mac[32];
        ssh_hmac_sha256_pkt(s->c2s.mac_key, s->seq_tx, s->tx_buf, plain_len, mac);
        ssh_cipher_ctr(&s->c2s, s->tx_buf, s->tx_buf, plain_len);
        memcpy(s->tx_buf + plain_len, mac, 32);
        wire_len += 32;
    }

    s->seq_tx++;
    if (sock_send_all(s->sock, s->tx_buf, wire_len) != 0) {
        return -1;
    }
    lock_state();
    s_status.tx_bytes += (uint32_t)payload_len;
    unlock_state();
    return 0;
}

/* Returns: 1 = packet received, 0 = timeout, -1 = error/EOF */
static int ssh_recv_packet(ssh_sess_t *s, uint8_t *out_payload, size_t max_payload,
                           size_t *out_len, int timeout_ms)
{
    size_t block_sz = s->s2c.active ? 16 : 8;
    int r = sock_recv_exact(s->sock, s->rx_buf, block_sz, timeout_ms);
    if (r == -2) return 0;
    if (r != 0) return -1;

    if (s->s2c.active) {
        ssh_cipher_ctr(&s->s2c, s->rx_buf, s->rx_buf, block_sz);
    }

    uint32_t pkt_len = rd_u32(s->rx_buf);
    if (pkt_len < 2 || pkt_len > SSH_MAX_PACKET_SIZE || (4 + pkt_len) < block_sz) {
        SSH_LOGE("Invalid SSH packet length: %u", (unsigned)pkt_len);
        return -1;
    }

    size_t total_plain = 4 + (size_t)pkt_len;
    size_t remaining = total_plain - block_sz;
    if (remaining > 0) {
        if (sock_recv_exact(s->sock, s->rx_buf + block_sz, remaining, 10000) != 0) {
            return -1;
        }
        if (s->s2c.active) {
            ssh_cipher_ctr(&s->s2c, s->rx_buf + block_sz, s->rx_buf + block_sz, remaining);
        }
    }

    if (s->s2c.active) {
        uint8_t wire_mac[32], calc_mac[32];
        if (sock_recv_exact(s->sock, wire_mac, 32, 10000) != 0) {
            return -1;
        }
        ssh_hmac_sha256_pkt(s->s2c.mac_key, s->seq_rx, s->rx_buf, total_plain, calc_mac);
        uint8_t diff = 0;
        for (int i = 0; i < 32; i++) diff |= (uint8_t)(wire_mac[i] ^ calc_mac[i]);
        if (diff != 0) {
            SSH_LOGE("SSH MAC verification failed (seq=%u)", (unsigned)s->seq_rx);
            return -1;
        }
    }

    s->seq_rx++;

    uint8_t pad_len = s->rx_buf[4];
    if ((size_t)pad_len + 1 > (size_t)pkt_len) {
        SSH_LOGE("Invalid SSH padding length %u", (unsigned)pad_len);
        return -1;
    }
    size_t plen = (size_t)pkt_len - 1 - (size_t)pad_len;
    if (plen > max_payload) {
        SSH_LOGE("SSH payload too large (%u > %u)", (unsigned)plen, (unsigned)max_payload);
        return -1;
    }
    if (plen > 0) memcpy(out_payload, s->rx_buf + 5, plen);
    *out_len = plen;
    return 1;
}

/* Receive next non-transport-noise packet (skips IGNORE / DEBUG / EXT_INFO / GLOBAL_REQUEST). */
static int ssh_recv_useful(ssh_sess_t *s, uint8_t *pay, size_t max_pay,
                           size_t *out_len, int timeout_ms)
{
    for (;;) {
        int r = ssh_recv_packet(s, pay, max_pay, out_len, timeout_ms);
        if (r <= 0) return r;
        if (*out_len == 0) continue;

        uint8_t type = pay[0];
        if (type == SSH_MSG_IGNORE || type == SSH_MSG_DEBUG || type == SSH_MSG_EXT_INFO) {
            continue;
        }
        if (type == SSH_MSG_GLOBAL_REQUEST) {
            size_t off = 1;
            const uint8_t *rname = NULL;
            size_t rlen = 0;
            if (rd_str(pay, *out_len, &off, &rname, &rlen) && off < *out_len && pay[off] != 0) {
                uint8_t fail = SSH_MSG_REQUEST_FAILURE;
                (void)ssh_send_packet(s, &fail, 1);
            }
            continue;
        }
        if (type == SSH_MSG_DISCONNECT) {
            SSH_LOGW("Server sent SSH_MSG_DISCONNECT");
            return -1;
        }
        return 1;
    }
}

/* ============================================================================
 * Handshake: Banner + Curve25519 KEX + Key Derivation
 * ============================================================================ */
static int ssh_exchange_banners(ssh_sess_t *s)
{
    char client_line[64];
    int n = snprintf(client_line, sizeof(client_line), "%s\r\n", SSH_CLIENT_BANNER);
    if (sock_send_all(s->sock, (const uint8_t *)client_line, (size_t)n) != 0) {
        return -1;
    }

    /* Read lines until one starts with "SSH-" (RFC 4253 §4.2) */
    char line[256];
    for (int tries = 0; tries < 32; tries++) {
        size_t pos = 0;
        while (pos < sizeof(line) - 1) {
            uint8_t ch = 0;
            if (sock_recv_exact(s->sock, &ch, 1, 8000) != 0) return -1;
            if (ch == '\n') break;
            if (ch != '\r') line[pos++] = (char)ch;
        }
        line[pos] = '\0';
        if (strncmp(line, "SSH-2.0-", 8) == 0 || strncmp(line, "SSH-1.99-", 9) == 0) {
            snprintf(s->server_banner, sizeof(s->server_banner), "%.79s", line);
            lock_state();
            snprintf(s_status.server_banner, sizeof(s_status.server_banner), "%.79s", line);
            unlock_state();
            SSH_LOGI("Server banner: %s", s->server_banner);
            return 0;
        }
    }
    return -1;
}

static void derive_key(const uint8_t *k_mpint, size_t k_mpint_len,
                       const uint8_t h[32], char letter,
                       const uint8_t session_id[32],
                       uint8_t *out, size_t out_len)
{
    uint8_t k1[32];
    ssh_sha256_t sh;
    ssh_sha256_start(&sh);
    ssh_sha256_update(&sh, k_mpint, k_mpint_len);
    ssh_sha256_update(&sh, h, 32);
    ssh_sha256_update(&sh, &letter, 1);
    ssh_sha256_update(&sh, session_id, 32);
    ssh_sha256_finish(&sh, k1);

    size_t copy = out_len < 32 ? out_len : 32;
    memcpy(out, k1, copy);
    if (out_len > 32) {
        uint8_t k2[32];
        ssh_sha256_start(&sh);
        ssh_sha256_update(&sh, k_mpint, k_mpint_len);
        ssh_sha256_update(&sh, h, 32);
        ssh_sha256_update(&sh, k1, 32);
        ssh_sha256_finish(&sh, k2);
        memcpy(out + 32, k2, out_len - 32);
    }
}

static int ssh_do_kex(ssh_sess_t *s, const uint8_t *pre_server_kex, size_t pre_server_kex_len)
{
    uint8_t ic_buf[512];
    ssh_buf_t ic;
    buf_init(&ic, ic_buf, sizeof(ic_buf));
    buf_put_u8(&ic, SSH_MSG_KEXINIT);
    uint8_t cookie[16];
    ssh_fill_random(cookie, sizeof(cookie));
    buf_put_raw(&ic, cookie, sizeof(cookie));
    buf_put_cstr(&ic, "curve25519-sha256,curve25519-sha256@libssh.org");
    buf_put_cstr(&ic, "ssh-ed25519,ecdsa-sha2-nistp256,rsa-sha2-512,rsa-sha2-256,ssh-rsa");
    buf_put_cstr(&ic, "aes128-ctr,aes256-ctr");
    buf_put_cstr(&ic, "aes128-ctr,aes256-ctr");
    buf_put_cstr(&ic, "hmac-sha2-256");
    buf_put_cstr(&ic, "hmac-sha2-256");
    buf_put_cstr(&ic, "none");
    buf_put_cstr(&ic, "none");
    buf_put_cstr(&ic, "");
    buf_put_cstr(&ic, "");
    buf_put_u8(&ic, 0);  /* first_kex_packet_follows = FALSE */
    buf_put_u32(&ic, 0); /* reserved */
    if (ic.err) return -1;

    if (ssh_send_packet(s, ic.buf, ic.len) != 0) return -1;

    /* Receive server SSH_MSG_KEXINIT (or use already-received rekey KEXINIT) */
    uint8_t *is_buf = (uint8_t *)ssh_alloc_psram(4096);
    if (!is_buf) return -1;
    size_t is_len = 0;

    if (pre_server_kex && pre_server_kex_len > 0) {
        if (pre_server_kex_len > 4096) { free(is_buf); return -1; }
        memcpy(is_buf, pre_server_kex, pre_server_kex_len);
        is_len = pre_server_kex_len;
    } else {
        if (ssh_recv_useful(s, is_buf, 4096, &is_len, 10000) != 1 ||
            is_len < 17 || is_buf[0] != SSH_MSG_KEXINIT) {
            free(is_buf);
            return -1;
        }
    }

    /* Parse server's algorithm lists */
    size_t off = 1 + 16;
    const uint8_t *lists[10];
    size_t list_lens[10];
    for (int i = 0; i < 10; i++) {
        if (!rd_str(is_buf, is_len, &off, &lists[i], &list_lens[i])) {
            free(is_buf);
            return -1;
        }
    }
    bool srv_first_follows = (off < is_len && is_buf[off] != 0);

    bool has_c25519 = namelist_contains(lists[0], list_lens[0], "curve25519-sha256") ||
                      namelist_contains(lists[0], list_lens[0], "curve25519-sha256@libssh.org");
    if (!has_c25519) {
        SSH_LOGE("Server does not support curve25519-sha256");
        free(is_buf);
        return -1;
    }

    if (namelist_contains(lists[2], list_lens[2], "aes128-ctr")) {
        s->key_len_c2s = 16;
    } else if (namelist_contains(lists[2], list_lens[2], "aes256-ctr")) {
        s->key_len_c2s = 32;
    } else {
        SSH_LOGE("Server does not support aes128-ctr or aes256-ctr (c2s)");
        free(is_buf);
        return -1;
    }

    if (namelist_contains(lists[3], list_lens[3], "aes128-ctr")) {
        s->key_len_s2c = 16;
    } else if (namelist_contains(lists[3], list_lens[3], "aes256-ctr")) {
        s->key_len_s2c = 32;
    } else {
        SSH_LOGE("Server does not support aes128-ctr or aes256-ctr (s2c)");
        free(is_buf);
        return -1;
    }

    if (!namelist_contains(lists[4], list_lens[4], "hmac-sha2-256") ||
        !namelist_contains(lists[5], list_lens[5], "hmac-sha2-256")) {
        SSH_LOGE("Server does not support hmac-sha2-256");
        free(is_buf);
        return -1;
    }

    /* Generate client X25519 keypair and send SSH_MSG_KEX_ECDH_INIT */
    uint8_t priv_c[32], pub_c[32];
    ssh_fill_random(priv_c, sizeof(priv_c));
    x25519_scalarmult_base(pub_c, priv_c);

    uint8_t init_pkt[48];
    ssh_buf_t ib;
    buf_init(&ib, init_pkt, sizeof(init_pkt));
    buf_put_u8(&ib, SSH_MSG_KEX_ECDH_INIT);
    buf_put_str(&ib, pub_c, 32);
    if (ssh_send_packet(s, ib.buf, ib.len) != 0) {
        free(is_buf);
        return -1;
    }

    /* If server guessed wrong on first_kex_packet_follows, discard guessed packet */
    size_t rlen = 0;
    if (srv_first_follows) {
        if (ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 10000) != 1) {
            free(is_buf);
            return -1;
        }
        /* Only discard if it's NOT already the ECDH reply */
        if (rlen > 0 && s->pay_buf[0] != SSH_MSG_KEX_ECDH_REPLY) {
            if (ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 10000) != 1) {
                free(is_buf);
                return -1;
            }
        }
    } else {
        if (ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 10000) != 1) {
            free(is_buf);
            return -1;
        }
    }

    if (rlen < 10 || s->pay_buf[0] != SSH_MSG_KEX_ECDH_REPLY) {
        SSH_LOGE("Expected KEX_ECDH_REPLY (31), got %u", rlen > 0 ? (unsigned)s->pay_buf[0] : 0U);
        free(is_buf);
        return -1;
    }

    size_t roff = 1;
    const uint8_t *ks = NULL, *qs = NULL, *sig = NULL;
    size_t ks_len = 0, qs_len = 0, sig_len = 0;
    if (!rd_str(s->pay_buf, rlen, &roff, &ks, &ks_len) ||
        !rd_str(s->pay_buf, rlen, &roff, &qs, &qs_len) ||
        !rd_str(s->pay_buf, rlen, &roff, &sig, &sig_len) ||
        qs_len != 32) {
        SSH_LOGE("Malformed KEX_ECDH_REPLY");
        free(is_buf);
        return -1;
    }
    (void)sig;
    (void)sig_len;

    /* Compute short host key SHA-256 fingerprint for display */
    uint8_t fp_hash[32];
    ssh_sha256_t fph;
    ssh_sha256_start(&fph);
    ssh_sha256_update(&fph, ks, ks_len);
    ssh_sha256_finish(&fph, fp_hash);
    lock_state();
    snprintf(s_status.host_fp_short, sizeof(s_status.host_fp_short),
             "%02x:%02x:%02x:%02x:%02x:%02x",
             fp_hash[0], fp_hash[1], fp_hash[2], fp_hash[3], fp_hash[4], fp_hash[5]);
    unlock_state();

    /* Compute X25519 shared secret K (RFC 8731) */
    uint8_t shared_z[32];
    x25519_scalarmult(shared_z, priv_c, qs);
    memset(priv_c, 0, sizeof(priv_c));

    uint8_t or_check = 0;
    for (int i = 0; i < 32; i++) or_check |= shared_z[i];
    if (or_check == 0) {
        SSH_LOGE("All-zero X25519 shared secret");
        free(is_buf);
        return -1;
    }

    uint8_t k_mpint[40];
    ssh_buf_t kb;
    buf_init(&kb, k_mpint, sizeof(k_mpint));
    buf_put_mpint_be(&kb, shared_z, 32);
    memset(shared_z, 0, sizeof(shared_z));

    /* Compute exchange hash H = SHA256(V_C || V_S || I_C || I_S || K_S || Q_C || Q_S || K) */
    uint8_t h_val[32];
    ssh_sha256_t hh;
    ssh_sha256_start(&hh);
    sha256_put_str(&hh, SSH_CLIENT_BANNER, strlen(SSH_CLIENT_BANNER));
    sha256_put_str(&hh, s->server_banner, strlen(s->server_banner));
    sha256_put_str(&hh, ic.buf, ic.len);
    sha256_put_str(&hh, is_buf, is_len);
    sha256_put_str(&hh, ks, ks_len);
    sha256_put_str(&hh, pub_c, 32);
    sha256_put_str(&hh, qs, 32);
    ssh_sha256_update(&hh, kb.buf, kb.len);
    ssh_sha256_finish(&hh, h_val);
    free(is_buf);

    if (!s->has_session_id) {
        memcpy(s->session_id, h_val, 32);
        s->has_session_id = true;
    }

    /* Send SSH_MSG_NEWKEYS */
    uint8_t nk = SSH_MSG_NEWKEYS;
    if (ssh_send_packet(s, &nk, 1) != 0) return -1;

    /* Derive and activate c2s cipher immediately after sending NEWKEYS */
    uint8_t iv_c2s[16], iv_s2c[16], enc_c2s[32], enc_s2c[32], mac_c2s[32], mac_s2c[32];
    derive_key(kb.buf, kb.len, h_val, 'A', s->session_id, iv_c2s, 16);
    derive_key(kb.buf, kb.len, h_val, 'B', s->session_id, iv_s2c, 16);
    derive_key(kb.buf, kb.len, h_val, 'C', s->session_id, enc_c2s, s->key_len_c2s);
    derive_key(kb.buf, kb.len, h_val, 'D', s->session_id, enc_s2c, s->key_len_s2c);
    derive_key(kb.buf, kb.len, h_val, 'E', s->session_id, mac_c2s, 32);
    derive_key(kb.buf, kb.len, h_val, 'F', s->session_id, mac_s2c, 32);
    memset(k_mpint, 0, sizeof(k_mpint));

    ssh_cipher_free(&s->c2s);
    ssh_cipher_init(&s->c2s, enc_c2s, s->key_len_c2s, iv_c2s, mac_c2s);

    /* Wait for server SSH_MSG_NEWKEYS */
    if (ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 10000) != 1 ||
        rlen < 1 || s->pay_buf[0] != SSH_MSG_NEWKEYS) {
        SSH_LOGE("Did not receive SSH_MSG_NEWKEYS");
        return -1;
    }

    /* Activate s2c cipher immediately after receiving NEWKEYS */
    ssh_cipher_free(&s->s2c);
    ssh_cipher_init(&s->s2c, enc_s2c, s->key_len_s2c, iv_s2c, mac_s2c);

    SSH_LOGI("SSH-2 KEX complete (curve25519-sha256, aes%u-ctr, hmac-sha2-256)",
             (unsigned)(s->key_len_c2s * 8));
    return 0;
}

/* ============================================================================
 * Authentication (password + keyboard-interactive + none)
 * ============================================================================ */
static int ssh_authenticate(ssh_sess_t *s)
{
    uint8_t buf[256];
    ssh_buf_t b;
    buf_init(&b, buf, sizeof(buf));
    buf_put_u8(&b, SSH_MSG_SERVICE_REQUEST);
    buf_put_cstr(&b, "ssh-userauth");
    if (ssh_send_packet(s, b.buf, b.len) != 0) return -1;

    size_t rlen = 0;
    if (ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 10000) != 1 ||
        rlen < 1 || s->pay_buf[0] != SSH_MSG_SERVICE_ACCEPT) {
        SSH_LOGE("ssh-userauth service rejected");
        return -1;
    }

    /* 1. Try "password" (or "none" if empty password) */
    buf_init(&b, buf, sizeof(buf));
    buf_put_u8(&b, SSH_MSG_USERAUTH_REQUEST);
    buf_put_cstr(&b, s->cfg.username);
    buf_put_cstr(&b, "ssh-connection");
    if (s->cfg.password[0] != '\0') {
        buf_put_cstr(&b, "password");
        buf_put_u8(&b, 0);
        buf_put_cstr(&b, s->cfg.password);
    } else {
        buf_put_cstr(&b, "none");
    }
    if (ssh_send_packet(s, b.buf, b.len) != 0) return -1;

    bool tried_kbdi = false;
    for (int step = 0; step < 12; step++) {
        if (ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 10000) != 1 || rlen < 1) {
            return -1;
        }
        uint8_t t = s->pay_buf[0];
        if (t == SSH_MSG_USERAUTH_BANNER) {
            continue;
        }
        if (t == SSH_MSG_USERAUTH_SUCCESS) {
            SSH_LOGI("SSH userauth succeeded for '%s'", s->cfg.username);
            return 0;
        }
        if (t == SSH_MSG_USERAUTH_FAILURE) {
            size_t off = 1;
            const uint8_t *methods = NULL;
            size_t mlen = 0;
            (void)rd_str(s->pay_buf, rlen, &off, &methods, &mlen);
            if (!tried_kbdi && s->cfg.password[0] != '\0' && methods &&
                namelist_contains(methods, mlen, "keyboard-interactive")) {
                tried_kbdi = true;
                buf_init(&b, buf, sizeof(buf));
                buf_put_u8(&b, SSH_MSG_USERAUTH_REQUEST);
                buf_put_cstr(&b, s->cfg.username);
                buf_put_cstr(&b, "ssh-connection");
                buf_put_cstr(&b, "keyboard-interactive");
                buf_put_cstr(&b, "");
                buf_put_cstr(&b, "");
                if (ssh_send_packet(s, b.buf, b.len) != 0) return -1;
                continue;
            }
            SSH_LOGW("SSH authentication failed (methods: %.*s)",
                     (int)(mlen < 64 ? mlen : 64), methods ? (const char *)methods : "");
            return -2;
        }
        if (t == SSH_MSG_USERAUTH_INFO_REQUEST) {
            size_t off = 1;
            (void)rd_str(s->pay_buf, rlen, &off, NULL, NULL); /* name */
            (void)rd_str(s->pay_buf, rlen, &off, NULL, NULL); /* instruction */
            (void)rd_str(s->pay_buf, rlen, &off, NULL, NULL); /* language */
            uint32_t nprompts = (off + 4 <= rlen) ? rd_u32(s->pay_buf + off) : 0;
            buf_init(&b, buf, sizeof(buf));
            buf_put_u8(&b, SSH_MSG_USERAUTH_INFO_RESPONSE);
            buf_put_u32(&b, nprompts);
            for (uint32_t i = 0; i < nprompts && i < 4; i++) {
                buf_put_cstr(&b, s->cfg.password);
            }
            if (ssh_send_packet(s, b.buf, b.len) != 0) return -1;
            continue;
        }
        return -1;
    }
    return -2;
}

/* ============================================================================
 * Interactive PTY + Shell Channel Setup
 * ============================================================================ */
static int ssh_open_pty_shell(ssh_sess_t *s)
{
    uint8_t buf[256];
    ssh_buf_t b;

    /* 1. CHANNEL_OPEN "session" */
    s->local_chan = 0;
    s->local_window = SSH_LOCAL_WINDOW_INIT;
    s->consumed_since_adj = 0;

    buf_init(&b, buf, sizeof(buf));
    buf_put_u8(&b, SSH_MSG_CHANNEL_OPEN);
    buf_put_cstr(&b, "session");
    buf_put_u32(&b, s->local_chan);
    buf_put_u32(&b, s->local_window);
    buf_put_u32(&b, SSH_LOCAL_MAX_PACKET);
    if (ssh_send_packet(s, b.buf, b.len) != 0) return -1;

    size_t rlen = 0;
    if (ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 10000) != 1 ||
        rlen < 17 || s->pay_buf[0] != SSH_MSG_CHANNEL_OPEN_CONFIRM) {
        SSH_LOGE("CHANNEL_OPEN rejected");
        return -1;
    }

    s->remote_chan    = rd_u32(s->pay_buf + 5);
    s->remote_window  = rd_u32(s->pay_buf + 9);
    s->remote_max_pkt = rd_u32(s->pay_buf + 13);
    if (s->remote_max_pkt == 0 || s->remote_max_pkt > 16384) {
        s->remote_max_pkt = 16384;
    }
    s->channel_open = true;

    /* 2. CHANNEL_REQUEST "pty-req" */
    uint16_t cols = s->cfg.cols ? s->cfg.cols : 56;
    uint16_t rows = s->cfg.rows ? s->cfg.rows : 24;
    buf_init(&b, buf, sizeof(buf));
    buf_put_u8(&b, SSH_MSG_CHANNEL_REQUEST);
    buf_put_u32(&b, s->remote_chan);
    buf_put_cstr(&b, "pty-req");
    buf_put_u8(&b, 1); /* want_reply */
    buf_put_cstr(&b, "xterm");
    buf_put_u32(&b, cols);
    buf_put_u32(&b, rows);
    buf_put_u32(&b, 0);
    buf_put_u32(&b, 0);
    buf_put_cstr(&b, ""); /* default terminal modes */
    if (ssh_send_packet(s, b.buf, b.len) != 0) return -1;

    /* Wait for pty-req reply */
    for (int i = 0; i < 8; i++) {
        if (ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 8000) != 1) return -1;
        if (s->pay_buf[0] == SSH_MSG_CHANNEL_SUCCESS || s->pay_buf[0] == SSH_MSG_CHANNEL_FAILURE) {
            break;
        }
    }

    /* 3. CHANNEL_REQUEST "shell" */
    buf_init(&b, buf, sizeof(buf));
    buf_put_u8(&b, SSH_MSG_CHANNEL_REQUEST);
    buf_put_u32(&b, s->remote_chan);
    buf_put_cstr(&b, "shell");
    buf_put_u8(&b, 1); /* want_reply */
    if (ssh_send_packet(s, b.buf, b.len) != 0) return -1;

    for (int i = 0; i < 8; i++) {
        if (ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 8000) != 1) return -1;
        if (s->pay_buf[0] == SSH_MSG_CHANNEL_SUCCESS) {
            return 0;
        }
        if (s->pay_buf[0] == SSH_MSG_CHANNEL_FAILURE) {
            SSH_LOGE("Remote server rejected shell request");
            return -1;
        }
        if (s->pay_buf[0] == SSH_MSG_CHANNEL_DATA && rlen >= 9) {
            /* Some servers emit MOTD before CHANNEL_SUCCESS */
            size_t off = 5;
            const uint8_t *d = NULL;
            size_t dlen = 0;
            if (rd_str(s->pay_buf, rlen, &off, &d, &dlen) && dlen > 0 && s_rx_cb) {
                s_rx_cb(d, dlen, s_cb_ctx);
            }
        }
    }
    return 0;
}

static int ssh_send_window_adjust(ssh_sess_t *s, uint32_t add_bytes)
{
    uint8_t buf[16];
    ssh_buf_t b;
    buf_init(&b, buf, sizeof(buf));
    buf_put_u8(&b, SSH_MSG_CHANNEL_WINDOW_ADJUST);
    buf_put_u32(&b, s->remote_chan);
    buf_put_u32(&b, add_bytes);
    return ssh_send_packet(s, b.buf, b.len);
}

static int ssh_send_pty_resize(ssh_sess_t *s, uint16_t cols, uint16_t rows)
{
    uint8_t buf[64];
    ssh_buf_t b;
    buf_init(&b, buf, sizeof(buf));
    buf_put_u8(&b, SSH_MSG_CHANNEL_REQUEST);
    buf_put_u32(&b, s->remote_chan);
    buf_put_cstr(&b, "window-change");
    buf_put_u8(&b, 0); /* want_reply = false */
    buf_put_u32(&b, cols);
    buf_put_u32(&b, rows);
    buf_put_u32(&b, 0);
    buf_put_u32(&b, 0);
    return ssh_send_packet(s, b.buf, b.len);
}

static int ssh_flush_tx_queue(ssh_sess_t *s)
{
    bool do_resize = false;
    uint16_t rcols = 0, rrows = 0;
    uint8_t chunk[512];
    size_t n = 0;

    lock_state();
    if (s_resize_pending) {
        do_resize = true;
        rcols = s_resize_cols;
        rrows = s_resize_rows;
        s_resize_pending = false;
    }
    while (n < sizeof(chunk) && s_tx_tail != s_tx_head) {
        chunk[n++] = s_tx_ring[s_tx_tail];
        s_tx_tail = (s_tx_tail + 1) % SSH_TX_QUEUE_CAP;
    }
    unlock_state();

    if (do_resize) {
        if (ssh_send_pty_resize(s, rcols, rrows) != 0) return -1;
    }

    if (n > 0) {
        uint8_t pkt[512 + 16];
        ssh_buf_t b;
        buf_init(&b, pkt, sizeof(pkt));
        buf_put_u8(&b, SSH_MSG_CHANNEL_DATA);
        buf_put_u32(&b, s->remote_chan);
        buf_put_str(&b, chunk, n);
        if (ssh_send_packet(s, b.buf, b.len) != 0) return -1;
        if (s->remote_window >= n) s->remote_window -= (uint32_t)n;
    }
    return 0;
}

/* ============================================================================
 * Main SSH Worker Task
 * ============================================================================ */
static void ssh_worker_body(void)
{
    ssh_sess_t *s = (ssh_sess_t *)ssh_alloc_psram(sizeof(ssh_sess_t));
    if (!s) {
        set_state(SSH_STATE_ERROR, "Out of memory");
        s_running = false;
        return;
    }
    s->sock = -1;
    s->rx_buf  = (uint8_t *)ssh_alloc_psram(SSH_MAX_PACKET_SIZE + 64);
    s->tx_buf  = (uint8_t *)ssh_alloc_psram(SSH_MAX_PACKET_SIZE + 64);
    s->pay_buf = (uint8_t *)ssh_alloc_psram(SSH_MAX_PACKET_SIZE);
    if (!s->rx_buf || !s->tx_buf || !s->pay_buf) {
        set_state(SSH_STATE_ERROR, "PSRAM buffer alloc failed");
        goto cleanup;
    }

    lock_state();
    s->cfg = s_pending_cfg;
    s_tx_head = s_tx_tail = 0;
    s_resize_pending = false;
    snprintf(s_status.host, sizeof(s_status.host), "%s", s->cfg.host);
    s_status.port = s->cfg.port;
    snprintf(s_status.username, sizeof(s_status.username), "%s", s->cfg.username);
    s_status.server_banner[0] = '\0';
    s_status.host_fp_short[0] = '\0';
    s_status.rx_bytes = 0;
    s_status.tx_bytes = 0;
    unlock_state();

    char msg[160];
    snprintf(msg, sizeof(msg), "Connecting to %.56s:%u...", s->cfg.host, (unsigned)s->cfg.port);
    set_state(SSH_STATE_CONNECTING, msg);

    s->sock = tcp_connect_host(s->cfg.host, s->cfg.port);
    if (s->sock < 0) {
        snprintf(msg, sizeof(msg), "TCP connect failed (%.56s:%u)", s->cfg.host, (unsigned)s->cfg.port);
        set_state(SSH_STATE_ERROR, msg);
        goto cleanup;
    }

    set_state(SSH_STATE_HANDSHAKE, "SSH-2 Curve25519 handshake...");
    if (ssh_exchange_banners(s) != 0) {
        set_state(SSH_STATE_ERROR, "SSH banner exchange failed");
        goto cleanup;
    }
    if (ssh_do_kex(s, NULL, 0) != 0) {
        set_state(SSH_STATE_ERROR, "SSH key exchange failed");
        goto cleanup;
    }

    snprintf(msg, sizeof(msg), "Authenticating as %.40s...", s->cfg.username);
    set_state(SSH_STATE_AUTH, msg);
    int auth_rc = ssh_authenticate(s);
    if (auth_rc == -2) {
        set_state(SSH_STATE_ERROR, "Auth failed (check user/password)");
        goto cleanup;
    } else if (auth_rc != 0) {
        set_state(SSH_STATE_ERROR, "Auth protocol error");
        goto cleanup;
    }

    if (ssh_open_pty_shell(s) != 0) {
        set_state(SSH_STATE_ERROR, "Failed to open remote PTY shell");
        goto cleanup;
    }

    snprintf(msg, sizeof(msg), "Connected: %.32s@%.48s:%u", s->cfg.username, s->cfg.host, (unsigned)s->cfg.port);
    set_state(SSH_STATE_CONNECTED, msg);

    /* Main duplex I/O loop */
    while (!s_stop_req) {
        if (ssh_flush_tx_queue(s) != 0) {
            set_state(SSH_STATE_ERROR, "SSH write failed");
            break;
        }

        size_t rlen = 0;
        int r = ssh_recv_useful(s, s->pay_buf, SSH_MAX_PACKET_SIZE, &rlen, 25);
        if (r == 0) {
            continue; /* poll timeout -> check TX queue */
        }
        if (r < 0) {
            if (!s_stop_req) {
                set_state(SSH_STATE_DISCONNECTED, "Remote host closed connection");
            }
            break;
        }
        if (rlen == 0) continue;

        uint8_t type = s->pay_buf[0];
        if (type == SSH_MSG_CHANNEL_DATA && rlen >= 9) {
            size_t off = 5;
            const uint8_t *d = NULL;
            size_t dlen = 0;
            if (rd_str(s->pay_buf, rlen, &off, &d, &dlen) && dlen > 0) {
                lock_state();
                s_status.rx_bytes += (uint32_t)dlen;
                ssh_rx_cb_t rxcb = s_rx_cb;
                void *ctx = s_cb_ctx;
                unlock_state();
                if (rxcb) rxcb(d, dlen, ctx);

                s->consumed_since_adj += (uint32_t)dlen;
                if (s->consumed_since_adj >= 32768) {
                    (void)ssh_send_window_adjust(s, s->consumed_since_adj);
                    s->consumed_since_adj = 0;
                }
            }
        } else if (type == SSH_MSG_CHANNEL_EXTENDED_DATA && rlen >= 13) {
            size_t off = 9;
            const uint8_t *d = NULL;
            size_t dlen = 0;
            if (rd_str(s->pay_buf, rlen, &off, &d, &dlen) && dlen > 0) {
                lock_state();
                s_status.rx_bytes += (uint32_t)dlen;
                ssh_rx_cb_t rxcb = s_rx_cb;
                void *ctx = s_cb_ctx;
                unlock_state();
                if (rxcb) rxcb(d, dlen, ctx);
                s->consumed_since_adj += (uint32_t)dlen;
            }
        } else if (type == SSH_MSG_CHANNEL_WINDOW_ADJUST && rlen >= 9) {
            s->remote_window += rd_u32(s->pay_buf + 5);
        } else if (type == SSH_MSG_CHANNEL_REQUEST && rlen >= 10) {
            size_t off = 5;
            const uint8_t *rname = NULL;
            size_t rnlen = 0;
            if (rd_str(s->pay_buf, rlen, &off, &rname, &rnlen) && off < rlen && s->pay_buf[off] != 0) {
                uint8_t rep[5];
                rep[0] = SSH_MSG_CHANNEL_FAILURE;
                wr_u32(rep + 1, s->remote_chan);
                (void)ssh_send_packet(s, rep, sizeof(rep));
            }
        } else if (type == SSH_MSG_KEXINIT) {
            /* Server-initiated rekey */
            uint8_t *copy = (uint8_t *)ssh_alloc_psram(rlen);
            if (!copy) break;
            memcpy(copy, s->pay_buf, rlen);
            int kr = ssh_do_kex(s, copy, rlen);
            free(copy);
            if (kr != 0) {
                set_state(SSH_STATE_ERROR, "SSH rekey failed");
                break;
            }
        } else if (type == SSH_MSG_CHANNEL_EOF || type == SSH_MSG_CHANNEL_CLOSE) {
            set_state(SSH_STATE_DISCONNECTED, "Remote shell exited");
            break;
        }
    }

    if (s_stop_req && s->sock >= 0 && s->channel_open) {
        uint8_t close_pkt[5];
        close_pkt[0] = SSH_MSG_CHANNEL_CLOSE;
        wr_u32(close_pkt + 1, s->remote_chan);
        (void)ssh_send_packet(s, close_pkt, sizeof(close_pkt));
    }

cleanup:
    ssh_cipher_free(&s->c2s);
    ssh_cipher_free(&s->s2c);
    if (s->sock >= 0) {
        close(s->sock);
        s->sock = -1;
    }
    free(s->rx_buf);
    free(s->tx_buf);
    free(s->pay_buf);
    free(s);

    if (s_stop_req) {
        set_state(SSH_STATE_DISCONNECTED, "Disconnected");
    }
    s_running = false;
}

#ifdef SSH_CLIENT_HOST_TEST
static void *ssh_worker_entry(void *arg)
{
    (void)arg;
    ssh_worker_body();
    return NULL;
}
#else
static void ssh_worker_entry(void *arg)
{
    (void)arg;
    ssh_worker_body();
    s_task = NULL;
    vTaskDelete(NULL);
}
#endif

/* ============================================================================
 * Public API
 * ============================================================================ */
esp_err_t ssh_client_init(void)
{
    if (s_inited) return ESP_OK;
#ifndef SSH_CLIENT_HOST_TEST
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
#endif
    memset(&s_status, 0, sizeof(s_status));
    s_status.state = SSH_STATE_DISCONNECTED;
    snprintf(s_status.status_msg, sizeof(s_status.status_msg), "Disconnected");
    s_inited = true;
    return ESP_OK;
}

void ssh_client_set_callbacks(ssh_rx_cb_t rx_cb, ssh_state_cb_t state_cb, void *user_ctx)
{
    if (!s_inited) (void)ssh_client_init();
    lock_state();
    s_rx_cb = rx_cb;
    s_state_cb = state_cb;
    s_cb_ctx = user_ctx;
    unlock_state();
}

esp_err_t ssh_client_connect(const ssh_connect_cfg_t *cfg)
{
    if (!cfg || cfg->host[0] == '\0' || cfg->username[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_inited) {
        esp_err_t err = ssh_client_init();
        if (err != ESP_OK) return err;
    }
    if (s_running) {
        ssh_client_disconnect();
    }

    lock_state();
    s_pending_cfg = *cfg;
    if (s_pending_cfg.port == 0) s_pending_cfg.port = 22;
    if (s_pending_cfg.cols == 0) s_pending_cfg.cols = 56;
    if (s_pending_cfg.rows == 0) s_pending_cfg.rows = 24;
    s_stop_req = false;
    s_running = true;
    unlock_state();

#ifdef SSH_CLIENT_HOST_TEST
    if (pthread_create(&s_thread, NULL, ssh_worker_entry, NULL) != 0) {
        s_running = false;
        return ESP_FAIL;
    }
#else
    if (xTaskCreatePinnedToCore(ssh_worker_entry, "ssh_cli", 12288, NULL, 4, &s_task, 1) != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
#endif
    return ESP_OK;
}

void ssh_client_disconnect(void)
{
    if (!s_running) return;
    s_stop_req = true;
#ifdef SSH_CLIENT_HOST_TEST
    pthread_join(s_thread, NULL);
#else
    for (int i = 0; i < 60 && s_running; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
#endif
}

esp_err_t ssh_client_send(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return ESP_OK;
    if (!ssh_client_is_connected()) return ESP_ERR_INVALID_STATE;

    lock_state();
    for (size_t i = 0; i < len; i++) {
        size_t next = (s_tx_head + 1) % SSH_TX_QUEUE_CAP;
        if (next == s_tx_tail) break; /* drop on overflow */
        s_tx_ring[s_tx_head] = data[i];
        s_tx_head = next;
    }
    unlock_state();
    return ESP_OK;
}

esp_err_t ssh_client_send_str(const char *s)
{
    if (!s) return ESP_ERR_INVALID_ARG;
    return ssh_client_send((const uint8_t *)s, strlen(s));
}

esp_err_t ssh_client_resize(uint16_t cols, uint16_t rows)
{
    if (!ssh_client_is_connected()) return ESP_ERR_INVALID_STATE;
    lock_state();
    s_resize_cols = cols;
    s_resize_rows = rows;
    s_resize_pending = true;
    unlock_state();
    return ESP_OK;
}

bool ssh_client_is_connected(void)
{
    if (!s_inited) return false;
    lock_state();
    bool c = (s_status.state == SSH_STATE_CONNECTED);
    unlock_state();
    return c;
}

bool ssh_client_is_active(void)
{
    return s_running;
}

void ssh_client_get_status(ssh_status_t *out)
{
    if (!out) return;
    if (!s_inited) {
        memset(out, 0, sizeof(*out));
        return;
    }
    lock_state();
    *out = s_status;
    unlock_state();
}
