/*
 * Shadowsocks protocol core (AEAD SIP004 plus legacy stream ciphers),
 * shared by the firmware relay
 * (muse_ss.c, PSA crypto) and the host interop test (OpenSSL). Pure C with
 * crypto behind callbacks so the exact chunking / nonce / key-derivation
 * logic that ships is what the host test exercises against an independent
 * Python SS server.
 *
 * Wire format per direction: salt (keylen bytes), then chunks of
 *   AEAD(len16be) || AEAD(payload)
 * each AEAD output carrying a 16-byte tag, nonce a 12-byte little-endian
 * counter incremented after every AEAD operation. Payload <= 0x3FFF.
 * Subkey = HKDF-SHA1(master, salt, "ss-subkey"); master is
 * EVP_BytesToKey(MD5, password, no salt, 1 iteration).
 *
 * Legacy stream ciphers (aes-*-cfb, aes-*-ctr, camellia-*-cfb): wire
 * format per direction is IV (16 bytes) then the raw encrypted stream,
 * key = EVP_BytesToKey(MD5, password) directly, no chunking, no tag.
 * Each direction has its own IV and cipher state. CFB is CFB128.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SS_TAG_LEN 16
#define SS_NONCE_LEN 12
#define SS_MAX_PAYLOAD 0x3FFF
#define SS_MAX_KEYLEN 32

typedef enum {
    SS_METHOD_AES_128_GCM = 0,
    SS_METHOD_AES_192_GCM,
    SS_METHOD_AES_256_GCM,
    SS_METHOD_CHACHA20_IETF_POLY1305,
    /* Legacy stream ciphers (no AEAD, IV-prefixed raw stream). */
    SS_METHOD_AES_128_CFB,
    SS_METHOD_AES_192_CFB,
    SS_METHOD_AES_256_CFB,
    SS_METHOD_AES_128_CTR,
    SS_METHOD_AES_192_CTR,
    SS_METHOD_AES_256_CTR,
    SS_METHOD_CAMELLIA_128_CFB,
    SS_METHOD_CAMELLIA_192_CFB,
    SS_METHOD_CAMELLIA_256_CFB,
    SS_METHOD_INVALID = -1,
} ss_method_t;

#define SS_IV_LEN 16

static inline bool ss_method_is_aead(ss_method_t m)
{
    return m >= SS_METHOD_AES_128_GCM && m <= SS_METHOD_CHACHA20_IETF_POLY1305;
}

static inline int ss_keylen(ss_method_t m)
{
    switch (m) {
    case SS_METHOD_AES_128_GCM: return 16;
    case SS_METHOD_AES_192_GCM: return 24;
    case SS_METHOD_AES_256_GCM: return 32;
    case SS_METHOD_CHACHA20_IETF_POLY1305: return 32;
    case SS_METHOD_AES_128_CFB:
    case SS_METHOD_AES_128_CTR:
    case SS_METHOD_CAMELLIA_128_CFB: return 16;
    case SS_METHOD_AES_192_CFB:
    case SS_METHOD_AES_192_CTR:
    case SS_METHOD_CAMELLIA_192_CFB: return 24;
    case SS_METHOD_AES_256_CFB:
    case SS_METHOD_AES_256_CTR:
    case SS_METHOD_CAMELLIA_256_CFB: return 32;
    default: return 0;
    }
}

static inline ss_method_t ss_method_parse(const char *name)
{
    if (!name) return SS_METHOD_INVALID;
    if (!strcmp(name, "aes-128-gcm")) return SS_METHOD_AES_128_GCM;
    if (!strcmp(name, "aes-192-gcm")) return SS_METHOD_AES_192_GCM;
    if (!strcmp(name, "aes-256-gcm")) return SS_METHOD_AES_256_GCM;
    if (!strcmp(name, "chacha20-ietf-poly1305")) return SS_METHOD_CHACHA20_IETF_POLY1305;
    if (!strcmp(name, "aes-128-cfb")) return SS_METHOD_AES_128_CFB;
    if (!strcmp(name, "aes-192-cfb")) return SS_METHOD_AES_192_CFB;
    if (!strcmp(name, "aes-256-cfb")) return SS_METHOD_AES_256_CFB;
    if (!strcmp(name, "aes-128-ctr")) return SS_METHOD_AES_128_CTR;
    if (!strcmp(name, "aes-192-ctr")) return SS_METHOD_AES_192_CTR;
    if (!strcmp(name, "aes-256-ctr")) return SS_METHOD_AES_256_CTR;
    if (!strcmp(name, "camellia-128-cfb")) return SS_METHOD_CAMELLIA_128_CFB;
    if (!strcmp(name, "camellia-192-cfb")) return SS_METHOD_CAMELLIA_192_CFB;
    if (!strcmp(name, "camellia-256-cfb")) return SS_METHOD_CAMELLIA_256_CFB;
    return SS_METHOD_INVALID;
}

static inline const char *ss_method_name(ss_method_t m)
{
    switch (m) {
    case SS_METHOD_AES_128_GCM: return "aes-128-gcm";
    case SS_METHOD_AES_192_GCM: return "aes-192-gcm";
    case SS_METHOD_AES_256_GCM: return "aes-256-gcm";
    case SS_METHOD_CHACHA20_IETF_POLY1305: return "chacha20-ietf-poly1305";
    case SS_METHOD_AES_128_CFB: return "aes-128-cfb";
    case SS_METHOD_AES_192_CFB: return "aes-192-cfb";
    case SS_METHOD_AES_256_CFB: return "aes-256-cfb";
    case SS_METHOD_AES_128_CTR: return "aes-128-ctr";
    case SS_METHOD_AES_192_CTR: return "aes-192-ctr";
    case SS_METHOD_AES_256_CTR: return "aes-256-ctr";
    case SS_METHOD_CAMELLIA_128_CFB: return "camellia-128-cfb";
    case SS_METHOD_CAMELLIA_192_CFB: return "camellia-192-cfb";
    case SS_METHOD_CAMELLIA_256_CFB: return "camellia-256-cfb";
    default: return "invalid";
    }
}

typedef struct {
    /* MD5 one-shot. */
    bool (*md5)(const uint8_t *data, size_t len, uint8_t out[16]);
    /* HMAC-SHA1 one-shot. */
    bool (*hmac_sha1)(const uint8_t *key, size_t keylen,
                      const uint8_t *data, size_t len, uint8_t out[20]);
    /* AEAD encrypt: out receives plen + SS_TAG_LEN bytes (tag appended). */
    bool (*aead_encrypt)(ss_method_t method, const uint8_t *key, int keylen,
                         const uint8_t nonce[SS_NONCE_LEN],
                         const uint8_t *plain, size_t plen, uint8_t *out);
    /* AEAD decrypt: clen includes the tag; out receives clen-16 bytes.
     * False on tag mismatch. */
    bool (*aead_decrypt)(ss_method_t method, const uint8_t *key, int keylen,
                         const uint8_t nonce[SS_NONCE_LEN],
                         const uint8_t *cipher, size_t clen, uint8_t *out);
    /* Legacy stream cipher (CFB128 / CTR). stream_init allocates an
     * opaque context for one direction (encrypt selects CFB direction;
     * CTR is symmetric) and returns NULL on error. stream_xor transforms
     * len bytes in stream order; in and out may alias. */
    void *(*stream_init)(ss_method_t method, const uint8_t *key, int keylen,
                         const uint8_t iv[SS_IV_LEN], bool encrypt);
    bool (*stream_xor)(void *ctx, const uint8_t *in, size_t len, uint8_t *out);
    void (*stream_free)(void *ctx);
} ss_crypto_t;

/* EVP_BytesToKey with MD5, no salt, one iteration (SS master key). */
static inline bool ss_master_key(const ss_crypto_t *c, const char *password,
                                 int keylen, uint8_t *out)
{
    uint8_t prev[16];
    size_t done = 0, pwlen = strlen(password);
    while (done < (size_t)keylen) {
        /* D_i = MD5(D_{i-1} || password) */
        uint8_t buf[16 + 256];
        size_t n = 0;
        if (done) {
            memcpy(buf, prev, 16);
            n = 16;
        }
        if (pwlen > sizeof(buf) - n) return false;
        memcpy(buf + n, password, pwlen);
        n += pwlen;
        if (!c->md5(buf, n, prev)) return false;
        size_t take = (size_t)keylen - done;
        if (take > 16) take = 16;
        memcpy(out + done, prev, take);
        done += take;
    }
    memset(prev, 0, sizeof(prev));
    return true;
}

/* HKDF-SHA1 (RFC 5869) with info "ss-subkey". */
static inline bool ss_subkey(const ss_crypto_t *c, const uint8_t *master,
                             const uint8_t *salt, int keylen, uint8_t *out)
{
    uint8_t prk[20];
    if (!c->hmac_sha1(salt, keylen, master, keylen, prk)) return false;
    static const char info[] = "ss-subkey";
    uint8_t t[20];
    size_t done = 0;
    uint8_t counter = 1;
    while (done < (size_t)keylen) {
        uint8_t buf[20 + sizeof(info) - 1 + 1];
        size_t n = 0;
        if (done) {
            memcpy(buf, t, 20);
            n = 20;
        }
        memcpy(buf + n, info, sizeof(info) - 1);
        n += sizeof(info) - 1;
        buf[n++] = counter++;
        if (!c->hmac_sha1(prk, 20, buf, n, t)) return false;
        size_t take = (size_t)keylen - done;
        if (take > 20) take = 20;
        memcpy(out + done, t, take);
        done += take;
    }
    memset(prk, 0, sizeof(prk));
    memset(t, 0, sizeof(t));
    return true;
}

typedef struct {
    ss_method_t method;
    int keylen;
    uint8_t subkey[SS_MAX_KEYLEN];
    uint8_t nonce[SS_NONCE_LEN];
} ss_stream_t;

static inline void ss_nonce_inc(uint8_t nonce[SS_NONCE_LEN])
{
    for (int i = 0; i < SS_NONCE_LEN; i++) {
        if (++nonce[i]) break;
    }
}

static inline bool ss_stream_init(const ss_crypto_t *c, ss_stream_t *s,
                                  ss_method_t method, const uint8_t *master,
                                  const uint8_t *salt)
{
    memset(s, 0, sizeof(*s));
    s->method = method;
    s->keylen = ss_keylen(method);
    if (!s->keylen) return false;
    return ss_subkey(c, master, salt, s->keylen, s->subkey);
}

/* Encrypt one chunk. out capacity >= plen + 2 + 2*SS_TAG_LEN.
 * Returns bytes written, 0 on error. plen must be 1..SS_MAX_PAYLOAD. */
static inline size_t ss_chunk_encrypt(const ss_crypto_t *c, ss_stream_t *s,
                                      const uint8_t *plain, size_t plen,
                                      uint8_t *out)
{
    if (!plen || plen > SS_MAX_PAYLOAD) return 0;
    uint8_t lenbe[2] = {(uint8_t)(plen >> 8), (uint8_t)plen};
    if (!c->aead_encrypt(s->method, s->subkey, s->keylen, s->nonce,
                         lenbe, 2, out)) return 0;
    ss_nonce_inc(s->nonce);
    if (!c->aead_encrypt(s->method, s->subkey, s->keylen, s->nonce,
                         plain, plen, out + 2 + SS_TAG_LEN)) return 0;
    ss_nonce_inc(s->nonce);
    return plen + 2 + 2 * SS_TAG_LEN;
}

/* Decrypt a chunk length block (2 + SS_TAG_LEN bytes). Returns payload
 * length, or -1 on error / out-of-range length. */
static inline int ss_chunk_decrypt_len(const ss_crypto_t *c, ss_stream_t *s,
                                       const uint8_t *cipher)
{
    uint8_t lenbe[2];
    if (!c->aead_decrypt(s->method, s->subkey, s->keylen, s->nonce,
                         cipher, 2 + SS_TAG_LEN, lenbe)) return -1;
    ss_nonce_inc(s->nonce);
    int plen = (lenbe[0] << 8) | lenbe[1];
    if (plen <= 0 || plen > SS_MAX_PAYLOAD) return -1;
    return plen;
}

/* Decrypt a chunk payload (plen + SS_TAG_LEN bytes) into out. */
static inline bool ss_chunk_decrypt_payload(const ss_crypto_t *c, ss_stream_t *s,
                                            const uint8_t *cipher, size_t plen,
                                            uint8_t *out)
{
    if (!c->aead_decrypt(s->method, s->subkey, s->keylen, s->nonce,
                         cipher, plen + SS_TAG_LEN, out)) return false;
    ss_nonce_inc(s->nonce);
    return true;
}

/* ---- legacy stream cipher direction ---- */

typedef struct {
    ss_method_t method;
    int keylen;
    void *ctx;
} ss_legacy_stream_t;

/* key is the EVP_BytesToKey master key (no subkey derivation). */
static inline bool ss_legacy_init(const ss_crypto_t *c, ss_legacy_stream_t *s,
                                  ss_method_t method, const uint8_t *key,
                                  const uint8_t iv[SS_IV_LEN], bool encrypt)
{
    memset(s, 0, sizeof(*s));
    s->method = method;
    s->keylen = ss_keylen(method);
    if (!s->keylen || ss_method_is_aead(method)) return false;
    s->ctx = c->stream_init(method, key, s->keylen, iv, encrypt);
    return s->ctx != NULL;
}

static inline bool ss_legacy_xor(const ss_crypto_t *c, ss_legacy_stream_t *s,
                                 const uint8_t *in, size_t len, uint8_t *out)
{
    return s->ctx && c->stream_xor(s->ctx, in, len, out);
}

static inline void ss_legacy_free(const ss_crypto_t *c, ss_legacy_stream_t *s)
{
    if (s->ctx) c->stream_free(s->ctx);
    memset(s, 0, sizeof(*s));
}
