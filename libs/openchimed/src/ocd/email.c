/*
 * The email the daemon sends (email.h): the outbox's worker, and the providers
 * that need no mail server of their own.
 */

#include "ocd/activity.h"
#include "ocd/email.h"

#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocd/harness.h"
#include "ocd/push.h"          /* ocd_machine_http: the signed requests to central */
#include "ocs/clock.h"
#include "ocw/central.h"

/* --- null ------------------------------------------------------------------------------ */

static uint64_t g_null;

ocd_email_outcome ocd_email_null_send(void *ctx, const ocd_email_msg *m, char *why, size_t cap) {
    (void)ctx; (void)m;
    if (cap) why[0] = '\0';
    __atomic_add_fetch(&g_null, 1, __ATOMIC_RELAXED);
    return OCD_EMAIL_SENT;
}
uint64_t ocd_email_null_count(void) { return __atomic_load_n(&g_null, __ATOMIC_RELAXED); }

/* --- openchime --------------------------------------------------------------------------- */

struct ocd_email_central { ocd_machine_http *http; char *audience, *privkey; };

ocd_email_central *ocd_email_central_open(const char *enroll_url, const char *audience, const char *privkey_pem) {
    if (!enroll_url || !*enroll_url || !audience || !privkey_pem) return NULL;
    ocd_email_central *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->http = ocd_machine_http_open(enroll_url);
    c->audience = strdup(audience);
    c->privkey = strdup(privkey_pem);
    if (c->http && c->audience && c->privkey) return c;
    ocd_email_central_close(c);
    return NULL;
}

void ocd_email_central_close(ocd_email_central *c) {
    if (!c) return;
    if (c->http) ocd_machine_http_close(c->http);
    free(c->audience);
    free(c->privkey);
    free(c);
}

/* What central's answer means (its EMAIL.md): taken, or a duplicate of one
 * taken; refused for good; or in trouble, to be asked again. */
ocd_email_outcome ocd_email_central_send(void *ctx, const ocd_email_msg *m, char *why, size_t cap) {
    ocd_email_central *c = ctx;
    int status = 0;
    const char *path = strcmp(m->kind, OCD_EMAIL_INVITE) == 0 ? OCW_CENTRAL_INVITE_NOTIFY : OCW_CENTRAL_MAIL_NOTIFY;
    ocd_email_buf b = { 0 };
    if (strcmp(m->kind, OCD_EMAIL_INVITE) == 0) {
        ocd_email_put(&b, "{\"inviteId\":\"");
        ocd_email_put(&b, m->id);
        ocd_email_put(&b, "\",\"email\":\"");
    } else {
        ocd_email_put(&b, "{\"kind\":\"");
        ocd_email_put(&b, m->kind);
        ocd_email_put(&b, "\",\"messageId\":\"");
        ocd_email_put(&b, m->id);
        ocd_email_put(&b, "\",\"workspaceId\":\"");
        ocd_email_put(&b, c->audience);
        ocd_email_put(&b, "\",\"recipient\":\"");
    }
    ocd_email_put(&b, m->recipient);                /* a plain mailbox (ocd_email_address_ok): nothing in it to escape */
    ocd_email_put(&b, "\",");
    ocd_email_put(&b, m->fields);
    ocd_email_put(&b, "}");
    int sent = !b.bad && ocd_machine_http_post(c->http, path, c->audience, c->privkey, b.p, &status) == 0;
    free(b.p);
    if (!sent) {
        snprintf(why, cap, "no answer from central");
        return OCD_EMAIL_RETRY;
    }
    if (status >= 200 && status < 300) { if (cap) why[0] = '\0'; return OCD_EMAIL_SENT; }
    const char *say = status == 403 ? "this workspace may not send it"
                    : status == 409 ? "the recipient has not agreed to it, or unsubscribed"
                    : status == 429 ? "a daily limit is reached" : NULL;
    if (say) snprintf(why, cap, "HTTP %d: %s", status, say);
    else     snprintf(why, cap, "HTTP %d", status);
    return status >= 500 ? OCD_EMAIL_RETRY : OCD_EMAIL_REFUSED;
}

/* --- the outbox's worker ------------------------------------------------------------------ */

uint64_t ocd_email_backoff(int attempts) {
    uint64_t ms = OCD_EMAIL_BACKOFF_MS;
    for (int i = 1; i < attempts && ms < OCD_EMAIL_BACKOFF_MAX_MS; i++) ms *= 2;
    return ms < OCD_EMAIL_BACKOFF_MAX_MS ? ms : OCD_EMAIL_BACKOFF_MAX_MS;
}

/* What this worker has answered of the rows it read, until the writer's record
 * of it can be read back: a row is not sent twice for being read too soon. */
#define DONE_KEPT 256

struct ocd_email {
    sqlite3            *db;
    ocd_dbwriter       *dbw;
    ocd_email_provider  mail, invites;
    int                 have_mail, have_invites;
    struct { int64_t row; int attempts; } done[DONE_KEPT];
    int                 n_done;

    pthread_t           thread;
    pthread_mutex_t     mu;
    pthread_cond_t      cv;
    int                 woken, stopping, threaded;
};

static int stopping(ocd_email *e) { return __atomic_load_n(&e->stopping, __ATOMIC_ACQUIRE); }

ocd_email *ocd_email_new(const char *db_path, ocd_dbwriter *dbw, const ocd_email_provider *mail,
                         const ocd_email_provider *invites) {
    ocd_email *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    if (sqlite3_open_v2(db_path, &e->db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        sqlite3_close(e->db);
        free(e);
        return NULL;
    }
    sqlite3_busy_timeout(e->db, 5000);
    e->dbw = dbw;
    if (mail) { e->mail = *mail; e->have_mail = 1; }
    if (invites) { e->invites = *invites; e->have_invites = 1; }
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&e->cv, &ca);
    pthread_condattr_destroy(&ca);
    pthread_mutex_init(&e->mu, NULL);
    return e;
}

static void tell(ocd_email *e, int64_t row, int attempts, int state, uint64_t due) {
    ocd_job *j = ocd_job_new(OCD_JOB_EMAIL_DONE, 0);
    if (!j) return;
    j->mail_row = (uint64_t)row;
    j->mail_attempts = attempts;
    j->mail_state = state;
    j->mail_due_ms = due;
    ocd_dbwriter_submit(e->dbw, j);
    if (e->n_done == DONE_KEPT) { memmove(&e->done[0], &e->done[1], (DONE_KEPT - 1) * sizeof e->done[0]); e->n_done--; }
    e->done[e->n_done].row = row;
    e->done[e->n_done++].attempts = attempts;
}

/* Has try `attempts` + 1 of `row` been made already, its record not yet read back? */
static int made(const ocd_email *e, int64_t row, int attempts) {
    for (int i = 0; i < e->n_done; i++) if (e->done[i].row == row && e->done[i].attempts > attempts) return 1;
    return 0;
}

uint64_t ocd_email_step(ocd_email *e, uint64_t now_ms) {
    if (!e) return UINT64_MAX;
    typedef struct { int64_t row; int attempts; uint64_t created; char *kind, *id, *to, *fields; } item;
    item it[32];
    uint64_t next = UINT64_MAX;
    for (;;) {
        int n = 0;
        sqlite3_stmt *st = NULL;
        /* Those this worker can send, the longest owed first. */
        if (sqlite3_prepare_v2(e->db, "SELECT id, attempts, created_at_ms, kind, message_id, recipient, fields, due_at_ms FROM email_outbox "
                                      "WHERE state=0 AND ((kind='" OCD_EMAIL_INVITE "' AND ?1) OR (kind<>'" OCD_EMAIL_INVITE "' AND ?2)) "
                                      "ORDER BY due_at_ms, id;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int(st, 1, e->have_invites);
            sqlite3_bind_int(st, 2, e->have_mail);
            next = UINT64_MAX;
            while (n < 32 && sqlite3_step(st) == SQLITE_ROW) {
                int64_t row = sqlite3_column_int64(st, 0);
                int attempts = sqlite3_column_int(st, 1);
                if (made(e, row, attempts)) continue;
                uint64_t due = (uint64_t)sqlite3_column_int64(st, 7);
                if (due > now_ms) { next = due; break; }
                item *i = &it[n++];
                i->row = row; i->attempts = attempts; i->created = (uint64_t)sqlite3_column_int64(st, 2);
                char **f[4] = { &i->kind, &i->id, &i->to, &i->fields };
                for (int k = 0; k < 4; k++) {
                    const char *t = (const char *)sqlite3_column_text(st, 3 + k);
                    *f[k] = strdup(t ? t : "");
                }
            }
        }
        sqlite3_finalize(st);
        if (!n) break;
        ocd_activity_begin(OCD_BUSY_OUTGOING);  /* mail due and being sent (activity.h) */
        for (int k = 0; k < n; k++) {
            item *i = &it[k];
            if (!stopping(e) && i->kind && i->id && i->to && i->fields) {
                ocd_email_msg m = { i->kind, i->id, i->to, i->fields };
                const ocd_email_provider *p = strcmp(i->kind, OCD_EMAIL_INVITE) == 0 ? &e->invites : &e->mail;
                char why[160] = "";
                int tries = i->attempts + 1;
                ocd_email_outcome o = p->send(p->ctx, &m, why, sizeof why);
                uint64_t due = now_ms + ocd_email_backoff(tries);
                /* The address stays out of the log: the message is about a person. */
                if (o == OCD_EMAIL_SENT) tell(e, i->row, tries, OCD_EMAIL_STATE_SENT, now_ms);
                else if (o == OCD_EMAIL_REFUSED) {
                    fprintf(stderr, "openchimed: %s email %s refused (%s)\n", i->kind, i->id, why);
                    tell(e, i->row, tries, OCD_EMAIL_STATE_REFUSED, now_ms);
                } else if (due > i->created + OCD_EMAIL_GIVE_UP_MS) {
                    fprintf(stderr, "openchimed: %s email %s not sent after %d tries (%s); given up\n", i->kind, i->id, tries, why);
                    tell(e, i->row, tries, OCD_EMAIL_STATE_LATE, now_ms);
                } else {
                    tell(e, i->row, tries, OCD_EMAIL_STATE_WAITING, due);
                    if (due < next) next = due;
                }
            }
            free(i->kind); free(i->id); free(i->to); free(i->fields);
        }
        ocd_activity_end(OCD_BUSY_OUTGOING);
        if (stopping(e) || n < 32) break;
    }
    return next;
}

static void *worker(void *arg) {
    ocd_email *e = arg;
    int counted = 1;                         /* the start's step, by who started it (harness.h) */
    while (!stopping(e)) {
        uint64_t wall = ocs_clock_wall_ms(), due = ocd_email_step(e, wall);
        if (counted) OCD_HARNESS_WORK_END();
        pthread_mutex_lock(&e->mu);
        uint64_t until = due == UINT64_MAX ? UINT64_MAX : ocs_clock_mono_ms() + (due > wall ? due - wall : 0);
        while (!e->woken && !stopping(e)) {
            if (until != UINT64_MAX && ocs_clock_mono_ms() >= until) break;
            ocs_clock_wait_until(&e->cv, &e->mu, CLOCK_MONOTONIC, until);
        }
        counted = e->woken;
        e->woken = 0;
        pthread_mutex_unlock(&e->mu);
    }
    if (counted) OCD_HARNESS_WORK_END();
    return NULL;
}

ocd_email *ocd_email_start(const char *db_path, ocd_dbwriter *dbw, const ocd_email_provider *mail,
                           const ocd_email_provider *invites) {
    ocd_email *e = ocd_email_new(db_path, dbw, mail, invites);
    if (!e) return NULL;
    OCD_HARNESS_WORK_BEGIN();                /* until its first step is done (harness.h) */
    if (pthread_create(&e->thread, NULL, worker, e) != 0) { OCD_HARNESS_WORK_END(); ocd_email_stop(e); return NULL; }
    e->threaded = 1;
    return e;
}

void ocd_email_wake(ocd_email *e) {
    if (!e) return;
    pthread_mutex_lock(&e->mu);
    if (e->threaded && !e->woken) OCD_HARNESS_WORK_BEGIN();   /* until a step has looked (harness.h) */
    e->woken = 1;
    pthread_cond_signal(&e->cv);
    pthread_mutex_unlock(&e->mu);
}

void ocd_email_stop(ocd_email *e) {
    if (!e) return;
    pthread_mutex_lock(&e->mu);
    __atomic_store_n(&e->stopping, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
    if (e->threaded) {
        pthread_join(e->thread, NULL);
        if (e->woken) OCD_HARNESS_WORK_END();   /* a wake no step took */
    }
    pthread_cond_destroy(&e->cv);
    pthread_mutex_destroy(&e->mu);
    sqlite3_close(e->db);
    free(e);
}

const char *ocd_email_boot_refusal(const ocd_config *cfg, int enrolled) {
    if (cfg->email.provider == OCD_EMAIL_OPENCHIME && !enrolled)
        return "OPENCHIME_EMAIL_PROVIDER=openchime needs an enrollment (OPENCHIME_ENROLL_URL); refusing to start without one";
    if (cfg->email.provider == OCD_EMAIL_SMTP && (!cfg->email.smtp_host[0] || !cfg->email.from[0] || strncmp(cfg->email.links, "https://", 8) != 0))
        return "OPENCHIME_EMAIL_PROVIDER=smtp needs OPENCHIME_SMTP_HOST, OPENCHIME_EMAIL_FROM and "
               "OPENCHIME_EMAIL_LINKS (https://...); refusing to start without them";
    return NULL;
}
