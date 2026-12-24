/*
 * Mail central received (mail_src.h). Central encrypts each message to the mail key
 * the moment it arrives and keeps nothing else; the daemon fetches it, opens it and
 * says what became of it, and central deletes it.
 */

#include "ocd/harness.h"
#include "ocd/activity.h"
#include "ocd/mail_src.h"

#include <pthread.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/base64.h>

#include "ocd/mailkey.h"
#include "ocd/push.h"
#include "ocs/clock.h"
#include "ocw/central.h"
#include "ocx/hpke.h"
#include "oct/json.h"

#define IDS      256
#define RESP_MAX (OCD_MAIL_MAX / 3 * 4 + 65536)
#define AGAIN_MS 60000ull             /* after a failure */

typedef struct { char id[65]; uint64_t due_ms; } item;

struct ocd_mail_central {
    ocd_mail_in      *in;
    ocd_machine_http *http;
    char             *audience, *privkey, *key_path;
    ocd_mailkey       key;
    int               registered;
    uint64_t          key_due_ms;      /* when the key is next seen to */
    uint64_t          key_ino;         /* the key file as last read, which every write replaces: */
    int64_t           key_mtime_ns;    /* a change, `--rotate-mail-key`'s, is seen to at once */
    item              q[IDS];
    int               n;
    pthread_t         thread;
    pthread_mutex_t   mu;
    pthread_cond_t    cv;
    int               stop, woken, threaded;
};

size_t ocd_mail_central_aad(char *out, size_t cap, const char *id, const char *audience, const char *recipient, const char *dmarc) {
    int n = snprintf(out, cap, "%s|%s|%s|%s|%s", OCD_MAIL_CENTRAL_INFO, id, audience, recipient, dmarc);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

static int id_ok(const char *s) {
    size_t n = strlen(s);
    return n && n <= 64 && strspn(s, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") == n;
}

void ocd_mail_central_notice(void *ctx, const char *json, size_t len) {
    ocd_mail_central *c = ctx;
    oct_json d;
    char id[65];
    if (oct_json_parse(&d, json, len) != 0) return;
    int ok = oct_json_get_str(&d, 0, "id", id, sizeof id) == 0 && id_ok(id);
    oct_json_free(&d);
    if (!ok) return;
    pthread_mutex_lock(&c->mu);
    int have = 0;
    for (int i = 0; i < c->n; i++) have |= strcmp(c->q[i].id, id) == 0;
    /* One that does not fit is offered again: central keeps it until it is answered. */
    if (!have && c->n < IDS) {
        snprintf(c->q[c->n].id, sizeof c->q[0].id, "%s", id); c->q[c->n++].due_ms = 0;
        if (c->threaded && !c->woken) OCD_HARNESS_WORK_BEGIN();   /* until a step has looked (harness.h) */
        c->woken = 1; pthread_cond_signal(&c->cv);
    }
    pthread_mutex_unlock(&c->mu);
}

/* POST `body`: central's answer's status, or 0 for none. */
static int ask(ocd_mail_central *c, const char *path, const char *body, char *resp, size_t cap) {
    int status = 0;
    char none[256];
    return ocd_machine_http_post_read(c->http, path, c->audience, c->privkey, body, &status, resp ? resp : none, resp ? cap : sizeof none) == 0 ? status : 0;
}

/* The key file's inode and time: each write is a new file put in its place,
 * so the inode tells two writes apart within the clock's tick. */
static int key_file_changed(ocd_mail_central *c, int remember) {
    struct stat st;
    uint64_t ino = 0;
    int64_t t = -1;
    if (stat(c->key_path, &st) == 0) { ino = (uint64_t)st.st_ino; t = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec; }
    int changed = ino != c->key_ino || t != c->key_mtime_ns;
    if (remember) { c->key_ino = ino; c->key_mtime_ns = t; }
    return changed;
}

/* The key read from its file, made there at first; one changed there since,
 * rotated by command, is registered afresh. 0, or -1. */
static int key_read(ocd_mail_central *c, uint64_t now, char *err, size_t cap) {
    ocd_mailkey f;
    if (ocd_mailkey_load(c->key_path, now, &f, err, cap) != 0) return -1;
    if (strcmp(f.id, c->key.id) != 0 || strcmp(f.old_id, c->key.old_id) != 0) c->registered = 0;
    c->key = f;
    ocx_e2e_wipe(&f, sizeof f);
    return 0;
}

/* The key made, registered, and changed as it ages: when it is next seen to. */
static uint64_t key_seen_to(ocd_mail_central *c, uint64_t now) {
    char err[200] = "", body[400], resp[2048], pk[64];
    size_t n = 0;
    if (key_read(c, now, err, sizeof err) != 0) { fprintf(stderr, "openchimed: inbound email: %s\n", err); return now + 3600000; }
    if (now > c->key.made_ms + OCD_MAILKEY_ROTATE_MS && !c->key.old_id[0]) {
        if (ocd_mailkey_rotate(c->key_path, now, &c->key, err, sizeof err) != 0) fprintf(stderr, "openchimed: inbound email: %s\n", err);
        else c->registered = 0;
    }
    if (mbedtls_base64_encode((unsigned char *)pk, sizeof pk, &n, c->key.pk, 32) != 0) return now + AGAIN_MS;
    snprintf(body, sizeof body, "{\"keyId\":\"%s\",\"publicKey\":\"%.*s\",\"previousKeyId\":%s%s%s}", c->key.id, (int)n, pk,
             c->key.old_id[0] ? "\"" : "null", c->key.old_id, c->key.old_id[0] ? "\"" : "");
    int s = ask(c, OCW_CENTRAL_MAIL_KEY, body, resp, sizeof resp);
    if (s < 200 || s > 299) { if (s) fprintf(stderr, "openchimed: central did not take the mail key (%d)\n", s); return now + (s >= 400 && s < 500 ? 3600000 : AGAIN_MS); }
    c->registered = 1;
    /* It says how many it still holds under the key before; with none, that key goes. */
    oct_json d;
    if (c->key.old_id[0] && oct_json_parse(&d, resp, strlen(resp)) == 0) {
        int t = oct_json_get(&d, 0, "previousQueued");
        if (t >= 0 && d.t[t].end - d.t[t].start == 1 && d.js[d.t[t].start] == '0') ocd_mailkey_forget_old(c->key_path, &c->key, err, sizeof err);
        oct_json_free(&d);
    }
    return now + 86400000;
}
static uint64_t key_step(ocd_mail_central *c, uint64_t now) {
    uint64_t next = key_seen_to(c, now);
    key_file_changed(c, 1);
    return next;
}

/* Base64 member `name`, decoded, heap. */
static uint8_t *bytes(const oct_json *d, const char *name, size_t *len) {
    int t = oct_json_get(d, 0, name);
    if (t < 0 || d->t[t].type != JSMN_STRING) return NULL;
    size_t n = (size_t)(d->t[t].end - d->t[t].start);
    uint8_t *b = malloc(n / 4 * 3 + 4);
    if (b && mbedtls_base64_decode(b, n / 4 * 3 + 4, len, (const unsigned char *)d->js + d->t[t].start, n) != 0) { free(b); return NULL; }
    return b;
}

/* Message `id` fetched, opened and posted: the status central is told, or 0 to try again. */
static int fetch(ocd_mail_central *c, const char *id) {
    char body[100], key_id[32] = "", rcpt[300] = "", dmarc[16] = "", aad[900], *resp = malloc(RESP_MAX);
    oct_json d;
    int status = 0;
    if (!resp) return 0;
    snprintf(body, sizeof body, "{\"id\":\"%s\"}", id);
    int s = ask(c, OCW_CENTRAL_MAIL_FETCH, body, resp, RESP_MAX);
    if (s == 404 || s == 410) { free(resp); return -1; }              /* gone: nothing to answer */
    if (s != 200 || oct_json_parse(&d, resp, strlen(resp)) != 0) { free(resp); return 0; }
    size_t enc_len = 0, ct_len = 0;
    uint8_t *enc = bytes(&d, "enc", &enc_len), *ct = bytes(&d, "ciphertext", &ct_len), *pt = NULL;
    oct_json_get_str(&d, 0, "keyId", key_id, sizeof key_id);
    oct_json_get_str(&d, 0, "recipient", rcpt, sizeof rcpt);
    oct_json_get_str(&d, 0, "dmarc", dmarc, sizeof dmarc);
    const uint8_t *sk = ocd_mailkey_find(&c->key, key_id);
    size_t al = ocd_mail_central_aad(aad, sizeof aad, id, c->audience, rcpt, dmarc);
    status = OCD_MAIL_NONE;
    if (enc && enc_len == 32 && ct && ct_len >= OCX_HPKE_TAG_LEN && sk && al && (pt = malloc(ct_len))) {
        if (ocx_hpke_open_base(enc, sk, (const uint8_t *)OCD_MAIL_CENTRAL_INFO, strlen(OCD_MAIL_CENTRAL_INFO), (const uint8_t *)aad, al, ct, ct_len, pt) == 0) {
            ocd_mail_trust t = { rcpt, strcmp(dmarc, "pass") == 0 };
            status = ocd_mail_in_take(c->in, (const char *)pt, ct_len - OCX_HPKE_TAG_LEN, &t);
        } else fprintf(stderr, "openchimed: an email from central did not open and was refused\n");
    } else fprintf(stderr, "openchimed: an email from central could not be read and was refused\n");
    free(pt); free(ct); free(enc);
    oct_json_free(&d);
    free(resp);
    return status == OCD_MAIL_BUSY ? OCD_MAIL_RETRY : status;
}

uint64_t ocd_mail_central_step(ocd_mail_central *c, uint64_t now) {
    uint64_t next;
    if (now >= c->key_due_ms || key_file_changed(c, 0)) c->key_due_ms = key_step(c, now);
    next = c->key_due_ms;
    for (int went = 1; went; ) {
        char id[65] = "";
        went = 0;
        pthread_mutex_lock(&c->mu);
        for (int i = 0; i < c->n && !id[0]; i++) if (c->q[i].due_ms <= now) snprintf(id, sizeof id, "%s", c->q[i].id);
        if (c->stop) id[0] = '\0';
        pthread_mutex_unlock(&c->mu);
        if (!id[0] || !c->key.id[0]) break;
        int s = fetch(c, id), told = s < 0;
        if (s > 0) {
            char body[120];
            snprintf(body, sizeof body, "{\"id\":\"%s\",\"status\":%d}", id, s);
            int a = ask(c, OCW_CENTRAL_MAIL_ACK, body, NULL, 0);
            told = s != OCD_MAIL_RETRY && a >= 200 && a < 500;
        }
        pthread_mutex_lock(&c->mu);
        for (int i = 0; i < c->n; i++) if (strcmp(c->q[i].id, id) == 0) {
            if (told) c->q[i] = c->q[--c->n]; else c->q[i].due_ms = now + AGAIN_MS;
            break;
        }
        pthread_mutex_unlock(&c->mu);
        went = 1;
    }
    /* The mail still to fetch is the activity's next wake (activity.h); the key is
     * seen to at each start, so it wakes nothing. */
    uint64_t fetch_due = 0;
    pthread_mutex_lock(&c->mu);
    for (int i = 0; i < c->n; i++) {
        if (c->q[i].due_ms < next) next = c->q[i].due_ms;
        if (!fetch_due || c->q[i].due_ms < fetch_due) fetch_due = c->q[i].due_ms ? c->q[i].due_ms : now;
    }
    pthread_mutex_unlock(&c->mu);
    ocd_activity_wake_at(OCD_WAKE_MAIL, fetch_due);
    return next;
}

static void *worker(void *arg) {
    ocd_mail_central *c = arg;
    int counted = 1;                         /* the start's step, by who started it (harness.h) */
    for (;;) {
        uint64_t wall = ocs_clock_wall_ms(), due = ocd_mail_central_step(c, wall);
        if (counted) OCD_HARNESS_WORK_END();
        uint64_t until = ocs_clock_mono_ms() + (due > wall ? due - wall : 0);
        pthread_mutex_lock(&c->mu);
        while (!c->stop && !c->woken && ocs_clock_mono_ms() < until) ocs_clock_wait_until(&c->cv, &c->mu, CLOCK_MONOTONIC, until);
        counted = c->woken;
        c->woken = 0;
        int stop = c->stop;
        pthread_mutex_unlock(&c->mu);
        if (stop) { if (counted) OCD_HARNESS_WORK_END(); return NULL; }
    }
}

ocd_mail_central *ocd_mail_central_new(ocd_mail_in *in, const char *enroll_url, const char *audience, const char *privkey_pem, const char *key_path) {
    ocd_mail_central *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&c->cv, &a);
    pthread_condattr_destroy(&a);
    pthread_mutex_init(&c->mu, NULL);
    c->in = in;
    c->http = ocd_machine_http_open(enroll_url);
    c->audience = strdup(audience);
    c->privkey = strdup(privkey_pem);
    c->key_path = strdup(key_path);
    if (!c->http || !c->audience || !c->privkey || !c->key_path) { ocd_mail_central_stop(c); return NULL; }
    return c;
}

ocd_mail_central *ocd_mail_central_start(ocd_mail_in *in, const char *enroll_url, const char *audience, const char *privkey_pem, const char *key_path) {
    ocd_mail_central *c = ocd_mail_central_new(in, enroll_url, audience, privkey_pem, key_path);
    if (!c) return NULL;
    OCD_HARNESS_WORK_BEGIN();                /* until its first step is done (harness.h) */
    if (pthread_create(&c->thread, NULL, worker, c) != 0) { OCD_HARNESS_WORK_END(); ocd_mail_central_stop(c); return NULL; }
    c->threaded = 1;
    return c;
}

void ocd_mail_central_stop(ocd_mail_central *c) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->stop = 1;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    if (c->threaded) {
        pthread_join(c->thread, NULL);
        if (c->woken) OCD_HARNESS_WORK_END();   /* a wake no step took */
    }
    ocd_machine_http_close(c->http);
    for (volatile char *z = c->privkey; z && *z; z++) *z = 0;
    ocx_e2e_wipe(&c->key, sizeof c->key);
    free(c->audience); free(c->privkey); free(c->key_path);
    pthread_mutex_destroy(&c->mu);
    pthread_cond_destroy(&c->cv);
    free(c);
}
