#pragma once
#include <stdbool.h>
/* V1.0.24: account usage ring data. Muse writes usage_pct /
 * usage_reset ("MM-DD") into the relay OTA manifest.json (already
 * token-guarded and proxy-reachable, so no relay change); the badge
 * fetches it periodically and caches the last values in NVS.
 * V1.0.27: proxy failure falls back to a direct relay fetch (the
 * company Wi-Fi case: SS unreachable but the relay itself may be),
 * and a long-press on the ring forces an immediate refresh. */
void muse_usage_poll(void);              /* call from a UI tick */
bool muse_usage_get(int *pct, char *reset, int reset_cap); /* false: no data yet */
bool muse_usage_refresh_now(void);       /* long-press: fetch immediately */
/* 0 idle, 1 fetching, 2 failed within the last few seconds
 * (fail_code gets a short stage code: WIFI/CFG/PRXY/CONN/RESP/
 * HTTPnnn/BODY/FIELD/TASK). */
int muse_usage_state(char *fail_code, int fail_cap);
/* V1.0.31: full diagnostic log of recent fetches (route, HTTP
 * status, content-length vs bytes read, body head, parse result,
 * stage timings; never the token or relay host). Appended to the
 * Developer crash-log upload so Muse can analyse a FAIL FIELD
 * from the actual bytes the badge received. */
const char *muse_usage_diag_text(void);
