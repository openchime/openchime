/* The push path's recipient collect (ocd_push_collect) and the client's toast
 * decision, swept against the one shared evaluator (oct_notify_decide) over
 * every state the push path can express: the nightly suite, for its volume. */
#include "check.h"
#include "testenv.h"
#include "ocd/push.h"
#include "oct/notify.h"
#include "ocd/dbwriter.h"
#include "ocd/migrate.h"
#include "ocw/protocol.h"
#include "oca/model.h"
#include "oca/event.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char g_dir[512];
static const char *tpath(const char *name) {
    static char ring[4][700];
    static int at;
    if (!g_dir[0] && oc_test_mkdtemp("push_parity", g_dir, sizeof g_dir) != 0) g_dir[0] = '\0';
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

static ocd_dbres *wait_result(ocd_dbwriter *w) {
    ocd_dbres *r = NULL;
    (void)WAIT_UNTIL((r = ocd_dbwriter_next_result(w)) != NULL);
    return r;
}

static void set_level(ocd_dbwriter *w, uint64_t user_id, uint64_t channel_id, uint8_t level) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_NOTIFY_PREF, 0);
    j->user_id = user_id; j->channel_id = channel_id; j->notify_level = level;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    ocd_dbres_free(r);
}


/* --- the daemon and the evaluator, swept against each other ------------------
 *
 * The point of the single evaluator is that ONE function decides, so the way to
 * prove it is not a list of cases somebody thought of — that is how the two copies drifted in
 * the first place, each passing its own tests. This sweeps every combination of
 * the seven inputs the push path can express (mute x level x priority x mention
 * x keyword x schedule x pause: 2*3*2*2*2*2 = 192 states), sets each one up in
 * the database, and requires ocd_push_collect's answer to equal
 * oct_notify_decide's for the same inputs.
 *
 * `thread_reply` is the eighth, and it IS swept — by building the message rows it
 * is derived from (a root bob wrote, and a reply to it) rather than by setting a
 * flag, which is the only way to sweep something the daemon derives. That
 * doubles the sweep to 384.
 *
 * THREE answers are compared, not two. The daemon's SQL, the shared rule, and —
 * because a thread reply now reaches the desktop too (REQ-061) — the CLIENT's
 * own path, fed the participation byte the daemon just computed. The client is
 * the reason the byte exists, so a sweep that stopped at the daemon would prove
 * agreement between the two halves that never disagreed.
 *
 * A BYSTANDER sits in the channel for every one of those states: on MENTIONS,
 * never named, never a priority person, with no term of their own. Nothing in
 * the sweep is about them, which is the point — every state is also a test that
 * one recipient's settings do not become somebody else's notification. Without
 * them the sweep passed against the query that read a keyword row as an
 * audience, because with a single recipient a row addressed to that recipient
 * answers the same either way. That is the shape of the bug this whole change
 * is about, and a sweep that cannot see it is agreement by coincidence. */
/* Drive the CLIENT's thread-reply path for one state and report whether it would
 * raise a toast.
 *
 * The client is given exactly what the wire gives it: the participation byte the
 * daemon computed for this recipient, and a body. Everything else is the
 * client's own state, set the way the server's frames would have set it — which
 * is the point of comparing it against the same rule the daemon asked. `own` is
 * not swept: the model refuses to queue a reply the user wrote, so passing one
 * here would test nothing the model would ever see. */
static int client_would_toast(uint64_t me, uint64_t author,
                              uint64_t message_id, uint64_t root_id, int participant,
                              int muted, int muted_author, unsigned level, int vip,
                              int mentioned, int keyword, int quiet, int paused) {
    oca_model m; oca_model_init(&m);
    m.user_id = me;
    if (muted_author) { m.n_muted_users = 1; m.muted_users[0] = author; }

    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = me; e.body = strdup("bob"); oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 1; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("general"); e.server_time = 10;
    oca_model_apply(&m, &e);

    oca_channel *c = oca_model_channel(&m, 1);
    if (!c) { oca_model_free(&m); return -1; }
    c->muted = (uint8_t)muted;
    c->notify_level = (uint8_t)level;
    if (vip) { m.n_pri_people = 1; m.pri_people[0] = author; }
    if (keyword) { m.n_kw_terms = 1; snprintf(m.kw_terms[0], sizeof m.kw_terms[0], "%s", "widget"); }

    /* The body carries the mention and the keyword, because the client resolves
     * both from text (REQ-221) rather than being handed flags — the same
     * scanners the daemon wrote its `mentions` rows with. */
    char body[128];
    snprintf(body, sizeof body, "%s%s reply text",
             mentioned ? "@bob " : "", keyword ? "widget " : "");

    memset(&e, 0, sizeof e);
    e.type = OCA_EV_THREAD_REPLY;
    e.channel_id = 1; e.parent_id = root_id; e.message_id = message_id;
    e.author_id = author; e.server_time = 100; e.count = 1;
    e.participant = (uint8_t)participant;
    e.body = strdup(body);
    oca_model_apply(&m, &e);
    free(e.body);

    oca_thread_notice out[OCA_MAX_THREAD_NOTICES];
    size_t n = oca_model_thread_notify_take(&m, quiet, paused, out, OCA_MAX_THREAD_NOTICES);
    oca_model_free(&m);
    return n > 0;
}

static void test_collect_matches_evaluator(void) {
    const char *path = tpath("parity.db");
    cleanup_db(path);
    ocd_dbwriter *w = ocd_dbwriter_start(path);
    if (w) ocd_dbwriter_seam_set_pw_mem(w, 2048);   /* a cheap Argon2id for tests */
    CHECK(w != NULL);
    if (!w) return;

    uint64_t alice = ocd_dbwriter_register_local(w, "alice", "pw", OCW_ROLE_OWNER,  2048);
    uint64_t bob   = ocd_dbwriter_register_local(w, "bob",   "pw", OCW_ROLE_MEMBER, 2048);
    uint64_t zoe   = ocd_dbwriter_register_local(w, "zoe",   "pw", OCW_ROLE_MEMBER, 2048);
    CHECK(alice && bob && zoe);
    CHECK(ocd_dbwriter_register_device_token(w, bob, OCW_PUSH_APNS, "tok-bob"));
    CHECK(ocd_dbwriter_register_device_token(w, zoe, OCW_PUSH_APNS, "tok-zoe"));
    set_level(w, zoe, 1, OCW_NOTIFY_MENTIONS);       /* the bystander, permanently */
    ocd_dbwriter_stop(w);        /* the rest is set directly, one state per pass */

    /* tz_offset_min 0 and this instant put the recipient's local clock at
     * 00:40 on a Thursday, which the allow-window below excludes. */
    const uint64_t now_ms = (uint64_t)100 * 60000ull;
    const int allow_start = 600, allow_end = 660;   /* 10:00-11:00 */

    sqlite3 *wdb = NULL;
    CHECK(sqlite3_open(path, &wdb) == SQLITE_OK);
    ocd_migrate_functions(wdb);   /* what the search index's triggers call */

    /* The thread the swept replies hang off: bob wrote the root, so he is a
     * participant by derivation (ARCH-104) and zoe is not. Written once — the
     * predicate reads message rows, and the rows do not change per state. */
    const uint64_t root = 800000ull;
    {
        char sql[512];
        snprintf(sql, sizeof sql,
            "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) "
            "VALUES(%llu,1,%llu,'the root',1);",
            (unsigned long long)root, (unsigned long long)bob);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
    }

    int idx = 0, mismatches = 0, notified = 0, client_mismatches = 0;
    for (int thread = 0; thread < 2; thread++)
    for (int muted = 0; muted < 2; muted++)
    for (int mauthor = 0; mauthor < 2; mauthor++)
    for (unsigned level = 0; level < 3; level++)
    for (int vip = 0; vip < 2; vip++)
    for (int mentioned = 0; mentioned < 2; mentioned++)
    for (int keyword = 0; keyword < 2; keyword++)
    for (int quiet = 0; quiet < 2; quiet++)
    for (int paused = 0; paused < 2; paused++) {
        uint64_t msg = 900000ull + (uint64_t)idx++;
        char sql[1024];
        /* In the thread half the swept message is a real reply to that root, so
         * `thread_reply` is derived exactly as it is in production. In the other
         * half no row is written and root_id is 0, which is what an ordinary
         * channel send means. */
        if (thread) {
            snprintf(sql, sizeof sql,
                "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,parent_id) "
                "VALUES(%llu,1,%llu,'a reply',2,%llu);",
                (unsigned long long)msg, (unsigned long long)alice,
                (unsigned long long)root);
            CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        }
        snprintf(sql, sizeof sql,
            "DELETE FROM notification_prefs WHERE user_id=%llu AND channel_id=1;"
            "INSERT INTO notification_prefs(user_id,channel_id,level,muted) VALUES(%llu,1,%u,%d);"
            "DELETE FROM priority_people WHERE user_id=%llu;"
            "DELETE FROM muted_users WHERE user_id=%llu;"
            "UPDATE users SET dnd_mode=%d, allow_start_min=%d, allow_end_min=%d,"
            "                 dnd_until_ms=%llu, tz_offset_min=0 WHERE id=%llu;",
            (unsigned long long)bob,
            (unsigned long long)bob, level, muted,
            (unsigned long long)bob,
            (unsigned long long)bob,
            quiet ? OCW_DND_EVERY_DAY : OCW_DND_OFF, allow_start, allow_end,
            (unsigned long long)(paused ? now_ms + 60000ull : 0ull),
            (unsigned long long)bob);
        CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        if (vip) {
            snprintf(sql, sizeof sql,
                "INSERT INTO priority_people(user_id,person_id) VALUES(%llu,%llu);",
                (unsigned long long)bob, (unsigned long long)alice);
            CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        }
        if (mauthor) {   /* bob has muted alice, the author */
            snprintf(sql, sizeof sql,
                "INSERT INTO muted_users(user_id,muted_id,created_at_ms) VALUES(%llu,%llu,1);",
                (unsigned long long)bob, (unsigned long long)alice);
            CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        }
        if (mentioned) {
            snprintf(sql, sizeof sql,
                "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
                " VALUES(%llu,1,%llu,0,0,4,1);",
                (unsigned long long)msg, (unsigned long long)bob);
            CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        }
        if (keyword) {
            snprintf(sql, sizeof sql,
                "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
                " VALUES(%llu,1,%llu,4,0,6,1);",
                (unsigned long long)msg, (unsigned long long)bob);
            CHECK(sqlite3_exec(wdb, sql, NULL, NULL, NULL) == SQLITE_OK);
        }

        sqlite3 *rdb = NULL;
        CHECK(sqlite3_open_v2(path, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        ocd_push_target t[8];
        int n = ocd_push_collect(rdb, 1, alice, msg, thread ? root : 0, 100, now_ms, t, 8);
        sqlite3_close(rdb);

        /* What the shared rule says, from the same inputs. The schedule is
         * asked of the shared evaluator too, rather than restated as `quiet`,
         * so this pins the daemon's clock arithmetic as well as its order. */
        int want_quiet = oct_notify_quiet(quiet ? OCW_DND_EVERY_DAY : OCW_DND_OFF,
                                         allow_start, allow_end,
                                         0, 0, 0, 0,
                                         (int)((now_ms / 60000) % 1440),
                                         (int)((((now_ms / 60000) / 1440) + 4) % 7));
        int want = oct_notify_decide(0, muted, mauthor, vip, level,
                                    mentioned, keyword, thread, want_quiet, paused);
        /* Bob if and only if the rule says so, and the bystander never. */
        int got_bob = 0, got_zoe = 0;
        for (int i = 0; i < n; i++) {
            if (strcmp(t[i].token, "tok-bob") == 0) got_bob = 1;
            if (strcmp(t[i].token, "tok-zoe") == 0) got_zoe = 1;
        }
        if (got_bob != want || got_zoe || n != want) {
            mismatches++;
            printf("  parity: thread=%d muted=%d mauthor=%d level=%u vip=%d men=%d kw=%d quiet=%d paused=%d"
                   " -> bob %d (rule says %d), bystander %d, total %d\n",
                   thread, muted, mauthor, level, vip, mentioned, keyword, quiet, paused,
                   got_bob, want, got_zoe, n);
        }

        /* The THIRD answer: the desktop's. A thread reply reaches it through a
         * different path from a channel message — the model is TOLD it is a
         * participant (ARCH-104) and queues the reply, because no scroll it
         * keeps contains one — so the client is driven the way the wire drives
         * it, with the byte the daemon just computed, and asked what it would
         * raise. Bob is the recipient here, so the model is bob's. */
        if (thread) {
            int client_says = client_would_toast(bob, alice, msg, root, got_bob,
                                                 muted, mauthor, level, vip, mentioned, keyword,
                                                 want_quiet, paused);
            if (client_says != want) {
                client_mismatches++;
                printf("  client parity: muted=%d level=%u vip=%d men=%d kw=%d "
                       "quiet=%d paused=%d -> toast %d (rule says %d)\n",
                       muted, level, vip, mentioned, keyword, quiet, paused,
                       client_says, want);
            }
        }
        notified += want;
    }
    sqlite3_close(wdb);

    CHECK(idx == 768);
    CHECK(mismatches == 0);
    CHECK(client_mismatches == 0);
    /* Both answers occur across the sweep: a rule that says no to everything
     * would otherwise agree with a collector that returns nothing. */
    CHECK(notified > 0 && notified < idx);
    cleanup_db(path);
}

int run_push_parity_tests(void) {
    printf("push_parity: collect and the client swept against the shared evaluator over all 192 states\n");
    test_collect_matches_evaluator();
    if (g_dir[0]) oc_test_rmtree(g_dir);
    return failures;
}
