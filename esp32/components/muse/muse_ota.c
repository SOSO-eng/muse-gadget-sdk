/*
 * Custom OTA via the user's TTS relay: see muse_ota.h. Added for the 1.75C
 * badge build; inert until the TTS relay is configured and the user asks
 * for an update by hand.
 */

#include "muse_ota.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "psa/crypto.h"
#include "muse_portal.h"
#include "muse_ss.h"
#include "muse_wifi.h"
#include "muse_tts.h"
#include "network_proxy_tls.h"

static const char *TAG = "muse_ota";

#define WORKER_STACK (16 * 1024)
#define READ_TIMEOUT_MS 15000
#define DEADLINE_US (10LL * 60 * 1000 * 1000)
#define CHUNK_BYTES 4096
#define MANIFEST_MAX 4096

static atomic_bool s_busy = false;
static atomic_bool s_install = false;
static SemaphoreHandle_t s_wake;
static TaskHandle_t s_worker;
static char s_status[128] = "Custom firmware " MUSE_CUSTOM_FW_ID
                            ". Tap Check for update; installs from your relay server.";
static portMUX_TYPE s_status_mux = portMUX_INITIALIZER_UNLOCKED;

static void set_status(const char *fmt, ...)
{
    char buf[sizeof(s_status)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    portENTER_CRITICAL(&s_status_mux);
    strlcpy(s_status, buf, sizeof(s_status));
    portEXIT_CRITICAL(&s_status_mux);
    ESP_LOGI(TAG, "%s", buf);
}

void muse_ota_status(char *out, unsigned cap)
{
    portENTER_CRITICAL(&s_status_mux);
    strlcpy(out, s_status, cap);
    portEXIT_CRITICAL(&s_status_mux);
}

bool muse_ota_busy(void)
{
    return atomic_load(&s_busy);
}

/* Relay base: the TTS URL minus its /v1/audio/speech path. */
static bool relay_base(char *base, size_t cap, char *token, size_t token_cap)
{
    char url[256];
    if (!muse_tts_relay_config(url, sizeof(url), token, token_cap) || !url[0]) {
        return false;
    }
    const char *suffix = "/v1/audio/speech";
    size_t n = strlen(url), sn = strlen(suffix);
    if (n > sn && !strcmp(url + n - sn, suffix)) {
        url[n - sn] = '\0';
    }
    /* trim trailing slashes */
    n = strlen(url);
    while (n > 0 && url[n - 1] == '/') {
        url[--n] = '\0';
    }
    strlcpy(base, url, cap);
    return base[0] != '\0';
}

/* GET with the relay token through the active proxy. Caller cleans up the
 * client and destroys the transport after. NULL on setup failure. */
static esp_http_client_handle_t http_get(const char *url, const char *token,
                                         esp_transport_handle_t *transport_out)
{
    *transport_out = NULL;
    bool use_tls = !strncmp(url, "https://", 8);
    network_proxy_config_t proxy;
    network_proxy_get_active(&proxy);
    bool use_proxy = proxy.type != NETWORK_PROXY_OFF;
    network_proxy_wipe(&proxy, sizeof(proxy));
    esp_transport_handle_t transport = use_proxy ? network_proxy_http_transport(use_tls) : NULL;
    if (use_proxy && !transport) {
        return NULL;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = READ_TIMEOUT_MS,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
#if CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT
    cfg.transport = transport;
#else
    if (transport) {
        esp_transport_destroy(transport);
        ESP_LOGE(TAG, "proxy requires CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT=y");
        return NULL;
    }
#endif
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        if (transport) esp_transport_destroy(transport);
        return NULL;
    }
    if (token && token[0]) {
        char auth[160];
        snprintf(auth, sizeof(auth), "Bearer %s", token);
        esp_http_client_set_header(c, "Authorization", auth);
        memset(auth, 0, sizeof(auth));
    }
    *transport_out = transport;
    return c;
}

typedef struct {
    char version[64];
    char file[128];
    char sha256[65];
    long size;
} manifest_t;

/* 0 ok; 401/403 auth; other HTTP status; -1 network/no response; -2 bad body */
static int fetch_manifest(const char *base, const char *token, manifest_t *out)
{
    char url[384];
    snprintf(url, sizeof(url), "%s/ota/manifest.json", base);
    esp_transport_handle_t transport;
    esp_http_client_handle_t c = http_get(url, token, &transport);
    int result = -1;
    char *body = NULL;
    size_t got = 0;
    if (c && esp_http_client_open(c, 0) == ESP_OK &&
        esp_http_client_fetch_headers(c) >= 0) {
        int code = esp_http_client_get_status_code(c);
        if (code != 200) result = code;
    }
    if (result == -1 && c && esp_http_client_get_status_code(c) == 200) {
        body = heap_caps_malloc(MANIFEST_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        got = 0;
        while (body && got < MANIFEST_MAX - 1) {
            int n = esp_http_client_read(c, body + got, (int)(MANIFEST_MAX - 1 - got));
            if (n < 0) { got = 0; break; }
            if (n == 0) break;
            got += (size_t)n;
        }
        if (body && got > 0) {
            body[got] = '\0';
            cJSON *root = cJSON_Parse(body);
            if (root) {
                const cJSON *version = cJSON_GetObjectItem(root, "version");
                const cJSON *file = cJSON_GetObjectItem(root, "file");
                const cJSON *sha = cJSON_GetObjectItem(root, "sha256");
                const cJSON *size = cJSON_GetObjectItem(root, "size");
                if (cJSON_IsString(version) && cJSON_IsString(sha) &&
                    strlen(sha->valuestring) == 64) {
                    strlcpy(out->version, version->valuestring, sizeof(out->version));
                    strlcpy(out->sha256, sha->valuestring, sizeof(out->sha256));
                    strlcpy(out->file,
                            cJSON_IsString(file) ? file->valuestring : "firmware.bin",
                            sizeof(out->file));
                    out->size = cJSON_IsNumber(size) ? (long)size->valuedouble : 0;
                    result = 0;
                }
                cJSON_Delete(root);
            }
        }
    }
    if (result == -1 && body && got > 0) result = -2;  /* 200 but unparseable */
    free(body);
    if (c) esp_http_client_cleanup(c);
    if (transport) esp_transport_destroy(transport);
    return result;
}

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int download_and_install(const char *base, const char *token,
                                 const manifest_t *m)
{
    char url[512];
    if (!strncmp(m->file, "http://", 7) || !strncmp(m->file, "https://", 8)) {
        strlcpy(url, m->file, sizeof(url));
    } else {
        /* file is a bare name under <base>/ota/; refuse path tricks */
        if (strchr(m->file, '/') || strstr(m->file, "..")) {
            set_status("Failed: bad file name in manifest");
            return 0;
        }
        snprintf(url, sizeof(url), "%s/ota/%s", base, m->file);
    }
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target) {
        set_status("Failed: no OTA slot");
        return 0;
    }
    if (m->size > 0 && m->size > (long)target->size) {
        set_status("Failed: image larger than OTA slot");
        return 0;
    }
    /* Shed everything that competes for internal RAM before
     * downloading (v12 regression: portal auto-login added a periodic
     * direct HTTP/TLS episode plus 2 KB of .bss, the session relay
     * connection's keepalive kept it "not idle" so close_idle shed
     * nothing, and the gate below failed on every tap, restart or not):
     * stop TTS, suspend the portal worker and wait out its current
     * request, and close ALL SS relay connections (each holds a
     * 5120-byte internal-RAM stack; owners reconnect by themselves and
     * the download dials a fresh one). Portal resumes when the update
     * episode ends (worker_task / starter failure path). */
    set_status("Preparing update...");
    muse_tts_cancel();
    muse_portal_suspend();
    for (int i = 0; i < 90 && muse_portal_busy(); i++) {
        vTaskDelay(pdMS_TO_TICKS(100));   /* one portal HTTP timeout max */
    }
    if (muse_ss_close_all() > 0) {
        vTaskDelay(pdMS_TO_TICKS(400));   /* let relay tasks exit/free */
    }
    /* Fail soft, never crash. Actual internal-RAM need from here: the
     * chunk buffer below (contiguous; 1 KB when memory is tight), one
     * fresh SS relay task stack (5120, contiguous) when downloading
     * through SS, plus small structs; HTTP client buffers (4 KB/1 KB)
     * and TLS go to PSRAM (SPIRAM_MALLOC_ALWAYSINTERNAL=1024,
     * MBEDTLS_EXTERNAL_MEM_ALLOC). So the real gate is one block that
     * fits the relay stack (>= 6 KB with overhead) and enough total
     * free for chunk + relay + structs (>= 16 KB) -- the v11 gate
     * (largest >= 12 KB and free >= 24 KB) was unreachable once the
     * portal worker, session and this 16 KB worker stack were all
     * resident. */
    size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "download %s: internal free %u largest %u, stack free %u",
             m->version, (unsigned)int_free, (unsigned)int_largest,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    if (int_largest < 6 * 1024 || int_free < 16 * 1024) {
        set_status("Failed: low memory (free %uK, largest %uK). "
                   "Restart, tap Check once, then wait.",
                   (unsigned)(int_free / 1024),
                   (unsigned)(int_largest / 1024));
        return 0;
    }
    /* Internal RAM chunk buffer: flash writes disable the cache, so keep
     * everything the write path touches out of PSRAM. When the largest
     * block is tight use a 1 KB chunk so the 5120-byte relay stack
     * still gets a contiguous block when the download dials. */
    size_t chunk = int_largest >= 12 * 1024 ? CHUNK_BYTES : 1024;
    uint8_t *buf = heap_caps_malloc(chunk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf) {
        chunk = 1024;
        buf = heap_caps_malloc(chunk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    esp_transport_handle_t transport;
    esp_http_client_handle_t c = http_get(url, token, &transport);
    esp_ota_handle_t update = 0;
    bool writing = false;
    int ok = 0;
    psa_hash_operation_t sha = PSA_HASH_OPERATION_INIT;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_setup(&sha, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        set_status("Failed: hash init");
        free(buf);
        if (c) esp_http_client_cleanup(c);
        if (transport) esp_transport_destroy(transport);
        return 0;
    }
    long total = 0;
    long last_pct = -1;
    int64_t deadline = esp_timer_get_time() + DEADLINE_US;

    if (!c || !buf) {
        set_status("Failed: out of memory");
        goto done;
    }
    if (esp_http_client_open(c, 0) != ESP_OK ||
        esp_http_client_fetch_headers(c) < 0 ||
        esp_http_client_get_status_code(c) != 200) {
        int code = esp_http_client_get_status_code(c);
        if (code == 401 || code == 403) {
            set_status("Failed: relay rejected token (HTTP %d)", code);
        } else {
            set_status("Failed: download did not start (HTTP %d)", code);
            ok = -1;   /* network not ready / server unreachable: retry */
        }
        goto done;
    }
    if (esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &update) != ESP_OK) {
        set_status("Failed: could not open OTA slot");
        goto done;
    }
    writing = true;
    for (;;) {
        if (esp_timer_get_time() > deadline) {
            set_status("Failed: download timed out");
            ok = -1;
            goto done;
        }
        int n = esp_http_client_read(c, (char *)buf, (int)chunk);
        if (n < 0) {
            set_status("Failed: connection lost at %ld bytes", total);
            ok = -1;
            goto done;
        }
        if (n == 0) break;
        psa_hash_update(&sha, buf, (size_t)n);
        if (esp_ota_write(update, buf, (size_t)n) != ESP_OK) {
            set_status("Failed: flash write error");
            goto done;
        }
        total += n;
        if (m->size > 0) {
            long pct = total * 100 / m->size;
            if (pct != last_pct) {   /* don't spam log/UI every chunk */
                last_pct = pct;
                set_status("Downloading %s: %ld%%", m->version, pct);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    if (m->size > 0 && total != m->size) {
        set_status("Failed: size mismatch (%ld of %ld)", total, m->size);
        goto done;
    }
    uint8_t digest[32];
    size_t digest_len = 0;
    if (psa_hash_finish(&sha, digest, sizeof(digest), &digest_len) != PSA_SUCCESS ||
        digest_len != 32) {
        set_status("Failed: hash finish");
        goto done;
    }
    for (int i = 0; i < 32; i++) {
        int hi = hexval(m->sha256[i * 2]), lo = hexval(m->sha256[i * 2 + 1]);
        if (hi < 0 || lo < 0 || digest[i] != (uint8_t)(hi * 16 + lo)) {
            set_status("Failed: SHA-256 mismatch, not installed");
            goto done;
        }
    }
    set_status("Verifying %s...", m->version);
    esp_err_t err = esp_ota_end(update);   /* image SHA-256 + signature */
    writing = false;
    if (err != ESP_OK) {
        set_status("Failed: image verification (%s)", esp_err_to_name(err));
        goto done;
    }
    if (esp_ota_set_boot_partition(target) != ESP_OK) {
        set_status("Failed: could not set boot slot");
        goto done;
    }
    ok = 1;
    set_status("Installed %s, restarting...", m->version);
done:
    if (writing) esp_ota_abort(update);
    psa_hash_abort(&sha);
    free(buf);
    if (c) esp_http_client_cleanup(c);
    if (transport) esp_transport_destroy(transport);
    return ok;
}


/* Wait up to 30 s for Wi-Fi, and for the SS relay listener when SS is the
 * active route. True when ready to dial. */
static bool wait_network_ready(void)
{
    for (int i = 0; i < 60; i++) {
        if (muse_wifi_connected()) {
            if (!muse_ss_active()) return true;
            network_proxy_config_t proxy;
            muse_ss_proxy_override(&proxy);   /* starts listener lazily */
            network_proxy_wipe(&proxy, sizeof(proxy));
            if (muse_ss_relay_ready()) return true;
            set_status("Waiting for SS relay...");
        } else {
            set_status("Waiting for Wi-Fi...");
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    return muse_wifi_connected() && (!muse_ss_active() || muse_ss_relay_ready());
}

static int fetch_manifest_retry(const char *base, const char *token, manifest_t *m)
{
    int fr = -1;
    for (int attempt = 0; attempt < 4; attempt++) {
        if (attempt > 0) {
            set_status("Relay unreachable, retry %d/3 (network/SS not through)...", attempt);
            vTaskDelay(pdMS_TO_TICKS(2000 << (attempt - 1)));  /* 2/4/8 s */
            wait_network_ready();
        }
        fr = fetch_manifest(base, token, m);
        if (fr != -1) break;   /* only network failures retry */
    }
    return fr;
}

static bool download_retry(const char *base, const char *token, const manifest_t *m)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {
            set_status("Retrying download %d/2...", attempt);
            vTaskDelay(pdMS_TO_TICKS(3000 * attempt));
            if (!wait_network_ready()) {
                set_status("Failed: network not ready (Wi-Fi/SS). Switch to phone hotspot, tap Check once.");
                return false;
            }
        }
        int r = download_and_install(base, token, m);
        if (r >= 0) return r == 1;
    }
    return false;
}

static void worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_wake, portMAX_DELAY);
        char base[256], token[160];
        if (!relay_base(base, sizeof(base), token, sizeof(token))) {
            set_status("Failed: relay not configured (set >tts.url= first)");
            muse_portal_resume();
            atomic_store(&s_busy, false);
            continue;
        }
        /* Right after boot Wi-Fi/SS may not be up yet (v9->v10 hit
         * "could not fetch manifest" this way): wait, then retry. */
        if (!wait_network_ready()) {
            set_status("Failed: network not ready (Wi-Fi/SS). Switch to phone hotspot, tap Check once.");
            memset(token, 0, sizeof(token));
            muse_portal_resume();
            atomic_store(&s_busy, false);
            continue;
        }
        /* Shed before fetching the manifest too, not just before the
         * download: the manifest GET dials a fresh SS relay connection
         * (5120-byte internal stack, one of only 4 relay slots). With
         * the portal worker running direct HTTP episodes (on a phone
         * hotspot its probes fail/intercept and it retries), the
         * session/TTS connections resident and internal RAM fragmented,
         * that dial was dropped -- surfacing as "relay unreachable"
         * on a hotspot+SS chain that otherwise works (v12 report;
         * server and relay verified healthy). If a portal episode is
         * mid-login (company Wi-Fi), let it finish first: the update
         * needs the network it is opening. */
        if (muse_portal_busy()) {
            set_status("Waiting for portal login...");
            for (int i = 0; i < 300 && muse_portal_busy(); i++) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
        }
        muse_tts_cancel();
        muse_portal_suspend();
        for (int i = 0; i < 90 && muse_portal_busy(); i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (muse_ss_close_all() > 0) {
            vTaskDelay(pdMS_TO_TICKS(400));
        }
        set_status("Checking for update...");
        manifest_t m = {0};
        int fr = fetch_manifest_retry(base, token, &m);
        if (fr != 0) {
            if (fr == 401 || fr == 403) {
                set_status("Failed: relay rejected token (HTTP %d)", fr);
            } else if (fr == -2) {
                set_status("Failed: bad manifest from relay");
            } else if (fr > 0) {
                set_status("Failed: relay answered HTTP %d", fr);
            } else {
                set_status("Failed: network not through (portal not logged in or SS down). Switch to phone hotspot, tap Check once.");
            }
        } else if (!strcmp(m.version, MUSE_CUSTOM_FW_ID)) {
            set_status("Up to date (%s)", MUSE_CUSTOM_FW_ID);
        } else if (!atomic_load(&s_install)) {
            set_status("Update available: %s (running %s)", m.version,
                       MUSE_CUSTOM_FW_ID);
        } else if (download_retry(base, token, &m)) {
            memset(token, 0, sizeof(token));
            vTaskDelay(pdMS_TO_TICKS(1000));   /* let the status show */
            esp_restart();                     /* PENDING_VERIFY health check */
        }
        memset(token, 0, sizeof(token));
        muse_portal_resume();   /* download shed suspended it */
        atomic_store(&s_busy, false);
    }
}

static bool ensure_worker(void)
{
    if (s_worker) {
        return true;
    }
    if (!s_wake) {
        s_wake = xSemaphoreCreateBinary();
    }
    /* The stack MUST be internal RAM, unlike the TTS worker's PSRAM stack:
     * esp_ota_write erases flash sectors, which disables the cache, and on
     * the S3 that makes PSRAM (including a PSRAM stack) inaccessible ->
     * illegal cache access panic on the first chunk. The official OTA task
     * (main/ota.c) uses a plain internal-RAM xTaskCreate for this reason. */
    if (!s_wake ||
        xTaskCreate(worker_task, "muse_ota", WORKER_STACK, NULL, 4,
                    &s_worker) != pdPASS) {
        s_worker = NULL;
        ESP_LOGE(TAG, "couldn't start OTA worker (internal free %u, largest %u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return false;
    }
    return true;
}

/* First tap after boot has to create the worker (16 KB internal-RAM
 * stack, the hardest allocation). That used to run in the caller --
 * the LVGL UI task -- including a shed + 400 ms vTaskDelay, so every
 * tap froze the screen and repeated taps while memory was tight
 * wedged the UI (v12 report). Now a throwaway PSRAM-stack starter
 * task does the shedding/creation; muse_ota_start never blocks, and
 * taps while busy are dropped by the s_busy CAS. */
static void starter_task(void *arg)
{
    (void)arg;
    set_status("Preparing update...");
    muse_tts_cancel();
    muse_portal_suspend();
    for (int i = 0; i < 90 && muse_portal_busy(); i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    muse_ss_close_all();
    vTaskDelay(pdMS_TO_TICKS(400));   /* let relay tasks exit/free */
    bool ok = false;
    for (int i = 0; i < 3 && !ok; i++) {
        ok = ensure_worker();
        if (!ok) vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (ok) {
        xSemaphoreGive(s_wake);   /* worker resumes portal at episode end */
    } else {
        set_status("Failed: out of memory. Restart, tap Check once, then wait.");
        muse_portal_resume();
        atomic_store(&s_busy, false);
    }
    vTaskDelete(NULL);
}

bool muse_ota_start(bool install)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_busy, &expected, true)) {
        return false;   /* already checking/downloading: drop the tap */
    }
    atomic_store(&s_install, install);
    if (s_worker) {
        xSemaphoreGive(s_wake);
        return true;
    }
    if (xTaskCreateWithCaps(starter_task, "muse_ota_start", 4096, NULL, 4,
                            NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        atomic_store(&s_busy, false);
        set_status("Failed: out of memory");
        return false;
    }
    return true;
}

bool muse_ota_console(char *line, bool wired)
{
    (void)wired;
    if (strncmp(line, "ota", 3) != 0) {
        return false;
    }
    const char *rest = line + 3;
    if (!strcmp(rest, "?") || !strcmp(rest, ".status")) {
        char status[sizeof(s_status)];
        muse_ota_status(status, sizeof(status));
        printf("@ota {\"fw\":\"%s\",\"busy\":%s,\"status\":\"%s\"}\n",
               MUSE_CUSTOM_FW_ID, muse_ota_busy() ? "true" : "false", status);
    } else if (!strcmp(rest, ".check")) {
        printf("@ota %s\n", muse_ota_start(false) ? "checking..." : "busy");
    } else if (!strcmp(rest, ".update")) {
        printf("@ota %s\n", muse_ota_start(true) ? "updating..." : "busy");
    } else {
        return false;
    }
    fflush(stdout);
    return true;
}
