/* V1.0.19: crash context that survives the restart.
 *
 * Events go to a ring in retained (RTC_NOINIT) RAM only -- writing
 * NVS per event would add flash-erase windows to exactly the paths
 * being debugged. On the first boot after an abnormal reset the
 * ring plus the panic summary are copied to NVS once, early, before
 * audio/TTS workers are busy; after that the snapshot survives even
 * power loss. The existing link.error_report already sends a short
 * crash summary to Muse when the badge reconnects; this log is the
 * detailed local record behind Settings > Developer and >crashlog.
 * No coredump partition: the table has no spare slot without moving
 * partitions (OTA keeps the table), and a full dump needs the exact
 * ELF to read -- the summary + event ring is what a photo or a
 * serial paste can actually carry. */
#include "muse_crashlog.h"
#include "sdkconfig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "muse_chat.h"    /* V1.0.37 session heartbeat for hang detail */
#include "muse_clock.h"
#include "muse_ss.h"     /* V1.0.37 SS slot count in hang detail */
#include "muse_state.h"   /* V1.0.37 mode/asleep for the hang monitor */
#include "muse_ui.h"      /* V1.0.37 UI frame heartbeat */
#include "muse_voice.h"   /* V1.0.37 voice where/quiet */
#include "muse_ota.h"   /* MUSE_CUSTOM_FW_ID */

static const char *TAG = "muse_crashlog";
#define MAGIC 0x43524c48u   /* CRLH: V1.0.37 retained layout (hang fields) */
#define EVENTS 48
#define EV_LEN 40

typedef struct {
    uint32_t magic;
    uint32_t head;          /* next slot to write */
    uint32_t count;
    uint32_t panic_addr;
    uint32_t heap_free, heap_largest;
    uint32_t uptime_s;
    char cause[120];
    char task[20];
    char page[24];
    char hang_why[64];      /* V1.0.37: set by the hang monitor before
                             * any restart, so even a forced restart
                             * (EXT/SW/power) keeps the record */
    char hang_detail[192];
    char events[EVENTS][EV_LEN];
} retained_t;
static RTC_NOINIT_ATTR retained_t s_ret;
static char s_page[24] = "boot";
static bool s_inited;

static bool abnormal(esp_reset_reason_t r)
{
    return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT ||
           r == ESP_RST_TASK_WDT || r == ESP_RST_WDT ||
           r == ESP_RST_BROWNOUT || r == ESP_RST_CPU_LOCKUP;
}

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
    case ESP_RST_SW: return "restart";
    case ESP_RST_POWERON: return "poweron";
    default: return "other";
    }
}

/* The NVS snapshot: summary line + the ring, oldest first. */
#define SNAP_LEN 2600
static char s_snap[SNAP_LEN];
static bool s_snap_loaded;

static void snap_load(void)
{
    if (s_snap_loaded) {
        return;
    }
    s_snap_loaded = true;
    nvs_handle_t h;
    if (nvs_open("crashlog", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s_snap);
        if (nvs_get_str(h, "last", s_snap, &n) != ESP_OK) {
            s_snap[0] = '\0';
        }
        nvs_close(h);
    }
}

void muse_crashlog_init(void)
{
    if (s_inited) {
        return;
    }
    s_inited = true;
    esp_reset_reason_t r = esp_reset_reason();
    bool valid = s_ret.magic == MAGIC && s_ret.count <= EVENTS * 1000;
    /* V1.0.37: a hang record counts too. Before, only abnormal resets
     * saved the ring: a livelock ended by a forced restart (EXT/SW/
     * power-on) discarded it, so the hang left no record at all. */
    if (valid && (abnormal(r) || s_ret.hang_why[0])) {
        /* First boot after the crash: persist once, then start fresh. */
        int off = snprintf(s_snap, sizeof(s_snap),
            "fw %s reset %s uptime %us cause %s addr 0x%08x task %s page %s "
            "heap free %u largest %u\n",
            MUSE_CUSTOM_FW_ID, reset_name(r), (unsigned)s_ret.uptime_s,
            s_ret.hang_why[0] ? s_ret.hang_why
                : s_ret.cause[0] ? s_ret.cause : "?",
            (unsigned)s_ret.panic_addr,
            s_ret.task[0] ? s_ret.task : "?",
            s_ret.page[0] ? s_ret.page : "?",
            (unsigned)s_ret.heap_free, (unsigned)s_ret.heap_largest);
        if (s_ret.hang_detail[0] && off < (int)sizeof(s_snap) - 220) {
            off += snprintf(s_snap + off, sizeof(s_snap) - off,
                            "hang: %s\n", s_ret.hang_detail);
        }
        uint32_t n = s_ret.count < EVENTS ? s_ret.count : EVENTS;
        for (uint32_t i = 0; i < n && off < (int)sizeof(s_snap) - EV_LEN - 2; i++) {
            uint32_t idx = (s_ret.head + EVENTS - n + i) % EVENTS;
            off += snprintf(s_snap + off, sizeof(s_snap) - off, "%s\n",
                            s_ret.events[idx]);
        }
        nvs_handle_t h;
        if (nvs_open("crashlog", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, "last", s_snap);
            nvs_commit(h);
            nvs_close(h);
        }
        s_snap_loaded = true;
        ESP_LOGW(TAG, "crash context saved (%u events)", (unsigned)n);
    }
    memset(&s_ret, 0, sizeof(s_ret));
    s_ret.magic = MAGIC;
    memcpy(s_ret.page, s_page, sizeof(s_ret.page));
    muse_crashlog_event("boot");
}

void muse_crashlog_page(const char *page)
{
    snprintf(s_page, sizeof(s_page), "%s", page);
    s_page[sizeof(s_page) - 1] = '\0';
    if (s_ret.magic == MAGIC) {
        snprintf(s_ret.page, sizeof(s_ret.page), "%s", page);
        s_ret.page[sizeof(s_ret.page) - 1] = '\0';
    }
}

static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;

void muse_crashlog_event(const char *what)
{
    if (s_ret.magic != MAGIC) {
        return;
    }
    /* V1.0.37: voice/session/UI/monitor all log now; format outside
     * the lock, copy in under it so slots can't tear. */
    char line[EV_LEN];
    struct tm tm;
    if (muse_clock_local(&tm)) {
        snprintf(line, EV_LEN, "%02d:%02d:%02d %s",
                 tm.tm_hour, tm.tm_min, tm.tm_sec, what);
    } else {
        snprintf(line, EV_LEN, "+%us %s",
                 (unsigned)(esp_timer_get_time() / 1000000), what);
    }
    portENTER_CRITICAL(&s_ring_mux);
    memcpy(s_ret.events[s_ret.head % EVENTS], line, EV_LEN);
    s_ret.head++;
    s_ret.count++;
    portEXIT_CRITICAL(&s_ring_mux);
}

/* Panic handler context: no locking, no allocation, no flash. */
void muse_crashlog_panic(const void *addr, const char *cause)
{
    if (s_ret.magic != MAGIC) {
        memset(&s_ret, 0, sizeof(s_ret));
        s_ret.magic = MAGIC;
    }
    s_ret.panic_addr = (uint32_t)(uintptr_t)addr;
    s_ret.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    s_ret.heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s_ret.heap_largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (cause) {
        snprintf(s_ret.cause, sizeof(s_ret.cause), "%s", cause);
    }
    const char *task = pcTaskGetName(NULL);
    if (task) {
        snprintf(s_ret.task, sizeof(s_ret.task), "%s", task);
    }
    memcpy(s_ret.page, s_page, sizeof(s_ret.page));
}

bool muse_crashlog_summary(char *buf, int len)
{
    snap_load();
    if (!s_snap[0]) {
        snprintf(buf, len, "none");
        return false;
    }
    /* First line only, for the Developer row. */
    snprintf(buf, len, "%s", s_snap);
    char *nl = strchr(buf, '\n');
    if (nl) {
        *nl = '\0';
    }
    return true;
}

void muse_crashlog_print(void)
{
    snap_load();
    printf("@crashlog begin\n%s@crashlog end\n",
           s_snap[0] ? s_snap : "none saved\n");
    fflush(stdout);
}

void muse_crashlog_clear(void)
{
    s_snap[0] = '\0';
    s_snap_loaded = true;
    nvs_handle_t h;
    if (nvs_open("crashlog", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "last");
        nvs_commit(h);
        nvs_close(h);
    }
}


/* ---- V1.0.37: hang record + monitor ----
 *
 * The reported freeze was a livelock, not a panic: the voice task
 * waited for a reply event that never came, feeding its sign of life
 * every 20 ms, the task watchdog was not even enabled in this build,
 * and the retained ring was discarded on the forced restart because
 * only abnormal resets saved it. So: no record, no recovery, and a
 * long PWR press could not help either (poll_buttons disables the
 * PMU key shutdown at every PWR press so a talk hold can't cut
 * power; board_waveshare_s3_175c.c now re-arms it past 20 s).
 *
 * muse_crashlog_hang() writes the snapshot to NVS immediately (the
 * same "last" slot Developer > Crash log shows / Upload sends) and
 * flags retained RAM, so whatever restart follows keeps it. The
 * monitor task runs on an internal-RAM stack (it writes flash: a
 * PSRAM stack would fault when the cache closes), records a stale
 * UI/voice heartbeat at 15 s, and restarts the chip at 35 s if it
 * persists -- never during OTA, never while dark/asleep (the frame
 * tick may legitimately pause), never in the first 90 s of boot. */

#include <stdatomic.h>

static atomic_bool s_hang_writing;
static atomic_bool s_hang_pending;   /* flagged, monitor to persist */

void muse_crashlog_flag(const char *why, const char *detail)
{
    if (s_ret.magic != MAGIC) {
        memset(&s_ret, 0, sizeof(s_ret));
        s_ret.magic = MAGIC;
    }
    snprintf(s_ret.hang_why, sizeof(s_ret.hang_why), "HANG %s", why);
    snprintf(s_ret.hang_detail, sizeof(s_ret.hang_detail), "%s",
             detail ? detail : "");
    s_ret.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    char ev[EV_LEN];
    snprintf(ev, sizeof(ev), "HANG %s", why);
    muse_crashlog_event(ev);
    atomic_store(&s_hang_pending, true);
}

static void task_brief(char *out, size_t cap, const char *name)
{
    TaskHandle_t t = xTaskGetHandle(name);
    if (!t) {
        snprintf(out, cap, "%s -", name);
        return;
    }
    eTaskState st = eTaskGetState(t);
    char c = st == eRunning ? 'X' : st == eReady ? 'R' : st == eBlocked ? 'B'
             : st == eSuspended ? 'S' : '?';
    snprintf(out, cap, "%s %c p%u hwm%u", name, c,
             (unsigned)uxTaskPriorityGet(t),
             (unsigned)uxTaskGetStackHighWaterMark(t));
}

void muse_crashlog_hang(const char *why, const char *detail)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_hang_writing, &expected, true)) {
        return;   /* one snapshot at a time */
    }
    if (s_ret.magic != MAGIC) {
        memset(&s_ret, 0, sizeof(s_ret));
        s_ret.magic = MAGIC;
    }
    snprintf(s_ret.hang_why, sizeof(s_ret.hang_why), "HANG %s", why);
    snprintf(s_ret.hang_detail, sizeof(s_ret.hang_detail), "%s",
             detail ? detail : "");
    s_ret.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    s_ret.heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s_ret.heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    memcpy(s_ret.page, s_page, sizeof(s_ret.page));
    char ev[EV_LEN];
    snprintf(ev, sizeof(ev), "HANG %s", why);
    muse_crashlog_event(ev);

    /* Compose the same snapshot init() would save after the restart,
     * and persist it now: the record must not depend on how (or
     * whether) the chip comes back. */
    int off = snprintf(s_snap, sizeof(s_snap),
        "fw %s reset hang uptime %us cause %s page %s heap free %u "
        "largest %u psram free %u\n",
        MUSE_CUSTOM_FW_ID, (unsigned)s_ret.uptime_s, s_ret.hang_why,
        s_ret.page[0] ? s_ret.page : "?",
        (unsigned)s_ret.heap_free, (unsigned)s_ret.heap_largest,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (s_ret.hang_detail[0] && off < (int)sizeof(s_snap) - 220) {
        off += snprintf(s_snap + off, sizeof(s_snap) - off, "hang: %s\n",
                        s_ret.hang_detail);
    }
    char brief[64];
    const char *names[] = { "muse_voice", "muse_input", "lvgl",
                            "muse_chat", "muse_tts", "hang_mon" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]) &&
                       off < (int)sizeof(s_snap) - 80; i++) {
        task_brief(brief, sizeof(brief), names[i]);
        off += snprintf(s_snap + off, sizeof(s_snap) - off, "%s\n", brief);
    }
    portENTER_CRITICAL(&s_ring_mux);
    uint32_t n = s_ret.count < EVENTS ? s_ret.count : EVENTS;
    uint32_t head = s_ret.head;
    static char ring[EVENTS][EV_LEN];
    for (uint32_t i = 0; i < n; i++) {
        memcpy(ring[i], s_ret.events[(head + EVENTS - n + i) % EVENTS],
               EV_LEN);
    }
    portEXIT_CRITICAL(&s_ring_mux);
    for (uint32_t i = 0; i < n && off < (int)sizeof(s_snap) - EV_LEN - 2; i++) {
        off += snprintf(s_snap + off, sizeof(s_snap) - off, "%s\n", ring[i]);
    }
    nvs_handle_t h;
    if (nvs_open("crashlog", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "last", s_snap);
        nvs_commit(h);
        nvs_close(h);
    }
    s_snap_loaded = true;
    ESP_LOGW(TAG, "hang record saved: %s (%s)", why, detail ? detail : "");
    atomic_store(&s_hang_writing, false);
}

#define HANG_RECORD_MS 15000
#define HANG_RESTART_MS 35000
#define HANG_BOOT_GRACE_US (90LL * 1000000)

static void hang_monitor_task(void *arg)
{
    (void)arg;
    bool recorded = false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        int64_t now = esp_timer_get_time();
        if (atomic_exchange(&s_hang_pending, false)) {
            /* Flagged by a PSRAM-stack task: persist from here. The
             * why/detail already sit in retained RAM; hang() copies
             * them into the snapshot (strip its "HANG " prefix). */
            char why[64], detail[192];
            strlcpy(why, s_ret.hang_why +
                             (strncmp(s_ret.hang_why, "HANG ", 5) ? 0 : 5),
                    sizeof(why));
            strlcpy(detail, s_ret.hang_detail, sizeof(detail));
            muse_crashlog_hang(why, detail);
        }
        if (now < HANG_BOOT_GRACE_US || muse_ota_busy()) {
            recorded = false;
            continue;
        }
        bool dark = muse_state_asleep() || muse_ui_dark();
        uint32_t ui_ms = muse_ui_heartbeat_ms();
        uint32_t voice_ms = muse_voice_quiet_ms();
        uint32_t at_ms = 0;
        const char *at = muse_voice_where(&at_ms);
        bool resting = !strcmp(at, "resting (waits for a wake or a request)");
        /* A stale UI only counts awake; a quiet voice task counts
         * unless it is resting (10 s slices) -- and then only well
         * past a slice. */
        uint32_t stale = 0;
        const char *what = NULL;
        if (!dark && ui_ms > stale) { stale = ui_ms; what = "ui stale"; }
        if (!resting && voice_ms > stale) {
            stale = voice_ms; what = "voice quiet";
        }
        if (!what || stale < HANG_RECORD_MS) {
            recorded = false;
            continue;
        }
        float mode_s = 0;
        muse_mode_t mode = muse_state_mode(&mode_s);
        char chat[96];
        muse_chat_where(chat, sizeof(chat));
        char detail[192];
        snprintf(detail, sizeof(detail),
                 "%s %ums ui %ums voice %ums at \"%s\" %ums mode %d %.0fs "
                 "chat hb %ums %s ss conns %d",
                 what, (unsigned)stale, (unsigned)ui_ms,
                 (unsigned)voice_ms, at, (unsigned)at_ms, (int)mode,
                 (double)mode_s, (unsigned)muse_chat_heartbeat_ms(), chat,
                 muse_ss_conn_count());
        if (!recorded) {
            recorded = true;
            muse_crashlog_hang(what, detail);
        }
        if (stale >= HANG_RESTART_MS && !dark &&
            mode != MUSE_MODE_OFF) {
            muse_crashlog_hang("auto restart", detail);
            ESP_LOGE(TAG, "hang persisted %u ms: restarting", (unsigned)stale);
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_restart();
        }
    }
}

void muse_crashlog_monitor_start(void)
{
    static atomic_bool started;
    bool expected = false;
    if (!atomic_compare_exchange_strong(&started, &expected, true)) {
        return;
    }
    /* Internal stack on purpose (flash writes); priority above the
     * voice/input tasks (6) so a livelock there cannot starve it,
     * below the Wi-Fi/BLE system tasks. */
    if (xTaskCreate(hang_monitor_task, "hang_mon", 4096, NULL, 7, NULL)
            != pdPASS) {
        atomic_store(&started, false);
        ESP_LOGE(TAG, "hang monitor task failed");
    }
}

/* ---- V1.0.20: view on-device + upload to the relay ---- */

#include <stdatomic.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "freertos/idf_additions.h"
#include "muse_chat.h"
#include "muse_ss.h"
#include "muse_tts.h"
#include "muse_usage.h"   /* V1.0.31: usage diag rides the upload */
#include "network_proxy_tls.h"

const char *muse_crashlog_text(void)
{
    snap_load();
    return s_snap[0] ? s_snap : "none saved\n";
}

/* V1.0.39: append the live event ring (this boot's reconnect stages:
 * wake/wifi join/assoc/got ip/vm restore/sess ...) to buf at off.
 * Before, Upload sent only the saved crash snapshot, so a badge that
 * merely couldn't reconnect uploaded nothing about it. Returns the
 * new offset; bounded by cap, oldest first. */
static int append_live_events(char *buf, int cap, int off)
{
    if (s_ret.magic != MAGIC) return off;
    uint32_t head, count;
    portENTER_CRITICAL(&s_ring_mux);
    head = s_ret.head;
    count = s_ret.count;
    portEXIT_CRITICAL(&s_ring_mux);
    uint32_t n = count < EVENTS ? count : EVENTS;
    if (off > cap - 64) return cap - 1;
    off += snprintf(buf + off, cap - off, "\n--- live events (fw %s) ---\n",
                    MUSE_CUSTOM_FW_ID);
    for (uint32_t i = 0; i < n && off < cap - EV_LEN - 2; i++) {
        char line[EV_LEN];
        portENTER_CRITICAL(&s_ring_mux);
        memcpy(line, s_ret.events[(head + EVENTS - n + i) % EVENTS], EV_LEN);
        portEXIT_CRITICAL(&s_ring_mux);
        line[EV_LEN - 1] = '\0';
        off += snprintf(buf + off, cap - off, "%s\n", line);
    }
    return off;
}

static atomic_bool s_uploading;
static char s_upload_status[96] = "Upload crash log";
static portMUX_TYPE s_upload_mux = portMUX_INITIALIZER_UNLOCKED;

static void upload_set_status(const char *s)
{
    portENTER_CRITICAL(&s_upload_mux);
    snprintf(s_upload_status, sizeof(s_upload_status), "%s", s);
    portEXIT_CRITICAL(&s_upload_mux);
}

void muse_crashlog_upload_status(char *buf, int len)
{
    portENTER_CRITICAL(&s_upload_mux);
    snprintf(buf, len, "%s", s_upload_status);
    portEXIT_CRITICAL(&s_upload_mux);
}

/* V1.0.32: one POST attempt on one route. why gets the failing
 * stage; returns true only on relay HTTP 200. */
static bool upload_route(const char *full, const char *token,
                         const char *body, int blen, bool use_proxy,
                         char *why, int why_cap)
{
    bool use_tls = !strncmp(full, "https://", 8);
    esp_transport_handle_t transport =
        use_proxy ? network_proxy_http_transport(use_tls) : NULL;
    if (use_proxy && !transport) {
        snprintf(why, why_cap, "proxy no transport");
        return false;
    }
    esp_http_client_config_t cfg = {
        .url = full,
        .timeout_ms = 20000,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
#if CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT
    cfg.transport = transport;
#else
    if (transport) {
        esp_transport_destroy(transport);
        snprintf(why, why_cap, "proxy unsupported");
        return false;
    }
#endif
    bool ok = false;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        snprintf(why, why_cap, "http init failed");
    } else {
        esp_http_client_set_method(c, HTTP_METHOD_POST);
        esp_http_client_set_header(c, "Content-Type", "text/plain");
        if (token[0]) {
            char auth[176];
            snprintf(auth, sizeof(auth), "Bearer %s", token);
            esp_http_client_set_header(c, "Authorization", auth);
            memset(auth, 0, sizeof(auth));
        }
        esp_err_t e = esp_http_client_open(c, blen);
        if (e != ESP_OK) {
            snprintf(why, why_cap, "connect %s", esp_err_to_name(e));
        } else {
            int sent = 0;
            while (sent < blen) {
                int n = esp_http_client_write(c, body + sent, blen - sent);
                if (n <= 0) break;
                sent += n;
            }
            if (sent < blen) {
                snprintf(why, why_cap, "send %d/%d", sent, blen);
            } else if (esp_http_client_fetch_headers(c) < 0) {
                snprintf(why, why_cap, "no reply");
            } else {
                int code = esp_http_client_get_status_code(c);
                ok = code == 200;
                if (!ok) {
                    snprintf(why, why_cap,
                             code == 404 ? "relay needs update"
                                         : "relay HTTP %d", code);
                }
            }
        }
        esp_http_client_cleanup(c);
    }
    if (transport) esp_transport_destroy(transport);
    return ok;
}

/* POST the snapshot to <relay base>/crashlog with the relay token.
 * The relay stores it as crashlog-latest.txt for Muse to pull;
 * nothing is sent until the user taps Upload in Settings >
 * Developer.
 *
 * V1.0.32: on device this failed with ESP_ERR_HTTP_CONNECT while
 * OTA to the same relay worked. Difference: OTA sheds first
 * (pauses session redial, closes ALL SS relay connections) and
 * dials fresh; upload dialled once, concurrently, into the SS
 * relay's 4 connection slots already held by the session and
 * the usage fetch's 30 s retries -- a full house rejects the
 * new dial. Now upload sheds like OTA, tries proxy, retries
 * proxy once after re-shedding, then direct; the status line
 * names the route and stage that failed. */
static void upload_task(void *arg)
{
    (void)arg;
    char url[256], token[160];
    bool ok = false;
    char why[96] = "failed";
    char *body = NULL;
    bool shed = false;
    if (!muse_tts_relay_config(url, sizeof(url), token, sizeof(token)) || !url[0]) {
        snprintf(why, sizeof(why), "no relay set");
        goto done;
    }
    {
        const char *suffix = "/v1/audio/speech";
        size_t n = strlen(url), sn = strlen(suffix);
        if (n > sn && !strcmp(url + n - sn, suffix)) url[n - sn] = '\0';
        n = strlen(url);
        while (n > 0 && url[n - 1] == '/') url[--n] = '\0';
        char full[320];
        snprintf(full, sizeof(full), "%s/crashlog", url);
        /* V1.0.31: append the usage-fetch diagnostic log so one
         * Upload carries both; relay/route unchanged. */
        const char *crash = muse_crashlog_text();
        const char *diag = muse_usage_diag_text();
        int cap = (int)strlen(crash) + (int)strlen(diag)
                  + EVENTS * (EV_LEN + 1) + 128;   /* + live ring (V1.0.39) */
        body = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (body) {
            int off = snprintf(body, cap, "%s", crash);
            off = append_live_events(body, cap, off);
            off += snprintf(body + off, cap - off,
                     "\n--- usage diag (fw %s) ---\n%s",
                     MUSE_CUSTOM_FW_ID, diag);
        } else {
            body = (char *)crash;
        }
        int blen = (int)strlen(body);
        network_proxy_config_t proxy;
        network_proxy_get_active(&proxy);
        bool use_proxy = proxy.type != NETWORK_PROXY_OFF;
        network_proxy_wipe(&proxy, sizeof(proxy));
        /* Shed like OTA: stop the session redialling into the SS
         * slots, close every relay connection, wait for them to
         * exit, then dial fresh. Owners reconnect after. */
        muse_chat_auto_pause(true);
        shed = true;
        muse_ss_close_all();
        for (int i = 0; i < 50 && muse_ss_conn_count() > 0; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        char stage[40];
        if (use_proxy) {
            upload_set_status("Uploading (proxy)...");
            ok = upload_route(full, token, body, blen, true,
                              stage, sizeof(stage));
            if (!ok) {
                ESP_LOGW(TAG, "upload proxy failed: %s; retrying", stage);
                muse_ss_close_all();
                for (int i = 0; i < 50 && muse_ss_conn_count() > 0; i++) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                upload_set_status("Uploading (proxy retry)...");
                ok = upload_route(full, token, body, blen, true,
                                  stage, sizeof(stage));
            }
            if (!ok) {
                char pstage[40];
                snprintf(pstage, sizeof(pstage), "%s", stage);
                upload_set_status("Uploading (direct)...");
                ok = upload_route(full, token, body, blen, false,
                                  stage, sizeof(stage));
                if (!ok) {
                    snprintf(why, sizeof(why), "P:%s D:%s", pstage, stage);
                }
            }
        } else {
            upload_set_status("Uploading (direct)...");
            ok = upload_route(full, token, body, blen, false,
                              stage, sizeof(stage));
            if (!ok) snprintf(why, sizeof(why), "D:%s", stage);
        }
    }
done:
    if (shed) muse_chat_auto_pause(false);
    if (body && body != muse_crashlog_text()) free(body);
    memset(token, 0, sizeof(token));
    upload_set_status(ok ? "Uploaded OK" : why);
    ESP_LOGI(TAG, "crashlog upload %s (%s)", ok ? "ok" : "failed", why);
    atomic_store(&s_uploading, false);
    vTaskDeleteWithCaps(NULL);
}

bool muse_crashlog_upload(void)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_uploading, &expected, true)) {
        return false;   /* already uploading */
    }
    upload_set_status("Uploading...");
    if (xTaskCreateWithCaps(upload_task, "crashlog_up", 16384, NULL, 4, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        atomic_store(&s_uploading, false);
        upload_set_status("Upload failed");
        return false;
    }
    return true;
}
