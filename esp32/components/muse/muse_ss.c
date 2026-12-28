/*
 * Built-in Shadowsocks client: see muse_ss.h. Added for the 1.75C badge
 * build; inert until configured on the wired console and switched on.
 *
 * Memory placement: task stacks and chunk buffers live in PSRAM; only the
 * small connection struct (subkeys) stays in internal RAM. V1.0.10 reserved
 * the OTA worker's 16 KB stack statically in internal RAM, and with the
 * listener (4 KB) + per-connection (5120 B) + test (6144 B) stacks also
 * internal, task creation started failing outright ("Could not start test",
 * dropped relay dials, badge offline) even though total free looked ample:
 * fragmentation. PSRAM stacks are safe here: the relay never writes flash,
 * and during OTA flash writes esp_ota_write halts the other core while the
 * cache is disabled, so a relay task frozen mid-PSRAM-access resumes after.
 * (Original wording kept below.) That is safe during
 * OTA flash writes: esp_ota_write halts the other core while the cache is
 * disabled, so a relay task frozen mid-PSRAM-access resumes afterwards.
 * The v6 crash was the OTA worker's own stack in PSRAM while it wrote
 * flash itself -- the relay never writes flash.
 */

#include "muse_ss.h"
#include "muse_crashlog.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "muse_ss_proto.h"
#include "nvs.h"
#include "psa/crypto.h"

static const char *TAG = "muse_ss";

#define SS_NS "muse_ss"
#define SERVER_MAX 127
#define PASSWORD_MAX 127
#define METHOD_MAX 31
#define MAX_CONNS 4
#define TX_PLAIN_MAX 4096
#define CONNECT_TIMEOUT_MS 10000
#define IDLE_TIMEOUT_MS (600 * 1000)
/* V1.0.40: hard cap on a half-closed connection (one side EOF, the
 * other silent). Enforced on every pump step, select timeouts
 * included -- see conn_step. */
#define HALF_CLOSE_CAP_MS 30000

typedef struct {
    char server[SERVER_MAX + 1];
    uint16_t port;
    char password[PASSWORD_MAX + 1];
    char method[METHOD_MAX + 1];
    bool on;
    bool loaded;
} cfg_t;

static cfg_t s_cfg;
static portMUX_TYPE s_cfg_mux = portMUX_INITIALIZER_UNLOCKED;
static atomic_bool s_listener_started = false;
static atomic_bool s_listener_ready = false;  /* bound + listening */
static atomic_int s_conns = 0;

/* ---- config (NVS) ---- */

static void cfg_load_locked(void)
{
    if (s_cfg.loaded) return;
    s_cfg.loaded = true;
    s_cfg.on = false;
    s_cfg.port = 8388;
    strlcpy(s_cfg.method, "aes-256-gcm", sizeof(s_cfg.method));
    nvs_handle_t h;
    if (nvs_open(SS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t n;
    n = sizeof(s_cfg.server);
    nvs_get_str(h, "server", s_cfg.server, &n);
    n = sizeof(s_cfg.password);
    nvs_get_str(h, "password", s_cfg.password, &n);
    n = sizeof(s_cfg.method);
    nvs_get_str(h, "method", s_cfg.method, &n);
    uint16_t port = 0;
    if (nvs_get_u16(h, "port", &port) == ESP_OK && port) s_cfg.port = port;
    uint8_t on = 0;
    if (nvs_get_u8(h, "on", &on) == ESP_OK) s_cfg.on = on != 0;
    nvs_close(h);
}

static void cfg_snapshot(cfg_t *out)
{
    portENTER_CRITICAL(&s_cfg_mux);
    cfg_load_locked();
    *out = s_cfg;
    portEXIT_CRITICAL(&s_cfg_mux);
}

static bool cfg_save_str(const char *key, const char *value)
{
    nvs_handle_t h;
    if (nvs_open(SS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_str(h, key, value);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

static bool cfg_configured(const cfg_t *cfg)
{
    return cfg->server[0] && cfg->password[0] && cfg->port
        && ss_method_parse(cfg->method) != SS_METHOD_INVALID;
}

bool muse_ss_active(void)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    bool active = cfg.on && cfg_configured(&cfg);
    memset(&cfg, 0, sizeof(cfg));
    return active;
}

bool muse_ss_enabled(void)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    bool on = cfg.on;
    memset(&cfg, 0, sizeof(cfg));
    return on;
}

static void relay_ensure_listener(void);

void muse_ss_set_enabled(bool on)
{
    portENTER_CRITICAL(&s_cfg_mux);
    cfg_load_locked();
    s_cfg.on = on;
    portEXIT_CRITICAL(&s_cfg_mux);
    nvs_handle_t h;
    if (nvs_open(SS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "on", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    if (on) relay_ensure_listener();
    ESP_LOGI(TAG, "shadowsocks %s", on ? "on" : "off");
}


void muse_ss_get_config(muse_ss_config_t *out)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    memset(out, 0, sizeof(*out));
    strlcpy(out->server, cfg.server, sizeof(out->server));
    out->port = cfg.port;
    out->password_set = cfg.password[0] != 0;
    strlcpy(out->method, cfg.method, sizeof(out->method));
    out->on = cfg.on;
    out->configured = cfg_configured(&cfg);
    memset(&cfg, 0, sizeof(cfg));
}

static bool cfg_set_str(const char *key, const char *value, char *field, size_t field_size)
{
    if (!cfg_save_str(key, value)) return false;
    portENTER_CRITICAL(&s_cfg_mux);
    cfg_load_locked();
    strlcpy(field, value, field_size);
    portEXIT_CRITICAL(&s_cfg_mux);
    return true;
}

bool muse_ss_set_server(const char *server)
{
    if (!server || !server[0] || strlen(server) > SERVER_MAX
        || strpbrk(server, " \t\r\n")) return false;
    return cfg_set_str("server", server, s_cfg.server, sizeof(s_cfg.server));
}

bool muse_ss_set_password(const char *password)
{
    if (!password || !password[0] || strlen(password) > PASSWORD_MAX) return false;
    return cfg_set_str("password", password, s_cfg.password, sizeof(s_cfg.password));
}

bool muse_ss_set_method(const char *method)
{
    if (!method || ss_method_parse(method) == SS_METHOD_INVALID) return false;
    return cfg_set_str("method", method, s_cfg.method, sizeof(s_cfg.method));
}

bool muse_ss_set_port(uint16_t port)
{
    if (!port) return false;
    nvs_handle_t h;
    if (nvs_open(SS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_u16(h, "port", port);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return false;
    portENTER_CRITICAL(&s_cfg_mux);
    cfg_load_locked();
    s_cfg.port = port;
    portEXIT_CRITICAL(&s_cfg_mux);
    return true;
}

/* ---- PSA crypto callbacks for muse_ss_proto.h ---- */

static bool psa_md5(const uint8_t *data, size_t len, uint8_t out[16])
{
    size_t olen = 0;
    return psa_crypto_init() == PSA_SUCCESS
        && psa_hash_compute(PSA_ALG_MD5, data, len, out, 16, &olen) == PSA_SUCCESS
        && olen == 16;
}

static bool psa_hmac_sha1(const uint8_t *key, size_t keylen,
                          const uint8_t *data, size_t len, uint8_t out[20])
{
    if (psa_crypto_init() != PSA_SUCCESS) return false;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_1));
    psa_key_id_t id = 0;
    bool ok = psa_import_key(&attr, key, keylen, &id) == PSA_SUCCESS;
    if (ok) {
        size_t olen = 0;
        ok = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_1), data, len,
                             out, 20, &olen) == PSA_SUCCESS && olen == 20;
        psa_destroy_key(id);
    }
    psa_reset_key_attributes(&attr);
    return ok;
}

static bool psa_aead(ss_method_t method, const uint8_t *key, int keylen,
                     const uint8_t nonce[SS_NONCE_LEN], const uint8_t *in,
                     size_t inlen, uint8_t *out, bool encrypt)
{
    if (psa_crypto_init() != PSA_SUCCESS) return false;
    bool chacha = method == SS_METHOD_CHACHA20_IETF_POLY1305;
    psa_algorithm_t alg = chacha ? PSA_ALG_CHACHA20_POLY1305 : PSA_ALG_GCM;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, chacha ? PSA_KEY_TYPE_CHACHA20 : PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, keylen * 8);
    psa_set_key_usage_flags(&attr, encrypt ? PSA_KEY_USAGE_ENCRYPT
                                           : PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, alg);
    psa_key_id_t id = 0;
    bool ok = psa_import_key(&attr, key, keylen, &id) == PSA_SUCCESS;
    if (ok) {
        size_t olen = 0;
        psa_status_t st = encrypt
            ? psa_aead_encrypt(id, alg, nonce, SS_NONCE_LEN, NULL, 0,
                               in, inlen, out, inlen + SS_TAG_LEN, &olen)
            : psa_aead_decrypt(id, alg, nonce, SS_NONCE_LEN, NULL, 0,
                               in, inlen, out, inlen - SS_TAG_LEN, &olen);
        ok = st == PSA_SUCCESS;
        psa_destroy_key(id);
    }
    psa_reset_key_attributes(&attr);
    return ok;
}

static bool ss_psa_aead_encrypt(ss_method_t m, const uint8_t *key, int keylen,
                             const uint8_t nonce[SS_NONCE_LEN],
                             const uint8_t *plain, size_t plen, uint8_t *out)
{
    return psa_aead(m, key, keylen, nonce, plain, plen, out, true);
}

static bool ss_psa_aead_decrypt(ss_method_t m, const uint8_t *key, int keylen,
                             const uint8_t nonce[SS_NONCE_LEN],
                             const uint8_t *cipher, size_t clen, uint8_t *out)
{
    return clen > SS_TAG_LEN && psa_aead(m, key, keylen, nonce, cipher, clen, out, false);
}

/* Legacy stream cipher via PSA multi-part cipher (CFB128 / CTR).
 * CONFIG_MBEDTLS_CIPHER_MODE_CFB/CTR are on in this build; Camellia
 * needs CONFIG_MBEDTLS_CAMELLIA_C (set in the badge overlay). */
typedef struct {
    psa_cipher_operation_t op;
    psa_key_id_t key_id;
} psa_stream_ctx_t;

static void *psa_stream_init(ss_method_t method, const uint8_t *key, int keylen,
                             const uint8_t iv[SS_IV_LEN], bool encrypt)
{
    if (psa_crypto_init() != PSA_SUCCESS) return NULL;
    bool camellia = method >= SS_METHOD_CAMELLIA_128_CFB;
    bool ctr = method >= SS_METHOD_AES_128_CTR && method <= SS_METHOD_AES_256_CTR;
    psa_algorithm_t alg = ctr ? PSA_ALG_CTR : PSA_ALG_CFB;
    psa_stream_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, camellia ? PSA_KEY_TYPE_CAMELLIA : PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, keylen * 8);
    psa_set_key_usage_flags(&attr, encrypt ? PSA_KEY_USAGE_ENCRYPT
                                           : PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, alg);
    bool ok = psa_import_key(&attr, key, keylen, &ctx->key_id) == PSA_SUCCESS;
    psa_reset_key_attributes(&attr);
    if (ok) {
        psa_status_t st = encrypt
            ? psa_cipher_encrypt_setup(&ctx->op, ctx->key_id, alg)
            : psa_cipher_decrypt_setup(&ctx->op, ctx->key_id, alg);
        ok = st == PSA_SUCCESS
            && psa_cipher_set_iv(&ctx->op, iv, SS_IV_LEN) == PSA_SUCCESS;
    }
    if (!ok) {
        psa_cipher_abort(&ctx->op);
        if (ctx->key_id) psa_destroy_key(ctx->key_id);
        free(ctx);
        return NULL;
    }
    return ctx;
}

static bool psa_stream_xor(void *vctx, const uint8_t *in, size_t len, uint8_t *out)
{
    psa_stream_ctx_t *ctx = vctx;
    size_t olen = 0;
    return psa_cipher_update(&ctx->op, in, len, out, len, &olen) == PSA_SUCCESS
        && olen == len;
}

static void psa_stream_free(void *vctx)
{
    psa_stream_ctx_t *ctx = vctx;
    psa_cipher_abort(&ctx->op);
    if (ctx->key_id) psa_destroy_key(ctx->key_id);
    memset(ctx, 0, sizeof(*ctx));
    free(ctx);
}

static const ss_crypto_t s_crypto = {
    .md5 = psa_md5,
    .hmac_sha1 = psa_hmac_sha1,
    .aead_encrypt = ss_psa_aead_encrypt,
    .aead_decrypt = ss_psa_aead_decrypt,
    .stream_init = psa_stream_init,
    .stream_xor = psa_stream_xor,
    .stream_free = psa_stream_free,
};

/* ---- socket helpers ---- */

static bool send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

static bool recv_exact(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

static void set_timeouts(int fd, int ms)
{
    struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int dial(const char *host, uint16_t port, int timeout_ms)
{
    char service[6];
    snprintf(service, sizeof(service), "%u", port);
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, service, &hints, &res)) return -1;
    int fd = -1;
    int64_t deadline = esp_timer_get_time() / 1000 + timeout_ms;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        if (connect(fd, a->ai_addr, a->ai_addrlen) != 0) {
            if (errno != EINPROGRESS) goto next;
            int64_t left = deadline - esp_timer_get_time() / 1000;
            if (left <= 0) goto next;
            fd_set set;
            FD_ZERO(&set);
            FD_SET(fd, &set);
            struct timeval tv = {left / 1000, (left % 1000) * 1000};
            if (select(fd + 1, NULL, &set, NULL, &tv) <= 0) goto next;
            int err = 0;
            socklen_t elen = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) || err) goto next;
        }
        fcntl(fd, F_SETFL, flags);
        break;
    next:
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) set_timeouts(fd, CONNECT_TIMEOUT_MS);
    return fd;
}

/* ---- relay connection ---- */

typedef struct {
    int client;
    int server;
    ss_method_t method;
    int keylen;
    uint8_t master[SS_MAX_KEYLEN];
    ss_stream_t tx;             /* AEAD badge -> SS server */
    ss_stream_t rx;             /* AEAD SS server -> badge */
    ss_legacy_stream_t ltx;     /* legacy badge -> SS server */
    ss_legacy_stream_t lrx;     /* legacy SS server -> badge */
    bool rx_ready;
    /* PSRAM chunk buffers */
    uint8_t *tx_plain;          /* TX_PLAIN_MAX */
    uint8_t *tx_cipher;         /* TX_PLAIN_MAX + 2 + 2*TAG */
    size_t tx_cipher_len, tx_cipher_off;
    uint8_t *rx_cipher;         /* SS_MAX_PAYLOAD + TAG */
    size_t rx_have, rx_want;    /* accumulate salt / len block / payload */
    int rx_payload_len;         /* -1 while reading salt or len block */
    uint8_t *rx_plain;          /* SS_MAX_PAYLOAD */
    size_t rx_plain_len, rx_plain_off;
    bool client_eof, server_eof;
    int64_t last_activity_ms;
    int64_t eof_since_ms;   /* first EOF either side; hard cap below */
} conn_t;

/* Live-connection registry so OTA can shed idle relay connections (each
 * holds a relay slot) before downloading. */
static conn_t *s_conn_list[MAX_CONNS];
static portMUX_TYPE s_conn_mux = portMUX_INITIALIZER_UNLOCKED;

static void conn_register(conn_t *c)
{
    portENTER_CRITICAL(&s_conn_mux);
    for (int i = 0; i < MAX_CONNS; i++) {
        if (!s_conn_list[i]) { s_conn_list[i] = c; break; }
    }
    portEXIT_CRITICAL(&s_conn_mux);
}

static void conn_unregister(conn_t *c)
{
    portENTER_CRITICAL(&s_conn_mux);
    for (int i = 0; i < MAX_CONNS; i++) {
        if (s_conn_list[i] == c) s_conn_list[i] = NULL;
    }
    portEXIT_CRITICAL(&s_conn_mux);
}

/* Shutdown relay connections idle for at least idle_ms; their tasks exit
 * and free their relay slots. Owners (session/TTS) reconnect on
 * their own. Returns how many were shut down. */
static int close_conns(int idle_ms, bool all)
{
    int64_t now = esp_timer_get_time() / 1000;
    /* Snapshot the fds under the mux, shutdown() OUTSIDE it: shutdown
     * goes through lwIP and can block; doing it inside a spinlock
     * critical section (interrupts off on this core) while the conn
     * task on the other core spins in conn_unregister for the same mux
     * can wedge both cores -- the v12 "tap Check for update repeatedly
     * and the screen freezes" report. A snapshotted fd could in theory
     * be closed and reused before shutdown; the window is tiny and the
     * worst case is dropping one fresh relay connection, whose owner
     * reconnects. */
    int fds[MAX_CONNS * 2];
    int nfds = 0, closed = 0;
    portENTER_CRITICAL(&s_conn_mux);
    for (int i = 0; i < MAX_CONNS; i++) {
        conn_t *c = s_conn_list[i];
        if (c && (all || (c->last_activity_ms > 0 &&
                          now - c->last_activity_ms >= idle_ms))) {
            if (c->client >= 0) fds[nfds++] = c->client;
            if (c->server >= 0) fds[nfds++] = c->server;
            closed++;
        }
    }
    portEXIT_CRITICAL(&s_conn_mux);
    for (int i = 0; i < nfds; i++) shutdown(fds[i], SHUT_RDWR);
    if (closed) ESP_LOGI(TAG, "closed %d %s relay connection(s)", closed,
                         all ? "all" : "idle");
    return closed;
}

int muse_ss_close_idle(int idle_ms)
{
    return close_conns(idle_ms, false);
}

int muse_ss_close_all(void)
{
    return close_conns(0, true);
}

int muse_ss_conn_count(void)
{
    return atomic_load(&s_conns);
}

static void conn_free(conn_t *c)
{
    conn_unregister(c);   /* before close(): no fd-reuse race with close_idle */
    if (c->client >= 0) close(c->client);
    if (c->server >= 0) close(c->server);
    heap_caps_free(c->tx_plain);
    heap_caps_free(c->tx_cipher);
    heap_caps_free(c->rx_cipher);
    heap_caps_free(c->rx_plain);
    ss_legacy_free(&s_crypto, &c->ltx);
    ss_legacy_free(&s_crypto, &c->lrx);
    memset(c, 0, sizeof(*c));
    heap_caps_free(c);
    atomic_fetch_sub(&s_conns, 1);
}

/* Read the SOCKS5 greeting + CONNECT request; build the SS address header
 * into addr (capacity 1+1+255+2). Returns header length or 0. */
static size_t socks_handshake(int fd, uint8_t *addr)
{
    uint8_t head[4];
    if (!recv_exact(fd, head, 2) || head[0] != 5) return 0;
    uint8_t methods[255];
    if (!head[1] || !recv_exact(fd, methods, head[1])) return 0;
    uint8_t pick[2] = {5, 0};
    if (!send_all(fd, pick, 2)) return 0;
    if (!recv_exact(fd, head, 4) || head[0] != 5 || head[1] != 1) return 0;
    addr[0] = head[3];
    size_t n;
    if (head[3] == 1) {
        if (!recv_exact(fd, addr + 1, 6)) return 0;
        n = 1 + 6;
    } else if (head[3] == 4) {
        if (!recv_exact(fd, addr + 1, 18)) return 0;
        n = 1 + 18;
    } else if (head[3] == 3) {
        uint8_t len;
        if (!recv_exact(fd, &len, 1) || !len) return 0;
        addr[1] = len;
        if (!recv_exact(fd, addr + 2, len + 2)) return 0;
        n = 2 + len + 2;
    } else {
        return 0;
    }
    return n;
}

static bool conn_setup(conn_t *c, const cfg_t *cfg)
{
    set_timeouts(c->client, CONNECT_TIMEOUT_MS);
    uint8_t addr[1 + 1 + 255 + 2];
    size_t addr_len = socks_handshake(c->client, addr);
    if (!addr_len) return false;

    c->method = ss_method_parse(cfg->method);
    c->keylen = ss_keylen(c->method);
    if (!c->keylen) return false;
    if (!ss_master_key(&s_crypto, cfg->password, c->keylen, c->master)) return false;

    c->server = dial(cfg->server, cfg->port, CONNECT_TIMEOUT_MS);
    if (c->server < 0) {
        ESP_LOGW(TAG, "cannot reach SS server");
        return false;
    }

    if (ss_method_is_aead(c->method)) {
        uint8_t salt[SS_MAX_KEYLEN];
        esp_fill_random(salt, c->keylen);
        if (!ss_stream_init(&s_crypto, &c->tx, c->method, c->master, salt)) return false;
        /* First chunk carries only the target address header. */
        size_t chunk = ss_chunk_encrypt(&s_crypto, &c->tx, addr, addr_len, c->tx_cipher);
        if (!chunk || !send_all(c->server, salt, c->keylen)
            || !send_all(c->server, c->tx_cipher, chunk)) return false;
        c->rx_want = c->keylen; /* server salt first */
    } else {
        /* Legacy: random IV, then the encrypted address header; the
         * master key is used directly, each direction independent. */
        uint8_t iv[SS_IV_LEN];
        esp_fill_random(iv, sizeof(iv));
        if (!ss_legacy_init(&s_crypto, &c->ltx, c->method, c->master, iv, true))
            return false;
        if (!ss_legacy_xor(&s_crypto, &c->ltx, addr, addr_len, c->tx_cipher)
            || !send_all(c->server, iv, sizeof(iv))
            || !send_all(c->server, c->tx_cipher, addr_len)) return false;
        c->rx_want = SS_IV_LEN; /* server IV first */
    }

    static const uint8_t ok_reply[10] = {5, 0, 0, 1, 0, 0, 0, 0, 0, 0};
    if (!send_all(c->client, ok_reply, sizeof(ok_reply))) return false;

    c->rx_payload_len = -1;
    c->last_activity_ms = esp_timer_get_time() / 1000;
    return true;
}

/* One select-driven pump step; false when the connection is done. */
static bool conn_step(conn_t *c)
{
    fd_set rd, wr;
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    int maxfd = -1;
    if (!c->client_eof && c->tx_cipher_off >= c->tx_cipher_len) {
        FD_SET(c->client, &rd);
        maxfd = c->client;
    }
    if (c->tx_cipher_off < c->tx_cipher_len) {
        FD_SET(c->server, &wr);
        if (c->server > maxfd) maxfd = c->server;
    }
    if (!c->server_eof && c->rx_plain_off >= c->rx_plain_len) {
        FD_SET(c->server, &rd);
        if (c->server > maxfd) maxfd = c->server;
    }
    if (c->rx_plain_off < c->rx_plain_len) {
        FD_SET(c->client, &wr);
        if (c->client > maxfd) maxfd = c->client;
    }
    if (maxfd < 0) return false;
    struct timeval tv = {5, 0};
    int r = select(maxfd + 1, &rd, &wr, NULL, &tv);
    if (r < 0) return errno == EINTR;
    int64_t now = esp_timer_get_time() / 1000;
    /* V1.0.15: write-ready with no progress used to refresh activity
     * forever, holding a relay slot indefinitely after client EOF.
     * Half-closed connections get a 30 s hard cap. V1.0.40: check it
     * BEFORE the select-timeout idle return -- a silent peer means
     * select keeps timing out (r == 0), so the cap below it was
     * unreachable and the zombie slot survived to the 600 s idle
     * timeout, starving new dials (only MAX_CONNS slots). */
    if ((c->client_eof || c->server_eof) && c->eof_since_ms &&
        now - c->eof_since_ms > HALF_CLOSE_CAP_MS) {
        return false;
    }
    if (r == 0) return now - c->last_activity_ms < IDLE_TIMEOUT_MS;
    /* V1.0.37: activity means bytes moved, not mere readiness. The
     * blanket refresh here let a half-dead connection (write-ready
     * forever, or spurious EAGAIN reads) hold one of the 4 relay
     * slots indefinitely, starving the voice session's dial. */
    if (FD_ISSET(c->client, &rd)) {
        ssize_t n = recv(c->client, c->tx_plain, TX_PLAIN_MAX, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            /* spurious */
        } else if (n <= 0) {
            c->client_eof = true;
            if (!c->eof_since_ms) c->eof_since_ms = now;
            if (c->server_eof) return false;
            /* V1.0.40: propagate the FIN. Without it the SS server
             * (and target) see a live connection and may never close
             * their side, so this slot lingered as a half-closed
             * zombie. Deferred until tx_cipher drains if a chunk is
             * still queued (shutdown would strand it); the drain
             * path below does it then. The reverse direction stays
             * open so an in-flight reply still arrives. */
            if (c->tx_cipher_off >= c->tx_cipher_len)
                shutdown(c->server, SHUT_WR);
        } else if (ss_method_is_aead(c->method)) {
            c->last_activity_ms = now;
            c->tx_cipher_len = ss_chunk_encrypt(&s_crypto, &c->tx,
                                                c->tx_plain, n, c->tx_cipher);
            c->tx_cipher_off = 0;
            if (!c->tx_cipher_len) return false;
        } else {
            c->last_activity_ms = now;
            if (!ss_legacy_xor(&s_crypto, &c->ltx, c->tx_plain, n, c->tx_cipher))
                return false;
            c->tx_cipher_len = n;
            c->tx_cipher_off = 0;
        }
    }
    if (FD_ISSET(c->server, &wr) && c->tx_cipher_off < c->tx_cipher_len) {
        ssize_t n = send(c->server, c->tx_cipher + c->tx_cipher_off,
                         c->tx_cipher_len - c->tx_cipher_off, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            /* retry next step */
        } else if (n <= 0) {
            return false;
        } else {
            c->last_activity_ms = now;
            c->tx_cipher_off += n;
            /* V1.0.40: queued chunk drained after client EOF: now
             * propagate the FIN (see the client-EOF path). */
            if (c->client_eof && c->tx_cipher_off >= c->tx_cipher_len)
                shutdown(c->server, SHUT_WR);
        }
    }
    if (FD_ISSET(c->server, &rd) && !ss_method_is_aead(c->method) && c->rx_ready) {
        /* Legacy stream: decrypt whatever arrived, no framing. */
        ssize_t n = recv(c->server, c->rx_cipher, TX_PLAIN_MAX, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            /* spurious */
        } else if (n <= 0) {
            c->server_eof = true;
            /* V1.0.40: was never stamped, so the half-close cap
             * could not fire for a server-side EOF with an undrained
             * rx_plain (client not reading): 600 s zombie. Drained
             * case returns below; undrained is capped at 30 s. No
             * shutdown(client, SHUT_WR) here: it would strand the
             * queued rx_plain bytes. */
            if (!c->eof_since_ms) c->eof_since_ms = now;
            if (c->rx_plain_off >= c->rx_plain_len) return false;
        } else {
            c->last_activity_ms = now;
            if (!ss_legacy_xor(&s_crypto, &c->lrx, c->rx_cipher, n, c->rx_plain))
                return false;
            c->rx_plain_len = n;
            c->rx_plain_off = 0;
        }
    } else if (FD_ISSET(c->server, &rd)) {
        ssize_t n = recv(c->server, c->rx_cipher + c->rx_have,
                         c->rx_want - c->rx_have, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            /* spurious */
        } else if (n <= 0) {
            c->server_eof = true;
            if (!c->eof_since_ms) c->eof_since_ms = now;   /* V1.0.40: see legacy path */
            if (c->rx_plain_off >= c->rx_plain_len) return false;
        } else {
            c->last_activity_ms = now;
            c->rx_have += n;
            if (c->rx_have == c->rx_want) {
                c->rx_have = 0;
                if (!c->rx_ready) {
                    bool ok = ss_method_is_aead(c->method)
                        ? ss_stream_init(&s_crypto, &c->rx, c->method,
                                         c->master, c->rx_cipher)
                        : ss_legacy_init(&s_crypto, &c->lrx, c->method,
                                         c->master, c->rx_cipher, false);
                    if (!ok) return false;
                    memset(c->master, 0, sizeof(c->master));
                    c->rx_ready = true;
                    c->rx_want = 2 + SS_TAG_LEN;
                } else if (c->rx_payload_len < 0) {
                    c->rx_payload_len = ss_chunk_decrypt_len(&s_crypto, &c->rx,
                                                             c->rx_cipher);
                    if (c->rx_payload_len < 0) {
                        ESP_LOGW(TAG, "SS chunk length decrypt failed");
                        return false;
                    }
                    c->rx_want = c->rx_payload_len + SS_TAG_LEN;
                } else {
                    if (!ss_chunk_decrypt_payload(&s_crypto, &c->rx, c->rx_cipher,
                                                  c->rx_payload_len, c->rx_plain)) {
                        ESP_LOGW(TAG, "SS chunk decrypt failed (tag)");
                        return false;
                    }
                    c->rx_plain_len = c->rx_payload_len;
                    c->rx_plain_off = 0;
                    c->rx_payload_len = -1;
                    c->rx_want = 2 + SS_TAG_LEN;
                }
            }
        }
    }
    if (FD_ISSET(c->client, &wr) && c->rx_plain_off < c->rx_plain_len) {
        ssize_t n = send(c->client, c->rx_plain + c->rx_plain_off,
                         c->rx_plain_len - c->rx_plain_off, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            /* retry next step */
        } else if (n <= 0) {
            return false;
        } else {
            c->last_activity_ms = now;
            c->rx_plain_off += n;
            if (c->rx_plain_off >= c->rx_plain_len && c->server_eof) return false;
        }
    }
    return true;
}

static void conn_task(void *arg)
{
    conn_t *c = arg;
    cfg_t cfg;
    cfg_snapshot(&cfg);
    bool ok = cfg.on && cfg_configured(&cfg) && conn_setup(c, &cfg);
    memset(&cfg, 0, sizeof(cfg));
    if (ok) {
        /* Pump with nonblocking sockets; select provides the pacing. */
        for (int i = 0; i < 2; i++) {
            int fd = i ? c->server : c->client;
            int flags = fcntl(fd, F_GETFL, 0);
            fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
        while (conn_step(c)) {
        }
    }
    conn_free(c);
    vTaskDeleteWithCaps(NULL);   /* WithCaps task: plain delete leaks stack+TCB */
}

static void listener_task(void *arg)
{
    (void)arg;
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(MUSE_SS_RELAY_PORT),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    int one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (listener < 0 || bind(listener, (struct sockaddr *)&addr, sizeof(addr))
        || listen(listener, 4)) {
        ESP_LOGE(TAG, "relay listener failed");
        atomic_store(&s_listener_started, false);
        if (listener >= 0) close(listener);
        vTaskDeleteWithCaps(NULL);
        return;
    }
    atomic_store(&s_listener_ready, true);
    ESP_LOGI(TAG, "relay listening on 127.0.0.1:%d", MUSE_SS_RELAY_PORT);
    for (;;) {
        int client = accept(listener, NULL, NULL);
        if (client < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (atomic_load(&s_conns) >= MAX_CONNS) {
            /* V1.0.39: was a silent close; the dialler just saw the far
             * end unreachable. Log it (throttled: a redial loop must not
             * flood the event ring). */
            static atomic_llong last_full_log_us;
            int64_t now = esp_timer_get_time();
            if (now - atomic_load(&last_full_log_us) > 30LL * 1000 * 1000) {
                atomic_store(&last_full_log_us, now);
                ESP_LOGW(TAG, "relay slots full (%d); dial rejected", MAX_CONNS);
                muse_crashlog_event("ss slots full");
            }
            close(client);
            continue;
        }
        /* PSRAM: conn_t churn (every Check sheds + session redials) was
         * fragmenting internal RAM a few hundred bytes per episode. */
        conn_t *c = heap_caps_calloc(1, sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!c) {
            close(client);
            continue;
        }
        c->client = client;
        c->server = -1;
        c->tx_plain = heap_caps_malloc(TX_PLAIN_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        c->tx_cipher = heap_caps_malloc(TX_PLAIN_MAX + 2 + 2 * SS_TAG_LEN,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        c->rx_cipher = heap_caps_malloc(SS_MAX_PAYLOAD + SS_TAG_LEN,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        c->rx_plain = heap_caps_malloc(SS_MAX_PAYLOAD,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        atomic_fetch_add(&s_conns, 1);
        conn_register(c);
        if (!c->tx_plain || !c->tx_cipher || !c->rx_cipher || !c->rx_plain
            || xTaskCreatePinnedToCoreWithCaps(conn_task, "muse_ss_conn", 5120, c, 5,
                                       NULL, tskNO_AFFINITY,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            /* Dropped dial: log the numbers; to the caller this looks
             * like the far end being unreachable. */
            ESP_LOGW(TAG, "relay conn dropped (internal free %u largest %u)",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            conn_free(c);
        }
    }
}

static void relay_ensure_listener(void)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_listener_started, &expected, true)) return;
    if (xTaskCreatePinnedToCoreWithCaps(listener_task, "muse_ss_listen", 4096, NULL, 5,
                                NULL, tskNO_AFFINITY,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        atomic_store(&s_listener_started, false);
        ESP_LOGE(TAG, "relay listener task failed");
    }
}

bool muse_ss_relay_ready(void)
{
    return atomic_load(&s_listener_ready);
}

bool muse_ss_proxy_override(network_proxy_config_t *out)
{
    if (!muse_ss_active()) return false;
    relay_ensure_listener();
    memset(out, 0, sizeof(*out));
    out->type = NETWORK_PROXY_SOCKS5;
    strlcpy(out->host, "127.0.0.1", sizeof(out->host));
    out->port = MUSE_SS_RELAY_PORT;
    return true;
}

/* ---- console ---- */

static void ss_status(void)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    printf("@ss %s server=%s port=%u method=%s password=%s conns=%d\n",
           cfg.on ? "on" : "off",
           cfg.server[0] ? cfg.server : "(unset)", cfg.port, cfg.method,
           cfg.password[0] ? "set" : "(unset)", atomic_load(&s_conns));
    memset(&cfg, 0, sizeof(cfg));
}

static bool ss_test_run(const char *target, char *message, size_t message_size)
{
    char host[256];
    strlcpy(host, target, sizeof(host));
    char *colon = strrchr(host, ':');
    if (!colon || colon == host) {
        snprintf(message, message_size, "Invalid test target");
        return false;
    }
    *colon = 0;
    int port = atoi(colon + 1);
    if (port < 1 || port > 65535) {
        snprintf(message, message_size, "Invalid test target");
        return false;
    }
    cfg_t cfg;
    cfg_snapshot(&cfg);
    bool configured = cfg_configured(&cfg);
    memset(&cfg, 0, sizeof(cfg));
    if (!configured) {
        snprintf(message, message_size, "Set server and password first");
        return false;
    }
    relay_ensure_listener();
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_SOCKS5,
                                    .port = MUSE_SS_RELAY_PORT};
    strlcpy(proxy.host, "127.0.0.1", sizeof(proxy.host));
    int fd = network_proxy_open(&proxy, host, port, CONNECT_TIMEOUT_MS);
    if (fd < 0) {
        snprintf(message, message_size, "Failed to connect via Shadowsocks");
        return false;
    }
    static const char req[] = "HEAD / HTTP/1.0\r\n\r\n";
    char buf[128];
    ssize_t n = send_all(fd, req, sizeof(req) - 1) ? recv(fd, buf, sizeof(buf) - 1, 0) : -1;
    close(fd);
    if (n > 0) {
        buf[n] = 0;
        char *eol = strpbrk(buf, "\r\n");
        if (eol) *eol = 0;
        snprintf(message, message_size, "Connected: %s", buf);
        return true;
    }
    snprintf(message, message_size, "No response via Shadowsocks");
    return false;
}

static bool ss_test(const char *target)
{
    char message[160];
    bool ok = ss_test_run(target, message, sizeof(message));
    printf("@ss.test %s %s\n", ok ? "ok" : "fail", message);
    return true;
}

/* Settings test: same end-to-end check, off the UI task. PSRAM stack:
 * network only, never writes flash (see header memory note). */
static atomic_int s_test_state = MUSE_SS_TEST_IDLE;
static char s_test_message[160] = "";

static void ss_test_task(void *arg)
{
    (void)arg;
    char message[sizeof(s_test_message)];
    bool ok = ss_test_run("example.com:443", message, sizeof(message));
    portENTER_CRITICAL(&s_cfg_mux);
    strlcpy(s_test_message, message, sizeof(s_test_message));
    portEXIT_CRITICAL(&s_cfg_mux);
    atomic_store(&s_test_state, ok ? MUSE_SS_TEST_OK : MUSE_SS_TEST_FAIL);
    vTaskDeleteWithCaps(NULL);
}

bool muse_ss_test_start(void)
{
    muse_crashlog_event("ss test");
    int expected = MUSE_SS_TEST_IDLE;
    /* Allow retest after a finished run. */
    if (!atomic_compare_exchange_strong(&s_test_state, &expected, MUSE_SS_TEST_RUNNING)) {
        expected = MUSE_SS_TEST_OK;
        if (!atomic_compare_exchange_strong(&s_test_state, &expected, MUSE_SS_TEST_RUNNING)) {
            expected = MUSE_SS_TEST_FAIL;
            if (!atomic_compare_exchange_strong(&s_test_state, &expected, MUSE_SS_TEST_RUNNING)) {
                return false;
            }
        }
    }
    portENTER_CRITICAL(&s_cfg_mux);
    strlcpy(s_test_message, "Testing connection...", sizeof(s_test_message));
    portEXIT_CRITICAL(&s_cfg_mux);
    if (xTaskCreatePinnedToCoreWithCaps(ss_test_task, "muse_ss_test", 6144, NULL, 5,
                                NULL, tskNO_AFFINITY,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        portENTER_CRITICAL(&s_cfg_mux);
        strlcpy(s_test_message, "Could not start test", sizeof(s_test_message));
        portEXIT_CRITICAL(&s_cfg_mux);
        atomic_store(&s_test_state, MUSE_SS_TEST_FAIL);
        return false;
    }
    return true;
}

muse_ss_test_state_t muse_ss_test_state(char *message, size_t message_size)
{
    if (message && message_size) {
        portENTER_CRITICAL(&s_cfg_mux);
        strlcpy(message, s_test_message, message_size);
        portEXIT_CRITICAL(&s_cfg_mux);
    }
    return (muse_ss_test_state_t)atomic_load(&s_test_state);
}

bool muse_ss_console(char *line, bool wired)
{
    if (strncmp(line, "ss.", 3) && strcmp(line, "ss?")) return false;
    const char *rest = line + 3;
    if (!strcmp(line, "ss?") || !strcmp(rest, "?")) {
        ss_status();
        return true;
    }
    if (!strcmp(rest, "on")) {
        muse_ss_set_enabled(true);
        ss_status();
        return true;
    }
    if (!strcmp(rest, "off")) {
        muse_ss_set_enabled(false);
        ss_status();
        return true;
    }
    const char *eq = strchr(rest, '=');
    if (!eq) return false;
    char key[16];
    size_t klen = eq - rest;
    if (klen >= sizeof(key)) return false;
    memcpy(key, rest, klen);
    key[klen] = 0;
    const char *value = eq + 1;
    /* Values end at the first whitespace/control char (paste safety, the
     * same lesson as the tts.url too-long bug). */
    char clean[PASSWORD_MAX + 1];
    size_t vlen = strcspn(value, " \t\r\n");
    if (vlen > PASSWORD_MAX) {
        printf("@ss.%s too long (max %d, got %u)\n", key, PASSWORD_MAX, (unsigned)vlen);
        return true;
    }
    memcpy(clean, value, vlen);
    clean[vlen] = 0;

    bool ok = false;
    if (!strcmp(key, "test")) {
        return ss_test(clean);
    } else if (!strcmp(key, "server") || !strcmp(key, "password")) {
        if (!wired) {
            printf("@ss.%s refused on wireless console\n", key);
            return true;
        }
        if (!clean[0]) {
            printf("@ss.%s empty\n", key);
            return true;
        }
        ok = !strcmp(key, "server") ? muse_ss_set_server(clean)
                                    : muse_ss_set_password(clean);
    } else if (!strcmp(key, "port")) {
        int port = atoi(clean);
        if (port < 1 || port > 65535) {
            printf("@ss.port invalid\n");
            return true;
        }
        ok = muse_ss_set_port((uint16_t)port);
    } else if (!strcmp(key, "method")) {
        if (ss_method_parse(clean) == SS_METHOD_INVALID) {
            printf("@ss.method unsupported (aes-128/192/256-gcm "
                   "chacha20-ietf-poly1305 aes-128/192/256-cfb "
                   "aes-128/192/256-ctr camellia-128/192/256-cfb)\n");
            return true;
        }
        ok = muse_ss_set_method(clean);
    } else {
        return false;
    }
    memset(clean, 0, sizeof(clean));
    printf("@ss.%s %s\n", key, ok ? "set" : "save failed");
    return true;
}
