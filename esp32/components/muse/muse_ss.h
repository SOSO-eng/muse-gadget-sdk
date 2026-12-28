/*
 * Built-in Shadowsocks client for the badge build: a loopback SOCKS5 relay
 * (127.0.0.1:1081) that forwards through the user's own SS server, so the
 * badge can join any ordinary Wi-Fi and still reach Muse / the TTS+OTA
 * relay without the phone hotspot + SS app chain.
 *
 * Insertion point: network_proxy_get_active() consults
 * muse_ss_proxy_override() (weak symbol in network_proxy_tls.c). When SS is
 * enabled and configured, every consumer of the active proxy -- the Muse
 * session (network_proxy_tls_connect), TTS, OTA, account API, vm_api --
 * sees a plain SOCKS5 proxy on loopback and needs no changes. The relay
 * itself dials the SS server directly (never through a proxy). Local
 * targets keep bypassing via network_proxy_local_host as before.
 *
 * Configured in Settings > Wi-Fi > Shadowsocks or over the wired console
 * (password never echoed or logged):
 *   >ss.server=<host>  >ss.port=<n>  >ss.password=<secret>
 *   >ss.method=aes-256-gcm|aes-128-gcm|aes-192-gcm|chacha20-ietf-poly1305|
 *   aes-128/192/256-cfb|aes-128/192/256-ctr|camellia-128/192/256-cfb
 *   >ss.on / >ss.off / >ss? / >ss.test=<host:port>
 * Both share the same NVS config. Default off; with SS off
 * the per-network SOCKS5/HTTP proxy behaves exactly as stock.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "network_proxy.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_SS_RELAY_PORT 1081

/* Enabled in Settings/console and server+password+method configured. */
bool muse_ss_active(void);

/* Shutdown relay connections idle >= idle_ms to free their internal-RAM
 * task stacks (OTA calls this before downloading; owners reconnect).
 * Returns how many were shut down. */
int muse_ss_close_idle(int idle_ms);

/* Shutdown every relay connection (OTA before downloading: the session
 * connection's keepalive activity kept it "not idle", so close_idle
 * shed nothing and the download gate kept failing). Owners reconnect
 * on their own; the download dials a fresh connection. */
int muse_ss_close_all(void);
int muse_ss_conn_count(void);   /* live relay connections (OTA shed drain) */

/* Relay listener bound and accepting (false until first start completes). */
bool muse_ss_relay_ready(void);

/* The on/off switch (default off), shared by Settings > Wi-Fi and the
 * console >ss.on/off, persisted in NVS. Turning it on starts the relay
 * listener; existing connections keep their old route, new ones use SS. */
bool muse_ss_enabled(void);
void muse_ss_set_enabled(bool on);

#define MUSE_SS_SERVER_MAX 127
#define MUSE_SS_PASSWORD_MAX 127
#define MUSE_SS_METHOD_MAX 31

/* Settings-form view of the config. The password itself is never exposed,
 * only whether one is set. */
typedef struct {
    char server[MUSE_SS_SERVER_MAX + 1];
    uint16_t port;
    bool password_set;
    char method[MUSE_SS_METHOD_MAX + 1];
    bool on;
    bool configured;
} muse_ss_config_t;

void muse_ss_get_config(muse_ss_config_t *out);
/* Validate, persist to the shared NVS config, and apply immediately. */
bool muse_ss_set_server(const char *server);
bool muse_ss_set_port(uint16_t port);
bool muse_ss_set_password(const char *password);
bool muse_ss_set_method(const char *method);

typedef enum {
    MUSE_SS_TEST_IDLE,
    MUSE_SS_TEST_RUNNING,
    MUSE_SS_TEST_OK,
    MUSE_SS_TEST_FAIL,
} muse_ss_test_state_t;

/* Start an asynchronous end-to-end test through the relay (the Settings
 * equivalent of >ss.test=example.com:443). False if one is running. */
bool muse_ss_test_start(void);
muse_ss_test_state_t muse_ss_test_state(char *message, size_t message_size);

/* network_proxy_get_active() hook: when SS is active, fills *out with the
 * loopback SOCKS5 relay and returns true. Starts the listener lazily. */
bool muse_ss_proxy_override(network_proxy_config_t *out);

/* Console words ss.* ; true if the line was one. wired=false (wireless
 * console) refuses ss.password / ss.server changes. */
bool muse_ss_console(char *line, bool wired);

#ifdef __cplusplus
}
#endif
