/*
 * The mail account's sign-in (mailauth.h).
 */

#include "ocd/mailauth.h"
#include "oct/json.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mbedtls/base64.h>
#include <mbedtls/gcm.h>

#include "ocd/auth.h"           /* ocd_rand_bytes */
#include "ocd/https_client.h"
#include "ocs/clock.h"
#include "oct/url.h"

#define JSMN_HEADER
#include "jsmn.h"

static const ocd_mailauth_provider PROVIDERS[] = {
    { "google", NULL, "https://accounts.google.com/o/oauth2/v2/auth", "https://oauth2.googleapis.com/token", "https://mail.google.com/" },
    { "microsoft", "https://login.microsoftonline.com/common/oauth2/v2.0/devicecode", NULL, "https://login.microsoftonline.com/common/oauth2/v2.0/token",
      "offline_access https://outlook.office.com/SMTP.Send https://outlook.office.com/IMAP.AccessAsUser.All" },
};

const ocd_mailauth_provider *ocd_mailauth_find(const char *name) {
    for (size_t i = 0; name && i < sizeof PROVIDERS / sizeof PROVIDERS[0]; i++) if (strcmp(PROVIDERS[i].name, name) == 0) return &PROVIDERS[i];
    return NULL;
}

static int post_net(void *ctx, const char *url, const char *form, char **body, char *err, size_t cap) {
    (void)ctx;
    ocd_https_resp r;
    if (ocd_https_request("POST", url, "application/x-www-form-urlencoded", form, strlen(form), "Accept: application/json\r\n", 20000, &r, err, cap) != 0) return -1;
    int status = r.status;
    *body = strdup(r.body ? r.body : "");
    ocd_https_resp_free(&r);
    return *body ? status : -1;
}

static void wipe(void *p, size_t n) { for (volatile unsigned char *z = p; n--; z++) *z = 0; }
static void wipe_free(char *s) { if (s) { wipe(s, strlen(s)); free(s); } }

/* name=value pairs, percent-encoded; NULL-ended. Heap. */
static char *form_of(const char *const *nv) {
    size_t cap = 1, n = 0;
    for (int i = 0; nv[i]; i++) cap += 3 * strlen(nv[i]) + 2;
    char *out = malloc(cap);
    if (!out) return NULL;
    for (int i = 0; nv[i]; i++) {
        if (i) out[n++] = i % 2 ? '=' : '&';
        for (const unsigned char *p = (const unsigned char *)nv[i]; *p; p++) {
            if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("-._~", *p)) out[n++] = (char)*p;
            else n += (size_t)snprintf(out + n, cap - n, "%%%02X", *p);
        }
    }
    out[n] = '\0';
    return out;
}

/* The answer's top-level member `name` as text, into `out`; 1 when it has one. */
static int member(const char *json, const char *name, char *out, size_t cap) {
    jsmntok_t t[128];
    jsmn_parser p;
    jsmn_init(&p);
    int n = jsmn_parse(&p, json, strlen(json), t, 128);
    out[0] = '\0';
    if (oct_json_well_formed(t, n) != 0 || t[0].type != JSMN_OBJECT) return 0;
    for (int i = 1; i + 1 < n; ) {
        int v = i + 1, end = t[v].end;
        if (strlen(name) == (size_t)(t[i].end - t[i].start) && memcmp(json + t[i].start, name, strlen(name)) == 0) {
            size_t k = 0;
            for (int c = t[v].start; c < t[v].end && k + 1 < cap; c++) {
                if (json[c] == '\\' && c + 1 < t[v].end) c++;         /* "\/" in an address */
                out[k++] = json[c];
            }
            out[k] = '\0';
            return k > 0 && (size_t)(t[v].end - t[v].start) < cap;
        }
        for (i = v + 1; i < n && t[i].start < end; i++) {}
    }
    return 0;
}

/* A refusal's own words, one line of them. */
static void why_of(const char *body, int status, char *err, size_t cap) {
    char e[80], d[160];
    if (member(body, "error_description", d, sizeof d) || member(body, "error", e, sizeof e)) snprintf(err, cap, "%s", d[0] ? d : e);
    else snprintf(err, cap, "HTTP %d", status);
    for (char *p = err; *p; p++) if ((unsigned char)*p < 0x20) { *p = '\0'; break; }
}

/* The refresh token in a 200's body: 1 and it in `*refresh`, else -1. */
static int refresh_of(const char *body, char **refresh, char *err, size_t cap) {
    char *tok = malloc(8192);
    int rc = -1;
    if (tok && member(body, "refresh_token", tok, 8192)) { *refresh = strdup(tok); rc = *refresh ? 1 : -1; }
    else snprintf(err, cap, "the answer has no refresh token");
    if (tok) wipe(tok, 8192);
    free(tok);
    return rc;
}

int ocd_mailauth_begin(const ocd_mailauth_provider *p, const char *client_id, ocd_mailauth_post post, void *ctx,
                       ocd_mailauth_grant *g, char *err, size_t cap) {
    const char *const nv[] = { "client_id", client_id, "scope", p->scope, NULL };
    char *form = form_of(nv), *body = NULL, n[16];
    memset(g, 0, sizeof *g);
    if (!form) { snprintf(err, cap, "out of memory"); return -1; }
    int status = (post ? post : post_net)(ctx, p->device_url, form, &body, err, cap);
    free(form);
    if (status < 0) return -1;
    int ok = status == 200 && member(body, "device_code", g->device_code, sizeof g->device_code) && member(body, "user_code", g->user_code, sizeof g->user_code) &&
             (member(body, "verification_uri", g->url, sizeof g->url) || member(body, "verification_url", g->url, sizeof g->url));
    if (!ok) why_of(body, status, err, cap);
    g->interval_s = member(body, "interval", n, sizeof n) ? atoi(n) : 5;
    g->expires_s = member(body, "expires_in", n, sizeof n) ? atoi(n) : 900;
    if (g->interval_s < 1) g->interval_s = 5;
    free(body);
    return ok ? 0 : -1;
}

int ocd_mailauth_poll(const ocd_mailauth_provider *p, const char *client_id, const char *client_secret, ocd_mailauth_post post, void *ctx,
                      ocd_mailauth_grant *g, char **refresh, char *err, size_t cap) {
    const char *const nv[] = { "grant_type", "urn:ietf:params:oauth:grant-type:device_code", "device_code", g->device_code, "client_id", client_id,
                               client_secret && client_secret[0] ? "client_secret" : NULL, client_secret, NULL };
    char *form = form_of(nv), *body = NULL, e[80];
    *refresh = NULL;
    if (!form) { snprintf(err, cap, "out of memory"); return -1; }
    int status = (post ? post : post_net)(ctx, p->token_url, form, &body, err, cap), rc = -1;
    wipe_free(form);
    if (status < 0) return 0;                                   /* no answer is not a no: asked again */
    if (status == 200) rc = refresh_of(body, refresh, err, cap);
    else if (member(body, "error", e, sizeof e) && strcmp(e, "authorization_pending") == 0) rc = 0;
    else if (strcmp(e, "slow_down") == 0) { g->interval_s += 5; rc = 0; }
    else why_of(body, status, err, cap);
    wipe_free(body);
    return rc;
}

/* Where the browser is sent back to: nothing need listen there, for the address
 * itself carries the answer. */
#define BACK "http://127.0.0.1:8085"

/* 32 bytes as base64url: 43 characters. */
static void b64url32(const uint8_t in[32], char out[48]) {
    unsigned char e[48];
    size_t n = 0, k = 0;
    mbedtls_base64_encode(e, sizeof e, &n, in, 32);
    for (size_t i = 0; i < n && e[i] != '='; i++) out[k++] = e[i] == '+' ? '-' : e[i] == '/' ? '_' : (char)e[i];
    out[k] = '\0';
}

int ocd_mailauth_ask_begin(const ocd_mailauth_provider *p, const char *client_id, ocd_mailauth_ask *a, char *err, size_t cap) {
    uint8_t raw[2][32], h[32];
    char challenge[48];
    memset(a, 0, sizeof *a);
    if (ocd_rand_bytes(raw[0], sizeof raw) != 0) { snprintf(err, cap, "no random bytes"); return -1; }
    b64url32(raw[0], a->verifier);
    b64url32(raw[1], a->state);
    ocd_sha256(a->verifier, strlen(a->verifier), h);
    b64url32(h, challenge);
    const char *const nv[] = { "response_type", "code", "client_id", client_id, "redirect_uri", BACK, "scope", p->scope, "state", a->state,
                               "code_challenge", challenge, "code_challenge_method", "S256", "access_type", "offline", "prompt", "consent", NULL };
    char *q = form_of(nv);
    int n = q ? snprintf(a->url, sizeof a->url, "%s?%s", p->auth_url, q) : -1;
    free(q);
    if (n < 0 || n >= (int)sizeof a->url) { snprintf(err, cap, "the client id is too long"); return -1; }
    return 0;
}

int ocd_mailauth_ask_answer(const ocd_mailauth_provider *p, const char *client_id, const char *client_secret, ocd_mailauth_post post, void *ctx,
                            const ocd_mailauth_ask *a, const char *pasted, char **refresh, char *err, size_t cap) {
    const char *q = strchr(pasted, '?');
    char code[1024] = "", state[64] = "", no[80] = "", line[2400];
    *refresh = NULL;
    snprintf(line, sizeof line, "%.*s", q ? (int)strcspn(q + 1, "# \r\n") : 0, q ? q + 1 : "");
    if (oct_query_get(line, "error", no, sizeof no) == 1 && no[0]) { snprintf(err, cap, "%s", no); return -1; }
    if (oct_query_get(line, "code", code, sizeof code) != 1 || !code[0] || oct_query_get(line, "state", state, sizeof state) != 1) {
        snprintf(err, cap, "that is not the address the browser ended at"); return -1;
    }
    if (strcmp(state, a->state) != 0) { snprintf(err, cap, "that address is another sign-in's"); return -1; }
    const char *const nv[] = { "grant_type", "authorization_code", "code", code, "redirect_uri", BACK, "code_verifier", a->verifier, "client_id", client_id,
                               client_secret && client_secret[0] ? "client_secret" : NULL, client_secret, NULL };
    char *form = form_of(nv), *body = NULL;
    if (!form) { snprintf(err, cap, "out of memory"); return -1; }
    int status = (post ? post : post_net)(ctx, p->token_url, form, &body, err, cap), rc = -1;
    wipe_free(form);
    if (status == 200) rc = refresh_of(body, refresh, err, cap);
    else if (status >= 0) why_of(body, status, err, cap);
    wipe_free(body);
    return rc;
}

/* --- kept --------------------------------------------------------------------------------------------- */

/* The file: "OCMA1", a 12-byte nonce, a 16-byte tag, the token sealed. */
#define HEAD 33

static int gcm(const uint8_t key[32], int seal, const char *aad, const uint8_t nonce[12], uint8_t tag[16], const uint8_t *in, uint8_t *out, size_t n) {
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    int rc = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (!rc) rc = seal ? mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, n, nonce, 12, (const unsigned char *)aad, strlen(aad), in, out, 16, tag)
                       : mbedtls_gcm_auth_decrypt(&g, n, nonce, 12, (const unsigned char *)aad, strlen(aad), tag, 16, in, out);
    mbedtls_gcm_free(&g);
    return rc ? -1 : 0;
}
static void bound_to(const char *provider, const char *client, char *out, size_t cap) { snprintf(out, cap, "openchime-mail-account|%s|%s", provider, client); }

int ocd_mailauth_save(const char *path, const uint8_t key[32], const char *provider, const char *client_id, const char *refresh, char *err, size_t cap) {
    size_t n = strlen(refresh);
    uint8_t *f = malloc(HEAD + n);
    char aad[400], tmp[1100];
    int rc = -1;
    if (!f) { snprintf(err, cap, "out of memory"); return -1; }
    bound_to(provider, client_id, aad, sizeof aad);
    memcpy(f, "OCMA1", 5);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    if (ocd_rand_bytes(f + 5, 12) == 0 && gcm(key, 1, aad, f + 5, f + 17, (const uint8_t *)refresh, f + HEAD, n) == 0) {
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            rc = write(fd, f, HEAD + n) == (ssize_t)(HEAD + n) && fsync(fd) == 0 ? 0 : -1;
            if (close(fd) != 0 || rc != 0 || rename(tmp, path) != 0) { unlink(tmp); rc = -1; }
        }
    }
    if (rc) snprintf(err, cap, "could not keep the sign-in in %s", path);
    free(f);
    return rc;
}

struct ocd_mailauth {
    const ocd_mailauth_provider *p;
    char            *path, *client, *secret, *refresh, *access;
    uint8_t          key[32];
    uint64_t         until_ms;                /* the access token is good until, monotonic */
    ocd_mailauth_post post;
    void            *ctx;
    pthread_mutex_t  mu;
};

ocd_mailauth *ocd_mailauth_open(const char *path, const uint8_t key[32], const char *provider, const char *client_id,
                                const char *client_secret, ocd_mailauth_post post, void *ctx, char *err, size_t cap) {
    const ocd_mailauth_provider *p = ocd_mailauth_find(provider);
    uint8_t f[HEAD + 8192];
    char aad[400];
    if (!p) { snprintf(err, cap, "no such mail provider"); return NULL; }
    int fd = open(path, O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, f, sizeof f) : -1;
    if (fd >= 0) close(fd);
    if (n <= HEAD || n == (ssize_t)sizeof f || memcmp(f, "OCMA1", 5) != 0) { snprintf(err, cap, "not signed in: run openchimed --mail-signin"); return NULL; }
    ocd_mailauth *a = calloc(1, sizeof *a);
    if (!a) { snprintf(err, cap, "out of memory"); return NULL; }
    pthread_mutex_init(&a->mu, NULL);
    a->p = p; a->post = post ? post : post_net; a->ctx = ctx;
    memcpy(a->key, key, 32);
    a->path = strdup(path); a->client = strdup(client_id); a->secret = strdup(client_secret ? client_secret : "");
    a->refresh = calloc(1, (size_t)n - HEAD + 1);
    bound_to(provider, client_id, aad, sizeof aad);
    if (!a->path || !a->client || !a->secret || !a->refresh) snprintf(err, cap, "out of memory");
    else if (gcm(key, 0, aad, f + 5, f + 17, f + HEAD, (uint8_t *)a->refresh, (size_t)n - HEAD) != 0)
        snprintf(err, cap, "the sign-in kept is another client's: run openchimed --mail-signin again");
    else return a;
    ocd_mailauth_close(a);
    return NULL;
}

int ocd_mailauth_token(void *ctx, char *out, size_t cap, char *err, size_t errcap) {
    ocd_mailauth *a = ctx;
    int rc = 0;
    pthread_mutex_lock(&a->mu);
    uint64_t now = ocs_clock_mono_ms();
    if (!a->access || now + 60000 >= a->until_ms) {
        const char *const nv[] = { "grant_type", "refresh_token", "refresh_token", a->refresh, "client_id", a->client,
                                   a->secret[0] ? "client_secret" : NULL, a->secret, NULL };
        char *form = form_of(nv), *body = NULL, n[16];
        char *tok = malloc(8192);
        int status = form && tok ? a->post(a->ctx, a->p->token_url, form, &body, err, errcap) : -1;
        wipe_free(form);
        rc = -1;
        if (status == 200 && member(body, "access_token", tok, 8192)) {
            wipe_free(a->access);
            a->access = strdup(tok);
            a->until_ms = now + (uint64_t)(member(body, "expires_in", n, sizeof n) ? atoi(n) : 3600) * 1000u;
            rc = a->access ? 0 : -1;
            /* A provider may change the refresh token as it answers: that one is the sign-in now. */
            if (member(body, "refresh_token", tok, 8192) && strcmp(tok, a->refresh) != 0) {
                char *nr = strdup(tok), why[160];
                if (nr) {
                    wipe_free(a->refresh);
                    a->refresh = nr;
                    if (ocd_mailauth_save(a->path, a->key, a->p->name, a->client, nr, why, sizeof why) != 0) fprintf(stderr, "openchimed: %s\n", why);
                }
            }
        } else if (status >= 0) why_of(body, status, err, errcap);
        if (tok) wipe(tok, 8192);
        free(tok);
        wipe_free(body);
    }
    if (!rc && strlen(a->access) >= cap) { snprintf(err, errcap, "the token is too long"); rc = -1; }
    if (!rc) snprintf(out, cap, "%s", a->access);
    pthread_mutex_unlock(&a->mu);
    return rc;
}

void ocd_mailauth_close(ocd_mailauth *a) {
    if (!a) return;
    pthread_mutex_destroy(&a->mu);
    wipe(a->key, sizeof a->key);
    free(a->path); free(a->client);
    wipe_free(a->secret); wipe_free(a->refresh); wipe_free(a->access);
    free(a);
}
