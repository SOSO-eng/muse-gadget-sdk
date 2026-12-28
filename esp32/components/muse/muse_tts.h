/*
 * Spoken replies via a user-run TTS relay (OpenAI-compatible
 * POST /v1/audio/speech -> MP3 stream). Configured over the wired console:
 *   >tts.url=https://host:port/v1/audio/speech
 *   >tts.token=<secret>          (never echoed or logged)
 *   >tts.voice=zh-CN-XiaoxiaoNeural
 *   >tts.on / >tts.off / >tts?  / >tts.test=<text>
 * With no URL configured the firmware behaves exactly as stock: replies are
 * shown at reading pace. The fetch runs on its own worker task through the
 * current network's SOCKS5/HTTP proxy (network_proxy_http_transport, the
 * muse_account_api.c pattern); the session task drains MP3 bytes with
 * muse_tts_poll() and feeds tts_data().
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* URL set and speech not switched off. */
bool muse_tts_configured(void);

/* The spoken-replies switch (default on), shared by Settings > Sound,
 * the console >tts.on/off, and persisted in NVS. Off: no relay fetch,
 * replies show at silent reading pace. */
bool muse_tts_enabled(void);
void muse_tts_set_enabled(bool on);

/* Clean reply text for speech: strip markdown/links/emoji/widget tokens,
 * collapse whitespace, cap length at a sentence boundary. Returns bytes
 * written (0 = nothing speakable). dst is NUL-terminated. */
size_t muse_tts_clean(const char *src, char *dst, size_t cap);

/* Start fetching MP3 for already-cleaned text (copied). One fetch at a
 * time; false if busy, unconfigured, or out of memory. */
bool muse_tts_start(const char *text);

/* Drain fetched MP3. Returns bytes copied. *state: 0 running, 1 done
 * (all bytes delivered), -1 failed (bytes delivered so far still count). */
size_t muse_tts_poll(uint8_t *buf, size_t cap, int *state);

/* Abandon the current fetch (turn cancelled / new turn). */
void muse_tts_cancel(void);

/* True while a fetch is running (conversation or poker speech share the
 * one worker; a new job must wait or retry, never silently drop). */
bool muse_tts_busy(void);

/* Wait until no fetch is running. False on timeout. Callers that cancel
 * a fetch they own (poker speech) wait here so no stale RUNNING state is
 * left behind to block the next job. */
bool muse_tts_wait_idle(int timeout_ms);

/* Why the last fetch failed, for an on-screen hint instead of silence. */
typedef enum {
    MUSE_TTS_ERR_NONE = 0,
    MUSE_TTS_ERR_TIMEOUT,    /* no first byte / stalled stream */
    MUSE_TTS_ERR_CONNECT,    /* could not reach the relay */
    MUSE_TTS_ERR_REJECTED,   /* relay answered non-200 (auth/config) */
    MUSE_TTS_ERR_OTHER,
} muse_tts_err_t;
muse_tts_err_t muse_tts_last_error(void);

/* Relay URL + token snapshot for the custom OTA (muse_ota.c), which hosts
 * firmware on the same server. False if no URL is configured. */
bool muse_tts_relay_config(char *url, size_t url_cap, char *token, size_t token_cap);

/* Console words tts.* ; true if the line was one. wired=false (wireless
 * console) refuses tts.token / tts.url changes. */
bool muse_tts_console(char *line, bool wired);

#ifdef __cplusplus
}
#endif
