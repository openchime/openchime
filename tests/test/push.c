/* Outbound push emitter (ARCH-85): the DND-window evaluator, the recipient
 * collector (level/DND/membership gating), the ARCH-85 request signature (verified
 * with the public key — the exact check central runs), the contentless body
 * builder, device-token register/unregister/prune through the writer, and a full
 * notify->relay->prune round-trip against a fake HTTP gateway. */

#include "check.h"
#include "testenv.h"
#include "ocd/push.h"
#include "oct/notify.h"
#include "ocd/dbwriter.h"
#include "ocd/enroll.h"
#include "ocd/migrate.h"
#include "ocw/protocol.h"
#include "ocd/config.h"
#include "ocw/central.h"
#include "ocs/clock.h"
#include "fakehttp.h"
/* The client's half of the same decision (ARCH-103): the sweep below compares
 * three answers, and this is the third. */
#include "oca/model.h"
#include "oca/event.h"

#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* --- helpers --------------------------------------------------------------- */

/* The suite's own directory under $TMPDIR (tests/test/testenv.h), made on first
 * use and removed at the end: nothing shared with another suite or run. */
static char g_dir[512];
static const char *tpath(const char *name) {
    static char ring[4][700];
    static int at;
    if (!g_dir[0] && oc_test_mkdtemp("push", g_dir, sizeof g_dir) != 0) g_dir[0] = '\0';
    char *out = ring[at++ & 3];
    return oc_test_path(out, sizeof ring[0], g_dir[0] ? g_dir : ".", name);
}

static void cleanup_db(const char *path) {
    unlink(path);
    char wal[256], shm[256];
    snprintf(wal, sizeof wal, "%s-wal", path);
    snprintf(shm, sizeof shm, "%s-shm", path);
    unlink(wal); unlink(shm);
}

/* The writer runs inline: what a test queued is done on this thread, and its
 * result is then waiting. */
static ocd_dbres *wait_result(ocd_dbwriter *w) {
    ocd_dbwriter_seam_run(w);
    return ocd_dbwriter_next_result(w);
}

/* A fresh database is every migration, each its own committed transaction:
 * they run once, into a template, and each test's database begins as a copy. */
static int make_template(void) {
    static int made;
    if (made) return made > 0;
    const char *tpl = tpath("template.db");
    cleanup_db(tpl);
    sqlite3 *db = NULL; char *err = NULL;
    made = sqlite3_open(tpl, &db) == SQLITE_OK &&
           (ocd_migrate_functions(db), sqlite3_exec(db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL) == SQLITE_OK) &&
           ocd_migrate_default(db, &err) == SQLITE_OK ? 1 : -1;
    sqlite3_free(err);
    sqlite3_close(db);
    return made > 0;
}

static void copy_template(const char *path) {
    if (!make_template()) return;
    FILE *in = fopen(tpath("template.db"), "rb"), *out = fopen(path, "wb");
    char buf[65536]; size_t n;
    while (in && out && (n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
    if (in) fclose(in);
    if (out) fclose(out);
}

/* An inline writer on a fresh copy of the template at `path`, with #general (channel 1) and `n` people
 * in it seeded by SQL in one go, the first an owner: their ids into `ids`. */
static ocd_dbwriter *start_seeded(const char *path, const char *const *names, int n, uint64_t *ids) {
    cleanup_db(path);
    copy_template(path);
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(path);
    if (!w) return NULL;
    char sql[4096];
    size_t o = (size_t)snprintf(sql, sizeof sql, "INSERT OR IGNORE INTO channels(id,kind,name,is_public,created_at_ms)"
                                                 " VALUES(1,'channel','general',1,1);");
    for (int i = 0; i < n; i++) {
        ids[i] = 100 + (uint64_t)i;
        o += (size_t)snprintf(sql + o, sizeof sql - o,
                              "INSERT INTO users(id,subject,display_name,role,created_at_ms) VALUES(%d,'local|%s','%s','%s',1);"
                              "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(1,%d,1);",
                              100 + i, names[i], names[i], i ? "member" : "owner", 100 + i);
    }
    sqlite3 *db = NULL;
    int ok = sqlite3_open(path, &db) == SQLITE_OK;
    if (ok) ocd_migrate_functions(db);   /* what the search index's triggers call */
    ok = ok && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK;
    sqlite3_close(db);
    if (!ok) { ocd_dbwriter_stop(w); return NULL; }
    return w;
}

/* Set a user's per-channel notification level via the writer's SET_NOTIFY_PREF
 * job (drains the resulting snapshot). */
static void set_level(ocd_dbwriter *w, uint64_t user_id, uint64_t channel_id, uint8_t level) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_NOTIFY_PREF, 0);
    j->user_id = user_id; j->channel_id = channel_id; j->notify_level = level;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    ocd_dbres_free(r);
}

/* Every collect below states the moment as BOTH a minute-of-day and the instant
 * that minute is — the schedule is evaluated from the instant (it has to know the
 * weekday and the recipient's offset), so passing 0 for it silently asked "is
 * 01:40 on 1 January 1970 allowed" for every case.
 *
 * The SCHEDULE, and its window is the ALLOWED range (REQ-136) — so a caller
 * that wants somebody quiet from 10:00 to 11:00 allows the complement. Named for
 * what it does to the test rather than for the column it writes. */
static void set_quiet(ocd_dbwriter *w, uint64_t user_id, int quiet_start, int quiet_end) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_SCHEDULE, 0);
    j->user_id = user_id; j->sched_mode = OCW_DND_EVERY_DAY;
    /* allowed = the complement of quiet */
    j->sched_start_min = (uint16_t)quiet_end; j->sched_end_min = (uint16_t)quiet_start;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    ocd_dbres_free(r);
}

/* No schedule at all: the window never silences `user_id`. */
static void set_schedule_off(ocd_dbwriter *w, uint64_t user_id) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_SCHEDULE, 0);
    j->user_id = user_id; j->sched_mode = OCW_DND_OFF;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    ocd_dbres_free(r);
}

static int token_count(const char *path, const char *token) {
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) { sqlite3_close(db); return -1; }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM device_tokens WHERE token=?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, token, -1, SQLITE_STATIC);
    int n = (sqlite3_step(st) == SQLITE_ROW) ? sqlite3_column_int(st, 0) : -1;
    sqlite3_finalize(st);
    sqlite3_close(db);
    return n;
}

/* --- DND evaluator --------------------------------------------------------- */

static void test_dnd(void) {
    CHECK(ocd_push_dnd_active(0, 600, 660, 630) == 0);        /* disabled */
    CHECK(ocd_push_dnd_active(1, 600, 660, 630) == 1);        /* inside a normal window */
    CHECK(ocd_push_dnd_active(1, 600, 660, 600) == 1);        /* inclusive start */
    CHECK(ocd_push_dnd_active(1, 600, 660, 660) == 0);        /* exclusive end */
    CHECK(ocd_push_dnd_active(1, 600, 660, 500) == 0);        /* before */
    CHECK(ocd_push_dnd_active(1, 600, 660, 700) == 0);        /* after */
    CHECK(ocd_push_dnd_active(1, 300, 300, 300) == 0);        /* empty window */
    /* Wrap-around (e.g. 22:00 -> 07:00). */
    CHECK(ocd_push_dnd_active(1, 1320, 420, 1400) == 1);      /* late night */
    CHECK(ocd_push_dnd_active(1, 1320, 420, 60) == 1);        /* early morning */
    CHECK(ocd_push_dnd_active(1, 1320, 420, 700) == 0);       /* midday, outside */
    CHECK(ocd_push_dnd_active(1, 1320, 420, 420) == 0);       /* exclusive end across wrap */
}

/* --- body builder ---------------------------------------------------------- */

static void test_build_body(void) {
    ocd_push_target t[2];
    t[0].platform = OCW_PUSH_APNS; snprintf(t[0].token, sizeof t[0].token, "tokA");
    t[1].platform = OCW_PUSH_FCM;  snprintf(t[1].token, sizeof t[1].token, "tokB");
    char body[512];
    CHECK(ocd_push_build_body(42, t, 2, body, sizeof body) == 0);
    CHECK(strstr(body, "\"notifications\"") != NULL);
    CHECK(strstr(body, "\"platform\":\"apns\"") != NULL);
    CHECK(strstr(body, "\"platform\":\"fcm\"") != NULL);
    CHECK(strstr(body, "\"token\":\"tokA\"") != NULL);
    CHECK(strstr(body, "\"channelId\":\"42\"") != NULL);
    /* Contentless: no message body/title/sender leaks into the wire. */
    CHECK(strstr(body, "title") == NULL);
    CHECK(strstr(body, "body") == NULL);

    /* A stored string that is no token is left out, never written raw into the
     * JSON; with nobody left, there is nothing to send. */
    snprintf(t[0].token, sizeof t[0].token, "x\",\"kind\":\"call");
    CHECK(ocd_push_build_body(42, t, 2, body, sizeof body) == 0);
    CHECK(strstr(body, "kind") == NULL && strstr(body, "\"token\":\"tokB\"") != NULL);
    CHECK(strstr(body, "[{\"platform\":\"fcm\"") != NULL);   /* no stray comma */
    CHECK(ocd_push_build_body(42, t, 1, body, sizeof body) == -1);
}

/* --- ARCH-85 signature ------------------------------------------------------ */

static void test_sign_verify(void) {
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);

    const char *body = "{\"notifications\":[]}";
    long ts = 1750000000L;
    char sig_b64[512];
    CHECK(ocd_push_sign(pk, "POST", "/v1/workspace/machine/push/notify", aud, body, ts, sig_b64, sizeof sig_b64) == 0);

    uint8_t sig[160];
    size_t siglen = 0;
    CHECK(mbedtls_base64_decode(sig, sizeof sig, &siglen,
                                (const unsigned char *)sig_b64, strlen(sig_b64)) == 0);

    /* Reconstruct central's canonical string and verify with the public key. */
    mbedtls_pk_context kp;
    mbedtls_pk_init(&kp);
    CHECK(mbedtls_pk_parse_key(&kp, (const unsigned char *)pk, strlen(pk) + 1, NULL, 0, NULL, NULL) == 0);

    uint8_t bh[32];
    mbedtls_sha256((const unsigned char *)body, strlen(body), bh, 0);
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", bh[i]);
    char canon[640];
    int cn = snprintf(canon, sizeof canon, "openchime-machine-v2|POST|/v1/workspace/machine/push/notify|%s|%ld|%s", aud, ts, hex);
    uint8_t h[32];
    mbedtls_sha256((const unsigned char *)canon, (size_t)cn, h, 0);
    CHECK(mbedtls_pk_verify(&kp, MBEDTLS_MD_SHA256, h, sizeof h, sig, siglen) == 0);

    /* Good for that endpoint and method only: not another path (the old,
     * unversioned one included), not another method, and not as the method-and-path-blind v1 string. */
    static const char *const OTHER[] = {
        "openchime-machine-v2|POST|/v1/workspace/machine/invite/notify|%s|%ld|%s",
        "openchime-machine-v2|PUT|/v1/workspace/machine/push/notify|%s|%ld|%s",
        "openchime-machine-v2|POST|/api/machine/push/notify|%s|%ld|%s",   /* the path before /v1 */
        "openchime-machine-v1|%s|%ld|%s",
    };
    for (size_t i = 0; i < sizeof OTHER / sizeof OTHER[0]; i++) {
        char co[640];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
        int on = snprintf(co, sizeof co, OTHER[i], aud, ts, hex);
#pragma GCC diagnostic pop
        uint8_t ho[32];
        mbedtls_sha256((const unsigned char *)co, (size_t)on, ho, 0);
        CHECK(mbedtls_pk_verify(&kp, MBEDTLS_MD_SHA256, ho, sizeof ho, sig, siglen) != 0);
    }

    /* A tampered body (different hash) must not verify against the same signature. */
    uint8_t bh2[32];
    mbedtls_sha256((const unsigned char *)"{\"notifications\":[{\"x\":1}]}", 26, bh2, 0);
    char hex2[65];
    for (int i = 0; i < 32; i++) snprintf(hex2 + i * 2, 3, "%02x", bh2[i]);
    char canon2[640];
    int cn2 = snprintf(canon2, sizeof canon2, "openchime-machine-v2|POST|/v1/workspace/machine/push/notify|%s|%ld|%s",
                       aud, ts, hex2);
    uint8_t h2[32];
    mbedtls_sha256((const unsigned char *)canon2, (size_t)cn2, h2, 0);
    CHECK(mbedtls_pk_verify(&kp, MBEDTLS_MD_SHA256, h2, sizeof h2, sig, siglen) != 0);

    mbedtls_pk_free(&kp);
}

/* --- recipient collector + register/prune ---------------------------------- */

static void test_collect(void) {
    const char *path = tpath("collect.db");
    cleanup_db(path);
    static const char *const PEOPLE[] = { "alice", "bob", "carol", "dave" };
    uint64_t id[4];
    ocd_dbwriter *w = start_seeded(path, PEOPLE, 4, id);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t alice = id[0];
    uint64_t bob = id[1];
    uint64_t carol = id[2];
    uint64_t dave = id[3];
    CHECK(alice && bob && carol && dave);

    /* Everyone gets a device token, including the author. */
    CHECK(ocd_dbwriter_register_device_token(w, alice, OCW_PUSH_APNS, "tok-alice"));
    CHECK(ocd_dbwriter_register_device_token(w, bob,   OCW_PUSH_APNS, "tok-bob"));
    CHECK(ocd_dbwriter_register_device_token(w, carol, OCW_PUSH_FCM,  "tok-carol"));
    CHECK(ocd_dbwriter_register_device_token(w, dave,  OCW_PUSH_APNS, "tok-dave"));
    /* What no device issues is refused, never stored to be sent later. */
    CHECK(!ocd_dbwriter_register_device_token(w, dave, OCW_PUSH_APNS, "tok\"dave"));
    CHECK(!ocd_dbwriter_register_device_token(w, dave, OCW_PUSH_APNS, "tok dave"));

    set_level(w, carol, 1, OCW_NOTIFY_NONE);   /* carol muted this channel */
    set_quiet(w, bob, 600, 660);                /* bob quiet 10:00–11:00 */

    sqlite3 *rdb = NULL;
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);

    /* At 10:30 (630): author excluded, carol muted, bob in DND → only dave. */
    ocd_push_target t[8];
    int n = ocd_push_collect(rdb, 1, alice, 0, 0, 630, (uint64_t)630 * 60000ull, t, 8);
    CHECK(n == 1);
    if (n == 1) CHECK(strcmp(t[0].token, "tok-dave") == 0);

    /* At 01:40 (100): bob no longer in DND → bob + dave (carol still muted). */
    n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    CHECK(n == 2);
    int saw_bob = 0, saw_dave = 0, saw_carol = 0, saw_alice = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(t[i].token, "tok-bob") == 0) saw_bob = 1;
        if (strcmp(t[i].token, "tok-dave") == 0) saw_dave = 1;
        if (strcmp(t[i].token, "tok-carol") == 0) saw_carol = 1;
        if (strcmp(t[i].token, "tok-alice") == 0) saw_alice = 1;
    }
    CHECK(saw_bob && saw_dave);
    CHECK(!saw_carol && !saw_alice);   /* muted / author never notified */
    sqlite3_close(rdb);

    /* The workspace's default quiet hours (REQ-136): dave set none of his own,
     * so at 10:30 under "everyday 11:00-23:00" he is quiet; bob's own schedule
     * still decides for bob. */
    {
        char err[256];
        setenv("OPENCHIME_DEFAULT_QUIET_HOURS", "everyday 11:00-23:00", 1);
        CHECK(ocd_config_load(err, sizeof err) == 0);
        CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        n = ocd_push_collect(rdb, 1, alice, 0, 0, 630, (uint64_t)630 * 60000ull, t, 8);
        CHECK(n == 0);                                   /* dave by the default, bob by his own */
        n = ocd_push_collect(rdb, 1, alice, 0, 0, 700, (uint64_t)700 * 60000ull, t, 8);
        CHECK(n == 2);                                   /* 11:40: both allowed */
        sqlite3_close(rdb);
        unsetenv("OPENCHIME_DEFAULT_QUIET_HOURS");
        CHECK(ocd_config_load(err, sizeof err) == 0);
    }

    /* --- the MENTIONS level (REQ-221) — the deferred half of ARCH-72 ---------
     * Level MENTIONS must deliver only when the message actually names the
     * recipient. Before REQ-221 there was no way to answer that, so the level
     * was accepted and then silently behaved as NONE. */
    set_level(w, dave, 1, OCW_NOTIFY_MENTIONS);
    CHECK(ocd_dbwriter_register_device_token(w, carol, OCW_PUSH_FCM, "tok-carol"));  /* flush */

    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    /* A message that mentions nobody: dave is on MENTIONS, so he is out. */
    n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    int only_bob = (n == 1) && strcmp(t[0].token, "tok-bob") == 0;
    CHECK(only_bob);

    /* Now record a mention of dave on a message and collect against it. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        char sql[256];
        snprintf(sql, sizeof sql,
                 "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
                 " VALUES(4242,1,%llu,0,0,5,1);", (unsigned long long)dave);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }
    n = ocd_push_collect(rdb, 1, alice, 4242, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    int saw_d = 0, saw_b = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(t[i].token, "tok-dave") == 0) saw_d = 1;
        if (strcmp(t[i].token, "tok-bob") == 0)  saw_b = 1;
    }
    CHECK(saw_d && saw_b);          /* mentioned + level-ALL */

    /* A DIFFERENT message still leaves him out: the gate is per message, not a
     * sticky "dave gets mentions" flag. */
    n = ocd_push_collect(rdb, 1, alice, 4243, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    saw_d = 0;
    for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-dave") == 0) saw_d = 1;
    CHECK(!saw_d);

    /* A group mention (REQ-308) is a row per member reached, kind 5: his row
     * reaches him as a personal mention does, and someone else's row of the
     * same group mention does not. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        char sql[320];
        snprintf(sql, sizeof sql,
                 "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
                 " VALUES(4244,1,%llu,5,0,5,1), (4245,1,%llu,5,0,5,1);",
                 (unsigned long long)dave, (unsigned long long)bob);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }
    n = ocd_push_collect(rdb, 1, alice, 4244, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    saw_d = 0;
    for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-dave") == 0) saw_d = 1;
    CHECK(saw_d);
    n = ocd_push_collect(rdb, 1, alice, 4245, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    saw_d = 0;
    for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-dave") == 0) saw_d = 1;
    CHECK(!saw_d);

    /* A broadcast reaches him without naming him; carol stays muted, because
     * NONE outranks a broadcast. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        CHECK(sqlite3_exec(wdb,
            "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
            " VALUES(4244,1,NULL,2,0,8,1);", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }
    n = ocd_push_collect(rdb, 1, alice, 4244, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    saw_d = 0; int saw_c = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(t[i].token, "tok-dave") == 0)  saw_d = 1;
        if (strcmp(t[i].token, "tok-carol") == 0) saw_c = 1;
    }
    CHECK(saw_d);
    CHECK(!saw_c);

    /* --- a REPLY notifies the thread's PARTICIPANTS (REQ-061, ARCH-104) -----
     *
     * dave is on MENTIONS, so an ordinary channel message leaves him out. A
     * reply in a thread he is IN must reach him anyway: participants are
     * notified per their level, "independent of whether they were @mentioned".
     *
     * Participation is derived, never stored — you are in a thread if you wrote
     * its root or any reply — with thread_follows carrying only overrides. All
     * four of those rules are exercised below against the same user, so a change
     * to any one of them fails here. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        char sql[512];
        /* A root dave wrote, and a reply from alice under it. */
        snprintf(sql, sizeof sql,
                 "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms)"
                 " VALUES(5000,1,%llu,'root',1);"
                 "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,parent_id)"
                 " VALUES(5001,1,%llu,'reply',2,5000);",
                 (unsigned long long)dave, (unsigned long long)alice);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }

    /* He wrote the root, so the reply reaches him. */
    n = ocd_push_collect(rdb, 1, alice, 5001, 5000, 100, (uint64_t)100 * 60000ull, t, 8);
    saw_d = 0; saw_c = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(t[i].token, "tok-dave") == 0)  saw_d = 1;
        if (strcmp(t[i].token, "tok-carol") == 0) saw_c = 1;
    }
    CHECK(saw_d);
    /* And mute still wins over participation: carol is in the channel and
     * muted, and nothing pierces mute (REQ-137). */
    CHECK(!saw_c);

    /* The SAME message with no root is an ordinary send, and he is out again —
     * so this is the thread branch doing the work, not the message. */
    n = ocd_push_collect(rdb, 1, alice, 5001, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    saw_d = 0;
    for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-dave") == 0) saw_d = 1;
    CHECK(!saw_d);

    /* AN EXPLICIT UNFOLLOW OUTRANKS HAVING WRITTEN IN IT. This is the rule most
     * easily lost by writing the predicate as a plain OR, and it is the whole
     * meaning of "turn off replies" for the person most likely to press it. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        char sql[256];
        snprintf(sql, sizeof sql,
                 "INSERT INTO thread_follows(user_id,root_id,channel_id,state)"
                 " VALUES(%llu,5000,1,0);", (unsigned long long)dave);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }
    n = ocd_push_collect(rdb, 1, alice, 5001, 5000, 100, (uint64_t)100 * 60000ull, t, 8);
    saw_d = 0;
    for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-dave") == 0) saw_d = 1;
    CHECK(!saw_d);

    /* And an explicit FOLLOW reaches someone who never wrote in it: the root is
     * reassigned to alice so dave is no longer a participant by derivation, and
     * only the override is left to carry him. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        char sql[256];
        snprintf(sql, sizeof sql,
                 "UPDATE thread_follows SET state=1 WHERE user_id=%llu AND root_id=5000;"
                 "UPDATE messages SET author_id=%llu WHERE id=5000;",
                 (unsigned long long)dave, (unsigned long long)alice);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }
    n = ocd_push_collect(rdb, 1, alice, 5001, 5000, 100, (uint64_t)100 * 60000ull, t, 8);
    saw_d = 0;
    for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-dave") == 0) saw_d = 1;
    CHECK(saw_d);

    /* FOLLOWING EVERY THREAD in the conversation (REQ-282) reaches him in a
     * thread he never wrote in and never followed; mute outranks it, and so
     * does an explicit unfollow of the one thread. The override row goes first,
     * so only the conversation's setting is left to carry him. */
    {
        static const struct { const char *sql; int pushed; } steps[] = {
            { "DELETE FROM thread_follows WHERE user_id=%llu AND root_id=5000;", 0 },
            { "UPDATE notification_prefs SET follow_threads=1 WHERE user_id=%llu AND channel_id=1;", 1 },
            { "UPDATE notification_prefs SET muted=1 WHERE user_id=%llu AND channel_id=1;", 0 },
            { "UPDATE notification_prefs SET muted=0 WHERE user_id=%llu AND channel_id=1;", 1 },
            { "INSERT INTO thread_follows(user_id,root_id,channel_id,state) VALUES(%llu,5000,1,0);", 0 },
        };
        for (size_t k = 0; k < sizeof steps / sizeof steps[0]; k++) {
            sqlite3 *wdb = NULL;
            CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
            ocd_migrate_functions(wdb);
            char sql[256];
            snprintf(sql, sizeof sql, steps[k].sql, (unsigned long long)dave);
            CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
            CHECK(sqlite3_changes(wdb) == 1);
            sqlite3_close(wdb);
            n = ocd_push_collect(rdb, 1, alice, 5001, 5000, 100, (uint64_t)100 * 60000ull, t, 8);
            saw_d = 0;
            for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-dave") == 0) saw_d = 1;
            CHECK(saw_d == steps[k].pushed);
        }
    }

    sqlite3_close(rdb);

    /* --- a PAUSE silences regardless of the window (REQ-278) --------
     * The window is periodic; a pause is one instant. At 01:40 bob is outside
     * his quiet hours and would be pushed — a pause has to reach him anyway,
     * which is the whole reason the two mechanisms both exist.
     *
     * The pause is stamped from the real clock, so the times below are the
     * day's own and may fall in bob's 10:00-11:00 quiet hours. His schedule is
     * turned off first: here only the pause may silence him. */
    {
        set_schedule_off(w, bob);
        ocd_job *sj = ocd_job_new(OCD_JOB_SET_SNOOZE, 0);
        sj->user_id = bob; sj->snooze_minutes = 60;
        ocd_dbwriter_submit(w, sj);
        ocd_dbres *sr = wait_result(w);
        CHECK(sr && sr->type == OCD_RES_SNOOZE && sr->snooze_until_ms > 0);
        uint64_t until = sr ? sr->snooze_until_ms : 0;
        ocd_dbres_free(sr);

        CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, until - 1000, t, 8);
        int saw_b2 = 0;
        for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-bob") == 0) saw_b2 = 1;
        CHECK(!saw_b2);                       /* paused: no push, window or not */

        /* One millisecond past the end it is over, with nothing having cleared
         * it — the stamp is enforced on READ, so there is no sweep to wait for. */
        n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, until + 1, t, 8);
        saw_b2 = 0;
        for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-bob") == 0) saw_b2 = 1;
        CHECK(saw_b2);
        sqlite3_close(rdb);

        /* Ending early is the same op with 0 minutes, not a second one. */
        sj = ocd_job_new(OCD_JOB_SET_SNOOZE, 0);
        sj->user_id = bob; sj->snooze_minutes = 0;
        ocd_dbwriter_submit(w, sj);
        sr = wait_result(w);
        CHECK(sr && sr->type == OCD_RES_SNOOZE && sr->snooze_until_ms == 0);
        ocd_dbres_free(sr);
        CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, until - 1000, t, 8);
        saw_b2 = 0;
        for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-bob") == 0) saw_b2 = 1;
        CHECK(saw_b2);
        sqlite3_close(rdb);
    }

    /* --- the SCHEDULE evaluates the recipient's LOCAL day (REQ-136) ---
     * The unit under test is the predicate, because the day boundary is where
     * this goes wrong: a UTC weekday puts a large part of the world's Friday
     * evening on Saturday, and no fixture would notice. */
    {
        /* Mode off: never quiet, whatever the hour. */
        CHECK(oct_notify_quiet(OCW_DND_OFF, 480, 1320, 0, 0, 0, 0, 30, 3) == 0);
        /* Every day, allowed 08:00-22:00: 09:00 notifies, 23:00 does not. */
        CHECK(oct_notify_quiet(OCW_DND_EVERY_DAY, 480, 1320, 0, 0, 0, 0, 540, 3) == 0);
        CHECK(oct_notify_quiet(OCW_DND_EVERY_DAY, 480, 1320, 0, 0, 0, 0, 1380, 3) == 1);
        /* Weekdays: the same window Monday to Friday, and silence at the weekend
         * whatever the hour — which is the case a single daily window could not
         * express and REQ-136 exists for. */
        CHECK(oct_notify_quiet(OCW_DND_WEEKDAYS, 480, 1320, 0, 0, 0, 0, 540, 1) == 0);
        CHECK(oct_notify_quiet(OCW_DND_WEEKDAYS, 480, 1320, 0, 0, 0, 0, 540, 0) == 1);  /* Sunday */
        CHECK(oct_notify_quiet(OCW_DND_WEEKDAYS, 480, 1320, 0, 0, 0, 0, 540, 6) == 1);  /* Saturday */
        /* Custom: this day's own window wins. */
        CHECK(oct_notify_quiet(OCW_DND_CUSTOM, 480, 1320, 1, 1, 600, 660, 630, 2) == 0);
        CHECK(oct_notify_quiet(OCW_DND_CUSTOM, 480, 1320, 1, 1, 600, 660, 700, 2) == 1);
        /* A day switched off is quiet all day, and a day with NO ROW is quiet
         * too: a custom schedule listing Monday to Friday is a statement about
         * the weekend as well, not an omission. */
        CHECK(oct_notify_quiet(OCW_DND_CUSTOM, 480, 1320, 1, 0, 600, 660, 630, 2) == 1);
        CHECK(oct_notify_quiet(OCW_DND_CUSTOM, 480, 1320, 0, 0, 0, 0, 630, 2) == 1);
        /* A window that wraps midnight (a night shift) still reads as one range. */
        CHECK(oct_notify_quiet(OCW_DND_EVERY_DAY, 1320, 480, 0, 0, 0, 0, 60, 3) == 0);
        CHECK(oct_notify_quiet(OCW_DND_EVERY_DAY, 1320, 480, 0, 0, 0, 0, 720, 3) == 1);
    }

    /* --- the notify decision is ONE function, and these pin its ORDER ---
     * (REQ-135, REQ-137, ARCH-89.) The push query below exercises the same
     * precedence against real rows; this exercises the shared statement of it
     * that a client's toast gate feeds, where the order is exactly the part
     * that had drifted. Arguments read:
     *   (own, muted, muted_author, vip, level, mentioned, keyword,
     *    thread_reply, quiet, paused). */
    {
        /* Plain traffic: ALL notifies, NONE does not, MENTIONS needs a reason. */
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_ALL, 0, 0, 0, 0, 0) == 1);
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_NONE, 0, 0, 0, 0, 0) == 0);
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_MENTIONS, 0, 0, 0, 0, 0) == 0);
        /* At MENTIONS an @-mention and a keyword hit are the same event:
         * REQ-135 makes keywords part of the level, not a separate switch. */
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_MENTIONS, 1, 0, 0, 0, 0) == 1);
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_MENTIONS, 0, 1, 0, 0, 0) == 1);
        /* And so is a reply in a thread you are in (REQ-061): participants are
         * notified per their level, "independent of whether they were
         * @mentioned" — the same shape keywords have, one input further. */
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_MENTIONS, 0, 0, 1, 0, 0) == 1);
        /* But it satisfies the LEVEL rather than bypassing anything: NONE still
         * passes nothing, mute still wins, and the schedule still silences. */
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_NONE,     0, 0, 1, 0, 0) == 0);
        CHECK(oct_notify_decide(0, 1, 0, 0, OCW_NOTIFY_MENTIONS, 0, 0, 1, 0, 0) == 0);
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_MENTIONS, 0, 0, 1, 1, 0) == 0);
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_MENTIONS, 0, 0, 1, 0, 1) == 0);
        /* Your own reply is still not news. */
        CHECK(oct_notify_decide(1, 0, 0, 0, OCW_NOTIFY_MENTIONS, 0, 0, 1, 0, 0) == 0);
        /* NONE means none: a mention does not pierce it. Only a person does. */
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_NONE, 1, 1, 0, 0, 0) == 0);
        CHECK(oct_notify_decide(0, 0, 0, 1, OCW_NOTIFY_NONE, 0, 0, 0, 0, 0) == 1);
        /* Nor is the workspace's notice: its callers pass it as `own`. */
        CHECK(oct_notify_decide(1, 0, 0, 1, OCW_NOTIFY_ALL, 1, 0, 0, 0, 0) == 0);
        /* Your own message is not news, whoever you are to yourself. */
        CHECK(oct_notify_decide(1, 0, 0, 1, OCW_NOTIFY_ALL, 1, 1, 0, 0, 0) == 0);
        /* Mute is absolute (REQ-137): not even a priority person pierces it. */
        CHECK(oct_notify_decide(0, 1, 0, 1, OCW_NOTIFY_ALL, 1, 1, 0, 0, 0) == 0);
        /* A muted person reaches you by nothing: not ALL, not a mention or a
         * keyword, not a reply in your thread, not being a priority person too.
         * The same message from anyone else does. */
        CHECK(oct_notify_decide(0, 0, 1, 0, OCW_NOTIFY_ALL, 0, 0, 0, 0, 0) == 0);
        CHECK(oct_notify_decide(0, 0, 1, 0, OCW_NOTIFY_MENTIONS, 1, 1, 1, 0, 0) == 0);
        CHECK(oct_notify_decide(0, 0, 1, 1, OCW_NOTIFY_ALL, 1, 1, 1, 0, 0) == 0);
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_MENTIONS, 1, 1, 1, 0, 0) == 1);
        /* A priority person pierces the schedule and the pause alike:
         * both say WHEN, and a priority person is a WHO. */
        CHECK(oct_notify_decide(0, 0, 0, 1, OCW_NOTIFY_MENTIONS, 0, 0, 0, 1, 1) == 1);
        /* For everyone else the schedule and the pause each silence
         * everything, a mention included (REQ-136, REQ-278). */
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_ALL, 0, 0, 0, 1, 0) == 0);
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_ALL, 0, 0, 0, 0, 1) == 0);
        CHECK(oct_notify_decide(0, 0, 0, 0, OCW_NOTIFY_MENTIONS, 1, 0, 0, 0, 1) == 0);
    }

    /* --- a PRIORITY person pierces the level and the pause (REQ-135) --------
     * dave is set to mentions-only below; a message naming nobody would not
     * reach him. Making alice a priority person must, because a level says WHEN
     * and this says WHO — while a MUTE still wins, which is the deliberate limit
     * and the reason carol stays silent throughout.
     */
    set_level(w, dave, 1, OCW_NOTIFY_MENTIONS);
    {
        ocd_job *pj = ocd_job_new(OCD_JOB_SET_PRIORITY, 0);
        pj->user_id = dave;
        pj->pri_people = calloc(1, sizeof *pj->pri_people);
        pj->pri_people[0] = alice; pj->n_pri_people = 1;
        ocd_dbwriter_submit(w, pj);
        ocd_dbres *pr = wait_result(w);
        CHECK(pr && pr->type == OCD_RES_ALERT_PREFS && pr->al_n_people == 1);
        ocd_dbres_free(pr);
    }
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    { int saw_d3 = 0;
      for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-dave") == 0) saw_d3 = 1;
      CHECK(saw_d3); }
    sqlite3_close(rdb);
    /* And through a pause, which is the other half of the same claim. */
    {
        ocd_job *sj = ocd_job_new(OCD_JOB_SET_SNOOZE, 0);
        sj->user_id = dave; sj->snooze_minutes = 60;
        ocd_dbwriter_submit(w, sj);
        ocd_dbres *sr = wait_result(w);
        uint64_t until = sr ? sr->snooze_until_ms : 0;
        ocd_dbres_free(sr);
        CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, until - 1000, t, 8);
        int saw_d4 = 0;
        for (int i = 0; i < n; i++) if (strcmp(t[i].token, "tok-dave") == 0) saw_d4 = 1;
        CHECK(saw_d4);
        sqlite3_close(rdb);
        sj = ocd_job_new(OCD_JOB_SET_SNOOZE, 0);
        sj->user_id = dave; sj->snooze_minutes = 0;
        ocd_dbwriter_submit(w, sj);
        ocd_dbres_free(wait_result(w));
    }
    /* Take the priority back, or the checks below inherit it. */
    {
        ocd_job *pj = ocd_job_new(OCD_JOB_SET_PRIORITY, 0);
        pj->user_id = dave; pj->n_pri_people = 0;
        ocd_dbwriter_submit(w, pj);
        ocd_dbres_free(wait_result(w));
    }

    set_level(w, dave, 1, OCW_NOTIFY_ALL);        /* restore for the checks below */
    CHECK(ocd_dbwriter_register_device_token(w, carol, OCW_PUSH_FCM, "tok-carol"));

    /* Prune dave's token; re-registering carol's (synchronous) flushes the FIFO
     * so the fire-and-forget prune has definitely applied. */
    ocd_dbwriter_prune_device_token(w, "tok-dave");
    CHECK(ocd_dbwriter_register_device_token(w, carol, OCW_PUSH_FCM, "tok-carol"));
    CHECK(token_count(path, "tok-dave") == 0);

    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    CHECK(n == 1);   /* dave pruned → only bob */
    if (n == 1) CHECK(strcmp(t[0].token, "tok-bob") == 0);
    sqlite3_close(rdb);

    /* Unregister bob's own token. */
    ocd_job *j = ocd_job_new(OCD_JOB_UNREGISTER_DEVICE_TOKEN, 0);
    j->user_id = bob; j->device_token = strdup("tok-bob");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_DEVICE_TOKEN_OK);
    ocd_dbres_free(r);
    CHECK(token_count(path, "tok-bob") == 0);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The GLOBAL default (REQ-134) and mute (REQ-137) as PUSH gates.
 *
 * Both were settings the daemon stored and then ignored when it decided whether to
 * ring a phone: the fallback level was hardcoded to ALL, so "only mention me"
 * applied to nothing but the channels you had touched individually, and a muted
 * channel at level ALL still pushed. */
static void test_default_and_mute(void) {
    const char *path = tpath("default.db");
    cleanup_db(path);
    static const char *const PEOPLE[] = { "d-alice", "d-bob", "d-carol" };
    uint64_t id[3];
    ocd_dbwriter *w = start_seeded(path, PEOPLE, 3, id);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t alice = id[0];
    uint64_t bob = id[1];
    uint64_t carol = id[2];
    CHECK(alice && bob && carol);
    CHECK(ocd_dbwriter_register_device_token(w, bob,   OCW_PUSH_APNS, "tok-b"));
    CHECK(ocd_dbwriter_register_device_token(w, carol, OCW_PUSH_APNS, "tok-c"));

    ocd_push_target t[8];
    sqlite3 *rdb = NULL;
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    CHECK(ocd_push_collect(rdb, 1, alice, 0, 0, 100, (uint64_t)100 * 60000ull, t, 8) == 2);   /* the default default is ALL */
    sqlite3_close(rdb);

    /* Bob sets his global default to MENTIONS, having no row for channel 1. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_NOTIFY_DEFAULT, 0);
        j->user_id = bob; j->notify_level = OCW_NOTIFY_MENTIONS;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_NOTIFY_PREFS);
        ocd_dbres_free(r);
    }
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    int n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    CHECK(n == 1 && strcmp(t[0].token, "tok-c") == 0);          /* bob is out */

    /* ... and a message that names him is in, through the same default. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        char sql[256];
        snprintf(sql, sizeof sql,
                 "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
                 " VALUES(9001,1,%llu,0,0,5,1);", (unsigned long long)bob);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }
    CHECK(ocd_push_collect(rdb, 1, alice, 9001, 0, 100, (uint64_t)100 * 60000ull, t, 8) == 2);
    sqlite3_close(rdb);

    /* An explicit per-channel row still OVERRIDES the default, in both directions. */
    set_level(w, bob, 1, OCW_NOTIFY_ALL);
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    CHECK(ocd_push_collect(rdb, 1, alice, 0, 0, 100, (uint64_t)100 * 60000ull, t, 8) == 2);
    sqlite3_close(rdb);

    /* Mute wins over the level: carol is at ALL and hears nothing. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_MUTE, 0);
        j->user_id = carol; j->channel_id = 1; j->hook_disabled = 1;   /* the mute flag */
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        ocd_dbres_free(r);
    }
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    CHECK(n == 1 && strcmp(t[0].token, "tok-b") == 0);
    /* ... not even for a message that names her: mute means mute. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        char sql[256];
        snprintf(sql, sizeof sql,
                 "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
                 " VALUES(9002,1,%llu,0,0,5,1);", (unsigned long long)carol);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }
    n = ocd_push_collect(rdb, 1, alice, 9002, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    CHECK(n == 1 && strcmp(t[0].token, "tok-b") == 0);
    sqlite3_close(rdb);

    /* A mute for a set time (REQ-137): carol is left out before its instant
     * and in after it, whether or not the sweep has run. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_MUTE, 0);
        j->user_id = carol; j->channel_id = 1; j->hook_disabled = 1; j->snooze_minutes = 60;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    {
        CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        sqlite3_stmt *q = NULL;
        uint64_t until = 0;
        char sql[160];
        snprintf(sql, sizeof sql, "SELECT muted_until_ms FROM notification_prefs WHERE user_id=%llu AND channel_id=1;",
                 (unsigned long long)carol);
        if (sqlite3_prepare_v2(rdb, sql, -1, &q, NULL) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW)
            until = (uint64_t)sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
        CHECK(until > 0);
        n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, until - 1000, t, 8);
        CHECK(n == 1 && strcmp(t[0].token, "tok-b") == 0);            /* carol still muted */
        n = ocd_push_collect(rdb, 1, alice, 0, 0, 100, until + 1000, t, 8);
        CHECK(n == 2);                                                 /* and after: in */
        sqlite3_close(rdb);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- the gateway: full notify -> relay -> prune round-trip ------------------ */

static void test_notify_roundtrip(void) {
    const char *path = tpath("rt.db");
    static const char *const PEOPLE[] = { "alice", "bob" };
    uint64_t id[2];
    ocd_dbwriter *w = start_seeded(path, PEOPLE, 2, id);
    CHECK(w != NULL);
    if (!w) { return; }
    uint64_t alice = id[0];
    uint64_t bob = id[1];
    CHECK(alice && bob);
    CHECK(ocd_dbwriter_register_device_token(w, bob, OCW_PUSH_APNS, "tok-bob-rt"));

    /* The gateway reports bob's token stale, so the emitter prunes it. */
    static fake_http gw;
    fake_http_install(&gw, NULL, 0, (fake_http_answer){ 200, "Content-Type: application/json\r\n",
                                                         "{\"staleTokens\":[\"tok-bob-rt\"]}" });

    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);

    /* Plain http anywhere but loopback is refused at start, before any send. */
    ocd_push *bad = ocd_push_new(path, w, "http://127.0.0.2:9/api", aud, pk);
    CHECK(bad == NULL);
    if (bad) ocd_push_stop(bad);

    ocd_push *p = ocd_push_new(path, w, "https://push.example/api", aud, pk);
    CHECK(p != NULL);
    if (p) {
        ocd_push_notify(p, 1, alice, 0, 0);   /* alice sent → bob should be notified */
        CHECK(gw.seen == 0);                  /* queued, and nothing sent until the step */
        CHECK(ocd_push_step(p, ocs_clock_wall_ms()) == 1);
        ocd_push_stop(p);
    }
    CHECK(gw.seen == 1);
    CHECK(gw.sig[0][0] != '\0');
    CHECK(strcmp(gw.path[0], OCW_CENTRAL_PUSH_NOTIFY) == 0 && strstr(gw.body[0], "\"token\":\"tok-bob-rt\"") != NULL);
    fake_http_remove();

    /* The prune the emitter queued on the writer, run: the token is gone. */
    if (p) {
        ocd_dbwriter_seam_run(w);
        CHECK(token_count(path, "tok-bob-rt") == 0);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- a keyword hit is one person's, not an audience --------------------------
 *
 * REQ-135 puts keywords inside the MENTIONS level and stores a hit in the
 * `mentions` table with kind 4 (ARCH-103, SCHEMA §3q), so the push gate, the
 * activity feed and the reader's highlight all keep working unchanged. The gate
 * used to read "kind <> 0" as "a broadcast audience", which made one person's
 * private term an @channel: every MENTIONS-level member of the channel was
 * pushed because somebody else's word appeared in the message.
 *
 * Nothing in the tree could see it. The row is real, the level is real, and the
 * query is self-consistent — it just answers a question nobody asked. */
static void test_keyword_is_not_a_broadcast(void) {
    const char *path = tpath("keyword.db");
    cleanup_db(path);
    static const char *const PEOPLE[] = { "alice", "bob", "carol" };
    uint64_t id[3];
    ocd_dbwriter *w = start_seeded(path, PEOPLE, 3, id);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t alice = id[0];
    uint64_t bob = id[1];
    uint64_t carol = id[2];
    CHECK(alice && bob && carol);
    CHECK(ocd_dbwriter_register_device_token(w, bob,   OCW_PUSH_APNS, "tok-bob"));
    CHECK(ocd_dbwriter_register_device_token(w, carol, OCW_PUSH_APNS, "tok-carol"));

    /* Both on MENTIONS: neither wants the channel's ordinary traffic. */
    set_level(w, bob,   1, OCW_NOTIFY_MENTIONS);
    set_level(w, carol, 1, OCW_NOTIFY_MENTIONS);

    /* CAROL's keyword matched this message. Bob's did not, and he is not named. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        char sql[256];
        snprintf(sql, sizeof sql,
                 "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
                 " VALUES(7001,1,%llu,4,0,6,1);", (unsigned long long)carol);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }

    sqlite3 *rdb = NULL;
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    ocd_push_target t[8];
    int n = ocd_push_collect(rdb, 1, alice, 7001, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    int saw_bob = 0, saw_carol = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(t[i].token, "tok-bob")   == 0) saw_bob = 1;
        if (strcmp(t[i].token, "tok-carol") == 0) saw_carol = 1;
    }
    CHECK(saw_carol);       /* her term, her notification */
    CHECK(!saw_bob);        /* not his, and not the channel's */
    CHECK(n == 1);

    /* The real broadcasts still are broadcasts — the fix names kinds 1/2/3
     * rather than widening to "not 0", so this must not have been narrowed
     * into silence. */
    {
        sqlite3 *wdb = NULL;
        CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
        ocd_migrate_functions(wdb);   /* what the search index's triggers call */
        CHECK(sqlite3_exec(wdb,
            "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
            " VALUES(7002,1,NULL,2,0,8,1);", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(wdb);
    }
    n = ocd_push_collect(rdb, 1, alice, 7002, 0, 100, (uint64_t)100 * 60000ull, t, 8);
    CHECK(n == 2);          /* @channel reaches both */

    sqlite3_close(rdb);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A call invitation (REQ-302): the invitee's phones and nobody else's, as a
 * mention of them -- so the MENTIONS level lets it through, mute and quiet hours
 * silence it -- and a body that says it is a call and still names nothing. */
static void test_call_invite(void) {
    const char *path = tpath("call.db");
    cleanup_db(path);
    static const char *const PEOPLE[] = { "c-alice", "c-bob", "c-carol" };
    uint64_t id[3];
    ocd_dbwriter *w = start_seeded(path, PEOPLE, 3, id);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t alice = id[0];
    uint64_t bob = id[1];
    uint64_t carol = id[2];
    CHECK(alice && bob && carol);
    CHECK(ocd_dbwriter_register_device_token(w, bob,   OCW_PUSH_APNS, "tok-cb"));
    CHECK(ocd_dbwriter_register_device_token(w, carol, OCW_PUSH_FCM,  "tok-cc"));
    set_level(w, bob, 1, OCW_NOTIFY_MENTIONS);

    ocd_push_target t[8];
    sqlite3 *rdb = NULL;
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    /* bob invited: his phone only, though his level is MENTIONS and carol's ALL. */
    int n = ocd_push_collect_call(rdb, 1, alice, bob, (uint64_t)100 * 60000ull, t, 8);
    CHECK(n == 1 && strcmp(t[0].token, "tok-cb") == 0);
    CHECK(ocd_push_collect_call(rdb, 1, alice, 0, (uint64_t)100 * 60000ull, t, 8) == 0);
    sqlite3_close(rdb);

    /* Quiet hours silence it; so does a mute, which nothing pierces. */
    set_quiet(w, bob, 60, 120);
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    CHECK(ocd_push_collect_call(rdb, 1, alice, bob, (uint64_t)100 * 60000ull, t, 8) == 0);
    CHECK(ocd_push_collect_call(rdb, 1, alice, bob, (uint64_t)200 * 60000ull, t, 8) == 1);
    sqlite3_close(rdb);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_MUTE, 0);
        j->user_id = bob; j->channel_id = 1; j->hook_disabled = 1;   /* muted */
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    CHECK(ocd_push_collect_call(rdb, 1, alice, bob, (uint64_t)200 * 60000ull, t, 8) == 0);
    sqlite3_close(rdb);
    ocd_dbwriter_stop(w);

    char body[512];
    CHECK(ocd_push_build_body_kind(7, 1, t, 1, body, sizeof body) == 0);
    CHECK(strstr(body, "\"kind\":\"call\"") && strstr(body, "\"channelId\":\"7\"") && !strstr(body, "c-alice"));
    CHECK(ocd_push_build_body_kind(7, 0, t, 1, body, sizeof body) == 0 && !strstr(body, "kind"));
    /* A reminder come due says so, and still nothing of the message (REQ-283). */
    CHECK(ocd_push_build_body_kind(7, OCD_PUSH_KIND_REMINDER, t, 1, body, sizeof body) == 0);
    CHECK(strstr(body, "\"kind\":\"reminder\"") && !strstr(body, "\"kind\":\"call\""));
    cleanup_db(path);
}

/* Enrollment and push carry signed requests: https, or plain http to loopback
 * for a test's fake. Plain http elsewhere stops the boot (ARCH-84, ARCH-85). */
static void test_transport_config(void) {
    char err[256];
    const char *names[2] = { "OPENCHIME_PUSH_URL", "OPENCHIME_ENROLL_URL" };
    for (int i = 0; i < 2; i++) {
        setenv(names[i], "http://push.example.com/api", 1);
        CHECK(ocd_config_load(err, sizeof err) != 0 && strstr(err, names[i]) != NULL);
        setenv(names[i], "http://10.0.0.5:8080/api", 1);
        CHECK(ocd_config_load(err, sizeof err) != 0);
        setenv(names[i], "http://127.0.0.1:9/api", 1);
        CHECK(ocd_config_load(err, sizeof err) == 0);
        setenv(names[i], "https://push.example.com/api", 1);
        /* https is the transport; development mode (the tests') additionally
         * refuses to ENROL anywhere but loopback, so for that name the https
         * form is refused with that reason, not the transport's. */
        if (i == 0) CHECK(ocd_config_load(err, sizeof err) == 0);
        else CHECK(ocd_config_load(err, sizeof err) != 0 && strstr(err, "loopback") != NULL);
        unsetenv(names[i]);
    }
    CHECK(ocd_config_load(err, sizeof err) == 0);
}

int run_push_tests(void) {
    printf("test_push: DND window (incl wrap-around), recipient collect "
           "(level/DND/author gating), ARCH-85 sign+verify, contentless body, "
           "global default + mute as push gates, "
           "a keyword hit that is one person's and not an audience, "
           "device-token register/unregister/prune, notify->relay->prune round-trip, "
           "a call invitation to its invitee alone\n");
    test_dnd();
    test_build_body();
    test_sign_verify();
    test_collect();
    test_default_and_mute();
    test_keyword_is_not_a_broadcast();
    test_notify_roundtrip();
    test_call_invite();
    test_transport_config();
    oc_test_rmtree(g_dir);
    return failures;
}
