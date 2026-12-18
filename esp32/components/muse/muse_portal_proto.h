/*
 * Captive-portal auto-login, protocol core: pure parsing/classification
 * logic with no platform dependencies, so the host test
 * (~/workspace/goals/muse-gadget/hidden_files/portal-host-test/) compiles
 * this same header against a mock portal. The firmware side
 * (muse_portal.c) does the direct (never proxied) HTTP and calls in here.
 *
 * Covered: connectivity-probe verdicts, generic HTML form login
 * (action/method/inputs, hidden fields carried over), and the Ruijie
 * ePortal plaintext adapter (the common enterprise/campus gateway).
 * Other vendors (Srun, Sangfor, ...) are deliberately not guessed at;
 * the diagnostics from a real attempt identify them first.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- small helpers ---------- */

static inline int portal_ci_starts(const char *s, const char *prefix)
{
    while (*prefix) {
        char a = *s++, b = *prefix++;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static inline int portal_ci_contains(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle) return 0;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i]) {
            char a = p[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            i++;
        }
        if (i == nl) return 1;
    }
    return 0;
}

/* Bounded copy, always NUL-terminates. Returns bytes copied. */
static inline size_t portal_copy(char *dst, size_t cap, const char *src, size_t len)
{
    if (!cap) return 0;
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
    return len;
}

/* application/x-www-form-urlencoded encoding into out (NUL-terminated).
 * Returns length, or -1 if it does not fit. */
static inline int portal_url_encode(const char *in, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        unsigned char c = *p;
        int unres = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unres) {
            if (o + 1 >= cap) return -1;
            out[o++] = (char)c;
        } else if (c == ' ') {
            if (o + 1 >= cap) return -1;
            out[o++] = '+';
        } else {
            if (o + 3 >= cap) return -1;
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    if (o >= cap) return -1;
    out[o] = 0;
    return (int)o;
}

/* Append "name=value" (both encoded) to a form body being built.
 * body must be NUL-terminated (start with body[0]=0). False if no room. */
static inline bool portal_body_add(char *body, size_t cap,
                                   const char *name, const char *value)
{
    size_t len = strlen(body);
    char enc[768];
    if (portal_url_encode(name, enc, sizeof(enc)) < 0) return false;
    size_t need = len + (len ? 1 : 0) + strlen(enc) + 1;
    if (need >= cap) return false;
    if (len) body[len++] = '&';
    memcpy(body + len, enc, strlen(enc));
    len += strlen(enc);
    body[len++] = '=';
    body[len] = 0;
    if (portal_url_encode(value, enc, sizeof(enc)) < 0) return false;
    if (len + strlen(enc) >= cap) return false;
    memcpy(body + len, enc, strlen(enc) + 1);
    return true;
}

/* ---------- URL handling ---------- */

#define PORTAL_URL_MAX 1024

typedef struct {
    char scheme[8];            /* "http" / "https" */
    char host[128];
    uint16_t port;             /* 0 = scheme default */
    char path[PORTAL_URL_MAX]; /* path + optional "?query", always starts '/' */
} portal_url_t;

/* Parse an absolute http(s) URL. False on anything else. */
static inline bool portal_url_parse(const char *url, portal_url_t *out)
{
    memset(out, 0, sizeof(*out));
    const char *p;
    if (portal_ci_starts(url, "http://")) {
        memcpy(out->scheme, "http", 5);
        p = url + 7;
    } else if (portal_ci_starts(url, "https://")) {
        memcpy(out->scheme, "https", 6);
        p = url + 8;
    } else {
        return false;
    }
    /* authority ends at '/', '?' or end; strip any userinfo */
    const char *auth_end = p;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') auth_end++;
    const char *at = NULL;
    for (const char *q = p; q < auth_end; q++) if (*q == '@') at = q;
    if (at) p = at + 1;
    const char *colon = NULL;
    for (const char *q = p; q < auth_end; q++) if (*q == ':') colon = q;
    const char *host_end = colon ? colon : auth_end;
    if (host_end == p || (size_t)(host_end - p) >= sizeof(out->host)) return false;
    portal_copy(out->host, sizeof(out->host), p, (size_t)(host_end - p));
    if (colon) {
        long port = 0;
        for (const char *q = colon + 1; q < auth_end; q++) {
            if (*q < '0' || *q > '9') return false;
            port = port * 10 + (*q - '0');
            if (port > 65535) return false;
        }
        out->port = (uint16_t)port;
    }
    if (*auth_end == '/') {
        const char *hash = strchr(auth_end, '#');
        size_t len = hash ? (size_t)(hash - auth_end) : strlen(auth_end);
        if (len >= sizeof(out->path)) return false;
        portal_copy(out->path, sizeof(out->path), auth_end, len);
    } else if (*auth_end == '?') {
        const char *hash = strchr(auth_end, '#');
        size_t len = hash ? (size_t)(hash - auth_end) : strlen(auth_end);
        if (len + 1 >= sizeof(out->path)) return false;
        out->path[0] = '/';
        portal_copy(out->path + 1, sizeof(out->path) - 1, auth_end, len);
    } else {
        memcpy(out->path, "/", 2);
    }
    return true;
}

/* Rebuild "scheme://host[:port]path" into out. */
static inline bool portal_url_build(const portal_url_t *u, char *out, size_t cap)
{
    size_t o = 0;
    const char *parts[3] = { u->scheme, "://", u->host };
    for (int i = 0; i < 3; i++) {
        size_t l = strlen(parts[i]);
        if (o + l >= cap) return false;
        memcpy(out + o, parts[i], l);
        o += l;
    }
    if (u->port) {
        char pb[8];
        int n = 0;
        pb[n++] = ':';
        char digits[6];
        int d = 0;
        unsigned v = u->port;
        while (v) { digits[d++] = (char)('0' + v % 10); v /= 10; }
        while (d) pb[n++] = digits[--d];
        pb[n] = 0;
        if (o + (size_t)n >= cap) return false;
        memcpy(out + o, pb, (size_t)n);
        o += (size_t)n;
    }
    size_t l = strlen(u->path);
    if (o + l >= cap) return false;
    memcpy(out + o, u->path, l + 1);
    return true;
}

/* Resolve a possibly-relative reference (redirect Location, form action)
 * against the URL it came from. Handles absolute, scheme-relative //host,
 * absolute-path /x, query-only ?x and relative paths (with ./ and ../
 * collapsing against the base directory). Result in out. */
static inline bool portal_url_resolve(const char *base, const char *ref,
                                      char *out, size_t cap)
{
    while (*ref == ' ' || *ref == '\t') ref++;
    portal_url_t b;
    if (!portal_url_parse(base, &b)) return false;
    if (portal_ci_starts(ref, "http://") || portal_ci_starts(ref, "https://")) {
        if (strlen(ref) >= cap) return false;
        portal_copy(out, cap, ref, strlen(ref));
        return true;
    }
    portal_url_t u = b;
    if (ref[0] == '/' && ref[1] == '/') {
        char tmp[PORTAL_URL_MAX + 16];
        size_t sl = strlen(b.scheme);
        if (sl + 1 + strlen(ref) >= sizeof(tmp)) return false;
        memcpy(tmp, b.scheme, sl);
        tmp[sl] = ':';
        memcpy(tmp + sl + 1, ref, strlen(ref) + 1);
        if (strlen(tmp) >= cap) return false;
        portal_copy(out, cap, tmp, strlen(tmp));
        return true;
    }
    if (ref[0] == '/') {
        if (strlen(ref) >= sizeof(u.path)) return false;
        portal_copy(u.path, sizeof(u.path), ref, strlen(ref));
        return portal_url_build(&u, out, cap);
    }
    if (ref[0] == '?') {
        char *q = strchr(u.path, '?');
        size_t keep = q ? (size_t)(q - u.path) : strlen(u.path);
        if (keep + strlen(ref) >= sizeof(u.path)) return false;
        memcpy(u.path + keep, ref, strlen(ref) + 1);
        return portal_url_build(&u, out, cap);
    }
    if (!ref[0] || ref[0] == '#') {
        return portal_url_build(&b, out, cap);
    }
    /* relative path: merge into the base's directory, then collapse . / .. */
    char merged[PORTAL_URL_MAX];
    char *q = strchr(b.path, '?');
    size_t plen = q ? (size_t)(q - b.path) : strlen(b.path);
    size_t dir = plen;
    while (dir > 0 && b.path[dir - 1] != '/') dir--;
    if (dir + strlen(ref) >= sizeof(merged)) return false;
    memcpy(merged, b.path, dir);
    memcpy(merged + dir, ref, strlen(ref) + 1);
    /* split off the query before collapsing */
    char query[PORTAL_URL_MAX];
    query[0] = 0;
    char *mq = strchr(merged, '?');
    if (mq) {
        portal_copy(query, sizeof(query), mq, strlen(mq));
        *mq = 0;
    }
    char clean[PORTAL_URL_MAX];
    size_t co = 0;
    clean[0] = 0;
    const char *p = merged;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t sl = (size_t)(p - seg);
        if (sl == 1 && seg[0] == '.') continue;
        if (sl == 2 && seg[0] == '.' && seg[1] == '.') {
            while (co > 0 && clean[co - 1] != '/') co--;
            if (co > 0) co--;  /* the slash itself */
            clean[co] = 0;
            continue;
        }
        if (co + 1 + sl >= sizeof(clean)) return false;
        clean[co++] = '/';
        memcpy(clean + co, seg, sl);
        co += sl;
        clean[co] = 0;
    }
    if (!co) { clean[0] = '/'; clean[1] = 0; co = 1; }
    if (co + strlen(query) >= sizeof(u.path)) return false;
    memcpy(u.path, clean, co);
    memcpy(u.path + co, query, strlen(query) + 1);
    return portal_url_build(&u, out, cap);
}

/* Query string of a URL (after '?', "" if none), pointing into url. */
static inline const char *portal_url_query(const char *url)
{
    const char *q = strchr(url, '?');
    return q ? q + 1 : "";
}

/* ---------- probe verdict ---------- */

typedef enum {
    PORTAL_PROBE_ONLINE,      /* expected connectivity-check answer */
    PORTAL_PROBE_REDIRECT,    /* 3xx to somewhere else: the login page */
    PORTAL_PROBE_PAGE,        /* 200 but not the expected body: login page served inline */
    PORTAL_PROBE_ERROR,       /* network error / unexpected status */
} portal_probe_t;

/* Classify one connectivity-check response. expect_204: the endpoint
 * answers 204 with no body when online (miui generate_204); otherwise
 * expect_text must appear in the body (apple "Success", msft
 * "Microsoft Connect Test"). location may be NULL. */
static inline portal_probe_t portal_classify_probe(int status, const char *location,
                                                   const char *body,
                                                   bool expect_204,
                                                   const char *expect_text)
{
    if (status >= 300 && status < 400 && location && location[0]) {
        return PORTAL_PROBE_REDIRECT;
    }
    if (expect_204 && status == 204) return PORTAL_PROBE_ONLINE;
    if (status == 200 && expect_text && body && strstr(body, expect_text)) {
        return PORTAL_PROBE_ONLINE;
    }
    if (status == 200) return PORTAL_PROBE_PAGE;
    return PORTAL_PROBE_ERROR;
}

/* ---------- vendor fingerprint ---------- */

typedef enum {
    PORTAL_VENDOR_UNKNOWN,
    PORTAL_VENDOR_RUIJIE,     /* ePortal */
    PORTAL_VENDOR_SRUN,       /* deep-lan; adapter not implemented yet */
    PORTAL_VENDOR_DRcom,      /* Dr.COM */
    PORTAL_VENDOR_SANGFOR,    /* Sangfor AC */
    PORTAL_VENDOR_HUAWEI,     /* Huawei Agile Controller */
} portal_vendor_t;

static inline const char *portal_vendor_name(portal_vendor_t v)
{
    switch (v) {
    case PORTAL_VENDOR_RUIJIE: return "Ruijie ePortal";
    case PORTAL_VENDOR_SRUN: return "Srun";
    case PORTAL_VENDOR_DRcom: return "Dr.COM";
    case PORTAL_VENDOR_SANGFOR: return "Sangfor";
    case PORTAL_VENDOR_HUAWEI: return "Huawei";
    default: return "unknown";
    }
}

/* Fingerprint from the login URL and (optionally) the page HTML. */
static inline portal_vendor_t portal_fingerprint(const char *url, const char *html)
{
    if (url && (portal_ci_contains(url, "eportal") || portal_ci_contains(url, "ruijie")
                || portal_ci_contains(url, "interface.do"))) {
        return PORTAL_VENDOR_RUIJIE;
    }
    if (url && (portal_ci_contains(url, "srun") || portal_ci_contains(url, "/cgi-bin/rad_user_info")
                || portal_ci_contains(url, "get_challenge"))) {
        return PORTAL_VENDOR_SRUN;
    }
    if (url && (portal_ci_contains(url, "drcom") || portal_ci_contains(url, "/0.htm")
                || portal_ci_contains(url, "a70.htm"))) {
        return PORTAL_VENDOR_DRcom;
    }
    if (url && (portal_ci_contains(url, "sangfor") || portal_ci_contains(url, "/ac_portal/"))) {
        return PORTAL_VENDOR_SANGFOR;
    }
    if (html) {
        if (portal_ci_contains(html, "eportal") || portal_ci_contains(html, "ruijie")
            || portal_ci_contains(html, "interface.do")) {
            return PORTAL_VENDOR_RUIJIE;
        }
        if (portal_ci_contains(html, "srun") || portal_ci_contains(html, "get_challenge")) {
            return PORTAL_VENDOR_SRUN;
        }
        if (portal_ci_contains(html, "dr.com") || portal_ci_contains(html, "DDDDD")) {
            return PORTAL_VENDOR_DRcom;
        }
        if (portal_ci_contains(html, "sangfor")) return PORTAL_VENDOR_SANGFOR;
        if (portal_ci_contains(html, "agile controller") || portal_ci_contains(html, "huawei")) {
            return PORTAL_VENDOR_HUAWEI;
        }
    }
    return PORTAL_VENDOR_UNKNOWN;
}

/* ---------- generic HTML form ---------- */

#define PORTAL_FORM_FIELDS_MAX 24
#define PORTAL_FIELD_NAME_MAX 63
#define PORTAL_FIELD_VALUE_MAX 255

typedef struct {
    char name[PORTAL_FIELD_NAME_MAX + 1];
    char type[16];
    char value[PORTAL_FIELD_VALUE_MAX + 1];
} portal_field_t;

typedef struct {
    char action[PORTAL_URL_MAX];  /* resolved absolute URL ("" = page URL) */
    bool is_post;
    portal_field_t fields[PORTAL_FORM_FIELDS_MAX];
    int field_count;
    int user_field;               /* index into fields, -1 if none found */
    int pass_field;
} portal_form_t;

/* Extract attribute `attr` from a tag's attribute text (between the tag
 * name and '>'). Handles double/single/unquoted values. */
static inline bool portal_attr(const char *attrs, size_t attrs_len,
                               const char *attr, char *out, size_t cap)
{
    size_t alen = strlen(attr);
    const char *p = attrs, *end = attrs + attrs_len;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == '/')) p++;
        if (p >= end) break;
        const char *name = p;
        while (p < end && *p != '=' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        size_t nlen = (size_t)(p - name);
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        const char *val = "";
        size_t vlen = 0;
        if (p < end && *p == '=') {
            p++;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
            if (p < end && (*p == '"' || *p == '\'')) {
                char quote = *p++;
                val = p;
                while (p < end && *p != quote) p++;
                vlen = (size_t)(p - val);
                if (p < end) p++;
            } else {
                val = p;
                while (p < end && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
                vlen = (size_t)(p - val);
            }
        }
        if (nlen == alen && portal_ci_starts(name, attr)
            && (name[alen] == '=' || name[alen] == ' ' || name[alen] == '\t'
                || name[alen] == '\r' || name[alen] == '\n' || name + alen >= end)) {
            /* portal_ci_starts reads past nlen only into the tag text,
             * which is fine: the byte after the name was checked above
             * via the same buffer. */
            portal_copy(out, cap, val, vlen);
            return true;
        }
    }
    return false;
}

static inline int portal_field_is_user(const char *name, const char *type)
{
    if (portal_ci_contains(name, "pass") || portal_ci_contains(name, "pwd")) return 0;
    if (portal_ci_contains(name, "user") || portal_ci_contains(name, "account")
        || portal_ci_contains(name, "login") || portal_ci_contains(name, "name")
        || portal_ci_contains(name, "DDDDD") || portal_ci_contains(name, "uid")
        || portal_ci_contains(name, "mobile") || portal_ci_contains(name, "phone")) {
        return 1;
    }
    (void)type;
    return 0;
}

static inline int portal_field_is_pass(const char *name, const char *type)
{
    if (type && portal_ci_starts(type, "password")) return 1;
    return portal_ci_contains(name, "pass") || portal_ci_contains(name, "pwd")
        || portal_ci_contains(name, "upass");
}

/* Parse the first login-looking form in html (the first form containing a
 * password field; falls back to the first form). page_url resolves the
 * action. Returns false if no form at all. */
static inline bool portal_parse_form(const char *html, const char *page_url,
                                     portal_form_t *out)
{
    memset(out, 0, sizeof(*out));
    out->user_field = -1;
    out->pass_field = -1;
    const char *p = html;
    bool have_fallback = false;
    portal_form_t fallback;
    memset(&fallback, 0, sizeof(fallback));
    fallback.user_field = fallback.pass_field = -1;

    while ((p = strchr(p, '<')) != NULL) {
        if (!portal_ci_starts(p + 1, "form")
            || (p[5] != ' ' && p[5] != '\t' && p[5] != '>' && p[5] != '\r' && p[5] != '\n')) {
            p++;
            continue;
        }
        const char *tag_end = strchr(p, '>');
        if (!tag_end) break;
        portal_form_t form;
        memset(&form, 0, sizeof(form));
        form.user_field = form.pass_field = -1;
        char action[PORTAL_URL_MAX];
        action[0] = 0;
        portal_attr(p + 5, (size_t)(tag_end - (p + 5)), "action", action, sizeof(action));
        if (action[0]) {
            if (!portal_url_resolve(page_url, action, form.action, sizeof(form.action))) {
                portal_copy(form.action, sizeof(form.action), action, strlen(action));
            }
        } else {
            portal_copy(form.action, sizeof(form.action), page_url, strlen(page_url));
        }
        char method[16] = "";
        portal_attr(p + 5, (size_t)(tag_end - (p + 5)), "method", method, sizeof(method));
        form.is_post = portal_ci_starts(method, "post");

        /* inputs until </form> */
        const char *q = tag_end + 1;
        while ((q = strchr(q, '<')) != NULL) {
            if (portal_ci_starts(q + 1, "/form")) break;
            if (portal_ci_starts(q + 1, "form")
                && (q[5] == ' ' || q[5] == '\t' || q[5] == '>')) break;
            if (!portal_ci_starts(q + 1, "input")
                || (q[6] != ' ' && q[6] != '\t' && q[6] != '>' && q[6] != '/'
                    && q[6] != '\r' && q[6] != '\n')) {
                q++;
                continue;
            }
            const char *ie = strchr(q, '>');
            if (!ie) break;
            if (form.field_count < PORTAL_FORM_FIELDS_MAX) {
                portal_field_t *f = &form.fields[form.field_count];
                memset(f, 0, sizeof(*f));
                portal_attr(q + 6, (size_t)(ie - (q + 6)), "name", f->name, sizeof(f->name));
                portal_attr(q + 6, (size_t)(ie - (q + 6)), "type", f->type, sizeof(f->type));
                portal_attr(q + 6, (size_t)(ie - (q + 6)), "value", f->value, sizeof(f->value));
                if (f->name[0]) {
                    int idx = form.field_count++;
                    if (form.pass_field < 0 && portal_field_is_pass(f->name, f->type)) {
                        form.pass_field = idx;
                    } else if (form.user_field < 0 && portal_field_is_user(f->name, f->type)
                               && !portal_ci_starts(f->type, "hidden")
                               && !portal_ci_starts(f->type, "submit")
                               && !portal_ci_starts(f->type, "button")
                               && !portal_ci_starts(f->type, "checkbox")
                               && !portal_ci_starts(f->type, "radio")) {
                        form.user_field = idx;
                    }
                }
            }
            q = ie + 1;
        }
        if (form.pass_field >= 0) {
            *out = form;
            return true;
        }
        if (!have_fallback && form.field_count > 0) {
            fallback = form;
            have_fallback = true;
        }
        p = tag_end + 1;
    }
    if (have_fallback) {
        *out = fallback;
        return true;
    }
    return false;
}

/* Build the submission body: every named field, user/pass fields replaced
 * with the credentials, submit/button/image fields skipped, checkboxes
 * and radios only when they carry a value already (kept simple: included
 * as-is, portals rarely gate on them). */
static inline bool portal_form_body(const portal_form_t *form,
                                    const char *user, const char *pass,
                                    char *body, size_t cap)
{
    body[0] = 0;
    for (int i = 0; i < form->field_count; i++) {
        const portal_field_t *f = &form->fields[i];
        if (portal_ci_starts(f->type, "submit") || portal_ci_starts(f->type, "button")
            || portal_ci_starts(f->type, "image") || portal_ci_starts(f->type, "reset")
            || portal_ci_starts(f->type, "file")) {
            continue;
        }
        const char *value = f->value;
        if (i == form->user_field) value = user;
        if (i == form->pass_field) value = pass;
        if (!portal_body_add(body, cap, f->name, value)) return false;
    }
    return true;
}

/* ---------- Ruijie ePortal (plaintext) ---------- */

/* Login endpoint for a Ruijie portal page URL: same scheme/host/port,
 * /eportal/InterFace.do?method=login */
static inline bool portal_ruijie_login_url(const char *page_url, char *out, size_t cap)
{
    portal_url_t u;
    if (!portal_url_parse(page_url, &u)) return false;
    const char *path = "/eportal/InterFace.do?method=login";
    portal_copy(u.path, sizeof(u.path), path, strlen(path));
    return portal_url_build(&u, out, cap);
}

/* Body: userId/password/service/queryString/passwordEncrypt=false where
 * queryString is the login page's own query string, URL-encoded once
 * here (portal_body_add encodes it; ePortal expects it double-encoded
 * relative to the original redirect parameters, which is exactly this:
 * the raw query from the URL, encoded as one form value). */
static inline bool portal_ruijie_body(const char *page_url,
                                      const char *user, const char *pass,
                                      char *body, size_t cap)
{
    body[0] = 0;
    return portal_body_add(body, cap, "userId", user)
        && portal_body_add(body, cap, "password", pass)
        && portal_body_add(body, cap, "service", "")
        && portal_body_add(body, cap, "queryString", portal_url_query(page_url))
        && portal_body_add(body, cap, "passwordEncrypt", "false");
}

/* ---------- login result classification ---------- */

typedef enum {
    PORTAL_LOGIN_OK,          /* gateway says authenticated */
    PORTAL_LOGIN_AUTH_FAIL,   /* credentials rejected: STOP, never auto-retry */
    PORTAL_LOGIN_UNKNOWN,     /* inconclusive; caller re-probes to decide */
} portal_login_result_t;

/* Classify a login response. Ruijie answers JSON-ish
 * {"result":"success"} / {"result":"fail","message":"..."}; generic
 * portals show a success page or bounce back to the login form.
 * status/location: a redirect away from the login page counts as OK
 * only via the caller's re-probe, so here it stays UNKNOWN unless the
 * body says otherwise. */
static inline portal_login_result_t portal_classify_login(int status,
                                                          const char *body)
{
    if (!body) body = "";
    if (portal_ci_contains(body, "\"result\":\"success\"")
        || portal_ci_contains(body, "\"result\": \"success\"")
        || portal_ci_contains(body, "认证成功") || portal_ci_contains(body, "登录成功")
        || portal_ci_contains(body, "login success") || portal_ci_contains(body, "auth success")) {
        return PORTAL_LOGIN_OK;
    }
    if (portal_ci_contains(body, "\"result\":\"fail\"")
        || portal_ci_contains(body, "\"result\": \"fail\"")
        || portal_ci_contains(body, "密码错误") || portal_ci_contains(body, "用户名或密码")
        || portal_ci_contains(body, "账号或密码") || portal_ci_contains(body, "认证失败")
        || portal_ci_contains(body, "登录失败") || portal_ci_contains(body, "用户不存在")
        || portal_ci_contains(body, "invalid password") || portal_ci_contains(body, "wrong password")
        || portal_ci_contains(body, "authentication failed") || portal_ci_contains(body, "login failed")) {
        return PORTAL_LOGIN_AUTH_FAIL;
    }
    if (status == 401 || status == 403) return PORTAL_LOGIN_AUTH_FAIL;
    return PORTAL_LOGIN_UNKNOWN;
}

/* Does this page demand something automation cannot do? Returns a short
 * reason or NULL. (Captcha images are the common one.) */
static inline const char *portal_blocker(const char *html)
{
    if (!html) return NULL;
    if (portal_ci_contains(html, "验证码") && portal_ci_contains(html, "captcha")) {
        return "captcha";
    }
    if (portal_ci_contains(html, "短信验证码") || portal_ci_contains(html, "sms code")) {
        return "sms code";
    }
    if (portal_ci_contains(html, "微信扫码") || portal_ci_contains(html, "扫码登录")) {
        return "qr scan";
    }
    return NULL;
}

/* ---------- login endpoint candidates ----------
 *
 * Real-device lesson (v12): a customized Ruijie deployment served its
 * login page under /portal/customPage/login_custom_*.jsp and the
 * guessed /eportal/InterFace.do endpoint answered 404. The real
 * endpoint is named in the page's own JS, so extract candidate submit
 * URLs from the page (quoted strings, incl. '+' concatenation), score
 * them, and only then fall back to context variants. Attempts are
 * capped and only endpoint-wrong statuses (404/405/410/501) move on to
 * the next candidate; a credentials rejection stops everything. */

#define PORTAL_CANDIDATES_MAX 8
#define PORTAL_SUBMIT_ATTEMPTS_MAX 5

typedef struct {
    char url[PORTAL_URL_MAX];
    int score;
} portal_candidate_t;

/* Path+query of a URL for diagnostics (no scheme/host, no credentials
 * can hide in it beyond gateway params). */
static inline bool portal_url_path_only(const char *url, char *out, size_t cap)
{
    portal_url_t u;
    if (!portal_url_parse(url, &u)) return false;
    portal_copy(out, cap, u.path, strlen(u.path));
    return true;
}

/* Statuses that mean "this endpoint does not exist here", i.e. the
 * credentials were never judged and trying the next candidate cannot
 * lock the account. Anything else is treated as judged/ambiguous. */
static inline bool portal_status_endpoint_wrong(int status)
{
    return status == 404 || status == 405 || status == 410 || status == 501;
}

/* Score one quoted string from the page as a login endpoint, or -1 to
 * reject. ctx_ajax: the text just before the string mentions
 * ajax/post/fetch/url/action. */
static inline int portal_candidate_score(const char *s, bool ctx_ajax)
{
    if (!s[0] || strchr(s, ' ') || strchr(s, '<') || strchr(s, '>')) return -1;
    static const char *reject[] = {
        ".css", ".js", ".png", ".jpg", ".jpeg", ".gif", ".ico", ".svg",
        ".woff", ".map", "logout", "logoff", "pageinfo", "heartbeat",
        "getonlineuser", "custompage",
    };
    for (size_t i = 0; i < sizeof(reject) / sizeof(reject[0]); i++) {
        if (portal_ci_contains(s, reject[i])) return -1;
    }
    int score = 0;
    if (portal_ci_contains(s, "interface.do")) score += 60;
    if (portal_ci_contains(s, "method=login")) score += 30;
    if (portal_ci_contains(s, "login")) score += 25;
    if (portal_ci_contains(s, "auth")) score += 20;
    if (portal_ci_contains(s, ".do")) score += 10;
    if (portal_ci_contains(s, ".jsp")) score -= 10;
    if (s[0] == '/') score += 5;
    if (ctx_ajax) score += 15;
    if (score < 25) return -1;
    /* must look like a path/URL, not a bare word */
    if (!strchr(s, '/') && !portal_ci_contains(s, ".do")) return -1;
    return score;
}

static inline void portal_candidate_add(portal_candidate_t *out, int *count,
                                        int max, const char *url, int score)
{
    for (int i = 0; i < *count; i++) {
        if (!strcmp(out[i].url, url)) {
            if (score > out[i].score) out[i].score = score;
            return;
        }
    }
    if (*count >= max) {
        /* keep the highest scores: replace the lowest if beaten */
        int low = 0;
        for (int i = 1; i < *count; i++) {
            if (out[i].score < out[low].score) low = i;
        }
        if (score <= out[low].score) return;
        portal_copy(out[low].url, sizeof(out[low].url), url, strlen(url));
        out[low].score = score;
        return;
    }
    portal_copy(out[*count].url, sizeof(out[*count].url), url, strlen(url));
    out[*count].score = score;
    (*count)++;
}

static inline void portal_candidates_sort(portal_candidate_t *out, int count)
{
    for (int i = 1; i < count; i++) {
        portal_candidate_t tmp = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].score < tmp.score) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = tmp;
    }
}

/* Extract candidate login endpoints from page HTML/JS: every quoted
 * string (single/double/backtick, '+'-concatenated pieces joined) that
 * scores as an endpoint, resolved against page_url, deduplicated,
 * best first. Returns the count. */
static inline int portal_extract_candidates(const char *html, const char *page_url,
                                            portal_candidate_t *out, int max)
{
    int count = 0;
    if (!html || max <= 0) return 0;
    if (max > PORTAL_CANDIDATES_MAX) max = PORTAL_CANDIDATES_MAX;
    const char *p = html;
    while (*p) {
        char quote = *p;
        if (quote != '\'' && quote != '"' && quote != '`') { p++; continue; }
        /* ajax-ish context in the ~100 bytes before the string */
        bool ctx_ajax = false;
        {
            char ctx[128];
            const char *start = p - html > 100 ? p - 100 : html;
            portal_copy(ctx, sizeof(ctx), start, (size_t)(p - start));
            ctx_ajax = portal_ci_contains(ctx, "ajax") || portal_ci_contains(ctx, "post")
                || portal_ci_contains(ctx, "fetch") || portal_ci_contains(ctx, "url")
                || portal_ci_contains(ctx, "action");
        }
        char joined[512];
        size_t jlen = 0;
        joined[0] = 0;
        const char *q = p;
        bool ok = true;
        for (;;) {
            quote = *q++;
            const char *start = q;
            while (*q && *q != quote) {
                if (*q == '\\' && q[1]) q++;
                q++;
            }
            if (!*q) { ok = false; break; }
            size_t len = (size_t)(q - start);
            if (jlen + len >= sizeof(joined)) { ok = false; break; }
            memcpy(joined + jlen, start, len);
            jlen += len;
            joined[jlen] = 0;
            q++;  /* closing quote */
            const char *r = q;
            while (*r == ' ' || *r == '\t' || *r == '\r' || *r == '\n') r++;
            if (*r != '+') break;
            r++;
            while (*r == ' ' || *r == '\t' || *r == '\r' || *r == '\n') r++;
            if (*r != '\'' && *r != '"' && *r != '`') break;
            q = r;
        }
        p = q > p ? q : p + 1;
        if (!ok) continue;
        int score = portal_candidate_score(joined, ctx_ajax);
        if (score < 0) continue;
        char resolved[PORTAL_URL_MAX];
        if (!portal_url_resolve(page_url, joined, resolved, sizeof(resolved))) continue;
        portal_candidate_add(out, &count, max, resolved, score);
    }
    portal_candidates_sort(out, count);
    return count;
}

/* Fallback endpoint variants from the login page's own context: a page
 * under /portal/ most likely posts to /portal/InterFace.do. Kept few
 * on purpose; page-extracted candidates always outrank these. */
static inline int portal_fallback_candidates(const char *page_url,
                                             portal_candidate_t *out, int max)
{
    int count = 0;
    portal_url_t u;
    if (!portal_url_parse(page_url, &u) || max <= 0) return 0;
    char ctx[64] = "";
    const char *path = u.path;
    if (path[0] == '/' && path[1]) {
        const char *slash = strchr(path + 1, '/');
        size_t len = slash ? (size_t)(slash - (path + 1)) : strlen(path + 1);
        char *qm = strchr(path + 1, '?');
        if (qm && (size_t)(qm - (path + 1)) < len) len = (size_t)(qm - (path + 1));
        if (len < sizeof(ctx)) portal_copy(ctx, sizeof(ctx), path + 1, len);
    }
    char variant[PORTAL_URL_MAX];
    char resolved[PORTAL_URL_MAX];
    if (ctx[0] && strcmp(ctx, "eportal")) {
        snprintf(variant, sizeof(variant), "/%s/InterFace.do?method=login", ctx);
        if (portal_url_resolve(page_url, variant, resolved, sizeof(resolved))) {
            portal_candidate_add(out, &count, max, resolved, 12);
        }
    }
    if (portal_url_resolve(page_url, "/eportal/InterFace.do?method=login",
                           resolved, sizeof(resolved))) {
        portal_candidate_add(out, &count, max, resolved, 10);
    }
    if (ctx[0] && strcmp(ctx, "eportal")) {
        snprintf(variant, sizeof(variant), "/%s/eportal/InterFace.do?method=login", ctx);
        if (portal_url_resolve(page_url, variant, resolved, sizeof(resolved))) {
            portal_candidate_add(out, &count, max, resolved, 8);
        }
    }
    if (portal_url_resolve(page_url, "/InterFace.do?method=login",
                           resolved, sizeof(resolved))) {
        portal_candidate_add(out, &count, max, resolved, 6);
    }
    portal_candidates_sort(out, count);
    return count;
}

/* Short printable summary of a response body for diagnostics:
 * whitespace collapsed, secret (the password) redacted if it appears. */
static inline void portal_snippet(const char *body, const char *secret,
                                  char *out, size_t cap)
{
    size_t o = 0;
    bool last_space = true;
    if (!cap) return;
    for (const unsigned char *p = (const unsigned char *)(body ? body : "");
         *p && o + 1 < cap; p++) {
        unsigned char c = *p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!last_space && o + 1 < cap) out[o++] = ' ';
            last_space = true;
        } else if (c >= 0x20 && c != 0x7f) {
            out[o++] = (char)c;
            last_space = false;
        }
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = 0;
    if (secret && secret[0]) {
        size_t sl = strlen(secret);
        char *hit;
        while ((hit = strstr(out, secret)) != NULL) {
            memset(hit, '*', sl);
        }
    }
}

/* ---------- retry policy ---------- */

/* Auth failures stop auto-login until the user acts (credentials changed
 * or Login now pressed): enterprise portals lock accounts after repeated
 * bad passwords. Network failures back off exponentially with a cap and
 * a bounded number of consecutive attempts per episode. */
#define PORTAL_NET_FAIL_MAX 5
#define PORTAL_BACKOFF_BASE_S 30
#define PORTAL_BACKOFF_CAP_S 900

typedef struct {
    bool auth_blocked;
    int net_fails;
} portal_retry_t;

static inline void portal_retry_reset(portal_retry_t *r)
{
    r->auth_blocked = false;
    r->net_fails = 0;
}

/* Seconds to wait before the next automatic attempt, or -1 = do not
 * retry automatically. Call after each failed attempt. */
static inline int portal_retry_after_auth_fail(portal_retry_t *r)
{
    r->auth_blocked = true;
    return -1;
}

static inline int portal_retry_after_net_fail(portal_retry_t *r)
{
    r->net_fails++;
    if (r->net_fails > PORTAL_NET_FAIL_MAX) return -1;
    int wait = PORTAL_BACKOFF_BASE_S << (r->net_fails - 1);
    return wait > PORTAL_BACKOFF_CAP_S ? PORTAL_BACKOFF_CAP_S : wait;
}

static inline bool portal_retry_may_auto(const portal_retry_t *r)
{
    return !r->auth_blocked && r->net_fails <= PORTAL_NET_FAIL_MAX;
}

#ifdef __cplusplus
}
#endif
