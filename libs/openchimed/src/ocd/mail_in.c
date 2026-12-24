/*
 * Mail into the workspace (mail_in.h).
 */

#include "ocd/mail_in.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <mbedtls/md.h>

#include "ocd/auth.h"
#include "ocd/config.h"
#include "ocd/mailaddr.h"
#include "ocd/mime.h"
#include "ocs/clock.h"

#define WAITING   64              /* messages held for the pipeline's own thread */
#define RATE      256

typedef struct later { struct later *next; char *raw, *to; size_t len; int proved; void (*done)(void *, uint64_t, int); void *ctx; uint64_t id; } later;
typedef struct wait { struct wait *next; uint64_t ticket; int status; pthread_cond_t cv; } wait;

struct ocd_mail_in {
    char           *db_path;
    ocd_blobstore  *blobs;
    ocd_mail_submit submit;
    void           *ctx;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    pthread_t       thread;
    int             threaded, stop, n_later;
    later          *head, *tail;
    wait           *waits;
    uint64_t        next_ticket;
    struct { uint64_t id; int n; } rate[RATE];
    uint64_t        rate_min;
    int             rate_all;
};

static void cond_mono(pthread_cond_t *cv) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(cv, &a);
    pthread_condattr_destroy(&a);
}

/* --- what the sender is --------------------------------------------------------------------- */

int ocd_mail_proved(const char *raw, size_t len, const char *authserv, const char *from) {
    char *v = authserv && authserv[0] ? ocd_mime_header(raw, len, "Authentication-Results", 0) : NULL;
    const char *dom = strrchr(from, '@');
    int ok = 0;
    if (v && dom) {
        size_t n = strlen(authserv), k = strspn(v, " ");
        const char *p = v + k;
        /* The first word names who checked: theirs alone is believed. */
        if (strncasecmp(p, authserv, n) == 0 && (p[n] == ';' || p[n] == ' ')) {
            char *save = NULL, buf[2000];
            snprintf(buf, sizeof buf, "%s", v + k + n);
            size_t o = 0;                                            /* comments out */
            int depth = 0;
            for (char *q = buf; *q; q++) { if (*q == '(') depth++; else if (*q == ')' && depth) depth--; else if (!depth) buf[o++] = *q; }
            buf[o] = '\0';
            for (char *s = strtok_r(buf, ";", &save); s; s = strtok_r(NULL, ";", &save)) {
                s += strspn(s, " ");
                if (strncasecmp(s, "dmarc=pass", 10) != 0 || (s[10] && s[10] != ' ')) continue;
                char *h = strcasestr(s, " header.from=");
                if (!h) continue;
                h += 13;
                size_t hn = strcspn(h, " ");
                ok = hn == strlen(dom + 1) && strncasecmp(h, dom + 1, hn) == 0;
                break;
            }
        }
    }
    free(v);
    return ok;
}

int ocd_mail_signed(const char *secret, const char *t, const char *sig, const char *body, size_t len, int64_t now_s) {
    uint8_t mac[32];
    char hex[65], *end = NULL;
    if (!secret || !secret[0] || !t || !sig) return 0;
    long long at = strtoll(t, &end, 10);
    if (end == t || *end || at < now_s - 300 || at > now_s + 300) return 0;
    if (strncmp(sig, "sha256=", 7) == 0) sig += 7;
    if (strlen(sig) != 64) return 0;
    mbedtls_md_context_t m;
    mbedtls_md_init(&m);
    int rc = mbedtls_md_setup(&m, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
    if (!rc) rc = mbedtls_md_hmac_starts(&m, (const unsigned char *)secret, strlen(secret));
    if (!rc) rc = mbedtls_md_hmac_update(&m, (const unsigned char *)t, strlen(t));
    if (!rc) rc = mbedtls_md_hmac_update(&m, (const unsigned char *)"\n", 1);
    if (!rc) rc = mbedtls_md_hmac_update(&m, (const unsigned char *)body, len);
    if (!rc) rc = mbedtls_md_hmac_finish(&m, mac);
    mbedtls_md_free(&m);
    if (rc) return 0;
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", mac[i]);
    unsigned char d = 0;
    for (int i = 0; i < 64; i++) d |= (unsigned char)(hex[i] ^ (sig[i] >= 'A' && sig[i] <= 'F' ? sig[i] + 32 : sig[i]));
    return d == 0;
}

/* --- the address ------------------------------------------------------------------------------- */

typedef struct { uint64_t id, user; int kind, policy; char *allow; uint8_t hash[32]; } target;

/* The address mail for `token` comes to, and whether `from` may: 1, or 0. */
static int allowed(sqlite3 *db, const char *token, const char *from, int proved, target *t) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    ocd_mailaddr_hash(token, t->hash);
    if (sqlite3_prepare_v2(db, "SELECT id, kind, policy, COALESCE(user_id,0), allow FROM mail_addresses "
                               "WHERE token_hash=?1 AND (retired_at_ms=0 OR retired_at_ms>?2);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, t->hash, 32, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)ocs_clock_wall_ms());
        if (sqlite3_step(st) == SQLITE_ROW) {
            t->id = (uint64_t)sqlite3_column_int64(st, 0);
            t->kind = sqlite3_column_int(st, 1);
            t->policy = sqlite3_column_int(st, 2);
            t->user = (uint64_t)sqlite3_column_int64(st, 3);
            const char *a = (const char *)sqlite3_column_text(st, 4);
            t->allow = strdup(a ? a : "");
            ok = t->allow != NULL;
        }
    }
    sqlite3_finalize(st);
    st = NULL;
    if (!ok || t->policy == OCD_MAIL_FROM_ANYONE) return ok;
    /* The rest name who may write: an address anybody can put on a letter is not
     * enough, so it must have been proved. */
    if (!proved) return 0;
    if (t->policy == OCD_MAIL_FROM_LIST) {
        char *save = NULL, *dup = strdup(t->allow);
        const char *dom = strrchr(from, '@');
        ok = 0;
        for (char *a = dup ? strtok_r(dup, ", \n", &save) : NULL; a; a = strtok_r(NULL, ", \n", &save))
            if (strcasecmp(a, from) == 0 || (a[0] == '@' && dom && strcasecmp(a, dom) == 0)) ok = 1;
        free(dup);
        return ok;
    }
    ok = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users u LEFT JOIN user_identities i ON i.user_id=u.id WHERE u.disabled=0 AND u.kind='human' "
                               "AND (?2=0 OR u.id=?2) AND (lower(u.email)=lower(?1) OR lower(i.email)=lower(?1)) LIMIT 1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, from, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, t->policy == OCD_MAIL_FROM_ME ? (sqlite3_int64)t->user : 0);
        ok = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return ok;
}

/* One more to `id` this minute: 1, or 0 over what it or the workspace may have. */
static int in_rate(ocd_mail_in *m, uint64_t id) {
    uint64_t min = ocs_clock_mono_ms() / 60000;
    int ok = 0;
    pthread_mutex_lock(&m->mu);
    if (min != m->rate_min) { memset(m->rate, 0, sizeof m->rate); m->rate_all = 0; m->rate_min = min; }
    size_t at = id % RATE;
    if (m->rate[at].id != id) { m->rate[at].id = id; m->rate[at].n = 0; }
    if (m->rate_all < OCD_MAIL_WS_PER_MIN && m->rate[at].n < OCD_MAIL_PER_MIN) { m->rate_all++; m->rate[at].n++; ok = 1; }
    pthread_mutex_unlock(&m->mu);
    return ok;
}

/* --- the post ------------------------------------------------------------------------------------ */

/* `s` cut to `max` characters, `cut` set when it was. */
static size_t chars(const char *s, size_t max, int *cut) {
    size_t i = 0, n = 0;
    while (s[i]) {
        if (((unsigned char)s[i] & 0xC0) != 0x80 && n++ == max) { *cut = 1; return i; }
        i++;
    }
    return i;
}

/* What is posted: the subject in bold over the text; a reply's text alone, without
 * what it quotes. Within what a message may be. */
static char *compose(const ocd_mail *mail, int reply, int left_out) {
    int cut = 0;
    if (reply) ocd_mail_unquote(mail->text);
    size_t tn = chars(mail->text, OCD_MAIL_TEXT_MAX, &cut), cap = strlen(mail->subject) + tn + 400;
    char *b = malloc(cap);
    if (!b) return NULL;
    size_t o = 0;
    b[0] = '\0';
    if (!reply && mail->subject[0]) {
        o += (size_t)snprintf(b + o, cap - o, "**");
        for (const char *p = mail->subject; *p; p++) if (*p != '*') b[o++] = *p;
        o += (size_t)snprintf(b + o, cap - o, "**%s", tn ? "\n" : "");
    }
    memcpy(b + o, mail->text, tn);
    o += tn;
    b[o] = '\0';
    char tail[200] = "";
    if (cut) snprintf(tail, sizeof tail, "\n_The rest of this email was cut._");
    if (left_out) snprintf(tail + strlen(tail), sizeof tail - strlen(tail), "\n_%d attachment%s left out._", left_out, left_out == 1 ? " was" : "s were");
    /* A message has a size: the text gives way, never the words that say so. */
    if (o + strlen(tail) > OCW_MAX_BODY_SIZE) {
        if (!cut) snprintf(tail + strlen(tail), sizeof tail - strlen(tail), "\n_The rest of this email was cut._");
        o = OCW_MAX_BODY_SIZE - strlen(tail);
        while (o && ((unsigned char)b[o] & 0xC0) == 0x80) o--;
        b[o] = '\0';
    }
    if (!o && !tail[0]) snprintf(b, cap, mail->n_files ? "" : "_An empty email._");
    else snprintf(b + o, cap - o, "%s", tail);
    return b;
}

/* Attachment `f` into the store under a key of its own: 0, or -1. */
static int store(ocd_mail_in *m, const ocd_mime_file *f, ocd_mail_file *out) {
    uint8_t rnd[16];
    char key[33];
    if (ocd_rand_bytes(rnd, sizeof rnd) != 0) return -1;
    for (int i = 0; i < 16; i++) snprintf(key + 2 * i, 3, "%02x", rnd[i]);
    ocd_blob_writer *w = ocd_blob_put_begin(m->blobs, key, f->len);
    if (!w) return -1;
    if (f->len && ocd_blob_put_chunk(w, f->data, f->len) < 0) { ocd_blob_put_abort(w); return -1; }
    if (ocd_blob_put_commit(w) < 0) return -1;
    out->key = strdup(key);
    out->name = strdup(f->name);
    out->mime = strdup(f->type);
    out->size = f->len;
    if (!out->key || !out->name || !out->mime || ocd_sha256(f->data, f->len, out->sha256) != 0) { ocd_blob_delete(m->blobs, key); return -1; }
    return 0;
}

/* `j` handed over, and what came of it. However long the content check and the
 * writer take, each post is answered (ocd_mail_in_done), so this waits for that
 * and nothing else but the pipeline's stop, when nobody is left to say: then it
 * may have been posted or not, and `*known` is 0. */
static int post(ocd_mail_in *m, ocd_job *j, int *known) {
    wait w = { .status = 0 };
    cond_mono(&w.cv);
    pthread_mutex_lock(&m->mu);
    w.ticket = j->mail_ticket = ++m->next_ticket;
    w.next = m->waits;
    m->waits = &w;
    pthread_mutex_unlock(&m->mu);
    m->submit(m->ctx, j);
    pthread_mutex_lock(&m->mu);
    while (!w.status && !m->stop) ocs_clock_wait_until(&w.cv, &m->mu, CLOCK_MONOTONIC, UINT64_MAX);
    for (wait **p = &m->waits; *p; p = &(*p)->next) if (*p == &w) { *p = w.next; break; }
    pthread_mutex_unlock(&m->mu);
    pthread_cond_destroy(&w.cv);
    *known = w.status != 0;
    return w.status ? w.status : OCD_MAIL_RETRY;
}

void ocd_mail_in_done(ocd_mail_in *m, uint64_t ticket, int status) {
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    for (wait *w = m->waits; w; w = w->next) if (w->ticket == ticket) { w->status = status; pthread_cond_signal(&w->cv); }
    pthread_mutex_unlock(&m->mu);
}

/* The token among those the message was sent to: the envelope's when it is known,
 * else the headers a mailbox's server leaves, the surest first. */
static int token_of(const char *raw, size_t len, const char *rcpt, char token[OCD_MAIL_TOKEN_LEN + 1]) {
    static const char *const H[] = { "X-Original-To", "Delivered-To", "Envelope-To", "To", "Cc" };
    if (rcpt && rcpt[0]) return ocd_mailaddr_find(rcpt, token);
    for (size_t h = 0; h < sizeof H / sizeof H[0]; h++)
        for (int n = 0; n < 5; n++) {
            char *v = ocd_mime_header(raw, len, H[h], n), a[256];
            if (!v) break;
            for (int i = 0; i < 100 && ocd_mime_address(v, i, a, sizeof a); i++) if (ocd_mailaddr_find(a, token)) { free(v); return 1; }
            free(v);
        }
    return 0;
}

int ocd_mail_in_take(ocd_mail_in *m, const char *raw, size_t len, const ocd_mail_trust *tr) {
    char token[OCD_MAIL_TOKEN_LEN + 1];
    target t = { .allow = NULL };
    ocd_mail mail;
    ocd_job *j = NULL;
    int status = OCD_MAIL_NONE;
    if (!raw || len > OCD_MAIL_MAX) return OCD_MAIL_OVER;
    if (!token_of(raw, len, tr->recipient, token)) return OCD_MAIL_NONE;
    int parsed = ocd_mime_parse(raw, len, OCD_MAIL_FILES, &mail);
    if (parsed == OCD_MIME_BAD) { ocd_mail_free(&mail); return OCD_MAIL_NONE; }
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(m->db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) { status = OCD_MAIL_RETRY; goto out; }
    sqlite3_busy_timeout(db, 5000);
    int proved = tr->proved >= 0 ? tr->proved : ocd_mail_proved(raw, len, ocd_config_get()->mail.authserv, mail.from);
    if (!mail.from[0] || !allowed(db, token, mail.from, proved, &t)) goto out;
    /* A program's mail is not somebody answering, and never starts a loop. */
    if (t.kind == OCD_MAIL_KIND_REPLY && mail.automatic) goto out;
    if (parsed == OCD_MIME_OVER) { status = OCD_MAIL_OVER; goto out; }
    if (!in_rate(m, t.id)) { status = OCD_MAIL_BUSY; goto out; }
    int reply = t.kind == OCD_MAIL_KIND_REPLY, keep = m->blobs != NULL;
    char *body = compose(&mail, reply, keep ? 0 : mail.n_files);
    status = OCD_MAIL_RETRY;
    j = ocd_job_new(OCD_JOB_MAIL_POST, 0);
    if (!body || !j || ocd_job_set_body(j, body, strlen(body)) != 0) { free(body); goto out; }
    free(body);
    memcpy(j->mail_hash, t.hash, sizeof j->mail_hash);
    snprintf(j->mail_from, sizeof j->mail_from, "%s", mail.from);
    snprintf(j->mail_name, sizeof j->mail_name, "%s", mail.from_name[0] ? mail.from_name : mail.from);
    if (keep && mail.n_files) {
        j->mail_files = calloc((size_t)mail.n_files, sizeof *j->mail_files);
        for (int i = 0; j->mail_files && i < mail.n_files; i++) { if (store(m, &mail.files[i], &j->mail_files[i]) != 0) break; j->n_mail_files = i + 1; }
        if (!j->mail_files || j->n_mail_files != mail.n_files) {
            for (int i = 0; i < j->n_mail_files; i++) ocd_blob_delete(m->blobs, j->mail_files[i].key);
            goto out;                                             /* no room, or the store is away: all of it later */
        }
    }
    /* The files go if the post does not land; the job goes with the post. */
    int n = j->n_mail_files, known = 0;
    char keys[OCD_MAIL_FILES][33];
    for (int i = 0; i < n; i++) snprintf(keys[i], sizeof keys[i], "%s", j->mail_files[i].key);
    status = post(m, j, &known);
    j = NULL;
    if (known && status != OCD_MAIL_TAKEN) for (int i = 0; i < n; i++) ocd_blob_delete(m->blobs, keys[i]);
out:
    if (j) ocd_job_free(j);
    sqlite3_close(db);
    free(t.allow);
    ocd_mail_free(&mail);
    return status;
}

/* --- for those who cannot wait ----------------------------------------------------------------------- */

static void later_free(later *l) { free(l->raw); free(l->to); free(l); }

static void *worker(void *arg) {
    ocd_mail_in *m = arg;
    pthread_mutex_lock(&m->mu);
    while (!m->stop) {
        later *l = m->head;
        if (!l) { ocs_clock_wait_until(&m->cv, &m->mu, CLOCK_MONOTONIC, UINT64_MAX); continue; }
        m->head = l->next;
        if (!m->head) m->tail = NULL;
        m->n_later--;
        pthread_mutex_unlock(&m->mu);
        ocd_mail_trust t = { l->to, l->proved };
        l->done(l->ctx, l->id, ocd_mail_in_take(m, l->raw, l->len, &t));
        later_free(l);
        pthread_mutex_lock(&m->mu);
    }
    pthread_mutex_unlock(&m->mu);
    return NULL;
}

int ocd_mail_in_later(ocd_mail_in *m, const char *raw, size_t len, const ocd_mail_trust *t, void (*done)(void *, uint64_t, int), void *ctx, uint64_t id) {
    later *l = calloc(1, sizeof *l);
    if (!l) return -1;
    l->raw = malloc(len + 1);
    l->to = strdup(t->recipient ? t->recipient : "");
    if (!l->raw || !l->to) { later_free(l); return -1; }
    memcpy(l->raw, raw, len);
    l->len = len; l->proved = t->proved; l->done = done; l->ctx = ctx; l->id = id;
    pthread_mutex_lock(&m->mu);
    int full = m->stop || m->n_later >= WAITING;
    if (!full && !m->threaded) full = !(m->threaded = pthread_create(&m->thread, NULL, worker, m) == 0);
    if (!full) {
        if (m->tail) m->tail->next = l; else m->head = l;
        m->tail = l;
        m->n_later++;
        pthread_cond_signal(&m->cv);
    }
    pthread_mutex_unlock(&m->mu);
    if (full) later_free(l);
    return full ? -1 : 0;
}

ocd_mail_in *ocd_mail_in_open(const char *db_path, ocd_blobstore *blobs, ocd_mail_submit submit, void *ctx) {
    ocd_mail_in *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->db_path = strdup(db_path);
    m->blobs = blobs; m->submit = submit; m->ctx = ctx;
    pthread_mutex_init(&m->mu, NULL);
    cond_mono(&m->cv);
    if (!m->db_path) { ocd_mail_in_close(m); return NULL; }
    return m;
}

void ocd_mail_in_stop(ocd_mail_in *m) {
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    m->stop = 1;
    pthread_cond_broadcast(&m->cv);
    for (wait *w = m->waits; w; w = w->next) pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&m->mu);
}

void ocd_mail_in_close(ocd_mail_in *m) {
    if (!m) return;
    ocd_mail_in_stop(m);
    if (m->threaded) pthread_join(m->thread, NULL);
    while (m->head) { later *l = m->head; m->head = l->next; later_free(l); }
    pthread_cond_destroy(&m->cv);
    pthread_mutex_destroy(&m->mu);
    free(m->db_path);
    free(m);
}
