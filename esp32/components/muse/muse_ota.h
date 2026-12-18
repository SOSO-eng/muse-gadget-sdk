/*
 * Custom OTA for the badge build: firmware updates hosted on the user's own
 * TTS relay server, so updating no longer needs a Mac + esptool.
 *
 * The relay base URL and Bearer token are reused from the TTS config
 * (>tts.url / >tts.token): the manifest is GET <base>/ota/manifest.json and
 * the image GET <base>/ota/<file>, both through the current network's
 * SOCKS5/HTTP proxy like every other fetch. The manifest names the version,
 * size and SHA-256; the download is verified against that hash and then by
 * esp_ota_end (image SHA-256 + signature), written to the idle OTA slot,
 * and booted once as PENDING_VERIFY: the existing health check in app.c
 * keeps it only if the control WS comes up, otherwise the bootloader rolls
 * back to the previous firmware.
 *
 * Manual only: Settings > About > Check for update, or the console
 * >ota.update / >ota.check / >ota? . Nothing checks on its own.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* This custom build's identity, compared with the manifest's "version".
 * Bump on every release that goes to the relay. */
#define MUSE_CUSTOM_FW_ID "zhou-v18"

/* Start a check (install=false: report only) or check+install (true).
 * False if already running or the relay isn't configured. */
bool muse_ota_start(bool install);

/* One-line status for the Settings UI / console, e.g.
 * "Up to date (zhou-v5)", "Downloading zhou-v5: 42%", "Failed: ...". */
void muse_ota_status(char *out, unsigned cap);
bool muse_ota_busy(void);

/* Console words ota.* ; true if the line was one. */
bool muse_ota_console(char *line, bool wired);

#ifdef __cplusplus
}
#endif
