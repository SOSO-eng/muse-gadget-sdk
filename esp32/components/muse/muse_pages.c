/*
 * The function-page registry and the user's right-swipe sequence
 * (muse_pages.h). The sequence lives in its own NVS namespace as a short
 * string of page ids ("0,1"), so a firmware update that adds pages keeps
 * the user's picks and order.
 */

#include "muse_pages.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "muse_pages";

static const struct {
    const char *name;
    const char *settings;   /* muse_settings_ui_open() name, NULL: a tile */
} PAGES[MUSE_PAGE_COUNT] = {
    [MUSE_PAGE_LATEST] = { "Latest Reply", NULL },
    [MUSE_PAGE_SETTINGS] = { "Settings", NULL },
    [MUSE_PAGE_WIFI] = { "Wi-Fi", "wifi" },
    [MUSE_PAGE_SOUND] = { "Sound", "sound" },
    [MUSE_PAGE_DISPLAY] = { "Display", "display" },
    [MUSE_PAGE_ABOUT] = { "About", "about" },
    [MUSE_PAGE_POKER] = { "Poker", NULL },
};

const char *muse_page_name(muse_page_id_t id)
{
    return id >= 0 && id < MUSE_PAGE_COUNT ? PAGES[id].name : "?";
}

const char *muse_page_settings_name(muse_page_id_t id)
{
    return id >= 0 && id < MUSE_PAGE_COUNT ? PAGES[id].settings : NULL;
}

/* ---------- the sequence ---------- */

static muse_page_id_t s_seq[MUSE_PAGE_COUNT];
static int s_seq_n = -1;   /* -1: not loaded yet */

static void seq_save(void)
{
    char buf[MUSE_PAGE_COUNT * 2 + 1];
    int at = 0;
    for (int i = 0; i < s_seq_n; i++) {
        at += snprintf(buf + at, sizeof(buf) - at, "%s%d", i ? "," : "", (int)s_seq[i]);
    }
    nvs_handle_t nvs;
    if (nvs_open("pages", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "seq", buf);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static void seq_load(void)
{
    if (s_seq_n >= 0) {
        return;
    }
    s_seq_n = 0;
    char buf[64] = "";
    nvs_handle_t nvs;
    if (nvs_open("pages", NVS_READONLY, &nvs) == ESP_OK) {
        size_t n = sizeof(buf);
        nvs_get_str(nvs, "seq", buf, &n);
        nvs_close(nvs);
    }
    bool migrated = false;
    for (const char *p = buf; *p && s_seq_n < MUSE_PAGE_COUNT; p++) {
        if (*p >= '0' && *p < '0' + MUSE_PAGE_COUNT) {
            muse_page_id_t id = (muse_page_id_t)(*p - '0');
            if (!muse_page_seq_allowed(id)) {
                migrated = true;   /* V1.0.5: Latest Reply leaves the sequence */
            } else if (muse_pages_seq_index(id) < 0) {
                s_seq[s_seq_n++] = id;
            }
        }
    }
    if (s_seq_n == 0) {   /* first run, a corrupt value, or a sequence that
                            * held only Latest Reply: Settings, the page the
                            * advance swipe has always reached */
        s_seq[0] = MUSE_PAGE_SETTINGS;
        s_seq_n = 1;
        migrated = migrated || buf[0] != '\0';
    }
    if (migrated) {
        seq_save();   /* the stored sequence no longer names Latest Reply */
    }
    ESP_LOGI(TAG, "swipe sequence: %d page(s)", s_seq_n);
}

bool muse_page_seq_allowed(muse_page_id_t id)
{
    return id > MUSE_PAGE_LATEST && id < MUSE_PAGE_COUNT;
}

int muse_pages_seq_count(void)
{
    seq_load();
    return s_seq_n;
}

muse_page_id_t muse_pages_seq_get(int index)
{
    seq_load();
    return index >= 0 && index < s_seq_n ? s_seq[index] : MUSE_PAGE_SETTINGS;
}

int muse_pages_seq_index(muse_page_id_t id)
{
    /* seq_load asks while building the list, but by then s_seq_n is
     * already >= 0, so this cannot recurse (V1.0.7: callers that forgot
     * to load first read an empty sequence and hid enabled pages). */
    if (s_seq_n < 0) {
        seq_load();
    }
    for (int i = 0; i < (s_seq_n > 0 ? s_seq_n : 0); i++) {
        if (s_seq[i] == id) {
            return i;
        }
    }
    return -1;
}

bool muse_pages_seq_contains(muse_page_id_t id)
{
    seq_load();
    return muse_pages_seq_index(id) >= 0;
}

bool muse_pages_seq_set(muse_page_id_t id, bool on)
{
    if (on && !muse_page_seq_allowed(id)) {
        return false;   /* Latest Reply stays left of home */
    }
    seq_load();
    int at = muse_pages_seq_index(id);
    if (on == (at >= 0)) {
        return true;
    }
    if (on) {
        s_seq[s_seq_n++] = id;
    } else {
        if (s_seq_n <= 1) {
            return false;   /* never empty */
        }
        memmove(&s_seq[at], &s_seq[at + 1], (s_seq_n - at - 1) * sizeof(s_seq[0]));
        s_seq_n--;
    }
    seq_save();
    return true;
}

bool muse_pages_seq_move(muse_page_id_t id, int dir)
{
    if (!muse_page_seq_allowed(id)) {
        return false;
    }
    seq_load();
    int at = muse_pages_seq_index(id);
    int to = at + (dir < 0 ? -1 : 1);
    if (at < 0 || to < 0 || to >= s_seq_n) {
        return false;
    }
    muse_page_id_t tmp = s_seq[at];
    s_seq[at] = s_seq[to];
    s_seq[to] = tmp;
    seq_save();
    return true;
}
