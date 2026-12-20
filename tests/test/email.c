/* The email the daemon sends (email.h, dbwriter.email.c, docs/details/EMAIL.md):
 * what makes a mention email, a digest and a new-device notice due and what
 * keeps each back; the outbox, its retries and its restart; central's contract
 * and each of its answers; and the smtp provider, against a mail server this
 * file plays. No thread and no network: the writer runs inline, the outbox's
 * worker is stepped, and the clock is held. */

#include "check.h"
#include "fakehttp.h"
#include "testenv.h"

#include "ocd/activity.h"
#include "ocd/auth.h"
#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "ocd/email.h"
#include "ocd/email.smtp.h"
#include "ocd/enroll.h"
#include "ocd/migrate.h"
#include "ocs/clock.h"
#include "ocw/protocol.h"

#include <mbedtls/base64.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T0   1767225600000ull      /* Thursday 1 January 2026, 00:00 UTC */
#define MIN  60000ull
#define DAY  86400000ull

static char g_dir[256], g_path[400];

/* --- the settings ------------------------------------------------------------------- */

static const char *const NAMES[] = { "OPENCHIME_EMAIL_PROVIDER", "OPENCHIME_EMAIL_MENTIONS", "OPENCHIME_EMAIL_DIGEST",
                                     "OPENCHIME_EMAIL_MENTION_DELAY_DEFAULT", "OPENCHIME_EMAIL_DIGEST_DAYS_DEFAULT",
                                     "OPENCHIME_EMAIL_DIGEST_TIME_DEFAULT", "OPENCHIME_INVITE_MAIL" };
static void settings(const char *const *nv) {
    char err[300] = "";
    for (size_t i = 0; i < sizeof NAMES / sizeof NAMES[0]; i++) unsetenv(NAMES[i]);
    for (; nv && nv[0]; nv += 2) setenv(nv[0], nv[1], 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    if (err[0]) printf("    %s\n", err);
    for (size_t i = 0; i < sizeof NAMES / sizeof NAMES[0]; i++) unsetenv(NAMES[i]);
}
#define SET(...) settings((const char *const[]){ __VA_ARGS__, NULL })

/* --- the workspace ---------------------------------------------------------------------- */

static int64_t sql(const char *q) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_open(g_path, &db) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 5000);
        ocd_migrate_functions(db);
        if (sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK) v = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : 0;
        else printf("    %s\n", sqlite3_errmsg(db));
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return v;
}
static int64_t sqlf(const char *fmt, long long a, long long b) {
    char q[700];
    snprintf(q, sizeof q, fmt, a, b);
    return sql(q);
}
static char *text_of(const char *q, char *out, size_t cap) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    out[0] = '\0';
    if (sqlite3_open(g_path, &db) == SQLITE_OK && sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        snprintf(out, cap, "%s", (const char *)sqlite3_column_text(st, 0));
    sqlite3_finalize(st);
    sqlite3_close(db);
    return out;
}

/* `j` done, and the answer of type `want` in `*r` when it is asked for; every
 * other answer let go. */
static int done(ocd_dbwriter *w, ocd_job *j, int want, ocd_dbres **r) {
    int got = 0;
    ocd_dbres *x;
    if (!j) return 0;
    ocd_dbwriter_submit(w, j);
    ocd_dbwriter_seam_run(w);
    while ((x = ocd_dbwriter_next_result(w))) {
        if (x->type == want && !got) {
            got = 1;
            if (r) { *r = x; continue; }
        }
        ocd_dbres_free(x);
    }
    return got;
}

typedef struct { ocd_dbwriter *w; uint64_t ana, bo, cy; } ws;

static int open_ws(ws *s) {
    memset(s, 0, sizeof *s);
    ocs_clock_set_wall(T0);
    snprintf(g_path, sizeof g_path, "%s/email.db", g_dir);
    const char *const END[3] = { "", "-wal", "-shm" };
    for (int i = 0; i < 3; i++) { char p[420]; snprintf(p, sizeof p, "%s%s", g_path, END[i]); remove(p); }
    s->w = ocd_dbwriter_seam_start_inline(g_path);
    if (!s->w) return -1;
    ocd_dbwriter_seam_set_pw_mem(s->w, 8);
    s->ana = ocd_dbwriter_register_local(s->w, "ana", "pw-of-ana-1", OCW_ROLE_OWNER, 8);
    s->bo = ocd_dbwriter_register_local(s->w, "bo", "pw-of-bo-11", OCW_ROLE_MEMBER, 8);
    s->cy = ocd_dbwriter_register_local(s->w, "cy", "pw-of-cy-11", OCW_ROLE_MEMBER, 8);
    sqlf("UPDATE users SET email=CASE id WHEN %lld THEN 'bo@example.com' WHEN %lld THEN 'cy@example.com' ELSE 'ana@example.com' END;",
         (long long)s->bo, (long long)s->cy);
    return s->ana && s->bo && s->cy ? 0 : -1;
}
static void close_ws(ws *s) { if (s->w) ocd_dbwriter_stop(s->w); s->w = NULL; }

static uint64_t say(ws *s, uint64_t by, uint64_t ch, const char *body) {
    static uint32_t n;
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 1);
    ocd_dbres *r = NULL;
    uint64_t id = 0;
    j->user_id = by; j->channel_id = ch;
    n++;
    memcpy(j->idem, &n, sizeof n);
    ocd_job_set_body(j, body, strlen(body));
    if (done(s->w, j, OCD_RES_SEND_OK, &r)) id = r->message_id;
    ocd_dbres_free(r);
    return id;
}
static uint64_t dm(ws *s, uint64_t a, uint64_t b) {
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, 1);
    j->user_id = a; j->target_user_id = b;
    done(s->w, j, -1, NULL);
    return (uint64_t)sql("SELECT MAX(id) FROM channels WHERE kind='dm';");
}
static void read_to(ws *s, uint64_t uid, uint64_t ch, uint64_t mid) {
    ocd_job *j = ocd_job_new(OCD_JOB_CLIENT_ACK, 1);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid;
    done(s->w, j, -1, NULL);
}
/* The tick, at `ms` after T0: how many were written into the outbox. */
static int tick(ws *s, uint64_t ms) {
    ocd_dbres *r = NULL;
    int n = -1;
    ocs_clock_set_wall(T0 + ms);
    if (done(s->w, ocd_job_new(OCD_JOB_EMAIL_DUE, 0), OCD_RES_EMAIL_OWED, &r)) n = (int)r->email_owed;
    ocd_dbres_free(r);
    return n;
}
static ocw_email_prefs prefs_of(ws *s, uint64_t uid) {
    ocw_email_prefs p = { 0 };
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 1);
    ocd_dbres *r = NULL;
    j->user_id = uid;
    if (done(s->w, j, OCD_RES_NOTIFY_PREFS, &r)) p = r->email_prefs;
    ocd_dbres_free(r);
    return p;
}
static int set_prefs(ws *s, uint64_t uid, ocw_email_prefs p) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_EMAIL_PREFS, 1);
    j->user_id = uid;
    j->email_prefs = p;
    return done(s->w, j, OCD_RES_EMAIL_PREFS, NULL);
}
#define OWED(kind, uid) sqlf("SELECT COUNT(*) FROM email_outbox WHERE kind='" kind "' AND user_id=%lld;", (long long)(uid), 0)

/* --- mentions and DMs (REQ-365) ------------------------------------------------------------ */

static void test_mentions(void) {
    ws s;
    char f[1200];
    SET("OPENCHIME_EMAIL_PROVIDER", "null");
    CHECK(open_ws(&s) == 0);
    /* Half an hour is the default: not a minute before it, and once. */
    CHECK(say(&s, s.ana, 1, "@bo the plan is ready") != 0);
    CHECK(tick(&s, 29 * MIN) == 0);
    CHECK(tick(&s, 30 * MIN) == 1 && OWED("mention", s.bo) == 1);
    text_of("SELECT fields FROM email_outbox WHERE kind='mention';", f, sizeof f);
    CHECK(strstr(f, "\"conversation\":{\"kind\":\"channel\",\"id\":\"1\",\"name\":\"general\"}") && strstr(f, "\"from\":[\"ana\"]") && strstr(f, "\"count\":1"));
    CHECK(!strstr(f, "plan"));                                   /* never what was written */
    CHECK(strcmp(text_of("SELECT recipient FROM email_outbox;", f, sizeof f), "bo@example.com") == 0);
    /* A second in the same conversation waits for the delay since the last email. */
    CHECK(say(&s, s.ana, 1, "@bo and the numbers") != 0);
    CHECK(tick(&s, 59 * MIN) == 0 && tick(&s, 60 * MIN) == 1);
    /* Another conversation's is its own: a DM, at the same time. */
    uint64_t d = dm(&s, s.ana, s.bo);
    uint64_t m = say(&s, s.ana, d, "are you there");
    CHECK(d && m && tick(&s, 90 * MIN) == 1);
    text_of("SELECT fields FROM email_outbox ORDER BY id DESC LIMIT 1;", f, sizeof f);
    CHECK(strstr(f, "\"kind\":\"dm\"") && strstr(f, "\"names\":[\"ana\"]") && !strstr(f, "there"));
    /* Read on any device: nothing. */
    m = say(&s, s.ana, d, "never mind");
    read_to(&s, s.bo, d, m);
    CHECK(tick(&s, 200 * MIN) == 0);
    /* An ordinary message is none of it. */
    CHECK(say(&s, s.ana, 1, "lunch?") != 0 && tick(&s, 300 * MIN) == 0);
    /* A muted conversation's is not sent. */
    sqlf("INSERT INTO notification_prefs(user_id, channel_id, level, muted) VALUES(%lld, 1, 1, 1);", (long long)s.cy, 0);
    CHECK(say(&s, s.ana, 1, "@cy look") != 0 && tick(&s, 400 * MIN) == 0 && OWED("mention", s.cy) == 0);
    sqlf("UPDATE notification_prefs SET muted=0 WHERE user_id=%lld;", (long long)s.cy, 0);
    CHECK(tick(&s, 401 * MIN) == 1 && OWED("mention", s.cy) == 1);
    /* Nor one from a person muted. */
    sqlf("INSERT INTO muted_users(user_id, muted_id, created_at_ms) VALUES(%lld, %lld, 0);", (long long)s.cy, (long long)s.ana);
    CHECK(say(&s, s.ana, 1, "@cy one more") != 0 && tick(&s, 460 * MIN) == 0 && OWED("mention", s.cy) == 1);
    sqlf("DELETE FROM muted_users WHERE user_id=%lld AND muted_id=%lld;", (long long)s.cy, (long long)s.ana);
    CHECK(tick(&s, 461 * MIN) == 1 && OWED("mention", s.cy) == 2);
    /* Nobody without an address. */
    sqlf("UPDATE users SET email='' WHERE id=%lld;", (long long)s.cy, 0);
    ocs_clock_set_wall(T0 + 500 * MIN);
    CHECK(say(&s, s.ana, 1, "@cy again") != 0 && tick(&s, 600 * MIN) == 0);
    close_ws(&s);
}

/* Each person's own, and the workspace's switches over them (REQ-367). */
static void test_settings(void) {
    ws s;
    SET("OPENCHIME_EMAIL_PROVIDER", "null", "OPENCHIME_EMAIL_MENTION_DELAY_DEFAULT", "60", "OPENCHIME_EMAIL_DIGEST_DAYS_DEFAULT", "mon,wed",
        "OPENCHIME_EMAIL_DIGEST_TIME_DEFAULT", "17:30");
    CHECK(open_ws(&s) == 0);
    ocw_email_prefs p = prefs_of(&s, s.bo);
    CHECK(p.levels == (OCW_EMAIL_PROVIDER | OCW_EMAIL_WS_MENTIONS | OCW_EMAIL_WS_DIGEST));
    CHECK(p.mentions && p.delay_min == 60 && !p.digest && p.digest_days == 0x0A && p.digest_min == 17 * 60 + 30 && p.new_signin);
    /* Chosen, then kept when the defaults change; another's follow them. */
    p.delay_min = 10;
    CHECK(set_prefs(&s, s.bo, p));
    ocw_email_prefs bad = p;
    bad.delay_min = 11;
    CHECK(!set_prefs(&s, s.bo, bad));
    bad = p; bad.digest_days = 0;
    CHECK(!set_prefs(&s, s.bo, bad));
    bad = p; bad.digest_min = 1440;
    CHECK(!set_prefs(&s, s.bo, bad));
    SET("OPENCHIME_EMAIL_PROVIDER", "null", "OPENCHIME_EMAIL_MENTION_DELAY_DEFAULT", "240");
    CHECK(prefs_of(&s, s.bo).delay_min == 10 && prefs_of(&s, s.cy).delay_min == 240);
    CHECK(say(&s, s.ana, 1, "@bo @cy hello") != 0);
    CHECK(tick(&s, 10 * MIN) == 1 && OWED("mention", s.bo) == 1 && tick(&s, 239 * MIN) == 0 && tick(&s, 240 * MIN) == 1 && OWED("mention", s.cy) == 1);
    /* Their own off. */
    p.mentions = 0;
    CHECK(set_prefs(&s, s.bo, p) && say(&s, s.ana, 1, "@bo hello again") != 0 && tick(&s, 300 * MIN) == 0);
    p.mentions = 1;
    CHECK(set_prefs(&s, s.bo, p) && tick(&s, 301 * MIN) == 1);
    /* The workspace's off, and no provider: nothing for anyone, and the client is told which. */
    ocs_clock_set_wall(T0 + 400 * MIN);
    CHECK(say(&s, s.ana, 1, "@bo once more") != 0);
    SET("OPENCHIME_EMAIL_PROVIDER", "null", "OPENCHIME_EMAIL_MENTIONS", "off", "OPENCHIME_EMAIL_DIGEST", "off");
    CHECK(tick(&s, 500 * MIN) == 0 && prefs_of(&s, s.bo).levels == OCW_EMAIL_PROVIDER);
    SET("OPENCHIME_EMAIL_PROVIDER", "none");
    CHECK(tick(&s, 501 * MIN) == 0 && prefs_of(&s, s.bo).levels == (OCW_EMAIL_WS_MENTIONS | OCW_EMAIL_WS_DIGEST));
    SET("OPENCHIME_EMAIL_PROVIDER", "null");
    CHECK(tick(&s, 502 * MIN) == 1);
    close_ws(&s);
}

/* --- the digest (REQ-366) ---------------------------------------------------------------------- */

static void test_digest(void) {
    ws s;
    char f[1600];
    SET("OPENCHIME_EMAIL_PROVIDER", "null", "OPENCHIME_EMAIL_MENTIONS", "off");
    CHECK(open_ws(&s) == 0);
    ocw_email_prefs p = prefs_of(&s, s.bo);
    CHECK(p.digest_days == 0x3E && p.digest_min == 8 * 60);
    p.digest = 1;
    CHECK(set_prefs(&s, s.bo, p));
    sqlf("UPDATE users SET tz_offset_min=-300 WHERE id=%lld;", (long long)s.bo, 0);          /* New York: 08:00 is 13:00 UTC */
    sqlf("INSERT INTO client_settings(user_id, client_type, key, value, updated_ms) VALUES(%lld, 'desktop', 'sidebar.s', '1', 1);", (long long)s.bo, 0);
    ocs_clock_set_wall(T0 + 60 * MIN);
    CHECK(say(&s, s.ana, 1, "@bo secret plans") != 0 && say(&s, s.ana, 1, "more of them") != 0);
    CHECK(tick(&s, 13 * 60 * MIN - MIN) == 0 && tick(&s, 13 * 60 * MIN) == 1 && OWED("digest", s.bo) == 1);
    text_of("SELECT fields FROM email_outbox WHERE kind='digest';", f, sizeof f);
    CHECK(strstr(f, "\"conversations\":[{\"conversation\":{\"kind\":\"channel\"") && strstr(f, "\"starred\":[{\"name\":\"general\",\"count\":2") && !strstr(f, "secret"));
    /* Once a day; the next covers only what came since, and an empty one is not sent. */
    CHECK(tick(&s, 14 * 60 * MIN) == 0);
    CHECK(tick(&s, DAY + 13 * 60 * MIN) == 0);
    /* Saturday and Sunday are none of their days; Monday has both. */
    ocs_clock_set_wall(T0 + 2 * DAY);
    CHECK(say(&s, s.ana, 1, "@bo weekend") != 0);
    CHECK(tick(&s, 2 * DAY + 20 * 60 * MIN) == 0 && tick(&s, 3 * DAY + 20 * 60 * MIN) == 0 && tick(&s, 4 * DAY + 13 * 60 * MIN) == 1);
    /* Nobody else turned it on. */
    CHECK(sql("SELECT COUNT(*) FROM email_outbox;") == 2);
    close_ws(&s);
}

/* --- a new device (REQ-408) ----------------------------------------------------------------------- */

/* Signed in on `device` by a session made as a sign-in makes one. */
static int sign_in(ws *s, uint64_t conn, const char *device) {
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, conn);
    ocd_dbres *r = NULL;
    char *tok = NULL;
    j->method = OCW_AUTH_LOCAL;
    j->web = OCD_WEB_SIGNIN;
    uint8_t b[256], h[32];
    ocw_wbuf w;
    ocw_wbuf_init(&w, b, sizeof b);
    ocw_encode_local_credential(&w, ocw_slice_str("bo"), ocw_slice_str("pw-of-bo-11"));
    ocd_job_set_token(j, b, w.len);
    static const char V[] = "test-verifier-test-verifier-test-verifier-0";
    unsigned char e[48];
    size_t n = 0, k = 0;
    ocd_sha256(V, strlen(V), h);
    mbedtls_base64_encode(e, sizeof e, &n, h, 32);
    for (size_t i = 0; i < n && e[i] != '='; i++) j->web_nonce[k++] = e[i] == '+' ? '-' : e[i] == '/' ? '_' : (char)e[i];
    if (done(s->w, j, OCD_RES_WEB_OK, &r) && r->body) tok = strndup((const char *)r->body, r->body_len);
    ocd_dbres_free(r);
    if (!tok) return 0;
    j = ocd_job_new(OCD_JOB_AUTH, conn);
    j->method = OCW_AUTH_OIDC;
    snprintf(j->auth_source, sizeof j->auth_source, "%s", OCW_SOURCE_ID_LOCAL);
    snprintf(j->source, sizeof j->source, "203.0.113.9");
    snprintf(j->device, sizeof j->device, "%s", device);
    ocd_job_set_token(j, (const uint8_t *)tok, strlen(tok));
    ocd_job_set_proof(j, (const uint8_t *)V, strlen(V));
    free(tok);
    return done(s->w, j, OCD_RES_AUTH_OK, NULL);
}

static void test_new_device(void) {
    ws s;
    char f[600];
    SET("OPENCHIME_EMAIL_PROVIDER", "null");
    CHECK(open_ws(&s) == 0);
    /* The account's first is its making; the second is news, once. */
    CHECK(sign_in(&s, 5, "Desktop app on Linux (den)") && OWED("new_signin", s.bo) == 0);
    CHECK(sign_in(&s, 6, "Terminal on Linux (attic)") && OWED("new_signin", s.bo) == 1);
    text_of("SELECT fields FROM email_outbox;", f, sizeof f);
    CHECK(strcmp(f, "\"device\":\"Terminal on Linux (attic)\",\"at\":1767225600,\"address\":\"203.0.113.9\"") == 0);
    CHECK(sign_in(&s, 7, "Terminal on Linux (attic)") && OWED("new_signin", s.bo) == 1);
    CHECK(strcmp(text_of("SELECT device_label FROM sessions ORDER BY id DESC LIMIT 1;", f, sizeof f), "Terminal on Linux (attic)") == 0);
    /* 89 days on it is known; 91 from then it is not. */
    ocs_clock_set_wall(T0 + 89 * DAY);
    CHECK(sign_in(&s, 8, "Terminal on Linux (attic)") && OWED("new_signin", s.bo) == 1);
    ocs_clock_set_wall(T0 + 180 * DAY);
    CHECK(sign_in(&s, 9, "Terminal on Linux (attic)") && OWED("new_signin", s.bo) == 2);
    /* Switched off. */
    ocw_email_prefs p = prefs_of(&s, s.bo);
    p.new_signin = 0;
    CHECK(set_prefs(&s, s.bo, p) && sign_in(&s, 10, "Web app") && OWED("new_signin", s.bo) == 2);
    close_ws(&s);
}

/* --- the outbox ------------------------------------------------------------------------------------- */

typedef struct { ocd_email_outcome say; int n; char id[40], kind[16]; uint32_t outgoing; } taker;
static ocd_email_outcome take(void *ctx, const ocd_email_msg *m, char *why, size_t cap) {
    taker *t = ctx;
    ocd_activity_snap a;                                       /* mail being sent keeps the daemon busy */
    ocd_activity_snapshot(&a);
    t->outgoing = a.busy[OCD_BUSY_OUTGOING];
    if (t->n) CHECK(strcmp(t->id, m->id) == 0);                /* every try is the same message */
    snprintf(t->id, sizeof t->id, "%s", m->id);
    snprintf(t->kind, sizeof t->kind, "%s", m->kind);
    snprintf(why, cap, "said no");
    t->n++;
    return t->say;
}

static void test_outbox(void) {
    ws s;
    taker t = { OCD_EMAIL_RETRY, 0, "", "", 0 };
    ocd_email_provider p = { "taker", take, &t };
    SET("OPENCHIME_EMAIL_PROVIDER", "null");
    CHECK(ocd_email_backoff(1) == 30000 && ocd_email_backoff(2) == 60000 && ocd_email_backoff(7) == 1920000 && ocd_email_backoff(8) == 3600000 && ocd_email_backoff(99) == 3600000);
    CHECK(open_ws(&s) == 0 && say(&s, s.ana, 1, "@bo hello") != 0 && tick(&s, 30 * MIN) == 1);
    uint64_t now = T0 + 30 * MIN;
    ocd_email *e = ocd_email_new(g_path, s.w, &p, NULL);
    CHECK(e != NULL);
    /* Not taken: again half a minute later, then a minute after that. Busy
     * while it is sent; a retry waiting is not busy (activity.h). */
    ocd_activity_start(OCD_DEPLOY_MANAGED);
    CHECK(ocd_email_step(e, now) == now + 30000 && t.n == 1);
    CHECK(t.outgoing == 1);
    {
        ocd_activity_snap a;
        ocd_activity_snapshot(&a);
        CHECK(a.idle && a.busy[OCD_BUSY_OUTGOING] == 0);
    }
    ocd_activity_start(OCD_DEPLOY_SELF_HOSTED);
    CHECK(ocd_email_step(e, now) == UINT64_MAX || t.n == 1);       /* not twice before its record is read */
    ocd_dbwriter_seam_run(s.w);
    CHECK(sql("SELECT attempts*10+state FROM email_outbox;") == 10);
    CHECK(ocd_email_step(e, now + 29999) == now + 30000 && t.n == 1);
    ocs_clock_set_wall(now + 30000);
    CHECK(ocd_email_step(e, now + 30000) == now + 90000 && t.n == 2);
    ocd_dbwriter_seam_run(s.w);
    ocd_email_stop(e);
    /* The daemon started again: the same message, from where it was. */
    ocd_dbwriter_stop(s.w);
    s.w = ocd_dbwriter_seam_start_inline(g_path);
    CHECK(s.w != NULL);
    t.say = OCD_EMAIL_SENT;
    e = ocd_email_new(g_path, s.w, &p, NULL);
    CHECK(ocd_email_step(e, now + 89999) == now + 90000 && t.n == 2);
    CHECK(ocd_email_step(e, now + 90000) == UINT64_MAX && t.n == 3);
    ocd_dbwriter_seam_run(s.w);
    CHECK(sql("SELECT attempts*10+state FROM email_outbox;") == 31);
    CHECK(ocd_email_step(e, now + DAY) == UINT64_MAX && t.n == 3);
    /* One never taken is given up a day after it was owed; one refused, at once. */
    t = (taker){ OCD_EMAIL_RETRY, 0, "", "", 0 };
    ocs_clock_set_wall(now + DAY);
    CHECK(say(&s, s.ana, 1, "@bo hello") != 0 && tick(&s, DAY + 61 * MIN) == 1);
    uint64_t owed = T0 + DAY + 61 * MIN, due = owed;
    char logp[460], said[2048] = "";
    snprintf(logp, sizeof logp, "%s/outbox.log", g_dir);
    fflush(stderr);
    int saved = dup(2);
    FILE *lf = fopen(logp, "w");
    if (lf && saved >= 0) dup2(fileno(lf), 2);
    for (int k = 0; k < 60 && due != UINT64_MAX; k++) {
        ocs_clock_set_wall(due);
        due = ocd_email_step(e, due);
        ocd_dbwriter_seam_run(s.w);
        if (due != UINT64_MAX) CHECK(due <= owed + DAY);
    }
    fflush(stderr);
    if (saved >= 0) { dup2(saved, 2); close(saved); }
    if (lf) fclose(lf);
    lf = fopen(logp, "r");
    if (lf) { size_t got = fread(said, 1, sizeof said - 1, lf); said[got] = '\0'; fclose(lf); }
    CHECK(due == UINT64_MAX && t.n > 20 && sql("SELECT state FROM email_outbox ORDER BY id DESC LIMIT 1;") == OCD_EMAIL_STATE_LATE);
    CHECK(strstr(said, "given up") && !strstr(said, "@example.com"));        /* logged, without the address */
    t = (taker){ OCD_EMAIL_REFUSED, 0, "", "", 0 };
    ocs_clock_set_wall(owed + 2 * DAY);
    CHECK(say(&s, s.ana, 1, "@bo hello") != 0 && tick(&s, 3 * DAY + 200 * MIN) == 1);
    CHECK(ocd_email_step(e, T0 + 3 * DAY + 200 * MIN) == UINT64_MAX && t.n == 1);
    ocd_dbwriter_seam_run(s.w);
    CHECK(sql("SELECT state FROM email_outbox ORDER BY id DESC LIMIT 1;") == OCD_EMAIL_STATE_REFUSED);
    ocd_email_stop(e);
    /* Done rows go a week after they were done, with the storage pass. */
    int64_t refused_at = sql("SELECT done_at_ms FROM email_outbox ORDER BY id DESC LIMIT 1;");
    CHECK(sql("SELECT COUNT(*) FROM email_outbox WHERE state<>0;") == 3);
    ocs_clock_set_wall((uint64_t)refused_at + 7 * DAY - MIN);
    ocd_job *pj = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
    pj->maint_grace_ms = 3600000;
    pj->maint_batch = 100;
    CHECK(done(s.w, pj, OCD_RES_STORAGE_MAINT, NULL));
    CHECK(sql("SELECT COUNT(*) FROM email_outbox;") == 1 && sql("SELECT state FROM email_outbox;") == OCD_EMAIL_STATE_REFUSED);
    ocs_clock_set_wall((uint64_t)refused_at + 7 * DAY + MIN);
    pj = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
    pj->maint_grace_ms = 3600000;
    pj->maint_batch = 100;
    CHECK(done(s.w, pj, OCD_RES_STORAGE_MAINT, NULL) && sql("SELECT COUNT(*) FROM email_outbox;") == 0);
    /* On its own thread, as the daemon runs it: woken, it sends what is owed,
     * and stops when told. */
    t = (taker){ OCD_EMAIL_SENT, 0, "", "", 0 };
    uint64_t later = (uint64_t)refused_at + 8 * DAY - T0;
    ocs_clock_set_wall(T0 + later);
    CHECK(say(&s, s.ana, 1, "@bo on its own") != 0 && tick(&s, later + 30 * MIN) == 1);
    e = ocd_email_start(g_path, s.w, &p, NULL);
    CHECK(e != NULL);
    ocd_email_wake(e);
    for (int i = 0; i < 500 && __atomic_load_n(&t.n, __ATOMIC_ACQUIRE) < 1; i++) usleep(10000);
    ocd_email_stop(e);
    ocd_dbwriter_seam_run(s.w);
    CHECK(t.n == 1 && !strcmp(t.kind, "mention") && sql("SELECT state FROM email_outbox;") == OCD_EMAIL_STATE_SENT);
    /* `null` takes it, and counts. */
    ocd_email_msg m = { "mention", "0", "x@example.com", "" };
    uint64_t before = ocd_email_null_count();
    CHECK(ocd_email_null_send(NULL, &m, (char[8]){ 0 }, 8) == OCD_EMAIL_SENT && ocd_email_null_count() == before + 1);
    close_ws(&s);
}

/* What the boot refuses: `openchime` without an enrollment, `smtp` without
 * what it needs; with them, either starts. */
static void test_boot(void) {
    SET("OPENCHIME_EMAIL_PROVIDER", "openchime");
    ocd_config c = *ocd_config_get();
    const char *no = ocd_email_boot_refusal(&c, 0);
    CHECK(c.email.provider == OCD_EMAIL_OPENCHIME && no && strstr(no, "needs an enrollment"));
    CHECK(ocd_email_boot_refusal(&c, 1) == NULL);
    c.email.provider = OCD_EMAIL_SMTP;
    c.email.smtp_host = "";
    no = ocd_email_boot_refusal(&c, 1);
    CHECK(no && strstr(no, "OPENCHIME_SMTP_HOST"));
    c.email.smtp_host = "smtp.example.com";
    c.email.from = "chat@example.com";
    c.email.links = "http://chat.example.com";
    CHECK(ocd_email_boot_refusal(&c, 0) != NULL);                       /* links not https */
    c.email.links = "https://chat.example.com";
    CHECK(ocd_email_boot_refusal(&c, 0) == NULL);
    c.email.provider = OCD_EMAIL_NULL;
    CHECK(ocd_email_boot_refusal(&c, 0) == NULL);
    SET("OPENCHIME_EMAIL_PROVIDER", "null");
}

/* --- through central ------------------------------------------------------------------------------------ */

static void test_central(void) {
    char pk[1024], aud[128], want[700], why[200];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    ocd_email_central *c = ocd_email_central_open("https://central.example/v1/workspace/machine/enroll/claim", aud, pk);
    CHECK(c != NULL);
    fake_http *f = calloc(1, sizeof *f);
    if (!c || !f) return;
    ocd_email_msg m = { OCD_EMAIL_SIGNIN, "a1b2c3d4e5f60718293a4b5c6d7e8f90", "bo@example.com", "\"device\":\"Web app\",\"at\":5,\"address\":\"203.0.113.9\"" };
    static const struct { int status; ocd_email_outcome is; } A[] = {
        { 202, OCD_EMAIL_SENT }, { 400, OCD_EMAIL_REFUSED }, { 401, OCD_EMAIL_REFUSED }, { 403, OCD_EMAIL_REFUSED }, { 409, OCD_EMAIL_REFUSED },
        { 429, OCD_EMAIL_REFUSED }, { 503, OCD_EMAIL_RETRY }, { 0, OCD_EMAIL_RETRY },
    };
    fake_http_answer a[8];
    for (int i = 0; i < 8; i++) a[i] = (fake_http_answer){ A[i].status, NULL, NULL };
    fake_http_install(f, a, 8, (fake_http_answer){ 202, NULL, NULL });
    for (int i = 0; i < 8; i++) CHECK(ocd_email_central_send(c, &m, why, sizeof why) == A[i].is);
    CHECK(f->seen == 8 && strcmp(f->path[0], "/v1/workspace/machine/mail/notify") == 0 && strcmp(f->aud[0], aud) == 0 && f->sig[0][0]);
    /* contract: central's body, whole and nothing more */
    snprintf(want, sizeof want, "{\"kind\":\"new_signin\",\"messageId\":\"a1b2c3d4e5f60718293a4b5c6d7e8f90\",\"workspaceId\":\"%s\",\"recipient\":\"bo@example.com\","
                                "\"device\":\"Web app\",\"at\":5,\"address\":\"203.0.113.9\"}", aud);
    CHECK(strcmp(f->body[0], want) == 0);
    fake_http_remove();
    ocd_email_central_close(c);
    free(f);
}

/* --- a mail server ---------------------------------------------------------------------------------------- */

typedef struct {
    int  tls, up, offer_starttls, refuse_rcpt, refuse_auth;
    char in[16384], out[2048], auth[400], mail[16384];
    size_t n_in, n_out;
    int  data, dials, plain_auth, sent, early;
} server;
static server S;

static void reply(const char *r) { S.n_out += (size_t)snprintf(S.out + S.n_out, sizeof S.out - S.n_out, "%s\r\n", r); }
static void *srv_dial(void *ctx, const char *host, int port, int tls, char *err, size_t cap) {
    (void)ctx; (void)err; (void)cap;
    CHECK(strcmp(host, "mail.example.com") == 0 && port == 587);
    S.dials++; S.up = tls; S.n_in = S.n_out = 0; S.data = 0;
    reply("220 ready");
    return &S;
}
static int srv_tls(void *c, const char *host, char *err, size_t cap) { (void)c; (void)err; (void)cap; CHECK(strcmp(host, "mail.example.com") == 0); S.up = 1; return 0; }
static long srv_read(void *c, char *b, size_t cap) {
    (void)c;
    size_t n = S.n_out < cap ? S.n_out : cap;
    n = n > 7 ? 7 : n;                                    /* in pieces, as a network gives it */
    memcpy(b, S.out, n);
    memmove(S.out, S.out + n, S.n_out - n);
    S.n_out -= n;
    return (long)n;
}
static int srv_write(void *c, const char *b, size_t len) {
    (void)c;
    if (S.n_in + len >= sizeof S.in) return -1;
    memcpy(S.in + S.n_in, b, len);
    S.n_in += len;
    S.in[S.n_in] = '\0';
    for (;;) {
        char *nl = strstr(S.in, "\r\n"), l[4096];
        if (S.data) {
            char *end = strstr(S.in, "\r\n.\r\n");
            if (!end) return 0;
            snprintf(S.mail, sizeof S.mail, "%.*s", (int)(end - S.in), S.in);
            S.n_in = 0; S.in[0] = '\0'; S.data = 0; S.sent++;
            reply("250 taken");
            return 0;
        }
        if (!nl) return 0;
        snprintf(l, sizeof l, "%.*s", (int)(nl - S.in), S.in);
        S.n_in -= (size_t)(nl + 2 - S.in);
        memmove(S.in, nl + 2, S.n_in + 1);
        if (strncmp(l, "EHLO", 4) == 0) {
            reply("250-mail.example.com");
            if (S.offer_starttls && !S.up) reply("250-STARTTLS");
            reply("250-AUTH PLAIN XOAUTH2");
            reply("250 8BITMIME");
        } else if (strcmp(l, "STARTTLS") == 0) { reply("220 go"); if (S.early) reply("250 injected"); }
        else if (strncmp(l, "AUTH ", 5) == 0) {
            if (!S.up) S.plain_auth++;
            unsigned char d[300];
            size_t n = 0;
            const char *b64 = strrchr(l, ' ') + 1;
            mbedtls_base64_decode(d, sizeof d - 1, &n, (const unsigned char *)b64, strlen(b64));
            for (size_t i = 0; i < n; i++) if (d[i] < 2) d[i] = '|';
            snprintf(S.auth, sizeof S.auth, "%.*s%.*s", (int)(b64 - l - 5), l + 5, (int)n, (const char *)d);
            reply(S.refuse_auth ? "535 no" : "235 in");
        } else if (strncmp(l, "MAIL FROM:", 10) == 0) { CHECK(strcmp(l, "MAIL FROM:<chime@example.com>") == 0); reply("250 ok"); }
        else if (strncmp(l, "RCPT TO:", 8) == 0) reply(S.refuse_rcpt ? "550 no such person" : "250 ok");
        else if (strcmp(l, "DATA") == 0) { S.data = 1; reply("354 go on"); }
        else if (strcmp(l, "QUIT") == 0) reply("221 bye");
        else reply("500 what");
    }
}
static void srv_close(void *c) { (void)c; }
static const ocd_mail_net NET = { srv_dial, srv_tls, srv_read, srv_write, NULL, srv_close, NULL };

static int a_token(void *ctx, char *out, size_t cap, char *err, size_t errcap) { (void)ctx; (void)err; (void)errcap; snprintf(out, cap, "tok-1"); return 0; }

static const uint8_t KEY[32] = { 1, 2, 3 };
static ocd_smtp_opts opts(int tls) {
    return (ocd_smtp_opts){ .host = "mail.example.com", .port = 587, .tls = tls, .user = "chime", .password = "pw", .from = "Example Chime <chime@example.com>",
                            .origin = "https://chat.example.com", .workspace = "Example", .key = KEY, .net = &NET };
}

static void test_smtp(void) {
    char why[200];
    ocd_email_msg m = { OCD_EMAIL_MENTION, "a1b2c3d4e5f60718293a4b5c6d7e8f90", "bo@example.com",
                        "\"conversation\":{\"kind\":\"channel\",\"id\":\"4\",\"name\":\"ops\"},\"from\":[\"ana\",\"cy\"],\"count\":3,\"destination\":{\"conversationId\":\"4\",\"messageId\":\"77\"}" };
    ocs_clock_set_wall(T0);
    /* STARTTLS: nothing but EHLO before it, and the password inside it. */
    ocd_smtp_opts o = opts(OCD_SMTP_STARTTLS);
    ocd_smtp *s = ocd_smtp_open(&o);
    CHECK(s != NULL);
    memset(&S, 0, sizeof S);
    S.offer_starttls = 1;
    CHECK(ocd_smtp_send(s, &m, why, sizeof why) == OCD_EMAIL_SENT && S.sent == 1 && S.plain_auth == 0);
    CHECK(strcmp(S.auth, "PLAIN |chime|pw") == 0);
    CHECK(strstr(S.mail, "From: Example Chime <chime@example.com>\r\nTo: bo@example.com\r\nSubject: ana and cy mentioned you in #ops\r\n"
                         "Date: Thu, 01 Jan 2026 00:00:00 +0000\r\nMessage-ID: <a1b2c3d4e5f60718293a4b5c6d7e8f90@example.com>\r\n"));
    CHECK(strstr(S.mail, "https://chat.example.com/app/?open=openchime:///c/4/m/77") && strstr(S.mail, "List-Unsubscribe: <https://chat.example.com/mail/stop?a=bo@example.com&s=") &&
          strstr(S.mail, "List-Unsubscribe-Post: List-Unsubscribe=One-Click\r\n"));
    /* A server that offers none is not signed in to, nor one that speaks ahead of it. */
    memset(&S, 0, sizeof S);
    CHECK(ocd_smtp_send(s, &m, why, sizeof why) == OCD_EMAIL_RETRY && !S.auth[0] && !S.sent);
    memset(&S, 0, sizeof S);
    S.offer_starttls = S.early = 1;
    ocd_email_outcome early = ocd_smtp_send(s, &m, why, sizeof why);
    CHECK(early == OCD_EMAIL_RETRY || S.plain_auth == 0);
    ocd_smtp_close(s);
    /* TLS from the start, with a token in place of the password. */
    o = opts(OCD_SMTP_TLS);
    o.token = a_token;
    s = ocd_smtp_open(&o);
    memset(&S, 0, sizeof S);
    CHECK(ocd_smtp_send(s, &m, why, sizeof why) == OCD_EMAIL_SENT && strcmp(S.auth, "XOAUTH2 user=chime|auth=Bearer tok-1||") == 0);
    /* A wrong sign-in is the operator's to put right: it waits. An address refused is not. */
    memset(&S, 0, sizeof S);
    S.refuse_auth = 1;
    CHECK(ocd_smtp_send(s, &m, why, sizeof why) == OCD_EMAIL_RETRY && !S.sent);
    memset(&S, 0, sizeof S);
    S.refuse_rcpt = 1;
    CHECK(ocd_smtp_send(s, &m, why, sizeof why) == OCD_EMAIL_REFUSED && !S.sent && !strstr(why, "bo@"));
    /* Every other kind renders; a kind's fields missing is refused, unsent. */
    static const struct { const char *kind, *fields, *says; } K[] = {
        { OCD_EMAIL_DIGEST, "\"period\":{\"from\":1,\"to\":2},\"conversations\":[{\"conversation\":{\"kind\":\"dm\",\"id\":\"9\",\"names\":[\"cy\"]},\"from\":[\"cy\"],\"count\":2,"
                            "\"destination\":{\"conversationId\":\"9\",\"messageId\":\"8\"}}],\"starred\":[{\"name\":\"general\",\"count\":4,\"destination\":{\"conversationId\":\"1\",\"messageId\":\"3\"}}]",
          "cy: 2 unread\r\nhttps://chat.example.com/app/?open=openchime:///c/9/m/8\r\n\r\nChannels you starred\r\n\r\n#general: 4 unread" },
        { OCD_EMAIL_SIGNIN, "\"device\":\"Web app\",\"at\":1767225600,\"address\":\"203.0.113.9\"", "Device: Web app\r\nWhen: 01 January 2026 at 00:00 UTC\r\nFrom: 203.0.113.9" },
        { OCD_EMAIL_CONFIRM, "", "To agree:\r\nhttps://chat.example.com/mail/confirm?a=bo@example.com&s=" },
        { OCD_EMAIL_INVITE, "\"expiresAt\":1767225600", "invited to join Example" },
    };
    for (size_t i = 0; i < sizeof K / sizeof K[0]; i++) {
        memset(&S, 0, sizeof S);
        ocd_email_msg k = { K[i].kind, m.id, m.recipient, K[i].fields };
        CHECK(ocd_smtp_send(s, &k, why, sizeof why) == OCD_EMAIL_SENT && strstr(S.mail, K[i].says) != NULL);
        if (!strstr(S.mail, K[i].says)) printf("%s\n", S.mail);
    }
    memset(&S, 0, sizeof S);
    ocd_email_msg bad = { OCD_EMAIL_MENTION, m.id, m.recipient, "\"count\":1" };
    CHECK(ocd_smtp_send(s, &bad, why, sizeof why) == OCD_EMAIL_REFUSED && !S.dials);
    ocd_smtp_close(s);
    /* A sender that is no address, or is two headers, opens nothing. */
    o.from = "Example";
    CHECK(ocd_smtp_open(&o) == NULL);
    o.from = "Example\r\nBcc: x@example.com <chime@example.com>";
    CHECK(ocd_smtp_open(&o) == NULL);
}

/* An address agrees before it is mailed, and may stop it (REQ-370, RFC 8058). */
static int link_followed(ws *s, int what, const char *to) {
    ocd_job *j = ocd_job_new(OCD_JOB_EMAIL_LINK, 0);
    j->mail_what = what;
    snprintf(j->mail_address, sizeof j->mail_address, "%s", to);
    return done(s->w, j, OCD_RES_OK, NULL);
}
static void test_consent(void) {
    ws s;
    char sig[48];
    SET("OPENCHIME_EMAIL_PROVIDER", "smtp");
    CHECK(open_ws(&s) == 0 && say(&s, s.ana, 1, "@bo hello") != 0);
    /* Its question alone, once. */
    CHECK(tick(&s, 30 * MIN) == 0 && OWED("confirm", s.bo) == 1 && OWED("mention", s.bo) == 0);
    CHECK(tick(&s, 31 * MIN) == 0 && OWED("confirm", s.bo) == 1);
    /* Agreed: what waited is mailed. */
    CHECK(link_followed(&s, OCD_EMAIL_LINK_CONFIRM, "bo@example.com") && tick(&s, 32 * MIN) == 1 && OWED("mention", s.bo) == 1);
    /* Stopped: what waits does not go, and nothing more is written. */
    CHECK(link_followed(&s, OCD_EMAIL_LINK_STOP, "bo@example.com") && sql("SELECT state FROM email_outbox WHERE kind='mention';") == OCD_EMAIL_STATE_REFUSED);
    CHECK(say(&s, s.ana, 1, "@bo again") != 0 && tick(&s, 100 * MIN) == 0 && OWED("mention", s.bo) == 1 && OWED("confirm", s.bo) == 1);
    /* Until the person turns it back on. */
    CHECK(set_prefs(&s, s.bo, prefs_of(&s, s.bo)) && tick(&s, 101 * MIN) == 1);
    close_ws(&s);
    /* A link is good for its address, its ask and this server alone. */
    uint8_t other[32] = { 9 };
    ocd_email_link_sign(KEY, 'u', "bo@example.com", sig);
    CHECK(strlen(sig) == 43 && ocd_email_link_ok(KEY, 'u', "bo@example.com", sig));
    CHECK(!ocd_email_link_ok(KEY, 'c', "bo@example.com", sig) && !ocd_email_link_ok(KEY, 'u', "cy@example.com", sig) && !ocd_email_link_ok(other, 'u', "bo@example.com", sig) &&
          !ocd_email_link_ok(KEY, 'u', "bo@example.com", ""));
}

static void test_addresses(void) {
    static const char *const GOOD[] = { "a@b.example", "first.last+tag@sub.example.com" };
    static const char *const BAD[] = { "", "a", "a@", "@b.example", "a b@c.example", "a@b\r\nRCPT TO:<x@y.example>", "a@b>c.example", "a@b@c.example" };
    for (size_t i = 0; i < sizeof GOOD / sizeof GOOD[0]; i++) CHECK(ocd_email_address_ok(GOOD[i]));
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) { CHECK(!ocd_email_address_ok(BAD[i])); if (ocd_email_address_ok(BAD[i])) printf("    %s\n", BAD[i]); }
}

int run_email_tests(void) {
    printf("test_email: what makes a mention email, a digest and a new-device notice due; the outbox's retries and restart; central's contract; the smtp provider\n");
    if (oc_test_mkdtemp("email", g_dir, sizeof g_dir) != 0) { printf("  FAIL test_email: no directory of its own\n"); return failures + 1; }
    ocs_clock_hold(OC_TEST_MONO_MS, T0);
    test_boot();
    test_addresses();
    test_mentions();
    test_settings();
    test_digest();
    test_new_device();
    test_outbox();
    test_central();
    test_smtp();
    test_consent();
    ocs_clock_release();
    SET(NULL);
    oc_test_rmtree(g_dir);
    return failures;
}
