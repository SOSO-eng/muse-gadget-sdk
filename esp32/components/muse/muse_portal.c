/*
 * Captive-portal auto-login: see muse_portal.h. Added for the 1.75C badge
 * build; inert until credentials are filled in and the switch is on.
 *
 * All probe/login traffic is DIRECT: the esp_http_client config never
 * sets a transport, so nothing goes through network_proxy / the SS
 * tunnel. That is the whole point -- the portal authenticates the
 * badge's own MAC/IP; a request arriving via the SS server would log in
 * the server, not the badge. Muse session traffic keeps using SS as
 * before once the portal lets the badge through.
 *
 * Worker stack and page buffers live in PSRAM (this code never writes
 * flash, so the v6 OTA lesson does not apply).
 */

#include "muse_portal.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "muse_portal_proto.h"
#include "muse_wifi.h"
#include "nvs.h"

static const char *TAG = "muse_portal";

#define PORTAL_NS "muse_portal"
#define USER_MAX MUSE_PORTAL_USER_MAX
#define PASSWORD_MAX MUSE_PORTAL_PASSWORD_MAX
#define WORKER_STACK (16 * 1024)
#define HTTP_TIMEOUT_MS 8000
#define PAGE_CAP (64 * 1024)      /* login page HTML kept (PSRAM) */
#define BODY_CAP 4096             /* form submission body */
#define CHECK_INTERVAL_S 900      /* re-probe cadence while online (V1.0.15: was 240, churn) */
#define NET_EPISODE_PAUSE_S 900   /* after bounded net fails, long pause */

typedef struct {
    char user[USER_MAX + 1];
    char password[PASSWORD_MAX + 1];
    bool on;
    bool loaded;
} cfg_t;

static cfg_t s_cfg;
static portMUX_TYPE s_cfg_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_state_mux;
static char s_state[160] = "Off";
/* EXT_RAM: 2 KB of .bss is internal RAM the OTA gate then misses (v12
 * regression); diag text is only read by the UI/console. */
static EXT_RAM_BSS_ATTR char s_diag[2048];
static portal_retry_t s_retry;
static atomic_bool s_worker_started = false;
static atomic_bool s_busy = false;
static atomic_bool s_manual = false;
static atomic_bool s_paused = false;   /* OTA shed: see muse_portal_suspend */
static SemaphoreHandle_t s_wake;

/* ---- state / diag (UI + console read, worker writes) ---- */

static void state_set(const char *state, const char *diag)
{
    if (!s_state_mux) s_state_mux = xSemaphoreCreateMutex();
    xSemaphoreTake(s_state_mux, portMAX_DELAY);
    if (state) strlcpy(s_state, state, sizeof(s_state));
    if (diag) strlcpy(s_diag, diag, sizeof(s_diag));
    xSemaphoreGive(s_state_mux);
    if (state) ESP_LOGI(TAG, "%s", state);
}

void muse_portal_status(char *state, size_t state_cap, char *diag, size_t diag_cap)
{
    if (!s_state_mux) s_state_mux = xSemaphoreCreateMutex();
    xSemaphoreTake(s_state_mux, portMAX_DELAY);
    if (state && state_cap) strlcpy(state, s_state, state_cap);
    if (diag && diag_cap) strlcpy(diag, s_diag, diag_cap);
    xSemaphoreGive(s_state_mux);
}

/* ---- config (NVS), same pattern as muse_ss.c ---- */

static void cfg_load_locked(void)
{
    if (s_cfg.loaded) return;
    s_cfg.loaded = true;
    s_cfg.on = false;
    nvs_handle_t h;
    if (nvs_open(PORTAL_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof(s_cfg.user);
    nvs_get_str(h, "user", s_cfg.user, &n);
    n = sizeof(s_cfg.password);
    nvs_get_str(h, "password", s_cfg.password, &n);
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
    if (nvs_open(PORTAL_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_str(h, key, value);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

static bool cfg_configured(const cfg_t *cfg)
{
    return cfg->user[0] && cfg->password[0];
}

void muse_portal_get_config(muse_portal_config_t *out)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    memset(out, 0, sizeof(*out));
    strlcpy(out->user, cfg.user, sizeof(out->user));
    out->password_set = cfg.password[0] != 0;
    out->on = cfg.on;
    out->configured = cfg_configured(&cfg);
    memset(&cfg, 0, sizeof(cfg));
}

bool muse_portal_enabled(void)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    bool on = cfg.on;
    memset(&cfg, 0, sizeof(cfg));
    return on;
}

static void worker_ensure(void);
static void worker_wake(void)
{
    if (s_wake) xSemaphoreGive(s_wake);
}

static bool cfg_set_str(const char *key, const char *value,
                        char *field, size_t field_size)
{
    if (!cfg_save_str(key, value)) return false;
    portENTER_CRITICAL(&s_cfg_mux);
    cfg_load_locked();
    strlcpy(field, value, field_size);
    portEXIT_CRITICAL(&s_cfg_mux);
    /* New credentials: an earlier auth-failure stop no longer applies. */
    portal_retry_reset(&s_retry);
    worker_wake();
    return true;
}

bool muse_portal_set_user(const char *user)
{
    if (!user || !user[0] || strlen(user) > USER_MAX
        || strpbrk(user, " \t\r\n")) return false;
    return cfg_set_str("user", user, s_cfg.user, sizeof(s_cfg.user));
}

bool muse_portal_set_password(const char *password)
{
    if (!password || !password[0] || strlen(password) > PASSWORD_MAX) return false;
    return cfg_set_str("password", password, s_cfg.password, sizeof(s_cfg.password));
}

void muse_portal_set_enabled(bool on)
{
    portENTER_CRITICAL(&s_cfg_mux);
    cfg_load_locked();
    s_cfg.on = on;
    portEXIT_CRITICAL(&s_cfg_mux);
    nvs_handle_t h;
    if (nvs_open(PORTAL_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "on", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "portal login %s", on ? "on" : "off");
    if (on) {
        portal_retry_reset(&s_retry);
        state_set("Waiting for Wi-Fi", NULL);
        worker_ensure();
    } else {
        state_set("Off", NULL);
    }
    worker_wake();
}

bool muse_portal_login_now(void)
{
    cfg_t cfg;
    cfg_snapshot(&cfg);
    bool configured = cfg_configured(&cfg);
    memset(&cfg, 0, sizeof(cfg));
    if (!configured || s_busy || s_paused) return false;
    portal_retry_reset(&s_retry);
    s_manual = true;
    worker_ensure();
    worker_wake();
    return true;
}

void muse_portal_init(void)
{
    if (muse_portal_enabled()) {
        state_set("Waiting for Wi-Fi", NULL);
        worker_ensure();
    }
}

void muse_portal_suspend(void)
{
    atomic_store(&s_paused, true);
    worker_wake();
}

void muse_portal_resume(void)
{
    atomic_store(&s_paused, false);
    worker_wake();
}

bool muse_portal_busy(void)
{
    return atomic_load(&s_busy);
}

/* ---- direct HTTP (no transport: never proxied) ---- */

typedef struct {
    int status;                    /* 0 = transport error */
    char location[PORTAL_URL_MAX];
    char cookie[512];              /* accumulated Set-Cookie name=value pairs */
    char *body;                    /* caller buffer */
    size_t body_cap;
    size_t body_len;
} http_resp_t;

static esp_err_t http_event(esp_http_client_event_t *evt)
{
    http_resp_t *r = evt->user_data;
    if (evt->event_id != HTTP_EVENT_ON_HEADER || !r) return ESP_OK;
    if (!strcasecmp(evt->header_key, "Location")) {
        strlcpy(r->location, evt->header_value, sizeof(r->location));
    } else if (!strcasecmp(evt->header_key, "Set-Cookie")) {
        /* keep "name=value" only, join multiple with "; " */
        const char *semi = strchr(evt->header_value, ';');
        size_t pair = semi ? (size_t)(semi - evt->header_value)
                           : strlen(evt->header_value);
        size_t len = strlen(r->cookie);
        if (len && len + 2 + pair < sizeof(r->cookie)) {
            memcpy(r->cookie + len, "; ", 2);
            len += 2;
        }
        if (len + pair < sizeof(r->cookie)) {
            memcpy(r->cookie + len, evt->header_value, pair);
            r->cookie[len + pair] = 0;
        }
    }
    return ESP_OK;
}

/* One direct request. post_body NULL = GET. cookie may be NULL.
 * Returns false on transport error (status stays 0). */
static bool http_direct(const char *url, const char *post_body,
                        const char *cookie, http_resp_t *r)
{
    if (atomic_load(&s_paused)) return false;   /* OTA shed: start nothing new */
    char *body_buf = r->body;
    size_t body_cap = r->body_cap;
    char saved_cookie[sizeof(r->cookie)];
    strlcpy(saved_cookie, r->cookie, sizeof(saved_cookie));
    memset(r, 0, sizeof(*r));
    r->body = body_buf;
    r->body_cap = body_cap;
    strlcpy(r->cookie, saved_cookie, sizeof(r->cookie));
    if (r->body && r->body_cap) r->body[0] = 0;

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .event_handler = http_event,
        .user_data = r,
        /* .transport deliberately unset: direct connection, bypassing
         * network_proxy and the SS tunnel (see file header). */
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return false;
    esp_http_client_set_header(c, "User-Agent",
        "Mozilla/5.0 (Linux; Android 14) AppleWebKit/537.36 Chrome/120 Mobile Safari/537.36");
    if (cookie && cookie[0]) esp_http_client_set_header(c, "Cookie", cookie);
    int write_len = 0;
    if (post_body) {
        esp_http_client_set_method(c, HTTP_METHOD_POST);
        esp_http_client_set_header(c, "Content-Type",
                                   "application/x-www-form-urlencoded");
        write_len = (int)strlen(post_body);
    }
    bool ok = esp_http_client_open(c, write_len) == ESP_OK;
    if (ok && post_body) {
        ok = esp_http_client_write(c, post_body, write_len) == write_len;
    }
    if (ok) ok = esp_http_client_fetch_headers(c) >= 0;
    if (ok) {
        r->status = esp_http_client_get_status_code(c);
        if (r->body && r->body_cap > 1) {
            size_t got = 0;
            int64_t deadline = esp_timer_get_time() + 20 * 1000000LL;
            while (got < r->body_cap - 1) {
                if (esp_timer_get_time() > deadline) break;   /* trickle cap */
                int n = esp_http_client_read(c, r->body + got,
                                             (int)(r->body_cap - 1 - got));
                if (n <= 0) break;
                got += (size_t)n;
            }
            r->body[got] = 0;
            r->body_len = got;
        }
    }
    esp_http_client_cleanup(c);
    return ok && r->status != 0;
}

/* ---- probe ---- */

typedef struct {
    const char *url;
    bool expect_204;
    const char *expect_text;
} probe_ep_t;

static const probe_ep_t PROBES[] = {
    { "http://connect.rom.miui.com/generate_204", true, NULL },
    { "http://captive.apple.com/hotspot-detect.html", false, "Success" },
    { "http://www.msftconnecttest.com/connecttest.txt", false, "Microsoft Connect Test" },
};

typedef enum {
    ATTEMPT_ONLINE,
    ATTEMPT_AUTH_STOP,   /* do not auto-retry until user acts */
    ATTEMPT_NET_FAIL,    /* backoff applies */
    ATTEMPT_PAUSED,      /* OTA shed mid-episode: retry after resume */
} attempt_t;

/* Truncate a URL for the diag screen (host + path + start of query). */
static void diag_url(char *out, size_t cap, const char *url)
{
    if (strlen(url) < cap) {
        strlcpy(out, url, cap);
    } else {
        snprintf(out, cap, "%.*s...", (int)cap - 4, url);
    }
}


/* Re-probe after a submit: 1 = online, 0 = still intercepted,
 * -1 = no connectivity answer. The only trustworthy success signal. */
static int reprobe(char *page)
{
    for (size_t i = 0; i < sizeof(PROBES) / sizeof(PROBES[0]); i++) {
        http_resp_t vr;
        memset(&vr, 0, sizeof(vr));
        vr.body = page;
        vr.body_cap = PAGE_CAP;
        if (!http_direct(PROBES[i].url, NULL, NULL, &vr)) continue;
        portal_probe_t verdict = portal_classify_probe(
            vr.status, vr.location, vr.body, PROBES[i].expect_204, PROBES[i].expect_text);
        if (verdict == PORTAL_PROBE_ONLINE) return 1;
        if (verdict == PORTAL_PROBE_REDIRECT || verdict == PORTAL_PROBE_PAGE) return 0;
    }
    return -1;
}

/* One probe+login episode. diag accumulates human-readable detail. */
static attempt_t attempt_login(const cfg_t *cfg, char *page, char *diag, size_t diag_cap)
{
    http_resp_t r;
    memset(&r, 0, sizeof(r));
    r.body = page;
    r.body_cap = PAGE_CAP;

    char login_url[PORTAL_URL_MAX] = "";
    bool inline_page = false;
    int probe_status = 0;
    for (size_t i = 0; i < sizeof(PROBES) / sizeof(PROBES[0]); i++) {
        r.cookie[0] = 0;
        if (!http_direct(PROBES[i].url, NULL, NULL, &r)) continue;
        portal_probe_t verdict = portal_classify_probe(
            r.status, r.location, r.body, PROBES[i].expect_204, PROBES[i].expect_text);
        probe_status = r.status;
        if (verdict == PORTAL_PROBE_ONLINE) {
            snprintf(diag, diag_cap, "Probe %s -> %d online",
                     PROBES[i].url, r.status);
            return ATTEMPT_ONLINE;
        }
        if (verdict == PORTAL_PROBE_REDIRECT) {
            if (!portal_url_resolve(PROBES[i].url, r.location,
                                    login_url, sizeof(login_url))) {
                continue;
            }
            char shown[200];
            diag_url(shown, sizeof(shown), login_url);
            snprintf(diag, diag_cap, "Probe -> %d redirect\nLogin page: %s",
                     r.status, shown);
            break;
        }
        if (verdict == PORTAL_PROBE_PAGE) {
            strlcpy(login_url, PROBES[i].url, sizeof(login_url));
            inline_page = true;
            snprintf(diag, diag_cap, "Probe -> %d login page inline\nLogin page: %s",
                     r.status, login_url);
            break;
        }
        /* PORTAL_PROBE_ERROR: try the next endpoint */
    }
    if (!login_url[0]) {
        snprintf(diag, diag_cap, "Probe failed (last status %d)\n"
                 "No connectivity answer; will retry with backoff", probe_status);
        return ATTEMPT_NET_FAIL;
    }

    if (atomic_load(&s_paused)) return ATTEMPT_PAUSED;
    /* Fetch the login page (following a few redirects by hand, keeping
     * cookies), unless the probe already returned it inline. */
    if (!inline_page) {
        for (int hop = 0; hop < 4; hop++) {
            if (!http_direct(login_url, NULL, r.cookie, &r)) {
                strlcat(diag, "\nLogin page fetch failed (network)", diag_cap);
                return ATTEMPT_NET_FAIL;
            }
            if (r.status >= 300 && r.status < 400 && r.location[0]) {
                char next[PORTAL_URL_MAX];
                if (!portal_url_resolve(login_url, r.location, next, sizeof(next))) break;
                strlcpy(login_url, next, sizeof(login_url));
                continue;
            }
            break;
        }
        char shown[200];
        diag_url(shown, sizeof(shown), login_url);
        char line[256];
        snprintf(line, sizeof(line), "\nLogin page: %s (HTTP %d)", shown, r.status);
        strlcat(diag, line, diag_cap);
    }

    portal_vendor_t vendor = portal_fingerprint(login_url, r.body);
    {
        char line[96];
        snprintf(line, sizeof(line), "\nVendor: %s", portal_vendor_name(vendor));
        strlcat(diag, line, diag_cap);
    }
    const char *blocker = portal_blocker(r.body);
    if (blocker) {
        char line[128];
        snprintf(line, sizeof(line),
                 "\nPage needs %s: cannot auto-login", blocker);
        strlcat(diag, line, diag_cap);
        state_set("Failed: page needs captcha/scan, cannot auto-login", diag);
        return ATTEMPT_AUTH_STOP;
    }

    /* Build the candidate submit list. v12 lesson: a customized Ruijie
     * deployment 404'd the guessed /eportal/InterFace.do while the real
     * endpoint was named in the login page JS. Order: page-extracted
     * endpoints and a usable form action first (by score), context
     * fallbacks last; at most PORTAL_SUBMIT_ATTEMPTS_MAX tries, and only
     * endpoint-wrong statuses (404/405/410/501) move to the next one --
     * a credentials rejection stops immediately (account lock risk). */
    typedef struct {
        char url[PORTAL_URL_MAX];
        int score;
        bool ruijie_body;   /* false = generic form body */
        bool is_post;
    } submit_t;
    submit_t *subs = heap_caps_malloc(sizeof(submit_t) * PORTAL_CANDIDATES_MAX,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *form_body = heap_caps_malloc(BODY_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *ruijie_body = heap_caps_malloc(BODY_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    portal_form_t *form = heap_caps_malloc(sizeof(portal_form_t),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!subs || !form_body || !ruijie_body || !form) {
        free(subs); free(form_body); free(ruijie_body); free(form);
        return ATTEMPT_NET_FAIL;
    }
    form_body[0] = ruijie_body[0] = 0;
    bool have_form_body = false;
    bool parsed = portal_parse_form(r.body, login_url, form);
    if (parsed) {
        char fields[320] = "";
        for (int i = 0; i < form->field_count; i++) {
            if (i) strlcat(fields, ",", sizeof(fields));
            strlcat(fields, form->fields[i].name, sizeof(fields));
        }
        char line[512];
        char shown[128];
        diag_url(shown, sizeof(shown), form->action);
        snprintf(line, sizeof(line), "\nForm: %s %s\nFields: %s",
                 form->is_post ? "POST" : "GET", shown, fields);
        strlcat(diag, line, diag_cap);
        if (form->pass_field >= 0 && form->user_field >= 0) {
            have_form_body = portal_form_body(form, cfg->user, cfg->password,
                                              form_body, BODY_CAP);
        }
    } else {
        strlcat(diag, "\nForm: none found in page", diag_cap);
    }
    bool have_ruijie_body = portal_ruijie_body(login_url, cfg->user, cfg->password,
                                               ruijie_body, BODY_CAP);

    int sub_count = 0;
    /* local add with dedup by URL, keeping the higher score */
    #define SUB_ADD(url_, score_, ruijie_, post_) do { \
        const char *_u = (url_); int _s = (score_); \
        int _found = -1; \
        for (int _i = 0; _i < sub_count; _i++) \
            if (!strcmp(subs[_i].url, _u)) { _found = _i; break; } \
        if (_found >= 0) { \
            if (_s > subs[_found].score) { \
                subs[_found].score = _s; \
                subs[_found].ruijie_body = (ruijie_); \
                subs[_found].is_post = (post_); \
            } \
        } else if (sub_count < PORTAL_CANDIDATES_MAX) { \
            strlcpy(subs[sub_count].url, _u, sizeof(subs[sub_count].url)); \
            subs[sub_count].score = _s; \
            subs[sub_count].ruijie_body = (ruijie_); \
            subs[sub_count].is_post = (post_); \
            sub_count++; \
        } \
    } while (0)

    if (parsed && have_form_body && form->action[0]) {
        /* a real form action outranks guesses; a self-submit action
         * (== page URL) is weaker evidence */
        int score = strcmp(form->action, login_url) ? 80 : 30;
        SUB_ADD(form->action, score, false, form->is_post);
    }
    portal_candidate_t *cands = heap_caps_malloc(
        sizeof(portal_candidate_t) * PORTAL_CANDIDATES_MAX,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (cands) {
        int n = portal_extract_candidates(r.body, login_url, cands,
                                          PORTAL_CANDIDATES_MAX);
        for (int i = 0; i < n; i++) {
            bool ruijie = portal_ci_contains(cands[i].url, "interface.do")
                || vendor == PORTAL_VENDOR_RUIJIE || !have_form_body;
            SUB_ADD(cands[i].url, cands[i].score, ruijie, true);
        }
        n = portal_fallback_candidates(login_url, cands, PORTAL_CANDIDATES_MAX);
        for (int i = 0; i < n; i++) {
            SUB_ADD(cands[i].url, cands[i].score, true, true);
        }
        free(cands);
    }
    #undef SUB_ADD
    /* drop candidates whose body we could not build */
    for (int i = sub_count - 1; i >= 0; i--) {
        if ((subs[i].ruijie_body && !have_ruijie_body)
            || (!subs[i].ruijie_body && !have_form_body)) {
            memmove(&subs[i], &subs[i + 1],
                    sizeof(submit_t) * (size_t)(sub_count - i - 1));
            sub_count--;
        }
    }
    /* sort by score, best first */
    for (int i = 1; i < sub_count; i++) {
        submit_t tmp = subs[i];
        int j = i - 1;
        while (j >= 0 && subs[j].score < tmp.score) {
            subs[j + 1] = subs[j];
            j--;
        }
        subs[j + 1] = tmp;
    }
    if (!sub_count) {
        strlcat(diag, "\nNo login endpoint candidate; send a photo of this screen",
                diag_cap);
        state_set("Failed: no login form found", diag);
        memset(form_body, 0, BODY_CAP);
        memset(ruijie_body, 0, BODY_CAP);
        free(subs); free(form_body); free(ruijie_body); free(form);
        return ATTEMPT_AUTH_STOP;
    }
    {
        strlcat(diag, "\nCandidates:", diag_cap);
        for (int i = 0; i < sub_count; i++) {
            char path[128], line[192];
            if (!portal_url_path_only(subs[i].url, path, sizeof(path))) {
                diag_url(path, sizeof(path), subs[i].url);
            }
            snprintf(line, sizeof(line), "\n %d. %s (%d)", i + 1, path, subs[i].score);
            strlcat(diag, line, diag_cap);
        }
    }

    int attempts = sub_count < PORTAL_SUBMIT_ATTEMPTS_MAX
        ? sub_count : PORTAL_SUBMIT_ATTEMPTS_MAX;
    attempt_t outcome = ATTEMPT_AUTH_STOP;
    for (int i = 0; i < attempts; i++) {
        if (atomic_load(&s_paused)) { outcome = ATTEMPT_PAUSED; break; }
        const char *body = subs[i].ruijie_body ? ruijie_body : form_body;
        http_resp_t sr;
        memset(&sr, 0, sizeof(sr));
        sr.body = page;
        sr.body_cap = PAGE_CAP;
        strlcpy(sr.cookie, r.cookie, sizeof(sr.cookie));
        bool sent;
        if (subs[i].is_post) {
            sent = http_direct(subs[i].url, body, r.cookie, &sr);
        } else {
            char *get_url = heap_caps_malloc(PORTAL_URL_MAX + BODY_CAP,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!get_url) { outcome = ATTEMPT_NET_FAIL; break; }
            snprintf(get_url, PORTAL_URL_MAX + BODY_CAP, "%s%c%s", subs[i].url,
                     strchr(subs[i].url, '?') ? '&' : '?', body);
            sent = http_direct(get_url, NULL, r.cookie, &sr);
            memset(get_url, 0, PORTAL_URL_MAX + BODY_CAP);
            free(get_url);
        }
        char path[128], line[320];
        if (!portal_url_path_only(subs[i].url, path, sizeof(path))) {
            diag_url(path, sizeof(path), subs[i].url);
        }
        if (!sent) {
            snprintf(line, sizeof(line), "\nTry %d/%d %s -> network error",
                     i + 1, attempts, path);
            strlcat(diag, line, diag_cap);
            outcome = ATTEMPT_NET_FAIL;
            break;
        }
        char snippet[72];
        portal_snippet(sr.body, cfg->password, snippet, sizeof(snippet));
        portal_login_result_t result = portal_classify_login(sr.status, sr.body);
        snprintf(line, sizeof(line), "\nTry %d/%d %s -> HTTP %d %s%s%s",
                 i + 1, attempts, path, sr.status,
                 result == PORTAL_LOGIN_OK ? "success" :
                 result == PORTAL_LOGIN_AUTH_FAIL ? "credentials rejected" : "unclear",
                 snippet[0] ? ": " : "", snippet);
        strlcat(diag, line, diag_cap);
        if (result == PORTAL_LOGIN_AUTH_FAIL) {
            state_set("Failed: wrong username or password (auto-retry stopped)", diag);
            outcome = ATTEMPT_AUTH_STOP;
            break;
        }
        if (portal_status_endpoint_wrong(sr.status)) {
            continue;  /* endpoint does not exist here; creds not judged */
        }
        int verdict = reprobe(page);
        if (verdict > 0) {
            strlcat(diag, "\nRe-probe: online", diag_cap);
            outcome = ATTEMPT_ONLINE;
        } else if (verdict == 0) {
            /* Submitted to a live endpoint but still intercepted:
             * credentials rejected silently or unsupported variant.
             * Stop rather than burn more attempts against the account. */
            strlcat(diag, "\nRe-probe: still intercepted after login", diag_cap);
            state_set("Failed: still intercepted after login (check credentials)", diag);
            outcome = ATTEMPT_AUTH_STOP;
        } else {
            strlcat(diag, "\nRe-probe: no answer (network)", diag_cap);
            outcome = ATTEMPT_NET_FAIL;
        }
        break;
    }
    if (outcome == ATTEMPT_AUTH_STOP && attempts > 0) {
        /* distinguish "every candidate 404'd" for the state line, unless
         * a more specific state was already set above */
        if (strstr(diag, "Re-probe") == NULL
            && strstr(diag, "credentials rejected") == NULL) {
            state_set("Failed: login endpoint not found (photo the diag)", diag);
        }
    }
    memset(form_body, 0, BODY_CAP);
    memset(ruijie_body, 0, BODY_CAP);
    free(subs); free(form_body); free(ruijie_body); free(form);
    return outcome;
}

/* ---- worker ---- */

static void worker_task(void *arg)
{
    (void)arg;
    char *page = heap_caps_malloc(PAGE_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *diag = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int64_t next_attempt_us = 0;
    bool was_connected = false;
    for (;;) {
        xSemaphoreTake(s_wake, pdMS_TO_TICKS(10000));
        cfg_t cfg;
        cfg_snapshot(&cfg);
        bool manual = s_manual;
        s_manual = false;
        bool configured = cfg_configured(&cfg);
        bool wifi = muse_wifi_connected();
        int64_t now = esp_timer_get_time();

        bool due = false;
        if (atomic_load(&s_paused)) {
            was_connected = wifi;   /* re-probe promptly after resume */
        } else if (manual && configured) {
            due = true;
            if (!wifi) {
                state_set("Failed: Wi-Fi not connected", NULL);
                memset(&cfg, 0, sizeof(cfg));
                continue;
            }
        } else if (cfg.on && configured) {
            if (!wifi) {
                if (was_connected) state_set("Waiting for Wi-Fi", NULL);
                was_connected = false;
            } else if (!was_connected) {
                was_connected = true;
                due = portal_retry_may_auto(&s_retry);
            } else if (now >= next_attempt_us && portal_retry_may_auto(&s_retry)) {
                due = true;
            }
        } else {
            was_connected = wifi;
        }
        if (!due || !page || !diag) {
            memset(&cfg, 0, sizeof(cfg));
            continue;
        }

        s_busy = true;
        state_set("Logging in...", NULL);
        diag[0] = 0;
        attempt_t outcome = attempt_login(&cfg, page, diag, 2048);
        memset(&cfg, 0, sizeof(cfg));
        s_busy = false;
        now = esp_timer_get_time();
        switch (outcome) {
        case ATTEMPT_PAUSED:
            /* OTA is downloading; keep the previous state line and
             * re-probe as soon as resume wakes us. */
            next_attempt_us = now;
            break;
        case ATTEMPT_ONLINE:
            portal_retry_reset(&s_retry);
            state_set("Online", diag);
            next_attempt_us = now + (int64_t)CHECK_INTERVAL_S * 1000000;
            break;
        case ATTEMPT_AUTH_STOP:
            portal_retry_after_auth_fail(&s_retry);
            /* state already set with the specific reason */
            state_set(NULL, diag);
            next_attempt_us = now + (int64_t)NET_EPISODE_PAUSE_S * 1000000;
            break;
        case ATTEMPT_NET_FAIL: {
            int wait = portal_retry_after_net_fail(&s_retry);
            char msg[160];
            if (wait < 0) {
                snprintf(msg, sizeof(msg),
                         "Failed: network unreachable, pausing %d min",
                         NET_EPISODE_PAUSE_S / 60);
                wait = NET_EPISODE_PAUSE_S;
                s_retry.net_fails = 0;  /* new episode after the pause */
            } else {
                snprintf(msg, sizeof(msg),
                         "Failed: network error, retry in %d s", wait);
            }
            state_set(msg, diag);
            next_attempt_us = now + (int64_t)wait * 1000000;
            break;
        }
        }
    }
}

static void worker_ensure(void)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_worker_started, &expected, true)) {
        return;   /* V1.0.15: CAS claim, concurrent first calls made two workers */
    }
    if (!s_wake) s_wake = xSemaphoreCreateBinary();
    if (!s_wake ||
        xTaskCreateWithCaps(worker_task, "muse_portal", WORKER_STACK, NULL, 4,
                            NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "couldn't start portal worker");
        atomic_store(&s_worker_started, false);   /* allow retry */
    }
}

/* ---- console ---- */

static void portal_status_print(void)
{
    muse_portal_config_t cfg;
    muse_portal_get_config(&cfg);
    char state[160];
    static EXT_RAM_BSS_ATTR char diag[2048];   /* V1.0.15: not internal .bss */
    muse_portal_status(state, sizeof(state), diag, sizeof(diag));
    printf("@portal %s user=%s password=%s state=%s\n",
           cfg.on ? "on" : "off", cfg.user[0] ? cfg.user : "(unset)",
           cfg.password_set ? "set" : "unset", state);
    if (diag[0]) printf("@portal diag:\n%s\n", diag);
}

bool muse_portal_console(char *line, bool wired)
{
    if (strncmp(line, "portal.", 7) && strcmp(line, "portal?")) return false;
    const char *rest = line + 7;
    if (!strcmp(line, "portal?") || !strcmp(rest, "?")) {
        portal_status_print();
        return true;
    }
    if (!strcmp(rest, "on")) {
        muse_portal_set_enabled(true);
        portal_status_print();
        return true;
    }
    if (!strcmp(rest, "off")) {
        muse_portal_set_enabled(false);
        portal_status_print();
        return true;
    }
    if (!strcmp(rest, "login")) {
        printf("@portal login %s\n",
               muse_portal_login_now() ? "started" : "not started (unset or busy)");
        return true;
    }
    const char *eq = strchr(rest, '=');
    if (!eq) return false;
    char key[16];
    size_t klen = (size_t)(eq - rest);
    if (klen >= sizeof(key)) return false;
    memcpy(key, rest, klen);
    key[klen] = 0;
    const char *value = eq + 1;
    char clean[PASSWORD_MAX + 1];
    size_t vlen = strcspn(value, " \t\r\n");
    if (vlen > PASSWORD_MAX) {
        printf("@portal.%s too long (max %d, got %u)\n", key, PASSWORD_MAX,
               (unsigned)vlen);
        return true;
    }
    memcpy(clean, value, vlen);
    clean[vlen] = 0;
    bool ok = false;
    if (!strcmp(key, "user") || !strcmp(key, "password")) {
        if (!wired) {
            printf("@portal.%s refused on wireless console\n", key);
            memset(clean, 0, sizeof(clean));
            return true;
        }
        if (!clean[0]) {
            printf("@portal.%s empty\n", key);
            return true;
        }
        ok = !strcmp(key, "user") ? muse_portal_set_user(clean)
                                  : muse_portal_set_password(clean);
    } else {
        memset(clean, 0, sizeof(clean));
        return false;
    }
    memset(clean, 0, sizeof(clean));
    printf("@portal.%s %s\n", key, ok ? "set" : "save failed");
    return true;
}
