#pragma once

/*
 * The function-page registry (V1.0.1): one list of the pages the Launcher
 * grid shows. The home's right-swipe sequence (which pages, in which
 * order) is the user's, stored in NVS; the default is Settings alone.
 * Latest Reply is never in the sequence (V1.0.5): it lives only left of
 * home, reached by the back swipe or its Launcher card.
 *
 * Adding a future function = one entry in muse_pages.c's table (plus its
 * navigation in muse_ui.c); the Launcher and the Swipe pages settings
 * pick it up from here.
 */

#include <stdbool.h>

typedef enum {
    MUSE_PAGE_LATEST = 0,   /* the latest-reply tile */
    MUSE_PAGE_SETTINGS,     /* the Settings list */
    MUSE_PAGE_WIFI,
    MUSE_PAGE_SOUND,
    MUSE_PAGE_DISPLAY,
    MUSE_PAGE_ABOUT,
    MUSE_PAGE_POKER,        /* the poker table companion (V1.0.6) */
    MUSE_PAGE_COUNT
} muse_page_id_t;

const char *muse_page_name(muse_page_id_t id);
/* Settings sub-page name for muse_settings_ui_open(), NULL for the tiles. */
const char *muse_page_settings_name(muse_page_id_t id);

/* The right-swipe sequence: enabled pages in order. */
int muse_pages_seq_count(void);
muse_page_id_t muse_pages_seq_get(int index);
bool muse_pages_seq_contains(muse_page_id_t id);
int muse_pages_seq_index(muse_page_id_t id);   /* -1 when not in the sequence */
/* Whether a page may sit in the right-swipe sequence at all. Latest
 * Reply may not: it is the page left of home, not a right-hand page. */
bool muse_page_seq_allowed(muse_page_id_t id);
/* Add (at the end) or remove; persisted. Removing the last page is refused
 * (the sequence never goes empty: right swipe always lands somewhere),
 * and adding Latest Reply is refused. */
bool muse_pages_seq_set(muse_page_id_t id, bool on);
/* Move one step earlier (-1) or later (+1) in the sequence; persisted. */
bool muse_pages_seq_move(muse_page_id_t id, int dir);
