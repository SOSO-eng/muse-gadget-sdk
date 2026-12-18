/*
 * Captive-portal auto-login for the badge build: company/hotel Wi-Fi that
 * intercepts traffic until a web page takes a username + password. When
 * enabled, a background worker probes connectivity DIRECTLY (never through
 * the SS tunnel or any proxy -- the portal must see the badge's own
 * MAC/IP), and if intercepted, submits the stored credentials: generic
 * HTML form parsing, plus the Ruijie ePortal plaintext adapter. Session
 * expiry is handled by periodic re-probe + re-login.
 *
 * Safety: a credential rejection stops automatic retries until the user
 * acts (enterprise portals lock accounts after repeated bad passwords);
 * network failures back off with a bounded count. Credentials live in
 * NVS, are entered on the device (Settings > Wi-Fi > Portal login) or
 * the wired console, and are never echoed or logged.
 *
 * Console: >portal.user=<name>  >portal.password=<secret>
 *          >portal.on / >portal.off / >portal? / >portal.login
 * Default off; with it off nothing probes or logs in.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_PORTAL_USER_MAX 63
#define MUSE_PORTAL_PASSWORD_MAX 127

typedef struct {
    char user[MUSE_PORTAL_USER_MAX + 1];
    bool password_set;   /* the password itself is never exposed */
    bool on;
    bool configured;
} muse_portal_config_t;

/* Start the worker if the switch was left on (called once at UI build). */
void muse_portal_init(void);

void muse_portal_get_config(muse_portal_config_t *out);
bool muse_portal_set_user(const char *user);
bool muse_portal_set_password(const char *password);
bool muse_portal_enabled(void);
/* Turning it on starts the worker (probe + login as needed). */
void muse_portal_set_enabled(bool on);

/* "Login now": one immediate probe+login attempt, also clears the
 * auth-failure stop. False if an attempt is already running or the
 * credentials are not set. Works even while the switch is off (a manual
 * test), but automatic re-login needs the switch on. */
bool muse_portal_login_now(void);

/* Short state line for Settings, e.g. "Online", "Logging in...",
 * "Failed: wrong username or password (auto-retry stopped)".
 * diag (optional) gets the multi-line diagnostic detail: probe result,
 * redirect target, vendor fingerprint, form fields -- never the
 * password. Either buffer may be NULL. */
void muse_portal_status(char *state, size_t state_cap,
                        char *diag, size_t diag_cap);

/* Pause/resume the worker (OTA sheds it before downloading: a portal
 * probe/login episode holds an HTTP/TLS session whose internal-RAM
 * structs compete with the OTA download, and its periodic re-probe
 * keeps internal RAM fragmented). Suspend stops new attempts and aborts
 * a running one between requests; the portal session itself (bound to
 * the badge MAC/IP by the gateway) is unaffected. Resume wakes the
 * worker to re-probe. */
void muse_portal_suspend(void);
void muse_portal_resume(void);
/* True while a probe/login episode is running. */
bool muse_portal_busy(void);

/* Console words portal.* ; true if the line was one. wired=false
 * (wireless console) refuses portal.user / portal.password changes. */
bool muse_portal_console(char *line, bool wired);

#ifdef __cplusplus
}
#endif
