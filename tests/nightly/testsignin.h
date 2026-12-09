/* How a test signs in: the way a person does (AUTH.md §8.10). The daemon takes
 * a password only on the pages it serves on its own TLS port; a sign-in there
 * ends in a short-lived token the client presents on
 * AUTH{oidc, "local", token, verifier}. These play the browser -- the form
 * POST over TLS, the 303 that carries the token -- and hand back what AUTH
 * needs. For a test whose subject is what comes after the sign-in, a shortcut
 * mints that token straight from the daemon's writer (oc_test_mint_signin).
 * (Named apart from libs/ocapp/src/oca/signin.h, which the suites also
 * include.)
 *
 * `pin` is the daemon's certificate fingerprint (OCN_TLS_FINGERPRINT_LEN bytes),
 * or NULL to connect without checking it: a test's own daemon on loopback. */
#ifndef OC_TEST_SIGNIN_H
#define OC_TEST_SIGNIN_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ocd/dbwriter.h"   /* the shortcut: ocd_dbwriter_seam_mint_token */

#define OC_TEST_TOKEN_CAP    4096
#define OC_TEST_VERIFIER_CAP 48

/* POST /signin for `user`. 0 with `token` and `verifier` set; -1 with `why`
 * (the HTTP status and, where the page said, its message). */
static inline int oc_test_signin(const char *host, int port, const uint8_t *pin,
                   const char *user, const char *pass,
                   char *token, size_t tcap, char *verifier, size_t vcap,
                   char *why, size_t wcap);

/* POST /signup with an invitation or the first-run setup token (`invite`, 64
 * hex characters): the account is made and signed in. As oc_test_signin. */
static inline int oc_test_signup(const char *host, int port, const uint8_t *pin,
                   const char *invite, const char *user, const char *pass,
                   char *token, size_t tcap, char *verifier, size_t vcap,
                   char *why, size_t wcap);

/* POST /account/password: `user`'s password from `current` to `next`. 0 when
 * the page reports data-oc-result="password-changed" (every session of the
 * account is then revoked, the page's rule); -1 with `why`. */
static inline int oc_test_change_password(const char *host, int port, const uint8_t *pin,
                            const char *user, const char *current, const char *next,
                            char *why, size_t wcap);

/* One request to the pages over TLS, as a browser sends it: the status (or -1),
 * with the whole response in `resp`. `origin` NULL sends no Origin header; a
 * form POST needs `https://<host header>`. For the suites' own page tests. */
static inline int oc_test_web_call(const char *host, int port, const uint8_t *pin,
                     const char *method, const char *path, const char *origin,
                     const char *ctype, const char *body, char *resp, size_t cap);

/* A fresh PKCE pair: the verifier (43 base64url characters) and the challenge
 * over it, which goes to the page as `nonce`. 0 or -1. */
static inline int oc_test_pkce(char verifier[OC_TEST_VERIFIER_CAP], char challenge[OC_TEST_VERIFIER_CAP]);

/* The shortcut past the page: the token a sign-in on it would end in for the
 * account `uid` of the daemon whose writer is `w`, and a fresh verifier it is
 * bound to -- minted by the writer's own issuer
 * (ocd_dbwriter_seam_mint_token), so there is no TLS, no page and no password
 * hash. Call it where the writer's work runs (an inline writer's caller). 0
 * with `token` and `verifier` set, or -1. */
static inline int oc_test_mint_signin(ocd_dbwriter *w, uint64_t uid, char *token, size_t tcap,
                                      char *verifier, size_t vcap);

/* ---- reading a page by its markers (ocd/webpages.h) -----------------------
 *
 * A page names its screen in data-oc-page, an outcome in data-oc-result and a
 * refusal's kind in data-oc-error. A test reads those, never the page's words,
 * which are for a person and may be reworded without anything breaking. */

/* Whether `resp` carries `attr`="`value`" (attr e.g. "data-oc-page"). */
static inline int oc_test_page_attr(const char *resp, const char *attr, const char *value) {
    char want[160];
    int n = snprintf(want, sizeof want, "%s=\"%s\"", attr, value);
    return resp && n > 0 && (size_t)n < sizeof want && strstr(resp, want) != NULL;
}
/* The page is this screen ("signin", "security-on", ...). */
static inline int oc_test_page_is(const char *resp, const char *screen) {
    return oc_test_page_attr(resp, "data-oc-page", screen);
}
/* The page reports this outcome ("password-changed", "approved", ...). */
static inline int oc_test_page_result(const char *resp, const char *result) {
    return oc_test_page_attr(resp, "data-oc-result", result);
}
/* The page refused for this reason ("pw-mismatch", "code-wrong", ...). */
static inline int oc_test_page_error(const char *resp, const char *code) {
    return oc_test_page_attr(resp, "data-oc-error", code);
}
/* The page refused for any reason. */
static inline int oc_test_page_any_error(const char *resp) {
    return resp && strstr(resp, "data-oc-error=\"") != NULL;
}
/* The refusal's code into `out` ("" when the page refused nothing). */
static inline const char *oc_test_page_error_code(const char *resp, char *out, size_t cap) {
    const char *m = resp ? strstr(resp, "data-oc-error=\"") : NULL;
    if (!m) { if (cap) out[0] = '\0'; return out; }
    m += strlen("data-oc-error=\"");
    snprintf(out, cap, "%.*s", (int)strcspn(m, "\""), m);
    return out;
}


/* ---- the implementation, inlined: a test folder holds no helper .c ---- */
#include "ocw/protocol.h"   /* OCW_ALPN_HTTP11 */
#include "ocn/tls.h"
#include "oct/url.h"        /* oct_query_get */
#include <mbedtls/sha256.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
/* A test's sign-in through the daemon's own pages (signin.h). */





/* --- PKCE ------------------------------------------------------------------- */

static inline void b64url(const uint8_t *in, size_t n, char *out) {
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        out[o++] = A[(v >> 18) & 63];
        out[o++] = A[(v >> 12) & 63];
        if (i + 1 < n) out[o++] = A[(v >> 6) & 63];
        if (i + 2 < n) out[o++] = A[v & 63];
    }
    out[o] = '\0';
}

static inline int oc_test_pkce(char verifier[OC_TEST_VERIFIER_CAP], char challenge[OC_TEST_VERIFIER_CAP]) {
    uint8_t raw[32], hash[32];
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return -1;
    size_t got = fread(raw, 1, sizeof raw, f);
    fclose(f);
    if (got != sizeof raw) return -1;
    b64url(raw, sizeof raw, verifier);
    /* The challenge is over the verifier AS SENT: its base64url text. */
    if (mbedtls_sha256((const unsigned char *)verifier, strlen(verifier), hash, 0) != 0) return -1;
    b64url(hash, sizeof hash, challenge);
    return 0;
}

static inline int oc_test_mint_signin(ocd_dbwriter *w, uint64_t uid, char *token, size_t tcap,
                                      char *verifier, size_t vcap) {
    char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP];
    if (vcap < sizeof ver || oc_test_pkce(ver, ch) != 0) return -1;
    char *tok = ocd_dbwriter_seam_mint_token(w, uid, ch);
    int ok = tok && strlen(tok) < tcap;
    if (ok) { memcpy(token, tok, strlen(tok) + 1); memcpy(verifier, ver, sizeof ver); }
    free(tok);
    return ok ? 0 : -1;
}

/* --- one HTTPS request --------------------------------------------------------- */

static inline int dial(const char *host, int port) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host && *host ? host : "127.0.0.1", &addr.sin_addr) != 1) return -1;
    /* The daemon is listening by now: its caller waited for it to say so. */
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) { close(fd); return -1; }
    int one = 1;   /* as a client's: a small write goes now, not after the last one's ACK */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

static inline int oc_test_web_call(const char *host, int port, const uint8_t *pin,
                     const char *method, const char *path, const char *origin,
                     const char *ctype, const char *body, char *resp, size_t cap) {
    resp[0] = '\0';
    int fd = dial(host, port);
    if (fd < 0) return -1;
    ocn_tls_client cli; ocn_tls_conn conn;
    int rc = -1;
    static const char *HTTP_ALPN[] = { OCW_ALPN_HTTP11, NULL };
    if (ocn_tls_client_init_ex(&cli, pin, HTTP_ALPN) != 0) { close(fd); return -1; }
    if (ocn_tls_conn_init(&conn, &cli.conf, fd) != 0) { ocn_tls_client_free(&cli); close(fd); return -1; }
    ocn_tls_status st;
    do st = ocn_tls_handshake(&conn); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
    if (st == OCN_TLS_OK) {
        char req[8192], ob[300] = "", cb[160] = "";
        if (origin) snprintf(ob, sizeof ob, "Origin: %s\r\n", origin);
        if (ctype) snprintf(cb, sizeof cb, "Content-Type: %s\r\n", ctype);
        size_t bl = body ? strlen(body) : 0;
        int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: web.test\r\n%s%sContent-Length: %zu\r\n"
                         "Connection: close\r\n\r\n%s", method, path, ob, cb, bl, body ? body : "");
        size_t sent = 0;
        int ok = n > 0 && (size_t)n < sizeof req;
        while (ok && sent < (size_t)n) {
            size_t w = 0;
            if (ocn_tls_write(&conn, req + sent, (size_t)n - sent, &w) != OCN_TLS_OK) ok = 0;
            sent += w;
        }
        /* The answer, to the daemon's close (Connection: close). */
        size_t total = 0;
        while (ok && total < cap - 1) {
            size_t r = 0;
            st = ocn_tls_read(&conn, (uint8_t *)resp + total, cap - 1 - total, &r);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (r == 0) break;
            total += r;
            if (st != OCN_TLS_OK) break;
        }
        resp[total] = '\0';
        if (ok && strncmp(resp, "HTTP/1.1 ", 9) == 0) rc = atoi(resp + 9);
    }
    ocn_tls_conn_free(&conn);
    ocn_tls_client_free(&cli);
    close(fd);
    return rc;
}

/* --- the forms ------------------------------------------------------------------ */

#define FORM   "application/x-www-form-urlencoded"
#define ORIGIN "https://web.test"
/* Nothing listens here: the token is read from the 303's Location. */
#define REDIRECT "http%3A%2F%2F127.0.0.1%3A5%2Fcb"

static inline void pct(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (; *in && o + 4 < cap; in++) {
        unsigned char ch = (unsigned char)*in;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~') out[o++] = (char)ch;
        else o += (size_t)snprintf(out + o, cap - o, "%%%02X", ch);
    }
    out[o] = '\0';
}

/* The page's refusal, for a diagnosis: its kind (data-oc-error), or the
 * status line where it gave none. */
static inline void page_said(const char *resp, char *why, size_t wcap) {
    char code[64];
    if (oc_test_page_error_code(resp, code, sizeof code)[0]) { snprintf(why, wcap, "%s", code); return; }
    snprintf(why, wcap, "%.*s", (int)strcspn(resp, "\r\n"), resp);
}

/* A sign-in or sign-up: the form, the 303, the token. */
static inline int page_token(const char *host, int port, const uint8_t *pin, const char *path, const char *body,
                      char *token, size_t tcap, char *why, size_t wcap) {
    static _Thread_local char resp[65536];
    int st = oc_test_web_call(host, port, pin, "POST", path, ORIGIN, FORM, body, resp, sizeof resp);
    if (st != 303) {
        char said[256] = "";
        if (st == 200) page_said(resp, said, sizeof said);
        if (snprintf(why, wcap, "%s: HTTP %d%s%s", path, st, said[0] ? ": " : "", said) < 0) why[0] = 0;
        return -1;
    }
    const char *l = strstr(resp, "\r\nLocation: ");
    const char *q = l ? strchr(l + 12, '?') : NULL;
    char query[OC_TEST_TOKEN_CAP + 64];
    if (!q) { snprintf(why, wcap, "%s: 303 with no token", path); return -1; }
    snprintf(query, sizeof query, "%.*s", (int)strcspn(q + 1, "\r\n"), q + 1);
    if (oct_query_get(query, "token", token, tcap) != 1) { snprintf(why, wcap, "%s: 303 with no token", path); return -1; }
    return 0;
}

static inline int oc_test_signin(const char *host, int port, const uint8_t *pin,
                   const char *user, const char *pass,
                   char *token, size_t tcap, char *verifier, size_t vcap,
                   char *why, size_t wcap) {
    char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP], u[256], p[1024], body[1600];
    if (vcap < sizeof ver || oc_test_pkce(ver, ch) != 0) { snprintf(why, wcap, "no verifier"); return -1; }
    pct(user, u, sizeof u); pct(pass, p, sizeof p);
    snprintf(body, sizeof body, "redirect_uri=%s&nonce=%s&username=%s&password=%s", REDIRECT, ch, u, p);
    if (page_token(host, port, pin, "/signin", body, token, tcap, why, wcap) != 0) return -1;
    memcpy(verifier, ver, sizeof ver);
    return 0;
}

static inline int oc_test_signup(const char *host, int port, const uint8_t *pin,
                   const char *invite, const char *user, const char *pass,
                   char *token, size_t tcap, char *verifier, size_t vcap,
                   char *why, size_t wcap) {
    char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP], u[256], p[1024], body[3000];
    if (vcap < sizeof ver || oc_test_pkce(ver, ch) != 0) { snprintf(why, wcap, "no verifier"); return -1; }
    pct(user, u, sizeof u); pct(pass, p, sizeof p);
    snprintf(body, sizeof body, "redirect_uri=%s&nonce=%s&invite=%s&username=%s&password=%s&confirm=%s",
             REDIRECT, ch, invite, u, p, p);
    if (page_token(host, port, pin, "/signup", body, token, tcap, why, wcap) != 0) return -1;
    memcpy(verifier, ver, sizeof ver);
    return 0;
}

static inline int oc_test_change_password(const char *host, int port, const uint8_t *pin,
                            const char *user, const char *current, const char *next,
                            char *why, size_t wcap) {
    static _Thread_local char resp[65536];
    char u[256], c[1024], n[1024], body[3400];
    pct(user, u, sizeof u); pct(current, c, sizeof c); pct(next, n, sizeof n);
    snprintf(body, sizeof body, "username=%s&current=%s&password=%s&confirm=%s", u, c, n, n);
    int st = oc_test_web_call(host, port, pin, "POST", "/account/password", ORIGIN, FORM, body, resp, sizeof resp);
    if (st == 200 && oc_test_page_result(resp, "password-changed")) return 0;
    char said[256] = "";
    if (st == 200) page_said(resp, said, sizeof said);
    if (snprintf(why, wcap, "/account/password: HTTP %d%s%s", st, said[0] ? ": " : "", said) < 0) why[0] = 0;
    return -1;
}

#endif /* OC_TEST_SIGNIN_H */
