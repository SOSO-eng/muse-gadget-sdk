/* V1.0.24: usage ring data -- see muse_usage.h. Fetch is a small
 * GET of /ota/manifest.json through the active proxy (SS), same
 * path/token as OTA and crash-log upload. One-shot task, at most
 * every 30 min; V1.0.26: first fetch as soon as Wi-Fi is up,
 * failures retry after 30 s (was 20 s first delay + 5 min retry,
 * so a fresh boot showed "--" for minutes) and log their stage
 * to the crash-log event ring. The NVS cache save is deferred to
 * the poll caller: committing flash from the PSRAM-stack fetch
 * task risks the cache-off/PSRAM trap behind earlier crashes. */
#include "muse_usage.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "muse_chat.h"
#include "muse_crashlog.h"
#include "muse_ss.h"
#include "muse_tts.h"
#include "muse_wifi.h"
#include "network_proxy_tls.h"
#include "nvs.h"

static const char *TAG = "muse_usage";
#define FETCH_EVERY_US (30LL * 60 * 1000000)
#define RETRY_AFTER_US (30LL * 1000000)

static atomic_bool s_busy;
static atomic_llong s_busy_since_us;
static atomic_llong s_fail_us;
static char s_fail_code[12];
static atomic_int s_pct = -1;
static char s_reset[8];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_next_fetch_us;
static bool s_loaded;
static atomic_bool s_save_pending;

/* V1.0.31: diagnostic log of every fetch, for the Developer
 * crash-log upload. FAIL FIELD persisted through the cache and
 * truncation fixes, so record the whole exchange -- route, HTTP
 * status, content-length vs bytes actually read, the body head
 * as received, parse outcome, stage timings -- and let Muse
 * read it back from the relay instead of guessing. PSRAM buffer,
 * append-only with oldest-half drop; never logs the token or
 * the relay host, only the URL path. */
#define DIAG_CAP 6144
static char *s_diag;
static int s_diag_len;
static portMUX_TYPE s_diag_mux = portMUX_INITIALIZER_UNLOCKED;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static void diag_line(const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof(tmp)) n = (int)sizeof(tmp) - 1;
    if (!s_diag) {
        s_diag = heap_caps_malloc(DIAG_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_diag) return;
        s_diag[0] = '\0';
        s_diag_len = 0;
    }
    portENTER_CRITICAL(&s_diag_mux);
    if (s_diag_len + n + 2 > DIAG_CAP) {
        int drop = s_diag_len / 2;
        while (drop < s_diag_len && s_diag[drop] != '\n') drop++;
        if (drop < s_diag_len) drop++;
        memmove(s_diag, s_diag + drop, s_diag_len - drop);
        s_diag_len -= drop;
    }
    memcpy(s_diag + s_diag_len, tmp, n);
    s_diag_len += n;
    s_diag[s_diag_len++] = '\n';
    s_diag[s_diag_len] = '\0';
    portEXIT_CRITICAL(&s_diag_mux);
}

const char *muse_usage_diag_text(void)
{
    return s_diag && s_diag_len ? s_diag : "(no usage fetch yet)\n";
}

static void cache_load(void)
{
    if (s_loaded) return;
    s_loaded = true;
    nvs_handle_t nvs;
    if (nvs_open("usage", NVS_READONLY, &nvs) != ESP_OK) return;
    int32_t pct = -1;
    char reset[8] = "";
    size_t len = sizeof(reset);
    if (nvs_get_i32(nvs, "pct", &pct) == ESP_OK && pct >= 0 && pct <= 100 &&
        nvs_get_str(nvs, "reset", reset, &len) == ESP_OK && reset[0]) {
        portENTER_CRITICAL(&s_mux);
        strlcpy(s_reset, reset, sizeof(s_reset));
        portEXIT_CRITICAL(&s_mux);
        atomic_store(&s_pct, (int)pct);
    }
    nvs_close(nvs);
}

static void cache_save(int pct, const char *reset)
{
    nvs_handle_t nvs;
    if (nvs_open("usage", NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_i32(nvs, "pct", pct);
    nvs_set_str(nvs, "reset", reset);
    nvs_commit(nvs);
    nvs_close(nvs);
}

bool muse_usage_get(int *pct, char *reset, int reset_cap)
{
    cache_load();
    int p = atomic_load(&s_pct);
    if (p < 0) return false;
    if (pct) *pct = p;
    if (reset && reset_cap > 0) {
        portENTER_CRITICAL(&s_mux);
        snprintf(reset, reset_cap, "%s", s_reset);
        portEXIT_CRITICAL(&s_mux);
    }
    return true;
}

/* One route attempt. code gets a short stage code for the ring /
 * event log. Returns true on parsed usage fields. */
static bool fetch_route(const char *full, const char *token, bool use_proxy,
                        char *code, int code_cap)
{
    bool ok = false;
    int64_t t0 = now_ms();
    bool use_tls = !strncmp(full, "https://", 8);
    const char *path = strstr(full, "/ota/");
    diag_line("route %s tls=%d path=%s token_len=%d",
              use_proxy ? "proxy" : "direct", use_tls,
              path ? path : "?", (int)strlen(token));
    esp_transport_handle_t transport =
        use_proxy ? network_proxy_http_transport(use_tls) : NULL;
    if (use_proxy && !transport) {
        snprintf(code, code_cap, "PRXY");
        diag_line("route done ok=0 code=PRXY no transport total=%lldms",
                  (long long)(now_ms() - t0));
        return false;
    }
    esp_http_client_config_t cfg = {
        .url = full,
        .timeout_ms = 8000,
        .buffer_size = 2048,  /* V1.0.30: match OTA; 1024 truncated the body before the trailing usage fields (FAIL FIELD) */
        .buffer_size_tx = 2048,  /* V1.0.33: Authorization + cache headers + query overflowed 512 */
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
#if CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT
    cfg.transport = transport;
#else
    if (transport) { esp_transport_destroy(transport); snprintf(code, code_cap, "PRXY"); return false; }
#endif
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { snprintf(code, code_cap, "INIT"); diag_line("http init failed"); }
    if (c) {
        if (token[0]) {
            char auth[176];
            snprintf(auth, sizeof(auth), "Bearer %s", token);
            esp_http_client_set_header(c, "Authorization", auth);
            memset(auth, 0, sizeof(auth));
        }
        /* V1.0.28: never accept a cached manifest (FAIL FIELD on
         * device: proxy/relay served the pre-usage copy). */
        esp_http_client_set_header(c, "Cache-Control", "no-cache");
        esp_http_client_set_header(c, "Pragma", "no-cache");
        int64_t t_open = now_ms();
        esp_err_t open_err = esp_http_client_open(c, 0);
        diag_line("open err=%s(%d) %lldms", esp_err_to_name(open_err),
                  (int)open_err, (long long)(now_ms() - t_open));
        int64_t t_hdr = now_ms();
        int headers = open_err == ESP_OK ? esp_http_client_fetch_headers(c) : -1;
        int http = esp_http_client_get_status_code(c);
        diag_line("headers ret=%d http=%d content_length=%lld %lldms",
                  headers, http,
                  (long long)esp_http_client_get_content_length(c),
                  (long long)(now_ms() - t_hdr));
        if (open_err != ESP_OK) snprintf(code, code_cap, "CONN");
        else if (headers < 0) snprintf(code, code_cap, "RESP");
        else if (http != 200) snprintf(code, code_cap, "H%d", http);
        if (open_err == ESP_OK && headers >= 0 && http == 200) {
            char *body = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            int got = 0;
            int want = (int)esp_http_client_get_content_length(c);
            if (want <= 0 || want > 2047) want = 2047;
            int stalls = 0, reads = 0, last_r = 0;
            int64_t t_body = now_ms();
            while (body && got < want) {
                int r = esp_http_client_read(c, body + got, want - got);
                reads++; last_r = r;
                if (r > 0) { got += r; stalls = 0; continue; }
                if (r == 0) break;   /* clean EOF */
                if (++stalls > 3) break;   /* transient -1: retry, don't truncate */
                vTaskDelay(pdMS_TO_TICKS(200));
            }
            diag_line("body got=%d want=%d reads=%d last_r=%d stalls=%d %lldms",
                      got, want, reads, last_r, stalls,
                      (long long)(now_ms() - t_body));
            if (!body || got <= 0) snprintf(code, code_cap, "BODY");
            if (body && got > 0) {
                body[got] = '\0';
                {
                    char head[201];
                    int hn = got < 200 ? got : 200;
                    memcpy(head, body, hn); head[hn] = '\0';
                    for (int i = 0; i < hn; i++)
                        if (head[i] < 32 || head[i] > 126) head[i] = '.';
                    diag_line("body head[%d]: %s", hn, head);
                }
                const char *pp = strstr(body, "\"usage_pct\"");
                const char *rr = strstr(body, "\"usage_reset\"");
                diag_line("parse usage_pct_at=%d usage_reset_at=%d",
                          pp ? (int)(pp - body) : -1,
                          rr ? (int)(rr - body) : -1);
                if (pp && rr) {
                    pp = strchr(pp, ':');
                    rr = strchr(rr, ':');
                    char reset[8] = "";
                    /* V1.0.34: log-proven FAIL FIELD cause. The body
                     * arrived complete (158/158, fields at offset
                     * 1/18) on both routes, yet parse failed every
                     * time: sscanf's %[...] scanset does not work in
                     * this newlib build (host glibc accepts it, which
                     * is why host checks passed). Parse by hand. */
                    if (rr) {
                        const char *q = strchr(rr, '"');
                        if (q) {
                            int ri = 0;
                            for (const char *s = q + 1;
                                 *s && *s != '"' && ri < 7; s++)
                                if ((*s >= '0' && *s <= '9') || *s == '-')
                                    reset[ri++] = *s;
                            reset[ri] = '\0';
                        }
                    }
                    diag_line("parse reset=[%s] len=%d", reset,
                              (int)strlen(reset));
                    if (pp && reset[0]) {
                        int pct = atoi(pp + 1);
                        if (pct >= 0 && pct <= 100 && strlen(reset) == 5) {
                            portENTER_CRITICAL(&s_mux);
                            strlcpy(s_reset, reset, sizeof(s_reset));
                            portEXIT_CRITICAL(&s_mux);
                            atomic_store(&s_pct, pct);
                            atomic_store(&s_save_pending, true);
                            ok = true;
                            diag_line("parse ok pct=%d reset=%s", pct, reset);
                            ESP_LOGI(TAG, "usage %d%% reset %s via %s", pct, reset,
                                     use_proxy ? "proxy" : "direct");
                        }
                    }
                }
                if (!ok) {
                    snprintf(code, code_cap, "FIELD");
                    char head[41];
                    int hn = got < 40 ? got : 40;
                    memcpy(head, body, hn); head[hn] = '\0';
                    for (int i = 0; i < hn; i++)
                        if (head[i] < 32 || head[i] > 126) head[i] = '.';
                    char ev[80];
                    snprintf(ev, sizeof(ev), "usage FIELD len=%d head=%s", got, head);
                    muse_crashlog_event(ev);
                    ESP_LOGW(TAG, "%s", ev);
                }
            }
            free(body);
        }
        esp_http_client_cleanup(c);
    }
    if (transport) esp_transport_destroy(transport);
    diag_line("route done ok=%d code=%s total=%lldms", ok,
              ok ? "OK" : code, (long long)(now_ms() - t0));
    return ok;
}

static bool fetch_once(bool manual)
{
    char url[256], token[160];
    bool ok = false;
    char code[12] = "CFG";
    char detail[40] = "";
    diag_line("fetch start uptime=%llds wifi=%d",
              (long long)(esp_timer_get_time() / 1000000),
              muse_wifi_connected());
    if (muse_tts_relay_config(url, sizeof(url), token, sizeof(token)) && url[0]) {
        const char *suffix = "/v1/audio/speech";
        size_t n = strlen(url), sn = strlen(suffix);
        if (n > sn && !strcmp(url + n - sn, suffix)) url[n - sn] = '\0';
        n = strlen(url);
        while (n > 0 && url[n - 1] == '/') url[--n] = '\0';
        char full[320];
        snprintf(full, sizeof(full), "%s/ota/manifest.json?t=%lld", url,
                 (long long)(esp_timer_get_time() / 1000000));
        network_proxy_config_t proxy;
        network_proxy_get_active(&proxy);
        bool use_proxy = proxy.type != NETWORK_PROXY_OFF;
        diag_line("relay cfg ok token_len=%d proxy_type=%d",
                  (int)strlen(token), (int)proxy.type);
        network_proxy_wipe(&proxy, sizeof(proxy));
        if (use_proxy) {
            /* V1.0.33: FAIL FIELD persisted while OTA/upload to the
             * same relay worked. Both of those shed first (pause
             * session redial, close all SS connections, dial fresh);
             * usage dialled concurrently into the SS relay's 4 slots
             * held by the session, and when the proxy dial was
             * rejected the direct fallback on company Wi-Fi got a
             * 200 page without usage fields (portal/intercept),
             * whose FIELD masked the real proxy failure. Manual
             * refresh now sheds like upload; auto fetch retries the
             * proxy route as slots churn instead of giving up. */
            bool shed = false;
            if (manual) {
                muse_chat_auto_pause(true);
                shed = true;
                muse_ss_close_all();
                for (int i = 0; i < 50 && muse_ss_conn_count() > 0; i++)
                    vTaskDelay(pdMS_TO_TICKS(100));
                diag_line("manual refresh: shed done conns=%d",
                          muse_ss_conn_count());
            }
            ok = fetch_route(full, token, true, code, sizeof(code));
            for (int retry = 0; !ok && retry < 2 &&
                 (!strcmp(code, "CONN") || !strcmp(code, "PRXY"));
                 retry++) {
                vTaskDelay(pdMS_TO_TICKS(3000));
                diag_line("proxy retry %d after %s", retry + 1, code);
                ok = fetch_route(full, token, true, code, sizeof(code));
            }
            if (shed) muse_chat_auto_pause(false);
            snprintf(detail, sizeof(detail), "P:%s", ok ? "OK" : code);
            /* V1.0.27: session can be up while the SS path to the
             * relay is not (company Wi-Fi). Fall back to direct for
             * transport failures and FIELD/BODY (a cached or truncated
             * manifest on the proxy path may differ direct). */
            if (!ok && (!strcmp(code, "CONN") || !strcmp(code, "RESP") ||
                        !strcmp(code, "PRXY") || !strcmp(code, "INIT") ||
                        !strcmp(code, "FIELD") || !strcmp(code, "BODY"))) {
                char dcode[12] = "";
                ok = fetch_route(full, token, false, dcode, sizeof(dcode));
                snprintf(detail + strlen(detail), sizeof(detail) - strlen(detail),
                         " D:%s", ok ? "OK" : dcode);
                /* V1.0.33: a direct FIELD (intercept/portal page) must
                 * not mask the proxy route's real failure code. */
                if (!ok && strcmp(dcode, "FIELD") && strcmp(dcode, "BODY"))
                    strlcpy(code, dcode, sizeof(code));
            }
        } else {
            ok = fetch_route(full, token, false, code, sizeof(code));
            snprintf(detail, sizeof(detail), "D:%s", ok ? "OK" : code);
        }
    }
    if (!detail[0]) diag_line("relay cfg missing (no url/token)");
    memset(token, 0, sizeof(token));
    char ev[56];
    if (ok) {
        snprintf(ev, sizeof(ev), "usage ok %s", detail);
    } else {
        snprintf(ev, sizeof(ev), "usage fail %s", detail[0] ? detail : code);
        portENTER_CRITICAL(&s_mux);
        strlcpy(s_fail_code, code, sizeof(s_fail_code));
        portEXIT_CRITICAL(&s_mux);
        atomic_store(&s_fail_us, esp_timer_get_time());
    }
    muse_crashlog_event(ev);
    diag_line("fetch done ok=%d %s", ok, detail[0] ? detail : code);
    if (!ok) ESP_LOGW(TAG, "fetch failed: %s", ev);
    return ok;
}

static void fetch_task(void *arg)
{
    bool ok = fetch_once(arg != NULL);
    s_next_fetch_us = esp_timer_get_time() + (ok ? FETCH_EVERY_US : RETRY_AFTER_US);
    atomic_store(&s_busy, false);
    vTaskDeleteWithCaps(NULL);
}

static bool start_fetch(bool manual)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_busy, &expected, true)) {
        /* Watchdog: a fetch stuck > 60 s (two 8 s routes max ~20 s)
         * must not block refresh forever. */
        if (esp_timer_get_time() - atomic_load(&s_busy_since_us) < 60LL * 1000000)
            return false;
        muse_crashlog_event("usage fetch stuck, restarting");
        atomic_store(&s_busy, true);
    }
    atomic_store(&s_busy_since_us, esp_timer_get_time());
    s_next_fetch_us = esp_timer_get_time() + FETCH_EVERY_US; /* claim the slot */
    if (xTaskCreateWithCaps(fetch_task, "usage_fetch", 16384,
                            manual ? (void *)1 : NULL, 3, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        atomic_store(&s_busy, false);
        s_next_fetch_us = esp_timer_get_time() + RETRY_AFTER_US;
        portENTER_CRITICAL(&s_mux);
        strlcpy(s_fail_code, "TASK", sizeof(s_fail_code));
        portEXIT_CRITICAL(&s_mux);
        atomic_store(&s_fail_us, esp_timer_get_time());
        muse_crashlog_event("usage fail TASK");
        diag_line("fetch task create failed");
        return false;
    }
    return true;
}

bool muse_usage_refresh_now(void)
{
    cache_load();
    if (!muse_wifi_connected()) {
        portENTER_CRITICAL(&s_mux);
        strlcpy(s_fail_code, "WIFI", sizeof(s_fail_code));
        portEXIT_CRITICAL(&s_mux);
        atomic_store(&s_fail_us, esp_timer_get_time());
        muse_crashlog_event("usage fail WIFI");
        diag_line("refresh refused: wifi down");
        return false;
    }
    return start_fetch(true);
}

int muse_usage_state(char *fail_code, int fail_cap)
{
    if (atomic_load(&s_busy)) return 1;
    int64_t fail = atomic_load(&s_fail_us);
    if (fail && esp_timer_get_time() - fail < 8LL * 1000000) {
        if (fail_code && fail_cap > 0) {
            portENTER_CRITICAL(&s_mux);
            snprintf(fail_code, fail_cap, "%s", s_fail_code);
            portEXIT_CRITICAL(&s_mux);
        }
        return 2;
    }
    return 0;
}

void muse_usage_poll(void)
{
    cache_load();
    if (atomic_exchange(&s_save_pending, false)) {
        int pct = 0; char reset[8] = "";
        if (muse_usage_get(&pct, reset, sizeof(reset))) cache_save(pct, reset);
    }
    int64_t now = esp_timer_get_time();
    /* V1.0.39: stay out of the reconnect window. The auto fetch used to
     * dial the moment Wi-Fi came up, competing with the session (and
     * Link's) redial for the SS relay's 4 slots; the session could be
     * the one rejected. Defer until the session is reachable, or 45 s
     * after Wi-Fi came up, whichever first. Manual refresh is unchanged
     * (it sheds first). */
    static int64_t wifi_since_us;
    if (!muse_wifi_connected()) {
        wifi_since_us = 0;
        return;
    }
    if (!wifi_since_us) wifi_since_us = now;
    if (now < s_next_fetch_us) return;
    if (now - wifi_since_us < 45LL * 1000 * 1000) {
        muse_hatch_status_t h;
        muse_hatch_status(&h);
        if (h.state != MUSE_HATCH_REACHABLE) return;
    }
    start_fetch(false);
}
