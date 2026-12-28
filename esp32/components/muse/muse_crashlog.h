#pragma once
#include <stdbool.h>
#include <stdint.h>
/* V1.0.19 crash context: a retained-RAM event ring (no flash writes
 * while running, so logging itself cannot crash the badge), copied
 * to NVS on the first boot after an abnormal reset. Developer page
 * shows the summary; >crashlog on the serial console prints all. */
void muse_crashlog_init(void);
void muse_crashlog_event(const char *what);
void muse_crashlog_page(const char *page);
void muse_crashlog_panic(const void *addr, const char *cause);
bool muse_crashlog_summary(char *buf, int len);   /* false: no crash saved */
void muse_crashlog_print(void);
void muse_crashlog_clear(void);
const char *muse_crashlog_text(void);   /* V1.0.20: full log, for the Developer viewer */
bool muse_crashlog_upload(void);        /* POST to relay /crashlog (user-tapped only) */
/* V1.0.37 hang record: snapshot the context NOW (retained RAM + NVS
 * "last", the same slot Developer > Crash log shows and Upload sends),
 * so a hang that ends in a forced restart still leaves a record.
 * Internal-RAM-stack callers only: it writes flash. */
void muse_crashlog_hang(const char *why, const char *detail);
/* Same record from a PSRAM-stack task (voice/session): flags retained
 * RAM only; the monitor (internal stack) writes it to NVS within 1 s.
 * Never call muse_crashlog_hang() itself from a PSRAM stack. */
void muse_crashlog_flag(const char *why, const char *detail);
/* V1.0.37: start the hang monitor (internal stack): watches the UI
 * frame heartbeat and the voice task; records at 15 s stale and
 * restarts the chip at 35 s if it persists (not during OTA/dark). */
void muse_crashlog_monitor_start(void);
void muse_crashlog_upload_status(char *buf, int len);
