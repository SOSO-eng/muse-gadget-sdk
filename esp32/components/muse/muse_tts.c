/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Spoken replies: see muse_tts.h. Added for the 1.75C badge build; inert
 * until >tts.url is set on the wired console. */

#include "muse_tts.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "network_proxy_tls.h"
#include "nvs.h"

static const char *TAG = "muse_tts";

#define TTS_NS "muse_tts"
#define URL_MAX 255
#define TOKEN_MAX 127
#define VOICE_MAX 63
#define TEXT_MAX 2048           /* cleaned text handed to the relay */
#define SPEAK_MAX 1500          /* bytes actually spoken (~500 zh chars) */
#define MP3_STREAM_BYTES (64 * 1024)
#define WORKER_STACK (16 * 1024)
#define FETCH_DEADLINE_US (150LL * 1000 * 1000)
/* First byte and every gap after it. The relay synthesizes sentence by
 * sentence upstream, and a slow SS tunnel has shown 15-20 s first-byte
 * delays; 10 s silently dropped speech on a healthy service. */
#define READ_TIMEOUT_MS 25000

typedef struct {
    char url[URL_MAX + 1];
    char token[TOKEN_MAX + 1];
    char voice[VOICE_MAX + 1];
    bool on;
    bool loaded;
} cfg_t;

static cfg_t s_cfg;
static portMUX_TYPE s_cfg_mux = portMUX_INITIALIZER_UNLOCKED;

enum { ST_IDLE, ST_RUNNING, ST_DONE, ST_FAILED };
static atomic_int s_state = ST_IDLE;
static atomic_bool s_cancel = false;
static atomic_bool s_test = false;      /* worker discards + reports */
static atomic_int s_error = MUSE_TTS_ERR_NONE;
static StreamBufferHandle_t s_mp3;
static SemaphoreHandle_t s_wake;
static char *s_job_text;                /* PSRAM, TEXT_MAX */
static TaskHandle_t s_worker;
static atomic_bool s_worker_claimed = false;   /* V1.0.15 lazy-create guard */

/* ---- config (NVS) ---- */

static void cfg_load_locked(void)
{
    if (s_cfg.loaded) {
        return;
    }
    s_cfg.loaded = true;
    s_cfg.on = true;
    strlcpy(s_cfg.voice, "zh-CN-XiaoxiaoNeural", sizeof(s_cfg.voice));
    nvs_handle_t h;
    if (nvs_open(TTS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t n;
    n = sizeof(s_cfg.url);
    nvs_get_str(h, "url", s_cfg.url, &n);
    n = sizeof(s_cfg.token);
    nvs_get_str(h, "token", s_cfg.token, &n);
    n = sizeof(s_cfg.voice);
    nvs_get_str(h, "voice", s_cfg.voice, &n);
    uint8_t on = 1;
    if (nvs_get_u8(h, "on", &on) == ESP_OK) {
        s_cfg.on = on != 0;
    }
    nvs_close(h);
}

static void cfg_snapshot(cfg_t *out)
{
    portENTER_CRITICAL(&s_cfg_mux);
    cfg_load_locked();
    *out = s_cfg;
    portEXIT_CRITICAL(&s_cfg_mux);
}

static bool cfg_save(const char *key, const char *value)
{
    nvs_handle_t h;
    if (nvs_open(TTS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = value ? nvs_set_str(h, key, value) : nvs_erase_key(h, key);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
}

bool muse_tts_configured(void)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    return cfg.on && cfg.url[0] != '\0';
}

bool muse_tts_relay_config(char *url, size_t url_cap, char *token, size_t token_cap)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    strlcpy(url, cfg.url, url_cap);
    strlcpy(token, cfg.token, token_cap);
    bool ok = cfg.url[0] != '\0';
    memset(&cfg, 0, sizeof(cfg));
    return ok;
}

bool muse_tts_enabled(void)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    return cfg.on;
}

void muse_tts_set_enabled(bool on)
{
    nvs_handle_t h;
    if (nvs_open(TTS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "on", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    portENTER_CRITICAL(&s_cfg_mux);
    cfg_load_locked();
    s_cfg.on = on;
    portEXIT_CRITICAL(&s_cfg_mux);
    if (!on) {
        muse_tts_cancel();   /* stop any in-flight fetch at once */
    }
}

/* ---- text cleaning ---- */

static uint32_t utf8_next(const char **pp)
{
    const uint8_t *p = (const uint8_t *)*pp;
    uint32_t cp;
    int extra;
    if (*p < 0x80) { cp = *p; extra = 0; }
    else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; extra = 1; }
    else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; extra = 2; }
    else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; extra = 3; }
    else { *pp += 1; return 0xFFFD; }
    for (int i = 1; i <= extra; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            *pp += 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    *pp += extra + 1;
    return cp;
}

size_t muse_tts_clean(const char *src, char *dst, size_t cap)
{
    if (!src || cap < 64) {
        return 0;
    }
    size_t limit = cap - 1 < SPEAK_MAX ? cap - 1 : SPEAK_MAX;
    size_t out = 0;
    bool truncated = false;
    bool line_start = true;
    const char *p = src;
    while (*p) {
        /* widget tokens and code fences */
        if (!strncmp(p, "[[", 2)) {
            const char *end = strstr(p, "]]");
            if (end) { p = end + 2; continue; }
        }
        if (!strncmp(p, "```", 3)) {
            const char *end = strstr(p + 3, "```");
            p = end ? end + 3 : p + strlen(p);
            continue;
        }
        /* bare URLs */
        if (!strncmp(p, "http://", 7) || !strncmp(p, "https://", 8)) {
            while (*p && *p != ' ' && *p != '\n' && *p != ')' && *p != ']') p++;
            continue;
        }
        /* markdown link/image: keep the label, drop the target */
        if (*p == '[' || (*p == '!' && p[1] == '[')) {
            const char *label = p + (*p == '!' ? 2 : 1);
            const char *close = strchr(label, ']');
            if (close && close[1] == '(') {
                const char *end = strchr(close, ')');
                if (end) {
                    if (*p != '!') {    /* image alt text is not spoken */
                        size_t n = (size_t)(close - label);
                        if (out + n > limit) n = limit - out;
                        memcpy(dst + out, label, n);
                        out += n;
                    }
                    p = end + 1;
                    line_start = false;
                    continue;
                }
            }
        }
        if (line_start && *p == '|') {          /* table row */
            while (*p && *p != '\n') p++;
            continue;
        }
        const char *start = p;
        uint32_t cp = utf8_next(&p);
        size_t n = (size_t)(p - start);
        if (cp == '\n' || cp == '\r' || cp == '\t' || cp == ' ') {
            if (out && dst[out - 1] != ' ' && out < limit) {
                dst[out++] = ' ';
            }
            if (cp == '\n') line_start = true;
            continue;
        }
        if (cp == '#' || cp == '*' || cp == '`' || cp == '~' ||
            (cp == '>' && line_start) || (cp == '-' && line_start && p[0] == ' ')) {
            continue;                           /* markdown markers */
        }
        if (cp >= 0x1F000 || (cp >= 0x2600 && cp <= 0x27BF) ||
            cp == 0xFE0F || cp == 0x200D || cp == 0xFFFD) {
            continue;                           /* emoji / symbols */
        }
        line_start = false;
        if (out + n > limit) {
            truncated = true;
            break;
        }
        memcpy(dst + out, start, n);
        out += n;
    }
    while (out && dst[out - 1] == ' ') out--;
    if (truncated) {
        /* back off to the last sentence end, then say there is more */
        size_t cut = out;
        while (cut > limit / 2) {
            if (!strncmp(dst + cut - 3, "。", 3) || !strncmp(dst + cut - 3, "！", 3) ||
                !strncmp(dst + cut - 3, "？", 3)) {
                break;
            }
            cut--;
        }
        if (cut > limit / 2) {
            out = cut;
        }
        const char *tail = "后续内容请看屏幕。";
        size_t tn = strlen(tail);
        if (out + tn < cap - 1) {
            memcpy(dst + out, tail, tn);
            out += tn;
        }
    }
    dst[out] = '\0';
    /* nothing but punctuation/space is not speakable */
    for (size_t i = 0; i < out; i++) {
        if ((uint8_t)dst[i] >= 0x80 || (dst[i] >= '0' && dst[i] <= '9') ||
            (dst[i] >= 'a' && dst[i] <= 'z') || (dst[i] >= 'A' && dst[i] <= 'Z')) {
            return out;
        }
    }
    dst[0] = '\0';
    return 0;
}

/* ---- fetch worker ---- */

static bool fetch_mp3(const cfg_t *cfg, const char *text, bool test)
{
    cJSON *body = cJSON_CreateObject();
    if (!body) return false;
    cJSON_AddStringToObject(body, "model", "edge-tts");
    cJSON_AddStringToObject(body, "input", text);
    cJSON_AddStringToObject(body, "voice", cfg->voice);
    cJSON_AddStringToObject(body, "response_format", "mp3");
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!json) return false;

    bool use_tls = !strncmp(cfg->url, "https://", 8);
    network_proxy_config_t proxy;
    network_proxy_get_active(&proxy);
    atomic_store(&s_error, MUSE_TTS_ERR_NONE);
    bool use_proxy = proxy.type != NETWORK_PROXY_OFF;
    network_proxy_wipe(&proxy, sizeof(proxy));
    esp_transport_handle_t transport = use_proxy ? network_proxy_http_transport(use_tls) : NULL;
    if (use_proxy && !transport) {
        atomic_store(&s_error, MUSE_TTS_ERR_CONNECT);
        cJSON_free(json);
        return false;
    }

    esp_http_client_config_t http_cfg = {
        .url = cfg->url,
        .timeout_ms = READ_TIMEOUT_MS,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
#if CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT
    http_cfg.transport = transport;
#else
    if (transport) {
        esp_transport_destroy(transport);
        cJSON_free(json);
        atomic_store(&s_error, MUSE_TTS_ERR_CONNECT);
        ESP_LOGE(TAG, "proxy requires CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT=y");
        return false;
    }
#endif
    esp_http_client_handle_t c = esp_http_client_init(&http_cfg);
    bool ok = false;
    size_t total = 0;
    int status = 0;
    if (c) {
        esp_http_client_set_method(c, HTTP_METHOD_POST);
        esp_http_client_set_header(c, "Content-Type", "application/json");
        if (cfg->token[0]) {
            char auth[TOKEN_MAX + 8];
            snprintf(auth, sizeof(auth), "Bearer %s", cfg->token);
            esp_http_client_set_header(c, "Authorization", auth);
            memset(auth, 0, sizeof(auth));
        }
        int64_t deadline = esp_timer_get_time() + FETCH_DEADLINE_US;
        if (esp_http_client_open(c, (int)strlen(json)) != ESP_OK ||
            esp_http_client_write(c, json, (int)strlen(json)) != (int)strlen(json) ||
            esp_http_client_fetch_headers(c) < 0) {
            /* Connect/TLS/proxy failure, or headers never arrived within
             * READ_TIMEOUT_MS: the relay could not be reached in time. */
            atomic_store(&s_error, MUSE_TTS_ERR_CONNECT);
        } else {
            status = esp_http_client_get_status_code(c);
            if (status != 200) {
                atomic_store(&s_error, MUSE_TTS_ERR_REJECTED);
            } else {
                uint8_t *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                ok = buf != NULL;
                while (ok && !atomic_load(&s_cancel) && esp_timer_get_time() < deadline) {
                    int n = esp_http_client_read(c, (char *)buf, 4096);
                    if (n < 0) {
                        atomic_store(&s_error, MUSE_TTS_ERR_TIMEOUT);
                        ok = false;
                    } else if (n == 0) {
                        break;          /* end of stream */
                    } else {
                        total += (size_t)n;
                        if (!test) {
                            /* flow control: the session drains as it plays;
                             * a full buffer just waits (cancel breaks out) */
                            size_t sent = 0;
                            /* V1.0.37: the fetch deadline applies here
                             * too. Before, a session that stopped
                             * draining (turn ended without cancel)
                             * left the worker busy forever, and every
                             * later reply waited out the 35 s busy
                             * path. */
                            while (sent < (size_t)n && !atomic_load(&s_cancel) &&
                                   esp_timer_get_time() < deadline) {
                                sent += xStreamBufferSend(s_mp3, buf + sent,
                                                          (size_t)n - sent,
                                                          pdMS_TO_TICKS(200));
                            }
                            if (sent < (size_t)n) ok = false;
                        }
                    }
                }
                free(buf);
                if (!ok && atomic_load(&s_error) == MUSE_TTS_ERR_NONE &&
                    !atomic_load(&s_cancel)) {
                    atomic_store(&s_error, esp_timer_get_time() >= deadline
                                               ? MUSE_TTS_ERR_TIMEOUT
                                               : MUSE_TTS_ERR_OTHER);
                }
            }
        }
        esp_http_client_cleanup(c);
    }
    if (transport) esp_transport_destroy(transport);
    cJSON_free(json);
    if (atomic_load(&s_cancel)) {
        ESP_LOGI(TAG, "fetch cancelled after %u bytes", (unsigned)total);
        return false;
    }
    if (ok && total == 0) {
        atomic_store(&s_error, MUSE_TTS_ERR_TIMEOUT);
    }
    ESP_LOGI(TAG, "fetch %s: status %d, %u MP3 bytes", ok ? "done" : "failed",
             status, (unsigned)total);
    if (test) {
        printf("@tts.test %s status=%d bytes=%u\n", ok ? "ok" : "failed",
               status, (unsigned)total);
        fflush(stdout);
    }
    return ok && total > 0;
}

static void worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_wake, portMAX_DELAY);
        cfg_t cfg;
        cfg_snapshot(&cfg);
        bool ok = fetch_mp3(&cfg, s_job_text, atomic_load(&s_test));
        atomic_store(&s_state, ok ? ST_DONE : ST_FAILED);
        memset(&cfg, 0, sizeof(cfg));
    }
}

static bool ensure_worker(void)
{
    if (s_worker) {
        return true;
    }
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_worker_claimed, &expected, true)) {
        return s_worker != NULL;   /* another thread is creating it */
    }
    if (!s_mp3) {
        s_mp3 = xStreamBufferCreateWithCaps(MP3_STREAM_BYTES, 1,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_wake) {
        s_wake = xSemaphoreCreateBinary();
    }
    if (!s_job_text) {
        s_job_text = heap_caps_malloc(TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_mp3 || !s_wake || !s_job_text) {
        ESP_LOGE(TAG, "no memory for TTS worker");
        atomic_store(&s_worker_claimed, false);
        return false;
    }
    if (xTaskCreateWithCaps(worker_task, "muse_tts", WORKER_STACK, NULL, 4,
                            &s_worker, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_worker = NULL;
        ESP_LOGE(TAG, "couldn't start TTS worker");
        atomic_store(&s_worker_claimed, false);
        return false;
    }
    return true;
}

static bool start_job(const char *text, bool test)
{
    if (!muse_tts_configured() || !ensure_worker()) {
        return false;
    }
    int expected = ST_IDLE;
    /* a finished job the session already drained may be reused */
    if (!atomic_compare_exchange_strong(&s_state, &expected, ST_RUNNING)) {
        if (expected == ST_RUNNING) {
            return false;
        }
        atomic_store(&s_state, ST_RUNNING);
    }
    xStreamBufferReset(s_mp3);
    strlcpy(s_job_text, text, TEXT_MAX);
    atomic_store(&s_test, test);
    atomic_store(&s_cancel, false);
    xSemaphoreGive(s_wake);
    return true;
}

bool muse_tts_start(const char *text)
{
    return start_job(text, false);
}

size_t muse_tts_poll(uint8_t *buf, size_t cap, int *state)
{
    size_t n = s_mp3 ? xStreamBufferReceive(s_mp3, buf, cap, 0) : 0;
    int st = atomic_load(&s_state);
    if (st == ST_DONE) {
        *state = xStreamBufferIsEmpty(s_mp3) ? 1 : 0;
    } else if (st == ST_FAILED) {
        *state = xStreamBufferIsEmpty(s_mp3) ? -1 : 0;
    } else {
        *state = 0;
    }
    return n;
}

void muse_tts_cancel(void)
{
    atomic_store(&s_cancel, true);
}

bool muse_tts_busy(void)
{
    return atomic_load(&s_state) == ST_RUNNING;
}

bool muse_tts_wait_idle(int timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (atomic_load(&s_state) == ST_RUNNING) {
        if (esp_timer_get_time() >= deadline) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return true;
}

muse_tts_err_t muse_tts_last_error(void)
{
    return (muse_tts_err_t)atomic_load(&s_error);
}

/* ---- console ---- */

bool muse_tts_console(char *line, bool wired)
{
    if (strncmp(line, "tts", 3) != 0) {
        return false;
    }
    const char *rest = line + 3;
    if (!strcmp(rest, "?") || !strcmp(rest, ".status")) {
        cfg_t cfg;
        cfg_snapshot(&cfg);
        printf("@tts {\"configured\":%s,\"on\":%s,\"url\":%s,\"token\":%s,\"voice\":\"%s\"}\n",
               cfg.url[0] ? "true" : "false", cfg.on ? "true" : "false",
               cfg.url[0] ? "true" : "false", cfg.token[0] ? "true" : "false",
               cfg.voice);
        fflush(stdout);
        memset(&cfg, 0, sizeof(cfg));
        return true;
    }
    if (!strcmp(rest, ".on") || !strcmp(rest, ".off")) {
        bool on = rest[1] == 'o' && rest[2] == 'n';
        muse_tts_set_enabled(on);   /* shared with Settings > Sound */
        printf("@tts %s\n", on ? "on" : "off");
        fflush(stdout);
        return true;
    }
    if (!strncmp(rest, ".test=", 6)) {
        char clean[TEXT_MAX];
        if (!muse_tts_clean(rest + 6, clean, sizeof(clean))) {
            printf("@tts.test nothing to speak\n");
        } else if (!muse_tts_configured()) {
            printf("@tts.test not configured (set >tts.url= first)\n");
        } else if (!start_job(clean, true)) {
            printf("@tts.test busy or no memory\n");
        } else {
            printf("@tts.test fetching...\n");
        }
        fflush(stdout);
        return true;
    }
    struct { const char *prefix; const char *key; size_t max; bool secret; } fields[] = {
        { ".url=", "url", URL_MAX, false },
        { ".token=", "token", TOKEN_MAX, true },
        { ".voice=", "voice", VOICE_MAX, false },
    };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        size_t plen = strlen(fields[i].prefix);
        if (strncmp(rest, fields[i].prefix, plen) != 0) {
            continue;
        }
        char *value = (char *)rest + plen;
        /* A url/token/voice never contains a space or control character:
         * cut the value there, so trailing paste debris cannot inflate it. */
        for (char *p = value; *p; p++) {
            if ((unsigned char)*p <= ' ') {
                *p = '\0';
                break;
            }
        }
        if (!wired && fields[i].secret) {
            printf("@tts.%s refused on a wireless console\n", fields[i].key);
            fflush(stdout);
            return true;
        }
        if (strlen(value) > fields[i].max) {
            printf("@tts.%s too long (max %u, got %u)\n", fields[i].key,
                   (unsigned)fields[i].max, (unsigned)strlen(value));
            fflush(stdout);
            return true;
        }
        bool clear = value[0] == '\0';
        if (!cfg_save(fields[i].key, clear ? NULL : value)) {
            printf("@tts.%s save failed\n", fields[i].key);
            fflush(stdout);
            return true;
        }
        portENTER_CRITICAL(&s_cfg_mux);
        cfg_load_locked();
        if (!strcmp(fields[i].key, "url")) strlcpy(s_cfg.url, value, sizeof(s_cfg.url));
        if (!strcmp(fields[i].key, "token")) strlcpy(s_cfg.token, value, sizeof(s_cfg.token));
        if (!strcmp(fields[i].key, "voice")) {
            strlcpy(s_cfg.voice, clear ? "zh-CN-XiaoxiaoNeural" : value, sizeof(s_cfg.voice));
        }
        portEXIT_CRITICAL(&s_cfg_mux);
        printf("@tts.%s %s\n", fields[i].key, clear ? "cleared" : "set");
        fflush(stdout);
        return true;
    }
    return false;
}
