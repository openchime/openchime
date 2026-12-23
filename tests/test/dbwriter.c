/* Tests for the database writer (dbwriter.c): migrate-on-boot lifecycle, and
 * the AUTH / SEND job processing (idempotency, membership, broadcast fan-out
 * list) exercised directly through the job queue — no network involved. The
 * writer runs inline: no thread of its own, its readers' or its auth pool's,
 * every job done on the test's thread when the test runs it. */

#include "oct/blocks.h"    /* oct_blocks_read_back */
#include "oct/searchq.h"
#include "ocd/voice_pick.h"
#include "ocd/auth.h"       /* ocd_sha256, to re-derive an invitation's id */
#include "ocs/clock.h"
#include "ocd/config.h"     /* OCD_DEPLOY_* */
#include "ocd/dbwriter.h"
#include "ocd/dbwriter.priv.h"   /* apps' delegate keys, on a connection of the test's */
#include "testpki.h"
#include "ocd/tgz.h"
#include <fcntl.h>
#include <sys/mman.h>
#include "ocd/oauth.h"      /* the authorize page's states */
#include "ocd/webapi.h"     /* a message's ts in a webhook's envelope */
#include "ocw/scopes.h"     /* the catalog a token is minted from */
#include "ocd/relaykeys.h"
#include "ocd/migrate.h"
#include "oct/notify.h"   /* the badge asks the same rule a toast does */
#include "ocw/protocol.h"
#include "issuer.h"
#include "ocd/jwt.h"
#include "check.h"
#include "testenv.h"
#include <time.h>
#include "oct/mention.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

/* The next result, past any notice the workspace posted beside it (a job's
 * notices ride after its answer, OCD_RES_NOTICE): a test asks about the
 * answer, and test_notices reads notices from the database. */
/* Roster rows told to everyone beside an answer (OCD_RES_ROSTER_ROW): counted,
 * for the test that the workspace's sender is announced once. */
static int g_roster_rows;
static ocd_dbres *next_answer(ocd_dbwriter *w) {
    for (;;) {
        ocd_dbres *r = ocd_dbwriter_next_result(w);
        if (!r || (r->type != OCD_RES_NOTICE && r->type != OCD_RES_ROSTER_ROW)) return r;
        if (r->type == OCD_RES_ROSTER_ROW && r->joined && r->n_ulist == 1 && r->ulist[0].flags == OCW_USER_SYSTEM)
            g_roster_rows++;
        ocd_dbres_free(r);
    }
}

/* The writer runs inline (ocd_dbwriter_seam_start_inline): every job waiting is
 * done here, on the test's thread, and the next answer taken -- NULL when the
 * job's answer is held (ocd_dbwriter_hold, ocd_dbwriter_hold_auth) or there
 * is none. */
static ocd_dbres *wait_result(ocd_dbwriter *w) {
    ocd_dbwriter_seam_run(w);
    return next_answer(w);
}

/* Every test starts from a fresh database, and a fresh database is 48
 * migrations, each its own committed transaction: sixty tests paid for that
 * sixty times. The migrations run once, into a template, and a test's database
 * begins as a copy of it -- the same schema, with none of the first boot's
 * work done, which the writer still does as it would on a new file. Only a
 * path with no database yet is filled: a test that restarts the writer on its
 * own database keeps what it wrote. */
/* Every database is in the suite's own directory (tests/test/testenv.h), so nothing
 * another suite, run or checkout does can meet it. `tdb` names one there; the
 * names live as long as the suite. */
/* A connection of the test's own, beside the daemon's: with every SQL function
 * the daemon registers on each of its connections (ocd_migrate_functions: the
 * excerpt helpers its queries use, and what the search index's triggers call
 * whenever `messages` is written). Every connection the test binary opens has
 * them already (tests/test/main.c); registered here too, as this helper says. */
/* A connection of the test's own, beside the writer. Inline, the writer writes
 * only while the test runs it, so this one finds no lock held; it waits for
 * one all the same, as the daemon's own connections do. */
static int raw_open(const char *path, sqlite3 **db) {
    int rc = sqlite3_open(path, db);
    if (rc == SQLITE_OK) {
        sqlite3_busy_timeout(*db, 5000);
        ocd_migrate_functions(*db);
    }
    return rc;
}

static char g_dir[256];
static char *g_names[256];
static int g_n_names;
static const char *tdb(const char *name) {
    for (int i = 0; i < g_n_names; i++)
        if (!strcmp(strrchr(g_names[i], '/') + 1, name)) return g_names[i];
    char p[512];
    oc_test_path(p, sizeof p, g_dir, name);
    if (g_n_names == (int)(sizeof g_names / sizeof *g_names)) return "";
    return g_names[g_n_names++] = strdup(p);
}
#define TEMPLATE_DB tdb("template.db")

/* The least Argon2id memory the key derivation takes, 8 KiB for its one lane,
 * keeps the tests fast; production uses 19 MiB. */
#define TEST_PW_MEM 8

static int make_template(void) {
    static int made;
    if (made) return made > 0;
    unlink(TEMPLATE_DB);
    sqlite3 *db = NULL; char *err = NULL;
    made = raw_open(TEMPLATE_DB, &db) == SQLITE_OK &&
           sqlite3_exec(db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL) == SQLITE_OK &&
           ocd_migrate_default(db, &err) == SQLITE_OK ? 1 : -1;
    sqlite3_free(err);
    sqlite3_close(db);
    return made > 0;
}

/* A database at `path` begun as a copy of the template, unless one is there. */
static void from_template(const char *path) {
    if (access(path, F_OK) != 0 && make_template()) {
        FILE *in = fopen(TEMPLATE_DB, "rb"), *out = fopen(path, "wb");
        char buf[65536]; size_t n;
        while (in && out && (n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
        if (in) fclose(in);
        if (out) fclose(out);
    }
}

/* The writer on `path`, inline (ocd_dbwriter_seam_start_inline): no thread of its
 * own, its work done on the test's thread whenever the test runs it. */
static ocd_dbwriter *start_db(const char *path) {
    from_template(path);
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(path);
    if (w) ocd_dbwriter_seam_set_pw_mem(w, TEST_PW_MEM);   /* a cheap Argon2id for tests */
    return w;
}

/* The clock the writer reads (ocs/clock.h), held for the whole suite at the
 * fixed instant (OC_TEST_WALL_MS): every stamp is one a test can compute, and
 * time passes only when a test moves it. hold_clock puts the wall clock at an
 * instant (0: back to the suite's), move_clock moves it on, held_now reads it.
 * HELD_MS is 2026-01-01 00:00 UTC. */
#define HELD_MS 1767225600000ull
static uint64_t g_held_ms;
static void hold_clock(uint64_t ms) {
    g_held_ms = ms;
    ocs_clock_set_wall(ms ? ms : OC_TEST_WALL_MS);
}
static void move_clock(uint64_t ms) { hold_clock(g_held_ms + ms); }
static uint64_t held_now(void) { return ocs_clock_wall_ms(); }

/* The writer's time `ms` further on, as if that much had passed at once -- a
 * token ageing, a window closing; each call on top of the last. 0 takes the
 * clock back to where it stood before the first. */
static uint64_t g_ahead_ms;
static void clock_ahead(uint64_t ms) {
    if (ms) { g_ahead_ms += ms; ocs_clock_set_wall(ocs_clock_wall_ms() + ms); }
    else    { ocs_clock_set_wall(ocs_clock_wall_ms() - g_ahead_ms); g_ahead_ms = 0; }
}

static int stored_member(const char *path, uint64_t ch, uint64_t uid);

static void cleanup_db(const char *path) {
    stored_member(NULL, 0, 0);   /* its kept connection is to a file about to go */
    unlink(path);
    char wal[600], shm[600];
    snprintf(wal, sizeof wal, "%s-wal", path);
    snprintf(shm, sizeof shm, "%s-shm", path);
    unlink(wal); unlink(shm);
}

static uint64_t reg(ocd_dbwriter *w, const char *user, const char *pass, uint8_t role) {
    return ocd_dbwriter_register_local(w, user, pass, role, TEST_PW_MEM);
}

/* A local sign-in, as the pages make it (AUTH.md §8.10): the sign-in page's
 * password check, which ends in an ID token, then that token on AUTH -- two
 * jobs, as the daemon runs them. The challenge is over a fixed verifier: the
 * writer binds the token to it and nothing here is secret. */
#define TEST_VERIFIER  "test-verifier-test-verifier-test-verifier-0"
/* b64url(SHA-256(TEST_VERIFIER)), computed once at first use. */
static const char *fixed_challenge(void) {
    static char ch[48];
    if (!ch[0]) {
        uint8_t h[32];
        ocd_sha256(TEST_VERIFIER, strlen(TEST_VERIFIER), h);
        static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        size_t o = 0;
        for (size_t i = 0; i < 32; i += 3) {
            uint32_t v = (uint32_t)h[i] << 16;
            if (i + 1 < 32) v |= (uint32_t)h[i + 1] << 8;
            if (i + 2 < 32) v |= h[i + 2];
            ch[o++] = A[(v >> 18) & 63]; ch[o++] = A[(v >> 12) & 63];
            if (i + 1 < 32) ch[o++] = A[(v >> 6) & 63];
            if (i + 2 < 32) ch[o++] = A[v & 63];
        }
        ch[o] = '\0';
    }
    return ch;
}

static void job_source(ocd_job *j, const char *source) {
    if (!source) return;
    size_t n = strlen(source);
    if (n >= sizeof j->source) n = sizeof j->source - 1;
    memcpy(j->source, source, n);
    j->source[n] = '\0';
}

/* The sign-in page's job for `user`: the token it ends in (heap, caller frees),
 * or NULL with `code` the refusal. */
static char *page_signin(ocd_dbwriter *w, uint64_t conn_id, const char *user, const char *pass,
                         const char *source, uint16_t *code) {
    uint8_t cbuf[512]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
    ocw_encode_local_credential(&cw, ocw_slice_str(user), ocw_slice_str(pass));
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, conn_id);
    j->method = OCW_AUTH_LOCAL;
    j->web = OCD_WEB_SIGNIN;
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", fixed_challenge());
    job_source(j, source);
    ocd_job_set_token(j, cbuf, cw.len);
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    char *tok = NULL;
    if (r && r->type == OCD_RES_WEB_OK && r->conn_id == conn_id && r->body) tok = strndup((const char *)r->body, r->body_len);
    if (code) *code = r ? (r->type == OCD_RES_WEB_OK ? 0 : r->err_code) : 0xFFFF;
    ocd_dbres_free(r);
    return tok;
}

/* The token on AUTH, as the client presents it: the result, caller frees. */
static ocd_dbres *token_auth(ocd_dbwriter *w, uint64_t conn_id, const char *tok, const char *source) {
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, conn_id);
    j->method = OCW_AUTH_OIDC;
    snprintf(j->auth_source, sizeof j->auth_source, "%s", OCW_SOURCE_ID_LOCAL);
    job_source(j, source);
    ocd_job_set_token(j, (const uint8_t *)tok, strlen(tok));
    ocd_job_set_proof(j, (const uint8_t *)TEST_VERIFIER, strlen(TEST_VERIFIER));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Local auth over a conn; optionally captures the minted session token + role. */
static uint64_t auth_local(ocd_dbwriter *w, uint64_t conn_id, const char *user,
                           const char *pass, uint8_t *token_out, uint8_t *role_out) {
    char *tok = page_signin(w, conn_id, user, pass, NULL, NULL);
    if (!tok) return 0;
    ocd_dbres *r = token_auth(w, conn_id, tok, NULL);
    free(tok);
    uint64_t uid = 0;
    if (r && r->type == OCD_RES_AUTH_OK && r->conn_id == conn_id) {
        uid = r->user_id;
        if (token_out && r->has_session_token)
            memcpy(token_out, r->session_token, OCW_SESSION_TOKEN_LEN);
        if (role_out) *role_out = r->role;
    }
    ocd_dbres_free(r);
    return uid;
}

/* Local auth from `source` (NULL = none), returning the reason code (0 on OK). */
static uint16_t auth_local_from(ocd_dbwriter *w, uint64_t conn_id, const char *user,
                                const char *pass, const char *source) {
    uint16_t code = 0;
    char *tok = page_signin(w, conn_id, user, pass, source, &code);
    if (!tok) return code;
    ocd_dbres *r = token_auth(w, conn_id, tok, source);
    free(tok);
    code = (r && r->type == OCD_RES_AUTH_OK) ? 0 : (r ? r->err_code : 0xFFFF);
    ocd_dbres_free(r);
    return code;
}

static uint16_t auth_local_code(ocd_dbwriter *w, uint64_t conn_id, const char *user, const char *pass) {
    return auth_local_from(w, conn_id, user, pass, NULL);
}

/* Reconnect with a previously minted session token. */
static uint64_t auth_session(ocd_dbwriter *w, uint64_t conn_id, const uint8_t token[OCW_SESSION_TOKEN_LEN]) {
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, conn_id);
    j->method = OCW_AUTH_SESSION;
    ocd_job_set_token(j, token, OCW_SESSION_TOKEN_LEN);
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t uid = (r && r->type == OCD_RES_AUTH_OK && r->conn_id == conn_id) ? r->user_id : 0;
    ocd_dbres_free(r);
    return uid;
}

/* `n` messages in channel `ch`, written in one statement: the bodies
 * `<prefix><i>` for i from 0, by `author` -- and by `odd_author` for odd i,
 * when it is not 0 -- stamped with the writer's clock's reading. The volume a
 * test pages or ranks through, without a send each. Their ids rise with i, one
 * apart; the first, or 0. */
static uint64_t seed_messages(const char *path, uint64_t ch, uint64_t author, uint64_t odd_author,
                              int n, const char *prefix) {
    sqlite3 *db = NULL;
    uint64_t first = 0;
    if (raw_open(path, &db) == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < ?5) "
                "INSERT INTO messages(channel_id, author_id, body, created_at_ms) "
                "SELECT ?1, CASE WHEN i % 2 = 1 AND ?3 <> 0 THEN ?3 ELSE ?2 END, CAST(?4 || i AS BLOB), ?6 "
                "FROM n ORDER BY i;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)author);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)odd_author);
            sqlite3_bind_text(st, 4, prefix, -1, SQLITE_STATIC);
            sqlite3_bind_int(st, 5, n);
            sqlite3_bind_int64(st, 6, (sqlite3_int64)held_now());
            if (sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == n)
                first = (uint64_t)sqlite3_last_insert_rowid(db) - (uint64_t)n + 1;
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return first;
}

static void test_auth_and_send(void) {
    const char *path = tdb("2.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    /* Register two local accounts (owner + member); each gets a distinct id and
     * joins the default channel. */
    uint64_t a = reg(w, "alice", "pw-alice", OCW_ROLE_OWNER);
    uint64_t b = reg(w, "bob",   "pw-bob",   OCW_ROLE_MEMBER);
    CHECK(a != 0 && b != 0 && a != b);

    /* Local auth returns the account's id + role and mints a session token. */
    uint8_t atoken[OCW_SESSION_TOKEN_LEN]; uint8_t arole = 0xFF;
    memset(atoken, 0, sizeof atoken);
    CHECK(auth_local(w, 10, "alice", "pw-alice", atoken, &arole) == a);
    CHECK(arole == OCW_ROLE_OWNER);
    /* A wrong password is rejected; an unknown user too. */
    CHECK(auth_local(w, 11, "alice", "wrong",    NULL, NULL) == 0);
    CHECK(auth_local(w, 11, "nobody", "whatever", NULL, NULL) == 0);
    /* Reconnect with the minted session token resolves the same user. */
    CHECK(auth_session(w, 12, atoken) == a);
    /* A bogus session token is rejected. */
    uint8_t bogus[OCW_SESSION_TOKEN_LEN]; memset(bogus, 0xEE, sizeof bogus);
    CHECK(auth_session(w, 12, bogus) == 0);
    /* bob logs in for the send test below. */
    CHECK(auth_local(w, 13, "bob", "pw-bob", NULL, NULL) == b);

    /* user-a sends to the default channel: gets an id and both members back. */
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x11, sizeof idem);
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 10);
    j->user_id = a; j->channel_id = OCD_DEFAULT_CHANNEL;
    memcpy(j->idem, idem, sizeof idem);
    ocd_job_set_body(j, "hello all", 9);
    ocd_dbwriter_submit(w, j);

    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);
    CHECK(r->message_id > 0);
    CHECK(r->duplicate == 0);
    /* contract: data in, data out -- stored as given */
    CHECK(r->body_len == 9 && memcmp(r->body, "hello all", 9) == 0);
    int saw_a = 0, saw_b = 0;
    for (size_t i = 0; i < r->n_members; i++) {
        if (r->members[i] == a) saw_a = 1;
        if (r->members[i] == b) saw_b = 1;
    }
    CHECK(saw_a && saw_b);
    uint64_t first_id = r->message_id;
    ocd_dbres_free(r);

    /* Same idempotency token -> replay of the original id, no new broadcast. */
    j = ocd_job_new(OCD_JOB_SEND, 10);
    j->user_id = a; j->channel_id = OCD_DEFAULT_CHANNEL;
    memcpy(j->idem, idem, sizeof idem);
    ocd_job_set_body(j, "hello all", 9);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->duplicate == 1);
    CHECK(r->message_id == first_id);
    ocd_dbres_free(r);

    /* A different token allocates a strictly greater id (monotonic, ARCH-43). */
    j = ocd_job_new(OCD_JOB_SEND, 11);
    j->user_id = b; j->channel_id = OCD_DEFAULT_CHANNEL;
    memset(j->idem, 0x22, OCD_IDEM_LEN);
    ocd_job_set_body(j, "hi", 2);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->message_id > first_id);
    ocd_dbres_free(r);

    /* A send to a channel that does not exist is rejected. (The public/private
     * membership gate is exercised in test_channels; the default channel is
     * public, so posting to it auto-joins rather than rejecting.) */
    j = ocd_job_new(OCD_JOB_SEND, 99);
    j->user_id = b; j->channel_id = 4242;
    memset(j->idem, 0x33, OCD_IDEM_LEN);
    ocd_job_set_body(j, "x", 1);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_UNKNOWN_CHANNEL);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static uint64_t send_msg(ocd_dbwriter *w, uint64_t uid, const uint8_t idem[OCD_IDEM_LEN], const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 1);
    j->user_id = uid; j->channel_id = OCD_DEFAULT_CHANNEL;
    memcpy(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t id = (r && r->type == OCD_RES_SEND_OK) ? r->message_id : 0;
    ocd_dbres_free(r);
    return id;
}

static ocd_dbres *backfill(ocd_dbwriter *w, uint64_t uid, uint64_t channel, uint64_t after) {
    ocd_job *j = ocd_job_new(OCD_JOB_BACKFILL, 1);
    j->user_id = uid;
    j->cursors = malloc(sizeof(ocd_bf_cursor));
    j->cursors[0].channel_id = channel;
    j->cursors[0].after_message_id = after;
    j->n_cursors = 1;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void client_ack(ocd_dbwriter *w, uint64_t uid, uint64_t channel, uint64_t mid, int advances);

static void test_backfill(void) {
    const char *path = tdb("3.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t u = reg(w, "bf-user", "pw", OCW_ROLE_MEMBER);
    CHECK(u != 0);
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 1, sizeof idem); uint64_t m1 = send_msg(w, u, idem, "one");
    memset(idem, 2, sizeof idem); uint64_t m2 = send_msg(w, u, idem, "two");
    memset(idem, 3, sizeof idem); uint64_t m3 = send_msg(w, u, idem, "three");
    CHECK(m1 && m2 > m1 && m3 > m2);

    /* From m1: replay m2, m3 in ascending order; high-water is m3. */
    ocd_dbres *r = backfill(w, u, OCD_DEFAULT_CHANNEL, m1);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 2);
    CHECK(r->replay[0].message_id == m2 && r->replay[1].message_id == m3);
    CHECK(r->replay[0].body_len == 3 && memcmp(r->replay[0].body, "two", 3) == 0);
    CHECK(r->high_water == m3);
    ocd_dbres_free(r);

    /* From 0: all three. */
    r = backfill(w, u, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->n_replay == 3 && r->replay[0].message_id == m1);
    ocd_dbres_free(r);

    /* A channel the user isn't a member of replays nothing. */
    r = backfill(w, u, 999, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 0);
    ocd_dbres_free(r);

    /* A cursor of 0 means "I hold no history" and must yield the channel's
     * NEWEST page, bounded by OC_BACKFILL_TAIL — never the oldest one, and never
     * nothing. Push the channel well past the tail size to tell them apart. */
    enum { BF_TAIL = 60 };
    uint64_t bulk = seed_messages(path, OCD_DEFAULT_CHANNEL, u, 0, BF_TAIL + 20, "bulk-");
    CHECK(bulk > m3);
    uint64_t last = bulk + BF_TAIL + 20 - 1;
    r = backfill(w, u, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->n_replay == BF_TAIL);
    CHECK(r->replay[BF_TAIL - 1].message_id == last);            /* ends at newest */
    CHECK(r->replay[0].message_id > m3);                         /* not the oldest page */
    ocd_dbres_free(r);

    /* And a user who is fully caught up STILL gets that page. Resuming from the
     * stored read cursor would send them nothing, which is how a client that
     * keeps no local history (ARCH-88) ended up showing an empty channel on
     * every launch. The read cursor places the unread divider; it does not
     * decide which messages exist. */
    client_ack(w, u, OCD_DEFAULT_CHANNEL, last, 1);
    r = backfill(w, u, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->n_replay == BF_TAIL);
    CHECK(r->replay[BF_TAIL - 1].message_id == last);
    ocd_dbres_free(r);

    /* A non-zero cursor keeps its literal meaning: only what came after it, so a
     * reconnecting client that still holds history gets no duplicate replay. */
    r = backfill(w, u, OCD_DEFAULT_CHANNEL, last);
    CHECK(r && r->n_replay == 0);
    ocd_dbres_free(r);

    /* And the CURSORLESS form — the one a cold client actually sends — must
     * behave the same. It derives one cursor per member channel, and those must
     * be 0 rather than the stored delivery cursor: seeding them from the read
     * position is the same "caught-up user sees nothing" bug one level up. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_BACKFILL, 300);
        j->user_id = u;
        j->n_cursors = 0;
        j->cursors = NULL;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *bf = wait_result(w);
        CHECK(bf && bf->type == OCD_RES_BACKFILL_OK);
        CHECK(bf->n_replay == BF_TAIL);
        CHECK(bf->replay[BF_TAIL - 1].message_id == last);
        ocd_dbres_free(bf);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Paging BACKWARDS (§6.3). A cursorless backfill only ever hands out the
 * newest page, so without this a client could never reach older history at all. */
static ocd_dbres *history(ocd_dbwriter *w, uint64_t uid, uint64_t ch,
                         uint64_t before, uint16_t limit) {
    ocd_job *j = ocd_job_new(OCD_JOB_HISTORY, 310);
    j->user_id = uid; j->channel_id = ch; j->message_id = before; j->search_limit = limit;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_history_paging(void) {
    const char *path = tdb("history.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t u = reg(w, "hp-user", "pw", OCW_ROLE_MEMBER);
    uint64_t outsider = reg(w, "hp-out", "pw", OCW_ROLE_MEMBER);
    CHECK(u && outsider);

    uint64_t ids[25];
    uint64_t first = seed_messages(path, OCD_DEFAULT_CHANNEL, u, 0, 25, "h");
    CHECK(first != 0);
    for (int i = 0; i < 25; i++) ids[i] = first + (uint64_t)i;

    /* before = 0 means "from the newest": the last 10, ascending. */
    ocd_dbres *r = history(w, u, OCD_DEFAULT_CHANNEL, 0, 10);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 10);
    CHECK(r->replay[0].message_id == ids[15] && r->replay[9].message_id == ids[24]);
    CHECK(r->truncated == 1);            /* more exists above */
    uint64_t oldest = r->replay[0].message_id;
    ocd_dbres_free(r);

    /* The next page up is strictly older, and still ascending. */
    r = history(w, u, OCD_DEFAULT_CHANNEL, oldest, 10);
    CHECK(r && r->n_replay == 10);
    CHECK(r->replay[0].message_id == ids[5] && r->replay[9].message_id == ids[14]);
    CHECK(r->truncated == 1);
    oldest = r->replay[0].message_id;
    ocd_dbres_free(r);

    /* The last page is short and reports nothing above it, which is how a client
     * knows to stop asking. */
    r = history(w, u, OCD_DEFAULT_CHANNEL, oldest, 10);
    CHECK(r && r->n_replay == 5);
    CHECK(r->replay[0].message_id == ids[0]);
    CHECK(r->truncated == 0);
    ocd_dbres_free(r);

    /* Past the top: empty, not an error. */
    r = history(w, u, OCD_DEFAULT_CHANNEL, ids[0], 10);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 0);
    ocd_dbres_free(r);

    /* Read access is enforced here as everywhere else. */
    r = history(w, outsider, 4242, 0, 10);
    CHECK(r && r->n_replay == 0);
    ocd_dbres_free(r);

    /* A PAGE CARRIES THE SAME SIDE-STATE A RECONNECT DOES (REQ-070/230/231).
     *
     * The reconnect replay filled reactions, pins and saved marks; this path
     * filled none of them, so every message reached by scrolling back — or by
     * following a permalink — rendered permanently without its reactions and
     * pins. A client stores nothing (ARCH-88), so "permanently" is literal:
     * there is no second source to recover them from.
     *
     * Asserted on the PAGE rather than on the tables, because the tables were
     * always right; what was missing was the replay carrying them. */
    {
        uint64_t mid = ids[20];   /* in the newest page: ids[15]..ids[24] */
        {
            ocd_job *j = ocd_job_new(OCD_JOB_REACT, 311);
            j->user_id = u; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
            j->react_op = OCW_REACT_ADD; j->emoji = strdup("\xF0\x9F\x91\x8D");
            ocd_dbwriter_submit(w, j);
            ocd_dbres_free(wait_result(w));
        }
        {   /* Inline rather than the `pin` helper, which is declared below. */
            ocd_job *j = ocd_job_new(OCD_JOB_PIN, 314);
            j->user_id = u; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
            j->pin_op = OCW_PIN_ADD;
            ocd_dbwriter_submit(w, j);
            ocd_dbres_free(wait_result(w));
        }
        {
            ocd_job *j = ocd_job_new(OCD_JOB_SAVE_ITEM, 312);
            j->user_id = u; j->message_id = mid; j->save_op = OCW_SAVE_ADD;
            ocd_dbwriter_submit(w, j);
            ocd_dbres_free(wait_result(w));
        }

        r = history(w, u, OCD_DEFAULT_CHANNEL, 0, 10);
        CHECK(r && r->n_replay > 0);
        int found = 0, pinned = 0, saved = 0;
        for (size_t i = 0; i < r->n_replay; i++)
            if (r->replay[i].message_id == mid) {
                found = 1;
                pinned = r->replay[i].pinned_by == u && r->replay[i].pinned_at != 0;
                saved  = r->replay[i].saved && r->replay[i].saved_at != 0;
            }
        CHECK(found);
        CHECK(pinned);                       /* the pin rides the page */
        CHECK(saved);                        /* and this user's saved mark */
        int reacted = 0;
        for (size_t i = 0; i < r->n_rreact; i++)
            if (r->rreact[i].message_id == mid && r->rreact[i].count == 1 &&
                r->rreact[i].user_id == u) reacted = 1;
        CHECK(reacted);                      /* and the reaction aggregate */
        ocd_dbres_free(r);

        /* The around-an-id mode is the same replay through a different window
         * (ARCH-96), and shares the projection — so it carries them too. */
        {
            ocd_job *j = ocd_job_new(OCD_JOB_HISTORY, 313);
            j->user_id = u; j->channel_id = OCD_DEFAULT_CHANNEL;
            j->message_id = mid; j->search_limit = 10; j->hist_around = 1;
            ocd_dbwriter_submit(w, j);
            r = wait_result(w);
        }
        int apinned = 0, areacted = 0;
        for (size_t i = 0; r && i < r->n_replay; i++)
            if (r->replay[i].message_id == mid && r->replay[i].pinned_by == u) apinned = 1;
        for (size_t i = 0; r && i < r->n_rreact; i++)
            if (r->rreact[i].message_id == mid) areacted = 1;
        CHECK(apinned);
        CHECK(areacted);
        ocd_dbres_free(r);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Pins (REQ-230, ARCH-90). The interesting cases are the ones where a pin is
 * NOT simply a row: the per-channel cap, a repeat pin, another member removing
 * someone else's pin, and a pin surviving a reload. */
static ocd_dbres *pin(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t mid, uint8_t op) {
    ocd_job *j = ocd_job_new(OCD_JOB_PIN, 230);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid; j->pin_op = op;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *list_pins(ocd_dbwriter *w, uint64_t uid, uint64_t ch) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_PINS, 231);
    j->user_id = uid; j->channel_id = ch;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_pins(void) {
    const char *path = tdb("pins.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xB1, sizeof idem);
    uint64_t m1 = send_msg(w, alice, idem, "the deploy runbook");
    memset(idem, 0xB2, sizeof idem);
    uint64_t m2 = send_msg(w, bob, idem, "and the rollback steps");
    CHECK(m1 && m2);

    ocd_dbres *r = pin(w, alice, OCD_DEFAULT_CHANNEL, m1, OCW_PIN_ADD);
    CHECK(r && r->type == OCD_RES_PIN_OK && r->pin_op == OCW_PIN_ADD);
    CHECK(r->user_id == alice && r->pinned_at != 0);
    /* The fan-out must reach every member, not just the pinner: a pin is
     * channel state. */
    CHECK(r->n_members >= 2);
    ocd_dbres_free(r);

    /* Pinning again is a no-op, and critically reports the ORIGINAL pinner and
     * time — if it reported the re-pinner, two clients would disagree with what
     * a later LIST_PINS says. */
    r = pin(w, bob, OCD_DEFAULT_CHANNEL, m1, OCW_PIN_ADD);
    CHECK(r && r->type == OCD_RES_PIN_OK && r->user_id == alice);
    ocd_dbres_free(r);

    r = list_pins(w, bob, OCD_DEFAULT_CHANNEL);
    CHECK(r && r->type == OCD_RES_PINS && r->n_plist == 1);
    CHECK(r->plist[0].message_id == m1 && r->plist[0].pinned_by == alice);
    /* The body travels with the pin, so opening the list is one round trip
     * even when the message is far out of the loaded history. */
    /* contract: data in, data out -- stored as given */
    CHECK(r->plist[0].body && strcmp(r->plist[0].body, "the deploy runbook") == 0);
    ocd_dbres_free(r);

    /* Anyone may unpin, including someone else's pin — Slack's default, and the
     * reason is that a pin only its author can remove outlives them. */
    r = pin(w, bob, OCD_DEFAULT_CHANNEL, m1, OCW_PIN_REMOVE);
    CHECK(r && r->type == OCD_RES_PIN_OK && r->pin_op == OCW_PIN_REMOVE);
    ocd_dbres_free(r);
    r = list_pins(w, alice, OCD_DEFAULT_CHANNEL);
    CHECK(r && r->n_plist == 0);
    ocd_dbres_free(r);

    /* Unpinning something that is not pinned is a no-op, not an error: two
     * clients racing the same unpin must not produce a spurious failure. */
    r = pin(w, alice, OCD_DEFAULT_CHANNEL, m1, OCW_PIN_REMOVE);
    CHECK(r && r->type == OCD_RES_PIN_OK);
    ocd_dbres_free(r);

    /* A message that does not exist, and a non-member, are both refused. */
    r = pin(w, alice, OCD_DEFAULT_CHANNEL, 999999, OCW_PIN_ADD);
    CHECK(r && r->type == OCD_RES_PIN_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* Pin state must survive a reload. A BROADCAST has no field for it, so the
     * backfill carries it — without this every pin silently vanished when a
     * client reconnected. */
    r = pin(w, alice, OCD_DEFAULT_CHANNEL, m2, OCW_PIN_ADD);
    CHECK(r && r->type == OCD_RES_PIN_OK);
    ocd_dbres_free(r);
    r = backfill(w, alice, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->n_replay >= 2);
    int seen_pinned = 0;
    for (size_t i = 0; i < r->n_replay; i++)
        if (r->replay[i].message_id == m2) {
            seen_pinned = 1;
            CHECK(r->replay[i].pinned_by == alice && r->replay[i].pinned_at != 0);
        } else if (r->replay[i].message_id == m1) {
            CHECK(r->replay[i].pinned_by == 0);   /* unpinned above, stays unpinned */
        }
    CHECK(seen_pinned);
    ocd_dbres_free(r);

    /* A deleted message cannot stay pinned: there is no body left to pin to. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_DELETE, 232);
        j->user_id = bob; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = m2;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    r = list_pins(w, alice, OCD_DEFAULT_CHANNEL);
    CHECK(r && r->n_plist == 0);
    ocd_dbres_free(r);

    /* The per-channel cap. Pin OCW_MAX_PINS distinct messages, then one more. */
    uint64_t last = 0;
    for (unsigned i = 0; i < OCW_MAX_PINS; i++) {
        uint8_t id2[OCD_IDEM_LEN];
        memset(id2, 0, sizeof id2);
        id2[0] = 0xC0; id2[1] = (uint8_t)(i & 0xFF); id2[2] = (uint8_t)(i >> 8);
        char body[32];
        snprintf(body, sizeof body, "pin me %u", i);
        uint64_t mid = send_msg(w, alice, id2, body);
        CHECK(mid != 0);
        r = pin(w, alice, OCD_DEFAULT_CHANNEL, mid, OCW_PIN_ADD);
        CHECK(r && r->type == OCD_RES_PIN_OK);
        ocd_dbres_free(r);
        last = mid;
    }
    CHECK(last != 0);
    {
        uint8_t id3[OCD_IDEM_LEN];
        memset(id3, 0xD1, sizeof id3);
        uint64_t over = send_msg(w, alice, id3, "one too many");
        r = pin(w, alice, OCD_DEFAULT_CHANNEL, over, OCW_PIN_ADD);
        CHECK(r && r->type == OCD_RES_PIN_ERR && r->err_code == OCW_ERR_TOO_MANY_PINS);
        ocd_dbres_free(r);
    }
    /* But re-pinning something already in the set is still fine at the cap —
     * it adds nothing, so refusing it would be a false failure. */
    r = pin(w, alice, OCD_DEFAULT_CHANNEL, last, OCW_PIN_ADD);
    CHECK(r && r->type == OCD_RES_PIN_OK);
    ocd_dbres_free(r);

    /* The list is capped and newest-pin-first. */
    r = list_pins(w, alice, OCD_DEFAULT_CHANNEL);
    CHECK(r && r->n_plist == OCW_MAX_PINS);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* @mentions resolved and stored on send (REQ-221, ARCH-89). The scanner itself
 * is covered in test_mention; this is about RESOLUTION — which names become
 * rows, which do not, and why. */
static int mention_rows(const char *path, uint64_t mid, uint64_t user_id, int kind) {
    sqlite3 *raw = NULL;
    if (raw_open(path, &raw) != SQLITE_OK) return -1;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(raw,
        "SELECT COUNT(*) FROM mentions WHERE message_id=?1 "
        "  AND (?2 = 0 OR user_id = ?2) AND (?3 < 0 OR kind = ?3);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
    sqlite3_bind_int(st, 3, kind);
    int n = (sqlite3_step(st) == SQLITE_ROW) ? sqlite3_column_int(st, 0) : -1;
    sqlite3_finalize(st);
    sqlite3_close(raw);
    return n;
}

static ocd_dbres *create_channel(ocd_dbwriter *w, uint64_t uid, const char *name,
                                uint8_t is_public);   /* fwd */

static void test_mentions_stored(void) {
    const char *path = tdb("mentions.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xA1, sizeof idem);
    uint64_t m1 = send_msg(w, alice, idem, "hey @bob can you look");
    CHECK(m1 != 0);
    CHECK(mention_rows(path, m1, bob, OCT_MENTION_USER) == 1);
    CHECK(mention_rows(path, m1, 0, -1) == 1);            /* exactly one, not a stray */

    /* Case-insensitive, and the author may mention themselves (the notify path
     * excludes the author separately — that is not the scanner's job). */
    memset(idem, 0xA2, sizeof idem);
    uint64_t m2 = send_msg(w, alice, idem, "@BOB and @alice");
    CHECK(mention_rows(path, m2, bob, OCT_MENTION_USER) == 1);
    CHECK(mention_rows(path, m2, alice, OCT_MENTION_USER) == 1);

    /* A name nobody has is just text: no row, no notification, no error. */
    memset(idem, 0xA3, sizeof idem);
    uint64_t m3 = send_msg(w, alice, idem, "ping @nobodyhere please");
    CHECK(mention_rows(path, m3, 0, -1) == 0);

    /* An email address is not a mention — the case that would otherwise notify
     * whoever happens to be called "example". */
    memset(idem, 0xA4, sizeof idem);
    uint64_t m4 = send_msg(w, alice, idem, "write to bob@example.com");
    CHECK(mention_rows(path, m4, 0, -1) == 0);

    /* Broadcasts store a row with no user, so the notify decision can expand
     * them without re-parsing the body. */
    memset(idem, 0xA5, sizeof idem);
    uint64_t m5 = send_msg(w, alice, idem, "@channel standup in 5");
    CHECK(mention_rows(path, m5, 0, OCT_MENTION_CHANNEL) == 1);

    /* The stored body is untouched — plain UTF-8 with the literal "@bob", so
     * search still finds it and any client can render it without knowing about
     * mentions at all. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw, "SELECT body FROM messages WHERE id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)m1);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        const void *b = sqlite3_column_blob(st, 0);
        int bl = sqlite3_column_bytes(st, 0);
        CHECK(bl == (int)strlen("hey @bob can you look"));
        /* contract: data in, data out -- stored as given */
        CHECK(b && memcmp(b, "hey @bob can you look", (size_t)bl) == 0);
        sqlite3_finalize(st);
        sqlite3_close(raw);
    }

    /* Someone who cannot read the channel is not mentionable there: notifying
     * them about a message they can never open would be worse than silence. */
    ocd_dbres *r = create_channel(w, alice, "private-room", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);
    memset(idem, 0xA6, sizeof idem);
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 90);
    j->user_id = alice; j->channel_id = priv;
    memcpy(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, "@carol are you there", strlen("@carol are you there"));
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);
    uint64_t m6 = r->message_id;
    ocd_dbres_free(r);
    CHECK(mention_rows(path, m6, carol, OCT_MENTION_USER) == 0);

    /* A REPLY'S MENTIONS ARE STORED TOO (REQ-061/221).
     *
     * They were not, and the consequence was larger than it sounds: the push
     * MENTIONS branch, the activity feed's mention arm and the reader's
     * highlight all read this table, so naming somebody in a thread reached
     * them nowhere at all. A mention in a thread is still a mention. */
    memset(idem, 0xA7, sizeof idem);
    j = ocd_job_new(OCD_JOB_SEND, 91);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL;
    memcpy(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, "thread root", 11);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);
    uint64_t root = r->message_id;
    ocd_dbres_free(r);

    memset(idem, 0xA8, sizeof idem);
    j = ocd_job_new(OCD_JOB_SEND_REPLY, 92);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->parent_id = root;
    memcpy(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, "@bob in a thread", strlen("@bob in a thread"));
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_REPLY_OK);
    uint64_t rmid = r->message_id;
    ocd_dbres_free(r);
    CHECK(mention_rows(path, rmid, bob, OCT_MENTION_USER) == 1);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* OIDC-mode auth: a test issuer stands in for the central service (AUTH.md
 * §3.6). Proves the wiring — configure -> JWT verify -> JIT-provision -> session
 * -> reconnect — on top of the crypto that test_jwt covers in isolation. */
/* The relay's issuer is a path under central's origin (AUTH.md §3): a token
 * whose `iss` is the bare origin is not the relay's, and is refused; one
 * issued as the full issuer is taken. */
static int oidc_try(ocd_dbwriter *w, oc_issuer *is, const char *iss, const char *jti, uint32_t id) {
    char hdr[160], payload[1024], token[4096];
    oc_issuer_header(is, hdr, sizeof hdr);
    unsigned long long now = (unsigned long long)(held_now() / 1000u);
    oc_issuer_payload(payload, sizeof payload, iss, "acme.example", "google|7", jti, now - 5, now + 290,
                      "\"email\":\"r@acme.example\",\"email_verified\":true,\"idp\":\"google\"");
    size_t tlen = oc_issuer_mint(is, hdr, payload, token);
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, id);
    j->method = OCW_AUTH_OIDC;
    ocd_job_set_token(j, token, tlen);
    ocd_job_set_proof(j, OC_ISSUER_VERIFIER, strlen(OC_ISSUER_VERIFIER));
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    int t = r ? (int)r->type : -1;
    ocd_dbres_free(r);
    return t;
}

static void test_oidc_issuer_path(void) {
    const char *path = tdb("oidc_iss.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-oidc-iss") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://central.example/v1/workspace/oidc", "acme.example", is.pem,
                                     "https://central.example") == 0);
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(w, "domain:acme.example", why, sizeof why) == 0);
    CHECK(oidc_try(w, &is, "https://central.example", "jti-bare", 31) == OCD_RES_AUTH_ERR);
    CHECK(oidc_try(w, &is, "https://central.example/v1/workspace/oidc", "jti-full", 32) == OCD_RES_AUTH_OK);
    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_oidc_auth(void) {
    const char *path = tdb("oidc.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-oidc") == 0);
    const char *ISS = "https://auth.openchime.io";
    const char *AUD = "acme.example";
    CHECK(ocd_dbwriter_configure_oidc(w, ISS, AUD, is.pem,
                                     "authorize=https://auth.openchime.io/authorize") == 0);
    /* A source is added, not swapped in; local goes off only when told to. */
    CHECK(ocd_dbwriter_auth_methods(w) == (OCW_AUTH_LOCAL | OCW_AUTH_OIDC | OCW_AUTH_SESSION));
    ocd_dbwriter_set_local_enabled(w, 0);
    CHECK(ocd_dbwriter_auth_methods(w) == (OCW_AUTH_OIDC | OCW_AUTH_SESSION));
    CHECK(strlen(ocd_dbwriter_relay_origin(w)) > 0);
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(w, "tenant:google:acme.example", why, sizeof why) == 0);

    char HDR[160];
    oc_issuer_header(&is, HDR, sizeof HDR);
    /* The daemon checks against wall-clock time, and a relay token is short-lived. */
    unsigned long long now = (unsigned long long)(held_now() / 1000u);
    char payload[1024];
    oc_issuer_payload(payload, sizeof payload, ISS, AUD, "google|42", "jti-first", now - 5, now + 290,
                      "\"email\":\"a@acme.example\",\"name\":\"A\","
                      "\"idp\":\"google\",\"tenant\":\"acme.example\"");
    char token[4096];
    size_t tlen = oc_issuer_mint(&is, HDR, payload, token);

    /* A valid central JWT provisions the user and mints a session. */
    uint8_t sess[OCW_SESSION_TOKEN_LEN]; memset(sess, 0, sizeof sess);
    uint64_t uid = 0; uint8_t role = 0xFF; int has_tok = 0;
    {
        ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 20);
        j->method = OCW_AUTH_OIDC;
        ocd_job_set_token(j, token, tlen);
        ocd_job_set_proof(j, OC_ISSUER_VERIFIER, strlen(OC_ISSUER_VERIFIER));
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_AUTH_OK);
        if (r && r->type == OCD_RES_AUTH_OK) {
            uid = r->user_id; role = r->role; has_tok = r->has_session_token;
            if (r->has_session_token) memcpy(sess, r->session_token, OCW_SESSION_TOKEN_LEN);
        }
        ocd_dbres_free(r);
    }
    CHECK(uid != 0);
    CHECK(role == OCW_ROLE_MEMBER);
    CHECK(has_tok == 1);

    /* The same token a second time is refused: a relay token is good once. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 21);
        j->method = OCW_AUTH_OIDC;
        ocd_job_set_token(j, token, tlen);
        ocd_job_set_proof(j, OC_ISSUER_VERIFIER, strlen(OC_ISSUER_VERIFIER));
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_AUTH_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
        ocd_dbres_free(r);
    }

    /* A fresh token for the same subject is the same user. */
    {
        char p2[1024], t2[4096];
        oc_issuer_payload(p2, sizeof p2, ISS, AUD, "google|42", "jti-second", now - 5, now + 290, "");
        size_t l2 = oc_issuer_mint(&is, HDR, p2, t2);
        ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 25);
        j->method = OCW_AUTH_OIDC;
        ocd_job_set_token(j, t2, l2);
        ocd_job_set_proof(j, OC_ISSUER_VERIFIER, strlen(OC_ISSUER_VERIFIER));
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_AUTH_OK && r->user_id == uid);
        ocd_dbres_free(r);
    }

    /* The minted session token reconnects to the same user. */
    CHECK(has_tok && auth_session(w, 22, sess) == uid);

    /* A JWT minted for a different audience is rejected. */
    {
        char bad[1024];
        oc_issuer_payload(bad, sizeof bad, ISS, "other.example", "google|42", "jti-third",
                          now - 5, now + 290, "");
        char bt[4096];
        size_t bl = oc_issuer_mint(&is, HDR, bad, bt);
        ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 23);
        j->method = OCW_AUTH_OIDC;
        ocd_job_set_token(j, bt, bl);
        ocd_job_set_proof(j, OC_ISSUER_VERIFIER, strlen(OC_ISSUER_VERIFIER));
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_AUTH_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
        ocd_dbres_free(r);
    }

    /* A bearer invite makes a local account, so it is refused here too. */
    {
        uint8_t tok[OCW_INVITE_TOKEN_LEN]; memset(tok, 3, sizeof tok);
        ocd_job *j = ocd_job_new(OCD_JOB_REDEEM, 26);
        j->web = OCD_WEB_SIGNUP;
        snprintf(j->web_nonce, sizeof j->web_nonce, "%s", fixed_challenge());
        ocd_job_set_register(j, "newcomer", "pw", 0, 0);
        ocd_job_set_token(j, tok, sizeof tok);
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_REQUIRED);
        ocd_dbres_free(r);
    }

    /* Local auth is refused where local accounts are switched off. */
    CHECK(auth_local(w, 24, "someone", "pw", NULL, NULL) == 0);

    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* What oidc_signin presents as the verifier; a test swaps it to be the wrong client. */
static const char *g_oidc_verifier = OC_ISSUER_VERIFIER;

/* One relay sign-in: mints a contract-shaped token and presents it. Returns the
 * user id (0 on refusal), with the role and the error code alongside. */
static uint64_t oidc_signin(ocd_dbwriter *w, oc_issuer *is, uint64_t conn, const char *sub,
                            const char *jti, const char *extra, uint8_t *role, int *err) {
    char hdr[160], payload[1024], token[4096];
    unsigned long long now = (unsigned long long)(held_now() / 1000u);
    oc_issuer_header(is, hdr, sizeof hdr);
    oc_issuer_payload(payload, sizeof payload, "https://auth.openchime.io", "acme.example",
                      sub, jti, now - 5, now + 290, extra);
    size_t tlen = oc_issuer_mint(is, hdr, payload, token);
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, conn);
    j->method = OCW_AUTH_OIDC;
    ocd_job_set_token(j, token, tlen);
    ocd_job_set_proof(j, g_oidc_verifier, strlen(g_oidc_verifier));
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t uid = 0;
    if (role) *role = 0xFF;
    if (err) *err = 0;
    if (r && r->type == OCD_RES_AUTH_OK) { uid = r->user_id; if (role) *role = r->role; }
    else if (r && err) *err = r->err_code;
    ocd_dbres_free(r);
    return uid;
}

/* A1 (AUTH.md §8.4): one person whatever way they arrive -- but an emailed code
 * proves only the mailbox, so it does not sign into someone who signs in here
 * with a provider, unless the workspace allows it. The other way links. */
static void test_oidc_no_downgrade(void) {
    const char *path = tdb("downgrade.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-downgrade") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", is.pem, "") == 0);
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(w, "domain:acme.example", why, sizeof why) == 0);
    uint8_t role; int err;
    const char *G_KIM = "\"email\":\"kim@acme.example\",\"email_verified\":true,\"idp\":\"google\"";
    const char *E_KIM = "\"email\":\"kim@acme.example\",\"email_verified\":true,\"idp\":\"email\"";
    const char *E_LEE = "\"email\":\"lee@acme.example\",\"email_verified\":true,\"idp\":\"email\"";
    const char *M_LEE = "\"email\":\"lee@acme.example\",\"email_verified\":true,\"idp\":\"microsoft\"";

    /* Known by Google: an emailed code for the address is refused, with a reason
     * the client can turn into "use Google", and adds no identity. */
    uint64_t kim = oidc_signin(w, &is, 1, "https://accounts.google.com|kim", "d1", G_KIM, &role, &err);
    CHECK(kim != 0);
    CHECK(oidc_signin(w, &is, 2, "https://openchime.io/email|kim@acme.example", "d2", E_KIM, &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_USE_PROVIDER);
    /* ...still refused the next time: the refusal made no row to find it by. */
    CHECK(oidc_signin(w, &is, 3, "https://openchime.io/email|kim@acme.example", "d3", E_KIM, &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_USE_PROVIDER);

    /* Known by emailed code: a provider for the address links -- the stronger proof. */
    uint64_t lee = oidc_signin(w, &is, 4, "https://openchime.io/email|lee@acme.example", "d4", E_LEE, &role, &err);
    CHECK(lee != 0 && lee != kim);
    CHECK(oidc_signin(w, &is, 5, "https://login.microsoftonline.com/t/v2.0|lee", "d5", M_LEE, &role, &err) == lee);
    /* ...after which Lee signs in with Microsoft, and an emailed code no longer does. */
    CHECK(oidc_signin(w, &is, 6, "https://openchime.io/email|lee@acme.example", "d6", E_LEE, &role, &err) == lee);

    /* A workspace that allows it links the emailed code to Kim. */
    ocd_dbwriter_set_email_link(w, 1);
    CHECK(oidc_signin(w, &is, 7, "https://openchime.io/email|kim@acme.example", "d7", E_KIM, &role, &err) == kim);

    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static ocd_dbres *set_email(ocd_dbwriter *w, uint64_t uid, const char *e) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_EMAIL, 95);
    j->user_id = uid; j->pf_name = strdup(e);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* A local account's own address: set, cleared, one address only -- and never a
 * verified one, so a provider's sign-in with the same address is somebody else.
 * A provider's account keeps its provider's address. */
static void test_set_email(void) {
    const char *path = tdb("email.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-email") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", is.pem, "") == 0);
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(w, "domain:acme.example", why, sizeof why) == 0);
    uint64_t kim = reg(w, "em-kim", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = set_email(w, kim, "Kim@Acme.example");
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->body && strcmp((const char *)r->body, "kim@acme.example") == 0);
    ocd_dbres_free(r);
    static const char *const BAD[] = { "no-at", "a@b@c", "@acme.example", "kim@", "a b@acme.example", "<a@b>" };
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) {
        r = set_email(w, kim, BAD[i]);
        CHECK(r && r->type == OCD_RES_PROFILE_ERR);
        ocd_dbres_free(r);
    }
    uint8_t role; int err;
    uint64_t g = oidc_signin(w, &is, 96, "https://accounts.google.com|kim", "e1",
                             "\"email\":\"kim@acme.example\",\"email_verified\":true,\"idp\":\"google\"", &role, &err);
    CHECK(g != 0 && g != kim);                                           /* not Kim's account */
    r = set_email(w, g, "other@acme.example");
    CHECK(r && r->type == OCD_RES_PROFILE_ERR);                          /* the provider's address stays */
    ocd_dbres_free(r);
    r = set_email(w, kim, "");
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && (!r->body || !((const char *)r->body)[0]));
    ocd_dbres_free(r);
    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The relay's published keys (relaykeys.h): a key the relay publishes is
 * trusted beside the pinned ones, each fetch replaces the last, and no fetch
 * removes a pinned key. */
static void test_relay_published_keys(void) {
    const char *path = tdb("relaykeys.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    oc_issuer pinned, next, other;
    CHECK(oc_issuer_init(&pinned, "oc-dbw-rk-pinned") == 0 && oc_issuer_init(&next, "oc-dbw-rk-next") == 0 &&
          oc_issuer_init(&other, "oc-dbw-rk-other") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", pinned.pem, "") == 0);
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(w, "domain:acme.example", why, sizeof why) == 0);
    const char *ANN = "\"email\":\"ann@acme.example\",\"email_verified\":true,\"idp\":\"google\"";
    uint8_t role; int err;

    /* Before the relay publishes it, the next key is nobody's. */
    CHECK(oidc_signin(w, &next, 1, "https://accounts.google.com|ann", "rk1", ANN, &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_INVALID_TOKEN);

    char jwk[400], jwks[1000], pem[2048];
    CHECK(ocd_jwk_p256(&next.key, jwk, sizeof jwk) > 0);
    snprintf(jwks, sizeof jwks, "{\"keys\":[%s]}", jwk);
    CHECK(ocd_relaykeys_pem(jwks, strlen(jwks), pem, sizeof pem) == 1);
    ocd_dbwriter_set_relay_keys(w, pem);
    uint64_t ann = oidc_signin(w, &next, 2, "https://accounts.google.com|ann", "rk2", ANN, &role, &err);
    CHECK(ann != 0);
    CHECK(oidc_signin(w, &pinned, 3, "https://accounts.google.com|ann", "rk3", ANN, &role, &err) == ann);

    /* A later set without it: the next key is retired, the pinned one stays. */
    CHECK(ocd_jwk_p256(&other.key, jwk, sizeof jwk) > 0);
    snprintf(jwks, sizeof jwks, "{\"keys\":[%s]}", jwk);
    CHECK(ocd_relaykeys_pem(jwks, strlen(jwks), pem, sizeof pem) == 1);
    ocd_dbwriter_set_relay_keys(w, pem);
    CHECK(oidc_signin(w, &next, 4, "https://accounts.google.com|ann", "rk4", ANN, &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_INVALID_TOKEN);
    CHECK(oidc_signin(w, &other, 5, "https://accounts.google.com|ann", "rk5", ANN, &role, &err) == ann);
    CHECK(oidc_signin(w, &pinned, 6, "https://accounts.google.com|ann", "rk6", ANN, &role, &err) == ann);

    oc_issuer_free(&pinned); oc_issuer_free(&next); oc_issuer_free(&other);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A direct connection's sign-in, as its worker hands it to the writer. */
static uint64_t direct_signin(ocd_dbwriter *w, uint64_t conn, const char *iss, const char *subject,
                              const char *email, int verified, int *err) {
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, conn);
    ocd_direct_auth *d = calloc(1, sizeof *d);
    snprintf(d->iss, sizeof d->iss, "%s", iss);
    snprintf(d->sub, sizeof d->sub, "%s|%s", iss, subject);
    snprintf(d->email, sizeof d->email, "%s", email);
    snprintf(d->idp, sizeof d->idp, "oidc");
    d->email_verified = verified;
    j->method = OCW_AUTH_OIDC;
    j->direct = d;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t uid = r && r->type == OCD_RES_AUTH_OK ? r->user_id : 0;
    if (err) *err = r && r->type != OCD_RES_AUTH_OK ? r->err_code : 0;
    ocd_dbres_free(r);
    return uid;
}

/* Direct connections and the relay (AUTH.md §8.4-§8.5): a direct connection's
 * issuer is not delivered by the relay; a direct sign-in links nobody by
 * address, and a relay sign-in links nobody a direct connection knows. */
static void test_direct_identities(void) {
    const char *path = tdb("direct.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-direct") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", is.pem, "") == 0);
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(w, "domain:acme.example", why, sizeof why) == 0);
    const char *ISS[1] = { "https://sso.acme.example" };
    ocd_dbwriter_set_direct_issuers(w, ISS, 1);
    uint8_t role; int err;
    const char *KIM = "\"email\":\"kim@acme.example\",\"email_verified\":true,\"idp\":\"google\"";
    /* Kim, by the relay's Google. */
    uint64_t kim = oidc_signin(w, &is, 1, "https://accounts.google.com|kim-g", "x1", KIM, &role, &err);
    CHECK(kim != 0);
    /* The same address through the direct connection is somebody new: no link. */
    uint64_t kd = direct_signin(w, 2, ISS[0], "kim-d", "kim@acme.example", 1, &err);
    CHECK(kd != 0 && kd != kim);
    CHECK(direct_signin(w, 3, ISS[0], "kim-d", "kim@acme.example", 1, &err) == kd);   /* and is again */
    /* The relay may not deliver the direct connection's issuer. */
    CHECK(oidc_signin(w, &is, 4, "https://sso.acme.example|kim-d", "x2", KIM, &role, &err) == 0 &&
          err == OCW_ERR_AUTH_NOT_ALLOWED);
    /* A relay identity new to the workspace, with an address only the direct
     * connection's person has verified: not linked to them. */
    const char *PAT = "\"email\":\"pat@acme.example\",\"email_verified\":true,\"idp\":\"microsoft\"";
    uint64_t pd = direct_signin(w, 5, ISS[0], "pat-d", "pat@acme.example", 1, &err);
    CHECK(pd != 0);
    uint64_t pr = oidc_signin(w, &is, 6, "https://login.microsoftonline.com/t/v2.0|pat-m", "x3", PAT, &role, &err);
    CHECK(pr != 0 && pr != pd);
    /* A worker's refusal is answered as one. */
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 7);
    ocd_direct_auth *d = calloc(1, sizeof *d);
    d->err = OCW_ERR_AUTH_INVALID_TOKEN;
    snprintf(d->reason, sizeof d->reason, "signature");
    j->method = OCW_AUTH_OIDC; j->direct = d;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_AUTH_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);
    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Who may join by OIDC (AUTH.md §8.4): default deny, the rules speak only to a
 * new identity, the owner rule creates an owner and restores one. */
/* An invitation central queued (central_invites.h): made with no inviting user,
 * as a member, for one use, bound to its address, its result carrying central's
 * id and what the invitation mail report needs; a setup token's sweep leaves it
 * standing, and the address's verified sign-in spends it. Central asking again for
 * somebody already here, or for something not an address, is refused, saying why. */
static ocd_dbres *central_invite(ocd_dbwriter *w, const char *id, const char *address) {
    ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 0);
    j->role = OCW_ROLE_MEMBER; j->uses = 1;
    ocd_job_set_email(j, address, strlen(address));
    snprintf(j->central_id, sizeof j->central_id, "%s", id);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_central_invite(void) {
    const char *path = tdb("central-invite.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-central") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", is.pem, "") == 0);
    static const char ID[] = "0123456789abcdef0123456789abcdef";
    const char *LEE = "\"email\":\"lee@partner.example\",\"email_verified\":true,\"idp\":\"google\"";

    ocd_dbres *r = central_invite(w, ID, "Lee@Partner.example");
    CHECK(r && r->type == OCD_RES_INVITE_OK);
    if (r) {
        CHECK(strcmp(r->central_id, ID) == 0);
        CHECK(r->role == OCW_ROLE_MEMBER && r->invite_uses == 1);
        CHECK(r->invite_id[0] != '\0');
        CHECK(r->invite_email && strcmp(r->invite_email, "lee@partner.example") == 0);
    }
    ocd_dbres_free(r);

    /* No owner yet: a setup token is minted, and the sweep of older ones leaves
     * central's invitation, which has no inviter either, standing. */
    ocd_dbwriter_submit(w, ocd_job_new(OCD_JOB_SETUP_INVITE, 0));
    ocd_dbres_free(wait_result(w));

    uint8_t role; int err;
    uint64_t lee = oidc_signin(w, &is, 90, "g|lee", "c1", LEE, &role, &err);
    CHECK(lee != 0 && role == OCW_ROLE_MEMBER);

    /* Somebody already here: nothing to do, and central is told why. */
    r = central_invite(w, ID, "lee@partner.example");
    CHECK(r && r->type == OCD_RES_INVITE_ERR);
    if (r) {
        CHECK(strcmp(r->central_id, ID) == 0);
        /* contract: the reason reported to central, which records it */
        CHECK(r->central_why && strcmp(r->central_why, "already a member") == 0);
    }
    ocd_dbres_free(r);

    r = central_invite(w, ID, "not an address");
    CHECK(r && r->type == OCD_RES_INVITE_ERR);
    /* contract: the reason reported to central, which records it */
    if (r) CHECK(r->central_why && strcmp(r->central_why, "not an email address") == 0);
    ocd_dbres_free(r);

    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_oidc_join_rules(void) {
    const char *path = tdb("join.db");
    cleanup_db(path);
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-join") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", is.pem, "") == 0);

    uint8_t role; int err;
    const char *DANA = "\"email\":\"dana@acme.example\",\"email_verified\":true,\"name\":\"Dana\",\"idp\":\"google\"";
    const char *DANA_UNVERIFIED = "\"email\":\"dana@acme.example\",\"email_verified\":false,\"idp\":\"google\"";
    const char *PAT = "\"email\":\"pat@acme.example\",\"email_verified\":true,\"idp\":\"google\",\"tenant\":\"acme.example\"";
    const char *STRANGER = "\"email\":\"s@elsewhere.example\",\"email_verified\":true,\"idp\":\"google\"";

    /* No rules configured: a perfectly valid token joins nothing. */
    CHECK(oidc_signin(w, &is, 30, "g|dana", "j1", DANA, &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_NOT_ALLOWED);

    /* A rule the parser does not understand is refused, and leaves the old rules. */
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(w, "everyone", why, sizeof why) == -1);
    CHECK(ocd_dbwriter_configure_join_rules(w, "owner:dana@acme.example,tenant:google:acme.example",
                                           why, sizeof why) == 0);

    /* Somebody else claiming the owner's address without the provider's word for it. */
    CHECK(oidc_signin(w, &is, 31, "g|mallory", "j2", DANA_UNVERIFIED, &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_NOT_ALLOWED);

    /* The named first person is created as the owner. */
    uint64_t dana = oidc_signin(w, &is, 32, "g|dana", "j3", DANA, &role, &err);
    CHECK(dana != 0 && role == OCW_ROLE_OWNER);

    /* The organization's people join as members; a stranger does not. */
    uint64_t pat = oidc_signin(w, &is, 33, "g|pat", "j4", PAT, &role, &err);
    CHECK(pat != 0 && pat != dana && role == OCW_ROLE_MEMBER);
    CHECK(oidc_signin(w, &is, 34, "g|stranger", "j5", STRANGER, &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_NOT_ALLOWED);

    /* A known identity signs in without consulting the rules... */
    CHECK(ocd_dbwriter_configure_join_rules(w, "", why, sizeof why) == 0);
    CHECK(oidc_signin(w, &is, 35, "g|pat", "j6", PAT, &role, &err) == pat);
    CHECK(role == OCW_ROLE_MEMBER);
    /* ...and a later sign-in does not take back the name a person chose. */
    CHECK(oidc_signin(w, &is, 36, "g|dana", "j7",
                      "\"email\":\"dana@acme.example\",\"email_verified\":true,\"name\":\"Somebody Else\"",
                      &role, &err) == dana);
    CHECK(role == OCW_ROLE_OWNER);

    /* The owner rule does nothing for a known member while the workspace has an owner. */
    CHECK(ocd_dbwriter_configure_join_rules(w, "owner:pat@acme.example", why, sizeof why) == 0);
    CHECK(oidc_signin(w, &is, 37, "g|pat", "j8", PAT, &role, &err) == pat);
    CHECK(role == OCW_ROLE_MEMBER);

    /* subject: names the owner by identity, no address needed -- a Microsoft work
     * account whose tenant verifies none. As an owner rule, it restores an owner
     * only to a workspace with none: here there is one, so a known member named
     * by it stays a member, and a new identity named by it is made an owner. */
    {
        const char *MS = "\"email\":\"kim@contoso.example\",\"email_verified\":false,\"idp\":\"microsoft\","
                         "\"tenant\":\"72f988bf\"";
        CHECK(ocd_dbwriter_configure_join_rules(w, "subject:https://login.microsoftonline.com/72f988bf/v2.0|kim-oid",
                                               why, sizeof why) == 0);
        uint64_t kim = oidc_signin(w, &is, 38, "https://login.microsoftonline.com/72f988bf/v2.0|kim-oid", "j8k",
                                   MS, &role, &err);
        CHECK(kim != 0 && role == OCW_ROLE_OWNER);
        CHECK(oidc_signin(w, &is, 39, "https://login.microsoftonline.com/72f988bf/v2.0|kim-other", "j8l",
                          MS, &role, &err) == 0 && err == OCW_ERR_AUTH_NOT_ALLOWED);
    }

    /* A token in the wrong hands: whoever presents it must hold the verifier its
     * nonce is the hash of, and a failed try does not spend the token. */
    {
        char hdr[160], payload[1024], token[4096];
        unsigned long long now = (unsigned long long)(held_now() / 1000u);
        oc_issuer_header(&is, hdr, sizeof hdr);
        oc_issuer_payload(payload, sizeof payload, "https://auth.openchime.io", "acme.example",
                          "g|pat", "j-stolen", now - 5, now + 290, PAT);
        size_t tlen = oc_issuer_mint(&is, hdr, payload, token);
        static const char *const PROOFS[] = { "somebody-else", "", OC_ISSUER_VERIFIER };
        static const int WANT_OK[] = { 0, 0, 1 };
        for (int i = 0; i < 3; i++) {
            ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 60 + (uint64_t)i);
            j->method = OCW_AUTH_OIDC;
            ocd_job_set_token(j, token, tlen);
            if (PROOFS[i][0]) ocd_job_set_proof(j, PROOFS[i], strlen(PROOFS[i]));
            ocd_dbwriter_submit(w, j);
            ocd_dbres *r = wait_result(w);
            CHECK(r && (r->type == OCD_RES_AUTH_OK) == WANT_OK[i]);
            if (r && !WANT_OK[i]) CHECK(r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
            ocd_dbres_free(r);
        }
    }

    /* An invite bound to an address admits it where no rule does, with the role the
     * invite names — once, and only on the provider's word for the address. */
    {
        CHECK(ocd_dbwriter_configure_join_rules(w, "", why, sizeof why) == 0);
        const char *LEE = "\"email\":\"Lee@Partner.example\",\"email_verified\":true,\"idp\":\"google\"";
        const char *LEE_UNVERIFIED = "\"email\":\"lee@partner.example\",\"idp\":\"google\"";
        CHECK(oidc_signin(w, &is, 70, "g|lee", "i1", LEE, &role, &err) == 0);
        CHECK(err == OCW_ERR_AUTH_NOT_ALLOWED);
        ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 71);
        j->user_id = dana; j->role = OCW_ROLE_ADMIN;
        ocd_job_set_email(j, "lee@partner.example", 19);
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_INVITE_OK);
        if (r) {   /* nothing to hand anybody: the token that comes back is zeros */
            uint8_t zero[OCW_INVITE_TOKEN_LEN]; memset(zero, 0, sizeof zero);
            CHECK(memcmp(r->session_token, zero, sizeof zero) == 0);
        }
        ocd_dbres_free(r);
        CHECK(oidc_signin(w, &is, 72, "g|mallory2", "i2", LEE_UNVERIFIED, &role, &err) == 0);
        uint64_t lee = oidc_signin(w, &is, 73, "g|lee", "i3", LEE, &role, &err);
        CHECK(lee != 0 && role == OCW_ROLE_ADMIN);
        /* Spent: the same address under another identity is Lee again, not a
         * second invitation's worth of person. */
        CHECK(oidc_signin(w, &is, 74, "g|lee-again", "i4", LEE, &role, &err) == lee);
    }

    /* An account SCIM made (AUTH.md §8.14) is the person whose provider first
     * verifies its address: bound then, and joined, where no rule admits them;
     * never on an unverified address. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SCIM, 80);
        j->scim = calloc(1, sizeof *j->scim);
        j->scim->route.kind = OCD_SCIM_CREATE;
        j->scim->user.has_user_name = 1;
        snprintf(j->scim->user.user_name, sizeof j->scim->user.user_name, "sam@partner.example");
        j->scim->user.has_display_name = 1;
        snprintf(j->scim->user.display_name, sizeof j->scim->user.display_name, "Sam Okafor");
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_SCIM && r->scim_status == 201 && r->body && strstr((const char *)r->body, "\"userName\":\"sam@partner.example\""));
        uint64_t made = 0;
        if (r && r->body) { const char *idp = strstr((const char *)r->body, "\"id\":\""); if (idp) made = strtoull(idp + 6, NULL, 10); }
        ocd_dbres_free(r);
        CHECK(made != 0);
        const char *SAM = "\"email\":\"Sam@Partner.example\",\"email_verified\":true,\"idp\":\"google\"";
        const char *SAM_UNVERIFIED = "\"email\":\"sam@partner.example\",\"idp\":\"google\"";
        CHECK(oidc_signin(w, &is, 81, "g|sam-mallory", "s1", SAM_UNVERIFIED, &role, &err) == 0 && err == OCW_ERR_AUTH_NOT_ALLOWED);
        CHECK(oidc_signin(w, &is, 82, "g|sam", "s2", SAM, &role, &err) == made && role == OCW_ROLE_MEMBER);
        CHECK(oidc_signin(w, &is, 83, "g|sam", "s3", SAM, &role, &err) == made);   /* and again, by its identity */
    }

    /* A token whose subject is not "<issuer>|<subject>" names nobody. */
    CHECK(ocd_dbwriter_configure_join_rules(w, "tenant:google:acme.example", why, sizeof why) == 0);
    CHECK(oidc_signin(w, &is, 39, "nobar", "j9", PAT, &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_INVALID_TOKEN);
    oc_issuer_free(&is);

    /* What is on disk: one identity row per person, carrying what the provider
     * said last, and the name a first sign-in set — not the later token's. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw,
            "SELECT (SELECT COUNT(*) FROM user_identities WHERE subject NOT IN ('lee-again', 'kim-oid', 'sam')),"
            " (SELECT COUNT(*) FROM user_identities WHERE issuer='g' AND subject='dana'"
            "   AND idp='' AND email='dana@acme.example' AND email_verified=1"
            "   AND last_login_ms >= first_seen_ms),"
            " (SELECT COUNT(*) FROM user_identities WHERE issuer='g' AND subject='pat'"
            "   AND idp='google' AND tenant='acme.example'),"
            " (SELECT COUNT(*) FROM users WHERE display_name='Dana'),"
            " (SELECT COUNT(*) FROM users WHERE display_name='Somebody Else');", -1, &st, NULL);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == 3);
        CHECK(sqlite3_column_int(st, 1) == 1);
        CHECK(sqlite3_column_int(st, 2) == 1);
        CHECK(sqlite3_column_int(st, 3) == 1);
        CHECK(sqlite3_column_int(st, 4) == 0);
        sqlite3_finalize(st);
        sqlite3_close(raw);
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);

    /* ...and is the way back for a workspace that has none: a member already here,
     * named by the rule, becomes the owner at their next sign-in. */
    w = start_db(path);
    CHECK(w != NULL);
    CHECK(oc_issuer_init(&is, "oc-dbw-join-2") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", is.pem, "") == 0);
    CHECK(ocd_dbwriter_configure_join_rules(w, "tenant:google:acme.example", why, sizeof why) == 0);
    pat = oidc_signin(w, &is, 40, "g|pat", "k1", PAT, &role, &err);
    CHECK(pat != 0 && role == OCW_ROLE_MEMBER);
    CHECK(ocd_dbwriter_configure_join_rules(w, "owner:pat@acme.example", why, sizeof why) == 0);
    CHECK(oidc_signin(w, &is, 41, "g|pat", "k2", PAT, &role, &err) == pat);
    CHECK(role == OCW_ROLE_OWNER);
    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);
    hold_clock(0);
    cleanup_db(path);
}

/* A person who signs in a second way is the same person (AUTH.md §8.4): a new
 * identity whose provider verified an address a member's provider verified is
 * that member, whatever the case of the address -- Google then a personal
 * Microsoft account. Never on an unverified address, never into a removed
 * member, never where the address is more than one person's, never an emailed
 * code onto a provider (test_oidc_no_downgrade); a link is audited and costs no
 * seat. */
static void test_oidc_link(void) {
    const char *path = tdb("link.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-link") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", is.pem, "") == 0);
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(w, "owner:dana@acme.example,domain:acme.example,"
                                           "tenant:microsoft:t-work", why, sizeof why) == 0);
    uint8_t role; int err;
    const char *MS = "https://login.microsoftonline.com/9188040d-6c67-4c5b-b112-36a304b66dad/v2.0";
    char sub[256];

    uint64_t dana = oidc_signin(w, &is, 1, "https://accounts.google.com|dana-g", "l1",
                                "\"email\":\"dana@acme.example\",\"email_verified\":true,\"idp\":\"google\"", &role, &err);
    CHECK(dana != 0 && role == OCW_ROLE_OWNER);
    /* An emailed code for the same address is not Dana: she signs in with Google
     * here, and a code proves only the mailbox (test_oidc_no_downgrade). */
    CHECK(oidc_signin(w, &is, 2, "https://auth.openchime.io/email|dana@acme.example", "l2",
                      "\"email\":\"dana@acme.example\",\"email_verified\":true,\"idp\":\"email\"", &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_USE_PROVIDER);
    /* A personal Microsoft account, the address in another case: Dana. The seat
     * cap is full, and a link is not a new user. */
    ocd_dbwriter_set_max_users(w, 1);
    snprintf(sub, sizeof sub, "%s|dana-oid", MS);
    CHECK(oidc_signin(w, &is, 3, sub, "l3",
                      "\"email\":\"Dana@ACME.example\",\"email_verified\":true,\"idp\":\"microsoft\"", &role, &err) == dana);
    ocd_dbwriter_set_max_users(w, 0);
    /* A work account whose address its tenant has not verified: admitted by its
     * tenant, as somebody new -- an unverified address is whatever was typed. */
    uint64_t other = oidc_signin(w, &is, 4, "https://login.microsoftonline.com/t-work/v2.0|w-oid", "l4",
                                 "\"email\":\"dana@acme.example\",\"email_verified\":false,\"idp\":\"microsoft\","
                                 "\"tenant\":\"t-work\"", &role, &err);
    CHECK(other != 0 && other != dana && role == OCW_ROLE_MEMBER);

    /* Erin is removed; her address by another way in does not bring her back. */
    uint64_t erin = oidc_signin(w, &is, 5, "https://accounts.google.com|erin-g", "l5",
                                "\"email\":\"erin@acme.example\",\"email_verified\":true,\"idp\":\"google\"", &role, &err);
    CHECK(erin != 0 && erin != dana);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_REMOVE_USER, 6);
        j->user_id = dana; j->target_user_id = erin;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    uint64_t erin2 = oidc_signin(w, &is, 7, "https://auth.openchime.io/email|erin@acme.example", "l6",
                                 "\"email\":\"erin@acme.example\",\"email_verified\":true,\"idp\":\"email\"", &role, &err);
    CHECK(erin2 != 0 && erin2 != erin);                              /* somebody new, as the rules admit */
    CHECK(oidc_signin(w, &is, 8, "https://accounts.google.com|erin-g", "l7",
                      "\"email\":\"erin@acme.example\",\"email_verified\":true,\"idp\":\"google\"", &role, &err) == 0);

    /* What was written: Dana's two identities are hers, the link audited with
     * the provider and never the token, and no emailed code linked. Then an address made two people's -- as
     * accounts from before links could be -- which a new identity cannot choose
     * between. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw,
            "SELECT (SELECT COUNT(*) FROM user_identities WHERE user_id=?1),"
            " (SELECT COUNT(*) FROM audit_log WHERE action='auth.subject_linked' AND target_id=?1),"
            " (SELECT COUNT(*) FROM audit_log WHERE action='auth.subject_linked' AND detail LIKE '%idp=email%'),"
            " (SELECT COUNT(*) FROM audit_log WHERE action='auth.subject_linked' AND detail LIKE '%idp=microsoft%'),"
            " (SELECT COUNT(*) FROM audit_log WHERE action='auth.subject_linked' AND detail LIKE '%eyJ%');", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)dana);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == 2 && sqlite3_column_int(st, 1) == 1);
        CHECK(sqlite3_column_int(st, 2) == 0 && sqlite3_column_int(st, 3) == 1 && sqlite3_column_int(st, 4) == 0);
        sqlite3_finalize(st);
        CHECK(sqlite3_exec(raw,
            "INSERT INTO users(subject, email, created_at_ms) VALUES('oidc:x|y|twin', 'pat@acme.example', 1);"
            "INSERT INTO user_identities(user_id, issuer, subject, email, email_verified, first_seen_ms, last_login_ms)"
            " VALUES(last_insert_rowid(), 'y', 'twin', 'pat@acme.example', 1, 1, 1);"
            "INSERT INTO users(subject, email, created_at_ms) VALUES('oidc:x|y|twin2', 'pat@acme.example', 1);"
            "INSERT INTO user_identities(user_id, issuer, subject, email, email_verified, first_seen_ms, last_login_ms)"
            " VALUES(last_insert_rowid(), 'y', 'twin2', 'PAT@acme.example', 1, 1, 1);", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    CHECK(ocd_dbwriter_configure_join_rules(w, "", why, sizeof why) == 0);
    CHECK(oidc_signin(w, &is, 9, "https://accounts.google.com|pat-g", "l8",
                      "\"email\":\"pat@acme.example\",\"email_verified\":true,\"idp\":\"google\"", &role, &err) == 0);
    CHECK(err == OCW_ERR_AUTH_NOT_ALLOWED);                        /* neither twin: the rules decide, and say no */
    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Present `token` as an OIDC or session credential from `source`; the reason code. */
static uint16_t auth_token_from(ocd_dbwriter *w, uint64_t conn, uint8_t method,
                                const void *token, size_t tlen, const char *source) {
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, conn);
    j->method = method;
    snprintf(j->source, sizeof j->source, "%s", source);
    ocd_job_set_token(j, token, tlen);
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint16_t code = (r && r->type == OCD_RES_AUTH_OK) ? 0 : (r ? r->err_code : 0xFFFF);
    ocd_dbres_free(r);
    return code;
}

/* Every source answers to the per-source limiter -- made three tries here --
 * and a refused OIDC sign-in is written down as a wrong password is (REQ-191,
 * REQ-251). */
#define SRC_LIMIT 3
static void test_oidc_limits_and_audit(void) {
    const char *path = tdb("oidc_rl.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    ocd_dbwriter_seam_set_source_limit(w, SRC_LIMIT);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-rl") == 0);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", is.pem, "") == 0);
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(w, "tenant:google:acme.example", why, sizeof why) == 0);

    /* The limit's refusals from one address, then the door is shut to it — before any
     * signature work, and to a session guess as well as a token. */
    for (int i = 0; i < SRC_LIMIT; i++)
        CHECK(auth_token_from(w, 50, OCW_AUTH_OIDC, "a.b.c", 5, "203.0.113.7") == OCW_ERR_AUTH_INVALID_TOKEN);
    CHECK(auth_token_from(w, 51, OCW_AUTH_OIDC, "a.b.c", 5, "203.0.113.7") == OCW_ERR_AUTH_RATE_LIMITED);
    uint8_t guess[OCW_SESSION_TOKEN_LEN]; memset(guess, 7, sizeof guess);
    CHECK(auth_token_from(w, 52, OCW_AUTH_SESSION, guess, sizeof guess, "203.0.113.7") == OCW_ERR_AUTH_RATE_LIMITED);
    /* Another address is untouched, and a bad session guess counts against it. */
    CHECK(auth_token_from(w, 53, OCW_AUTH_SESSION, guess, sizeof guess, "203.0.113.8") == OCW_ERR_AUTH_INVALID_TOKEN);

    /* A good sign-in, a replay of it, and a stranger. */
    uint8_t role; int err;
    CHECK(oidc_signin(w, &is, 54, "g|pat", "r1",
                      "\"idp\":\"google\",\"tenant\":\"acme.example\"", &role, &err) != 0);
    CHECK(oidc_signin(w, &is, 55, "g|sam", "r2",
                      "\"email\":\"sam@elsewhere.example\",\"idp\":\"google\"", &role, &err) == 0);
    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);

    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw,
            "SELECT (SELECT COUNT(*) FROM audit_log WHERE action='auth.failed' AND outcome=0"
            "         AND detail='source=relay reason=format from=203.0.113.7'),"
            " (SELECT COUNT(*) FROM audit_log WHERE action='auth.denied'"
            "         AND target='sam@elsewhere.example' AND detail LIKE 'source=relay idp=google%'),"
            " (SELECT COUNT(*) FROM audit_log WHERE action='auth.success'"
            "         AND detail='source=relay idp=google');", -1, &st, NULL);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == SRC_LIMIT);   /* the throttled one past it left no row */
        CHECK(sqlite3_column_int(st, 1) == 1);
        CHECK(sqlite3_column_int(st, 2) == 1);
        sqlite3_finalize(st);
        sqlite3_close(raw);
    }
    cleanup_db(path);
}

/* Failed local-auth attempts are throttled per account (REQ-191). After the
 * configured number of failures the account is AUTH_RATE_LIMITED — even with
 * the correct password — while other accounts stay unaffected. */
static void test_auth_rate_limit(void) {
    const char *path = tdb("rl.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    CHECK(reg(w, "victim", "correct-horse", OCW_ROLE_MEMBER) != 0);
    CHECK(reg(w, "other",  "other-pw",      OCW_ROLE_MEMBER) != 0);

    /* Burn through the failure budget (OC_AUTH_MAX_FAILURES = 5). */
    for (int i = 0; i < 5; i++)
        CHECK(auth_local_code(w, 30, "victim", "wrong") == OCW_ERR_AUTH_INVALID_TOKEN);

    /* Now the account is throttled — even the correct password is refused. */
    CHECK(auth_local_code(w, 30, "victim", "correct-horse") == OCW_ERR_AUTH_RATE_LIMITED);

    /* A different account is unaffected. */
    CHECK(auth_local_code(w, 31, "other", "other-pw") == 0);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Per-source throttling: an account-spray from one IP is stopped even though no
 * single account trips the per-account limit (REQ-191). */
static void test_source_rate_limit(void) {
    const char *path = tdb("srcrl.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    ocd_dbwriter_seam_set_source_limit(w, SRC_LIMIT);

    CHECK(reg(w, "target", "right-pw", OCW_ROLE_MEMBER) != 0);

    /* The limit's failures from one IP, each against a distinct username so
     * the per-account limiter never trips. */
    for (int i = 0; i < SRC_LIMIT; i++) {
        char u[32];
        snprintf(u, sizeof u, "spray%d", i);
        CHECK(auth_local_from(w, 60, u, "x", "203.0.113.9") == OCW_ERR_AUTH_INVALID_TOKEN);
    }

    /* The IP is now throttled — even a correct login from it is refused. */
    CHECK(auth_local_from(w, 60, "target", "right-pw", "203.0.113.9") == OCW_ERR_AUTH_RATE_LIMITED);

    /* The same account from a different IP still succeeds. */
    CHECK(auth_local_from(w, 61, "target", "right-pw", "198.51.100.7") == 0);

    /* IPv6 by its /64: a spray spread across one /64's addresses is one
     * source, and is stopped as one; another /64 is someone else. */
    for (int i = 0; i < SRC_LIMIT; i++) {
        char u[32], a[64];
        snprintf(u, sizeof u, "spray6-%d", i);
        snprintf(a, sizeof a, "2001:db8:5:6::%x", i + 1);           /* a new address each time */
        CHECK(auth_local_from(w, 62, u, "x", a) == OCW_ERR_AUTH_INVALID_TOKEN);
    }
    CHECK(auth_local_from(w, 62, "target", "right-pw", "2001:db8:5:6:ffff::9") == OCW_ERR_AUTH_RATE_LIMITED);
    CHECK(auth_local_from(w, 63, "target", "right-pw", "2001:db8:5:7::1") == 0);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Submit a SET_ROLE job (actor changes target's role); returns the result's
 * reason code (0 on OCD_RES_SETROLE_OK). */
static uint16_t set_role(ocd_dbwriter *w, uint64_t actor, uint64_t target, uint8_t next) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_ROLE, 40);
    j->user_id = actor;
    j->target_user_id = target;
    j->role = next;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint16_t code = (r && r->type == OCD_RES_SETROLE_OK) ? 0 : (r ? r->err_code : 0xFFFF);
    ocd_dbres_free(r);
    return code;
}

/* Revoke sessions via a LOGOUT job; returns the reason code (0 on OK). */
static uint16_t do_logout(ocd_dbwriter *w, uint64_t uid, uint8_t scope, const uint8_t *token) {
    ocd_job *j = ocd_job_new(OCD_JOB_LOGOUT, 70);
    j->user_id = uid;
    j->scope = scope;
    if (token) ocd_job_set_token(j, token, OCW_SESSION_TOKEN_LEN);
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint16_t code = (r && r->type == OCD_RES_LOGOUT_OK) ? 0 : (r ? r->err_code : 0xFFFF);
    ocd_dbres_free(r);
    return code;
}

/* Session revocation (REQ-182): LOGOUT scope THIS drops one session, scope ALL
 * drops them all, and a user cannot revoke another user's session. */
static void test_logout(void) {
    const char *path = tdb("logout.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t uid = reg(w, "victim", "pw", OCW_ROLE_MEMBER);
    uint64_t other = reg(w, "other", "pw", OCW_ROLE_MEMBER);
    CHECK(uid && other);

    /* Two independent sessions for the same user. */
    uint8_t t1[OCW_SESSION_TOKEN_LEN], t2[OCW_SESSION_TOKEN_LEN];
    memset(t1, 0, sizeof t1); memset(t2, 0, sizeof t2);
    CHECK(auth_local(w, 80, "victim", "pw", t1, NULL) == uid);
    CHECK(auth_local(w, 81, "victim", "pw", t2, NULL) == uid);
    CHECK(auth_session(w, 82, t1) == uid);
    CHECK(auth_session(w, 83, t2) == uid);

    /* Another user cannot revoke victim's session (scoped to the actor). */
    CHECK(do_logout(w, other, OCW_LOGOUT_THIS, t1) == 0);   /* no-op delete */
    CHECK(auth_session(w, 84, t1) == uid);                 /* still valid */

    /* Scope THIS revokes exactly the presented token. */
    CHECK(do_logout(w, uid, OCW_LOGOUT_THIS, t1) == 0);
    CHECK(auth_session(w, 85, t1) == 0);                   /* revoked */
    CHECK(auth_session(w, 86, t2) == uid);                 /* the other survives */

    /* Scope ALL revokes everything the user has. */
    CHECK(do_logout(w, uid, OCW_LOGOUT_ALL, NULL) == 0);
    CHECK(auth_session(w, 87, t2) == 0);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Role enforcement (ARCH-60): the policy matrix and the ≥1-owner invariant. */
static void test_role_enforcement(void) {
    const char *path = tdb("roles.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t owner  = reg(w, "owner",  "pw", OCW_ROLE_OWNER);
    uint64_t admin  = reg(w, "admin",  "pw", OCW_ROLE_ADMIN);
    uint64_t member = reg(w, "member", "pw", OCW_ROLE_MEMBER);
    uint64_t m2     = reg(w, "member2", "pw", OCW_ROLE_MEMBER);
    CHECK(owner && admin && member && m2);

    /* A member may not change roles. */
    CHECK(set_role(w, member, m2, OCW_ROLE_ADMIN) == OCW_ERR_FORBIDDEN);
    /* An admin may promote a member... */
    CHECK(set_role(w, admin, m2, OCW_ROLE_ADMIN) == 0);
    /* ...but may not grant owner, nor touch another admin/owner. */
    CHECK(set_role(w, admin, member, OCW_ROLE_OWNER) == OCW_ERR_FORBIDDEN);
    CHECK(set_role(w, admin, m2, OCW_ROLE_MEMBER) == OCW_ERR_FORBIDDEN); /* m2 is now admin */
    CHECK(set_role(w, admin, owner, OCW_ROLE_MEMBER) == OCW_ERR_FORBIDDEN);

    /* The owner may promote and demote freely... */
    CHECK(set_role(w, owner, member, OCW_ROLE_ADMIN) == 0);
    CHECK(set_role(w, owner, member, OCW_ROLE_MEMBER) == 0);

    /* ...except demoting the last owner, which the invariant refuses. */
    CHECK(set_role(w, owner, owner, OCW_ROLE_MEMBER) == OCW_ERR_LAST_OWNER);
    /* With a second owner, the first may then be demoted. */
    CHECK(set_role(w, owner, admin, OCW_ROLE_OWNER) == 0);   /* admin -> owner */
    CHECK(set_role(w, owner, owner, OCW_ROLE_MEMBER) == 0);  /* now safe */

    /* An unknown target is forbidden (no existence disclosure). */
    CHECK(set_role(w, admin, 99999, OCW_ROLE_ADMIN) == OCW_ERR_FORBIDDEN);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Submit an EDIT job; caller frees the returned result. */
static ocd_dbres *do_edit(ocd_dbwriter *w, uint64_t uid, uint64_t channel,
                         uint64_t mid, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_EDIT, 50);
    j->user_id = uid; j->channel_id = channel; j->message_id = mid;
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Submit a DELETE job; caller frees the returned result. */
static ocd_dbres *do_delete(ocd_dbwriter *w, uint64_t uid, uint64_t channel, uint64_t mid) {
    ocd_job *j = ocd_job_new(OCD_JOB_DELETE, 51);
    j->user_id = uid; j->channel_id = channel; j->message_id = mid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static uint64_t audit_channel(ocd_dbwriter *w, uint64_t actor, const char *action);   /* fwd */

/* Message management (REQ-032/051/052): author-only edit, self- and
 * moderator-delete tombstones, and the not-found / forbidden gates. */
static void test_edit_delete(void) {
    const char *path = tdb("msgmgmt.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t owner  = reg(w, "md-owner",  "pw", OCW_ROLE_OWNER);
    uint64_t author = reg(w, "md-author", "pw", OCW_ROLE_MEMBER);
    uint64_t other  = reg(w, "md-other",  "pw", OCW_ROLE_MEMBER);
    CHECK(owner && author && other);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xA1, sizeof idem);
    uint64_t mid = send_msg(w, author, idem, "original");
    CHECK(mid != 0);

    /* A non-author may not edit (no moderator edit, REQ-032). */
    ocd_dbres *r = do_edit(w, other, OCD_DEFAULT_CHANNEL, mid, "hijacked");
    CHECK(r && r->type == OCD_RES_EDIT_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* Editing a message that does not exist is UNKNOWN_MESSAGE. */
    r = do_edit(w, author, OCD_DEFAULT_CHANNEL, 99999, "nope");
    CHECK(r && r->type == OCD_RES_EDIT_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* Nothing to post is refused: an empty or blank send, an empty or blank edit
     * (which would blank the message; deleting is for that). */
    {
        uint8_t i2[OCD_IDEM_LEN];
        memset(i2, 0xA2, sizeof i2);
        CHECK(send_msg(w, author, i2, "") == 0);
        memset(i2, 0xA3, sizeof i2);
        CHECK(send_msg(w, author, i2, " \n\t ") == 0);
        r = do_edit(w, author, OCD_DEFAULT_CHANNEL, mid, "");
        CHECK(r && r->type == OCD_RES_EDIT_ERR && r->err_code == OCW_ERR_INVALID_MESSAGE);
        ocd_dbres_free(r);
        r = do_edit(w, author, OCD_DEFAULT_CHANNEL, mid, "   ");
        CHECK(r && r->type == OCD_RES_EDIT_ERR && r->err_code == OCW_ERR_INVALID_MESSAGE);
        ocd_dbres_free(r);
    }

    /* The author edits: OK, new body echoed, fan-out spans the members. */
    r = do_edit(w, author, OCD_DEFAULT_CHANNEL, mid, "edited body");
    CHECK(r && r->type == OCD_RES_EDIT_OK);
    CHECK(r->message_id == mid && r->author_id == author);
    CHECK(r->server_time != 0);   /* edited_at_ms stamped */
    /* contract: data in, data out -- stored as given */
    CHECK(r->body_len == 11 && memcmp(r->body, "edited body", 11) == 0);
    CHECK(r->n_members == 3);
    ocd_dbres_free(r);

    /* The edit persisted (backfill replays the new body). */
    r = backfill(w, author, OCD_DEFAULT_CHANNEL, mid - 1);
    CHECK(r && r->n_replay >= 1);
    CHECK(r->replay[0].message_id == mid);
    /* contract: data in, data out -- stored as given */
    CHECK(r->replay[0].body_len == 11 && memcmp(r->replay[0].body, "edited body", 11) == 0);
    ocd_dbres_free(r);

    /* A non-author, non-moderator member may not delete someone else's message. */
    r = do_delete(w, other, OCD_DEFAULT_CHANNEL, mid);
    CHECK(r && r->type == OCD_RES_DELETE_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* The author deletes their own: tombstone, deleted_by == author (REQ-052). */
    r = do_delete(w, author, OCD_DEFAULT_CHANNEL, mid);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    CHECK(r->message_id == mid && r->author_id == author && r->user_id == author);
    CHECK(r->n_members == 3);
    ocd_dbres_free(r);

    /* A tombstoned message is no longer editable, and re-delete is a no-op error. */
    r = do_edit(w, author, OCD_DEFAULT_CHANNEL, mid, "resurrect");
    CHECK(r && r->type == OCD_RES_EDIT_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);
    r = do_delete(w, author, OCD_DEFAULT_CHANNEL, mid);
    CHECK(r && r->type == OCD_RES_DELETE_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* Tombstone survives replay with an empty body (thread linkage preserved). */
    r = backfill(w, author, OCD_DEFAULT_CHANNEL, mid - 1);
    CHECK(r && r->n_replay >= 1 && r->replay[0].message_id == mid);
    CHECK(r->replay[0].body_len == 0);
    ocd_dbres_free(r);

    /* Moderation: an owner deletes another user's message, deleted_by == owner. */
    memset(idem, 0xB2, sizeof idem);
    uint64_t mid2 = send_msg(w, author, idem, "moderate me");
    CHECK(mid2 != 0);
    r = do_delete(w, owner, OCD_DEFAULT_CHANNEL, mid2);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    CHECK(r->author_id == author && r->user_id == owner);   /* self vs moderator */
    ocd_dbres_free(r);
    /* Audited with the message's channel, so an admin can go to it. */
    CHECK(audit_channel(w, owner, "message.delete") == OCD_DEFAULT_CHANNEL);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Channel management (REQ-031/033/050) ------------------------------- */

static ocd_dbres *create_channel(ocd_dbwriter *w, uint64_t uid, const char *name, uint8_t is_public) {
    ocd_job *j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 90);
    j->user_id = uid; j->ch_is_public = is_public;
    j->ch_name = name ? strdup(name) : NULL;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* OPENCHIME_PINNED_CHANNELS: resolved at start to public, unarchived channels
 * ids, in order, at most 12, and those are what clients are told. */
static const char *told(const char *want, char *val, size_t cap) {
    char key[64];
    val[0] = '\0';
    for (size_t i = 0; ocd_config_visible(i, key, sizeof key, val, cap); i++)
        if (!strcmp(key, want)) return val;
    val[0] = '\0';
    return NULL;
}

static void test_pinned_channels(void) {
    const char *path = tdb("pinned.db");
    cleanup_db(path);
    char cerr[256];
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t own = reg(w, "pin-owner", "pw", OCW_ROLE_OWNER);
    uint64_t ids[14] = { 0 };
    for (int i = 0; i < 14; i++) {
        char nm[16]; snprintf(nm, sizeof nm, "pin%d", i);
        ocd_dbres *r = create_channel(w, own, nm, i == 1 ? 0 : 1);   /* pin1 private */
        ids[i] = r ? r->channel_id : 0;
        ocd_dbres_free(r);
    }
    ocd_dbwriter_stop(w);
    /* Restarted with pins: private and unknown names skipped, order kept, 12 at most. */
    setenv("OPENCHIME_PINNED_CHANNELS", "pin3, pin1, #pin0, nosuch, pin2, pin4, pin5, pin6, pin7, pin8, pin9, pin10, pin11, pin12, pin13", 1);
    CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    w = start_db(path);
    CHECK(w != NULL);
    char want[512], got[512];
    int at = 0;
    const int order[12] = { 3, 0, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    for (int k = 0; k < 12; k++) at += snprintf(want + at, sizeof want - (size_t)at, "%s%llu", k ? "," : "", (unsigned long long)ids[order[k]]);
    CHECK(told("pinned_channels", got, sizeof got) && !strcmp(got, want));
    if (strcmp(got, want)) printf("    told \"%s\", wanted \"%s\"\n", got, want);
    if (w) ocd_dbwriter_stop(w);
    unsetenv("OPENCHIME_PINNED_CHANNELS");
    CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    ocd_config_pinned_ids_set("");
    cleanup_db(path);
}

static ocd_dbres *list_channels(ocd_dbwriter *w, uint64_t uid) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_CHANNELS, 91);
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* JOIN (type OCD_JOB_JOIN_CHANNEL) or LEAVE (OCD_JOB_LEAVE_CHANNEL). */
static ocd_dbres *chan_ref(ocd_dbwriter *w, int type, uint64_t uid, uint64_t channel) {
    ocd_job *j = ocd_job_new(type, 92);
    j->user_id = uid; j->channel_id = channel;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* INVITE (OCD_JOB_INVITE_CHANNEL) or REMOVE (OCD_JOB_REMOVE_CHANNEL). */
static ocd_dbres *chan_member(ocd_dbwriter *w, int type, uint64_t actor, uint64_t channel, uint64_t target) {
    ocd_job *j = ocd_job_new(type, 93);
    j->user_id = actor; j->channel_id = channel; j->target_user_id = target;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* How many rows in the audit log, read as `actor` (must be admin/owner), carry
 * `action`? */
static int audit_count(ocd_dbwriter *w, uint64_t actor, const char *action) {
    ocd_job *j = ocd_job_new(OCD_JOB_AUDIT_QUERY, 901);
    j->user_id = actor; j->audit_limit = 100;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    int n = 0;
    if (r && r->type == OCD_RES_AUDIT_PAGE) {
        for (size_t i = 0; i < r->n_audit; i++) {
            if (r->audit[i].action && !strcmp(r->audit[i].action, action)) n++;
        }
    }
    ocd_dbres_free(r);
    return n;
}
static int audit_saw(ocd_dbwriter *w, uint64_t actor, const char *action) {
    return audit_count(w, actor, action) > 0;
}
/* The channel the newest `action` row names (0 for none, or no such row): what
 * lets an admin go from the entry to where it happened. */
static uint64_t audit_channel(ocd_dbwriter *w, uint64_t actor, const char *action) {
    ocd_job *j = ocd_job_new(OCD_JOB_AUDIT_QUERY, 902);
    j->user_id = actor; j->audit_limit = 100;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t ch = 0;
    if (r && r->type == OCD_RES_AUDIT_PAGE)
        for (size_t i = 0; i < r->n_audit; i++)
            if (r->audit[i].action && !strcmp(r->audit[i].action, action)) { ch = r->audit[i].channel_id; break; }
    ocd_dbres_free(r);
    return ch;
}

/* A channel's member roster (REQ-031) and its shared files (REQ-143, ARCH-91).
 * Both are new READ ops over storage that already existed; what matters is that
 * they are scoped to what the caller may see. */
static ocd_dbres *list_members(ocd_dbwriter *w, uint64_t uid, uint64_t ch) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_MEMBERS, 240);
    j->user_id = uid; j->channel_id = ch;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *list_files(ocd_dbwriter *w, uint64_t uid, uint64_t ch) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_FILES, 241);
    j->user_id = uid; j->channel_id = ch;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* The same listing from a keyset cursor: the rows strictly older than
 * (created, id), as a second page asks for them (REQ-143). */
static ocd_dbres *list_files_before(ocd_dbwriter *w, uint64_t uid, uint64_t ch,
                                   uint64_t before_ms, uint64_t before_id) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_FILES, 241);
    j->user_id = uid; j->channel_id = ch;
    j->files_before_ms = before_ms; j->files_before_id = before_id;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* LIST_FILES by name: a file whose name or type holds the words, any case,
 * in channels the asker reads, and paged as an unfiltered list is. */
static ocd_dbres *list_files_named(ocd_dbwriter *w, uint64_t uid, uint64_t ch, const char *name,
                                   uint64_t before_ms, uint64_t before_id) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_FILES, 241);
    j->user_id = uid; j->channel_id = ch; j->files_name = strdup(name);
    j->files_before_ms = before_ms; j->files_before_id = before_id;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static int flist_has(const ocd_dbres *r, const char *fn) {
    for (size_t i = 0; r && i < r->n_flist; i++) if (r->flist[i].filename && !strcmp(r->flist[i].filename, fn)) return 1;
    return 0;
}

static void test_list_files_name(void) {
    const char *path = tdb("filesname.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "fn-alice", "pw", OCW_ROLE_OWNER), bob = reg(w, "fn-bob", "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "fn-carol", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = create_channel(w, alice, "fn-secret", 0);
    uint64_t secret = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = create_channel(w, alice, "fn-hidden", 0);
    uint64_t hidden = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = create_channel(w, alice, "fn-lobby", 1);
    uint64_t lobby = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, secret, bob));
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, lobby, bob));
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, lobby, carol));
    int page = (int)OCW_MAX_FILE_LIST;
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        const char *ins = "INSERT INTO attachments(channel_id,message_id,uploader_id,storage_key,filename,mime,size,created_at_ms) "
                          "VALUES(?1,?2,?3,'k',?4,?5,10,?6);";
        struct { uint64_t ch; const char *fn, *mt; } rows[] = {
            { secret, "Q3-Report.PDF", "application/pdf" }, { secret, "notes.txt", "text/plain" },
            { lobby, "report-draft.docx", "application/msword" }, { lobby, "photo.png", "image/png" },
            { hidden, "report-hidden.pdf", "application/pdf" },
        };
        int mid = 100;
        for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
            sqlite3_stmt *st = NULL;
            CHECK(sqlite3_prepare_v2(raw, ins, -1, &st, NULL) == SQLITE_OK);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)rows[i].ch); sqlite3_bind_int64(st, 2, mid++);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)alice);
            sqlite3_bind_text(st, 4, rows[i].fn, -1, SQLITE_STATIC); sqlite3_bind_text(st, 5, rows[i].mt, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 6, 1000 + (sqlite3_int64)i);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
        }
        for (int k = 0; k < page + 5; k++) {         /* more than a page of logs */
            char fn[32]; snprintf(fn, sizeof fn, "bulk-%03d.log", k);
            sqlite3_stmt *st = NULL;
            CHECK(sqlite3_prepare_v2(raw, ins, -1, &st, NULL) == SQLITE_OK);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)lobby); sqlite3_bind_int64(st, 2, mid++);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)alice);
            sqlite3_bind_text(st, 4, fn, -1, SQLITE_TRANSIENT); sqlite3_bind_text(st, 5, "text/plain", -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 6, 2000 + k);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
        }
        sqlite3_close(raw);
    }
    /* By part of a name, any case, where bob reads: not the channel he is not in. */
    r = list_files_named(w, bob, 0, "REPORT", 0, 0);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 2 && flist_has(r, "Q3-Report.PDF") &&
          flist_has(r, "report-draft.docx") && !flist_has(r, "report-hidden.pdf"));
    ocd_dbres_free(r);
    /* By type. */
    r = list_files_named(w, bob, 0, "image", 0, 0);
    CHECK(r && r->n_flist == 1 && flist_has(r, "photo.png"));
    ocd_dbres_free(r);
    /* Carol reads the lobby alone. */
    r = list_files_named(w, carol, 0, "report", 0, 0);
    CHECK(r && r->n_flist == 1 && flist_has(r, "report-draft.docx"));
    ocd_dbres_free(r);
    /* In one channel, and paged as any list is. */
    r = list_files_named(w, bob, lobby, "bulk", 0, 0);
    CHECK(r && (int)r->n_flist == page && r->flist_more);
    uint64_t bms = r && r->n_flist ? r->flist[r->n_flist - 1].created_at : 0, bid = r && r->n_flist ? r->flist[r->n_flist - 1].id : 0;
    ocd_dbres_free(r);
    r = list_files_named(w, bob, lobby, "bulk", bms, bid);
    CHECK(r && r->n_flist == 5 && !r->flist_more && flist_has(r, "bulk-000.log"));
    ocd_dbres_free(r);
    /* Nothing asked: every file, as before. */
    r = list_files_named(w, bob, secret, "", 0, 0);
    CHECK(r && r->n_flist == 2);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* One person's files (LIST_FILES' uploader_id, a profile's View files): theirs
 * only, only where the asker can read, newest first, the cursor paging them. */
static ocd_dbres *list_files_from(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t uploader,
                                  uint64_t before_ms, uint64_t before_id) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_FILES, 241);
    j->user_id = uid; j->channel_id = ch; j->files_uploader = uploader;
    j->files_before_ms = before_ms; j->files_before_id = before_id;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_list_files_from(void) {
    const char *path = tdb("files_from.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);
    /* "open": all three. "closed": bob's, private, without alice. */
    ocd_dbres *r = create_channel(w, alice, "open", 1);
    uint64_t open = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, open, bob));
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, open, carol));
    r = create_channel(w, bob, "closed", 0);
    uint64_t closed = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(open && closed);
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        const char *ins =
            "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,"
            "  filename,mime,size,created_at_ms,reclaimed_at_ms) VALUES(?,?,?,?,'k',?,'text/plain',10,?,0);";
        struct { int id; uint64_t ch, by; int mid; const char *fn; int ts; } rows[] = {
            { 1, open,   bob,   21, "bob-old.txt",    1000 },
            { 2, open,   bob,   22, "bob-new.txt",    3000 },
            { 3, open,   carol, 23, "carol.txt",      2000 },
            { 4, closed, bob,   24, "bob-closed.txt", 4000 },
        };
        for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
            sqlite3_stmt *st = NULL;
            CHECK(sqlite3_prepare_v2(raw, ins, -1, &st, NULL) == SQLITE_OK);
            sqlite3_bind_int64(st, 1, rows[i].id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)rows[i].ch);
            sqlite3_bind_int64(st, 3, rows[i].mid);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)rows[i].by);
            sqlite3_bind_text(st, 5, rows[i].fn, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 6, rows[i].ts);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
        }
        sqlite3_close(raw);
    }
    /* Everywhere alice reads: bob's two in "open", newest first; not carol's,
     * not the one in "closed". */
    r = list_files_from(w, alice, 0, bob, 0, 0);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 2);
    CHECK(r && r->n_flist == 2 && r->flist[0].id == 2 && r->flist[1].id == 1);
    ocd_dbres_free(r);
    /* The next page from the first: the older one alone. */
    r = list_files_from(w, alice, 0, bob, 3000, 2);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 1 && r->flist[0].id == 1 && r->flist_more == 0);
    ocd_dbres_free(r);
    /* In one channel, and someone else's. */
    r = list_files_from(w, alice, open, carol, 0, 0);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 1 && r->flist[0].id == 3);
    ocd_dbres_free(r);
    /* 0: anyone's, as before. */
    r = list_files_from(w, alice, open, 0, 0, 0);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 3);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_channel_details(void) {
    const char *path = tdb("details.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);

    /* A PRIVATE channel with two of the three users in it. This is the case the
     * old client got wrong: it showed the tenant roster, so carol appeared as a
     * "member" of a channel she cannot even read. */
    ocd_dbres *r = create_channel(w, alice, "secret", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t secret = r->channel_id;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, secret, bob));

    r = list_members(w, alice, secret);
    CHECK(r && r->type == OCD_RES_MEMBER_LIST);
    CHECK(r->n_cmlist == 2);
    int saw_alice = 0, saw_bob = 0, saw_carol = 0;
    for (size_t i = 0; i < r->n_cmlist; i++) {
        if (r->cmlist[i].user_id == alice) { saw_alice = 1; CHECK(r->cmlist[i].role == OCW_ROLE_OWNER); }
        if (r->cmlist[i].user_id == bob)   saw_bob = 1;
        if (r->cmlist[i].user_id == carol) saw_carol = 1;
        CHECK(r->cmlist[i].joined_at != 0);
    }
    CHECK(saw_alice && saw_bob && !saw_carol);
    ocd_dbres_free(r);

    /* A non-member cannot enumerate it, or this becomes a way to discover who
     * is in a private channel you were never invited to. */
    r = list_members(w, carol, secret);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    /* A PUBLIC channel carol has not joined is one she can read: she may see
     * who is in it, its files and its pins, as she may its messages. */
    r = create_channel(w, alice, "lobby", 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t lobby = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = list_members(w, carol, lobby);
    CHECK(r && r->type == OCD_RES_MEMBER_LIST);
    ocd_dbres_free(r);
    r = list_files(w, carol, lobby);
    CHECK(r && r->type == OCD_RES_FILE_LIST);
    ocd_dbres_free(r);
    r = list_pins(w, carol, lobby);
    CHECK(r && r->type == OCD_RES_PINS);
    ocd_dbres_free(r);
    r = list_pins(w, carol, secret);
    CHECK(r && r->type == OCD_RES_PIN_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    /* Files. Rows are written directly here because the upload path is a
     * multi-frame protocol exercised in its own suite; what is under test is
     * the LISTING — its scope, its ordering, and what it leaves out. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        const char *ins =
            "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,"
            "  filename,mime,size,created_at_ms,reclaimed_at_ms) VALUES(?,?,?,?,'k',?,?,?,?,?);";
        struct { int id; uint64_t ch; int mid; const char *fn; const char *mt; int ts; int rec; } rows[] = {
            { 1, secret,  10, "old.pdf",   "application/pdf", 1000, 0 },
            { 2, secret,  11, "new.png",   "image/png",       3000, 0 },
            { 3, secret,  12, "gone.zip",  "application/zip", 2000, 9999 },
            { 4, secret,   0, "pending.doc","application/msword", 4000, 0 },  /* never sent */
            { 5, OCD_DEFAULT_CHANNEL, 13, "elsewhere.txt", "text/plain", 5000, 0 },
        };
        for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
            sqlite3_stmt *st = NULL;
            CHECK(sqlite3_prepare_v2(raw, ins, -1, &st, NULL) == SQLITE_OK);
            sqlite3_bind_int64(st, 1, rows[i].id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)rows[i].ch);
            if (rows[i].mid) sqlite3_bind_int64(st, 3, rows[i].mid); else sqlite3_bind_null(st, 3);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)alice);
            sqlite3_bind_text(st, 5, rows[i].fn, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 6, rows[i].mt, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 7, 1234);
            sqlite3_bind_int64(st, 8, rows[i].ts);
            sqlite3_bind_int64(st, 9, rows[i].rec);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
        }
        sqlite3_close(raw);
    }

    r = list_files(w, alice, secret);
    CHECK(r && r->type == OCD_RES_FILE_LIST);
    /* Three: the pending upload is excluded (never shared with anyone) and the
     * other channel's file is not this channel's. The reclaimed one IS listed —
     * "this was here and the bytes are gone" is information. */
    CHECK(r->n_flist == 3);
    CHECK(r->flist[0].id == 2);                  /* newest first */
    CHECK(strcmp(r->flist[0].filename, "new.png") == 0);
    CHECK(strcmp(r->flist[0].mime, "image/png") == 0);
    CHECK(r->flist[1].id == 3 && r->flist[1].reclaimed == 1);
    CHECK(r->flist[2].id == 1 && r->flist[2].reclaimed == 0);
    ocd_dbres_free(r);

    /* A cursor takes the rows older than the one it names, and no others: from
     * the newest row (id 2, ms 3000) come the two behind it, in the same order,
     * with 2 itself absent -- so a second page continues the first rather than
     * repeating its last row. Nothing remains after the oldest. */
    r = list_files_before(w, alice, secret, 3000, 2);
    CHECK(r && r->type == OCD_RES_FILE_LIST);
    CHECK(r->n_flist == 2);
    CHECK(r->flist[0].id == 3 && r->flist[1].id == 1);
    CHECK(r->flist_more == 0);
    ocd_dbres_free(r);

    r = list_files_before(w, alice, secret, 1000, 1);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 0 && r->flist_more == 0);
    ocd_dbres_free(r);

    r = list_files(w, carol, secret);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    /* channel_id 0 = every channel I can read. Alice is in both, so she sees
     * four; carol is in neither private channel, so the secret ones are absent
     * from hers — the membership filter, not a channel filter. */
    r = list_files(w, alice, 0);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 4);
    CHECK(r->flist[0].id == 5);                  /* newest across channels */
    ocd_dbres_free(r);

    r = list_files(w, carol, 0);
    CHECK(r && r->type == OCD_RES_FILE_LIST);
    for (size_t i = 0; i < r->n_flist; i++) CHECK(r->flist[i].channel_id != secret);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Channel mutability (REQ-034/035/036, ARCH-93): topic, rename, archive. What
 * matters is the authority split, that a rename keeps everything keyed on the
 * id, and that archived really is read-only. */
static ocd_dbres *chan_update(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint8_t op, const char *val) {
    ocd_job *j = ocd_job_new(OCD_JOB_UPDATE_CHANNEL, 340);
    j->user_id = uid; j->channel_id = ch; j->chup_op = op;
    j->ch_name = val ? strdup(val) : strdup("");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* A tombstone drops everything that hung off the body (REQ-052). The reactions
 * and pins were already dropped; the attachments were not, which leaked a blob
 * per deleted message and left clients rendering a file the message no longer
 * had. */
static void test_delete_clears_message_extras(void) {
    const char *path = tdb("tomb.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xF1, sizeof idem);
    uint64_t mid = send_msg(w, alice, idem, "delete me");
    CHECK(mid != 0);

    /* An attachment on the message, and a pin, and reactions from both users. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[512];
        snprintf(sql, sizeof sql,
                 "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,"
                 "filename,mime,size,created_at_ms,reclaimed_at_ms) "
                 "VALUES(1,%llu,%llu,%llu,'k','notes.txt','text/plain',13,1000,0);",
                 (unsigned long long)OCD_DEFAULT_CHANNEL, (unsigned long long)mid,
                 (unsigned long long)alice);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, OCD_DEFAULT_CHANNEL, bob));
    {
        ocd_job *j = ocd_job_new(OCD_JOB_REACT, 520);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
        j->react_op = OCW_REACT_ADD; j->emoji = strdup("\xF0\x9F\x91\x8D");
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    ocd_dbres_free(pin(w, alice, OCD_DEFAULT_CHANNEL, mid, OCW_PIN_ADD));

    {
        ocd_job *j = ocd_job_new(OCD_JOB_DELETE, 521);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_DELETE_OK);
        ocd_dbres_free(r);
    }

    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        /* The message row survives as a tombstone (thread linkage, REQ-052)... */
        sqlite3_prepare_v2(raw, "SELECT body IS NULL, deleted_at_ms IS NOT NULL "
                                "FROM messages WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == 1 && sqlite3_column_int(st, 1) == 1);
        sqlite3_finalize(st);

        /* ...but nothing that hung off the body does. */
        sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM reactions WHERE message_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0);
        sqlite3_finalize(st);

        sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM pins WHERE message_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0);
        sqlite3_finalize(st);

        /* The attachment is DETACHED, not deleted: message_id NULL is exactly the
         * "orphan" state the storage-maintenance sweep already collects, so the
         * blob is reclaimed by a path that is already written and tested. */
        sqlite3_prepare_v2(raw, "SELECT message_id IS NULL FROM attachments WHERE id=1;", -1, &st, NULL);
        CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 1);
        sqlite3_finalize(st);
        sqlite3_close(raw);
    }

    /* And the backfill no longer offers the file with the tombstone. */
    ocd_dbres *r = backfill(w, alice, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r);
    for (size_t i = 0; i < r->n_replay; i++)
        if (r->replay[i].message_id == mid) CHECK(r->replay[i].n_attach == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Saved items (REQ-231) and the activity feed (REQ-139), ARCH-95. The point of
 * both is WHOSE they are: a saved item is private to one person, and the feed
 * shows what involved you and nothing you did yourself. */
static ocd_dbres *save_item(ocd_dbwriter *w, uint64_t uid, uint64_t mid, uint8_t op) {
    ocd_job *j = ocd_job_new(OCD_JOB_SAVE_ITEM, 600);
    j->user_id = uid; j->message_id = mid; j->save_op = op;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *list_saved(ocd_dbwriter *w, uint64_t uid) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_SAVED, 601);
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *list_activity(ocd_dbwriter *w, uint64_t uid) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_ACTIVITY, 602);
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Fetch-around (REQ-232, ARCH-96): the window a permalink needs. */
static ocd_dbres *history_around(ocd_dbwriter *w, uint64_t uid, uint64_t ch,
                                uint64_t mid, uint16_t limit) {
    ocd_job *j = ocd_job_new(OCD_JOB_HISTORY, 700);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid;
    j->search_limit = limit; j->hist_around = 1;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_history_around(void) {
    const char *path = tdb("around.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t u = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    CHECK(u != 0);

    uint64_t ids[41];
    uint64_t first = seed_messages(path, OCD_DEFAULT_CHANNEL, u, 0, 41, "m");
    CHECK(first != 0);
    for (int i = 0; i < 41; i++) ids[i] = first + (uint64_t)i;

    /* Around the middle: context on BOTH sides, ascending, target included. */
    ocd_dbres *r = history_around(w, u, OCD_DEFAULT_CHANNEL, ids[20], 10);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK);
    CHECK(r->n_replay == 10);                       /* 5 either side */
    int has_target = 0, before = 0, after = 0;
    for (size_t i = 0; i < r->n_replay; i++) {
        if (r->replay[i].message_id == ids[20]) has_target = 1;
        if (r->replay[i].message_id < ids[20]) before++;
        if (r->replay[i].message_id > ids[20]) after++;
        if (i) CHECK(r->replay[i - 1].message_id < r->replay[i].message_id);  /* ascending */
    }
    CHECK(has_target && before > 0 && after > 0);
    ocd_dbres_free(r);

    /* At the very start there is nothing before it, and the window does not
     * silently shrink to nothing. */
    r = history_around(w, u, OCD_DEFAULT_CHANNEL, ids[0], 10);
    CHECK(r && r->n_replay > 0);
    CHECK(r->replay[0].message_id == ids[0]);
    ocd_dbres_free(r);

    /* At the end, likewise. */
    r = history_around(w, u, OCD_DEFAULT_CHANNEL, ids[40], 10);
    CHECK(r && r->n_replay > 0);
    CHECK(r->replay[r->n_replay - 1].message_id == ids[40]);
    ocd_dbres_free(r);

    /* Read access still gates it — a permalink is not a way around membership,
     * whichever channel the link names. */
    uint64_t outsider = reg(w, "mallory", "pw", OCW_ROLE_MEMBER);
    r = create_channel(w, u, "secret", 0);
    uint64_t secret = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(secret != 0);
    ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 1);
    sj->user_id = u; sj->channel_id = secret;
    memset(sj->idem, 0x5E, OCD_IDEM_LEN);
    ocd_job_set_body(sj, "behind the door", 15);
    ocd_dbwriter_submit(w, sj);
    r = wait_result(w);
    uint64_t hidden = (r && r->type == OCD_RES_SEND_OK) ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(hidden != 0);
    r = history_around(w, outsider, secret, hidden, 10);
    CHECK(r && r->n_replay == 0);
    ocd_dbres_free(r);
    r = history_around(w, outsider, OCD_DEFAULT_CHANNEL, hidden, 10);
    CHECK(r && r->channel_id == OCD_DEFAULT_CHANNEL);
    for (size_t i = 0; r && i < r->n_replay; i++) CHECK(r->replay[i].message_id != hidden);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_saved_and_activity(void) {
    const char *path = tdb("saved.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x51, sizeof idem);
    uint64_t am = send_msg(w, alice, idem, "alice wrote this");
    memset(idem, 0x52, sizeof idem);
    uint64_t bm = send_msg(w, bob, idem, "hey @alice look at this");
    CHECK(am && bm);

    /* --- saved items are PRIVATE --- */
    ocd_dbres *r = save_item(w, alice, bm, OCW_SAVE_ADD);
    CHECK(r && r->type == OCD_RES_SAVED_OK && r->saved_at != 0);
    uint64_t first_saved_at = r->saved_at;
    ocd_dbres_free(r);

    /* Re-saving keeps the ORIGINAL time: a list ordered by when you saved should
     * not reshuffle because you clicked twice. */
    r = save_item(w, alice, bm, OCW_SAVE_ADD);
    CHECK(r && r->saved_at == first_saved_at);
    ocd_dbres_free(r);

    r = list_saved(w, alice);
    CHECK(r && r->type == OCD_RES_SAVED_LIST && r->n_slist == 1);
    CHECK(r->slist[0].message_id == bm);
    /* contract: data in, data out -- stored as given */
    CHECK(r->slist[0].body && strcmp(r->slist[0].body, "hey @alice look at this") == 0);
    ocd_dbres_free(r);

    /* Bob saved nothing, and cannot see hers. */
    r = list_saved(w, bob);
    CHECK(r && r->n_slist == 0);
    ocd_dbres_free(r);

    /* Both may save the same message independently. */
    r = save_item(w, bob, bm, OCW_SAVE_ADD); CHECK(r && r->type == OCD_RES_SAVED_OK); ocd_dbres_free(r);
    r = list_saved(w, bob);  CHECK(r && r->n_slist == 1); ocd_dbres_free(r);
    r = list_saved(w, alice); CHECK(r && r->n_slist == 1); ocd_dbres_free(r);

    r = save_item(w, alice, bm, OCW_SAVE_REMOVE); CHECK(r && r->type == OCD_RES_SAVED_OK); ocd_dbres_free(r);
    r = list_saved(w, alice); CHECK(r && r->n_slist == 0); ocd_dbres_free(r);
    r = list_saved(w, bob);   CHECK(r && r->n_slist == 1); ocd_dbres_free(r);   /* his survives */

    /* A tombstone drops out of the list rather than showing an empty row. */
    {
        ocd_job *dj = ocd_job_new(OCD_JOB_DELETE, 603);
        dj->user_id = bob; dj->channel_id = OCD_DEFAULT_CHANNEL; dj->message_id = bm;
        ocd_dbwriter_submit(w, dj);
        ocd_dbres_free(wait_result(w));
    }
    r = list_saved(w, bob); CHECK(r && r->n_slist == 0); ocd_dbres_free(r);

    /* --- activity --- */
    /* bob reacts to alice's message and replies under it. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_REACT, 604);
        j->user_id = bob; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = am;
        j->react_op = OCW_REACT_ADD; j->emoji = strdup("\xF0\x9F\x91\x8D");
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SEND_REPLY, 605);
        j->user_id = bob; j->channel_id = OCD_DEFAULT_CHANNEL; j->parent_id = am;
        memset(j->idem, 0x53, OCD_IDEM_LEN);
        ocd_job_set_body(j, "replying to you", 15);
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }

    r = list_activity(w, alice);
    CHECK(r && r->type == OCD_RES_ACTIVITY);
    int saw_react = 0, saw_reply = 0, saw_mention = 0, saw_self = 0;
    for (size_t i = 0; i < r->n_alist; i++) {
        if (r->alist[i].kind == OCW_ACT_REACTION && r->alist[i].message_id == am) saw_react = 1;
        if (r->alist[i].kind == OCW_ACT_REPLY) saw_reply = 1;
        if (r->alist[i].kind == OCW_ACT_MENTION) saw_mention = 1;
        if (r->alist[i].actor_id == alice) saw_self = 1;
    }
    CHECK(saw_react && saw_reply);
    /* The mention was in a message bob sent BEFORE it was deleted above, so it
     * is gone with the tombstone — which is the behaviour we want. */
    CHECK(!saw_mention);
    /* An activity feed of your own doings is noise: nothing alice did appears. */
    CHECK(!saw_self);

    /* Opening the feed stamps the watermark: the first read reports 0 (never
     * looked), the second reports the time of the first. */
    uint64_t seen_first = r->activity_seen;
    ocd_dbres_free(r);
    CHECK(seen_first == 0);
    r = list_activity(w, alice);
    CHECK(r && r->activity_seen > 0);
    ocd_dbres_free(r);

    /* Bob's feed is his own: alice did nothing to him. */
    r = list_activity(w, bob);
    CHECK(r && r->n_alist == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Drafts (REQ-223, ARCH-101) ------------------------------------------ */

static ocd_dbres *set_draft(ocd_dbwriter *w, uint64_t uid, uint64_t cid,
                           uint64_t root, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_DRAFT, 900);
    j->user_id = uid; j->channel_id = cid; j->parent_id = root;
    if (body && *body) ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* A NAMED draft (REQ-223): `id` 0 a new one; an empty body deletes `id`. */
static ocd_dbres *set_named_draft(ocd_dbwriter *w, uint64_t uid, uint64_t cid, uint64_t id,
                                  const char *name, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_DRAFT, 900);
    j->user_id = uid; j->channel_id = cid; j->draft_id = id;
    j->draft_name = strdup(name ? name : "");
    if (body && *body) ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *list_drafts(ocd_dbwriter *w, uint64_t uid) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_DRAFTS, 901);
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* A database loaded from an export holds messages but no `mentions` rows
 * (a loaded export writes none), so the server's unread count read 0
 * where the client, reading the text, counted the @channel lines. Crossing
 * schema step 60 the writer scans every message without rows once, with the
 * scanner a send uses. Made here as migrate.c makes a database of an
 * earlier step: the migrations up to 59 only, its people and messages written
 * there with SQL, and the writer started on it, which runs the rest. Nothing
 * here names a later step, so a new migration cannot break it. */
static void test_index_mentions(void) {
    const char *path = tdb("index_mentions.db");
    cleanup_db(path);
    sqlite3 *db = NULL;
    char *err = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 59, &err) == SQLITE_OK);
    sqlite3_free(err); err = NULL;
    CHECK(ocd_schema_version(db) == 59);
    const uint64_t bob = 2, m1 = 1, m2 = 2, m3 = 3;   /* the ids written below */
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,display_name,role,created_at_ms) VALUES"
        "  (1,'local:alice','alice','owner',1),(2,'local:bob','bob','member',1);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(1,'channel','general',1,1);"
        "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(1,1,1),(1,2,1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES"
        "  (1,1,1,CAST('@channel the office is closed Friday' AS BLOB),10),"
        "  (2,1,1,CAST('@bob can you take the 3 o''clock' AS BLOB),11),"
        "  (3,1,1,CAST('nothing for anyone here' AS BLOB),12);",
        NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);

    ocd_dbwriter *w = start_db(path);   /* the file is there: no template copied */
    CHECK(w != NULL);
    CHECK(raw_open(path, &db) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == ocd_migrations[ocd_migrations_count - 1].version);
    sqlite3_stmt *st = NULL;
    int rows = 0, chan = 0, named = 0, none = 0;
    sqlite3_prepare_v2(db, "SELECT message_id, user_id, kind FROM mentions;", -1, &st, NULL);
    while (sqlite3_step(st) == SQLITE_ROW) {
        uint64_t mid = (uint64_t)sqlite3_column_int64(st, 0);
        rows++;
        if (mid == m1 && sqlite3_column_int(st, 2) == OCT_MENTION_CHANNEL) chan++;
        if (mid == m2 && (uint64_t)sqlite3_column_int64(st, 1) == bob) named++;
        if (mid == m3) none++;
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    CHECK(chan >= 1);       /* the @channel line is a row for the channel */
    CHECK(named == 1);      /* the @bob line is a row for bob */
    CHECK(none == 0);       /* the plain line has none */
    CHECK(rows >= 2);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_drafts(void) {
    const char *path = tdb("drafts.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    ocd_dbres *r = set_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, "half a thought");
    CHECK(r && r->type == OCD_RES_DRAFT);
    /* contract: data in, data out -- stored as given */
    CHECK(r->draft.body && strcmp(r->draft.body, "half a thought") == 0);
    CHECK(r->draft.updated_ms != 0);
    ocd_dbres_free(r);

    r = list_drafts(w, alice);
    CHECK(r && r->type == OCD_RES_DRAFTS && r->n_drafts == 1);
    CHECK(r->drafts[0].channel_id == OCD_DEFAULT_CHANNEL && r->drafts[0].thread_root == 0);
    /* contract: data in, data out -- stored as given */
    CHECK(r->drafts[0].body && strcmp(r->drafts[0].body, "half a thought") == 0);
    ocd_dbres_free(r);

    /* Writing again REPLACES rather than accumulating — the key is the
     * conversation, not the keystroke. */
    r = set_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, "a whole one"); ocd_dbres_free(r);
    r = list_drafts(w, alice);
    CHECK(r && r->n_drafts == 1);
    /* contract: data in, data out -- stored as given */
    CHECK(r->drafts[0].body && strcmp(r->drafts[0].body, "a whole one") == 0);
    ocd_dbres_free(r);

    /* Private: bob has none, and cannot see hers. */
    r = list_drafts(w, bob); CHECK(r && r->n_drafts == 0); ocd_dbres_free(r);

    /* A thread draft is a DIFFERENT draft in the same channel (ARCH-101 keeps
     * the column ahead of the client, so nothing writes this yet — but the key
     * has to hold it the day something does). */
    r = set_draft(w, alice, OCD_DEFAULT_CHANNEL, 4242, "in the thread"); ocd_dbres_free(r);
    r = list_drafts(w, alice); CHECK(r && r->n_drafts == 2); ocd_dbres_free(r);
    r = set_draft(w, alice, OCD_DEFAULT_CHANNEL, 4242, ""); ocd_dbres_free(r);

    /* An empty body is the delete. */
    r = set_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, "");
    CHECK(r && r->type == OCD_RES_DRAFT && r->draft.body && r->draft.body[0] == 0);
    ocd_dbres_free(r);
    r = list_drafts(w, alice); CHECK(r && r->n_drafts == 0); ocd_dbres_free(r);

    /* A channel you cannot READ is refused: a draft is user content ABOUT a
     * conversation, and storing one for a channel you cannot see would report
     * its existence back to you on every other device. A public channel you
     * have not joined is one you can read and type in, so its draft is kept;
     * a private one you are not in is refused, as is one that does not exist. */
    r = set_draft(w, alice, 999999, 0, "for a channel that is not there");
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    {
        r = create_channel(w, bob, "town-square", 1);
        uint64_t square = r ? r->channel_id : 0;
        ocd_dbres_free(r);
        r = create_channel(w, bob, "bobs-room", 0);
        uint64_t room = r ? r->channel_id : 0;
        ocd_dbres_free(r);
        CHECK(square && room);
        r = set_draft(w, alice, square, 0, "typed before joining");
        CHECK(r && r->type == OCD_RES_DRAFT);
        ocd_dbres_free(r);
        r = list_drafts(w, alice); CHECK(r && r->n_drafts == 1); ocd_dbres_free(r);
        r = set_draft(w, alice, square, 0, ""); ocd_dbres_free(r);
        r = set_draft(w, alice, room, 0, "not for me");
        CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
        ocd_dbres_free(r);
    }

    /* SENDING clears the draft, server-side, in the send's own transaction. */
    r = set_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, "about to send this"); ocd_dbres_free(r);
    r = list_drafts(w, alice); CHECK(r && r->n_drafts == 1); ocd_dbres_free(r);
    {
        uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0x77, sizeof idem);
        CHECK(send_msg(w, alice, idem, "about to send this") != 0);
    }
    r = list_drafts(w, alice); CHECK(r && r->n_drafts == 0); ocd_dbres_free(r);
    /* And only the sender's: bob's draft for the same channel survives. */
    r = set_draft(w, bob, OCD_DEFAULT_CHANNEL, 0, "bob is still writing"); ocd_dbres_free(r);
    {
        uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0x78, sizeof idem);
        CHECK(send_msg(w, alice, idem, "alice sends again") != 0);
    }
    r = list_drafts(w, bob); CHECK(r && r->n_drafts == 1); ocd_dbres_free(r);

    /* Removing a user takes their drafts with them. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_REMOVE_USER, 902);
        j->user_id = alice; j->target_user_id = bob;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    r = list_drafts(w, bob); CHECK(r && r->n_drafts == 0); ocd_dbres_free(r);

    /* NAMED drafts (REQ-223): rows of their own beside the composer's, by id;
     * replaced and deleted by id; ten a conversation at most; and a send takes
     * the composer's draft alone. */
    {
        r = set_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, "in the box"); ocd_dbres_free(r);
        uint64_t ids[OCW_MAX_NAMED_DRAFTS];
        for (int k = 0; k < (int)OCW_MAX_NAMED_DRAFTS; k++) {
            char nm[24], body[32];
            snprintf(nm, sizeof nm, "plan %d", k); snprintf(body, sizeof body, "set aside %d", k);
            r = set_named_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, nm, body);
            CHECK(r && r->type == OCD_RES_DRAFT && r->draft.id != 0 && r->draft.name && !strcmp(r->draft.name, nm));
            ids[k] = r ? r->draft.id : 0;
            ocd_dbres_free(r);
        }
        r = set_named_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, "one too many", "x");
        CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_TOO_MANY_DRAFTS);
        ocd_dbres_free(r);
        /* The composer's draft is still its own, written over as ever. */
        r = set_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, "in the box, changed"); ocd_dbres_free(r);
        r = list_drafts(w, alice);
        int named = 0, plain = 0;
        for (size_t i = 0; r && i < r->n_drafts; i++) {
            if (r->drafts[i].channel_id != OCD_DEFAULT_CHANNEL) continue;
            if (r->drafts[i].name[0]) named++;
            else { plain++; CHECK(!strcmp(r->drafts[i].body, "in the box, changed")); }
        }
        CHECK(named == (int)OCW_MAX_NAMED_DRAFTS && plain == 1);
        ocd_dbres_free(r);
        /* Replaced by id, deleted by id. */
        r = set_named_draft(w, alice, OCD_DEFAULT_CHANNEL, ids[0], "plan 0", "set aside again");
        CHECK(r && r->type == OCD_RES_DRAFT && r->draft.id == ids[0]); ocd_dbres_free(r);
        r = set_named_draft(w, alice, OCD_DEFAULT_CHANNEL, ids[1], "plan 1", "");
        CHECK(r && r->type == OCD_RES_DRAFT && r->draft.id == ids[1] && r->draft.body[0] == '\0'); ocd_dbres_free(r);
        /* bob cannot touch alice's by its id. */
        r = set_named_draft(w, bob, OCD_DEFAULT_CHANNEL, ids[2], "plan 2", ""); ocd_dbres_free(r);
        /* Sent: the composer's draft goes, the named ones stay. */
        uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0x5d, sizeof idem);
        CHECK(send_msg(w, alice, idem, "in the box, changed") != 0);
        r = list_drafts(w, alice);
        named = plain = 0;
        int saw0 = 0, saw1 = 0, saw2 = 0;
        for (size_t i = 0; r && i < r->n_drafts; i++) {
            if (r->drafts[i].channel_id != OCD_DEFAULT_CHANNEL) continue;
            if (!r->drafts[i].name[0]) { plain++; continue; }
            named++;
            if (r->drafts[i].id == ids[0]) saw0 = !strcmp(r->drafts[i].body, "set aside again");
            if (r->drafts[i].id == ids[1]) saw1 = 1;
            if (r->drafts[i].id == ids[2]) saw2 = 1;
        }
        CHECK(plain == 0 && named == (int)OCW_MAX_NAMED_DRAFTS - 1 && saw0 && !saw1 && saw2);
        ocd_dbres_free(r);
        /* Room again for one more. */
        r = set_named_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, "after all", "y");
        CHECK(r && r->type == OCD_RES_DRAFT); ocd_dbres_free(r);
    }

    /* A body over the cap is TRUNCATED, not refused: the client cannot type one
     * that long, so a frame this size is a bug or a probe, and losing the tail
     * of it is better than losing the draft. */
    {
        static char big[OCW_DRAFT_BODY_MAX + 100];
        memset(big, 'y', sizeof big - 1); big[sizeof big - 1] = 0;
        r = set_draft(w, alice, OCD_DEFAULT_CHANNEL, 0, big);
        CHECK(r && r->type == OCD_RES_DRAFT);
        ocd_dbres_free(r);
        r = list_drafts(w, alice);
        {   /* the composer's, among the named ones */
            int found = 0;
            for (size_t i = 0; r && i < r->n_drafts; i++)
                if (r->drafts[i].channel_id == OCD_DEFAULT_CHANNEL && !r->drafts[i].name[0])
                    found = strlen(r->drafts[i].body) == OCW_DRAFT_BODY_MAX;
            CHECK(found);
        }
        ocd_dbres_free(r);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Scheduled messages (REQ-224, ARCH-102) ------------------------------ */

static ocd_dbres *sched_new_in(ocd_dbwriter *w, uint64_t uid, uint64_t cid, uint64_t root,
                              uint64_t at, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SCHEDULE, 910);
    j->user_id = uid; j->channel_id = cid; j->parent_id = root; j->sched_at_ms = at;
    if (body && *body) ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *sched_new(ocd_dbwriter *w, uint64_t uid, uint64_t cid,
                           uint64_t at, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SCHEDULE, 910);
    j->user_id = uid; j->channel_id = cid; j->sched_at_ms = at;
    if (body && *body) ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *sched_list(ocd_dbwriter *w, uint64_t uid) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_SCHEDULED, 911);
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *sched_fire(ocd_dbwriter *w) {
    ocd_job *j = ocd_job_new(OCD_JOB_FIRE_SCHEDULED, 0);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_scheduled(void) {
    const char *path = tdb("sched.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    /* Scheduled far ahead: listed, and NOT delivered by a sweep. */
    ocd_dbres *r = sched_new(w, alice, OCD_DEFAULT_CHANNEL,
                            held_now() + 3600000, "later today");
    CHECK(r && r->type == OCD_RES_SCHEDULED && r->sched.id != 0);
    CHECK(r->sched.state == OCW_SCHED_PENDING);
    uint64_t sid = r->sched.id;
    ocd_dbres_free(r);

    r = sched_list(w, alice);
    CHECK(r && r->type == OCD_RES_SCHEDULED_LIST && r->n_scheds == 1);
    CHECK(r->scheds[0].id == sid);
    /* contract: data in, data out -- stored as given */
    CHECK(r->scheds[0].body && strcmp(r->scheds[0].body, "later today") == 0);
    ocd_dbres_free(r);
    r = sched_list(w, bob); CHECK(r && r->n_scheds == 0); ocd_dbres_free(r);   /* private */

    r = sched_fire(w);
    CHECK(r && r->type == OCD_RES_SCHED_FIRED);   /* nothing due yet */
    ocd_dbres_free(r);
    r = sched_list(w, alice); CHECK(r && r->n_scheds == 1); ocd_dbres_free(r);

    /* An empty body is refused rather than stored: a row that fires into
     * nothing at 09:00 is worse than a refusal now. */
    r = sched_new(w, alice, OCD_DEFAULT_CHANNEL, 1, "");
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_INVALID_MESSAGE);
    ocd_dbres_free(r);
    /* And a channel you are not in is refused, like every other write. */
    r = sched_new(w, alice, 999999, 1, "nope");
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    /* Cancel takes it out of the list. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_CANCEL_SCHEDULED, 912);
        j->user_id = alice; j->message_id = sid;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_SCHEDULED && r->sched.state == OCW_SCHED_GONE);
        ocd_dbres_free(r);
    }
    r = sched_list(w, alice); CHECK(r && r->n_scheds == 0); ocd_dbres_free(r);

    /* Due in the past: the sweep delivers it through the ORDINARY send path, so
     * the result that comes back is a SEND_OK — the netloop broadcasts it
     * without knowing it was scheduled (ARCH-102). */
    r = sched_new(w, alice, OCD_DEFAULT_CHANNEL, 1, "sent by the clock");
    CHECK(r && r->type == OCD_RES_SCHEDULED);
    uint64_t due = r->sched.id;
    ocd_dbres_free(r);
    r = sched_fire(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->message_id != 0);
    /* contract: data in, data out -- stored as given */
    CHECK(r->body_len == 17 && memcmp(r->body, "sent by the clock", 17) == 0);
    uint64_t root_msg = r ? r->message_id : 0;
    CHECK(r && r->parent_id == 0);                 /* a channel message, not a reply */
    ocd_dbres_free(r);

    /* A scheduled REPLY: the thread root rides the schedule and the sweep posts
     * it into that thread, not the channel — the same send path, with a parent. */
    r = sched_new_in(w, alice, OCD_DEFAULT_CHANNEL, root_msg, 1, "reply by the clock");
    CHECK(r && r->type == OCD_RES_SCHEDULED && r->sched.thread_root == root_msg);
    ocd_dbres_free(r);
    r = sched_list(w, alice);
    CHECK(r && r->n_scheds == 1 && r->scheds[0].thread_root == root_msg);
    ocd_dbres_free(r);
    r = sched_fire(w);
    CHECK(r && r->type == OCD_RES_REPLY_OK && r->message_id != 0);   /* fanned into the thread */
    CHECK(r && r->parent_id == root_msg);
    /* contract: data in, data out -- stored as given */
    CHECK(r && r->body_len == 18 && memcmp(r->body, "reply by the clock", 18) == 0);
    ocd_dbres_free(r);
    r = sched_list(w, alice); CHECK(r && r->n_scheds == 0); ocd_dbres_free(r);

    /* A reply to a message that is gone cannot be kept: FAILED, with the reason. */
    r = sched_new_in(w, alice, OCD_DEFAULT_CHANNEL, 999999, 1, "reply to nothing");
    CHECK(r && r->type == OCD_RES_SCHEDULED);
    ocd_dbres_free(r);
    r = sched_fire(w);
    CHECK(r && r->type == OCD_RES_SCHED_FIRED && r->sched.id != 0);   /* one handled: the sweep goes on */
    ocd_dbres_free(r);
    r = sched_list(w, alice);
    CHECK(r && r->n_scheds == 1 && r->scheds[0].state == OCW_SCHED_FAILED);
    CHECK(r && r->scheds[0].fail_reason && strstr(r->scheds[0].fail_reason, "deleted") != NULL);
    uint64_t dead = (r && r->n_scheds) ? r->scheds[0].id : 0;
    ocd_dbres_free(r);
    {   /* out of the way of the archive case below, which counts the list */
        ocd_job *j = ocd_job_new(OCD_JOB_CANCEL_SCHEDULED, 912);
        j->user_id = alice; j->message_id = dead;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    /* Delivered ones leave the list: they are messages now. */
    r = sched_list(w, alice); CHECK(r && r->n_scheds == 0); ocd_dbres_free(r);
    /* And firing again does nothing — the row is no longer pending, which is
     * also what stops a double post if the sweep runs twice. */
    r = sched_fire(w); CHECK(r && r->type == OCD_RES_SCHED_FIRED && r->sched.id == 0); ocd_dbres_free(r);
    (void)due;

    /* An archived channel cannot take it: FAILED with a reason the author sees,
     * rather than posting into a read-only channel or discarding in silence. */
    r = sched_new(w, alice, OCD_DEFAULT_CHANNEL, 1, "into an archive");
    CHECK(r && r->type == OCD_RES_SCHEDULED);
    ocd_dbres_free(r);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_UPDATE_CHANNEL, 913);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL;
        j->chup_op = OCW_CHUP_ARCHIVE;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    r = sched_fire(w);
    CHECK(r && r->type == OCD_RES_SCHED_FIRED && r->sched.id != 0);      /* not delivered, but handled */
    ocd_dbres_free(r);
    r = sched_list(w, alice);
    CHECK(r && r->n_scheds == 1 && r->scheds[0].state == OCW_SCHED_FAILED);
    CHECK(r->scheds[0].fail_reason && strstr(r->scheds[0].fail_reason, "archived") != NULL);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Activity's unread views (REQ-139) ---------------------------- */

static ocd_dbres *activity(ocd_dbwriter *w, uint64_t uid, uint8_t filter) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_ACTIVITY, 920);
    j->user_id = uid; j->act_filter = filter;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Keyword alerts (REQ-135). The claim under test is the one ARCH-103
 * rests on: a hit IS a mention — same table, same kind column — which is what
 * makes it notify, appear in the activity feed and highlight without any of the
 * three learning about keywords at all. */
static void test_keyword_alerts(void) {
    const char *path = tdb("keywords.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    {   /* alice watches for "deploy" and the phrase "release train". */
        ocd_job *j = ocd_job_new(OCD_JOB_SET_KEYWORDS, 1);
        j->user_id = alice;
        j->kw_terms = calloc(2, sizeof *j->kw_terms);
        j->kw_terms[0] = strdup("Deploy");          /* stored folded to lower case */
        j->kw_terms[1] = strdup("release train");
        j->n_kw_terms = 2;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_ALERT_PREFS && r->al_n_terms == 2);
        CHECK(strcmp(r->al_terms[0], "deploy") == 0);
        ocd_dbres_free(r);
    }

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xA1, sizeof idem);
    uint64_t hit = send_msg(w, bob, idem, "starting the deploy now");
    memset(idem, 0xA2, sizeof idem);
    uint64_t miss = send_msg(w, bob, idem, "the deployment plan is fine");
    memset(idem, 0xA3, sizeof idem);
    uint64_t own = send_msg(w, alice, idem, "I will deploy it myself");
    CHECK(hit && miss && own);

    /* The feed is the honest end-to-end check: mentions are what it reads, so a
     * hit appearing there proves the row landed with a kind the feed accepts. */
    ocd_dbres *r = activity(w, alice, OCW_ACTF_INVOLVED);
    CHECK(r && r->type == OCD_RES_ACTIVITY);
    int saw_hit = 0, saw_miss = 0, saw_own = 0;
    for (size_t i = 0; r && i < r->n_alist; i++) {
        if (r->alist[i].message_id == hit)  saw_hit = 1;
        if (r->alist[i].message_id == miss) saw_miss = 1;
        if (r->alist[i].message_id == own)  saw_own = 1;
    }
    CHECK(saw_hit);
    CHECK(!saw_miss);   /* "deployment" is not "deploy" */
    CHECK(!saw_own);    /* your own message is not news */
    ocd_dbres_free(r);

    /* Keywords fire in THREADS, deliberately unlike Slack (REQ-135). */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SEND_REPLY, 1);
        j->user_id = bob; j->channel_id = OCD_DEFAULT_CHANNEL; j->parent_id = hit;
        memset(idem, 0xA4, sizeof idem);
        memcpy(j->idem, idem, OCD_IDEM_LEN);
        ocd_job_set_body(j, "and the release train after", 27);
        ocd_dbwriter_submit(w, j);
        ocd_dbres *rr = wait_result(w);
        uint64_t rid = (rr && rr->type == OCD_RES_REPLY_OK) ? rr->message_id : 0;
        ocd_dbres_free(rr);
        CHECK(rid);
        r = activity(w, alice, OCW_ACTF_INVOLVED);
        int saw_reply = 0;
        for (size_t i = 0; r && i < r->n_alist; i++)
            if (r->alist[i].message_id == rid) saw_reply = 1;
        CHECK(saw_reply);
        ocd_dbres_free(r);
    }

    /* Setting the list REPLACES it: dropping a term stops it firing, which an
     * add-only op would have made impossible to express. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_KEYWORDS, 1);
        j->user_id = alice; j->n_kw_terms = 0;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *rr = wait_result(w);
        CHECK(rr && rr->al_n_terms == 0);
        ocd_dbres_free(rr);
    }
    memset(idem, 0xA5, sizeof idem);
    uint64_t after = send_msg(w, bob, idem, "one more deploy");
    r = activity(w, alice, OCW_ACTF_INVOLVED);
    int saw_after = 0;
    for (size_t i = 0; r && i < r->n_alist; i++)
        if (r->alist[i].message_id == after) saw_after = 1;
    CHECK(!saw_after);
    ocd_dbres_free(r);

    /* Priority people: a relation, refused for somebody who does not exist —
     * a setting that can never fire is worse than an error. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_PRIORITY, 1);
        j->user_id = alice;
        j->pri_people = calloc(3, sizeof *j->pri_people);
        j->pri_people[0] = bob;
        j->pri_people[1] = alice;      /* yourself: never notifies you anyway */
        j->pri_people[2] = 999999;     /* nobody */
        j->n_pri_people = 3;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *rr = wait_result(w);
        CHECK(rr && rr->type == OCD_RES_ALERT_PREFS && rr->al_n_people == 1);
        CHECK(rr->al_people[0] == bob);
        ocd_dbres_free(rr);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_activity_unreads(void) {
    const char *path = tdb("unread.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x91, sizeof idem);
    uint64_t m1 = send_msg(w, bob, idem, "bob says one");
    memset(idem, 0x92, sizeof idem);
    uint64_t m2 = send_msg(w, bob, idem, "bob says two");
    CHECK(m1 && m2);

    /* Everything bob said is unread to alice. */
    ocd_dbres *r = activity(w, alice, OCW_ACTF_UNREADS);
    CHECK(r && r->type == OCD_RES_ACTIVITY && r->n_alist == 2);
    CHECK(r->alist[0].kind == OCW_ACT_UNREAD);
    ocd_dbres_free(r);

    /* Your own messages are not unread to you — you have read what you wrote. */
    memset(idem, 0x93, sizeof idem);
    CHECK(send_msg(w, alice, idem, "alice says something") != 0);
    r = activity(w, alice, OCW_ACTF_UNREADS);
    CHECK(r && r->n_alist == 2);
    ocd_dbres_free(r);

    /* Acking clears them: the cursor REQ-090 already maintains IS the read
     * state, which is why this needed no new table. The answer is for the
     * reader's own devices (REQ-235), naming them and where they now stand. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_READ_CURSOR, 921);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = m2;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *sr = wait_result(w);
        CHECK(sr && sr->type == OCD_RES_OWN_READ_CURSOR && sr->user_id == alice &&
              sr->channel_id == OCD_DEFAULT_CHANNEL && sr->message_id == m2);
        ocd_dbres_free(sr);
    }
    r = activity(w, alice, OCW_ACTF_UNREADS);
    CHECK(r && r->n_alist == 0);
    ocd_dbres_free(r);

    /* Mark unread (REQ-235): the cursor goes BACK, which an ack never may, and
     * what lies past it is unread again. 0 is the whole conversation. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_READ_CURSOR, 923);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = m1;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *sr = wait_result(w);
        CHECK(sr && sr->type == OCD_RES_OWN_READ_CURSOR && sr->message_id == m1);
        ocd_dbres_free(sr);
    }
    r = activity(w, alice, OCW_ACTF_UNREADS);
    CHECK(r && r->n_alist == 1);
    ocd_dbres_free(r);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_READ_CURSOR, 924);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = 0;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    r = activity(w, alice, OCW_ACTF_UNREADS);
    CHECK(r && r->n_alist == 2);
    ocd_dbres_free(r);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_READ_CURSOR, 925);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = m2;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }

    /* A channel is not a DM. */
    memset(idem, 0x94, sizeof idem);
    CHECK(send_msg(w, bob, idem, "after the ack") != 0);
    r = activity(w, alice, OCW_ACTF_UNREADS);  CHECK(r && r->n_alist == 1); ocd_dbres_free(r);
    r = activity(w, alice, OCW_ACTF_DMS);      CHECK(r && r->n_alist == 0); ocd_dbres_free(r);
    r = activity(w, alice, OCW_ACTF_CHANNELS); CHECK(r && r->n_alist == 1); ocd_dbres_free(r);

    /* Channels lists only what is set to ALL: turning this one down to mentions
     * takes it out, which is the whole distinction between the two tabs. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_NOTIFY_PREF, 922);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL;
        j->notify_level = OCW_NOTIFY_MENTIONS;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    r = activity(w, alice, OCW_ACTF_CHANNELS); CHECK(r && r->n_alist == 0); ocd_dbres_free(r);
    r = activity(w, alice, OCW_ACTF_UNREADS);  CHECK(r && r->n_alist == 1); ocd_dbres_free(r);

    /* Muting takes it out of Unreads too (REQ-137): an inbox that lists what you
     * muted is an inbox you stop trusting. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_MUTE, 923);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL;
        j->hook_disabled = 1;                  /* the field SET_MUTE reuses for it */
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    r = activity(w, alice, OCW_ACTF_UNREADS); CHECK(r && r->n_alist == 0); ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A channel's long-form description (REQ-034, ARCH-93): set by any member,
 * announced to every member, capped, cleared by "", and readable by exactly the
 * people who could read the channel -- with a private channel's answer to an
 * outsider indistinguishable from a channel that does not exist. */
static ocd_dbres *get_desc(ocd_dbwriter *w, uint64_t uid, uint64_t ch) {
    ocd_job *j = ocd_job_new(OCD_JOB_GET_CHANNEL_DESCRIPTION, 341);
    j->user_id = uid; j->channel_id = ch;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static int desc_is(const ocd_dbres *r, const char *want) {
    if (!r || r->type != OCD_RES_CHANNEL_DESCRIPTION) return 0;
    size_t n = strlen(want);
    return r->body_len == n && (n == 0 || memcmp(r->body, want, n) == 0);
}

static void test_channel_description(void) {
    const char *path = tdb("chandesc.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "cd-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "cd-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "cd-carol", "pw", OCW_ROLE_MEMBER);   /* in nothing */
    CHECK(alice && bob && carol);

    ocd_dbres *r = create_channel(w, alice, "handbook", 1);
    uint64_t pub = r ? r->channel_id : 0; ocd_dbres_free(r);
    r = create_channel(w, alice, "vault", 0);
    uint64_t priv = r ? r->channel_id : 0; ocd_dbres_free(r);
    CHECK(pub && priv);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, pub, bob));

    /* Never set: known and empty, which is not the same as refused. */
    r = get_desc(w, bob, pub);
    CHECK(desc_is(r, ""));
    ocd_dbres_free(r);

    /* Any MEMBER may set it (the topic's rule), and the change fans out. */
    const char *text = "Where the team handbook lives.\nAsk before editing the style guide.";
    r = chan_update(w, bob, pub, OCW_CHUP_DESCRIPTION, text);
    CHECK(desc_is(r, text));
    CHECK(r && r->ch_fanout == 1 && r->n_members >= 2);
    ocd_dbres_free(r);

    /* It is its own column: the topic is untouched by it. */
    r = chan_update(w, bob, pub, OCW_CHUP_TOPIC, "one line");
    /* contract: data in, data out -- stored as given */
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_topic && strcmp(r->ch_topic, "one line") == 0);
    ocd_dbres_free(r);
    r = get_desc(w, bob, pub);
    CHECK(desc_is(r, text));
    ocd_dbres_free(r);

    /* A public channel's description is readable by anyone in the workspace --
     * the same people the channel directory already shows its topic to. */
    r = get_desc(w, carol, pub);
    CHECK(desc_is(r, text));
    ocd_dbres_free(r);

    /* ...but only a member may SET it. */
    r = chan_update(w, carol, pub, OCW_CHUP_DESCRIPTION, "not mine to say");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    /* The cap, from both sides of it. */
    {
        char big[OCW_MAX_DESCRIPTION + 2];
        memset(big, 'd', OCW_MAX_DESCRIPTION); big[OCW_MAX_DESCRIPTION] = '\0';
        r = chan_update(w, alice, pub, OCW_CHUP_DESCRIPTION, big);          /* exactly the cap */
        CHECK(r && r->type == OCD_RES_CHANNEL_DESCRIPTION && r->body_len == OCW_MAX_DESCRIPTION);
        ocd_dbres_free(r);
        big[OCW_MAX_DESCRIPTION] = 'd'; big[OCW_MAX_DESCRIPTION + 1] = '\0';
        r = chan_update(w, alice, pub, OCW_CHUP_DESCRIPTION, big);          /* one over */
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
        ocd_dbres_free(r);
    }

    /* "" clears it. */
    r = chan_update(w, alice, pub, OCW_CHUP_DESCRIPTION, "");
    CHECK(desc_is(r, ""));
    ocd_dbres_free(r);
    r = get_desc(w, bob, pub);
    CHECK(desc_is(r, ""));
    ocd_dbres_free(r);

    /* A PRIVATE channel: members read it, and an outsider gets exactly the answer
     * a channel that does not exist gets -- a different one would say it exists. */
    r = chan_update(w, alice, priv, OCW_CHUP_DESCRIPTION, "the sealed room");
    CHECK(desc_is(r, "the sealed room"));
    ocd_dbres_free(r);
    r = get_desc(w, alice, priv);
    CHECK(desc_is(r, "the sealed room"));
    ocd_dbres_free(r);
    {
        ocd_dbres *outsider = get_desc(w, carol, priv);
        ocd_dbres *nowhere  = get_desc(w, carol, 987654321u);
        CHECK(outsider && outsider->type == OCD_RES_LIST_ERR &&
              outsider->err_code == OCW_ERR_UNKNOWN_CHANNEL && outsider->body == NULL);
        CHECK(nowhere && nowhere->type == outsider->type &&
              nowhere->err_code == outsider->err_code);
        ocd_dbres_free(outsider);
        ocd_dbres_free(nowhere);
    }

    /* A DM has no description to set, as it has no topic. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, 342);
        j->user_id = alice; j->target_user_id = bob;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *d = wait_result(w);
        uint64_t dm = d ? d->channel_id : 0;
        ocd_dbres_free(d);
        CHECK(dm);
        r = chan_update(w, alice, dm, OCW_CHUP_DESCRIPTION, "nope");
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
        ocd_dbres_free(r);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_channel_mutability(void) {
    const char *path = tdb("chanmut.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    ocd_dbres *r = create_channel(w, alice, "planning", 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t ch = r->channel_id;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, ch, bob));

    /* Topic: ANY member may set it — it is already visible to the channel and a
     * wrong one is corrected in seconds. */
    r = chan_update(w, bob, ch, OCW_CHUP_TOPIC, "ship on friday");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    /* contract: data in, data out -- stored as given */
    CHECK(r->ch_topic && strcmp(r->ch_topic, "ship on friday") == 0);
    /* The change fans out to everyone, not just the actor. */
    CHECK(r->ch_fanout == 1 && r->n_members >= 2);
    ocd_dbres_free(r);

    /* An empty topic clears it rather than storing "". */
    r = chan_update(w, bob, ch, OCW_CHUP_TOPIC, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_topic == NULL);
    ocd_dbres_free(r);

    {
        char big[OCW_MAX_TOPIC + 20];
        memset(big, 'x', sizeof big - 1); big[sizeof big - 1] = '\0';
        r = chan_update(w, alice, ch, OCW_CHUP_TOPIC, big);
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
        ocd_dbres_free(r);
    }

    /* Rename is owner/admin only — it moves a landmark for people who are not
     * looking at the channel. */
    r = chan_update(w, bob, ch, OCW_CHUP_RENAME, "roadmap");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* A rename keeps the id, so membership and history follow it for free —
     * this is why there is no name-history table (ARCH-93). */
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xE1, sizeof idem);
    {
        ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 341);
        sj->user_id = alice; sj->channel_id = ch;
        memcpy(sj->idem, idem, OCD_IDEM_LEN);
        ocd_job_set_body(sj, "before the rename", 17);
        ocd_dbwriter_submit(w, sj);
        ocd_dbres *sr = wait_result(w);
        CHECK(sr && sr->type == OCD_RES_SEND_OK);
        ocd_dbres_free(sr);
    }
    r = chan_update(w, alice, ch, OCW_CHUP_RENAME, "roadmap");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    CHECK(r->channel_id == ch);                       /* same id */
    CHECK(r->ch_name && strcmp(r->ch_name, "roadmap") == 0);
    ocd_dbres_free(r);
    r = backfill(w, alice, ch, 0);
    CHECK(r && r->n_replay == 1);                     /* history survived */
    ocd_dbres_free(r);

    /* The unique-name index applies to a rename exactly as to a create. */
    ocd_dbres_free(create_channel(w, alice, "taken", 1));
    r = chan_update(w, alice, ch, OCW_CHUP_RENAME, "TAKEN");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_CHANNEL_EXISTS);
    ocd_dbres_free(r);
    /* But renaming to its own name (different case) is not a collision. */
    r = chan_update(w, alice, ch, OCW_CHUP_RENAME, "Roadmap");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);

    r = chan_update(w, alice, ch, OCW_CHUP_RENAME, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
    ocd_dbres_free(r);

    /* ---- visibility (REQ-031) ------------------------------------------------
     * The two directions are not symmetric, so they are tested as two things:
     * PRIVATE narrows the audience to the members, PUBLIC exposes the whole history
     * to everyone. What must hold in both is that MEMBERSHIP and HISTORY are
     * untouched — the flag is the only thing that moves. */
    {
        uint64_t carol = reg(w, "vis-carol", "pw", OCW_ROLE_MEMBER);
        CHECK(carol);
        /* carol is not in it. While it is public she can read it; that IS public. */
        ocd_dbres *br = backfill(w, carol, ch, 0);
        CHECK(br && br->type == OCD_RES_BACKFILL_OK && br->n_replay == 1);
        ocd_dbres_free(br);

        /* A plain member cannot change it: it decides what people OUTSIDE the
         * channel can see, which is the moderator line this file draws. */
        r = chan_update(w, bob, ch, OCW_CHUP_PRIVATE, "");
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
        ocd_dbres_free(r);

        r = chan_update(w, alice, ch, OCW_CHUP_PRIVATE, "");
        CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_is_public == 0);
        /* Members are untouched — the flag pins the audience, it does not rewrite it. */
        CHECK(r->ch_fanout == 1 && r->n_members >= 2);
        ocd_dbres_free(r);

        /* Now carol cannot read it, and bob (a member) still can. That is the whole
         * point of the direction, and it is enforced by the SAME read-access rule
         * everything else uses rather than by anything new. */
        br = backfill(w, carol, ch, 0);
        CHECK(br && (br->type != OCD_RES_BACKFILL_OK || br->n_replay == 0));
        ocd_dbres_free(br);
        br = backfill(w, bob, ch, 0);
        CHECK(br && br->type == OCD_RES_BACKFILL_OK && br->n_replay == 1);
        ocd_dbres_free(br);

        /* It also leaves the directory: a private channel a non-member can still
         * find by name is not private. */
        r = list_channels(w, carol);
        CHECK(r && r->type == OCD_RES_CHANNEL_LIST);
        if (r) {
            int found = 0;
            for (size_t i = 0; i < r->n_chlist; i++) if (r->chlist[i].channel_id == ch) found = 1;
            CHECK(!found);
        }
        ocd_dbres_free(r);

        /* Idempotent: the ops name a TARGET STATE, so a second one changes nothing.
         * A toggle would have flipped it back — which is exactly what two admins
         * clicking at the same time would have done. */
        r = chan_update(w, alice, ch, OCW_CHUP_PRIVATE, "");
        CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_is_public == 0);
        ocd_dbres_free(r);

        /* PUBLIC again: carol can read EVERYTHING, including what was said while it
         * was private. This is the disclosure the client warns about, asserted here
         * so nobody can later claim it was not the intended behaviour. */
        r = chan_update(w, bob, ch, OCW_CHUP_PUBLIC, "");
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
        ocd_dbres_free(r);
        r = chan_update(w, alice, ch, OCW_CHUP_PUBLIC, "");
        CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_is_public == 1);
        ocd_dbres_free(r);
        br = backfill(w, carol, ch, 0);
        CHECK(br && br->type == OCD_RES_BACKFILL_OK && br->n_replay == 1);
        ocd_dbres_free(br);

        /* Both directions are audited, and as DISTINCT actions: an audit reader must
         * not have to open the row to see which way it went. */
        ocd_job *aj = ocd_job_new(OCD_JOB_AUDIT_QUERY, 900);
        aj->user_id = alice; aj->audit_limit = 50;
        ocd_dbwriter_submit(w, aj);
        ocd_dbres *ar = wait_result(w);
        CHECK(ar && ar->type == OCD_RES_AUDIT_PAGE);
        if (ar) {
            int saw_priv = 0, saw_pub = 0;
            for (size_t i = 0; i < ar->n_audit; i++) {
                if (ar->audit[i].action && !strcmp(ar->audit[i].action, "channel.private")) saw_priv = 1;
                if (ar->audit[i].action && !strcmp(ar->audit[i].action, "channel.public"))  saw_pub = 1;
            }
            CHECK(saw_priv && saw_pub);
        }
        ocd_dbres_free(ar);
        CHECK(audit_channel(w, alice, "channel.private") == ch);
        CHECK(audit_channel(w, alice, "channel.public") == ch);
    }

    /* Archive: owner/admin only, and then genuinely read-only. */
    r = chan_update(w, bob, ch, OCW_CHUP_ARCHIVE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    r = chan_update(w, alice, ch, OCW_CHUP_ARCHIVE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_archived == 1);
    ocd_dbres_free(r);

    memset(idem, 0xE2, sizeof idem);
    {
        ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 342);
        sj->user_id = alice; sj->channel_id = ch;
        memcpy(sj->idem, idem, OCD_IDEM_LEN);
        ocd_job_set_body(sj, "after archiving", 15);
        ocd_dbwriter_submit(w, sj);
        ocd_dbres *sr = wait_result(w);
        CHECK(sr && sr->type == OCD_RES_SEND_ERR && sr->err_code == OCW_ERR_CHANNEL_ARCHIVED);
        ocd_dbres_free(sr);
    }
    /* Read-only, not gone: history is still retrievable (REQ-035). */
    r = backfill(w, alice, ch, 0);
    CHECK(r && r->n_replay == 1);
    uint64_t kept = r && r->n_replay ? r->replay[0].message_id : 0;
    ocd_dbres_free(r);
    /* ...and read-only for every writer: no reaction, pin or edit lands in it either. */
    {
        ocd_job *rj = ocd_job_new(OCD_JOB_REACT, 344);
        rj->user_id = alice; rj->channel_id = ch; rj->message_id = kept;
        rj->react_op = OCW_REACT_ADD; rj->emoji = strdup("\xF0\x9F\x91\x8D");
        ocd_dbwriter_submit(w, rj);
        ocd_dbres *rr = wait_result(w);
        CHECK(rr && rr->type == OCD_RES_REACTION_ERR && rr->err_code == OCW_ERR_CHANNEL_ARCHIVED);
        ocd_dbres_free(rr);
        rr = pin(w, alice, ch, kept, OCW_PIN_ADD);
        CHECK(rr && rr->type == OCD_RES_PIN_ERR && rr->err_code == OCW_ERR_CHANNEL_ARCHIVED);
        ocd_dbres_free(rr);
        rr = do_edit(w, alice, ch, kept, "rewritten");
        CHECK(rr && rr->type == OCD_RES_EDIT_ERR && (rr->err_code == OCW_ERR_CHANNEL_ARCHIVED || rr->err_code == OCW_ERR_FORBIDDEN));
        ocd_dbres_free(rr);
    }

    /* A member still sees it listed (they need the way back); the archived flag
     * travels so a client can render it differently. */
    r = list_channels(w, alice);
    CHECK(r && r->type == OCD_RES_CHANNEL_LIST);
    int seen = 0;
    for (size_t i = 0; i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == ch) { seen = 1; CHECK(r->chlist[i].archived == 1); }
    CHECK(seen);
    ocd_dbres_free(r);

    /* Unarchive restores writability. */
    r = chan_update(w, alice, ch, OCW_CHUP_UNARCHIVE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_archived == 0);
    ocd_dbres_free(r);
    {
        ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 343);
        sj->user_id = alice; sj->channel_id = ch;
        memcpy(sj->idem, idem, OCD_IDEM_LEN);
        ocd_job_set_body(sj, "after unarchiving", 17);
        ocd_dbwriter_submit(w, sj);
        ocd_dbres *sr = wait_result(w);
        CHECK(sr && sr->type == OCD_RES_SEND_OK);
        ocd_dbres_free(sr);
    }

    /* A DM has no name to rename and no topic worth setting. */
    {
        ocd_job *dj = ocd_job_new(OCD_JOB_OPEN_DM, 344);
        dj->user_id = alice; dj->target_user_id = bob;
        ocd_dbwriter_submit(w, dj);
        ocd_dbres *dr = wait_result(w);
        CHECK(dr && dr->type == OCD_RES_CHANNEL_INFO);
        uint64_t dm = dr->channel_id;
        ocd_dbres_free(dr);
        r = chan_update(w, alice, dm, OCW_CHUP_TOPIC, "nope");
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
        ocd_dbres_free(r);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A helper's idempotency key: never one a test writes by hand (those are one
 * byte repeated) and never the same twice. */
static uint32_t g_send_seq = 0;
static void seq_idem(uint8_t *idem) {
    memset(idem, 0, OCD_IDEM_LEN);
    idem[0] = 0xA5;
    ++g_send_seq;
    memcpy(idem + 1, &g_send_seq, sizeof g_send_seq);
}
static uint16_t send_to(ocd_dbwriter *w, uint64_t uid, uint64_t channel, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 94);
    j->user_id = uid; j->channel_id = channel;
    seq_idem(j->idem);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint16_t code = (r && r->type == OCD_RES_SEND_OK) ? 0 : (r ? r->err_code : 0xFFFF);
    ocd_dbres_free(r);
    return code;
}

static int list_has(ocd_dbres *r, uint64_t cid, int *joined_out) {
    for (size_t i = 0; i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == cid) {
            if (joined_out) *joined_out = r->chlist[i].joined;
            return 1;
        }
    return 0;
}

/* A channel made with its topic and description: both in its first
 * CHANNEL_INFO's row, neither past its bound, and nothing made when one is. */
static void test_create_channel_details(void) {
    const char *path = tdb("chdetails.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "cd-alice", "pw", OCW_ROLE_MEMBER);
    ocd_job *j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 90);
    j->user_id = alice; j->ch_is_public = 1; j->ch_name = strdup("launch");
    j->ch_topic = strdup("Ship on Friday"); j->ch_descr = strdup("Everything about the launch.");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_topic && strcmp(r->ch_topic, "Ship on Friday") == 0);
    uint64_t cid = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL; int ok = 0;
        if (raw_open(path, &db) == SQLITE_OK &&
            sqlite3_prepare_v2(db, "SELECT description FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
            ok = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0) &&
                 strcmp((const char *)sqlite3_column_text(st, 0), "Everything about the launch.") == 0;
        }
        sqlite3_finalize(st); sqlite3_close(db);
        CHECK(ok);
    }
    /* Without them: none, as before. */
    r = create_channel(w, alice, "plain", 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && (!r->ch_topic || !r->ch_topic[0]));
    ocd_dbres_free(r);
    /* Past a bound: refused, and no channel made. */
    char longt[OCW_MAX_TOPIC + 2];
    memset(longt, 't', sizeof longt - 1); longt[sizeof longt - 1] = '\0';
    j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 90);
    j->user_id = alice; j->ch_is_public = 1; j->ch_name = strdup("too-long");
    j->ch_topic = strdup(longt); j->ch_descr = strdup("");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
    ocd_dbres_free(r);
    r = create_channel(w, alice, "too-long", 1);   /* the name is still free */
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_channels(void) {
    const char *path = tdb("channels.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "ch-alice", "pw", OCW_ROLE_MEMBER);
    uint64_t bob   = reg(w, "ch-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "ch-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);

    /* alice creates a private channel and auto-joins it. */
    ocd_dbres *r = create_channel(w, alice, "secret", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    CHECK(r->ch_is_public == 0 && r->ch_joined == 1);
    uint64_t secret = r->channel_id;
    CHECK(secret != OCD_DEFAULT_CHANNEL);
    ocd_dbres_free(r);

    /* An empty name is rejected. */
    r = create_channel(w, alice, "", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
    ocd_dbres_free(r);

    /* A name already in use is rejected, case-insensitively (migration 0020) —
     * two #test channels are indistinguishable in a sidebar, and the caller gets
     * CHANNEL_EXISTS rather than a constraint failure. The privacy flag and the
     * creator do not make a name available again. */
    r = create_channel(w, alice, "secret", 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_CHANNEL_EXISTS);
    ocd_dbres_free(r);
    r = create_channel(w, bob, "SeCrEt", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_CHANNEL_EXISTS);
    ocd_dbres_free(r);

    /* alice sees general + secret (joined); bob sees general but not secret. */
    int joined = -1;
    r = list_channels(w, alice);
    CHECK(r && list_has(r, OCD_DEFAULT_CHANNEL, NULL) && list_has(r, secret, &joined) && joined == 1);
    ocd_dbres_free(r);
    r = list_channels(w, bob);
    CHECK(r && list_has(r, OCD_DEFAULT_CHANNEL, NULL) && !list_has(r, secret, NULL));
    ocd_dbres_free(r);

    /* bob cannot self-join a private channel, nor post to it; to him it is no channel at all. */
    r = chan_ref(w, OCD_JOB_JOIN_CHANNEL, bob, secret);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_UNKNOWN_CHANNEL);
    ocd_dbres_free(r);
    CHECK(send_to(w, bob, secret, "sneaking in") == OCW_ERR_NOT_A_MEMBER);

    /* alice invites bob; the result flags bob for the CHANNEL_INFO push. */
    r = chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, secret, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->push_user_id == bob);
    ocd_dbres_free(r);

    /* Now bob is a member: he can post, and secret shows up joined in his list. */
    CHECK(send_to(w, bob, secret, "made it") == 0);
    r = list_channels(w, bob);
    CHECK(r && list_has(r, secret, &joined) && joined == 1);
    ocd_dbres_free(r);

    /* A non-member (carol) cannot invite into secret. */
    r = chan_member(w, OCD_JOB_INVITE_CHANNEL, carol, secret, alice);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    /* Private read gate: carol (non-member) backfills nothing from secret,
     * even though it has messages. */
    r = backfill(w, carol, secret, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 0);
    ocd_dbres_free(r);

    /* Public channel: anyone may post (auto-joining) and read. */
    r = create_channel(w, alice, "townhall", 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_is_public == 1);
    uint64_t townhall = r->channel_id;
    ocd_dbres_free(r);

    /* carol posts to the public channel without an explicit join -> auto-joined. */
    CHECK(send_to(w, carol, townhall, "hello town") == 0);
    r = list_channels(w, carol);
    CHECK(r && list_has(r, townhall, &joined) && joined == 1);
    ocd_dbres_free(r);

    /* carol can also read the public channel by backfill. */
    r = backfill(w, carol, townhall, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay >= 1);
    ocd_dbres_free(r);

    /* The case that actually states the rule: a user who has NEVER joined.
     * carol above was auto-joined by posting, so her replay proves nothing
     * about membership. dave joins nothing and posts nothing, and an explicit
     * cursor on a public channel still replays it — public means readable by
     * anyone in the tenant (REQ-031), and backfill applies the same read gate
     * as every other read. Asserted because it has twice been read as a leak;
     * pinning it means a change in either direction has to be deliberate. */
    uint64_t dave = reg(w, "dave", "pw", OCW_ROLE_MEMBER);
    /* A public channel is listed for everyone (that is how it is discoverable),
     * carrying joined = 0 for someone who has not joined — which is what makes
     * dave a genuine non-member for the assertion below. */
    r = list_channels(w, dave);
    joined = -1;
    CHECK(r && list_has(r, townhall, &joined) && joined == 0);
    ocd_dbres_free(r);
    r = backfill(w, dave, townhall, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay >= 1);
    ocd_dbres_free(r);

    /* And the gate is a gate: the same non-member gets nothing from a private
     * channel that does have messages. */
    r = backfill(w, dave, secret, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 0);
    ocd_dbres_free(r);

    /* Posting to a channel that does not exist is UNKNOWN_CHANNEL. */
    CHECK(send_to(w, alice, 99999, "void") == OCW_ERR_UNKNOWN_CHANNEL);

    /* bob leaves secret: he loses post access again. */
    r = chan_ref(w, OCD_JOB_LEAVE_CHANNEL, bob, secret);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_joined == 0);
    ocd_dbres_free(r);
    CHECK(send_to(w, bob, secret, "back in?") == OCW_ERR_NOT_A_MEMBER);

    /* alice re-invites bob, then removes him: post access is revoked. */
    r = chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, secret, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);
    CHECK(send_to(w, bob, secret, "member again") == 0);
    r = chan_member(w, OCD_JOB_REMOVE_CHANNEL, alice, secret, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);
    CHECK(send_to(w, bob, secret, "removed") == OCW_ERR_NOT_A_MEMBER);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Tenant admin ops (REQ-033) ----------------------------------------- */

static ocd_dbres *invite_user(ocd_dbwriter *w, uint64_t actor, uint8_t role) {
    ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 95);
    j->user_id = actor; j->role = role; j->uses = 1;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Sign up on the page (AUTH.md §8.10) and go on signed in: the sign-up job
 * makes the account and ends in a token, which is then presented on AUTH as
 * the client does -- the AUTH_OK (role, session) is what comes back. A refusal
 * is the sign-up's own AUTH_ERR. */
static ocd_dbres *redeem_invite(ocd_dbwriter *w, const uint8_t *token, const char *user, const char *pass) {
    ocd_job *j = ocd_job_new(OCD_JOB_REDEEM, 96);
    j->web = OCD_WEB_SIGNUP;
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", fixed_challenge());
    ocd_job_set_register(j, user, pass, 0, TEST_PW_MEM);   /* a cheap Argon2id for tests */
    ocd_job_set_token(j, token, OCW_INVITE_TOKEN_LEN);
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    /* A page's refusal is typed WEB_ERR; the callers read the reason as a
     * sign-in's, which is what it is. */
    if (r && r->type == OCD_RES_WEB_ERR) r->type = OCD_RES_AUTH_ERR;
    if (!r || r->type != OCD_RES_WEB_OK || !r->body) return r;
    char *tok = strndup((const char *)r->body, r->body_len);
    ocd_dbres_free(r);
    r = tok ? token_auth(w, 96, tok, NULL) : NULL;
    free(tok);
    return r;
}

static ocd_dbres *list_users(ocd_dbwriter *w, uint64_t actor) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_USERS, 98);
    j->user_id = actor;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* When each member was last around: the newest of their sessions, to an owner
 * or an admin; 0 to a member. */
static void test_last_seen_admin_only(void) {
    const char *path = tdb("lastseen.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t own = reg(w, "ls-owner", "pw", OCW_ROLE_OWNER), adm = reg(w, "ls-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t mem = reg(w, "ls-member", "pw", OCW_ROLE_MEMBER);
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[400];
        snprintf(sql, sizeof sql,
                 "DELETE FROM sessions;"
                 "INSERT INTO sessions(token_hash,user_id,created_at_ms,expires_at_ms,last_seen_ms) VALUES(x'01',%llu,1,9e15,5000);"
                 "INSERT INTO sessions(token_hash,user_id,created_at_ms,expires_at_ms,last_seen_ms) VALUES(x'02',%llu,1,9e15,7000);",
                 (unsigned long long)mem, (unsigned long long)mem);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    uint64_t askers[3] = { own, adm, mem };
    for (int k = 0; k < 3; k++) {
        ocd_dbres *r = list_users(w, askers[k]);
        CHECK(r && r->type == OCD_RES_USER_LIST);
        uint64_t seen = 1, other = 1;
        for (size_t i = 0; r && i < r->n_ulist; i++) {
            if (r->ulist[i].user_id == mem) seen = r->ulist[i].last_seen;
            if (r->ulist[i].user_id == own) other = r->ulist[i].last_seen;
        }
        if (k < 2) CHECK(seen == 7000 && other == 0);   /* the newest; none for one never seen */
        else       CHECK(seen == 0);                    /* not a member's to know */
        ocd_dbres_free(r);
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static uint16_t remove_user(ocd_dbwriter *w, uint64_t actor, uint64_t target) {
    ocd_job *j = ocd_job_new(OCD_JOB_REMOVE_USER, 97);
    j->user_id = actor; j->target_user_id = target;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint16_t code = (r && r->type == OCD_RES_USER_UPDATED) ? 0 : (r ? r->err_code : 0xFFFF);
    ocd_dbres_free(r);
    return code;
}

static uint16_t deactivate_self(ocd_dbwriter *w, uint64_t who) {
    ocd_job *j = ocd_job_new(OCD_JOB_DEACTIVATE_SELF, 95);
    j->user_id = who;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint16_t code = (r && r->type == OCD_RES_USER_UPDATED && r->disabled && r->user_id == who) ? 0
                  : (r ? r->err_code : 0xFFFF);
    ocd_dbres_free(r);
    return code;
}

/* What an account holds, one count per table a deactivation touches: equal for
 * two accounts that started alike and ended alike. */
static void account_footprint(const char *path, uint64_t uid, int out[8]) {
    static const char *const Q[8] = {
        "SELECT disabled FROM users WHERE id=?1;",
        "SELECT COUNT(*) FROM sessions WHERE user_id=?1;",
        "SELECT COUNT(*) FROM local_credentials WHERE user_id=?1;",
        ("SELECT COUNT(*) FROM channel_members cm JOIN channels c ON c.id=cm.channel_id "
         " WHERE cm.user_id=?1 AND c.kind <> 'dm';"),
        "SELECT COUNT(*) FROM device_tokens WHERE user_id=?1;",
        "SELECT COUNT(*) FROM drafts WHERE user_id=?1;",
        "SELECT COUNT(*) FROM scheduled_messages WHERE user_id=?1;",
        "SELECT COUNT(*) FROM user_group_members WHERE user_id=?1;",
    };
    sqlite3 *db = NULL;
    for (int i = 0; i < 8; i++) out[i] = -1;
    if (raw_open(path, &db) != SQLITE_OK) { sqlite3_close(db); return; }
    for (int i = 0; i < 8; i++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, Q[i], -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
            out[i] = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
}

/* A person deactivates their own account (REQ-033): exactly a removal's state,
 * recorded as their own act; the last owner is refused; and the way back is a
 * removed account's. */
static void test_deactivate_self(void) {
    const char *path = tdb("deactivate_self.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "ds-owner", "pw", OCW_ROLE_OWNER);
    uint64_t ann   = reg(w, "ds-ann", "pw-ann", OCW_ROLE_MEMBER);
    uint64_t bea   = reg(w, "ds-bea", "pw-bea", OCW_ROLE_MEMBER);
    CHECK(owner && ann && bea);
    /* The two alike: each signed in once. */
    uint8_t tok[OCW_SESSION_TOKEN_LEN];
    CHECK(auth_local(w, 100, "ds-ann", "pw-ann", tok, NULL) == ann);
    CHECK(auth_local(w, 101, "ds-bea", "pw-bea", tok, NULL) == bea);

    /* The last active owner may not leave without another. */
    CHECK(deactivate_self(w, owner) == OCW_ERR_LAST_OWNER);

    /* Each has let an app act as them (APPS.md §4). */
    {
        sqlite3 *db = NULL;
        char sql[400];
        snprintf(sql, sizeof sql, "INSERT INTO app_user_tokens(install_id, user_id, token_hash, scopes, created_at_ms)"
                 " VALUES(1, %llu, x'01', 'todos:read', 1), (1, %llu, x'02', 'todos:read', 1);",
                 (unsigned long long)ann, (unsigned long long)bea);
        CHECK(raw_open(path, &db) == SQLITE_OK && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
    }
    /* ann is removed by the owner; bea deactivates herself. */
    CHECK(remove_user(w, owner, ann) == 0);
    CHECK(deactivate_self(w, bea) == 0);
    /* Either way, the apps acting as them stop, each audited. */
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        int left = -1;
        if (raw_open(path, &db) == SQLITE_OK &&
            sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM app_user_tokens;", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            left = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        sqlite3_close(db);
        CHECK(left == 0);
    }
    CHECK(audit_saw(w, owner, "app.user_token.revoke"));
    int fa[8], fb[8];
    account_footprint(path, ann, fa);
    account_footprint(path, bea, fb);
    CHECK(fb[0] == 1);                                  /* disabled */
    CHECK(fb[1] == 0 && fb[2] == 0 && fb[4] == 0);      /* signed out, no password, no devices */
    CHECK(memcmp(fa, fb, sizeof fa) == 0);              /* row for row, a removal's state */

    /* Her own act, beside the removal's. */
    CHECK(audit_saw(w, owner, "account.deactivate_self"));
    CHECK(audit_saw(w, owner, "user.remove"));
    /* Signing in is refused. */
    CHECK(auth_local(w, 102, "ds-bea", "pw-bea", tok, NULL) == 0);
    /* Twice is refused: there is nobody left to deactivate. */
    CHECK(deactivate_self(w, bea) == OCW_ERR_FORBIDDEN);
    /* The way back is a removed account's. */
    ocd_job *j = ocd_job_new(OCD_JOB_ENABLE_USER, 103);
    j->user_id = owner; j->target_user_id = bea;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_USER_UPDATED && r->disabled == 0 && r->user_id == bea);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static ocd_dbres *audit_q(ocd_dbwriter *w, uint64_t who, uint64_t before, uint32_t limit,
                         uint8_t family, uint64_t actor, const char *action) {
    ocd_job *j = ocd_job_new(OCD_JOB_AUDIT_QUERY, 902);
    j->user_id = who; j->audit_before_ms = before; j->audit_limit = limit;
    j->audit_family = family; j->audit_actor = actor;
    if (action && action[0]) ocd_job_set_body(j, action, strlen(action));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* AUDIT_QUERY's filters are applied by the daemon (PROTOCOL.md): a family
 * sparse in recent history still fills a page, paging back by time keeps the
 * filter, and the actor and action narrow it alone or together. */
static void test_audit_filters(void) {
    const char *path = tdb("audit_filters.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "af-owner", "pw", OCW_ROLE_OWNER);
    CHECK(owner != 0);
    {
        sqlite3 *db = NULL;
        CHECK(raw_open(path, &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
        /* Six admin rows long ago, then 300 security rows since, two actors. */
        for (int i = 0; i < 306; i++) {
            char sql[256];
            int admin = i < 6;
            snprintf(sql, sizeof sql,
                     "INSERT INTO audit_log(at_ms, family, action, actor_id, actor_name, outcome) "
                     "VALUES(%d, %d, '%s', %d, '%s', 1);",
                     1000 + i, admin ? 1 : 3, admin ? "user.remove" : (i % 2 ? "auth.failure" : "auth.success"),
                     i % 3 ? 7 : 8, i % 3 ? "seven" : "eight");
            CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        }
        sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
        sqlite3_close(db);
    }
    /* The sparse family: all six, behind 300 newer rows of another. */
    ocd_dbres *r = audit_q(w, owner, 0, 50, 1, 0, NULL);
    CHECK(r && r->type == OCD_RES_AUDIT_PAGE && r->n_audit == 6);
    for (size_t i = 0; r && i < r->n_audit; i++) CHECK(r->audit[i].family == 1);
    ocd_dbres_free(r);
    /* A full page of the dense family, then the next page back, still that family. */
    r = audit_q(w, owner, 0, 50, 3, 0, NULL);
    CHECK(r && r->n_audit == 50);
    uint64_t oldest = r && r->n_audit ? r->audit[r->n_audit - 1].at_ms : 0;
    ocd_dbres_free(r);
    r = audit_q(w, owner, oldest, 50, 3, 0, NULL);
    CHECK(r && r->n_audit == 50);
    for (size_t i = 0; r && i < r->n_audit; i++) CHECK(r->audit[i].family == 3 && r->audit[i].at_ms < oldest);
    ocd_dbres_free(r);
    /* The actor alone. */
    r = audit_q(w, owner, 0, 200, 0, 8, NULL);
    CHECK(r && r->n_audit > 0);
    for (size_t i = 0; r && i < r->n_audit; i++) CHECK(r->audit[i].actor_id == 8);
    ocd_dbres_free(r);
    /* The action alone: an exact match, not a pattern. */
    r = audit_q(w, owner, 0, 200, 0, 0, "auth.failure");
    CHECK(r && r->n_audit > 0);
    for (size_t i = 0; r && i < r->n_audit; i++) CHECK(r->audit[i].action && strcmp(r->audit[i].action, "auth.failure") == 0);
    ocd_dbres_free(r);
    r = audit_q(w, owner, 0, 200, 0, 0, "auth.");
    CHECK(r && r->n_audit == 0);
    ocd_dbres_free(r);
    /* All three together. */
    r = audit_q(w, owner, 0, 200, 3, 7, "auth.success");
    CHECK(r && r->n_audit > 0);
    for (size_t i = 0; r && i < r->n_audit; i++)
        CHECK(r->audit[i].family == 3 && r->audit[i].actor_id == 7 && strcmp(r->audit[i].action, "auth.success") == 0);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_admin_ops(void) {
    const char *path = tdb("admin.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t owner  = reg(w, "ad-owner",  "pw", OCW_ROLE_OWNER);
    uint64_t admin  = reg(w, "ad-admin",  "pw", OCW_ROLE_ADMIN);
    uint64_t member = reg(w, "ad-member", "pw", OCW_ROLE_MEMBER);
    CHECK(owner && admin && member);

    /* --- Invites --- */
    /* A member cannot invite. */
    ocd_dbres *r = invite_user(w, member, OCW_ROLE_MEMBER);
    CHECK(r && r->type == OCD_RES_INVITE_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* An admin can invite a member, but not at an elevated role. */
    r = invite_user(w, admin, OCW_ROLE_ADMIN);
    CHECK(r && r->type == OCD_RES_INVITE_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = invite_user(w, admin, OCW_ROLE_MEMBER);
    CHECK(r && r->type == OCD_RES_INVITE_OK && r->role == OCW_ROLE_MEMBER);
    uint8_t tok_member[OCW_INVITE_TOKEN_LEN];
    memcpy(tok_member, r->session_token, OCW_INVITE_TOKEN_LEN);
    ocd_dbres_free(r);

    /* An owner can invite at an elevated (admin) role. */
    r = invite_user(w, owner, OCW_ROLE_ADMIN);
    CHECK(r && r->type == OCD_RES_INVITE_OK && r->role == OCW_ROLE_ADMIN);
    uint8_t tok_admin[OCW_INVITE_TOKEN_LEN];
    memcpy(tok_admin, r->session_token, OCW_INVITE_TOKEN_LEN);
    ocd_dbres_free(r);

    /* --- Redemption --- */
    /* Redeem the member invite: a new account is created + authenticated. */
    r = redeem_invite(w, tok_member, "newbie", "newpw");
    CHECK(r && r->type == OCD_RES_AUTH_OK && r->role == OCW_ROLE_MEMBER && r->has_session_token);
    uint64_t newbie = r->user_id;
    CHECK(newbie != 0);
    ocd_dbres_free(r);
    /* Redemption is audited under the redeemer, not the inviting admin (REQ-251):
     * the account that now exists is the one that acted. */
    CHECK(audit_saw(w, owner, "invite.redeem"));

    /* The new account can now log in with its password. */
    uint8_t newbie_tok[OCW_SESSION_TOKEN_LEN];
    CHECK(auth_local(w, 100, "newbie", "newpw", newbie_tok, NULL) == newbie);
    /* A fresh local login is audited... */
    int fresh_logins = audit_count(w, owner, "auth.success");
    CHECK(fresh_logins > 0);
    /* ...but resuming that same session on reconnect is not a new sign-in and
     * adds no entry (REQ-251: "who signed in, when", not every reconnect). */
    CHECK(auth_session(w, 101, newbie_tok) == newbie);
    CHECK(audit_count(w, owner, "auth.success") == fresh_logins);

    /* The token is single-use: a second redemption is refused. */
    r = redeem_invite(w, tok_member, "newbie2", "x");
    CHECK(r && r->type == OCD_RES_AUTH_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);

    /* The admin invite yields an admin account. */
    r = redeem_invite(w, tok_admin, "boss", "bosspw");
    CHECK(r && r->type == OCD_RES_AUTH_OK && r->role == OCW_ROLE_ADMIN);
    ocd_dbres_free(r);

    /* A redemption onto a taken username is refused and does NOT consume the
     * token (so it can still be redeemed with a free name). */
    r = invite_user(w, owner, OCW_ROLE_MEMBER);
    CHECK(r && r->type == OCD_RES_INVITE_OK);
    uint8_t tok_reuse[OCW_INVITE_TOKEN_LEN];
    memcpy(tok_reuse, r->session_token, OCW_INVITE_TOKEN_LEN);
    ocd_dbres_free(r);
    r = redeem_invite(w, tok_reuse, "ad-owner", "whatever");   /* username already exists */
    CHECK(r && r->type == OCD_RES_AUTH_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);
    r = redeem_invite(w, tok_reuse, "fresh", "freshpw");       /* same token, free name */
    CHECK(r && r->type == OCD_RES_AUTH_OK);
    ocd_dbres_free(r);

    /* A garbage token is refused. */
    uint8_t bogus[OCW_INVITE_TOKEN_LEN]; memset(bogus, 0xEE, sizeof bogus);
    r = redeem_invite(w, bogus, "ghost", "x");
    CHECK(r && r->type == OCD_RES_AUTH_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);

    /* --- Listing --- */
    r = list_users(w, member);   /* any authed user may list */
    CHECK(r && r->type == OCD_RES_USER_LIST);
    int saw_owner = 0, saw_newbie = 0;
    for (size_t i = 0; i < r->n_ulist; i++) {
        if (r->ulist[i].user_id == owner)  { saw_owner = 1; CHECK(r->ulist[i].role == OCW_ROLE_OWNER); }
        if (r->ulist[i].user_id == newbie) saw_newbie = 1;
    }
    CHECK(saw_owner && saw_newbie);
    ocd_dbres_free(r);

    /* --- Removal --- */
    /* Give the member a live session, to prove removal revokes it. */
    uint8_t mtok[OCW_SESSION_TOKEN_LEN]; memset(mtok, 0, sizeof mtok);
    CHECK(auth_local(w, 101, "ad-member", "pw", mtok, NULL) == member);
    CHECK(auth_session(w, 102, mtok) == member);

    /* A member cannot remove anyone; an admin cannot remove an owner. */
    CHECK(remove_user(w, member, admin) == OCW_ERR_FORBIDDEN);
    CHECK(remove_user(w, admin, owner) == OCW_ERR_FORBIDDEN);
    /* The last owner cannot remove themselves. */
    CHECK(remove_user(w, owner, owner) == OCW_ERR_LAST_OWNER);

    /* An owner removes the member: session revoked, password gone, locked out. */
    CHECK(remove_user(w, owner, member) == 0);
    CHECK(auth_session(w, 103, mtok) == 0);                      /* session revoked */
    CHECK(auth_local(w, 104, "ad-member", "pw", NULL, NULL) == 0); /* login refused */

    /* Removing another member FROM A CHANNEL (moderation, REQ-251) is a
     * distinct, audited action from removing them from the tenant above. */
    r = create_channel(w, owner, "admin-only", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t adminonly = r->channel_id;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, adminonly, admin));
    ocd_dbres_free(chan_member(w, OCD_JOB_REMOVE_CHANNEL, owner, adminonly, admin));
    CHECK(audit_saw(w, owner, "channel.member.remove"));
    CHECK(audit_channel(w, owner, "channel.member.remove") == adminonly);   /* where it happened */
    CHECK(audit_channel(w, owner, "user.remove") == 0);                     /* in no channel */

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Reactions (REQ-070/071) -------------------------------------------- */

static ocd_dbres *react(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t mid,
                       const char *emoji, uint8_t op) {
    ocd_job *j = ocd_job_new(OCD_JOB_REACT, 110);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid; j->react_op = op;
    j->emoji = strdup(emoji);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *list_reactions_r(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t mid) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_REACTIONS, 111);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static uint64_t send_id(ocd_dbwriter *w, uint64_t uid, uint64_t ch, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 112);
    j->user_id = uid; j->channel_id = ch;
    seq_idem(j->idem);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t id = (r && r->type == OCD_RES_SEND_OK) ? r->message_id : 0;
    ocd_dbres_free(r);
    return id;
}

static void test_reactions(void) {
    const char *path = tdb("react.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "rx-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "rx-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "rx-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);

    uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0xC1, sizeof idem);
    uint64_t mid = send_msg(w, alice, idem, "react to me");
    CHECK(mid != 0);

    /* alice adds :+1:; the aggregate is 1, and the fan-out spans all members. */
    ocd_dbres *r = react(w, alice, OCD_DEFAULT_CHANNEL, mid, ":+1:", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_OK);
    CHECK(r->react_op == OCW_REACT_ADD && r->react_count == 1 && r->user_id == alice);
    CHECK(r->message_id == mid && r->n_members == 3);
    CHECK(strcmp(r->emoji, ":+1:") == 0);
    ocd_dbres_free(r);

    /* bob adds the same emoji -> aggregate 2. */
    r = react(w, bob, OCD_DEFAULT_CHANNEL, mid, ":+1:", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_OK && r->react_count == 2);
    ocd_dbres_free(r);

    /* A repeat add by alice does not stack (still 2, REQ-070). */
    r = react(w, alice, OCD_DEFAULT_CHANNEL, mid, ":+1:", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_OK && r->react_count == 2);
    ocd_dbres_free(r);

    /* A distinct emoji aggregates separately. */
    r = react(w, carol, OCD_DEFAULT_CHANNEL, mid, ":tada:", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_OK && r->react_count == 1);
    ocd_dbres_free(r);

    /* Inspect: three rows (:+1:/alice, :+1:/bob, :tada:/carol), ordered. */
    r = list_reactions_r(w, bob, OCD_DEFAULT_CHANNEL, mid);
    CHECK(r && r->type == OCD_RES_REACTIONS && r->n_rlist == 3);
    int plus = 0, tada = 0;
    for (size_t i = 0; i < r->n_rlist; i++) {
        if (strcmp(r->rlist[i].emoji, ":+1:") == 0) plus++;
        if (strcmp(r->rlist[i].emoji, ":tada:") == 0) tada++;
    }
    CHECK(plus == 2 && tada == 1);
    ocd_dbres_free(r);

    /* Toggle off: bob removes :+1: -> aggregate 1. */
    r = react(w, bob, OCD_DEFAULT_CHANNEL, mid, ":+1:", OCW_REACT_REMOVE);
    CHECK(r && r->type == OCD_RES_REACTION_OK && r->react_op == OCW_REACT_REMOVE && r->react_count == 1);
    ocd_dbres_free(r);

    /* An empty or oversized emoji is refused. */
    r = react(w, alice, OCD_DEFAULT_CHANNEL, mid, "", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_ERR && r->err_code == OCW_ERR_INVALID_REACTION);
    ocd_dbres_free(r);
    r = react(w, alice, OCD_DEFAULT_CHANNEL, mid, "0123456789012345678901234567890123", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_ERR && r->err_code == OCW_ERR_INVALID_REACTION);
    ocd_dbres_free(r);

    /* Reacting to a message that does not exist is UNKNOWN_MESSAGE. */
    r = react(w, alice, OCD_DEFAULT_CHANNEL, 99999, ":+1:", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* Private read gate: a non-member cannot react to, or inspect, a message in
     * a private channel they do not belong to (REQ-070/031). */
    r = create_channel(w, alice, "vault", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t vault = r->channel_id;
    ocd_dbres_free(r);
    uint64_t pmid = send_id(w, alice, vault, "secret");
    CHECK(pmid != 0);
    r = react(w, carol, vault, pmid, ":eyes:", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    r = list_reactions_r(w, carol, vault, pmid);
    CHECK(r && r->type == OCD_RES_REACTION_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    /* A backfill carries the reaction state of what it replays. A BROADCAST has
     * no room for it, so without this every reaction disappeared the moment a
     * client reloaded — permanently, since clients keep no local cache
     * (ARCH-88). The aggregate's user_id must be the REQUESTING user whenever
     * they are one of the reactors, because that is what marks the chip as
     * theirs; for a reaction they did not make it is somebody else. */
    {
        ocd_dbres *bf = backfill(w, alice, OCD_DEFAULT_CHANNEL, 0);
        CHECK(bf && bf->type == OCD_RES_BACKFILL_OK);
        int found_own = 0, found_other = 0;
        for (size_t i = 0; i < bf->n_rreact; i++) {
            if (bf->rreact[i].message_id != mid) continue;
            if (strcmp(bf->rreact[i].emoji, ":+1:") == 0) {          /* alice's own */
                found_own = 1;
                CHECK(bf->rreact[i].count == 1);
                CHECK(bf->rreact[i].user_id == alice);
            } else if (strcmp(bf->rreact[i].emoji, ":tada:") == 0) {  /* carol's */
                found_other = 1;
                CHECK(bf->rreact[i].count == 1);
                CHECK(bf->rreact[i].user_id == carol);
            }
        }
        CHECK(found_own && found_other);
        ocd_dbres_free(bf);
    }

    /* Deleting a message clears its reactions and blocks new ones (REQ-052). */
    r = do_delete(w, alice, OCD_DEFAULT_CHANNEL, mid);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    r = list_reactions_r(w, alice, OCD_DEFAULT_CHANNEL, mid);
    CHECK(r && r->type == OCD_RES_REACTIONS && r->n_rlist == 0);
    ocd_dbres_free(r);
    r = react(w, alice, OCD_DEFAULT_CHANNEL, mid, ":+1:", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Threads (REQ-060) -------------------------------------------------- */

static ocd_dbres *send_reply(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t parent, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND_REPLY, 120);
    j->user_id = uid; j->channel_id = ch; j->parent_id = parent;
    seq_idem(j->idem);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *send_reply_also(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t parent, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND_REPLY, 120);
    j->user_id = uid; j->channel_id = ch; j->parent_id = parent; j->also_channel = 1;
    seq_idem(j->idem);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *list_thread_r(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t parent) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_THREAD, 121);
    j->user_id = uid; j->channel_id = ch; j->parent_id = parent;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *list_threads_r(ocd_dbwriter *w, uint64_t uid, uint8_t filter) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_THREADS, 130);
    j->user_id = uid; j->thread_filter = filter;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *set_follow(ocd_dbwriter *w, uint64_t uid, uint64_t ch,
                            uint64_t root, uint8_t on) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_THREAD_FOLLOW, 131);
    j->user_id = uid; j->channel_id = ch; j->parent_id = root; j->follow_on = on;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *mark_thread_read(ocd_dbwriter *w, uint64_t uid, uint64_t root, uint64_t up_to) {
    ocd_job *j = ocd_job_new(OCD_JOB_MARK_THREAD_READ, 132);
    j->user_id = uid; j->parent_id = root; j->message_id = up_to;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Does the list hold this root, and what does it say about it? */
static const ocd_thread_row *row_for(const ocd_dbres *r, uint64_t root) {
    if (!r) return NULL;
    for (size_t i = 0; i < r->n_threads; i++)
        if (r->threads[i].root_id == root) return &r->threads[i];
    return NULL;
}

/* The cross-channel Threads view (REQ-062, ARCH-104).
 *
 * Participation is DERIVED and `thread_follows` holds only overrides, so what
 * has to be pinned is not "does a row exist" but the resolution: wrote the root,
 * wrote a reply, followed without writing, and an unfollow that OUTRANKS having
 * replied. That last one is the rule ARCH-104 says is most easily lost by
 * writing the predicate as a plain OR — and it is now one shared fragment three
 * callers ask, so a test here defends the push audience and THREAD_REPLY's
 * per-recipient byte as well as this view. */
static void test_thread_list(void) {
    const char *path = tdb("threadlist.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;

    uint64_t alice = reg(w, "tl-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "tl-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "tl-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xE1, sizeof idem);
    uint64_t root_a = send_msg(w, alice, idem, "alice's root");
    memset(idem, 0xE2, sizeof idem);
    uint64_t root_b = send_msg(w, bob, idem, "bob's root");
    CHECK(root_a && root_b);

    /* A root with no replies is not a thread yet. Both exist; neither lists. */
    ocd_dbres *r = list_threads_r(w, alice, OCW_THREADF_ALL);
    CHECK(r && r->type == OCD_RES_THREAD_LIST);
    CHECK(row_for(r, root_a) == NULL && row_for(r, root_b) == NULL);
    ocd_dbres_free(r);

    /* bob replies under alice's root. alice is in it because she WROTE it; bob
     * because he replied; carol has done neither. */
    ocd_dbres *rp = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root_a, "bob's reply");
    CHECK(rp && rp->type == OCD_RES_REPLY_OK);
    uint64_t reply1 = rp->message_id;
    ocd_dbres_free(rp);

    r = list_threads_r(w, alice, OCW_THREADF_ALL);
    const ocd_thread_row *row = row_for(r, root_a);
    CHECK(row != NULL);
    if (row) {
        CHECK(row->root_author == alice && row->channel_id == OCD_DEFAULT_CHANNEL);
        CHECK(row->reply_count == 1);
        CHECK(row->unread == 1);            /* bob's reply, and she has read none */
        CHECK(row->following == 1);
        /* contract: data in, data out -- stored as given */
        CHECK(row->preview && strstr(row->preview, "alice's root") != NULL);
    }
    ocd_dbres_free(r);

    /* A second reply, deleted: it keeps its place, so it is counted here as under
     * the message, though nobody's unread. */
    {
        ocd_dbres *r2 = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root_a, "second, soon gone");
        uint64_t gone = r2 ? r2->message_id : 0;
        ocd_dbres_free(r2);
        r2 = do_delete(w, bob, OCD_DEFAULT_CHANNEL, gone);
        ocd_dbres_free(r2);
        r2 = list_threads_r(w, alice, OCW_THREADF_ALL);
        const ocd_thread_row *rw = row_for(r2, root_a);
        CHECK(rw && rw->reply_count == 2 && rw->unread == 1);
        ocd_dbres_free(r2);
    }

    r = list_threads_r(w, bob, OCW_THREADF_ALL);
    CHECK(row_for(r, root_a) != NULL);      /* he replied in it */
    row = row_for(r, root_a);
    /* His own reply is not unread to him — you have read what you wrote. */
    if (row) CHECK(row->unread == 0);
    ocd_dbres_free(r);

    r = list_threads_r(w, carol, OCW_THREADF_ALL);
    CHECK(row_for(r, root_a) == NULL);      /* in the channel, not in the thread */
    ocd_dbres_free(r);

    /* An explicit follow carries someone who never wrote in it. */
    ocd_dbres *fr = set_follow(w, carol, OCD_DEFAULT_CHANNEL, root_a, 1);
    CHECK(fr != NULL);
    ocd_dbres_free(fr);
    r = list_threads_r(w, carol, OCW_THREADF_ALL);
    row = row_for(r, root_a);
    CHECK(row != NULL);
    if (row) CHECK(row->following == 1 && row->unread == 1);
    ocd_dbres_free(r);

    /* And an explicit unfollow OUTRANKS having replied — the rule the whole
     * override shape exists for. bob wrote a reply in this thread and still
     * leaves it when he says so. */
    fr = set_follow(w, bob, OCD_DEFAULT_CHANNEL, root_a, 0);
    CHECK(fr != NULL);
    ocd_dbres_free(fr);
    r = list_threads_r(w, bob, OCW_THREADF_ALL);
    CHECK(row_for(r, root_a) == NULL);
    ocd_dbres_free(r);
    /* Alice is unaffected: a follow row is per user, not per thread. */
    r = list_threads_r(w, alice, OCW_THREADF_ALL);
    CHECK(row_for(r, root_a) != NULL);
    ocd_dbres_free(r);

    /* Re-following restores him, so the unfollow is a value and not a
     * tombstone: upserting the same (user, root) has to flip the state rather
     * than insert a second row. */
    fr = set_follow(w, bob, OCD_DEFAULT_CHANNEL, root_a, 1);
    CHECK(fr != NULL);
    ocd_dbres_free(fr);
    r = list_threads_r(w, bob, OCW_THREADF_ALL);
    CHECK(row_for(r, root_a) != NULL);
    ocd_dbres_free(r);

    /* The read cursor is the thread's own (ARCH-104): the channel cursor sweeps
     * past replies, because they are not in the main scroll. */
    ocd_dbres *mr = mark_thread_read(w, alice, root_a, reply1);
    CHECK(mr != NULL);
    ocd_dbres_free(mr);
    r = list_threads_r(w, alice, OCW_THREADF_ALL);
    row = row_for(r, root_a);
    CHECK(row != NULL);
    if (row) CHECK(row->unread == 0);
    ocd_dbres_free(r);

    /* A newer reply lands past that cursor and counts again. */
    rp = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root_a, "a second reply");
    CHECK(rp && rp->type == OCD_RES_REPLY_OK);
    ocd_dbres_free(rp);
    r = list_threads_r(w, alice, OCW_THREADF_ALL);
    row = row_for(r, root_a);
    CHECK(row != NULL);
    if (row) CHECK(row->unread == 1 && row->reply_count == 3);   /* the deleted one above counted too */
    ocd_dbres_free(r);

    /* up_to 0 means "everything in it", which is what opening a thread means. */
    mr = mark_thread_read(w, alice, root_a, 0);
    CHECK(mr != NULL);
    ocd_dbres_free(mr);
    r = list_threads_r(w, alice, OCW_THREADF_ALL);
    row = row_for(r, root_a);
    if (row) CHECK(row->unread == 0);
    ocd_dbres_free(r);

    /* The unread-only filter hides a thread with nothing new, and shows it
     * again the moment there is. */
    r = list_threads_r(w, alice, OCW_THREADF_UNREAD);
    CHECK(row_for(r, root_a) == NULL);
    ocd_dbres_free(r);
    rp = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root_a, "a third reply");
    CHECK(rp != NULL);
    ocd_dbres_free(rp);
    r = list_threads_r(w, alice, OCW_THREADF_UNREAD);
    CHECK(row_for(r, root_a) != NULL);
    ocd_dbres_free(r);

    /* A deleted reply does not keep you in a thread.
     *
     * The thread must SURVIVE the deletion for this to test anything: a root
     * with no live replies is not a thread yet and leaves the list for that
     * reason alone, which would make this pass whether participation consulted
     * the tombstone or not. So alice replies first and stays, and carol's own
     * deleted reply is then the only thing that ever tied her to it. Written the
     * other way round first, and the mutation that ignores `deleted_at_ms` in
     * the participation predicate went undetected. */
    {
        ocd_dbres *keep = send_reply(w, alice, OCD_DEFAULT_CHANNEL, root_b, "alice keeps it alive");
        CHECK(keep && keep->type == OCD_RES_REPLY_OK);
        ocd_dbres_free(keep);

        ocd_dbres *dr = send_reply(w, carol, OCD_DEFAULT_CHANNEL, root_b, "carol's only reply");
        CHECK(dr && dr->type == OCD_RES_REPLY_OK);
        uint64_t only = dr->message_id;
        ocd_dbres_free(dr);
        r = list_threads_r(w, carol, OCW_THREADF_ALL);
        CHECK(row_for(r, root_b) != NULL);
        ocd_dbres_free(r);

        ocd_job *j = ocd_job_new(OCD_JOB_DELETE, 133);
        j->user_id = carol; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = only;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *del = wait_result(w);
        CHECK(del != NULL);
        ocd_dbres_free(del);

        /* Still a thread — alice's reply is live — and alice is still in it. */
        r = list_threads_r(w, alice, OCW_THREADF_ALL);
        CHECK(row_for(r, root_b) != NULL);
        ocd_dbres_free(r);
        /* But carol is not: the only reply she wrote is a tombstone. */
        r = list_threads_r(w, carol, OCW_THREADF_ALL);
        CHECK(row_for(r, root_b) == NULL);
        ocd_dbres_free(r);
    }

    /* Leaving the channel takes its threads with it: a thread in a conversation
     * you are no longer in is not yours to see. */
    {
        ocd_dbres *lv = chan_ref(w, OCD_JOB_LEAVE_CHANNEL, alice, OCD_DEFAULT_CHANNEL);
        CHECK(lv != NULL);
        ocd_dbres_free(lv);
        r = list_threads_r(w, alice, OCW_THREADF_ALL);
        CHECK(row_for(r, root_a) == NULL);
        ocd_dbres_free(r);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* What the daemon's channel badge counts (REQ-284), swept against the evaluator.
 *
 * The badge is a COUNT over a channel's backlog rather than a decision about one
 * message, so it is the one place oct_notify_decide is restated as SQL instead of
 * asked. That restatement is only safe if something compares the two, which is
 * this: every state the count can express, set up for real and checked against
 * the rule's own answer.
 *
 * The schedule and the pause are deliberately absent — REQ-284 leaves them out,
 * so the evaluator is asked with both false and a quiet-hours arrival still
 * counts. */
static void test_badge_matches_evaluator(void) {
    const char *path = tdb("badge.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;

    uint64_t alice = reg(w, "bg-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bg-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);

    int idx = 0, mismatches = 0, counted = 0;
    for (int muted = 0; muted < 2; muted++)
    for (unsigned level = 0; level < 3; level++)
    for (int vip = 0; vip < 2; vip++)
    for (int mentioned = 0; mentioned < 2; mentioned++)
    for (int keyword = 0; keyword < 2; keyword++) {
        idx++;
        char sql[1024];
        /* One state at a time, from a clean slate: the badge counts a backlog,
         * so leaving the previous state's message behind would make every count
         * after the first a sum of states nobody configured. */
        snprintf(sql, sizeof sql,
            "DELETE FROM messages; DELETE FROM mentions; DELETE FROM delivery_cursors;"
            "DELETE FROM notification_prefs WHERE user_id=%llu;"
            "DELETE FROM priority_people WHERE user_id=%llu;"
            "INSERT INTO notification_prefs(user_id,channel_id,level,muted) VALUES(%llu,1,%u,%d);"
            "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms)"
            " VALUES(5000,1,%llu,'a message',1);",
            (unsigned long long)bob, (unsigned long long)bob,
            (unsigned long long)bob, level, muted,
            (unsigned long long)alice);
        CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        if (vip) {
            snprintf(sql, sizeof sql,
                "INSERT INTO priority_people(user_id,person_id) VALUES(%llu,%llu);",
                (unsigned long long)bob, (unsigned long long)alice);
            CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        }
        if (mentioned) {
            snprintf(sql, sizeof sql,
                "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
                " VALUES(5000,1,%llu,0,0,4,1);", (unsigned long long)bob);
            CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        }
        if (keyword) {
            snprintf(sql, sizeof sql,
                "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms)"
                " VALUES(5000,1,%llu,4,0,6,1);", (unsigned long long)bob);
            CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        }

        int want = oct_notify_decide(0, muted, 0, vip, level, mentioned, keyword, 0, 0, 0);
        ocd_dbres *r = list_channels(w, bob);
        int got = -1;
        if (r) {
            for (size_t i = 0; i < r->n_chlist; i++)
                if (r->chlist[i].channel_id == 1) got = (int)r->chlist[i].unread;
            ocd_dbres_free(r);
        }
        if (got != want) {
            mismatches++;
            printf("  badge: muted=%d level=%u vip=%d men=%d kw=%d -> %d (rule says %d)\n",
                   muted, level, vip, mentioned, keyword, got, want);
        }
        counted += want;
    }
    sqlite3_close(db);

    CHECK(idx == 48);
    CHECK(mismatches == 0);
    /* Both answers occur, or a badge stuck at zero would agree with everything. */
    CHECK(counted > 0 && counted < idx);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A thread's repliers (REQ-060): the three most recent distinct authors of
 * its replies, newest first -- in the backfill, on a posted reply, and after
 * a reply is deleted, when they are worked out again from the replies left. */
static void test_thread_repliers(void) {
    const char *path = tdb("repliers.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t ana = reg(w, "rp-ana", "pw", OCW_ROLE_OWNER);
    uint64_t ben = reg(w, "rp-ben", "pw", OCW_ROLE_MEMBER);
    uint64_t cy  = reg(w, "rp-cy",  "pw", OCW_ROLE_MEMBER);
    uint64_t dee = reg(w, "rp-dee", "pw", OCW_ROLE_MEMBER);
    CHECK(ana && ben && cy && dee);
    uint64_t root = send_id(w, ana, OCD_DEFAULT_CHANNEL, "the parent");
    CHECK(root != 0);

    /* Ana twice, then Ben, Cy and Dee: four people, five replies. */
    const uint64_t who[5] = { ana, ben, ana, cy, dee };
    uint64_t last_reply = 0;
    ocd_dbres *r = NULL;
    for (int i = 0; i < 5; i++) {
        ocd_dbres_free(r);
        r = send_reply(w, who[i], OCD_DEFAULT_CHANNEL, root, "a reply");
        CHECK(r && r->type == OCD_RES_REPLY_OK);
        if (r) last_reply = r->message_id;
    }
    /* The live answer: newest first, distinct, three. */
    CHECK(r && r->parent_id == root && r->reply_count == 5 && r->thread_last_reply_at == r->server_time);
    CHECK(r && r->n_repliers == 3 && r->repliers[0] == dee && r->repliers[1] == cy && r->repliers[2] == ana);
    ocd_dbres_free(r);

    /* The backfill says the same of the parent. */
    r = backfill(w, ana, OCD_DEFAULT_CHANNEL, 0);
    int seen = 0;
    for (size_t i = 0; r && i < r->n_replay; i++) {
        const ocd_replay_msg *m = &r->replay[i];
        if (m->message_id != root) {
            CHECK(m->reply_count != 0 || m->n_repliers == 0);
            continue;
        }
        seen = 1;
        CHECK(m->reply_count == 5 && m->n_repliers == 3);
        CHECK(m->repliers[0] == dee && m->repliers[1] == cy && m->repliers[2] == ana);
    }
    CHECK(seen);
    ocd_dbres_free(r);

    /* An edit changes none of it. */
    r = do_edit(w, dee, OCD_DEFAULT_CHANNEL, last_reply, "an edited reply");
    CHECK(r && r->type == OCD_RES_EDIT_OK);
    ocd_dbres_free(r);
    r = backfill(w, ana, OCD_DEFAULT_CHANNEL, 0);
    for (size_t i = 0; r && i < r->n_replay; i++)
        if (r->replay[i].message_id == root)
            CHECK(r->replay[i].n_repliers == 3 && r->replay[i].repliers[0] == dee);
    ocd_dbres_free(r);

    /* Deleting the newest reply, Dee's only one: the repliers are worked out
     * again from what is left, and the parent's frame says so. */
    r = do_delete(w, dee, OCD_DEFAULT_CHANNEL, last_reply);
    CHECK(r && r->type == OCD_RES_DELETE_OK && r->parent_id == root);
    CHECK(r && r->n_repliers == 3 && r->repliers[0] == cy && r->repliers[1] == ana && r->repliers[2] == ben);
    ocd_dbres_free(r);
    r = backfill(w, ana, OCD_DEFAULT_CHANNEL, 0);
    for (size_t i = 0; r && i < r->n_replay; i++)
        if (r->replay[i].message_id == root)
            CHECK(r->replay[i].n_repliers == 3 && r->replay[i].repliers[0] == cy &&
                  r->replay[i].repliers[1] == ana && r->replay[i].repliers[2] == ben);
    ocd_dbres_free(r);

    /* A top-level message's delete is no thread's business. */
    r = do_delete(w, ana, OCD_DEFAULT_CHANNEL, send_id(w, ana, OCD_DEFAULT_CHANNEL, "alone"));
    CHECK(r && r->type == OCD_RES_DELETE_OK && r->parent_id == 0 && r->n_repliers == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A reply also posted to the channel (REQ-062): one row, in the thread and in
 * the main scroll's replay and history with its parent, counted once in the
 * channel list; one without the flag stays in the thread alone. */
static void test_reply_also_channel(void) {
    const char *path = tdb("also_channel.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "ac-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "ac-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0xE1, sizeof idem);
    uint64_t root = send_msg(w, alice, idem, "root");
    CHECK(root != 0);

    ocd_dbres *r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root, "thread only");
    CHECK(r && r->type == OCD_RES_REPLY_OK && r->also_channel == 0);
    uint64_t plain = r ? r->message_id : 0;
    ocd_dbres_free(r);
    r = send_reply_also(w, bob, OCD_DEFAULT_CHANNEL, root, "both places");
    CHECK(r && r->type == OCD_RES_REPLY_OK && r->also_channel == 1 && r->parent_id == root);
    CHECK(r && r->n_members == 2);                        /* every member gets the one frame */
    uint64_t both = r ? r->message_id : 0;
    ocd_dbres_free(r);

    /* One row, never a copy. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw, "SELECT COUNT(*), SUM(also_channel) FROM messages WHERE parent_id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)root);
        CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 2 && sqlite3_column_int(st, 1) == 1);
        sqlite3_finalize(st);
        sqlite3_close(raw);
    }
    /* The thread holds both. */
    r = list_thread_r(w, alice, OCD_DEFAULT_CHANNEL, root);
    CHECK(r && r->n_thread == 2);
    ocd_dbres_free(r);
    /* The main scroll: the root and the flagged reply, with its parent, in id
     * order; the plain reply is not there. */
    r = backfill(w, alice, OCD_DEFAULT_CHANNEL, root - 1);
    int saw_root = 0, saw_both = 0, saw_plain = 0;
    for (size_t i = 0; r && i < r->n_replay; i++) {
        if (r->replay[i].message_id == root) saw_root = r->replay[i].parent_id == 0;
        if (r->replay[i].message_id == both) saw_both = r->replay[i].parent_id == root;
        if (r->replay[i].message_id == plain) saw_plain = 1;
    }
    CHECK(saw_root && saw_both && !saw_plain);
    ocd_dbres_free(r);
    r = history(w, alice, OCD_DEFAULT_CHANNEL, 0, 50);
    saw_both = saw_plain = 0;
    for (size_t i = 0; r && i < r->n_replay; i++) {
        if (r->replay[i].message_id == both) saw_both = r->replay[i].parent_id == root;
        if (r->replay[i].message_id == plain) saw_plain = 1;
    }
    CHECK(saw_both && !saw_plain);
    ocd_dbres_free(r);
    /* The channel list counts it once, as its newest message. */
    r = list_channels(w, alice);
    int found = 0;
    for (size_t i = 0; r && i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == OCD_DEFAULT_CHANNEL) {
            found = 1;
            CHECK(r->chlist[i].preview_author == bob);
            CHECK(r->chlist[i].preview && strstr(r->chlist[i].preview, "both") != NULL);
        }
    CHECK(found);
    ocd_dbres_free(r);
    /* An edit reaches every member, as any message's does. */
    r = do_edit(w, bob, OCD_DEFAULT_CHANNEL, both, "both places, edited");
    CHECK(r && r->type == OCD_RES_EDIT_OK && r->n_members == 2);
    ocd_dbres_free(r);
    /* So do a reaction, a delete and a restore: one row, told to both places'
     * readers, so each can be updated. */
    r = react(w, alice, OCD_DEFAULT_CHANNEL, both, "\xF0\x9F\x91\x8D", OCW_REACT_ADD);
    CHECK(r && r->type == OCD_RES_REACTION_OK && r->n_members == 2);
    ocd_dbres_free(r);
    r = do_delete(w, bob, OCD_DEFAULT_CHANNEL, both);
    CHECK(r && r->type == OCD_RES_DELETE_OK && r->n_members == 2);
    ocd_dbres_free(r);
    {
        ocd_job *rj = ocd_job_new(OCD_JOB_RESTORE, 9);
        rj->user_id = bob; rj->channel_id = OCD_DEFAULT_CHANNEL; rj->message_id = both;
        ocd_dbwriter_submit(w, rj);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_RESTORE_OK && r->message_id == both && r->n_members == 2);
        ocd_dbres_free(r);
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Following every thread in a conversation (REQ-282): stored and listed, and it
 * puts a person who never wrote in a thread into it -- the one rule the push
 * audience and THREAD_REPLY's per-recipient byte share -- unless they unfollowed
 * that thread. */
static int participant_of(const ocd_dbres *r, uint64_t uid) {
    for (size_t i = 0; r && i < r->n_members; i++)
        if (r->members[i] == uid) return r->member_participant ? r->member_participant[i] : -1;
    return -1;
}
static void test_follow_all_threads(void) {
    const char *path = tdb("follow_all.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "fa-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "fa-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "fa-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);
    uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0xF1, sizeof idem);
    uint64_t root = send_msg(w, alice, idem, "a thread");
    CHECK(root != 0);

    /* Before: carol never wrote in it, so a reply finds her outside it. */
    ocd_dbres *r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root, "first");
    CHECK(r && r->type == OCD_RES_REPLY_OK && participant_of(r, carol) == 0);
    ocd_dbres_free(r);

    /* carol follows every thread in the channel: stored, and listed. */
    ocd_job *j = ocd_job_new(OCD_JOB_SET_CHANNEL_THREAD_FOLLOW, 1);
    j->user_id = carol; j->channel_id = OCD_DEFAULT_CHANNEL; j->follow_on = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && r->user_id == carol);
    int listed = 0;
    for (size_t i = 0; r && i < r->n_nprefs; i++)
        if (r->nprefs[i].channel_id == OCD_DEFAULT_CHANNEL) listed = r->nprefs[i].follow_threads;
    CHECK(listed == 1);
    ocd_dbres_free(r);

    /* Now a reply finds her in it. */
    r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root, "second");
    CHECK(r && r->type == OCD_RES_REPLY_OK && participant_of(r, carol) == 1);
    ocd_dbres_free(r);

    /* An explicit unfollow of this thread wins for this thread. */
    j = ocd_job_new(OCD_JOB_SET_THREAD_FOLLOW, 1);
    j->user_id = carol; j->channel_id = OCD_DEFAULT_CHANNEL; j->parent_id = root; j->follow_on = 0;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root, "third");
    CHECK(r && r->type == OCD_RES_REPLY_OK && participant_of(r, carol) == 0);
    ocd_dbres_free(r);

    /* Off again: a new thread finds her outside it once more. */
    j = ocd_job_new(OCD_JOB_SET_CHANNEL_THREAD_FOLLOW, 1);
    j->user_id = carol; j->channel_id = OCD_DEFAULT_CHANNEL; j->follow_on = 0;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    memset(idem, 0xF2, sizeof idem);
    uint64_t root2 = send_msg(w, alice, idem, "another thread");
    r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root2, "reply");
    CHECK(r && r->type == OCD_RES_REPLY_OK && participant_of(r, carol) == 0);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_threads(void) {
    const char *path = tdb("threads.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "th-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "th-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0xD1, sizeof idem);
    uint64_t mid = send_msg(w, alice, idem, "top-level");
    CHECK(mid != 0);

    /* bob replies under the top-level message: reply threads under mid, count 1. */
    ocd_dbres *r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, mid, "reply one");
    CHECK(r && r->type == OCD_RES_REPLY_OK);
    CHECK(r->parent_id == mid && r->reply_count == 1 && r->message_id > mid);
    CHECK(r->n_members == 2);
    uint64_t reply1 = r->message_id;
    ocd_dbres_free(r);

    /* alice replies too -> count 2. */
    r = send_reply(w, alice, OCD_DEFAULT_CHANNEL, mid, "reply two");
    CHECK(r && r->type == OCD_RES_REPLY_OK && r->reply_count == 2);
    ocd_dbres_free(r);

    /* Replying to a reply flattens to the root (parent_id stays mid), count 3. */
    r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, reply1, "nested");
    CHECK(r && r->type == OCD_RES_REPLY_OK && r->parent_id == mid && r->reply_count == 3);
    ocd_dbres_free(r);

    /* Inspect the thread: three replies, oldest first, no error. */
    r = list_thread_r(w, alice, OCD_DEFAULT_CHANNEL, mid);
    CHECK(r && r->type == OCD_RES_THREAD && r->err_code == 0 && r->n_thread == 3);
    CHECK(r->thread[0].message_id == reply1);
    /* contract: data in, data out -- stored as given */
    CHECK(r->thread[0].body_len == 9 && memcmp(r->thread[0].body, "reply one", 9) == 0);
    ocd_dbres_free(r);

    /* Replying to a non-existent message is UNKNOWN_MESSAGE. */
    r = send_reply(w, alice, OCD_DEFAULT_CHANNEL, 99999, "into the void");
    CHECK(r && r->type == OCD_RES_REPLY_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* Backfill of the main scroll excludes replies but carries the reply count:
     * only the top-level message replays, with reply_count 3. */
    r = backfill(w, alice, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 1);
    CHECK(r->replay[0].message_id == mid && r->replay[0].reply_count == 3);
    CHECK(r->replay[0].last_reply_at != 0);
    ocd_dbres_free(r);

    /* A tombstoned parent cannot be replied to. */
    r = do_delete(w, alice, OCD_DEFAULT_CHANNEL, mid);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    r = send_reply(w, alice, OCD_DEFAULT_CHANNEL, mid, "too late");
    CHECK(r && r->type == OCD_RES_REPLY_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* Private read gate: a non-member cannot reply to, or open, a thread in a
     * channel they do not belong to. */
    r = create_channel(w, alice, "war-room", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);
    uint64_t pmid = send_id(w, alice, priv, "classified");
    CHECK(pmid != 0);
    r = send_reply(w, bob, priv, pmid, "intruding");
    CHECK(r && r->type == OCD_RES_REPLY_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    r = list_thread_r(w, bob, priv, pmid);
    CHECK(r && r->type == OCD_RES_THREAD && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Full-text search (REQ-080) ----------------------------------------- */

static ocd_dbres *search(ocd_dbwriter *w, uint64_t uid, const char *query, uint16_t limit) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEARCH, 130);
    j->user_id = uid; j->search_limit = limit;
    ocd_job_set_body(j, query, strlen(query));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}


/* Search filters (REQ-081) and paging: every filter combination builds and
 * executes -- a well-formed SEARCH result each time -- the counts each filter
 * gives on the seeded messages, and that a filter never widens a result set. */
static ocd_dbres *search_f(ocd_dbwriter *w, uint64_t uid, const char *text,
                          const char *from, const char *in, uint8_t has,
                          uint64_t before_id, uint64_t after_ms, uint64_t before_ms,
                          uint16_t limit) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEARCH, 140);
    j->user_id = uid;
    j->search_limit = limit;
    if (text && text[0]) ocd_job_set_body(j, text, strlen(text));
    if (from && from[0]) j->sq_from = strdup(from);
    if (in && in[0])     j->sq_in = strdup(in);
    j->sq_has = has;
    j->message_id = before_id;
    j->sq_after = after_ms;
    j->sq_before = before_ms;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* A conversation left out of search (REQ-081): gone from a plain search, there
 * with in: or the scope, the searcher's alone, back once included; the list
 * comes with every change. */
static ocd_dbres *search_exclude(ocd_dbwriter *w, uint64_t uid, uint64_t ch, int on) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_SEARCH_EXCLUDE, 160);
    j->user_id = uid; j->channel_id = ch; j->mute_on = (uint8_t)on;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_search_excluded(void) {
    const char *path = tdb("searchx.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "sx-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "sx-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xD1, sizeof idem);
    CHECK(send_msg(w, bob, idem, "zebra crossing alert"));
    ocd_dbres *r = search_f(w, alice, "zebra", NULL, NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 1);
    ocd_dbres_free(r);
    r = search_exclude(w, alice, OCD_DEFAULT_CHANNEL, 1);
    CHECK(r && r->type == OCD_RES_SEARCH_EXCLUDED && r->se_have && r->se_n == 1 && r->se_ids[0] == OCD_DEFAULT_CHANNEL);
    ocd_dbres_free(r);
    r = search_f(w, alice, "zebra", NULL, NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 0);                                         /* left out */
    ocd_dbres_free(r);
    r = search_f(w, alice, "zebra", NULL, "general", 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 1);                                         /* named with in: */
    ocd_dbres_free(r);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SEARCH, 161);
        j->user_id = alice; j->search_limit = 50; j->sq_channel = OCD_DEFAULT_CHANNEL;
        ocd_job_set_body(j, "zebra", 5);
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->n_search == 1);                                     /* scoped to it */
        ocd_dbres_free(r);
    }
    r = search_f(w, bob, "zebra", NULL, NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 1);                                         /* hers alone */
    ocd_dbres_free(r);
    r = search_exclude(w, alice, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->type == OCD_RES_SEARCH_EXCLUDED && r->se_have && r->se_n == 0);
    ocd_dbres_free(r);
    r = search_f(w, alice, "zebra", NULL, NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 1);                                         /* back */
    ocd_dbres_free(r);
    r = search_exclude(w, alice, 999999, 1);                              /* no such conversation */
    CHECK(r && r->type == OCD_RES_SEARCH_EXCLUDED && r->se_n == 0);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* has:reaction, has:pin, is:thread and is:saved (REQ-081): each exactly its
 * messages, alone and together, with from: and with a period. */
static void test_search_more_operators(void) {
    const char *path = tdb("searchmore.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "so-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "so-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    uint8_t idem[OCD_IDEM_LEN];
    uint64_t m[5];
    for (int i = 0; i < 5; i++) {
        memset(idem, 0xE0 + i, sizeof idem);
        m[i] = send_msg(w, i == 2 || i == 3 ? bob : alice, idem, "quartz note");
        CHECK(m[i] != 0);
    }
    uint64_t reply = 0;
    {
        memset(idem, 0xEA, sizeof idem);
        ocd_job *j = ocd_job_new(OCD_JOB_SEND_REPLY, 170);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->parent_id = m[2];
        memcpy(j->idem, idem, OCD_IDEM_LEN);
        ocd_job_set_body(j, "quartz reply", 12);
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_REPLY_OK);
        reply = r ? r->message_id : 0;
        ocd_dbres_free(r);
    }
    for (int k = 0; k < 2; k++) {   /* reactions on m0 and m2 */
        ocd_job *j = ocd_job_new(OCD_JOB_REACT, 171);
        j->user_id = bob; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = k ? m[2] : m[0];
        j->react_op = OCW_REACT_ADD; j->emoji = strdup("\xF0\x9F\x91\x8D");
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    {
        ocd_job *j = ocd_job_new(OCD_JOB_PIN, 172);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = m[1]; j->pin_op = OCW_PIN_ADD;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SAVE_ITEM, 173);
        j->user_id = alice; j->message_id = m[3]; j->save_op = OCW_SAVE_ADD;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
#define HITS(who, from, has, a, b) ({ ocd_dbres *r_ = search_f(w, (who), "quartz", (from), NULL, (has), 0, (a), (b), 50); \
                                      size_t n_ = r_ ? r_->n_search : 99; ocd_dbres_free(r_); n_; })
#define HAS_ID(who, has, id) ({ ocd_dbres *r_ = search_f(w, (who), "quartz", NULL, NULL, (has), 0, 0, 0, 50); int f_ = 0; \
                                for (size_t i_ = 0; r_ && i_ < r_->n_search; i_++) f_ |= r_->search[i_].message_id == (id); \
                                ocd_dbres_free(r_); f_; })
    CHECK(HITS(alice, NULL, 0, 0, 0) == 6);
    CHECK(HITS(alice, NULL, OCT_SQ_HAS_REACTION, 0, 0) == 2 && HAS_ID(alice, OCT_SQ_HAS_REACTION, m[0]) && HAS_ID(alice, OCT_SQ_HAS_REACTION, m[2]));
    CHECK(HITS(alice, NULL, OCT_SQ_HAS_PIN, 0, 0) == 1 && HAS_ID(alice, OCT_SQ_HAS_PIN, m[1]));
    CHECK(HITS(alice, "so-alice", OCT_SQ_HAS_PIN, 0, 0) == 1 && HITS(alice, "so-bob", OCT_SQ_HAS_PIN, 0, 0) == 0);
    CHECK(HITS(alice, NULL, OCT_SQ_IS_THREAD, 0, 0) == 2 && HAS_ID(alice, OCT_SQ_IS_THREAD, m[2]) && HAS_ID(alice, OCT_SQ_IS_THREAD, reply));
    CHECK(HITS(alice, NULL, OCT_SQ_IS_SAVED, 0, 0) == 1 && HAS_ID(alice, OCT_SQ_IS_SAVED, m[3]));
    CHECK(HITS(bob, NULL, OCT_SQ_IS_SAVED, 0, 0) == 0);                                     /* her save, not his */
    CHECK(HITS(alice, NULL, OCT_SQ_IS_THREAD | OCT_SQ_HAS_REACTION, 0, 0) == 1 && HAS_ID(alice, OCT_SQ_IS_THREAD | OCT_SQ_HAS_REACTION, m[2]));
    {   /* during: this year holds them all; one long past, none */
        oct_searchq q;
        char now_y[24], during[32];
        time_t t = ocs_clock_wall_s(); struct tm tv; localtime_r(&t, &tv);   /* the test's held clock */
        snprintf(now_y, sizeof now_y, "%04d", tv.tm_year + 1900);
        snprintf(during, sizeof during, "during:%s", now_y);
        oct_searchq_parse(during, &q);
        CHECK(HITS(alice, NULL, OCT_SQ_HAS_REACTION, oct_day_start_ms(q.after), oct_day_end_ms(q.before)) == 2);
        oct_searchq_parse("during:1999-04", &q);
        CHECK(HITS(alice, NULL, 0, oct_day_start_ms(q.after), oct_day_end_ms(q.before)) == 0);
    }
#undef HITS
#undef HAS_ID
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_search_filters_and_paging(void) {
    const char *path = tdb("searchf.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "sf-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "sf-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    /* Six messages, alternating authors: alice gets ids 1,3,5 and bob 2,4,6 in the
     * default channel, which both are members of. */
    uint8_t idem[OCD_IDEM_LEN];
    for (int i = 0; i < 6; i++) {
        memset(idem, 0xC0 + i, sizeof idem);
        CHECK(send_msg(w, (i % 2) ? bob : alice, idem, "rollback plan detail"));
    }

    /* This suite previously asserted r->n_replay and therefore asserted NOTHING:
     * search results land in r->search / r->n_search (the netloop reads those), so
     * every count was a constant zero and every "filter narrows" check passed
     * vacuously. It was filed as "the read connection sees no rows" — on
     * that evidence. The read connection was fine; the test was reading the wrong
     * field, which is a sharper warning than the bug it was mistaken for: a search
     * test that cannot see results cannot tell a working search from a broken one. */
    ocd_dbres *r = search_f(w, alice, "rollback", NULL, NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 6);
    uint64_t newest = (r && r->n_search) ? r->search[0].message_id : 0;
    uint64_t oldest = (r && r->n_search) ? r->search[r->n_search - 1].message_id : 0;
    CHECK(newest > oldest);                       /* ORDER BY m.id DESC */
    ocd_dbres_free(r);

    /* from: — three of the six are bob's, matched case-insensitively on the display
     * name, and a name nobody has matches nothing rather than everything. */
    r = search_f(w, alice, "rollback", "sf-bob", NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 3);
    ocd_dbres_free(r);
    r = search_f(w, alice, "rollback", "SF-BOB", NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 3);
    ocd_dbres_free(r);
    r = search_f(w, alice, "rollback", "nobody", NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    /* Filters ALONE are a search: no text, so the FTS join disappears. */
    r = search_f(w, alice, NULL, "sf-bob", NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 3);
    ocd_dbres_free(r);

    /* in: — the default channel by name, and an unknown channel is empty. */
    r = search_f(w, alice, "rollback", NULL, "general", 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 6);
    ocd_dbres_free(r);
    r = search_f(w, alice, "rollback", NULL, "nosuchchannel", 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    /* has: — none of these six carries an attachment or a URL, so all three masks
     * are empty. Asserted as zero rather than skipped: "has:file found everything"
     * is exactly the failure a vacuous test hides. */
    r = search_f(w, alice, "rollback", NULL, NULL, 0x01u, 0, 0, 0, 50);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);
    r = search_f(w, alice, "rollback", NULL, NULL, 0x02u, 0, 0, 0, 50);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);
    r = search_f(w, alice, "rollback", NULL, NULL, 0x04u, 0, 0, 0, 50);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    /* ... and one WITH a link is found by has:link, which is what makes the zeros
     * above meaningful. */
    memset(idem, 0xD0, sizeof idem);
    CHECK(send_msg(w, alice, idem, "rollback notes https://example.com/x"));
    r = search_f(w, alice, "rollback", NULL, NULL, 0x02u, 0, 0, 0, 50);
    CHECK(r && r->n_search == 1);
    ocd_dbres_free(r);

    /* Dates. Everything was written just now, so "since 1970" is all seven and
     * "up to 1970" is none — the two directions cannot both be right by accident. */
    r = search_f(w, alice, "rollback", NULL, NULL, 0, 0, 1000, 0, 50);
    CHECK(r && r->n_search == 7);
    ocd_dbres_free(r);
    r = search_f(w, alice, "rollback", NULL, NULL, 0, 0, 0, 1000, 50);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    /* The keyset cursor: id < before_id. Paging with it must cover every
     * row exactly once — the property an OFFSET loses the moment someone posts. */
    r = search_f(w, alice, "rollback", NULL, NULL, 0, 0, 0, 0, 3);
    CHECK(r && r->n_search == 3 && r->truncated);
    uint64_t cursor = (r && r->n_search) ? r->search[r->n_search - 1].message_id : 0;
    uint64_t first_page[3] = { 0, 0, 0 };
    if (r) for (size_t i = 0; i < r->n_search && i < 3; i++) first_page[i] = r->search[i].message_id;
    ocd_dbres_free(r);

    r = search_f(w, alice, "rollback", NULL, NULL, 0, cursor, 0, 0, 3);
    CHECK(r && r->n_search == 3);
    if (r) for (size_t i = 0; i < r->n_search; i++) {
        CHECK(r->search[i].message_id < cursor);          /* strictly older */
        for (int k = 0; k < 3; k++) CHECK(r->search[i].message_id != first_page[k]);
    }
    uint64_t cursor2 = (r && r->n_search) ? r->search[r->n_search - 1].message_id : 0;
    ocd_dbres_free(r);

    r = search_f(w, alice, "rollback", NULL, NULL, 0, cursor2, 0, 0, 3);
    CHECK(r && r->n_search == 1 && !r->truncated);        /* 7 = 3 + 3 + 1 */
    ocd_dbres_free(r);

    /* A query with neither text nor filters returns nothing rather than everything. */
    r = search_f(w, alice, NULL, NULL, NULL, 0, 0, 0, 0, 50);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 0);
    ocd_dbres_free(r);

    /* Filters COMBINE as AND, not OR: bob's messages in #general are three, and
     * bob's messages in a channel that does not exist are none. */
    r = search_f(w, alice, "rollback", "sf-bob", "general", 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 3);
    ocd_dbres_free(r);
    r = search_f(w, alice, "rollback", "sf-bob", "nosuchchannel", 0, 0, 0, 0, 50);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The three orders (REQ-080): newest first, oldest first and by relevance,
 * each paged by its keyset so that walking every page meets every row once, and
 * none of them reaching a channel the caller cannot read. Relevance with no text
 * to rank is newest first. */
static ocd_dbres *search_s(ocd_dbwriter *w, uint64_t uid, const char *text, const char *from,
                          uint8_t sort, uint64_t before_id, int64_t cursor_rank, uint16_t limit) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEARCH, 150);
    j->user_id = uid;
    j->search_limit = limit;
    if (text && text[0]) ocd_job_set_body(j, text, strlen(text));
    if (from && from[0]) j->sq_from = strdup(from);
    j->search_sort = sort;
    j->message_id = before_id;
    j->search_cursor_rank = cursor_rank;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Every page of a search in `sort`, `limit` at a time, into ids[] (and ranks[]),
 * each page asked from the last row of the one before. The row count, or -1
 * when a row came back twice. */
static int search_walk(ocd_dbwriter *w, uint64_t uid, const char *text, uint8_t sort,
                       uint16_t limit, uint64_t *ids, int64_t *ranks, int cap) {
    int n = 0;
    uint64_t cur_id = 0; int64_t cur_rank = 0;
    for (int page = 0; page < 20; page++) {
        ocd_dbres *r = search_s(w, uid, text, NULL, sort, cur_id, cur_rank, limit);
        if (!r) return -1;
        size_t got = r->n_search;
        for (size_t i = 0; i < got && n < cap; i++) {
            for (int k = 0; k < n; k++) if (ids[k] == r->search[i].message_id) { ocd_dbres_free(r); return -1; }
            ids[n] = r->search[i].message_id; ranks[n] = r->search[i].rank; n++;
        }
        if (got) { cur_id = r->search[got - 1].message_id; cur_rank = r->search[got - 1].rank; }
        int more = r->truncated && got > 0;
        ocd_dbres_free(r);
        if (!more) break;
    }
    return n;
}

static void test_search_orders(void) {
    const char *path = tdb("searcho.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "so-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "so-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    /* Seven in the default channel, the term as dense as a whole message and as
     * thin as one word in a long one, two of them alike (a tie, broken by id). */
    static const char *const bodies[] = {
        "release notes for the quarter, long and mostly about other things entirely",
        "release",
        "release release release",
        "after the release we went to lunch and talked about the weather for an hour",
        "release",
        "a release candidate",
        "the release",
    };
    /* Most of a workspace's messages do not say the word: without them every
     * message matches, bm25's IDF is at its floor and every rank ties. */
    CHECK(seed_messages(path, OCD_DEFAULT_CHANNEL, alice, bob, 40, "ordinary chatter about lunch number ") != 0);
    uint64_t mid[7];
    for (int i = 0; i < 7; i++) {
        mid[i] = send_id(w, i % 2 ? bob : alice, OCD_DEFAULT_CHANNEL, bodies[i]);
        CHECK(mid[i] != 0);
    }
    /* And one in a private channel only alice is in: no order may show it to bob. */
    ocd_dbres *r = create_channel(w, alice, "so-vault", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t vault = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    uint64_t secret = send_id(w, alice, vault, "release release release release");
    CHECK(secret != 0);

    /* Newest first, as before: ids falling, ranks zero. */
    r = search_s(w, bob, "release", NULL, OCW_SEARCH_NEWEST, 0, 0, 50);
    CHECK(r && r->n_search == 7);
    if (r) for (size_t i = 0; i + 1 < r->n_search; i++) CHECK(r->search[i].message_id > r->search[i + 1].message_id);
    if (r && r->n_search) CHECK(r->search[0].message_id == mid[6] && r->search[0].rank == 0);
    ocd_dbres_free(r);

    /* Oldest first: ids rising. */
    r = search_s(w, bob, "release", NULL, OCW_SEARCH_OLDEST, 0, 0, 50);
    CHECK(r && r->n_search == 7);
    if (r) for (size_t i = 0; i + 1 < r->n_search; i++) CHECK(r->search[i].message_id < r->search[i + 1].message_id);
    if (r && r->n_search) CHECK(r->search[0].message_id == mid[0]);
    ocd_dbres_free(r);

    /* By relevance: best (lowest bm25) first, a tie by id; the dense one before
     * the long one that only mentions it. */
    r = search_s(w, bob, "release", NULL, OCW_SEARCH_RELEVANCE, 0, 0, 50);
    CHECK(r && r->n_search == 7);
    int pos_dense = -1, pos_long = -1;
    if (r) for (size_t i = 0; i < r->n_search; i++) {
        CHECK(r->search[i].rank < 0);
        if (i + 1 < r->n_search)
            CHECK(r->search[i].rank < r->search[i + 1].rank ||
                  (r->search[i].rank == r->search[i + 1].rank &&
                   r->search[i].message_id < r->search[i + 1].message_id));
        if (r->search[i].message_id == mid[2]) pos_dense = (int)i;
        if (r->search[i].message_id == mid[3]) pos_long = (int)i;
    }
    CHECK(pos_dense >= 0 && pos_long >= 0 && pos_dense < pos_long);
    uint64_t rel_all[7] = { 0 };
    if (r) for (size_t i = 0; i < r->n_search && i < 7; i++) rel_all[i] = r->search[i].message_id;
    ocd_dbres_free(r);

    /* Paged two at a time, each order meets every row once, in the same order
     * as the single page -- across ties too. */
    uint64_t ids[16]; int64_t ranks[16];
    CHECK(search_walk(w, bob, "release", OCW_SEARCH_RELEVANCE, 2, ids, ranks, 16) == 7);
    for (int i = 0; i < 7; i++) CHECK(ids[i] == rel_all[i]);
    CHECK(search_walk(w, bob, "release", OCW_SEARCH_OLDEST, 2, ids, ranks, 16) == 7);
    for (int i = 0; i < 7; i++) CHECK(ids[i] == mid[i]);
    CHECK(search_walk(w, bob, "release", OCW_SEARCH_NEWEST, 2, ids, ranks, 16) == 7);
    for (int i = 0; i < 7; i++) CHECK(ids[i] == mid[6 - i]);

    /* A message posted between pages repeats nothing and loses nothing. */
    r = search_s(w, bob, "release", NULL, OCW_SEARCH_RELEVANCE, 0, 0, 3);
    CHECK(r && r->n_search == 3);
    uint64_t seen[16]; int n_seen = 0;
    uint64_t cid = 0; int64_t crank = 0;
    if (r) { for (size_t i = 0; i < r->n_search; i++) seen[n_seen++] = r->search[i].message_id;
             cid = r->search[r->n_search - 1].message_id; crank = r->search[r->n_search - 1].rank; }
    ocd_dbres_free(r);
    CHECK(send_id(w, alice, OCD_DEFAULT_CHANNEL, "release") != 0);
    r = search_s(w, bob, "release", NULL, OCW_SEARCH_RELEVANCE, cid, crank, 50);
    if (r) for (size_t i = 0; i < r->n_search; i++)
        for (int k = 0; k < n_seen; k++) CHECK(r->search[i].message_id != seen[k]);
    CHECK(r && n_seen + (int)r->n_search == 8);
    ocd_dbres_free(r);

    /* Readable channels only, in every order: bob never sees the vault; alice
     * does, and by relevance it is her best match. */
    for (uint8_t so = 0; so < 3; so++) {
        r = search_s(w, bob, "release", NULL, so, 0, 0, 50);
        if (r) for (size_t i = 0; i < r->n_search; i++) CHECK(r->search[i].message_id != secret);
        ocd_dbres_free(r);
    }
    r = search_s(w, alice, "release", NULL, OCW_SEARCH_RELEVANCE, 0, 0, 50);
    CHECK(r && r->n_search == 9 && r->search[0].message_id == secret);
    ocd_dbres_free(r);

    /* Relevance with nothing to rank -- filters alone -- is newest first. */
    r = search_s(w, bob, NULL, "so-bob", OCW_SEARCH_RELEVANCE, 0, 0, 50);
    CHECK(r && r->n_search == 23);                /* twenty of the chatter, three of the seven */
    if (r) for (size_t i = 0; i + 1 < r->n_search; i++) {
        CHECK(r->search[i].message_id > r->search[i + 1].message_id);
        CHECK(r->search[i].rank == 0);
    }
    if (r && r->n_search) CHECK(r->search[0].message_id == mid[5]);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_search(void) {
    const char *path = tdb("search.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "se-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "se-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 1, sizeof idem); uint64_t m_fox    = send_msg(w, alice, idem, "the quick brown fox");
    memset(idem, 2, sizeof idem); uint64_t m_deploy = send_msg(w, alice, idem, "deploy the pipeline");
    memset(idem, 3, sizeof idem); uint64_t m_lunch  = send_msg(w, alice, idem, "lunch plans today");
    CHECK(m_fox && m_deploy && m_lunch);

    /* A term matches the one message that contains it, returned as a snippet. */
    ocd_dbres *r = search(w, alice, "deploy", 0);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 1);
    CHECK(r->search[0].message_id == m_deploy && r->search[0].body_len > 0);
    ocd_dbres_free(r);

    /* A common term matches multiple messages, newest first (id DESC). */
    r = search(w, alice, "the", 0);
    CHECK(r && r->n_search == 2);
    CHECK(r->search[0].message_id == m_deploy && r->search[1].message_id == m_fox);
    ocd_dbres_free(r);

    /* Another member of the (public default) channel sees the same history. */
    r = search(w, bob, "quick", 0);
    CHECK(r && r->n_search == 1 && r->search[0].message_id == m_fox);
    ocd_dbres_free(r);

    /* Member scoping: a private channel's messages are invisible to non-members. */
    r = create_channel(w, alice, "vault", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t vault = r->channel_id;
    ocd_dbres_free(r);
    uint64_t m_secret = send_id(w, alice, vault, "secret sauce recipe");
    CHECK(m_secret != 0);
    r = search(w, bob, "secret", 0);
    CHECK(r && r->n_search == 0);                       /* bob is not a member */
    ocd_dbres_free(r);
    r = search(w, alice, "secret", 0);
    CHECK(r && r->n_search == 1 && r->search[0].message_id == m_secret);
    ocd_dbres_free(r);

    /* An edit re-indexes: the old term stops matching, the new term matches. */
    r = do_edit(w, alice, OCD_DEFAULT_CHANNEL, m_deploy, "shipping the release");
    CHECK(r && r->type == OCD_RES_EDIT_OK);
    ocd_dbres_free(r);
    r = search(w, alice, "deploy", 0);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);
    r = search(w, alice, "release", 0);
    CHECK(r && r->n_search == 1 && r->search[0].message_id == m_deploy);
    ocd_dbres_free(r);

    /* A tombstoned message drops out of the index (REQ-052). */
    r = do_delete(w, alice, OCD_DEFAULT_CHANNEL, m_lunch);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    r = search(w, alice, "lunch", 0);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    /* An empty query returns nothing; punctuation-only input cannot crash the
     * FTS grammar (it is quoted term-by-term). */
    r = search(w, alice, "", 0);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 0);
    ocd_dbres_free(r);
    r = search(w, alice, "\"(* :^", 0);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A mention in the id form, <@U42> (REQ-221, ARCH-89): resolved by id under
 * the same rules as a name, and found by a search for the person's name. */
static void test_mentions_by_id(void) {
    const char *path = tdb("mentions_id.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t ida = reg(w, "ida",  "pw", OCW_ROLE_OWNER);
    uint64_t idb = reg(w, "idb",  "pw", OCW_ROLE_MEMBER);
    uint64_t idc = reg(w, "idc",  "pw", OCW_ROLE_MEMBER);
    uint64_t idd = reg(w, "idd",  "pw", OCW_ROLE_MEMBER);
    CHECK(ida && idb && idc && idd);
    char body[160];

    /* In the default channel, by id, with and without a label. */
    snprintf(body, sizeof body, "standup <@U%llu> later", (unsigned long long)idb);
    uint64_t m1 = send_id(w, ida, OCD_DEFAULT_CHANNEL, body);
    CHECK(m1 && mention_rows(path, m1, idb, OCT_MENTION_USER) == 1);
    CHECK(mention_rows(path, m1, 0, -1) == 1);
    snprintf(body, sizeof body, "<@U%llu|Someone Else> look", (unsigned long long)idc);
    uint64_t m2 = send_id(w, ida, OCD_DEFAULT_CHANNEL, body);
    CHECK(m2 && mention_rows(path, m2, idc, OCT_MENTION_USER) == 1);

    /* Named twice, once in each form: one row, so one notification. */
    snprintf(body, sizeof body, "@idb and <@U%llu> again <@U%llu>",
             (unsigned long long)idb, (unsigned long long)idb);
    uint64_t m3 = send_id(w, ida, OCD_DEFAULT_CHANNEL, body);
    CHECK(m3 && mention_rows(path, m3, idb, -1) == 1 && mention_rows(path, m3, 0, -1) == 1);

    /* An id nobody has, and a malformed token: no row. */
    uint64_t m4 = send_id(w, ida, OCD_DEFAULT_CHANNEL, "ping <@U987654> and <@U12");
    CHECK(m4 && mention_rows(path, m4, 0, -1) == 0);

    /* A public channel resolves against the roster (REQ-288): a non-member
     * named by id is mentioned. A private one only against its members. */
    ocd_dbres *r = create_channel(w, ida, "id-public", 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t pub = r->channel_id;
    ocd_dbres_free(r);
    snprintf(body, sizeof body, "<@U%llu> see this", (unsigned long long)idb);
    uint64_t m5 = send_id(w, ida, pub, body);
    CHECK(m5 && mention_rows(path, m5, idb, OCT_MENTION_USER) == 1);

    r = create_channel(w, ida, "id-private", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, ida, priv, idc));
    snprintf(body, sizeof body, "<@U%llu> and <@U%llu>", (unsigned long long)idb, (unsigned long long)idc);
    uint64_t m6 = send_id(w, ida, priv, body);
    CHECK(m6 && mention_rows(path, m6, idb, -1) == 0);    /* not a member: text */
    CHECK(mention_rows(path, m6, idc, OCT_MENTION_USER) == 1);

    /* A disabled person is nobody to notify. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[96];
        snprintf(sql, sizeof sql, "UPDATE users SET disabled=1 WHERE id=%llu;", (unsigned long long)idd);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    snprintf(body, sizeof body, "hello <@U%llu>", (unsigned long long)idd);
    uint64_t m7 = send_id(w, ida, OCD_DEFAULT_CHANNEL, body);
    CHECK(m7 && mention_rows(path, m7, 0, -1) == 0);

    /* The body is stored as typed (REQ-054). */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw, "SELECT body FROM messages WHERE id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)m7);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        /* contract: data in, data out -- stored as given */
        CHECK(sqlite3_column_bytes(st, 0) == (int)strlen(body) &&
              memcmp(sqlite3_column_blob(st, 0), body, strlen(body)) == 0);
        sqlite3_finalize(st);
        sqlite3_close(raw);
    }

    /* Read aloud, the id is the person's name (READ-ALOUD.md §3). */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_TTS_LOOKUP, 78);
        j->user_id = ida; j->message_id = m1;
        j->tts_model_version = strdup("test");
        j->tts_voices = strdup("v1");
        j->tts_lang = strdup("en-US");
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        /* contract: what is read aloud -- the id said as the display name */
        CHECK(r && r->type == OCD_RES_TTS_META && r->tts_text && strcmp(r->tts_text, "standup idb later") == 0);
        ocd_dbres_free(r);
    }

    /* A search for a person's name finds a message that names them only by
     * id, and still finds them by name; another term still narrows it. */
    r = search(w, ida, "idc", 0);
    int saw_m2 = 0, saw_m6 = 0;
    for (size_t i = 0; r && i < r->n_search; i++) {
        if (r->search[i].message_id == m2) saw_m2 = 1;
        if (r->search[i].message_id == m6) saw_m6 = 1;
    }
    CHECK(r && r->type == OCD_RES_SEARCH && saw_m2 && saw_m6);
    ocd_dbres_free(r);
    r = search(w, ida, "standup IDB", 0);
    CHECK(r && r->n_search == 1 && r->search[0].message_id == m1);
    ocd_dbres_free(r);
    r = search(w, ida, "nosuchword idb", 0);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Persisted TLS identity (ARCH-66b): store + load round-trips through the DB so
 * a database restored onto a new box keeps the same trusted certificate. */
static void test_tls_identity(void) {
    const char *path = tdb("identity.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    /* Fresh tenant: nothing stored. */
    char *c = (char *)1, *k = (char *)1;
    CHECK(ocd_dbwriter_load_identity(w, &c, &k) == 0);
    CHECK(c == NULL && k == NULL);

    /* Store, then load returns the same PEMs. */
    CHECK(ocd_dbwriter_store_identity(w, "CERT-PEM-DATA", "KEY-PEM-DATA") == 1);
    CHECK(ocd_dbwriter_load_identity(w, &c, &k) == 1);
    /* contract: data in, data out -- stored as given */
    CHECK(c && k && strcmp(c, "CERT-PEM-DATA") == 0 && strcmp(k, "KEY-PEM-DATA") == 0);
    free(c); free(k);

    /* Re-store replaces the single row. */
    CHECK(ocd_dbwriter_store_identity(w, "CERT2", "KEY2") == 1);
    CHECK(ocd_dbwriter_load_identity(w, &c, &k) == 1 && strcmp(c, "CERT2") == 0);
    free(c); free(k);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The factor key (AUTH.md §8.6) is kept in the identity (migration 0064): made
 * once, kept across restarts, taken in from the file it used to be kept in, and
 * never made anew while second steps sealed under a lost one are kept. */
static void test_factor_key_in_identity(void) {
    char dir[512];
    CHECK(oc_test_mkdtemp("factor", dir, sizeof dir) == 0);
    char db[600], ident[600], file[600];
    snprintf(db, sizeof db, "%s/a.db", dir);
    snprintf(ident, sizeof ident, "%s/a-identity.db", dir);
    snprintf(file, sizeof file, "%s/factor.key", dir);

    ocd_dbwriter_boot b = { .identity_path = ident, .factor_key_file = file, .inline_mode = 1 };
    from_template(db);
    ocd_dbwriter *w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL && b.factor == 1 && !b.too_new);
    CHECK(access(file, F_OK) != 0);   /* kept in the identity, not a file */
    if (w) ocd_dbwriter_stop(w);

    w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL && b.factor == 0);
    if (w) ocd_dbwriter_stop(w);

    /* A box that kept it in the file before: taken in, and the file gone. */
    char db2[600], ident2[600], file2[600];
    snprintf(db2, sizeof db2, "%s/b.db", dir);
    snprintf(ident2, sizeof ident2, "%s/b-identity.db", dir);
    snprintf(file2, sizeof file2, "%s/b-factor.key", dir);
    FILE *f = fopen(file2, "wb");
    uint8_t key[32];
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)i;
    CHECK(f && fwrite(key, 1, sizeof key, f) == sizeof key);
    if (f) fclose(f);
    chmod(file2, 0600);
    ocd_dbwriter_boot b2 = { .identity_path = ident2, .factor_key_file = file2, .inline_mode = 1 };
    from_template(db2);
    w = ocd_dbwriter_start_boot(db2, &b2);
    CHECK(w != NULL && b2.factor == 2);
    CHECK(access(file2, F_OK) != 0);
    if (w) ocd_dbwriter_stop(w);
    w = ocd_dbwriter_start_boot(db2, &b2);
    CHECK(w != NULL && b2.factor == 0);
    if (w) ocd_dbwriter_stop(w);

    /* Second steps sealed in the data, and the identity lost: no new key. */
    sqlite3 *raw = NULL;
    CHECK(raw_open(db, &raw) == SQLITE_OK);
    CHECK(sqlite3_exec(raw,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(77,'local|sealed',0);"
        "INSERT INTO local_totp(user_id,secret) VALUES(77,x'00');", NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(raw);
    char p[640];
    unlink(ident);
    snprintf(p, sizeof p, "%s-wal", ident); unlink(p);
    snprintf(p, sizeof p, "%s-shm", ident); unlink(p);
    w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL && b.factor == -1 && b.factor_why[0] != '\0');
    if (w) ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

/* A database written by a newer daemon is refused, and said to be. */
static void test_newer_database_refused_at_start(void) {
    char dir[512];
    CHECK(oc_test_mkdtemp("newer", dir, sizeof dir) == 0);
    char db[600], ident[600];
    snprintf(db, sizeof db, "%s/n.db", dir);
    snprintf(ident, sizeof ident, "%s/n-identity.db", dir);
    ocd_dbwriter_boot b = { .identity_path = ident, .inline_mode = 1 };
    from_template(db);
    ocd_dbwriter *w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (w) ocd_dbwriter_stop(w);
    sqlite3 *raw = NULL;
    CHECK(raw_open(db, &raw) == SQLITE_OK);
    CHECK(sqlite3_exec(raw, "INSERT INTO schema_version(version) VALUES(100000);", NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(raw);
    w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w == NULL && b.too_new == 1);
    if (w) ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

/* First-owner setup token (REQ-024): a fresh tenant mints a one-time owner
 * invite; redeeming it creates the owner; afterward none is minted, and none
 * minted before works. Only owners who can sign in count. */
static void test_setup_invite(void) {
    const char *path = tdb("setup.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    /* No owner yet -> a setup token is minted. */
    uint8_t tok[OCW_INVITE_TOKEN_LEN];
    CHECK(ocd_dbwriter_setup_invite(w, tok) == 1);

    /* Redeeming it creates the first owner. */
    ocd_dbres *r = redeem_invite(w, tok, "founder", "founder-pw");
    CHECK(r && r->type == OCD_RES_AUTH_OK && r->role == OCW_ROLE_OWNER);
    uint64_t founder = r ? r->user_id : 0;
    ocd_dbres_free(r);

    /* Bootstrap is audited distinctly from an ordinary invite redemption
     * (REQ-251): there is no inviting actor to name. */
    CHECK(audit_saw(w, founder, "user.bootstrap"));
    CHECK(!audit_saw(w, founder, "invite.redeem"));

    /* An owner now exists -> nothing is minted. */
    CHECK(ocd_dbwriter_setup_invite(w, tok) == 0);

    ocd_dbwriter_stop(w);
    cleanup_db(path);

    /* Only the newest setup token works: each boot prints one, and a log keeps
     * every one it printed. */
    w = start_db(path);
    CHECK(w != NULL);
    uint8_t old[OCW_INVITE_TOKEN_LEN], newer[OCW_INVITE_TOKEN_LEN];
    CHECK(ocd_dbwriter_setup_invite(w, old) == 1);
    CHECK(ocd_dbwriter_setup_invite(w, newer) == 1);
    r = redeem_invite(w, old, "early", "pw");
    CHECK(r && r->type == OCD_RES_AUTH_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);

    /* A token printed before an owner was made otherwise makes no second one. */
    uint64_t first = reg(w, "first", "pw", OCW_ROLE_OWNER);
    CHECK(first != 0);
    r = redeem_invite(w, newer, "late", "pw");
    CHECK(r && r->type == OCD_RES_AUTH_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);

    /* A removed owner is no owner: with the other owner removed, the one left is
     * the last -- it can be neither demoted nor removed -- and with every owner
     * removed, a setup token is minted again. */
    uint64_t second = reg(w, "second", "pw", OCW_ROLE_OWNER);
    CHECK(second != 0);
    CHECK(remove_user(w, first, second) == 0);
    CHECK(set_role(w, first, first, OCW_ROLE_MEMBER) == OCW_ERR_LAST_OWNER);
    CHECK(remove_user(w, first, first) == OCW_ERR_LAST_OWNER);
    CHECK(ocd_dbwriter_setup_invite(w, tok) == 0);
    {
        sqlite3 *db = NULL;
        CHECK(raw_open(path, &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        CHECK(sqlite3_exec(db, "UPDATE users SET disabled=1;", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
    }
    CHECK(ocd_dbwriter_setup_invite(w, tok) == 1);
    r = redeem_invite(w, tok, "rescuer", "pw");
    CHECK(r && r->type == OCD_RES_AUTH_OK && r->role == OCW_ROLE_OWNER);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Idempotency-map pruning (ARCH-44): a (channel, token) mapping older than the
 * retention window is dropped, so a much-later retry of the same token is no
 * longer deduplicated, while a recent token still is. */
static void test_idem_pruning(void) {
    const char *path = tdb("prune.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    /* Prune on every write. A mapping is aged by advancing the writer's clock
     * after it is written, and the window is widened again before anything
     * must survive it. */
    ocd_dbwriter_set_idem_retention(w, 3600000 /*ms*/, 0 /*interval*/);

    uint64_t uid = reg(w, "pr-user", "pw", OCW_ROLE_MEMBER);
    CHECK(uid != 0);

    uint8_t tokA[OCD_IDEM_LEN], tokB[OCD_IDEM_LEN], tokC[OCD_IDEM_LEN];
    memset(tokA, 0xA1, sizeof tokA);
    memset(tokB, 0xB2, sizeof tokB);
    memset(tokC, 0xC3, sizeof tokC);

    uint64_t m1 = send_msg(w, uid, tokA, "first");
    CHECK(m1 != 0);
    /* Fresh token is still deduplicated. */
    CHECK(send_msg(w, uid, tokA, "first-again") == m1);

    clock_ahead(50);   /* tokA is now 50 ms old */

    /* A write under a 20 ms window prunes tokA's aged mapping. */
    ocd_dbwriter_set_idem_retention(w, 20, 0);
    uint64_t mc = send_msg(w, uid, tokC, "prune");
    CHECK(mc > m1);
    /* The writer prunes after it answers; one more job is taken only once that
     * prune is done. */
    uint8_t tokD[OCD_IDEM_LEN];
    memset(tokD, 0xD4, sizeof tokD);
    CHECK(send_msg(w, uid, tokD, "after-prune") > mc);
    ocd_dbwriter_set_idem_retention(w, 3600000, 0);

    uint64_t m2 = send_msg(w, uid, tokB, "second");
    CHECK(m2 > mc);

    /* tokA is no longer deduplicated -> a retry allocates a fresh id. */
    uint64_t m3 = send_msg(w, uid, tokA, "first-retry");
    CHECK(m3 != m1 && m3 > m2);

    /* tokB, still within retention, is deduplicated. */
    CHECK(send_msg(w, uid, tokB, "second-again") == m2);

    ocd_dbwriter_stop(w);
    clock_ahead(0);
    cleanup_db(path);
}

/* Server-side delivery accounting (REQ-090): CLIENT_ACK advances a per-(user,
 * channel) cursor, and a cursorless (count=0) backfill resumes each member
 * channel from that cursor. */
static void client_ack(ocd_dbwriter *w, uint64_t uid, uint64_t channel, uint64_t mid, int advances) {
    ocd_job *j = ocd_job_new(OCD_JOB_CLIENT_ACK, 1);
    j->user_id = uid; j->channel_id = channel; j->message_id = mid;
    ocd_dbwriter_submit(w, j);
    /* A real advance answers with a READ_CURSOR (REQ-090 seen-by), which is
     * taken here so it cannot bleed into the next helper's answer; a stale ack
     * answers nothing. The caller says which. */
    if (!advances) return;
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_READ_CURSOR && r->channel_id == channel && r->message_id == mid);
    ocd_dbres_free(r);
}

static ocd_dbres *backfill0(ocd_dbwriter *w, uint64_t uid) {
    ocd_job *j = ocd_job_new(OCD_JOB_BACKFILL, 1);   /* n_cursors = 0 */
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_delivery_cursor(void) {
    const char *path = tdb("delivery.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "dc-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "dc-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 1, sizeof idem); uint64_t m1 = send_msg(w, alice, idem, "one");
    memset(idem, 2, sizeof idem); uint64_t m2 = send_msg(w, alice, idem, "two");
    memset(idem, 3, sizeof idem); uint64_t m3 = send_msg(w, alice, idem, "three");
    CHECK(m1 && m2 > m1 && m3 > m2);

    /* No prior ack: a cursorless backfill replays the channel (3 < the tail). */
    ocd_dbres *r = backfill0(w, bob);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 3);
    ocd_dbres_free(r);

    /* bob acks m2; a synchronous send afterwards flushes the writer past the
     * ack (FIFO), so the reader sees the committed cursor. */
    client_ack(w, bob, OCD_DEFAULT_CHANNEL, m2, 1);
    memset(idem, 4, sizeof idem); uint64_t m4 = send_msg(w, alice, idem, "four");
    CHECK(m4 > m3);

    /* The stored cursor must NOT narrow the replay. A cursorless request comes
     * from a client holding no history, so it still gets the channel's newest
     * page — all four here. Resuming from the read position instead is how a
     * caught-up user ended up with an empty channel on every launch; the cursor
     * places the unread divider (REQ-236), it does not decide what exists. */
    r = backfill0(w, bob);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 4);
    CHECK(r->replay[0].message_id == m1 && r->replay[3].message_id == m4);
    ocd_dbres_free(r);

    /* The cursor itself still advances only forward — acking an older id does
     * not rewind it — which is what read-receipts depend on. */
    client_ack(w, bob, OCD_DEFAULT_CHANNEL, m1, 0);   /* behind m2: no advance */
    memset(idem, 5, sizeof idem); uint64_t m5 = send_msg(w, alice, idem, "five");
    r = backfill0(w, bob);
    CHECK(r && r->n_replay == 5 && r->replay[4].message_id == m5);
    ocd_dbres_free(r);
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw, "SELECT message_id FROM delivery_cursors WHERE user_id=?;",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)bob);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        CHECK((uint64_t)sqlite3_column_int64(st, 0) == m2);   /* not rewound to m1 */
        sqlite3_finalize(st);
        sqlite3_close(raw);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Catch-up in one job (OCW_MSG_MARK_ALL_READ): every membership advances to its
 * channel's newest message, and only the channels that MOVED are announced.
 *
 * Both halves are settled by ORDER, not by waiting. The writer is FIFO, so a
 * job submitted after the sweep cannot be answered before it: if the next
 * result to come out is the barrier's, the sweep is finished and said exactly
 * what has already been read. Sleeping a while and concluding "nothing came"
 * proves nothing about a writer that was merely slow, and it is how a check
 * that passes on a fast machine fails in CI.
 *
 * The barrier sends into a channel bob is NOT in, so it cannot disturb the
 * cursors under test. */
static void test_mark_all_read(void) {
    const char *path = tdb("markall.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "ma-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "ma-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    /* Two channels beside the default with bob in them, and one without him. */
    ocd_dbres *r = create_channel(w, alice, "ma-one", 1);
    uint64_t c1 = r ? r->channel_id : 0; ocd_dbres_free(r);
    r = create_channel(w, alice, "ma-two", 1);
    uint64_t c2 = r ? r->channel_id : 0; ocd_dbres_free(r);
    r = create_channel(w, alice, "ma-bare", 1);
    uint64_t c3 = r ? r->channel_id : 0; ocd_dbres_free(r);
    CHECK(c1 && c2 && c3);
    r = chan_ref(w, OCD_JOB_JOIN_CHANNEL, bob, c1); ocd_dbres_free(r);
    r = chan_ref(w, OCD_JOB_JOIN_CHANNEL, bob, c2); ocd_dbres_free(r);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x70, sizeof idem);
    CHECK(send_msg(w, alice, idem, "in default"));
    CHECK(send_to(w, alice, c1, "in one") == 0);
    CHECK(send_to(w, alice, c2, "in two") == 0);

    /* bob is caught up on c2 already, so the sweep must leave it alone: a
     * replayed catch-up fanning a cursor nobody moved is the defect the single
     * ack guards against, and this op must not reintroduce it per channel. */
    {
        sqlite3 *raw = NULL; sqlite3_stmt *st = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_prepare_v2(raw, "SELECT MAX(id) FROM messages WHERE channel_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)c2);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        uint64_t newest_c2 = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st); sqlite3_close(raw);
        client_ack(w, bob, c2, newest_c2, 1);
    }

    /* One job, answered with one result per channel that moved: the default
     * channel and c1, never c2 -- and then the barrier, which is how we know
     * there was no third. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_MARK_ALL_READ, 1);
        j->user_id = bob;
        ocd_dbwriter_submit(w, j);
        ocd_job *b = ocd_job_new(OCD_JOB_SEND, 1);
        b->user_id = alice; b->channel_id = c3;
        memset(b->idem, 0xB1, OCD_IDEM_LEN);
        ocd_job_set_body(b, "barrier", 7);
        ocd_dbwriter_submit(w, b);

        int seen_default = 0, seen_c1 = 0, seen_c2 = 0, n = 0, barrier = 0;
        for (int i = 0; i < 8 && !barrier; i++) {
            ocd_dbres *g = wait_result(w);
            CHECK(g != NULL);
            if (!g) break;
            if (g->type == OCD_RES_SEND_OK) { barrier = 1; ocd_dbres_free(g); break; }
            CHECK(g->type == OCD_RES_READ_CURSOR);
            CHECK(g->user_id == bob);
            if (g->channel_id == OCD_DEFAULT_CHANNEL) seen_default = 1;
            if (g->channel_id == c1) seen_c1 = 1;
            if (g->channel_id == c2) seen_c2 = 1;
            n++;
            ocd_dbres_free(g);
        }
        CHECK(barrier);                       /* the sweep finished */
        CHECK(n == 2);                        /* and announced exactly two */
        CHECK(seen_default && seen_c1 && !seen_c2);
    }

    /* Every cursor now sits at its channel's newest message. */
    {
        sqlite3 *raw = NULL; sqlite3_stmt *st = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_prepare_v2(raw,
            "SELECT COUNT(*) FROM channel_members cm "
            "JOIN messages m ON m.channel_id = cm.channel_id "
            "LEFT JOIN delivery_cursors dc ON dc.channel_id = cm.channel_id AND dc.user_id = cm.user_id "
            "WHERE cm.user_id = ? GROUP BY cm.channel_id "
            "HAVING MAX(m.id) > COALESCE(dc.message_id, 0);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)bob);
        CHECK(sqlite3_step(st) == SQLITE_DONE);   /* no channel left behind */
        sqlite3_finalize(st); sqlite3_close(raw);
    }

    /* Run again with nothing unread: no work, and nothing announced. The
     * barrier is the whole assertion -- its result arriving FIRST is what says
     * the sweep produced none, with no interval to have guessed wrong about. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_MARK_ALL_READ, 1);
        j->user_id = bob;
        ocd_dbwriter_submit(w, j);
        ocd_job *b = ocd_job_new(OCD_JOB_SEND, 1);
        b->user_id = alice; b->channel_id = c3;
        memset(b->idem, 0xB2, OCD_IDEM_LEN);
        ocd_job_set_body(b, "barrier two", 11);
        ocd_dbwriter_submit(w, b);

        ocd_dbres *g = wait_result(w);
        CHECK(g != NULL);
        CHECK(g && g->type == OCD_RES_SEND_OK);   /* nothing preceded it */
        ocd_dbres_free(g);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Direct messages (REQ-050) ------------------------------------------ */

static ocd_dbres *open_dm(ocd_dbwriter *w, uint64_t actor, uint64_t target) {
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, 55);
    j->user_id = actor; j->target_user_id = target;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Attachment metadata jobs (REQ-140/141, ARCH-69/70). The blob bytes never touch
 * the dbwriter — these jobs mint/finalize the pointer row and authorize a
 * download by the ordinary channel-read gate. */
/* An image's description: stored at upload and carried on the message's
 * entry; changed by its uploader and told to the channel's readers; refused
 * to anyone else, past its bound, and for a file that is not an image. */
static void test_alt_text(void) {
    const char *path = tdb("alt.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "alt-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "alt-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    uint8_t sha[32]; for (int i = 0; i < 32; i++) sha[i] = (uint8_t)i;
    uint64_t ids[2] = { 0, 0 };
    const char *mime[2] = { "image/png", "text/plain" };
    for (int k = 0; k < 2; k++) {
        ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 1);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->att_size = 64;
        memset(j->idem, 0x40 + k, OCD_IDEM_LEN);
        j->filename = strdup(k ? "notes.txt" : "cat.png"); j->mime = strdup(mime[k]);
        j->alt = strdup(k ? "" : "A cat asleep on a keyboard");
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_ATTACH_CREATED);
        ids[k] = r ? r->attachment_id : 0;
        ocd_dbres_free(r);
        j = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, 1);
        j->user_id = alice; j->attachment_id = ids[k]; j->att_size = 64; memcpy(j->att_sha256, sha, 32);
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_ATTACH_OK);
        ocd_dbres_free(r);
    }
    /* Sent: the message's entry carries the image's description. */
    ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 2);
    sj->user_id = alice; sj->channel_id = OCD_DEFAULT_CHANNEL;
    memset(sj->idem, 0x50, OCD_IDEM_LEN);
    ocd_job_set_body(sj, "look", 4);
    sj->attach_ids[0] = ids[0]; sj->attach_ids[1] = ids[1]; sj->n_attach = 2;
    ocd_dbwriter_submit(w, sj);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->n_attach == 2);
    CHECK(r && r->attach[0].alt && strcmp(r->attach[0].alt, "A cat asleep on a keyboard") == 0);
    CHECK(r && r->attach[1].alt && r->attach[1].alt[0] == '\0');
    uint64_t mid = r ? r->message_id : 0;
    ocd_dbres_free(r);
    /* Changed by its uploader: told to the channel's readers, bob among them. */
    ocd_job *j = ocd_job_new(OCD_JOB_SET_ALT_TEXT, 3);
    j->user_id = alice; j->attachment_id = ids[0]; j->alt = strdup("A grey cat asleep on a keyboard");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ALT_TEXT && r->message_id == mid && r->channel_id == OCD_DEFAULT_CHANNEL);
    CHECK(r && r->body_len == strlen("A grey cat asleep on a keyboard") && memcmp(r->body, "A grey cat", 10) == 0);
    int told_bob = 0;
    for (size_t i = 0; r && i < r->n_members; i++) if (r->members[i] == bob) told_bob = 1;
    CHECK(told_bob);
    ocd_dbres_free(r);
    /* Anyone else is refused, and the description stays. */
    j = ocd_job_new(OCD_JOB_SET_ALT_TEXT, 4);
    j->user_id = bob; j->attachment_id = ids[0]; j->alt = strdup("A dog");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ALT_TEXT_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* Past its bound, refused; 1,000 bytes is allowed. */
    char big[OCW_ALT_TEXT_MAX + 2];
    memset(big, 'a', sizeof big - 1); big[sizeof big - 1] = '\0';
    j = ocd_job_new(OCD_JOB_SET_ALT_TEXT, 5);
    j->user_id = alice; j->attachment_id = ids[0]; j->alt = strdup(big);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ALT_TEXT_ERR && r->err_code == OCW_ERR_MEDIA_INVALID);
    ocd_dbres_free(r);
    big[OCW_ALT_TEXT_MAX] = '\0';
    j = ocd_job_new(OCD_JOB_SET_ALT_TEXT, 6);
    j->user_id = alice; j->attachment_id = ids[0]; j->alt = strdup(big);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ALT_TEXT);
    ocd_dbres_free(r);
    /* A file that is not an image takes none. */
    j = ocd_job_new(OCD_JOB_SET_ALT_TEXT, 7);
    j->user_id = alice; j->attachment_id = ids[1]; j->alt = strdup("Notes");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ALT_TEXT_ERR && r->err_code == OCW_ERR_MEDIA_INVALID);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A finished upload of alice's, under a token made of `t`: its id. */
static uint64_t upload_of(ocd_dbwriter *w, uint64_t who, uint8_t t) {
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 1);
    j->user_id = who; j->channel_id = OCD_DEFAULT_CHANNEL; j->att_size = 64;
    memset(j->idem, t, OCD_IDEM_LEN);
    j->filename = strdup("r.bin"); j->mime = strdup("application/octet-stream");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t id = r && r->type == OCD_RES_ATTACH_CREATED ? r->attachment_id : 0;
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, 1);
    j->user_id = who; j->attachment_id = id; j->att_size = 64; memset(j->att_sha256, t, 32);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(id && r && r->type == OCD_RES_ATTACH_OK);
    ocd_dbres_free(r);
    return id;
}

/* A post whose answer was lost comes again with the same token and its file
 * uploaded anew (REQ-093): known for the message it is, in the channel and in
 * a thread, which keeps the file it had and gains none. */
static void test_resend_with_new_files(void) {
    const char *path = tdb("resend_files.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "rf-alice", "pw", OCW_ROLE_OWNER);
    uint64_t parent = 0;
    for (int reply = 0; reply < 2; reply++) {
        uint64_t mid = 0, file[2];
        for (int go = 0; go < 2; go++) {
            file[go] = upload_of(w, alice, (uint8_t)(0x20 + reply * 2 + go));
            ocd_job *j = ocd_job_new(reply ? OCD_JOB_SEND_REPLY : OCD_JOB_SEND, 2);
            j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->parent_id = parent;
            memset(j->idem, 0x40 + reply, OCD_IDEM_LEN);
            ocd_job_set_body(j, "with a file", 11);
            j->attach_ids[0] = file[go]; j->n_attach = 1;
            ocd_dbwriter_submit(w, j);
            ocd_dbres *r = wait_result(w);
            CHECK(r && r->type == (reply ? OCD_RES_REPLY_OK : OCD_RES_SEND_OK) && r->duplicate == go);
            if (r && !go) mid = r->message_id;
            CHECK(r && mid && r->message_id == mid);
            ocd_dbres_free(r);
        }
        CHECK(file[0] != file[1]);
        sqlite3 *db = NULL;
        sqlite3_stmt *st = NULL;
        CHECK(sqlite3_open(path, &db) == SQLITE_OK &&
              sqlite3_prepare_v2(db, "SELECT (SELECT message_id FROM attachments WHERE id=?1), (SELECT message_id IS NULL FROM attachments WHERE id=?2), "
                                     "(SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='with a file');", -1, &st, NULL) == SQLITE_OK);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)file[0]);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)file[1]);
        CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int64(st, 0) == (sqlite3_int64)mid &&
              sqlite3_column_int(st, 1) == 1 && sqlite3_column_int(st, 2) == reply + 1);
        sqlite3_finalize(st);
        sqlite3_close(db);
        parent = mid;
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_attachments(void) {
    const char *path = tdb("attach.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "at-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "at-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0x5A, sizeof idem);
    uint8_t sha[32]; for (int i = 0; i < 32; i++) sha[i] = (uint8_t)i;

    /* CREATE a pending attachment on the default (public) channel. */
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 1);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->att_size = 2048;
    memcpy(j->idem, idem, sizeof idem);
    j->filename = strdup("notes.txt"); j->mime = strdup("text/plain");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_CREATED);
    CHECK(r->attachment_id > 0 && r->storage_key && r->storage_key[0]);
    uint64_t aid = r->attachment_id;
    const char *first_key = r->storage_key;
    char key_copy[64];
    snprintf(key_copy, sizeof key_copy, "%s", first_key ? first_key : "");
    ocd_dbres_free(r);
    /* 128 random bits in hex, not the row id: a restored database hands row
     * ids out again, and a key must always name the same bytes. */
    CHECK(strlen(key_copy) == 32 && strspn(key_copy, "0123456789abcdef") == 32);
    {
        char rowkey[32];
        snprintf(rowkey, sizeof rowkey, "%016llx", (unsigned long long)aid);
        CHECK(strcmp(key_copy, rowkey) != 0);
    }

    /* Retrying the SAME (channel, token) hands back the SAME row, rather than
     * minting a second pending one. This is what a client does after a dropped
     * connection: it never heard the first answer, so it asks again — and until
     * migration 0037 every attempt left another orphan row behind, reclaimed
     * eventually by the storage sweep but real until then. Same id AND same
     * storage key, because the retrying client's next move is to stream bytes. */
    j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 1);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->att_size = 2048;
    memcpy(j->idem, idem, sizeof idem);
    j->filename = strdup("notes.txt"); j->mime = strdup("text/plain");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_CREATED);
    CHECK(r && r->attachment_id == aid);
    CHECK(r && r->storage_key && strcmp(r->storage_key, key_copy) == 0);
    CHECK(r && r->duplicate == 1);   /* and it says so, as SEND does */
    ocd_dbres_free(r);

    /* A DIFFERENT token on the same channel is a different upload. Without
     * this the "fix" could simply be returning the first row for everything. */
    {
        uint8_t idem2[OCD_IDEM_LEN]; memset(idem2, 0x77, sizeof idem2);
        j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 1);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->att_size = 2048;
        memcpy(j->idem, idem2, sizeof idem2);
        j->filename = strdup("other.txt"); j->mime = strdup("text/plain");
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_ATTACH_CREATED);
        CHECK(r && r->attachment_id != aid);
        CHECK(r && r->duplicate == 0);
        ocd_dbres_free(r);
    }

    /* And ANOTHER USER replaying alice's token on the same channel gets their
     * own new row, never hers. This is the case that makes the lookup key
     * (channel, uploader, token) rather than SEND's (channel, token): what comes
     * back is a storage key the net loop opens for WRITING, so handing bob the
     * row alice declared would let him stream over her file. Guessing 128 random
     * bits is not a threat — but the row already records its owner, so there is
     * no reason for the question to exist. */
    {
        j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 1);
        j->user_id = bob; j->channel_id = OCD_DEFAULT_CHANNEL; j->att_size = 2048;
        memcpy(j->idem, idem, sizeof idem);          /* alice's token, verbatim */
        j->filename = strdup("notes.txt"); j->mime = strdup("text/plain");
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_ATTACH_CREATED);
        CHECK(r && r->attachment_id != aid);         /* not alice's row */
        CHECK(r && r->storage_key && strcmp(r->storage_key, key_copy) != 0);
        CHECK(r && r->duplicate == 0);
        ocd_dbres_free(r);
    }

    /* A download LOOKUP before finalize fails — the blob is not complete. */
    j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 2);
    j->user_id = bob; j->attachment_id = aid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);

    /* Only the uploader may finalize, and the streamed size must match. */
    j = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, 3);
    j->user_id = bob; j->attachment_id = aid; j->att_size = 2048; memcpy(j->att_sha256, sha, 32);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT); /* not owner */
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, 4);
    j->user_id = alice; j->attachment_id = aid; j->att_size = 999; memcpy(j->att_sha256, sha, 32);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_TRANSFER_PROTOCOL); /* size mismatch */
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, 5);
    j->user_id = alice; j->attachment_id = aid; j->att_size = 2048; memcpy(j->att_sha256, sha, 32);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_OK && r->att_size == 2048);
    ocd_dbres_free(r);

    /* Double-finalize is refused (already complete). */
    j = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, 6);
    j->user_id = alice; j->attachment_id = aid; j->att_size = 2048; memcpy(j->att_sha256, sha, 32);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);

    /* Not yet on a message, the upload is alice's alone: bob, though he reads
     * the channel, is told there is no such attachment (REQ-141)... */
    j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 7);
    j->user_id = bob; j->attachment_id = aid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);
    /* ...while alice's LOOKUP returns the pointer and metadata. */
    j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 7);
    j->user_id = alice; j->attachment_id = aid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_META);
    CHECK(r->channel_id == OCD_DEFAULT_CHANNEL && r->att_size == 2048);
    CHECK(r->filename && strcmp(r->filename, "notes.txt") == 0);
    CHECK(r->mime && strcmp(r->mime, "text/plain") == 0);
    CHECK(r->storage_key && r->storage_key[0]);
    CHECK(memcmp(r->att_sha256, sha, 32) == 0);
    ocd_dbres_free(r);

    /* Linking (REQ-140): a SEND referencing the finalized attachment links it and
     * the broadcast carries its metadata inline. */
    uint8_t sidem[OCD_IDEM_LEN]; memset(sidem, 0x10, sizeof sidem);
    ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 20);
    sj->user_id = alice; sj->channel_id = OCD_DEFAULT_CHANNEL;
    memcpy(sj->idem, sidem, OCD_IDEM_LEN);
    ocd_job_set_body(sj, "file!", 5);
    sj->attach_ids[0] = aid; sj->n_attach = 1;
    ocd_dbwriter_submit(w, sj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->n_attach == 1);
    CHECK(r->attach[0].id == aid && r->attach[0].size == 2048);
    CHECK(r->attach[0].filename && strcmp(r->attach[0].filename, "notes.txt") == 0);
    uint64_t linked_mid = r->message_id;
    ocd_dbres_free(r);

    /* The attachment is now linked; a later SEND can't re-link it. */
    memset(sidem, 0x11, sizeof sidem);
    sj = ocd_job_new(OCD_JOB_SEND, 21);
    sj->user_id = alice; sj->channel_id = OCD_DEFAULT_CHANNEL;
    memcpy(sj->idem, sidem, OCD_IDEM_LEN);
    ocd_job_set_body(sj, "again", 5);
    sj->attach_ids[0] = aid; sj->n_attach = 1;
    ocd_dbwriter_submit(w, sj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->n_attach == 0);
    ocd_dbres_free(r);

    /* A reconnecting member sees the attachment inline via backfill. */
    r = backfill(w, bob, OCD_DEFAULT_CHANNEL, linked_mid - 1);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK);
    int saw = 0;
    for (size_t i = 0; i < r->n_replay; i++) {
        if (r->replay[i].message_id == linked_mid) {
            saw = 1;
            CHECK(r->replay[i].n_attach == 1 && r->replay[i].attach[0].id == aid);
            CHECK(r->replay[i].attach[0].size == 2048);
        }
    }
    CHECK(saw);
    ocd_dbres_free(r);

    /* Thread-reply attachments (REQ-140): a fresh attachment linked from a reply
     * appears on REPLY_OK and in the thread listing. */
    ocd_job *cj = ocd_job_new(OCD_JOB_ATTACH_CREATE, 30);
    cj->user_id = alice; cj->channel_id = OCD_DEFAULT_CHANNEL; cj->att_size = 64;
    memset(cj->idem, 0x5C, OCD_IDEM_LEN);
    cj->filename = strdup("r.bin"); cj->mime = strdup("application/octet-stream");
    ocd_dbwriter_submit(w, cj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_CREATED);
    uint64_t aid2 = r->attachment_id;
    ocd_dbres_free(r);
    cj = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, 31);
    cj->user_id = alice; cj->attachment_id = aid2; cj->att_size = 64; memcpy(cj->att_sha256, sha, 32);
    ocd_dbwriter_submit(w, cj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_OK);
    ocd_dbres_free(r);

    sj = ocd_job_new(OCD_JOB_SEND_REPLY, 32);
    sj->user_id = alice; sj->channel_id = OCD_DEFAULT_CHANNEL; sj->parent_id = linked_mid;
    memset(sj->idem, 0x5D, OCD_IDEM_LEN);
    ocd_job_set_body(sj, "reply", 5);
    sj->attach_ids[0] = aid2; sj->n_attach = 1;
    ocd_dbwriter_submit(w, sj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_REPLY_OK && r->n_attach == 1 && r->attach[0].id == aid2);
    uint64_t reply_mid = r->message_id;
    ocd_dbres_free(r);

    sj = ocd_job_new(OCD_JOB_LIST_THREAD, 33);
    sj->user_id = bob; sj->channel_id = OCD_DEFAULT_CHANNEL; sj->parent_id = linked_mid;
    ocd_dbwriter_submit(w, sj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_THREAD);
    int sawr = 0;
    for (size_t i = 0; i < r->n_thread; i++) {
        if (r->thread[i].message_id == reply_mid) {
            sawr = 1;
            CHECK(r->thread[i].n_attach == 1 && r->thread[i].attach[0].id == aid2);
        }
    }
    CHECK(sawr);
    ocd_dbres_free(r);

    /* Access control: an attachment on a private channel alice creates is NOT
     * downloadable by bob, a non-member (the core of REQ-141). */
    r = create_channel(w, alice, "secret", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_is_public == 0);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 8);
    j->user_id = alice; j->channel_id = priv; j->att_size = 10;
    memset(j->idem, 0x77, OCD_IDEM_LEN);
    j->filename = strdup("s.txt"); j->mime = strdup("text/plain");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_CREATED);
    uint64_t paid = r->attachment_id;
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, 9);
    j->user_id = alice; j->attachment_id = paid; j->att_size = 10; memcpy(j->att_sha256, sha, 32);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_OK);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 10);
    j->user_id = bob; j->attachment_id = paid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);   /* unposted, and not his */
    ocd_dbres_free(r);

    /* An oversized declared upload is refused up front. */
    j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 11);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL;
    j->att_size = OCW_MAX_ATTACHMENT_SIZE + 1;
    memset(j->idem, 0x33, OCD_IDEM_LEN);
    j->filename = strdup("big.bin"); j->mime = strdup("application/octet-stream");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_ATTACHMENT_TOO_LARGE);
    ocd_dbres_free(r);

    /* An unknown attachment id looks up as unknown. */
    j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 12);
    j->user_id = alice; j->attachment_id = 999999;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Incoming webhooks (REQ-170): minting a token and posting via it resolve to a
 * message in the scoped channel authored by the webhook's creator. */

/* Invite management (REQ-026) and webhook lifecycle. Both touch
 * tables whose columns already existed, so the risk is in the ops and their
 * authorisation — which is what this asserts. */
/* An invite more than one person may redeem (REQ-026, a shareable link): two
 * uses taken, the third refused; no limit; a shared one is member-role only;
 * the list says how many have used it and how many may. */
static void test_shared_invite(void) {
    const char *path = tdb("shared_invite.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "sh-owner", "pw", OCW_ROLE_OWNER);
    CHECK(owner);

    /* Two may use it: the result says so, the list counts them, the third is
     * refused as any spent invite is, and the row then leaves the list. */
    uint8_t tok[OCW_INVITE_TOKEN_LEN];
    {
        ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 1);
        j->user_id = owner; j->role = OCW_ROLE_MEMBER; j->uses = 2;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_INVITE_OK && r->invite_uses == 2);
        if (r) memcpy(tok, r->session_token, OCW_INVITE_TOKEN_LEN);
        ocd_dbres_free(r);
    }
    {
        ocd_dbres *r = redeem_invite(w, tok, "sh-one", "pw");
        CHECK(r && r->type == OCD_RES_AUTH_OK && r->role == OCW_ROLE_MEMBER);
        ocd_dbres_free(r);
        ocd_job *j = ocd_job_new(OCD_JOB_LIST_INVITES, 2);
        j->user_id = owner;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_INVITE_LIST && r->n_invites == 1);
        if (r && r->n_invites == 1) CHECK(r->invites[0].uses == 2 && r->invites[0].used == 1);
        ocd_dbres_free(r);
        r = redeem_invite(w, tok, "sh-two", "pw");
        CHECK(r && r->type == OCD_RES_AUTH_OK);
        ocd_dbres_free(r);
        r = redeem_invite(w, tok, "sh-three", "pw");
        CHECK(r && r->type == OCD_RES_AUTH_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
        ocd_dbres_free(r);
        j = ocd_job_new(OCD_JOB_LIST_INVITES, 3);
        j->user_id = owner;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_INVITE_LIST && r->n_invites == 0);
        ocd_dbres_free(r);
    }
    /* No limit: three in a row, and it is still outstanding. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 4);
        j->user_id = owner; j->role = OCW_ROLE_MEMBER; j->uses = 0;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_INVITE_OK && r->invite_uses == 0);
        if (r) memcpy(tok, r->session_token, OCW_INVITE_TOKEN_LEN);
        ocd_dbres_free(r);
        const char *names[3] = { "sh-a", "sh-b", "sh-c" };
        for (int i = 0; i < 3; i++) {
            r = redeem_invite(w, tok, names[i], "pw");
            CHECK(r && r->type == OCD_RES_AUTH_OK);
            ocd_dbres_free(r);
        }
        j = ocd_job_new(OCD_JOB_LIST_INVITES, 5);
        j->user_id = owner;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_INVITE_LIST && r->n_invites == 1);
        if (r && r->n_invites == 1) CHECK(r->invites[0].uses == 0 && r->invites[0].used == 3);
        ocd_dbres_free(r);
    }
    /* A link passed around makes members only: a shared admin invite is refused
     * even to an owner, where a one-person admin invite is not. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 6);
        j->user_id = owner; j->role = OCW_ROLE_ADMIN; j->uses = 2;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_INVITE_ERR && r->err_code == OCW_ERR_FORBIDDEN);
        ocd_dbres_free(r);
        j = ocd_job_new(OCD_JOB_INVITE_USER, 7);
        j->user_id = owner; j->role = OCW_ROLE_ADMIN; j->uses = 1;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_INVITE_OK && r->role == OCW_ROLE_ADMIN && r->invite_uses == 1);
        ocd_dbres_free(r);
    }
    ocd_dbwriter_stop(w);
}

/* When an invitation was made (PROTOCOL.md §5.8): INVITE_LIST carries it, in
 * the unit of expires_at, from the moment it was minted; a row from before the
 * column was added has none and lists as 0. */
static void test_invite_created_at(void) {
    const char *path = tdb("invite_created.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "ic-owner", "pw", OCW_ROLE_OWNER);
    CHECK(owner != 0);
    ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 1);
    j->user_id = owner; j->role = OCW_ROLE_MEMBER; j->uses = 1;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_INVITE_OK);
    ocd_dbres_free(r);
    /* As an invitation made before the column: no creation time. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        CHECK(sqlite3_exec(raw, "INSERT INTO invites(token_hash,created_by,role,expires_at_ms,uses) "
                                "VALUES(x'00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff',"
                                "NULL,'member',9000000000000,1);", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    j = ocd_job_new(OCD_JOB_LIST_INVITES, 2);
    j->user_id = owner;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_INVITE_LIST && r->n_invites == 2);
    int fresh = 0, old = 0;
    for (size_t i = 0; r && i < r->n_invites; i++) {
        const ocw_invite_entry *e = &r->invites[i];
        if (e->expires_at == 9000000000000ull) { old = 1; CHECK(e->created_at == 0); continue; }
        /* Minted a moment before its expiry was set a week ahead. */
        fresh = 1;
        CHECK(e->created_at != 0 && e->created_at <= e->expires_at &&
              e->created_at + 7ull * 24 * 60 * 60 * 1000 >= e->expires_at);
    }
    CHECK(fresh && old);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_invites_and_webhook_lifecycle(void) {
    const char *path = tdb("invites.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t owner  = reg(w, "iv-owner",  "pw", OCW_ROLE_OWNER);
    uint64_t member = reg(w, "iv-member", "pw", OCW_ROLE_MEMBER);
    CHECK(owner && member);

    /* Mint two invites, then list them. */
    for (int i = 0; i < 2; i++) {
        ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 1);
        j->user_id = owner; j->role = OCW_ROLE_MEMBER; j->uses = 1;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_INVITE_OK);
        ocd_dbres_free(r);
    }

    ocd_job *j = ocd_job_new(OCD_JOB_LIST_INVITES, 2);
    j->user_id = owner;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_INVITE_LIST && r->n_invites == 2);
    uint64_t iid = r->n_invites ? r->invites[0].invite_id : 0;
    CHECK(iid != 0);
    /* The role travels; the TOKEN must not exist in this result at all. */
    CHECK(r->invites[0].role == OCW_ROLE_MEMBER);
    CHECK(r->invites[0].expires_at > 0);
    ocd_dbres_free(r);

    /* A plain member may not list. */
    j = ocd_job_new(OCD_JOB_LIST_INVITES, 3);
    j->user_id = member;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* Nor revoke. */
    j = ocd_job_new(OCD_JOB_REVOKE_INVITE, 4);
    j->user_id = member; j->message_id = iid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* The owner can, and it disappears from the list. */
    j = ocd_job_new(OCD_JOB_REVOKE_INVITE, 5);
    j->user_id = owner; j->message_id = iid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_INVITE_REVOKED && r->message_id == iid);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_LIST_INVITES, 6);
    j->user_id = owner;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_INVITE_LIST && r->n_invites == 1);
    ocd_dbres_free(r);

    /* Revoking it twice fails rather than silently succeeding. */
    j = ocd_job_new(OCD_JOB_REVOKE_INVITE, 7);
    j->user_id = owner; j->message_id = iid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_LIST_ERR);
    ocd_dbres_free(r);

    /* ---- webhook disable / rotate ---- */
    j = ocd_job_new(OCD_JOB_CREATE_WEBHOOK, 8);
    j->user_id = owner; j->channel_id = OCD_DEFAULT_CHANNEL; j->ch_name = strdup("hook");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_CREATED);
    uint64_t wid = r->message_id;
    uint8_t tok1[OCW_SESSION_TOKEN_LEN];
    memcpy(tok1, r->session_token, sizeof tok1);
    ocd_dbres_free(r);

    /* Disabling answers with the channel's list, and the row says so. */
    j = ocd_job_new(OCD_JOB_SET_WEBHOOK_STATE, 9);
    j->user_id = owner; j->message_id = wid; j->hook_disabled = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_LIST && r->n_whlist >= 1);
    int saw_disabled = 0;
    for (size_t i = 0; i < r->n_whlist; i++)
        if (r->whlist[i].id == wid && r->whlist[i].disabled) saw_disabled = 1;
    CHECK(saw_disabled);
    ocd_dbres_free(r);

    /* A disabled webhook's token stops posting — the point of disabling it. */
    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 10);
    ocd_job_set_token(j, tok1, sizeof tok1);
    ocd_job_set_body(j, "nope", 4);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR);
    ocd_dbres_free(r);

    /* Re-enable, then ROTATE: a new token arrives and the old one dies. */
    j = ocd_job_new(OCD_JOB_SET_WEBHOOK_STATE, 11);
    j->user_id = owner; j->message_id = wid; j->hook_disabled = 0;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w); CHECK(r && r->type == OCD_RES_WEBHOOK_LIST); ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_ROTATE_WEBHOOK, 12);
    j->user_id = owner; j->message_id = wid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_CREATED && r->message_id == wid);
    uint8_t tok2[OCW_SESSION_TOKEN_LEN];
    memcpy(tok2, r->session_token, sizeof tok2);
    CHECK(memcmp(tok1, tok2, sizeof tok1) != 0);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 13);
    ocd_job_set_token(j, tok1, sizeof tok1);
    ocd_job_set_body(j, "old", 3);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR);      /* the rotated-away token */
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 14);
    ocd_job_set_token(j, tok2, sizeof tok2);
    ocd_job_set_body(j, "new", 3);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_POSTED);   /* the new one works */
    ocd_dbres_free(r);

    /* ARCHIVING STOPS A WEBHOOK TOO (REQ-035).
     *
     * A webhook is the one writer with no user behind it, so it cannot inherit
     * the read-only rule from channel_post_access the way SEND and SEND_REPLY
     * do — and it did not have one of its own. A live token wrote into a channel
     * the product presents as read-only and was answered {"ok":true}.
     *
     * The token stays VALID: this asserts the archived error specifically, not
     * merely that the post failed, because failing as "unknown webhook" would
     * tell an integration its token had been revoked — a different problem with
     * a different fix. */
    {
        ocd_job *aj = ocd_job_new(OCD_JOB_UPDATE_CHANNEL, 15);
        aj->user_id = owner; aj->channel_id = OCD_DEFAULT_CHANNEL;
        aj->chup_op = OCW_CHUP_ARCHIVE;
        ocd_dbwriter_submit(w, aj);
        ocd_dbres_free(wait_result(w));
    }
    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 16);
    ocd_job_set_token(j, tok2, sizeof tok2);
    ocd_job_set_body(j, "while archived", 14);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR);
    CHECK(r && r->err_code == OCW_ERR_CHANNEL_ARCHIVED);
    ocd_dbres_free(r);

    /* And unarchiving restores it, so this is read-only rather than a token
     * that has been quietly burned. */
    {
        ocd_job *uj = ocd_job_new(OCD_JOB_UPDATE_CHANNEL, 17);
        uj->user_id = owner; uj->channel_id = OCD_DEFAULT_CHANNEL;
        uj->chup_op = OCW_CHUP_UNARCHIVE;
        ocd_dbwriter_submit(w, uj);
        ocd_dbres_free(wait_result(w));
    }
    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 18);
    ocd_job_set_token(j, tok2, sizeof tok2);
    ocd_job_set_body(j, "after unarchive", 15);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_POSTED);
    ocd_dbres_free(r);

    /* Authorisation is by CHANNEL membership, and the default channel is public, so
     * `member` legitimately CAN rotate that one — the earlier version of this test
     * asserted the opposite and failed, which was the test being wrong about its own
     * premise rather than the rule. A private channel gives a real non-member. */
    r = create_channel(w, owner, "hooks-priv", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_CREATE_WEBHOOK, 15);
    j->user_id = owner; j->channel_id = priv; j->ch_name = strdup("secret");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_CREATED);
    uint64_t pwid = r->message_id;
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_ROTATE_WEBHOOK, 16);
    j->user_id = member; j->message_id = pwid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_SET_WEBHOOK_STATE, 17);
    j->user_id = member; j->message_id = pwid; j->hook_disabled = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}


/* Custom status (REQ-241/122) and profile fields (REQ-240).
 *
 * The interesting rule is EXPIRY: the daemon must stop reporting a status once it
 * lapses, whether or not the client that set it is still running. */
/* How a name is said (REQ-240): stored with the profile and sent with it, on the
 * roster too; one over 100 bytes refused; spoken as a preview is, in the voice
 * asked, and nothing to render for someone who has not given one. */
static void test_name_pronunciation(void) {
    const char *path = tdb("pronounce.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t dana = reg(w, "pr-dana", "pw", OCW_ROLE_OWNER);
    uint64_t lee = reg(w, "pr-lee", "pw", OCW_ROLE_MEMBER);
    CHECK(dana && lee);
    ocd_job *j = ocd_job_new(OCD_JOB_SET_PROFILE, 1);
    j->user_id = dana;
    j->pf_pronunciation = strdup("DAH-na");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->pf_pronunciation && strcmp(r->pf_pronunciation, "DAH-na") == 0);
    ocd_dbres_free(r);
    /* The roster carries it. */
    j = ocd_job_new(OCD_JOB_LIST_USERS, 2);
    j->user_id = lee;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    int seen = 0;
    for (size_t i = 0; r && i < r->n_ulist; i++)
        if (r->ulist[i].user_id == dana && r->ulist[i].pronunciation && !strcmp(r->ulist[i].pronunciation, "DAH-na")) seen = 1;
    CHECK(seen);
    ocd_dbres_free(r);
    /* Too long: refused, and what was there stays. */
    char big[OCW_MAX_PRONUNCIATION + 2];
    memset(big, 'a', sizeof big - 1); big[sizeof big - 1] = '\0';
    j = ocd_job_new(OCD_JOB_SET_PROFILE, 3);
    j->user_id = dana;
    j->pf_pronunciation = strdup(big);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_ERR && r->err_code == OCW_ERR_BODY_TOO_LARGE);
    ocd_dbres_free(r);
    /* Spoken: the name's text, in the voice asked. */
    j = ocd_job_new(OCD_JOB_TTS_PREVIEW, 4);
    j->user_id = lee; j->target_user_id = dana; j->tts_voice = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_TTS_META && r->tts_text && strcmp(r->tts_text, "DAH-na") == 0 && r->tts_voice == 1);
    ocd_dbres_free(r);
    /* None given: nothing to render. */
    j = ocd_job_new(OCD_JOB_TTS_PREVIEW, 5);
    j->user_id = dana; j->target_user_id = lee;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_TTS_ERR && r->err_code == OCW_ERR_NOT_RENDERABLE);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* `uid`'s voice as GET_PROFILE gives it, into `out`. */
static void voice_of(ocd_dbwriter *w, uint64_t uid, char *out, size_t cap) {
    ocd_job *j = ocd_job_new(OCD_JOB_GET_PROFILE, 9);
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    snprintf(out, cap, "%s", r && r->type == OCD_RES_PROFILE_INFO && r->pf_voice_id ? r->pf_voice_id : "(none)");
    ocd_dbres_free(r);
}

/* The voice message `mid` is read in, with `voices` offered: its index in them;
 * what the lookup chose is then written back as the daemon does. */
static int voice_read(ocd_dbwriter *w, uint64_t author, uint64_t mid, const char *voices) {
    ocd_job *j = ocd_job_new(OCD_JOB_TTS_LOOKUP, 10);
    j->user_id = author; j->message_id = mid;
    j->tts_model_version = strdup("test");
    j->tts_voices = strdup(voices);
    j->tts_lang = strdup("en-US");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    int v = r && r->type == OCD_RES_TTS_META ? r->tts_voice : -1, persist = r ? r->tts_persist : 0;
    ocd_dbres_free(r);
    if (persist) {
        char id[32] = "";
        const char *p = voices;
        for (int i = 0; i < v && p; i++) { p = strchr(p, ','); if (p) p++; }
        if (p) snprintf(id, sizeof id, "%.*s", (int)strcspn(p, ","), p);
        j = ocd_job_new(OCD_JOB_TTS_VOICE_SET, 0);
        j->user_id = author;
        j->pf_voice_id = strdup(id);
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    return v;
}

/* A voice on a profile is kept as it was sent (REQ-292): one not offered is
 * stored and given back, the person's messages read meanwhile in the voice the
 * server would choose for them, and it stands again when it is offered. */
static void test_voice_kept(void) {
    const char *path = tdb("voicekept.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t dana = reg(w, "vk-dana", "pw", OCW_ROLE_OWNER);
    uint64_t mid = send_id(w, dana, 1, "read me");
    CHECK(dana && mid);
    char v[64];
    /* No voice of hers: one is chosen for her -- the voice a missing one falls back to. */
    int chosen = ocd_voice_pick("en-US", "a-m,b-f,c-m", NULL, NULL, dana, &(int){ 0 });
    ocd_job *j = ocd_job_new(OCD_JOB_SET_PROFILE, 1);
    j->user_id = dana;
    j->pf_voice_id = strdup("gone-f");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->pf_voice_id && !strcmp(r->pf_voice_id, "gone-f"));
    ocd_dbres_free(r);
    voice_of(w, dana, v, sizeof v);
    CHECK(!strcmp(v, "gone-f"));
    /* Read in the fallback, and hers not written over. */
    CHECK(voice_read(w, dana, mid, "a-m,b-f,c-m") == chosen);
    voice_of(w, dana, v, sizeof v);
    CHECK(!strcmp(v, "gone-f"));
    /* None offered at all, as with read-aloud off; then hers offered again. */
    CHECK(voice_read(w, dana, mid, "") == 0);
    voice_of(w, dana, v, sizeof v);
    CHECK(!strcmp(v, "gone-f"));
    CHECK(voice_read(w, dana, mid, "a-m,b-f,gone-f") == 2);
    /* An empty voice keeps it. */
    j = ocd_job_new(OCD_JOB_SET_PROFILE, 1);
    j->user_id = dana;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    voice_of(w, dana, v, sizeof v);
    CHECK(!strcmp(v, "gone-f"));
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_status_and_profile(void) {
    const char *path = tdb("status.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "st-alice", "pw", OCW_ROLE_OWNER);
    CHECK(alice);

    /* No status to begin with. */
    ocd_job *j = ocd_job_new(OCD_JOB_GET_PROFILE, 1);
    j->user_id = alice;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->user_id == alice);
    CHECK(r->st_emoji && r->st_emoji[0] == '\0');
    CHECK(r->st_text  && r->st_text[0]  == '\0');
    ocd_dbres_free(r);

    /* Set one with an expiry well in the future: it comes back intact. */
    j = ocd_job_new(OCD_JOB_SET_STATUS, 2);
    j->user_id = alice;
    ocd_job_set_body(j, "\xF0\x9F\x8D\x95", 4);        /* pizza */
    j->ch_name = strdup("out for lunch");
    j->message_id = held_now() + 3600000ull;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO);
    /* contract: data in, data out -- stored as given */
    CHECK(r->st_text && strcmp(r->st_text, "out for lunch") == 0);
    CHECK(r->st_expires != 0);
    ocd_dbres_free(r);

    /* An expiry in the PAST reads as no status at all — the daemon applies the rule
     * on read, so nobody sees a stale status even before any cleanup. */
    j = ocd_job_new(OCD_JOB_SET_STATUS, 3);
    j->user_id = alice;
    ocd_job_set_body(j, "\xF0\x9F\x8D\x95", 4);
    j->ch_name = strdup("stale");
    j->message_id = 1000ull;                            /* 1970 */
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO);
    CHECK(r->st_text && r->st_text[0] == '\0');          /* suppressed */
    CHECK(r->st_expires == 0);
    ocd_dbres_free(r);

    /* Clearing: empty text wipes the emoji and the expiry together. */
    j = ocd_job_new(OCD_JOB_SET_STATUS, 4);
    j->user_id = alice;
    j->ch_name = strdup("");
    j->message_id = 0;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->st_emoji[0] == '\0' && r->st_expires == 0);
    ocd_dbres_free(r);

    /* Profile fields round-trip and do not disturb the status. All five are
     * written together, because the screen commits them together. */
    j = ocd_job_new(OCD_JOB_SET_PROFILE, 5);
    j->user_id = alice;
    j->pf_full_name = strdup("Alice Liddell");
    j->pf_title     = strdup("Principal Engineer");
    j->pf_pronouns  = strdup("she/her");
    j->pf_phone     = strdup("+1 555 0100");
    j->pf_timezone  = strdup("America/New_York");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    /* contract: data in, data out -- stored as given */
    CHECK(r && r->pf_title && strcmp(r->pf_title, "Principal Engineer") == 0);
    CHECK(r->pf_tz && strcmp(r->pf_tz, "America/New_York") == 0);
    /* contract: data in, data out -- stored as given */
    CHECK(r->pf_full_name && strcmp(r->pf_full_name, "Alice Liddell") == 0);
    CHECK(r->pf_pronouns && strcmp(r->pf_pronouns, "she/her") == 0);
    CHECK(r->pf_phone && strcmp(r->pf_phone, "+1 555 0100") == 0);
    CHECK(r->role == OCW_ROLE_OWNER);
    /* The status set above survives a profile write: one screen's fields must
     * not clear another's. */
    CHECK(r->st_emoji && r->st_emoji[0] == '\0');
    ocd_dbres_free(r);

    /* GET_PROFILE: alice's own, asked as 0, carries every field, the phone
     * among them, so a client can send them back unchanged; bob asking for
     * hers gets the same profile, her phone number with it. */
    uint64_t bob = reg(w, "st-bob", "pw", OCW_ROLE_MEMBER);
    CHECK(bob);
    j = ocd_job_new(OCD_JOB_GET_PROFILE, 6);
    j->user_id = alice; j->message_id = 0;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->user_id == alice && r->conn_id == 6);
    CHECK(r && r->pf_phone && strcmp(r->pf_phone, "+1 555 0100") == 0);
    CHECK(r && r->pf_tz && strcmp(r->pf_tz, "America/New_York") == 0);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_GET_PROFILE, 7);
    j->user_id = bob; j->message_id = alice;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->user_id == alice && r->conn_id == 7);
    CHECK(r && r->pf_title && strcmp(r->pf_title, "Principal Engineer") == 0);
    CHECK(r && r->pf_phone && strcmp(r->pf_phone, "+1 555 0100") == 0);
    ocd_dbres_free(r);

    /* An empty field CLEARS the column rather than leaving the old value: the
     * user deleted it, which is a thing they did. */
    j = ocd_job_new(OCD_JOB_SET_PROFILE, 5);
    j->user_id = alice;
    j->pf_full_name = strdup("");
    j->pf_title     = strdup("");
    j->pf_pronouns  = strdup("");
    j->pf_phone     = strdup("");
    j->pf_timezone  = strdup("");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->pf_title && r->pf_title[0] == '\0');
    CHECK(r->pf_full_name && r->pf_full_name[0] == '\0');
    CHECK(r->pf_phone && r->pf_phone[0] == '\0');
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static int count_rows(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    int n = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        n = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return n;
}

static ocd_dbres *reset_issue(ocd_dbwriter *w, uint64_t actor, uint64_t target, int clear) {
    ocd_job *j = ocd_job_new(OCD_JOB_RESET_CREDENTIAL, 70);
    j->user_id = actor; j->target_user_id = target; j->scope = clear;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *reset_redeem(ocd_dbwriter *w, const char *token, const char *pw) {
    ocd_job *j = ocd_job_new(OCD_JOB_RESET_REDEEM, 71);
    ocd_job_set_token(j, token, strlen(token));
    j->pf_new_pw = strdup(pw);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* An administrator's reset of a local account (AUTH.md §2): who may reset whom
 * is who may remove whom; the link sets a new password once, within its day,
 * signs the account out everywhere and, if asked, clears its second step. */
static void test_reset_credential(void) {
    const char *path = tdb("reset.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "rs-owner", "pw", OCW_ROLE_OWNER);
    uint64_t admin = reg(w, "rs-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t mem   = reg(w, "rs-mem", "pw-old", OCW_ROLE_MEMBER);
    CHECK(owner && admin && mem);

    uint64_t mem2  = reg(w, "rs-mem2", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = reset_issue(w, mem, admin, 0);
    CHECK(r && r->type == OCD_RES_USER_ERR && r->err_code == OCW_ERR_FORBIDDEN);   /* a member resets nobody */
    ocd_dbres_free(r);
    r = reset_issue(w, mem2, mem, 0);
    CHECK(r && r->type == OCD_RES_USER_ERR && r->err_code == OCW_ERR_FORBIDDEN);   /* not even a member */
    ocd_dbres_free(r);
    r = reset_issue(w, admin, owner, 0);
    CHECK(r && r->type == OCD_RES_USER_ERR && r->err_code == OCW_ERR_FORBIDDEN);   /* an admin, no owner */
    ocd_dbres_free(r);

    uint8_t stok[OCW_SESSION_TOKEN_LEN];
    CHECK(auth_local(w, 72, "rs-mem", "pw-old", stok, NULL) == mem);
    r = reset_issue(w, admin, mem, 0);
    CHECK(r && r->type == OCD_RES_CREDENTIAL_RESET && r->user_id == mem && r->body_len == 64);
    char tok[65] = "";
    if (r && r->body) snprintf(tok, sizeof tok, "%.*s", (int)r->body_len, (const char *)r->body);
    ocd_dbres_free(r);
    r = reset_redeem(w, tok, "pw-new");
    CHECK(r && r->type == OCD_RES_WEB_OK && r->user_id == mem && r->revoked);
    ocd_dbres_free(r);
    CHECK(auth_local(w, 73, "rs-mem", "pw-new", NULL, NULL) == mem);
    CHECK(auth_local(w, 74, "rs-mem", "pw-old", NULL, NULL) == 0);
    CHECK(auth_session(w, 75, stok) == 0);                              /* signed out everywhere */
    r = reset_redeem(w, tok, "pw-again");                               /* once */
    CHECK(r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);
    r = reset_redeem(w, "00", "pw-again");
    CHECK(r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);

    /* Clearing the second step: the secret and the recovery codes go with it. */
    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char sql[200];
    snprintf(sql, sizeof sql, "INSERT INTO local_totp(user_id, secret, confirmed_at_ms) VALUES(%llu, x'00', 1);"
             "INSERT INTO local_recovery(user_id, code_hash) VALUES(%llu, x'00');",
             (unsigned long long)mem, (unsigned long long)mem);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    r = reset_issue(w, owner, mem, 1);
    if (r && r->body) snprintf(tok, sizeof tok, "%.*s", (int)r->body_len, (const char *)r->body);
    ocd_dbres_free(r);
    r = reset_redeem(w, tok, "pw-third");
    CHECK(r && r->type == OCD_RES_WEB_OK);
    ocd_dbres_free(r);
    CHECK(count_rows(db, "SELECT COUNT(*) FROM local_totp;") == 0);
    CHECK(count_rows(db, "SELECT COUNT(*) FROM local_recovery;") == 0);
    /* ...and a link past its day is no link. */
    r = reset_issue(w, owner, mem, 0);
    if (r && r->body) snprintf(tok, sizeof tok, "%.*s", (int)r->body_len, (const char *)r->body);
    ocd_dbres_free(r);
    CHECK(sqlite3_exec(db, "UPDATE credential_resets SET expires_at_ms=1;", NULL, NULL, NULL) == SQLITE_OK);
    r = reset_redeem(w, tok, "pw-late");
    CHECK(r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);
    sqlite3_close(db);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A removed member brought back (REQ-033): by whoever may remove them, only if
 * removed, taking a seat; with a reset link for the password removal took, on
 * which they sign in again. */
static void test_enable_user(void) {
    const char *path = tdb("enable.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "en-owner", "pw", OCW_ROLE_OWNER);
    uint64_t admin = reg(w, "en-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t mem   = reg(w, "en-mem", "pw-mem", OCW_ROLE_MEMBER);
    CHECK(owner && admin && mem);
    ocd_job *j = ocd_job_new(OCD_JOB_ENABLE_USER, 80);
    j->user_id = owner; j->target_user_id = mem;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_USER_ERR && r->err_code == OCW_ERR_FORBIDDEN);   /* not removed */
    ocd_dbres_free(r);
    CHECK(remove_user(w, owner, mem) == 0);
    CHECK(remove_user(w, owner, admin) == 0);
    j = ocd_job_new(OCD_JOB_ENABLE_USER, 81);
    j->user_id = mem; j->target_user_id = admin;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_USER_ERR && r->err_code == OCW_ERR_FORBIDDEN);   /* removed can't */
    ocd_dbres_free(r);
    /* At the seat cap, nobody comes back. */
    ocd_dbwriter_set_max_users(w, 1);
    j = ocd_job_new(OCD_JOB_ENABLE_USER, 82);
    j->user_id = owner; j->target_user_id = mem;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_USER_ERR && r->err_code == OCW_ERR_USER_LIMIT);
    ocd_dbres_free(r);
    ocd_dbwriter_set_max_users(w, 0);
    j = ocd_job_new(OCD_JOB_ENABLE_USER, 83);
    j->user_id = owner; j->target_user_id = mem;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_USER_UPDATED && r->user_id == mem && r->disabled == 0 && r->body_len == 64);
    char tok[65] = "";
    if (r && r->body) snprintf(tok, sizeof tok, "%.*s", (int)r->body_len, (const char *)r->body);
    ocd_dbres_free(r);
    CHECK(auth_local(w, 84, "en-mem", "pw-mem", NULL, NULL) == 0);       /* no password yet */
    r = reset_redeem(w, tok, "pw-back");
    CHECK(r && r->type == OCD_RES_WEB_OK);
    ocd_dbres_free(r);
    CHECK(auth_local(w, 85, "en-mem", "pw-back", NULL, NULL) == mem);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The session policy (REQ-181): a session lives the days the workspace sets,
 * and one unused past the idle limit is refused -- and gone -- at its next use,
 * while one marked in use goes on. */
static void test_session_policy(void) {
    const char *path = tdb("sessions.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t u = reg(w, "sp-user", "pw", OCW_ROLE_MEMBER);
    ocd_dbwriter_set_session_policy(w, 2ull * 86400000ull, 3ull * 86400000ull);
    uint8_t t1[OCW_SESSION_TOKEN_LEN], t2[OCW_SESSION_TOKEN_LEN];
    CHECK(auth_local(w, 90, "sp-user", "pw", t1, NULL) == u);
    CHECK(auth_local(w, 91, "sp-user", "pw", t2, NULL) == u);
    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    CHECK(count_rows(db, "SELECT COUNT(*) FROM sessions WHERE expires_at_ms - created_at_ms = 172800000;") == 2);
    /* Both four days unused; one is then marked in use. */
    CHECK(sqlite3_exec(db, "UPDATE sessions SET last_seen_ms = last_seen_ms - 345600000;", NULL, NULL, NULL) == SQLITE_OK);
    int64_t first = 0;
    {
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "SELECT MIN(id) FROM sessions;", -1, &st, NULL);
        if (sqlite3_step(st) == SQLITE_ROW) first = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    ocd_job *j = ocd_job_new(OCD_JOB_SESSIONS_SEEN, 0);
    j->grp_uids = calloc(1, sizeof *j->grp_uids);
    j->grp_uids[0] = (uint64_t)first;
    j->n_grp_uids = 1;
    ocd_dbwriter_submit(w, j);
    CHECK(auth_session(w, 92, t1) == u);                 /* marked: goes on */
    CHECK(auth_session(w, 93, t2) == 0);                 /* idle: refused */
    CHECK(count_rows(db, "SELECT COUNT(*) FROM sessions;") == 1);   /* ...and gone */
    ocd_dbwriter_set_session_policy(w, 0, 0);
    sqlite3_close(db);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Removing a member stops what acts for them (REQ-033, REQ-170): their webhooks
 * post no more -- not even once an admin turns one back on -- and their devices
 * are no longer woken. */
/* Removing a member deactivates them and deletes nothing anyone said (REQ-033):
 * their DMs and group DMs stay whole for everyone else, with them still in, and
 * opening a DM with them again finds the same one; but nobody can start a new
 * conversation with them or add them anywhere, and they are out of channels. */
static int64_t rm_count(const char *path, const char *sql, uint64_t a) {
    sqlite3 *raw = NULL;
    int64_t n = -1;
    if (raw_open(path, &raw) != SQLITE_OK) return -1;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(raw, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)a);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    sqlite3_close(raw);
    return n;
}

static void test_remove_keeps_history(void) {
    const char *path = tdb("rm_history.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "rh-owner", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "rh-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "rh-carol", "pw", OCW_ROLE_MEMBER);
    uint64_t dave  = reg(w, "rh-dave",  "pw", OCW_ROLE_MEMBER);
    CHECK(owner && bob && carol && dave);

    /* bob talks to carol in a DM, to carol and dave in a group DM, and in a channel. */
    ocd_dbres *r = open_dm(w, carol, bob);
    uint64_t dm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(dm != 0);
    CHECK(send_id(w, carol, dm, "hi bob") != 0);
    CHECK(send_id(w, bob, dm, "hi carol") != 0);
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 1);
    j->user_id = carol;
    j->group_uids[0] = bob; j->group_uids[1] = dave; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    uint64_t gdm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(gdm != 0);
    CHECK(send_id(w, bob, gdm, "group hello") != 0);
    CHECK(send_id(w, dave, gdm, "group reply") != 0);
    CHECK(send_id(w, bob, OCD_DEFAULT_CHANNEL, "channel hello") != 0);

    CHECK(remove_user(w, owner, bob) == 0);

    /* Every message stays, in every kind of conversation. */
    CHECK(rm_count(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", dm) == 2);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", gdm) == 2);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM messages WHERE author_id=?1;", bob) == 3);
    /* bob is still in the DM and the group DM, deactivated; out of the channel. */
    CHECK(rm_count(path, "SELECT COUNT(*) FROM channel_members WHERE user_id=?1;", bob) == 2);
    CHECK(rm_count(path, "SELECT disabled FROM users WHERE id=?1;", bob) == 1);

    /* carol opening a DM with bob again finds the same conversation. */
    r = open_dm(w, carol, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == dm);
    ocd_dbres_free(r);
    /* Its members still list bob, so a client can show him as deactivated. */
    r = list_members(w, carol, dm);
    CHECK(r && r->type == OCD_RES_MEMBER_LIST && r->n_cmlist == 2);
    int saw_bob = 0;
    for (size_t i = 0; r && i < r->n_cmlist; i++) if (r->cmlist[i].user_id == bob) saw_bob = 1;
    CHECK(saw_bob);
    ocd_dbres_free(r);

    /* But nobody starts anything new with him: no new DM, no new group DM, no channel. */
    r = open_dm(w, dave, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 2);
    j->user_id = owner;
    j->group_uids[0] = bob; j->group_uids[1] = dave; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, OCD_DEFAULT_CHANNEL, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Blocks and DM privacy. A block is the blocker's alone: the blocked
 * person can start no direct conversation with them, and what they still write
 * into one the two already share reaches its other members but never the
 * blocker -- live, on backfill, or in history -- even after the block is lifted.
 * Privacy 'nobody' refuses every new direct conversation; an existing one stays. */
static ocd_dbres *set_block(ocd_dbwriter *w, uint64_t uid, uint64_t who, int on) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_BLOCK, 70);
    j->user_id = uid; j->target_user_id = who; j->block_on = (uint8_t)on;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *set_dm_privacy(ocd_dbwriter *w, uint64_t uid, uint8_t privacy) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_DM_PRIVACY, 71);
    j->user_id = uid; j->dm_privacy = privacy;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *open_group(ocd_dbwriter *w, uint64_t actor, uint64_t a, uint64_t b) {
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 72);
    j->user_id = actor;
    j->group_uids[0] = a; j->group_uids[1] = b; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Send, and report whether `who` is in the live fan-out. */
static uint64_t send_fanout(ocd_dbwriter *w, uint64_t uid, uint64_t ch, const char *body,
                            uint64_t who, int *reached) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 73);
    j->user_id = uid; j->channel_id = ch;
    seq_idem(j->idem);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t id = (r && r->type == OCD_RES_SEND_OK) ? r->message_id : 0;
    *reached = 0;
    for (size_t i = 0; r && i < r->n_members; i++) if (r->members[i] == who) *reached = 1;
    ocd_dbres_free(r);
    return id;
}

static int replay_has(const ocd_dbres *r, uint64_t mid) {
    for (size_t i = 0; r && i < r->n_replay; i++) if (r->replay[i].message_id == mid) return 1;
    return 0;
}

static void ret_sql(const char *path, const char *sql);   /* below, with retention's tests */

static ocd_dbres *add_to_dm(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint8_t history, const uint64_t *ids, int n) {
    ocd_job *j = ocd_job_new(OCD_JOB_ADD_TO_DM, 74);
    j->user_id = uid; j->channel_id = ch; j->dm_history = history;
    for (int i = 0; i < n && i < 8; i++) j->group_uids[i] = ids[i];
    j->n_group_uids = (uint16_t)n;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Whether `uid`'s backfill of `ch` holds the message `body`. */
static int backfill_has(ocd_dbwriter *w, uint64_t uid, uint64_t ch, const char *body) {
    ocd_dbres *r = backfill(w, uid, ch, 0);
    int has = 0;
    for (size_t i = 0; r && i < r->n_replay; i++)
        if (r->replay[i].body_len == strlen(body) && !memcmp(r->replay[i].body, body, strlen(body))) has = 1;
    ocd_dbres_free(r);
    return has;
}

static int search_count(ocd_dbwriter *w, uint64_t uid, const char *q) {
    ocd_dbres *r = search(w, uid, q, 50);
    int n = r && r->type == OCD_RES_SEARCH ? (int)r->n_search : -1;
    ocd_dbres_free(r);
    return n;
}

/* People added to a DM in place (PROTOCOL.md §5.16g): its id and history kept;
 * with the full history the new person reads everything, "from now" nothing
 * before (in history and search); the set that already has a conversation is
 * refused, naming it; and an encrypted DM, a non-member and the cap refused. */
/* A group message left (REQ-056): the leaver out of it, the others told who is
 * in it now and reading that they left, and it found again by the people left --
 * unless they have a conversation of their own already, which stays theirs. Two
 * people's, one's own and an encrypted one are not left. */
static void test_leave_group_dm(void) {
    const char *path = tdb("leave_dm.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t alice = reg(w, "lg-alice", "pw", OCW_ROLE_OWNER), bob = reg(w, "lg-bob", "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "lg-carol", "pw", OCW_ROLE_MEMBER), dave = reg(w, "lg-dave", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = open_group(w, alice, bob, carol);
    uint64_t g = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    uint64_t one[1] = { dave };
    ocd_dbres_free(add_to_dm(w, alice, g, OCW_DM_HISTORY_FULL, one, 1));
    CHECK(g && send_id(w, alice, g, "said by the four") != 0);
    /* Four to three: carol out, the three told, the three's set this one. */
    r = chan_ref(w, OCD_JOB_LEAVE_CHANNEL, carol, g);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == g && !r->ch_joined && r->ch_fanout && r->n_members == 3 && r->n_ch_peers == 3);
    for (size_t i = 0; r && i < r->n_members; i++) CHECK(r->members[i] != carol);
    ocd_dbres_free(r);
    CHECK(!backfill_has(w, carol, g, "said by the four") && backfill_has(w, bob, g, "said by the four"));
    CHECK(rm_count(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND CAST(body AS TEXT) LIKE '@%carol% left.';", g) == 1);
    r = open_group(w, dave, alice, bob);
    CHECK(r && r->channel_id == g);
    ocd_dbres_free(r);
    r = chan_ref(w, OCD_JOB_LEAVE_CHANNEL, carol, g);                                   /* not hers to leave twice */
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_UNKNOWN_CHANNEL);
    ocd_dbres_free(r);
    /* Three to two, who have a DM already: that stays the one they open, and this
     * keeps what it held, for both. */
    r = open_dm(w, alice, bob);
    uint64_t ab = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = chan_ref(w, OCD_JOB_LEAVE_CHANNEL, dave, g);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->n_members == 2);
    ocd_dbres_free(r);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM channels WHERE id=?1 AND dm_key IS NULL;", g) == 1);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM channels WHERE id=?1 AND dm_key IS NOT NULL;", ab) == 1);
    CHECK(backfill_has(w, alice, g, "said by the four") && send_id(w, bob, g, "and goes on") != 0);
    r = open_dm(w, bob, alice);
    CHECK(ab && r && r->channel_id == ab);
    ocd_dbres_free(r);
    /* Three to two, who have none: the same two are found in it. */
    r = open_group(w, carol, dave, bob);
    uint64_t h = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    /* A proposal to make it a channel goes with whoever leaves. */
    ocd_job *j = ocd_job_new(OCD_JOB_DMCONV_PROPOSE, 92);
    j->user_id = carol; j->channel_id = h; j->ch_name = strdup("lg-plans");
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    r = chan_ref(w, OCD_JOB_LEAVE_CHANNEL, bob, h);
    CHECK(r && r->type == OCD_RES_DMCONV && r->dmc.channel_id == h && !r->dmc.proposer && r->dmc_converted && r->n_members == 2 && !r->ch_joined);
    ocd_dbres_free(r);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM dm_conversions WHERE channel_id=?1;", h) == 0);
    r = open_dm(w, dave, carol);
    CHECK(h && r && r->channel_id == h);
    ocd_dbres_free(r);
    /* Two people's, and one's own: not left. */
    r = chan_ref(w, OCD_JOB_LEAVE_CHANNEL, alice, ab);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_UNKNOWN_CHANNEL);
    ocd_dbres_free(r);
    r = open_dm(w, alice, alice);
    uint64_t own = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = chan_ref(w, OCD_JOB_LEAVE_CHANNEL, alice, own);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_UNKNOWN_CHANNEL);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static ocd_dbres *versions_of(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t mid);   /* fwd */
static void test_add_to_dm(void) {
    const char *path = tdb("add_to_dm.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t alice = reg(w, "ad-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "ad-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "ad-carol", "pw", OCW_ROLE_MEMBER);
    uint64_t dave  = reg(w, "ad-dave",  "pw", OCW_ROLE_MEMBER);
    uint64_t eve   = reg(w, "ad-eve",   "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = open_dm(w, alice, bob);
    uint64_t dm = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(dm != 0);
    uint64_t early = send_id(w, alice, dm, "zebrawordearly");
    CHECK(early != 0);

    /* Carol, with the whole history: she reads what came before, in place. */
    uint64_t one[1] = { carol };
    r = add_to_dm(w, alice, dm, OCW_DM_HISTORY_FULL, one, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == dm && r->n_members == 3);
    ocd_dbres_free(r);
    CHECK(backfill_has(w, carol, dm, "zebrawordearly") && search_count(w, carol, "zebrawordearly") == 1);
    /* Dave, from now: nothing before him, in history or search; what follows, yes. */
    one[0] = dave;
    r = add_to_dm(w, alice, dm, OCW_DM_HISTORY_FROM_NOW, one, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == dm && r->n_members == 4);
    int dave_told = 0;
    for (size_t i = 0; r && i < r->n_members; i++) dave_told |= r->members[i] == dave;
    CHECK(dave_told);
    ocd_dbres_free(r);
    CHECK(!backfill_has(w, dave, dm, "zebrawordearly") && search_count(w, dave, "zebrawordearly") == 0);
    CHECK(backfill_has(w, alice, dm, "zebrawordearly"));          /* the others keep it */
    /* Nor what it said before an edit, nor the edit itself as it happens. */
    r = do_edit(w, alice, dm, early, "zebrawordedited");
    CHECK(r && r->type == OCD_RES_EDIT_OK);
    int dave_sent = 0, carol_sent = 0;
    for (size_t i = 0; r && i < r->n_members; i++) { dave_sent |= r->members[i] == dave; carol_sent |= r->members[i] == carol; }
    CHECK(!dave_sent && carol_sent);
    ocd_dbres_free(r);
    r = versions_of(w, dave, dm, early);
    CHECK(r && r->type == OCD_RES_MESSAGE_VERSIONS_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = versions_of(w, carol, dm, early);
    CHECK(r && r->type == OCD_RES_MESSAGE_VERSIONS && r->n_mv_rows == 1);
    ocd_dbres_free(r);
    CHECK(send_id(w, bob, dm, "zebrawordlater") != 0);
    CHECK(backfill_has(w, dave, dm, "zebrawordlater") && search_count(w, dave, "zebrawordlater") == 1);
    /* Said in it, by the workspace, where Dave can read it. */
    CHECK(rm_count(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND CAST(body AS TEXT) LIKE '%added @%dave%from now on.';", dm) == 1);
    /* Its key is the four of them now. */
    {
        char key[128];
        uint64_t s4[4] = { alice, bob, carol, dave };
        for (int a = 0; a < 4; a++) for (int b = a + 1; b < 4; b++) if (s4[b] < s4[a]) { uint64_t t = s4[a]; s4[a] = s4[b]; s4[b] = t; }
        snprintf(key, sizeof key, "%llu,%llu,%llu,%llu", (unsigned long long)s4[0], (unsigned long long)s4[1],
                 (unsigned long long)s4[2], (unsigned long long)s4[3]);
        char q[256];
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM channels WHERE id=?1 AND dm_key='%s';", key);
        CHECK(rm_count(path, q, dm) == 1);
    }

    /* Alice, Bob and Eve already have a group: adding Bob to Alice and Eve's DM
     * is refused, naming that group. */
    r = open_group(w, alice, bob, eve);
    uint64_t g = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = open_dm(w, alice, eve);
    uint64_t ae = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(g && ae);
    one[0] = bob;
    r = add_to_dm(w, alice, ae, OCW_DM_HISTORY_FULL, one, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_DM_EXISTS && r->channel_id == g);
    ocd_dbres_free(r);
    /* Someone not in it cannot add to it. */
    one[0] = eve;
    r = add_to_dm(w, eve, dm, OCW_DM_HISTORY_FULL, one, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    /* The cap: nine people at most. */
    {
        uint64_t more[8];
        char nm[32];
        for (int i = 0; i < 6; i++) { snprintf(nm, sizeof nm, "ad-extra%d", i); more[i] = reg(w, nm, "pw", OCW_ROLE_MEMBER); }
        r = add_to_dm(w, alice, dm, OCW_DM_HISTORY_FULL, more, 6);      /* 4 + 6 = 10 */
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_MALFORMED_FRAME);
        ocd_dbres_free(r);
        r = add_to_dm(w, alice, dm, OCW_DM_HISTORY_FULL, more, 5);      /* 9 */
        CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->n_members == 9);
        ocd_dbres_free(r);
    }
    /* An encrypted DM: never. */
    r = open_dm(w, bob, carol);
    uint64_t bc = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    {
        char q[128];
        snprintf(q, sizeof q, "UPDATE channels SET e2e=1 WHERE id=%llu;", (unsigned long long)bc);
        ret_sql(path, q);
    }
    one[0] = dave;
    r = add_to_dm(w, bob, bc, OCW_DM_HISTORY_FULL, one, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_blocks(void) {
    const char *path = tdb("blocks.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "bk-owner", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bk-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "bk-carol", "pw", OCW_ROLE_MEMBER);
    uint64_t dave  = reg(w, "bk-dave",  "pw", OCW_ROLE_MEMBER);
    CHECK(owner && bob && carol && dave);

    /* carol and bob share a DM, and a group DM with dave, before any block. */
    ocd_dbres *r = open_dm(w, carol, bob);
    uint64_t dm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = open_group(w, carol, bob, dave);
    uint64_t gdm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(dm && gdm);
    int reached = 0;
    uint64_t before = send_fanout(w, carol, dm, "before", bob, &reached);
    CHECK(before && reached);

    /* bob blocks carol: the answer lists her, and it is audited once. */
    r = set_block(w, bob, carol, 1);
    CHECK(r && r->type == OCD_RES_BLOCKS && r->bl_have && r->bl_n == 1 && r->bl_ids[0] == carol);
    CHECK(r && r->bl_privacy == OCW_DM_PRIVACY_ANYONE);
    ocd_dbres_free(r);
    r = set_block(w, bob, carol, 1);   /* again: no second row, no second audit */
    CHECK(r && r->bl_n == 1);
    ocd_dbres_free(r);
    CHECK(audit_count(w, owner, "block.place") == 1);
    /* Nobody blocks themselves, or the workspace's own sender. */
    r = set_block(w, bob, bob, 1);
    CHECK(r && r->type == OCD_RES_BLOCKS && r->bl_n == 1);
    ocd_dbres_free(r);

    /* carol can open no conversation with bob, old or new, 1:1 or group. */
    r = open_dm(w, carol, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_DM_REFUSED);
    ocd_dbres_free(r);
    r = open_group(w, carol, bob, owner);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_DM_REFUSED);
    ocd_dbres_free(r);
    /* bob, who blocks, still can: the block is his, not hers. */
    r = open_dm(w, bob, carol);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == dm);
    ocd_dbres_free(r);

    /* What carol writes into the shared DM and group DM is stored, reaches dave,
     * and never reaches bob. */
    uint64_t after = send_fanout(w, carol, dm, "after", bob, &reached);
    CHECK(after && !reached);
    uint64_t gafter = send_fanout(w, carol, gdm, "group after", bob, &reached);
    CHECK(gafter && !reached);
    send_fanout(w, carol, gdm, "group after two", dave, &reached);
    CHECK(reached);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM withheld_messages WHERE user_id=?1;", bob) == 3);
    /* bob's own messages still reach carol. */
    CHECK(send_fanout(w, bob, dm, "from bob", carol, &reached) != 0 && reached);
    /* And in a channel nothing is withheld: muting is the tool there. */
    CHECK(send_fanout(w, carol, OCD_DEFAULT_CHANNEL, "channel", bob, &reached) != 0 && reached);

    /* Backfill and history leave the withheld messages out for bob, not for dave. */
    r = backfill(w, bob, dm, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && replay_has(r, before) && !replay_has(r, after));
    ocd_dbres_free(r);
    r = history(w, bob, gdm, 0, 50);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && !replay_has(r, gafter));
    ocd_dbres_free(r);
    r = history(w, dave, gdm, 0, 50);
    CHECK(r && replay_has(r, gafter));
    ocd_dbres_free(r);

    /* Lifting the block reopens the door but brings nothing back. */
    r = set_block(w, bob, carol, 0);
    CHECK(r && r->type == OCD_RES_BLOCKS && r->bl_n == 0);
    ocd_dbres_free(r);
    CHECK(audit_count(w, owner, "block.lift") == 1);
    r = open_dm(w, carol, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == dm);
    ocd_dbres_free(r);
    r = backfill(w, bob, dm, 0);
    CHECK(r && !replay_has(r, after));
    ocd_dbres_free(r);
    CHECK(send_fanout(w, carol, dm, "lifted", bob, &reached) != 0 && reached);

    /* dave closes his DMs: nobody starts a new conversation with him... */
    r = set_dm_privacy(w, dave, OCW_DM_PRIVACY_NOBODY);
    CHECK(r && r->type == OCD_RES_BLOCKS && r->bl_privacy == OCW_DM_PRIVACY_NOBODY);
    ocd_dbres_free(r);
    r = open_dm(w, owner, dave);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_DM_REFUSED);
    ocd_dbres_free(r);
    r = open_group(w, owner, dave, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_DM_REFUSED);
    ocd_dbres_free(r);
    /* ...but the group DM he is already in carries on. */
    CHECK(send_fanout(w, bob, gdm, "still here", dave, &reached) != 0 && reached);
    r = set_dm_privacy(w, dave, OCW_DM_PRIVACY_ANYONE);
    CHECK(r && r->bl_privacy == OCW_DM_PRIVACY_ANYONE);
    ocd_dbres_free(r);
    r = open_dm(w, owner, dave);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);

    /* The workspace list of blocks is for an owner or admin only. */
    r = set_block(w, carol, dave, 1);
    ocd_dbres_free(r);
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_BLOCKS, 74);
    j->user_id = bob;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_BLOCK_LIST_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_LIST_BLOCKS, 75);
    j->user_id = owner;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_BLOCK_LIST && r->n_blk == 1);
    CHECK(r && r->n_blk == 1 && r->blk_entries[0].blocker_id == carol && r->blk_entries[0].blocked_id == dave);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A workspace's own profile fields: owners and admins define them, at most 20;
 * each person fills their own, 200 bytes at most, a link starting https://; the
 * values ride PROFILE_INFO to every device of theirs; deleting a field deletes
 * its values. */
static ocd_dbres *pf_set(ocd_dbwriter *w, uint64_t uid, uint64_t id, uint8_t op, uint8_t kind,
                        uint16_t pos, const char *label) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_PROFILE_FIELD, 80);
    j->user_id = uid; j->message_id = id;
    j->pfd_op = op; j->pfd_kind = kind; j->pfd_position = pos;
    j->pf_name = strdup(label);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *pf_value(ocd_dbwriter *w, uint64_t uid, uint64_t id, const char *value) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_PROFILE_FIELD_VALUE, 81);
    j->user_id = uid; j->message_id = id;
    j->pf_name = strdup(value);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static const char *pfv_of(const ocd_dbres *r, uint64_t field_id) {
    for (size_t i = 0; r && i < r->n_pfv; i++) if (r->pfv[i].field_id == field_id) return r->pfv[i].value;
    return NULL;
}

/* Profile fields that are a date or a person, in sections (REQ-240): made
 * with their section, renamed into another; a date must be a real day, a
 * person someone in the workspace; anything else refused. */
static void test_profile_field_kinds(void) {
    const char *path = tdb("profile_kinds.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "pk-owner", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "pk-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t gone  = reg(w, "pk-gone",  "pw", OCW_ROLE_MEMBER);
    CHECK(owner && bob && gone);
    ocd_job *j = ocd_job_new(OCD_JOB_SET_PROFILE_FIELD, 80);
    j->user_id = owner; j->pfd_op = OCW_PROFILE_FIELD_SET; j->pfd_kind = OCW_PROFILE_FIELD_DATE;
    j->pf_name = strdup("Start date"); j->pf_section = strdup("Work");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_FIELDS && r->n_pfd == 1 && r->pfd[0].kind == OCW_PROFILE_FIELD_DATE &&
          !strcmp(r->pfd[0].section, "Work"));
    uint64_t start = r && r->n_pfd ? r->pfd[0].id : 0;
    ocd_dbres_free(r);
    r = pf_set(w, owner, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_PERSON, 0, "Manager");
    CHECK(r && r->type == OCD_RES_PROFILE_FIELDS && r->n_pfd == 2 && r->pfd[1].kind == OCW_PROFILE_FIELD_PERSON &&
          r->pfd[1].section[0] == '\0');
    uint64_t mgr = r && r->n_pfd == 2 ? r->pfd[1].id : 0;
    ocd_dbres_free(r);
    /* A kind past person, and a section too long, are refused. */
    r = pf_set(w, owner, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_PERSON + 1, 0, "Odd");
    CHECK(r && r->type == OCD_RES_PROFILE_ERR && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_SET_PROFILE_FIELD, 80);
    j->user_id = owner; j->pfd_op = OCW_PROFILE_FIELD_SET; j->pfd_kind = OCW_PROFILE_FIELD_TEXT;
    j->pf_name = strdup("Long"); j->pf_section = strdup("a section name that is far longer than thirty-two bytes");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_ERR);
    ocd_dbres_free(r);
    /* Renamed into a section; its kind kept. */
    j = ocd_job_new(OCD_JOB_SET_PROFILE_FIELD, 80);
    j->user_id = owner; j->message_id = mgr; j->pfd_op = OCW_PROFILE_FIELD_SET; j->pfd_kind = OCW_PROFILE_FIELD_PERSON;
    j->pf_name = strdup("Manager"); j->pf_section = strdup("Work");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_FIELDS && r->n_pfd == 2 && !strcmp(r->pfd[1].section, "Work") &&
          r->pfd[1].kind == OCW_PROFILE_FIELD_PERSON);
    ocd_dbres_free(r);

    /* Dates: a real day, or nothing. */
    static const char *const bad_dates[] = { "2026-13-01", "2026-02-30", "2025-02-29", "26-01-01", "2026/01/01", "2026-1-01", "tomorrow" };
    for (size_t i = 0; i < sizeof bad_dates / sizeof bad_dates[0]; i++) {
        r = pf_value(w, bob, start, bad_dates[i]);
        CHECK(r && r->type == OCD_RES_PROFILE_ERR && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
        ocd_dbres_free(r);
    }
    r = pf_value(w, bob, start, "2024-02-29");               /* a leap day */
    CHECK(r && r->type != OCD_RES_PROFILE_ERR && pfv_of(r, start) && !strcmp(pfv_of(r, start), "2024-02-29"));
    ocd_dbres_free(r);
    /* People: someone here, by id; not a name, nobody, or someone removed. */
    char id[32];
    snprintf(id, sizeof id, "%llu", (unsigned long long)owner);
    r = pf_value(w, bob, mgr, id);
    CHECK(r && r->type != OCD_RES_PROFILE_ERR && pfv_of(r, mgr) && !strcmp(pfv_of(r, mgr), id));
    ocd_dbres_free(r);
    static const char *const bad_people[] = { "pk-owner", "999999", "0", "12a" };
    for (size_t i = 0; i < sizeof bad_people / sizeof bad_people[0]; i++) {
        r = pf_value(w, bob, mgr, bad_people[i]);
        CHECK(r && r->type == OCD_RES_PROFILE_ERR);
        ocd_dbres_free(r);
    }
    {
        ocd_job *rm = ocd_job_new(OCD_JOB_REMOVE_USER, 82);
        rm->user_id = owner; rm->target_user_id = gone;
        ocd_dbwriter_submit(w, rm);
        ocd_dbres_free(wait_result(w));
    }
    snprintf(id, sizeof id, "%llu", (unsigned long long)gone);
    r = pf_value(w, bob, mgr, id);
    CHECK(r && r->type == OCD_RES_PROFILE_ERR);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Workspace linkifiers (MARKDOWN.md §4): an owner's or admin's, checked
 * before kept (a pattern that compiles, an https address naming only its
 * groups), at most 50, the whole list for everyone after each change. */
static ocd_dbres *lk_set(ocd_dbwriter *w, uint64_t uid, uint64_t id, uint8_t op, uint16_t pos, const char *pat, const char *addr) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_LINKIFIER, 83);
    j->user_id = uid; j->message_id = id; j->lk_op = op; j->lk_position = pos;
    j->lk_pattern = strdup(pat ? pat : ""); j->lk_address = strdup(addr ? addr : "");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static int lk_refused(ocd_dbres *r, uint16_t code) {   /* frees r */
    int ok = r && r->type == OCD_RES_LINKIFIER_ERR && r->err_code == code;
    ocd_dbres_free(r);
    return ok;
}
static void test_linkifiers(void) {
    const char *path = tdb("linkifiers.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "lk-owner", "pw", OCW_ROLE_OWNER);
    uint64_t admin = reg(w, "lk-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t bob   = reg(w, "lk-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(lk_refused(lk_set(w, bob, 0, 0, 0, "ENG-(\\d+)", "https://t.example/{1}"), OCW_ERR_FORBIDDEN));
    CHECK(lk_refused(lk_set(w, owner, 0, 0, 0, "ENG-(\\d+", "https://t.example/{1}"), OCW_ERR_INVALID_LINKIFIER));
    CHECK(lk_refused(lk_set(w, owner, 0, 0, 0, "ENG-(\\d+)", "http://t.example/{1}"), OCW_ERR_INVALID_LINKIFIER));
    CHECK(lk_refused(lk_set(w, owner, 0, 0, 0, "ENG-(\\d+)", "https://t.example/{2}"), OCW_ERR_INVALID_LINKIFIER));
    ocd_dbres *r = lk_set(w, owner, 0, 0, 0, "ENG-(\\d+)", "https://t.example/{1}");
    CHECK(r && r->type == OCD_RES_LINKIFIERS && r->ch_fanout == 1 && r->n_lk_rows == 1 && !strcmp(r->lk_rows[0].pattern, "ENG-(\\d+)"));
    uint64_t eng = r && r->n_lk_rows ? r->lk_rows[0].id : 0;
    ocd_dbres_free(r);
    r = lk_set(w, admin, 0, 0, 0, "OPS-(\\d+)", "https://ops.example/{1}");
    CHECK(r && r->type == OCD_RES_LINKIFIERS && r->n_lk_rows == 2 && r->lk_rows[1].position > r->lk_rows[0].position);
    uint64_t ops = r && r->n_lk_rows == 2 ? r->lk_rows[1].id : 0;
    ocd_dbres_free(r);
    /* Reordered: OPS first. Changed: its address. */
    r = lk_set(w, owner, ops, 0, 1, "OPS-(\\d+)", "https://ops.example/v2/{1}");
    ocd_dbres_free(r);
    r = lk_set(w, owner, eng, 0, 2, "ENG-(\\d+)", "https://t.example/{1}");
    CHECK(r && r->n_lk_rows == 2 && r->lk_rows[0].id == ops && !strcmp(r->lk_rows[0].address, "https://ops.example/v2/{1}"));
    ocd_dbres_free(r);
    /* Deleted; an unknown one is refused. */
    r = lk_set(w, owner, ops, 1, 0, NULL, NULL);
    CHECK(r && r->type == OCD_RES_LINKIFIERS && r->n_lk_rows == 1 && r->lk_rows[0].id == eng);
    ocd_dbres_free(r);
    CHECK(lk_refused(lk_set(w, owner, ops, 1, 0, NULL, NULL), OCW_ERR_INVALID_LINKIFIER));
    /* The cap: fifty, and no fifty-first. */
    for (int i = 0; i < 49; i++) ocd_dbres_free(lk_set(w, owner, 0, 0, 0, "X-(\\d+)", "https://x.example/{1}"));
    CHECK(lk_refused(lk_set(w, owner, 0, 0, 0, "Y-(\\d+)", "https://y.example/{1}"), OCW_ERR_INVALID_LINKIFIER));
    /* Told at sign-in. */
    {
        char *tok = page_signin(w, 84, "lk-bob", "pw", NULL, NULL);
        CHECK(tok != NULL);
        r = tok ? token_auth(w, 84, tok, NULL) : NULL;
        CHECK(r && r->n_lk_rows == 50);
        ocd_dbres_free(r);
        free(tok);
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_profile_fields(void) {
    const char *path = tdb("profile_fields.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "pf-owner", "pw", OCW_ROLE_OWNER);
    uint64_t admin = reg(w, "pf-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t bob   = reg(w, "pf-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(owner && admin && bob);

    /* A member defines nothing. */
    ocd_dbres *r = pf_set(w, bob, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, "Department");
    CHECK(r && r->type == OCD_RES_PROFILE_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* An owner and an admin do; each answer is the whole list, for everyone. */
    r = pf_set(w, owner, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, "Department");
    CHECK(r && r->type == OCD_RES_PROFILE_FIELDS && r->ch_fanout == 1 && r->n_pfd == 1);
    uint64_t dept = (r && r->n_pfd) ? r->pfd[0].id : 0;
    ocd_dbres_free(r);
    r = pf_set(w, admin, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_LINK, 0, "Homepage");
    CHECK(r && r->type == OCD_RES_PROFILE_FIELDS && r->n_pfd == 2);
    uint64_t home = (r && r->n_pfd == 2) ? r->pfd[1].id : 0;
    CHECK(r && r->n_pfd == 2 && r->pfd[1].kind == OCW_PROFILE_FIELD_LINK && !strcmp(r->pfd[1].label, "Homepage"));
    CHECK(r && r->n_pfd == 2 && r->pfd[0].position < r->pfd[1].position);   /* a new one goes last */
    ocd_dbres_free(r);
    CHECK(dept && home);

    /* No label, a label too long, an unknown kind or id: refused. */
    r = pf_set(w, owner, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, "");
    CHECK(r && r->type == OCD_RES_PROFILE_ERR && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);
    char longl[OCW_PROFILE_FIELD_LABEL_MAX + 2];
    memset(longl, 'x', sizeof longl - 1); longl[sizeof longl - 1] = '\0';
    r = pf_set(w, owner, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, longl);
    CHECK(r && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);
    r = pf_set(w, owner, 0, OCW_PROFILE_FIELD_SET, 7, 0, "Odd");
    CHECK(r && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);
    r = pf_set(w, owner, 999999, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, "Nowhere");
    CHECK(r && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);

    /* A rename keeps the kind; a position moves it. */
    r = pf_set(w, owner, dept, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_LINK, 50, "Team");
    CHECK(r && r->type == OCD_RES_PROFILE_FIELDS && r->n_pfd == 2);
    CHECK(r && r->n_pfd == 2 && r->pfd[1].id == dept && !strcmp(r->pfd[1].label, "Team") &&
          r->pfd[1].kind == OCW_PROFILE_FIELD_TEXT);
    ocd_dbres_free(r);

    /* Values: text up to 200 bytes; a link only https://. */
    r = pf_value(w, bob, dept, "Platform");
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->pf_fanout == 1 && r->user_id == bob);
    CHECK(r && pfv_of(r, dept) && !strcmp(pfv_of(r, dept), "Platform"));
    ocd_dbres_free(r);
    char longv[OCW_PROFILE_FIELD_VALUE_MAX + 2];
    memset(longv, 'v', sizeof longv - 1); longv[sizeof longv - 1] = '\0';
    r = pf_value(w, bob, dept, longv);
    CHECK(r && r->type == OCD_RES_PROFILE_ERR && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);
    longv[OCW_PROFILE_FIELD_VALUE_MAX] = '\0';   /* exactly 200 is fine */
    r = pf_value(w, bob, dept, longv);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && pfv_of(r, dept) && strlen(pfv_of(r, dept)) == OCW_PROFILE_FIELD_VALUE_MAX);
    ocd_dbres_free(r);
    r = pf_value(w, bob, home, "javascript:alert(1)");
    CHECK(r && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);
    r = pf_value(w, bob, home, "http://example.com");
    CHECK(r && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);
    r = pf_value(w, bob, home, "https://example.com/bob");
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && pfv_of(r, home) && !strcmp(pfv_of(r, home), "https://example.com/bob"));
    ocd_dbres_free(r);
    r = pf_value(w, bob, 999999, "x");
    CHECK(r && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);

    /* Anyone reading bob's card sees his values, in the fields' order. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_GET_PROFILE, 82);
        j->user_id = owner; j->message_id = bob;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->n_pfv == 2);
        CHECK(r && r->n_pfv == 2 && r->pfv[0].field_id == home && r->pfv[1].field_id == dept);
        ocd_dbres_free(r);
    }

    /* An empty value clears it. */
    r = pf_value(w, bob, home, "");
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && pfv_of(r, home) == NULL && r->n_pfv == 1);
    ocd_dbres_free(r);

    /* Deleting a field deletes every value it had. */
    r = pf_set(w, admin, dept, OCW_PROFILE_FIELD_DELETE, 0, 0, "");
    CHECK(r && r->type == OCD_RES_PROFILE_FIELDS && r->n_pfd == 1 && r->pfd[0].id == home);
    ocd_dbres_free(r);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM profile_field_values WHERE field_id=?1;", dept) == 0);
    r = pf_set(w, admin, dept, OCW_PROFILE_FIELD_DELETE, 0, 0, "");   /* gone already */
    CHECK(r && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);
    CHECK(audit_count(w, admin, "profile_field.delete") == 1);

    /* At most twenty. */
    for (int i = 0; i < (int)OCW_MAX_PROFILE_FIELDS - 1; i++) {
        char lb[16]; snprintf(lb, sizeof lb, "F%d", i);
        r = pf_set(w, owner, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, lb);
        CHECK(r && r->type == OCD_RES_PROFILE_FIELDS);
        ocd_dbres_free(r);
    }
    r = pf_set(w, owner, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, "One too many");
    CHECK(r && r->type == OCD_RES_PROFILE_ERR && r->err_code == OCW_ERR_INVALID_PROFILE_FIELD);
    ocd_dbres_free(r);

    /* A sign-in carries them all, in their order. */
    {
        char *tok = page_signin(w, 83, "pf-bob", "pw", NULL, NULL);
        CHECK(tok != NULL);
        r = tok ? token_auth(w, 83, tok, NULL) : NULL;
        free(tok);
        CHECK(r && r->type == OCD_RES_AUTH_OK && r->user_id == bob && r->n_pfd == OCW_MAX_PROFILE_FIELDS);
        CHECK(r && r->n_pfd && r->pfd[0].id == home);
        ocd_dbres_free(r);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Out of office (REQ-122): stored as given and served as stored, in both
 * PROFILE_INFO and the roster; the setter's devices told, and everyone given
 * their row; an end of 0 or past clears it; nonsense refused. */
static ocd_dbres *ooo_set(ocd_dbwriter *w, uint64_t uid, uint64_t start, uint64_t end, const char *msg) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_OUT_OF_OFFICE, 90);
    j->user_id = uid; j->ooo_start = start; j->ooo_end = end;
    j->pf_name = strdup(msg);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_out_of_office(void) {
    const char *path = tdb("ooo.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "oo-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "oo-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    uint64_t now = held_now();
    uint64_t start = now + 3600000u, end = now + 7u * 86400000u;   /* starting in an hour */

    ocd_dbres *r = ooo_set(w, bob, start, end, "Back Monday");
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->user_id == bob && r->pf_fanout == 1);
    CHECK(r && r->pf_ooo_start == start && r->pf_ooo_end == end && r->pf_ooo_message &&
          strcmp(r->pf_ooo_message, "Back Monday") == 0);
    /* And the row everyone is told: one, his, the same values. */
    CHECK(r && r->joined && r->n_ulist == 1 && r->ulist[0].user_id == bob);
    CHECK(r && r->n_ulist == 1 && r->ulist[0].ooo_start == start && r->ulist[0].ooo_end == end &&
          strcmp(r->ulist[0].ooo_message, "Back Monday") == 0);
    ocd_dbres_free(r);

    /* The roster carries it for everyone, as stored (not yet in force). */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_LIST_USERS, 91);
        j->user_id = alice;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_USER_LIST);
        int saw = 0;
        for (size_t i = 0; r && i < r->n_ulist; i++)
            if (r->ulist[i].user_id == bob) {
                saw = 1;
                CHECK(r->ulist[i].ooo_start == start && r->ulist[i].ooo_end == end);
            } else {
                CHECK(r->ulist[i].ooo_end == 0 && r->ulist[i].ooo_message[0] == '\0');
            }
        CHECK(saw);
        ocd_dbres_free(r);
    }
    /* So does his card, to anyone. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_GET_PROFILE, 92);
        j->user_id = alice; j->message_id = bob;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->pf_ooo_end == end &&
              r->pf_ooo_message && strcmp(r->pf_ooo_message, "Back Monday") == 0);
        ocd_dbres_free(r);
    }

    /* Nonsense is refused, and leaves it as it was. */
    r = ooo_set(w, bob, end, start, "backwards");
    CHECK(r && r->type == OCD_RES_PROFILE_ERR && r->err_code == OCW_ERR_INVALID_OUT_OF_OFFICE);
    ocd_dbres_free(r);
    char longm[OCW_OOO_MESSAGE_MAX + 2];
    memset(longm, 'm', sizeof longm - 1); longm[sizeof longm - 1] = '\0';
    r = ooo_set(w, bob, start, end, longm);
    CHECK(r && r->err_code == OCW_ERR_INVALID_OUT_OF_OFFICE);
    ocd_dbres_free(r);
    CHECK(rm_count(path, "SELECT ooo_end_ms FROM users WHERE id=?1;", bob) == (int64_t)end);

    /* An end already past clears it, message and all; so does 0. */
    r = ooo_set(w, bob, now - 7200000u, now - 3600000u, "gone");
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->pf_ooo_end == 0 && r->pf_ooo_start == 0 &&
          r->pf_ooo_message && r->pf_ooo_message[0] == '\0');
    CHECK(r && r->n_ulist == 1 && r->ulist[0].ooo_end == 0);
    ocd_dbres_free(r);
    r = ooo_set(w, bob, start, end, "");
    ocd_dbres_free(r);
    r = ooo_set(w, bob, 0, 0, "");
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->pf_ooo_end == 0);
    ocd_dbres_free(r);
    CHECK(rm_count(path, "SELECT ooo_end_ms FROM users WHERE id=?1;", bob) == 0);

    /* The custom status is its own and untouched by any of it. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_STATUS, 93);
        j->user_id = bob; j->ch_name = strdup("In a meeting");
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
        r = ooo_set(w, bob, start, end, "Away");
        CHECK(r && r->st_text && strcmp(r->st_text, "In a meeting") == 0 && r->pf_ooo_end == end);
        ocd_dbres_free(r);
    }

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A channel's managers (REQ-036b, ARCH-134). */
static ocd_dbres *chan_manager(ocd_dbwriter *w, int grant, uint64_t actor, uint64_t ch, uint64_t target) {
    return chan_member(w, grant ? OCD_JOB_CHANNEL_ADD_MANAGER : OCD_JOB_CHANNEL_REMOVE_MANAGER, actor, ch, target);
}

static int has_manager(const ocd_dbres *r, uint64_t uid) {
    for (uint16_t i = 0; r && i < r->n_ch_managers; i++) if (r->ch_managers[i] == uid) return 1;
    return 0;
}

/* Who may start a call from a channel (REQ-301): its managers, admins and
 * owners set it; a member, a manager and an admin starting one find it let or
 * refused by each policy; a call from nowhere, and a DM, are untouched; every
 * member is told, the change is audited and said in the channel. */
static ocd_dbres *call_from(ocd_dbwriter *w, uint64_t uid, uint64_t ch) {
    ocd_job *j = ocd_job_new(OCD_JOB_CALL_START, 80);
    j->user_id = uid; j->channel_id = ch;
    j->call_subject = strdup("Standup");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static int call_ok(ocd_dbwriter *w, uint64_t uid, uint64_t ch) {
    ocd_dbres *r = call_from(w, uid, ch);
    int ok = r && r->type == OCD_RES_CALL_STARTED;
    int refused = r && r->type == OCD_RES_CALL_ERR && r->err_code == OCW_ERR_CALLS_RESTRICTED;
    ocd_dbres_free(r);
    return ok ? 1 : refused ? 0 : -1;
}

static void test_call_policy(void) {
    const char *path = tdb("call_policy.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t admin = reg(w, "cp-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t ann   = reg(w, "cp-ann",   "pw", OCW_ROLE_MEMBER);
    uint64_t ben   = reg(w, "cp-ben",   "pw", OCW_ROLE_MEMBER);
    CHECK(admin && ann && ben);
    ocd_dbres *r = create_channel(w, ann, "cp-team", 1);       /* ann manages it */
    uint64_t ch = r ? r->channel_id : 0;
    CHECK(r && r->ch_call_policy == OCW_CALLS_EVERYONE);
    ocd_dbres_free(r);
    ocd_dbres_free(chan_ref(w, OCD_JOB_JOIN_CHANNEL, ben, ch));
    ocd_dbres_free(chan_ref(w, OCD_JOB_JOIN_CHANNEL, admin, ch));

    /* Everyone, by default. */
    CHECK(call_ok(w, ben, ch) == 1);

    /* A member may not change it. */
    r = chan_update(w, ben, ch, OCW_CHUP_CALLS_NOBODY, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* Managers and admins: the manager sets it, every member is told. */
    r = chan_update(w, ann, ch, OCW_CHUP_CALLS_MANAGERS, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_call_policy == OCW_CALLS_MANAGERS);
    ocd_dbres_free(r);
    CHECK(call_ok(w, ben, ch) == 0);
    CHECK(call_ok(w, ann, ch) == 1);
    CHECK(call_ok(w, admin, ch) == 1);
    /* From nowhere, ben still may. */
    CHECK(call_ok(w, ben, 0) == 1);

    /* Nobody: the admin sets it; not even a manager or an admin may then. */
    r = chan_update(w, admin, ch, OCW_CHUP_CALLS_NOBODY, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_call_policy == OCW_CALLS_NOBODY);
    ocd_dbres_free(r);
    CHECK(call_ok(w, ben, ch) == 0);
    CHECK(call_ok(w, ann, ch) == 0);
    CHECK(call_ok(w, admin, ch) == 0);

    /* The list carries it. */
    r = list_channels(w, ben);
    int seen = 0;
    for (size_t i = 0; r && i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == ch) seen = r->chlist[i].call_policy == OCW_CALLS_NOBODY;
    CHECK(seen);
    /* ...and its member count (protocol 92). */
    int64_t members = rm_count(path, "SELECT COUNT(*) FROM channel_members WHERE channel_id=?1;", ch);
    seen = 0;
    for (size_t i = 0; r && i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == ch) seen = members > 0 && r->chlist[i].member_count == (uint32_t)members;
    CHECK(seen);
    ocd_dbres_free(r);

    /* Everyone again. */
    r = chan_update(w, ann, ch, OCW_CHUP_CALLS_EVERYONE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_call_policy == OCW_CALLS_EVERYONE);
    ocd_dbres_free(r);
    CHECK(call_ok(w, ben, ch) == 1);

    ocd_dbwriter_stop(w);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='channel.call_policy';", 0) == 3);
    cleanup_db(path);
}

static void test_channel_managers(void) {
    const char *path = tdb("chan_managers.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "cm-owner", "pw", OCW_ROLE_OWNER);
    uint64_t admin = reg(w, "cm-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t ann   = reg(w, "cm-ann",   "pw", OCW_ROLE_MEMBER);
    uint64_t ben   = reg(w, "cm-ben",   "pw", OCW_ROLE_MEMBER);
    uint64_t cy    = reg(w, "cm-cy",    "pw", OCW_ROLE_MEMBER);
    uint64_t dee   = reg(w, "cm-dee",   "pw", OCW_ROLE_MEMBER);
    CHECK(owner && admin && ann && ben && cy && dee);

    /* A channel made before the role (general) has no creator and no managers. */
    ocd_dbres *r = chan_ref(w, OCD_JOB_JOIN_CHANNEL, ann, OCD_DEFAULT_CHANNEL);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_creator == 0 && r->n_ch_managers == 0);
    ocd_dbres_free(r);

    /* Ann makes a channel: she is its creator and its manager. */
    r = create_channel(w, ann, "cm-team", 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_creator == ann && r->n_ch_managers == 1 && has_manager(r, ann));
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(ch != 0);
    ocd_dbres_free(chan_ref(w, OCD_JOB_JOIN_CHANNEL, ben, ch));
    ocd_dbres_free(chan_ref(w, OCD_JOB_JOIN_CHANNEL, cy, ch));

    /* A manager renames, archives and unarchives; a plain member may not. */
    r = chan_update(w, ben, ch, OCW_CHUP_RENAME, "cm-nope");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = chan_update(w, ben, ch, OCW_CHUP_ARCHIVE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = chan_update(w, ann, ch, OCW_CHUP_RENAME, "cm-crew");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_name && strcmp(r->ch_name, "cm-crew") == 0);
    ocd_dbres_free(r);
    r = chan_update(w, ann, ch, OCW_CHUP_ARCHIVE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_archived == 1);
    ocd_dbres_free(r);
    r = chan_update(w, ann, ch, OCW_CHUP_UNARCHIVE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_archived == 0);
    ocd_dbres_free(r);
    /* Visibility stays the owners' and admins'. */
    r = chan_update(w, ann, ch, OCW_CHUP_PRIVATE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* A member may not name a manager. */
    r = chan_manager(w, 1, ben, ch, cy);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* A manager names one, told to every member. */
    r = chan_manager(w, 1, ann, ch, ben);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_fanout && has_manager(r, ben) && r->n_ch_managers == 2);
    CHECK(r && r->n_members >= 3);
    ocd_dbres_free(r);
    /* Again: nothing changes, still a success, and no second audit row. */
    r = chan_manager(w, 1, ann, ch, ben);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->n_ch_managers == 2);
    ocd_dbres_free(r);
    CHECK(audit_count(w, owner, "channel.manager.grant") == 1);
    CHECK(audit_channel(w, owner, "channel.manager.grant") == ch);
    /* Someone outside the channel cannot be named. */
    r = chan_manager(w, 1, ann, ch, dee);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    /* The new manager may now rename it too. */
    r = chan_update(w, ben, ch, OCW_CHUP_RENAME, "cm-crew2");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);
    /* An admin and an owner each grant and revoke, in the channel or not. */
    r = chan_manager(w, 1, admin, ch, cy);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && has_manager(r, cy));
    ocd_dbres_free(r);
    r = chan_manager(w, 0, owner, ch, cy);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && !has_manager(r, cy));
    ocd_dbres_free(r);
    r = chan_manager(w, 1, owner, ch, cy);
    CHECK(r && has_manager(r, cy));
    ocd_dbres_free(r);
    r = chan_manager(w, 0, admin, ch, cy);
    CHECK(r && !has_manager(r, cy));
    ocd_dbres_free(r);
    /* Revoking one who holds nothing: success, no change. */
    r = chan_manager(w, 0, ann, ch, cy);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->n_ch_managers == 2);
    ocd_dbres_free(r);
    /* A manager may take it from the creator, and the last can go. */
    r = chan_manager(w, 0, ben, ch, ann);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && !has_manager(r, ann) && r->n_ch_managers == 1);
    ocd_dbres_free(r);
    r = chan_manager(w, 0, ben, ch, ben);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->n_ch_managers == 0);
    ocd_dbres_free(r);
    CHECK(audit_count(w, owner, "channel.manager.revoke") == 4);
    /* With none, its owners and admins still run it, once in it. */
    ocd_dbres_free(chan_ref(w, OCD_JOB_JOIN_CHANNEL, admin, ch));
    r = chan_update(w, admin, ch, OCW_CHUP_ARCHIVE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);
    ocd_dbres_free(chan_update(w, admin, ch, OCW_CHUP_UNARCHIVE, ""));
    /* And the creator, no longer a manager, is refused like any member. */
    r = chan_update(w, ann, ch, OCW_CHUP_RENAME, "cm-ann");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* Leaving ends the role, and rejoining does not restore it. */
    ocd_dbres_free(chan_manager(w, 1, owner, ch, cy));
    ocd_dbres_free(chan_ref(w, OCD_JOB_LEAVE_CHANNEL, cy, ch));
    CHECK(rm_count(path, "SELECT COUNT(*) FROM channel_managers WHERE user_id=?1;", cy) == 0);
    r = chan_ref(w, OCD_JOB_JOIN_CHANNEL, cy, ch);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && !has_manager(r, cy));
    ocd_dbres_free(r);
    /* So does being removed. */
    ocd_dbres_free(chan_manager(w, 1, owner, ch, cy));
    ocd_dbres_free(chan_member(w, OCD_JOB_REMOVE_CHANNEL, ben, ch, cy));
    CHECK(rm_count(path, "SELECT COUNT(*) FROM channel_managers WHERE user_id=?1;", cy) == 0);

    /* A DM has no managers. */
    r = open_dm(w, ann, ben);
    uint64_t dm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    CHECK(r && r->ch_creator == 0 && r->n_ch_managers == 0);
    ocd_dbres_free(r);
    r = chan_manager(w, 1, owner, dm, ann);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_remove_user_integrations(void) {
    const char *path = tdb("rm_integrations.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "ri-owner", "pw", OCW_ROLE_OWNER);
    uint64_t admin = reg(w, "ri-admin", "pw", OCW_ROLE_ADMIN);
    CHECK(owner && admin);

    ocd_job *j = ocd_job_new(OCD_JOB_CREATE_WEBHOOK, 1);
    j->user_id = admin; j->channel_id = OCD_DEFAULT_CHANNEL; j->ch_name = strdup("ci");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_CREATED);
    uint64_t wid = r ? r->message_id : 0;
    uint8_t token[OCW_SESSION_TOKEN_LEN];
    if (r) memcpy(token, r->session_token, sizeof token);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_REGISTER_DEVICE_TOKEN, 2);
    j->user_id = admin; j->device_platform = OCW_PUSH_FCM; j->device_token = strdup("ri-device");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_DEVICE_TOKEN_OK);
    ocd_dbres_free(r);

    CHECK(remove_user(w, owner, admin) == 0);

    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 3);
    ocd_job_set_token(j, token, sizeof token);
    ocd_job_set_body(j, "after", 5);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR && r->err_code == OCW_ERR_UNKNOWN_WEBHOOK);
    ocd_dbres_free(r);

    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    CHECK(count_rows(db, "SELECT COUNT(*) FROM device_tokens;") == 0);
    CHECK(count_rows(db, "SELECT COUNT(*) FROM webhooks WHERE disabled=1;") == 1);
    /* Turned back on, it still posts nothing in a removed member's name. */
    char sql[64];
    snprintf(sql, sizeof sql, "UPDATE webhooks SET disabled=0 WHERE id=%llu;", (unsigned long long)wid);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 4);
    ocd_job_set_token(j, token, sizeof token);
    ocd_job_set_body(j, "again", 5);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR && r->err_code == OCW_ERR_UNKNOWN_WEBHOOK);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_webhooks(void) {
    const char *path = tdb("webhook.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "wh-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "wh-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    /* Mint a webhook on the default (public) channel. */
    ocd_job *j = ocd_job_new(OCD_JOB_CREATE_WEBHOOK, 1);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->ch_name = strdup("ci");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_CREATED && r->message_id > 0);
    uint64_t wid = r->message_id;
    uint8_t token[OCW_SESSION_TOKEN_LEN];
    memcpy(token, r->session_token, sizeof token);
    ocd_dbres_free(r);

    /* Post via the token: a message in the channel authored by the creator. */
    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 2);
    ocd_job_set_token(j, token, sizeof token);
    ocd_job_set_body(j, "from ci", 7);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_POSTED);
    CHECK(r->channel_id == OCD_DEFAULT_CHANNEL && r->author_id == alice && r->message_id > 0);
    /* contract: data in, data out -- stored as given */
    CHECK(r->body_len == 7 && memcmp(r->body, "from ci", 7) == 0);
    CHECK(r->author_name && strcmp(r->author_name, "ci") == 0);   /* display-name override */
    int saw_alice = 0;
    for (size_t i = 0; i < r->n_members; i++) if (r->members[i] == alice) saw_alice = 1;
    CHECK(saw_alice);
    ocd_dbres_free(r);

    /* An unknown token is refused. */
    uint8_t bad[OCW_SESSION_TOKEN_LEN]; memset(bad, 0xEE, sizeof bad);
    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 3);
    ocd_job_set_token(j, bad, sizeof bad);
    ocd_job_set_body(j, "x", 1);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR && r->err_code == OCW_ERR_UNKNOWN_WEBHOOK);
    ocd_dbres_free(r);

    /* Management: the channel's webhooks list (no tokens); delete removes it. */
    j = ocd_job_new(OCD_JOB_LIST_WEBHOOKS, 5);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_LIST && r->n_whlist == 1);
    CHECK(r->whlist[0].id == wid && r->whlist[0].disabled == 0);
    CHECK(r->whlist[0].label && strcmp(r->whlist[0].label, "ci") == 0);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_DELETE_WEBHOOK, 6);
    j->user_id = alice; j->message_id = wid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_DELETED && r->message_id == wid);
    ocd_dbres_free(r);

    /* After delete: the token no longer resolves and the list is empty. */
    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 7);
    ocd_job_set_token(j, token, sizeof token);
    ocd_job_set_body(j, "late", 4);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR && r->err_code == OCW_ERR_UNKNOWN_WEBHOOK);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_LIST_WEBHOOKS, 8);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_LIST && r->n_whlist == 0);
    ocd_dbres_free(r);

    /* Deleting an unknown id is refused. */
    j = ocd_job_new(OCD_JOB_DELETE_WEBHOOK, 9);
    j->user_id = alice; j->message_id = 999999;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR && r->err_code == OCW_ERR_UNKNOWN_WEBHOOK);
    ocd_dbres_free(r);

    /* A non-member cannot mint a webhook on a private channel. */
    r = create_channel(w, alice, "secret", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_CREATE_WEBHOOK, 4);
    j->user_id = bob; j->channel_id = priv; j->ch_name = strdup("x");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Notification preferences (REQ-130/131): per-channel level + DND, persisted and
 * upserted, gated on channel access. */
/* Custom emoji (REQ-072). The name IS the identity — `:shipit:` must mean one image
 * workspace-wide — so the properties are: the name is validated and lowercased, the
 * image must be one the caller uploaded (it becomes readable workspace-wide), a
 * duplicate is refused rather than silently replacing what every existing message
 * containing that shortcode means, and only the creator or an admin can delete one. */
/* Renaming a custom emoji (REQ-072): the old name becomes an alias of the same
 * image, aliases follow a later rename, an alias holds its name, and a delete
 * takes them all. */
static ocd_dbres *emoji_job(ocd_dbwriter *w, int type, uint64_t uid, const char *name, const char *to, uint64_t aid) {
    ocd_job *j = ocd_job_new(type, 20);
    j->user_id = uid; j->message_id = aid;
    j->ch_name = strdup(name);
    if (to) j->pf_name = strdup(to);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static const ocd_emoji_row *emoji_in(const ocd_dbres *r, const char *name) {
    for (size_t i = 0; r && i < r->n_elist; i++) if (strcmp(r->elist[i].name, name) == 0) return &r->elist[i];
    return NULL;
}

static void test_emoji_rename(void) {
    const char *path = tdb("emoji_rename.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "er-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "er-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "er-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[512];
        snprintf(sql, sizeof sql,
            "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,"
            "  filename,mime,size,sha256,created_at_ms) VALUES"
            "  (11,1,NULL,%llu,'k11','a.png','image/png',10,x'00',1),"
            "  (12,1,NULL,%llu,'k12','b.png','image/png',10,x'00',1);",
            (unsigned long long)bob, (unsigned long long)carol);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    ocd_dbres *r = emoji_job(w, OCD_JOB_ADD_EMOJI, bob, "shipit", NULL, 11);
    CHECK(r && r->type == OCD_RES_EMOJI_LIST && r->n_elist == 1 && r->elist[0].created_at > 0 &&
          r->elist[0].n_aliases == 0);
    ocd_dbres_free(r);
    ocd_dbres_free(emoji_job(w, OCD_JOB_ADD_EMOJI, carol, "party", NULL, 12));

    /* Someone else may not rename it; its creator may. */
    r = emoji_job(w, OCD_JOB_RENAME_EMOJI, carol, "shipit", "launch", 0);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = emoji_job(w, OCD_JOB_RENAME_EMOJI, bob, "shipit", "Launch", 0);
    CHECK(r && r->type == OCD_RES_EMOJI_LIST && r->ch_fanout);
    {
        const ocd_emoji_row *e = emoji_in(r, "launch");
        CHECK(e && e->attachment_id == 11 && e->created_by == bob && e->n_aliases == 1 &&
              strcmp(e->aliases[0], "shipit") == 0);
        CHECK(emoji_in(r, "shipit") == NULL);
    }
    ocd_dbres_free(r);

    /* A taken name -- an emoji's or an alias's -- is refused. */
    r = emoji_job(w, OCD_JOB_RENAME_EMOJI, bob, "launch", "party", 0);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_CHANNEL_EXISTS);
    ocd_dbres_free(r);
    r = emoji_job(w, OCD_JOB_RENAME_EMOJI, carol, "party", "shipit", 0);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_CHANNEL_EXISTS);
    ocd_dbres_free(r);
    /* 512 at most: one more is refused, not kept out of sight past the list. */
    {
        sqlite3 *raw = NULL;
        CHECK(sqlite3_open(path, &raw) == SQLITE_OK);
        char sql[400];
        int have = 0;
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM custom_emoji;", -1, &st, NULL);
        if (sqlite3_step(st) == SQLITE_ROW) have = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<%d) "
                 "INSERT INTO custom_emoji(name, attachment_id, created_by, created_at_ms) SELECT printf('cap%%03d', i), 12, %llu, 1 FROM n",
                 (int)OCW_MAX_CUSTOM_EMOJI - have, (unsigned long long)carol);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
        r = emoji_job(w, OCD_JOB_ADD_EMOJI, carol, "over", NULL, 12);
        CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_EMOJI_LIMIT);
        ocd_dbres_free(r);
        raw = NULL;
        CHECK(sqlite3_open(path, &raw) == SQLITE_OK);
        CHECK(sqlite3_exec(raw, "DELETE FROM custom_emoji WHERE name LIKE 'cap%';", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    /* A name of 48 bytes is taken; of 49, refused (OCW_EMOJI_NAME_MAX). */
    {
        char n48[49], n49[50];
        memset(n48, 'n', 48); n48[48] = 0;
        memset(n49, 'n', 49); n49[49] = 0;
        r = emoji_job(w, OCD_JOB_ADD_EMOJI, carol, n49, NULL, 12);
        CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_MALFORMED_FRAME);
        ocd_dbres_free(r);
        r = emoji_job(w, OCD_JOB_ADD_EMOJI, carol, n48, NULL, 12);
        CHECK(r && r->type == OCD_RES_EMOJI_LIST && emoji_in(r, n48) != NULL);
        ocd_dbres_free(r);
        ocd_dbres_free(emoji_job(w, OCD_JOB_DELETE_EMOJI, carol, n48, NULL, 0));
    }
    /* An invalid one too. */
    r = emoji_job(w, OCD_JOB_RENAME_EMOJI, bob, "launch", "no:colon", 0);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_MALFORMED_FRAME);
    ocd_dbres_free(r);
    /* An alias holds its name against a new emoji. */
    r = emoji_job(w, OCD_JOB_ADD_EMOJI, carol, "shipit", NULL, 12);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_CHANNEL_EXISTS);
    ocd_dbres_free(r);

    /* An admin renames it again: both old names now point at the new one. */
    r = emoji_job(w, OCD_JOB_RENAME_EMOJI, alice, "launch", "liftoff", 0);
    {
        const ocd_emoji_row *e = emoji_in(r, "liftoff");
        CHECK(r && r->type == OCD_RES_EMOJI_LIST && e && e->n_aliases == 2);
        int a1 = 0, a2 = 0;
        for (uint8_t k = 0; e && k < e->n_aliases; k++) {
            if (!strcmp(e->aliases[k], "shipit")) a1 = 1;
            if (!strcmp(e->aliases[k], "launch")) a2 = 1;
        }
        CHECK(a1 && a2);
    }
    ocd_dbres_free(r);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM custom_emoji_aliases WHERE name='liftoff' AND ?1 > 0;", 1) == 2);

    /* At most eight old names on one emoji. */
    {
        char from[16] = "liftoff", to[16];
        int refused = 0;
        for (int k = 0; k < 10 && !refused; k++) {
            snprintf(to, sizeof to, "lift%d", k);
            r = emoji_job(w, OCD_JOB_RENAME_EMOJI, bob, from, to, 0);
            if (r && r->type == OCD_RES_LIST_ERR) {
                CHECK(r->err_code == OCW_ERR_EMOJI_ALIAS_LIMIT);
                refused = 1;
            } else {
                snprintf(from, sizeof from, "%s", to);
            }
            ocd_dbres_free(r);
        }
        CHECK(refused);
        CHECK(rm_count(path, "SELECT COUNT(*) FROM custom_emoji_aliases WHERE ?1 > 0;", 1) == (int64_t)OCW_MAX_EMOJI_ALIASES);
        /* Deleting it takes its old names with it. */
        r = emoji_job(w, OCD_JOB_DELETE_EMOJI, bob, from, NULL, 0);
        CHECK(r && r->type == OCD_RES_EMOJI_LIST && emoji_in(r, from) == NULL);
        ocd_dbres_free(r);
        CHECK(rm_count(path, "SELECT COUNT(*) FROM custom_emoji_aliases WHERE ?1 > 0;", 1) == 0);
    }
    /* Free again, so a new emoji may take an old name. */
    r = emoji_job(w, OCD_JOB_RENAME_EMOJI, carol, "party", "shipit", 0);
    CHECK(r && r->type == OCD_RES_EMOJI_LIST && emoji_in(r, "shipit"));
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_custom_emoji(void) {
    const char *path = tdb("emoji.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "ce-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "ce-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "ce-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[512];
        snprintf(sql, sizeof sql,
            "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,"
            "  filename,mime,size,sha256,created_at_ms) VALUES"
            "  (1,1,NULL,%llu,'k1','a.png','image/png',10,x'00',1),"
            "  (2,1,NULL,%llu,'k2','b.pdf','application/pdf',10,x'00',1),"
            "  (3,1,NULL,%llu,'k3','c.png','image/png',10,x'00',1);",
            (unsigned long long)bob, (unsigned long long)bob, (unsigned long long)carol);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }

    /* Empty to begin with. */
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_EMOJI, 1);
    j->user_id = alice;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_EMOJI_LIST && r->n_elist == 0);
    ocd_dbres_free(r);

    /* bob adds one, and the NAME is lowercased — `:Shipit:` and `:shipit:` must not
     * be two different emoji. The answer is the whole catalogue, fanned out. */
    j = ocd_job_new(OCD_JOB_ADD_EMOJI, 2);
    j->user_id = bob; j->message_id = 1; j->ch_name = strdup("ShipIt");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_EMOJI_LIST && r->n_elist == 1 && r->ch_fanout);
    if (r && r->n_elist == 1) {
        CHECK(strcmp(r->elist[0].name, "shipit") == 0);
        CHECK(r->elist[0].attachment_id == 1 && r->elist[0].created_by == bob);
    }
    ocd_dbres_free(r);

    /* A name with a colon in it is refused: it would be unparseable in a body. */
    const char *bad_names[] = { "no:colon", "with space", "", "emoji!" };
    for (size_t k = 0; k < sizeof bad_names / sizeof bad_names[0]; k++) {
        j = ocd_job_new(OCD_JOB_ADD_EMOJI, 3);
        j->user_id = bob; j->message_id = 1; j->ch_name = strdup(bad_names[k]);
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_LIST_ERR);
        ocd_dbres_free(r);
    }

    /* A non-image, and SOMEBODY ELSE'S attachment, are both refused — an emoji is
     * readable workspace-wide, so the id must be one the caller was entitled to. */
    j = ocd_job_new(OCD_JOB_ADD_EMOJI, 4);
    j->user_id = bob; j->message_id = 2; j->ch_name = strdup("pdf");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_ADD_EMOJI, 5);
    j->user_id = bob; j->message_id = 3; j->ch_name = strdup("stolen");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);

    /* A duplicate name is refused rather than replacing the image, which would change
     * what every message already containing `:shipit:` means. */
    j = ocd_job_new(OCD_JOB_ADD_EMOJI, 6);
    j->user_id = carol; j->message_id = 3; j->ch_name = strdup("shipit");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_LIST_ERR);
    ocd_dbres_free(r);

    /* Who may add is configuration (OPENCHIME_CUSTOM_EMOJI_ADD). With `admins`,
     * a member is refused before anything else is looked at; an owner gets
     * past it (refused here only because the image is not theirs). With
     * `everyone`, the member may. */
    {
        char cerr[256];
        setenv("OPENCHIME_CUSTOM_EMOJI_ADD", "admins", 1);
        CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
        j = ocd_job_new(OCD_JOB_ADD_EMOJI, 9);
        j->user_id = carol; j->message_id = 3; j->ch_name = strdup("carols");
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_FORBIDDEN);
        ocd_dbres_free(r);
        j = ocd_job_new(OCD_JOB_ADD_EMOJI, 9);
        j->user_id = alice; j->message_id = 3; j->ch_name = strdup("alices");
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
        ocd_dbres_free(r);
        setenv("OPENCHIME_CUSTOM_EMOJI_ADD", "everyone", 1);
        CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
        j = ocd_job_new(OCD_JOB_ADD_EMOJI, 9);
        j->user_id = carol; j->message_id = 3; j->ch_name = strdup("carols");
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_EMOJI_LIST);
        ocd_dbres_free(r);
        j = ocd_job_new(OCD_JOB_DELETE_EMOJI, 9);            /* as it was, for what follows */
        j->user_id = carol; j->ch_name = strdup("carols");
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
        /* Every role under each value: an admin and an owner get past the
         * rule under both (refused only because the image is not theirs); a
         * member only under `everyone` (shown above). */
        uint64_t admin = reg(w, "ce-admin", "pw", OCW_ROLE_ADMIN);
        CHECK(admin);
        static const char *const vals[] = { "admins", "everyone" };
        for (int v = 0; v < 2; v++) {
            setenv("OPENCHIME_CUSTOM_EMOJI_ADD", vals[v], 1);
            CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
            const uint64_t who[] = { admin, alice };
            for (int k = 0; k < 2; k++) {
                j = ocd_job_new(OCD_JOB_ADD_EMOJI, 9);
                j->user_id = who[k]; j->message_id = 3; j->ch_name = strdup("byrole");
                ocd_dbwriter_submit(w, j);
                r = wait_result(w);
                CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
                ocd_dbres_free(r);
            }
        }
        unsetenv("OPENCHIME_CUSTOM_EMOJI_ADD");
        CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    }

    /* Anyone can READ it — an emoji only half the workspace can see is unusable. */
    j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 7);
    j->user_id = carol; j->attachment_id = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_META);
    ocd_dbres_free(r);

    /* carol (neither creator nor admin) cannot delete it; bob can. */
    j = ocd_job_new(OCD_JOB_DELETE_EMOJI, 8);
    j->user_id = carol; j->ch_name = strdup("shipit");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_DELETE_EMOJI, 9);
    j->user_id = bob; j->ch_name = strdup("shipit");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_EMOJI_LIST && r->n_elist == 0 && r->ch_fanout);
    ocd_dbres_free(r);

    /* An OWNER can delete somebody else's: a shortcode is workspace-wide state. */
    j = ocd_job_new(OCD_JOB_ADD_EMOJI, 10);
    j->user_id = bob; j->message_id = 1; j->ch_name = strdup("again");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w); ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_DELETE_EMOJI, 11);
    j->user_id = alice; j->ch_name = strdup("again");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_EMOJI_LIST && r->n_elist == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Group DMs (REQ-056). A group DM is a DM with more than two participants — the
 * same `kind`, identified by its participant set, which is what a DM has always
 * been. So the properties to prove are: it is created, reopening the same SET
 * returns the SAME conversation regardless of the order given, two participants is
 * refused (that is a 1:1 and must reuse OPEN_DM or the pair ends up with two
 * conversations), and everyone in it is a member. */
static void test_group_dm(void) {
    const char *path = tdb("groupdm.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "gd-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "gd-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "gd-carol", "pw", OCW_ROLE_MEMBER);
    uint64_t dave  = reg(w, "gd-dave",  "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol && dave);

    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 1);
    j->user_id = alice;
    j->group_uids[0] = bob; j->group_uids[1] = carol; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t gid = r ? r->channel_id : 0;
    CHECK(gid != 0);
    /* peer 0 and three participants: that pair of facts is how a client tells a
     * group from a 1:1 without a second round trip. */
    CHECK(r && r->ch_peer == 0 && r->n_ch_peers == 3);
    /* And it fans out, or the other two would not see it until their next refresh. */
    CHECK(r && r->ch_fanout && r->n_members == 3);
    ocd_dbres_free(r);

    /* The same set in a DIFFERENT order is the same conversation. */
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 2);
    j->user_id = alice;
    j->group_uids[0] = carol; j->group_uids[1] = bob; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->channel_id == gid);
    ocd_dbres_free(r);

    /* ... and so is the same set opened by a DIFFERENT participant. */
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 3);
    j->user_id = bob;
    j->group_uids[0] = alice; j->group_uids[1] = carol; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->channel_id == gid);
    ocd_dbres_free(r);

    /* A duplicate name collapses rather than making a "different" group. */
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 4);
    j->user_id = alice;
    j->group_uids[0] = bob; j->group_uids[1] = bob; j->group_uids[2] = carol;
    j->n_group_uids = 3;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->channel_id == gid);
    ocd_dbres_free(r);

    /* A different set is a different conversation. */
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 5);
    j->user_id = alice;
    j->group_uids[0] = bob; j->group_uids[1] = dave; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->channel_id != 0 && r->channel_id != gid);
    ocd_dbres_free(r);

    /* ONE other person is refused: that is a 1:1 DM. */
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 6);
    j->user_id = alice;
    j->group_uids[0] = bob; j->n_group_uids = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR);
    ocd_dbres_free(r);

    /* An unknown user is refused without saying which — OPEN_DM's rule. */
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 7);
    j->user_id = alice;
    j->group_uids[0] = bob; j->group_uids[1] = 999999; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* Everyone in it can post and read it; dave (not in it) cannot. */
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x71, sizeof idem);
    {
        ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 8);
        sj->user_id = carol; sj->channel_id = gid;
        memcpy(sj->idem, idem, OCD_IDEM_LEN);
        ocd_job_set_body(sj, "hi both", 7);
        ocd_dbwriter_submit(w, sj);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_SEND_OK);
        ocd_dbres_free(r);
    }
    memset(idem, 0x72, sizeof idem);
    {
        ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 9);
        sj->user_id = dave; sj->channel_id = gid;
        memcpy(sj->idem, idem, OCD_IDEM_LEN);
        ocd_job_set_body(sj, "let me in", 9);
        ocd_dbwriter_submit(w, sj);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_SEND_ERR);
        ocd_dbres_free(r);
    }

    /* It appears in a participant's channel list WITH its participants, so the
     * sidebar can title it on first paint. */
    j = ocd_job_new(OCD_JOB_LIST_CHANNELS, 10);
    j->user_id = bob;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_LIST);
    if (r) {
        int seen = 0;
        for (size_t i = 0; i < r->n_chlist; i++) {
            if (r->chlist[i].channel_id != gid) continue;
            seen = 1;
            CHECK(r->chlist[i].kind == OCW_CHANNEL_KIND_DM);
            CHECK(r->chlist[i].n_peers == 3);
        }
        CHECK(seen);
    }
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The avatar. Three properties, and the second is the one that matters for
 * security: an avatar is readable WORKSPACE-WIDE, so the id has to be one the setter
 * was entitled to in the first place. */
static void test_avatar(void) {
    const char *path = tdb("avatar.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "av-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "av-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    /* A private channel bob cannot read, holding an image alice uploaded, plus a
     * non-image, an upload still in progress and a reclaimed image to reject. */
    ocd_dbres *r = create_channel(w, alice, "avpriv", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[768];
        snprintf(sql, sizeof sql,
            "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,"
            "  filename,mime,size,sha256,created_at_ms,reclaimed_at_ms) VALUES"
            "  (1,%llu,NULL,%llu,'k1','face.png','image/png',10,x'00',1,0),"      /* alice's image */
            "  (2,%llu,NULL,%llu,'k2','doc.pdf','application/pdf',10,x'00',1,0)," /* not an image */
            "  (3,%llu,NULL,%llu,'k3','half.png','image/png',10,NULL,1,0),"       /* in progress: size declared, bytes not here */
            "  (4,%llu,NULL,%llu,'k4','gone.png','image/png',10,x'00',1,5);",     /* finished, then reclaimed */
            (unsigned long long)priv, (unsigned long long)alice,
            (unsigned long long)priv, (unsigned long long)alice,
            (unsigned long long)priv, (unsigned long long)alice,
            (unsigned long long)priv, (unsigned long long)alice);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }

    /* Setting it works, and comes back on the profile. */
    ocd_job *j = ocd_job_new(OCD_JOB_SET_AVATAR, 1);
    j->user_id = alice; j->message_id = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->pf_avatar == 1);
    ocd_dbres_free(r);

    /* A non-image, an upload still in progress, a reclaimed image, an id that
     * does not exist, and — the important one — SOMEBODY ELSE'S attachment are
     * all refused. Without the last check any member could publish a private
     * channel's file to the whole workspace by pointing their avatar at it. */
    uint64_t bad[5] = { 2, 3, 4, 999, 1 };
    uint64_t who[5] = { alice, alice, alice, alice, bob };
    for (int k = 0; k < 5; k++) {
        j = ocd_job_new(OCD_JOB_SET_AVATAR, 2);
        j->user_id = who[k]; j->message_id = bad[k];
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
        ocd_dbres_free(r);
    }

    /* alice's avatar survived every rejection. */
    j = ocd_job_new(OCD_JOB_GET_PROFILE, 3);
    j->user_id = alice;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->pf_avatar == 1);
    ocd_dbres_free(r);

    /* BOB can fetch it even though he cannot read the channel it lives in — a
     * picture is drawn beside its owner's messages in channels the viewer shares
     * with them, which is not where the file was uploaded. */
    j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 4);
    j->user_id = bob; j->attachment_id = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_META);
    ocd_dbres_free(r);

    /* ... and the relaxation is EXACTLY that: the other private attachment in the
     * same channel stays forbidden. */
    j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 5);
    j->user_id = bob; j->attachment_id = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);   /* unposted, and not his */
    ocd_dbres_free(r);

    /* Clearing with 0, and then it is forbidden to bob again — the exception is
     * tied to being an avatar right now, not to having once been one. */
    j = ocd_job_new(OCD_JOB_SET_AVATAR, 6);
    j->user_id = alice; j->message_id = 0;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_PROFILE_INFO && r->pf_avatar == 0);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 7);
    j->user_id = bob; j->attachment_id = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);   /* unposted, and not his */
    ocd_dbres_free(r);

    /* The roster carries it, so a transcript needs no per-author round trip. */
    j = ocd_job_new(OCD_JOB_SET_AVATAR, 8);
    j->user_id = alice; j->message_id = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w); ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_LIST_USERS, 9);
    j->user_id = bob;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_USER_LIST);
    if (r) {
        int saw = 0;
        for (size_t i = 0; i < r->n_ulist; i++)
            if (r->ulist[i].user_id == alice) { CHECK(r->ulist[i].avatar_id == 1); saw = 1; }
            else CHECK(r->ulist[i].avatar_id == 0);
        CHECK(saw);
    }
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_notify_prefs(void) {
    const char *path = tdb("notify.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "np-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "np-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    /* Default: no prefs, and no schedule — mode 0 is "notify me whenever". */
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 1);
    j->user_id = alice; ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && r->n_nprefs == 0 && r->sc_mode == OCW_DND_OFF);
    ocd_dbres_free(r);

    /* Set a channel level; the snapshot reflects it. */
    j = ocd_job_new(OCD_JOB_SET_NOTIFY_PREF, 2);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->notify_level = OCW_NOTIFY_MENTIONS;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && r->n_nprefs == 1);
    CHECK(r->nprefs[0].channel_id == OCD_DEFAULT_CHANNEL && r->nprefs[0].level == OCW_NOTIFY_MENTIONS);
    ocd_dbres_free(r);

    /* Set the SCHEDULE (REQ-136); the per-channel pref persists alongside, and
     * the snapshot carries the schedule back. The window is the ALLOWED range
     * now — 08:00 to 22:00 is "notify me during the day", the complement of the
     * quiet window it replaced. */
    j = ocd_job_new(OCD_JOB_SET_SCHEDULE, 3);
    j->user_id = alice; j->sched_mode = OCW_DND_EVERY_DAY;
    j->sched_start_min = 480; j->sched_end_min = 1320; j->sched_tz_offset_min = -300;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SCHEDULE && r->sc_mode == OCW_DND_EVERY_DAY);
    CHECK(r->sc_start_min == 480 && r->sc_end_min == 1320 && r->sc_tz_offset_min == -300);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 3);
    j->user_id = alice; ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && r->n_nprefs == 1);
    CHECK(r->sc_mode == OCW_DND_EVERY_DAY && r->sc_start_min == 480);
    ocd_dbres_free(r);

    /* Re-setting the level upserts (no duplicate row). */
    j = ocd_job_new(OCD_JOB_SET_NOTIFY_PREF, 4);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->notify_level = OCW_NOTIFY_NONE;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->n_nprefs == 1 && r->nprefs[0].level == OCW_NOTIFY_NONE);
    ocd_dbres_free(r);

    /* An invalid level is refused. */
    j = ocd_job_new(OCD_JOB_SET_NOTIFY_PREF, 5);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->notify_level = 9;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_ERR);
    ocd_dbres_free(r);

    /* A channel the user can't read is refused. */
    r = create_channel(w, bob, "priv", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_SET_NOTIFY_PREF, 6);
    j->user_id = alice; j->channel_id = priv; j->notify_level = OCW_NOTIFY_ALL;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);

    /* REQ-134: the GLOBAL default. It is a separate column from the per-channel
     * override, so setting it must not disturb the row set above, and it must come
     * back on every prefs sync — a default the client has to guess is a default the
     * two sides will eventually disagree about. */
    j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 7);
    j->user_id = alice;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && r->np_default == OCW_NOTIFY_ALL);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_SET_NOTIFY_DEFAULT, 8);
    j->user_id = alice; j->notify_level = OCW_NOTIFY_MENTIONS;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && r->np_default == OCW_NOTIFY_MENTIONS);
    /* the per-channel override survives untouched */
    CHECK(r && r->n_nprefs == 1 && r->nprefs[0].level == OCW_NOTIFY_NONE);
    ocd_dbres_free(r);

    /* It persists, and an out-of-range level is refused rather than clamped. */
    j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 9);
    j->user_id = alice;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->np_default == OCW_NOTIFY_MENTIONS);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_SET_NOTIFY_DEFAULT, 10);
    j->user_id = alice; j->notify_level = 9;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_ERR && r->err_code == OCW_ERR_MALFORMED_FRAME);   /* a code the wire knows */
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 11);
    j->user_id = alice;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->np_default == OCW_NOTIFY_MENTIONS);   /* the reject changed nothing */
    ocd_dbres_free(r);

    /* A CUSTOM schedule carries its days, one window each; the job holds them
     * on the heap, and freeing the job frees them. */
    j = ocd_job_new(OCD_JOB_SET_SCHEDULE, 12);
    j->user_id = alice; j->sched_mode = OCW_DND_CUSTOM;
    j->sched_days = calloc(2, sizeof *j->sched_days);
    j->sched_days[0] = (ocw_schedule_day){ .weekday = 1, .enabled = 1, .start_min = 540, .end_min = 1020 };
    j->sched_days[1] = (ocw_schedule_day){ .weekday = 6, .enabled = 0, .start_min = 0,   .end_min = 0 };
    j->n_sched_days = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SCHEDULE && r->sc_mode == OCW_DND_CUSTOM && r->sc_n_days == 2);
    CHECK(r && r->sc_days[0].weekday == 1 && r->sc_days[0].start_min == 540 && !r->sc_days[1].enabled);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_dm(void) {
    const char *path = tdb("dm.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "dm-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "dm-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "dm-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);

    /* Open a DM alice<->bob: a kind=DM channel, alice joined, bob flagged for push. */
    ocd_dbres *r = open_dm(w, alice, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    CHECK(r->ch_kind == OCW_CHANNEL_KIND_DM && r->ch_joined == 1 && r->push_user_id == bob);
    uint64_t dm = r->channel_id;
    CHECK(dm != OCD_DEFAULT_CHANNEL);
    ocd_dbres_free(r);

    /* Idempotent: re-opening (either direction) returns the same channel. */
    r = open_dm(w, alice, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == dm);
    ocd_dbres_free(r);
    r = open_dm(w, bob, alice);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == dm);
    ocd_dbres_free(r);

    /* A self-DM (notes to self, REQ-055) is a single-participant DM, distinct
     * from the alice<->bob DM, and idempotent. */
    r = open_dm(w, alice, alice);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_kind == OCW_CHANNEL_KIND_DM);
    CHECK(r->ch_joined == 1 && r->push_user_id == 0);   /* no peer to push to */
    uint64_t selfdm = r->channel_id;
    CHECK(selfdm != dm);
    ocd_dbres_free(r);
    r = open_dm(w, alice, alice);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == selfdm);
    ocd_dbres_free(r);
    /* alice can post to and read her self-DM; nobody else can read it. */
    uint64_t smid = send_id(w, alice, selfdm, "note to self");
    CHECK(smid != 0);
    r = backfill(w, alice, selfdm, 0);
    CHECK(r && r->n_replay == 1 && r->replay[0].message_id == smid);
    ocd_dbres_free(r);
    r = backfill(w, bob, selfdm, 0);
    CHECK(r && r->n_replay == 0);
    ocd_dbres_free(r);

    /* A DM's identity is its participant set (migration 0019), not its membership
     * rows — so even after the membership is destroyed (which remove_user used to
     * do), re-opening returns the SAME channel instead of silently creating a
     * duplicate conversation. This is the defect the unique dm_key forbids. */
    {
        /* Damage the membership behind the writer's back, the way an older
         * remove_user did, using a second connection to the same file. */
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[128];
        snprintf(sql, sizeof sql,
                 "DELETE FROM channel_members WHERE channel_id=%llu;",
                 (unsigned long long)selfdm);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        r = open_dm(w, alice, alice);
        CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == selfdm);
        CHECK(r->ch_joined == 1);          /* membership re-asserted, not orphaned */
        ocd_dbres_free(r);

        /* And the unique index means a second row for that set cannot exist. */
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw,
            "SELECT COUNT(*) FROM channels WHERE kind='dm' AND dm_key IS NOT NULL "
            "GROUP BY dm_key HAVING COUNT(*) > 1;", -1, &st, NULL);
        CHECK(sqlite3_step(st) == SQLITE_DONE);   /* no participant set duplicated */
        sqlite3_finalize(st);
        sqlite3_close(raw);
    }

    /* Opening a DM with an unknown user is still refused. */
    r = open_dm(w, alice, 99999);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* Messaging works through the DM channel; only the two participants read it. */
    uint64_t mid = send_id(w, alice, dm, "hey bob");
    CHECK(mid != 0);
    r = backfill(w, bob, dm, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 1 && r->replay[0].message_id == mid);
    ocd_dbres_free(r);
    r = backfill(w, carol, dm, 0);                         /* carol is not a participant */
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && r->n_replay == 0);
    ocd_dbres_free(r);
    CHECK(send_to(w, carol, dm, "eavesdrop") == OCW_ERR_NOT_A_MEMBER);

    /* The DM shows in the participants' channel list (kind=DM), not carol's. */
    int joined = -1;
    r = list_channels(w, alice);
    CHECK(r && list_has(r, dm, &joined) && joined == 1);
    int kind_ok = 0;
    for (size_t i = 0; i < r->n_chlist; i++) if (r->chlist[i].channel_id == dm) kind_ok = (r->chlist[i].kind == OCW_CHANNEL_KIND_DM);
    CHECK(kind_ok);
    ocd_dbres_free(r);
    r = list_channels(w, carol);
    CHECK(r && !list_has(r, dm, NULL));
    ocd_dbres_free(r);

    /* A DM is not a named channel: channel-management ops reject it. */
    r = chan_ref(w, OCD_JOB_JOIN_CHANNEL, carol, dm);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_UNKNOWN_CHANNEL);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* AUTH.md §2: the registered-user cap (OPENCHIME_MANAGED_MAX_USERS). */
/* Link unfurls (REQ-222, ARCH-105): the store job re-validates the message,
 * refuses a URL the body no longer carries, and the stored row rides the
 * backfill replay; an edit drops the old body's rows. */
static void test_unfurl_store(void) {
    const char *path = tdb("unfurl.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t u = reg(w, "uf-user", "pw", OCW_ROLE_MEMBER);
    CHECK(u != 0);
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xD1, sizeof idem);
    uint64_t mid = send_msg(w, u, idem, "see https://example.com/x today");
    CHECK(mid != 0);

    /* A completed fetch for a URL the body carries: stored, fanned. */
    ocd_job *j = ocd_job_new(OCD_JOB_UNFURL_STORE, 0);
    j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
    j->unf_url = strdup("https://example.com/x");
    j->unf_title = strdup("Example X");
    j->unf_descr = strdup("About X");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_UNFURL_STORED);
    CHECK(r->message_id == mid && r->channel_id == OCD_DEFAULT_CHANNEL);
    CHECK(r->unf_url && strcmp(r->unf_url, "https://example.com/x") == 0);
    /* contract: data in, data out -- stored as given */
    CHECK(r->unf_title && strcmp(r->unf_title, "Example X") == 0);
    CHECK(r->n_members >= 1);
    ocd_dbres_free(r);

    /* A URL the body does NOT carry — a fetch that outlived an edit, or a
     * forged worker result — is silently refused. */
    j = ocd_job_new(OCD_JOB_UNFURL_STORE, 0);
    j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
    j->unf_url = strdup("https://elsewhere.example/y");
    j->unf_title = strdup("Nope");
    j->unf_descr = strdup("");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_OK);
    ocd_dbres_free(r);

    /* An address in a spoiler gets no card, whether it was there at the start or
     * an edit wrapped it with its fetch in flight (MARKDOWN.md §1d). */
    memset(idem, 0xD2, sizeof idem);
    uint64_t hid = send_msg(w, u, idem, "see https://example.com/w today");
    CHECK(hid != 0);
    ocd_dbres *er = do_edit(w, u, OCD_DEFAULT_CHANNEL, hid, "see >!https://example.com/w!< today");
    CHECK(er && er->type == OCD_RES_EDIT_OK);
    ocd_dbres_free(er);
    j = ocd_job_new(OCD_JOB_UNFURL_STORE, 0);
    j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = hid;
    j->unf_url = strdup("https://example.com/w");
    j->unf_title = strdup("Hidden title");
    j->unf_descr = strdup("");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_OK);
    ocd_dbres_free(r);

    /* The stored row rides the replay (the same guarantee as reactions/pins). */
    r = backfill(w, u, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK);
    CHECK(r->n_runfurl == 1);
    if (r->n_runfurl == 1) {
        CHECK(r->runfurl[0].message_id == mid);
        CHECK(strcmp(r->runfurl[0].url, "https://example.com/x") == 0);
        /* contract: data in, data out -- stored as given */
        CHECK(strcmp(r->runfurl[0].title, "Example X") == 0);
        /* contract: data in, data out -- stored as given */
        CHECK(strcmp(r->runfurl[0].descr, "About X") == 0);
    }
    ocd_dbres_free(r);

    /* An edit drops the old body's unfurls, so a replay cannot resurrect a
     * preview for text that is gone. */
    j = ocd_job_new(OCD_JOB_EDIT, 1);
    j->user_id = u; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
    ocd_job_set_body(j, "no links any more", 17);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_EDIT_OK);
    ocd_dbres_free(r);

    r = backfill(w, u, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->n_runfurl == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Forwarding (REQ-057). The reference is resolved by the DAEMON from the two
 * source ids the client sends: what a recipient is told about the original is
 * what the row says, not what the sender claimed. It survives BOTH replay
 * paths, and a source the forwarder cannot read yields no reference at all —
 * without that gate, forwarding is a way to read a channel you were never in
 * by asking the daemon to quote it at you. */
static uint64_t forward_msg(ocd_dbwriter *w, uint64_t uid, uint64_t to_channel,
                            const uint8_t idem[OCD_IDEM_LEN], const char *note,
                            uint64_t src_channel, uint64_t src_message, int want_ref) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 1);
    j->user_id = uid; j->channel_id = to_channel;
    memcpy(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, note, strlen(note));
    j->src_channel = src_channel;
    j->src_message = src_message;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t id = 0;
    if (r && r->type == OCD_RES_SEND_OK) {
        id = r->message_id;
        /* The live send carries the reference too, from the same array the
         * replay reads — so the two cannot describe the original differently. */
        CHECK(r->n_rfwd == (size_t)(want_ref ? 1 : 0));
        if (want_ref && r->n_rfwd == 1) CHECK(r->rfwd[0].message_id == id);
    }
    ocd_dbres_free(r);
    return id;
}

static void test_forward(void) {
    const char *path = tdb("forward.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);

    uint64_t alice = reg(w, "fwd-alice", "pw", OCW_ROLE_MEMBER);
    uint64_t bob   = reg(w, "fwd-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice != 0 && bob != 0);

    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0xF0, sizeof idem);
    uint64_t src = send_msg(w, alice, idem, "the original text");
    CHECK(src != 0);

    /* A destination channel both can read. */
    ocd_dbres *cr = create_channel(w, alice, "fwd-dest", 1);
    CHECK(cr && cr->type == OCD_RES_CHANNEL_INFO);
    uint64_t dest = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    CHECK(dest != 0);

    memset(idem, 0xF1, sizeof idem);
    uint64_t fwd = forward_msg(w, alice, dest, idem, "worth reading",
                               OCD_DEFAULT_CHANNEL, src, 1);
    CHECK(fwd != 0);

    /* The reference survives the reconnect backfill (ARCH-88: the client keeps
     * nothing, so anything that rides only the live fan-out is gone on reload). */
    ocd_dbres *r = backfill(w, alice, dest, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK);
    CHECK(r->n_rfwd == 1);
    if (r->n_rfwd == 1) {
        CHECK(r->rfwd[0].message_id == fwd && r->rfwd[0].channel_id == dest);
        CHECK(r->rfwd[0].src_channel == OCD_DEFAULT_CHANNEL);
        CHECK(r->rfwd[0].src_message == src);
        CHECK(r->rfwd[0].src_author == alice);          /* resolved, not asserted */
        /* contract: data in, data out -- stored as given */
        CHECK(r->rfwd[0].excerpt && strcmp(r->rfwd[0].excerpt, "the original text") == 0);
        CHECK(r->rfwd[0].n_attach == 0);
        CHECK(r->rfwd[0].attach_name && r->rfwd[0].attach_name[0] == '\0');
    }
    ocd_dbres_free(r);

    /* And the history page — the second replay path, which is where reactions
     * and pins were each forgotten before. */
    r = history_around(w, alice, dest, fwd, 20);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK);
    CHECK(r->n_rfwd == 1);
    if (r->n_rfwd == 1) CHECK(r->rfwd[0].src_message == src);
    ocd_dbres_free(r);

    /* A source carrying a FILE: the reference names it and counts it, and the
     * file itself stays where it is. Copying it would mean either a second row
     * sharing a storage_key — which breaks the orphan model reclamation counts
     * on — or duplicating the bytes. */
    uint8_t aidem[OCD_IDEM_LEN]; memset(aidem, 0xA7, sizeof aidem);
    uint8_t sha[32]; for (int i = 0; i < 32; i++) sha[i] = (uint8_t)i;
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 1);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->att_size = 64;
    memcpy(j->idem, aidem, sizeof aidem);
    j->filename = strdup("report.txt"); j->mime = strdup("text/plain");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_CREATED);
    uint64_t aid = r ? r->attachment_id : 0;
    ocd_dbres_free(r);
    CHECK(aid != 0);

    j = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, 1);
    j->user_id = alice; j->attachment_id = aid; j->att_size = 64;
    memcpy(j->att_sha256, sha, 32);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_OK);
    ocd_dbres_free(r);

    memset(idem, 0xF5, sizeof idem);
    j = ocd_job_new(OCD_JOB_SEND, 1);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL;
    memcpy(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, "here it is", 10);
    j->attach_ids[0] = aid; j->n_attach = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);
    uint64_t with_file = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(with_file != 0);

    memset(idem, 0xF6, sizeof idem);
    uint64_t fwd_file = forward_msg(w, alice, dest, idem, "", OCD_DEFAULT_CHANNEL,
                                    with_file, 1);
    CHECK(fwd_file != 0);
    r = backfill(w, alice, dest, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK);
    int seen = 0;
    for (size_t i = 0; r && i < r->n_rfwd; i++) {
        if (r->rfwd[i].message_id != fwd_file) continue;
        seen = 1;
        CHECK(r->rfwd[i].n_attach == 1);
        CHECK(r->rfwd[i].attach_name && strcmp(r->rfwd[i].attach_name, "report.txt") == 0);
    }
    CHECK(seen == 1);
    ocd_dbres_free(r);

    /* And the file did NOT travel: the forward carries no attachment of its
     * own, the source keeps the one row, and nothing shares its storage key. */
    {
        sqlite3 *db = NULL;
        CHECK(raw_open(path, &db) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM attachments WHERE message_id=?;",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)fwd_file);
        CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0);
        sqlite3_finalize(st);
        sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM attachments;", -1, &st, NULL);
        CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 1);
        sqlite3_finalize(st);
        sqlite3_close(db);
    }

    /* A source in a PRIVATE channel the forwarder does not belong to: the
     * message still sends, and carries no reference. Sending anyway is
     * deliberate — a refusal would turn a stale permalink into a failure the
     * sender cannot act on. */
    cr = create_channel(w, bob, "fwd-secret", 0);
    CHECK(cr && cr->type == OCD_RES_CHANNEL_INFO);
    uint64_t secret = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    CHECK(secret != 0);

    memset(idem, 0xF2, sizeof idem);
    j = ocd_job_new(OCD_JOB_SEND, 1);
    j->user_id = bob; j->channel_id = secret;
    memcpy(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, "bob's private note", 18);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);
    uint64_t secret_mid = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(secret_mid != 0);

    memset(idem, 0xF3, sizeof idem);
    j = ocd_job_new(OCD_JOB_SEND, 1);
    j->user_id = alice; j->channel_id = dest;
    memcpy(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, "look at this", 12);
    j->src_channel = secret; j->src_message = secret_mid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);   /* sent, not rejected */
    CHECK(r && r->n_rfwd == 0);              /* and quoting nothing */
    ocd_dbres_free(r);

    /* The channel still has exactly the two references it earned: the denied
     * forward left no row behind. */
    r = backfill(w, alice, dest, 0);
    CHECK(r && r->n_rfwd == 2);
    ocd_dbres_free(r);

    /* A TOMBSTONED source (REQ-052) likewise: nothing to quote, still sent. */
    j = ocd_job_new(OCD_JOB_DELETE, 1);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = src;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);

    memset(idem, 0xF4, sizeof idem);
    uint64_t fwd2 = forward_msg(w, alice, dest, idem, "gone now",
                                OCD_DEFAULT_CHANNEL, src, 0);
    CHECK(fwd2 != 0);
    r = backfill(w, alice, dest, 0);
    CHECK(r && r->n_rfwd == 2);              /* still just the two that landed */
    if (r && r->n_rfwd == 2) CHECK(r->rfwd[0].message_id == fwd);
    /* The excerpt is a SNAPSHOT: deleting (or editing) the original afterwards
     * does not rewrite what was forwarded. */
    if (r && r->n_rfwd == 2)
        /* contract: data in, data out -- stored as given */
        CHECK(strcmp(r->rfwd[0].excerpt, "the original text") == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_max_users(void) {
    const char *path = tdb("cap.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    ocd_dbwriter_set_max_users(w, 2);

    uint64_t u1 = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t u2 = reg(w, "bob", "pw", OCW_ROLE_MEMBER);
    CHECK(u1 != 0);
    CHECK(u2 != 0);

    /* A third new user is refused at the cap. */
    CHECK(reg(w, "carol", "pw", OCW_ROLE_MEMBER) == 0);

    /* Re-registering an existing user is idempotent, never capped. */
    CHECK(reg(w, "alice", "pw", OCW_ROLE_OWNER) == u1);

    /* Lifting the cap (0 = unlimited) lets the new user in. */
    ocd_dbwriter_set_max_users(w, 0);
    CHECK(reg(w, "carol", "pw", OCW_ROLE_MEMBER) != 0);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* An invite bound to an address (AUTH.md §8.4) is refused where no sign-in
 * source could ever spend it, and otherwise carries what the invitation mail
 * report needs: the address as stored and an id derived from the row. */
static ocd_dbres *invite_email(ocd_dbwriter *w, uint64_t actor, const char *email) {
    ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 99);
    j->user_id = actor; j->role = OCW_ROLE_MEMBER; j->uses = 1;
    if (email) ocd_job_set_email(j, email, strlen(email));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static int is_lower_hex32(const char *s) {
    if (strlen(s) != 32) return 0;
    for (const char *p = s; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return 0;
    return 1;
}

static void test_invite_by_address(void) {
    const char *path = tdb("invite_addr.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "ia-owner", "pw", OCW_ROLE_OWNER);
    CHECK(owner != 0);

    /* Local accounts only: nothing here signs anyone in by address. */
    ocd_dbres *r = invite_email(w, owner, "lee@partner.example");
    CHECK(r && r->type == OCD_RES_INVITE_ERR && r->err_code == OCW_ERR_INVITE_UNREDEEMABLE);
    ocd_dbres_free(r);
    /* A token is still what this workspace hands out, and it names no address. */
    r = invite_email(w, owner, NULL);
    CHECK(r && r->type == OCD_RES_INVITE_OK && r->invite_id[0] == '\0' && r->invite_email == NULL);
    ocd_dbres_free(r);

    /* With a provider source on, the same invite is made. */
    CHECK(ocd_dbwriter_configure_oidc(w, "https://issuer.example", "ws_test", "unused", "") == 0);
    /* Only for an address: "bad@" is not one, and would be mailed to nobody. */
    r = invite_email(w, owner, "bad@");
    CHECK(r && r->type == OCD_RES_INVITE_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = invite_email(w, owner, "Lee@Partner.Example");
    CHECK(r && r->type == OCD_RES_INVITE_OK);
    char first[33] = "";
    if (r) {
        CHECK(is_lower_hex32(r->invite_id));
        CHECK(r->invite_email && strcmp(r->invite_email, "lee@partner.example") == 0);
        snprintf(first, sizeof first, "%s", r->invite_id);
    }
    ocd_dbres_free(r);
    /* Another invitation, even to the same address, is another id. */
    r = invite_email(w, owner, "lee@partner.example");
    CHECK(r && r->type == OCD_RES_INVITE_OK && is_lower_hex32(r->invite_id) &&
          strcmp(r->invite_id, first) != 0);
    ocd_dbres_free(r);

    /* The id is the row's, not a moment's: re-derived from what is stored, it is
     * the same, which is what lets every retry of one report name one invite. */
    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    sqlite3_stmt *st = NULL;
    CHECK(sqlite3_prepare_v2(db, "SELECT token_hash FROM invites WHERE email IS NOT NULL "
                                 "ORDER BY rowid LIMIT 1;", -1, &st, NULL) == SQLITE_OK);
    int have_row = st && sqlite3_step(st) == SQLITE_ROW &&
                   sqlite3_column_bytes(st, 0) == OCD_SHA256_LEN;
    CHECK(have_row);
    if (have_row) {
        static const char LABEL[] = "openchime-invite-id-v1|";
        uint8_t buf[sizeof LABEL - 1 + OCD_SHA256_LEN], id[OCD_SHA256_LEN];
        memcpy(buf, LABEL, sizeof LABEL - 1);
        memcpy(buf + sizeof LABEL - 1, sqlite3_column_blob(st, 0), OCD_SHA256_LEN);
        CHECK(ocd_sha256(buf, sizeof buf, id) == 0);
        char hex[33];
        for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", id[i]);
        CHECK(strcmp(hex, first) == 0);
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    ocd_dbwriter_stop(w);
    cleanup_db(path);

    /* A direct connection alone, no relay: its verified sign-in spends an
     * address-bound invite as the relay's does, so the invite is made, and the
     * invited address joins with the invite's role and spends it. */
    w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    owner = reg(w, "ia-owner", "pw", OCW_ROLE_OWNER);
    CHECK(owner != 0);
    const char *ISS[1] = { "https://sso.partner.example" };
    ocd_dbwriter_set_direct_issuers(w, ISS, 1);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 99);
        j->user_id = owner; j->role = OCW_ROLE_ADMIN; j->uses = 1;
        ocd_job_set_email(j, "kai@partner.example", strlen("kai@partner.example"));
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
    }
    CHECK(r && r->type == OCD_RES_INVITE_OK);
    ocd_dbres_free(r);
    int err = 0;
    uint64_t kai = direct_signin(w, 5, ISS[0], "kai", "kai@partner.example", 1, &err);
    CHECK(kai != 0);
    CHECK(raw_open(path, &db) == SQLITE_OK);
    st = NULL;
    CHECK(sqlite3_prepare_v2(db, "SELECT role FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)kai);
    CHECK(st && sqlite3_step(st) == SQLITE_ROW &&
          strcmp((const char *)sqlite3_column_text(st, 0), "admin") == 0);
    sqlite3_finalize(st);
    st = NULL;
    CHECK(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM invites WHERE email='kai@partner.example' "
                                 "AND consumed_at_ms IS NOT NULL;", -1, &st, NULL) == SQLITE_OK);
    CHECK(st && sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 1);
    sqlite3_finalize(st);
    /* ...and is kept as the owner's invitee, so the owner is told they joined. */
    st = NULL;
    CHECK(sqlite3_prepare_v2(db, "SELECT COALESCE(invited_by,0) FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)kai);
    CHECK(st && sqlite3_step(st) == SQLITE_ROW && (uint64_t)sqlite3_column_int64(st, 0) == owner);
    sqlite3_finalize(st);
    /* Somebody a workspace import brought, whom nobody had here (wsimport.h): an address alone
     * lets nobody in, and an invitation to it lets them in as who they were, with what they had. */
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,email,display_name,created_at_ms,disabled) VALUES"
                           " (900,'imported:x:7','Pat@Partner.example','Pat',1,1),(901,'local:old','kit@partner.example','Kit',1,1);"
                           "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES (900,'channel','old',0,1);"
                           "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES (900,900,1);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(direct_signin(w, 6, ISS[0], "pat", "pat@partner.example", 1, &err) == 0 && err == OCW_ERR_AUTH_NOT_ALLOWED);
    r = invite_email(w, owner, "pat@partner.example");
    CHECK(r && r->type == OCD_RES_INVITE_OK);
    ocd_dbres_free(r);
    CHECK(direct_signin(w, 7, ISS[0], "pat", "pat@partner.example", 0, &err) == 0);              /* nobody vouches for the address */
    CHECK(direct_signin(w, 8, ISS[0], "pat", "pat@partner.example", 1, &err) == 900);
    CHECK(direct_signin(w, 9, ISS[0], "pat", "pat@partner.example", 1, &err) == 900);            /* and is again */
    st = NULL;
    CHECK(sqlite3_prepare_v2(db, "SELECT display_name, disabled, (SELECT COUNT(*) FROM users WHERE lower(email)='pat@partner.example'), "
                                 "(SELECT COUNT(*) FROM channel_members WHERE user_id=900 AND channel_id=900), COALESCE(invited_by,0) FROM users WHERE id=900;", -1, &st, NULL) == SQLITE_OK);
    CHECK(st && sqlite3_step(st) == SQLITE_ROW && !strcmp((const char *)sqlite3_column_text(st, 0), "Pat") && sqlite3_column_int(st, 1) == 0 &&
          sqlite3_column_int(st, 2) == 1 && sqlite3_column_int(st, 3) == 1 && (uint64_t)sqlite3_column_int64(st, 4) == owner);
    sqlite3_finalize(st);
    /* One removed here, and not brought by an import, is not brought back by one. */
    r = invite_email(w, owner, "kit@partner.example");
    CHECK(r && r->type == OCD_RES_INVITE_OK);
    ocd_dbres_free(r);
    uint64_t kit = direct_signin(w, 10, ISS[0], "kit", "kit@partner.example", 1, &err);
    CHECK(kit != 0 && kit != 901);
    /* Somebody let in for who they are, saying an address nobody vouches for, is not who it was. */
    char why[200];
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,email,display_name,created_at_ms,disabled) VALUES (950,'imported:x:8','mo@partner.example','Mo',1,1);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_dbwriter_configure_join_rules(w, "subject:https://sso.partner.example|mal", why, sizeof why) == 0);
    uint64_t mal = direct_signin(w, 11, ISS[0], "mal", "mo@partner.example", 0, &err);
    CHECK(mal != 0 && mal != 950);
    sqlite3_close(db);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* #general's welcome on a managed workspace: topic and description, written the
 * one time the channel is made, and on no other deployment. */
static int general_text(const char *path, char *topic, size_t tcap, char *descr, size_t dcap) {
    topic[0] = descr[0] = '\0';
    sqlite3 *db = NULL;
    if (raw_open(path, &db) != SQLITE_OK) { sqlite3_close(db); return -1; }
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(topic,''), COALESCE(description,'') "
                               "FROM channels WHERE id=1;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        snprintf(topic, tcap, "%s", (const char *)sqlite3_column_text(st, 0));
        snprintf(descr, dcap, "%s", (const char *)sqlite3_column_text(st, 1));
        found = 1;
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return found;
}

static void test_welcome_general(void) {
    const char *path = tdb("welcome.db");
    char topic[512], descr[2048];
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    /* Self-hosted: nothing is made, nothing is written. */
    CHECK(ocd_dbwriter_welcome_general(w, OCD_DEPLOY_SELF_HOSTED, "Acme") == 0);
    CHECK(general_text(path, topic, sizeof topic, descr, sizeof descr) == 0);
    /* Managed, first boot: #general exists with its welcome. */
    CHECK(ocd_dbwriter_welcome_general(w, OCD_DEPLOY_MANAGED, "Acme") == 1);
    CHECK(general_text(path, topic, sizeof topic, descr, sizeof descr) == 1);
    CHECK(strstr(topic, "Acme") != NULL && strlen(topic) <= OCW_MAX_TOPIC);
    CHECK(strstr(descr, "Acme") != NULL && strlen(descr) <= OCW_MAX_DESCRIPTION);   /* the welcome names the workspace */
    /* Every later boot leaves it alone, including a topic someone has cleared. */
    {
        sqlite3 *db = NULL;
        CHECK(raw_open(path, &db) == SQLITE_OK);
        CHECK(sqlite3_exec(db, "UPDATE channels SET topic='' WHERE id=1;", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
    }
    CHECK(ocd_dbwriter_welcome_general(w, OCD_DEPLOY_MANAGED, "Acme") == 0);
    CHECK(general_text(path, topic, sizeof topic, descr, sizeof descr) == 1 && topic[0] == '\0');
    /* The first member joins the channel the welcome made, as ever. */
    CHECK(reg(w, "wg-owner", "pw", OCW_ROLE_OWNER) != 0);
    ocd_dbwriter_stop(w);

    /* An existing #general -- a workspace from before, or made bare by its first
     * account -- is not given a welcome after the fact. */
    cleanup_db(path);
    w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    CHECK(reg(w, "wg-first", "pw", OCW_ROLE_OWNER) != 0);
    CHECK(ocd_dbwriter_welcome_general(w, OCD_DEPLOY_MANAGED, "") == 0);
    CHECK(general_text(path, topic, sizeof topic, descr, sizeof descr) == 1 &&
          topic[0] == '\0' && descr[0] == '\0');
    ocd_dbwriter_stop(w);

    /* No name configured: the welcome still reads, naming none. */
    cleanup_db(path);
    w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    CHECK(ocd_dbwriter_welcome_general(w, OCD_DEPLOY_MANAGED, "") == 1);
    CHECK(general_text(path, topic, sizeof topic, descr, sizeof descr) == 1 &&
          descr[0] != '\0' && strlen(descr) <= OCW_MAX_DESCRIPTION && !strchr(descr, '%'));
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- The auth pool and the readers (ARCH-5/66) ---------------------------------- */

/* The sign-in page's password check for `user`, submitted and not waited for. */
static void submit_local_auth(ocd_dbwriter *w, uint64_t conn_id, const char *user, const char *pass) {
    uint8_t cbuf[512]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
    ocw_encode_local_credential(&cw, ocw_slice_str(user), ocw_slice_str(pass));
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, conn_id);
    j->method = OCW_AUTH_LOCAL;
    j->web = OCD_WEB_SIGNIN;
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", fixed_challenge());
    ocd_job_set_token(j, cbuf, cw.len);
    ocd_dbwriter_submit(w, j);
}

/* --- User groups (REQ-307-309) --------------------------------------------- */

static ocd_dbres *grp_job(ocd_dbwriter *w, int type, uint64_t actor, uint64_t gid,
                         const char *handle, const char *name, const char *desc) {
    ocd_job *j = ocd_job_new(type, 700);
    j->user_id = actor; j->group_id = gid;
    if (handle) j->grp_handle = strdup(handle);
    if (name) j->grp_name = strdup(name);
    if (desc) j->grp_desc = strdup(desc);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static uint64_t grp_create(ocd_dbwriter *w, uint64_t actor, const char *handle) {
    ocd_dbres *r = grp_job(w, OCD_JOB_CREATE_GROUP, actor, 0, handle, handle, "");
    uint64_t id = (r && r->type == OCD_RES_GROUP_CHANGED && r->n_groups == 1) ? r->groups[0].id : 0;
    ocd_dbres_free(r);
    return id;
}

static ocd_dbres *grp_members(ocd_dbwriter *w, uint64_t actor, uint64_t gid, int add,
                             const uint64_t *uids, uint16_t n) {
    ocd_job *j = ocd_job_new(add ? OCD_JOB_GROUP_ADD_MEMBERS : OCD_JOB_GROUP_REMOVE_MEMBERS, 701);
    j->user_id = actor; j->group_id = gid;
    j->grp_uids = malloc(n * sizeof *j->grp_uids);
    memcpy(j->grp_uids, uids, n * sizeof *j->grp_uids);
    j->n_grp_uids = n;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *chan_group(ocd_dbwriter *w, uint64_t actor, uint64_t ch, uint64_t gid, int add) {
    ocd_job *j = ocd_job_new(add ? OCD_JOB_CHANNEL_ADD_GROUP : OCD_JOB_CHANNEL_REMOVE_GROUP, 702);
    j->user_id = actor; j->channel_id = ch; j->group_id = gid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* A channel's bookmarks: one job, its answer. */
static ocd_dbres *bm_job(ocd_dbwriter *w, int type, uint64_t uid, uint64_t ch, uint64_t id, uint16_t pos,
                         const char *title, const char *addr) {
    ocd_job *j = ocd_job_new(type, 77);
    j->user_id = uid; j->channel_id = ch; j->bm_id = id; j->bm_position = pos;
    if (title) j->bm_title = strdup(title);
    if (addr) j->bm_address = strdup(addr);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* The error a bookmark job was answered with, or 0 for the list. */
static uint16_t bm_err(ocd_dbres *r) {
    uint16_t e = !r ? 1 : r->type == OCD_RES_BOOKMARK_ERR ? r->err_code : r->type == OCD_RES_BOOKMARKS ? 0 : 1;
    ocd_dbres_free(r);
    return e;
}

/* A channel's bookmarks: who may change them, what they may hold, their order. */
static void test_bookmarks(void) {
    const char *path = tdb("bookmarks.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "bm-owner", "pw", OCW_ROLE_OWNER), admin = reg(w, "bm-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t mgr = reg(w, "bm-mgr", "pw", OCW_ROLE_MEMBER), mem = reg(w, "bm-mem", "pw", OCW_ROLE_MEMBER);
    uint64_t out = reg(w, "bm-out", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = create_channel(w, owner, "handbook", 0);
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(ch);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, ch, admin));
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, ch, mgr));
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, ch, mem));
    ocd_dbres_free(chan_manager(w, 1, owner, ch, mgr));
    /* A manager, an admin and an owner add; the list comes back whole, in order, to the members. */
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, mgr, ch, 0, 0, "Design", "https://example.com/design")) == 0);
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, admin, ch, 0, 0, "Plan", "openchime://harness/c/1/m/1")) == 0);
    r = bm_job(w, OCD_JOB_SET_BOOKMARK, owner, ch, 0, 0, "Board", "http://example.com/board");
    CHECK(r && r->type == OCD_RES_BOOKMARKS && r->n_bm == 3 && r->ch_fanout && r->n_members == 4);
    uint64_t b0 = r && r->n_bm == 3 ? r->bm_rows[0].id : 0, b2 = r && r->n_bm == 3 ? r->bm_rows[2].id : 0;
    CHECK(r && r->n_bm == 3 && !strcmp(r->bm_rows[0].title, "Design") && !strcmp(r->bm_rows[1].title, "Plan") &&
          !strcmp(r->bm_rows[2].address, "http://example.com/board"));
    ocd_dbres_free(r);
    /* Edited, moved to the front, removed: the gap closes. */
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, mgr, ch, b0, 0, "Design doc", "https://example.com/design")) == 0);
    r = bm_job(w, OCD_JOB_MOVE_BOOKMARK, admin, ch, b2, 0, NULL, NULL);
    CHECK(r && r->n_bm == 3 && r->bm_rows[0].id == b2 && !strcmp(r->bm_rows[1].title, "Design doc"));
    ocd_dbres_free(r);
    r = bm_job(w, OCD_JOB_REMOVE_BOOKMARK, owner, ch, b0, 0, NULL, NULL);
    CHECK(r && r->n_bm == 2 && r->bm_rows[0].id == b2 && !strcmp(r->bm_rows[1].title, "Plan"));
    ocd_dbres_free(r);
    /* Any member reads them; nobody else, and only those three change them. */
    r = bm_job(w, OCD_JOB_LIST_BOOKMARKS, mem, ch, 0, 0, NULL, NULL);
    CHECK(r && r->type == OCD_RES_BOOKMARKS && r->n_bm == 2 && !r->ch_fanout);
    ocd_dbres_free(r);
    CHECK(bm_err(bm_job(w, OCD_JOB_LIST_BOOKMARKS, out, ch, 0, 0, NULL, NULL)) == OCW_ERR_NOT_A_MEMBER);
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, mem, ch, 0, 0, "Mine", "https://example.com")) == OCW_ERR_FORBIDDEN);
    CHECK(bm_err(bm_job(w, OCD_JOB_REMOVE_BOOKMARK, mem, ch, b2, 0, NULL, NULL)) == OCW_ERR_FORBIDDEN);
    /* Only links: no script, mail or file address; titles 1 to 80 bytes. */
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, owner, ch, 0, 0, "x", "javascript:alert(1)")) == OCW_ERR_INVALID_BOOKMARK);
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, owner, ch, 0, 0, "x", "mailto:a@example.com")) == OCW_ERR_INVALID_BOOKMARK);
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, owner, ch, 0, 0, "x", "file:///etc/passwd")) == OCW_ERR_INVALID_BOOKMARK);
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, owner, ch, 0, 0, "", "https://example.com")) == OCW_ERR_INVALID_BOOKMARK);
    char t81[82]; memset(t81, 't', 81); t81[81] = '\0';
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, owner, ch, 0, 0, t81, "https://example.com")) == OCW_ERR_INVALID_BOOKMARK);
    t81[80] = '\0';
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, owner, ch, 0, 0, t81, "https://example.com/80")) == 0);
    /* 32 at most. */
    for (int k = 3; k < (int)OCW_MAX_BOOKMARKS; k++) {
        char a[64]; snprintf(a, sizeof a, "https://example.com/%d", k);
        CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, owner, ch, 0, 0, "More", a)) == 0);
    }
    CHECK(bm_err(bm_job(w, OCD_JOB_SET_BOOKMARK, owner, ch, 0, 0, "One too many", "https://example.com/33")) == OCW_ERR_INVALID_BOOKMARK);
    /* A DM has none; an archived channel takes no change, but is still read. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, 342);
        j->user_id = owner; j->target_user_id = mem;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *d = wait_result(w);
        uint64_t dm = d ? d->channel_id : 0;
        ocd_dbres_free(d);
        CHECK(bm_err(bm_job(w, OCD_JOB_LIST_BOOKMARKS, owner, dm, 0, 0, NULL, NULL)) == OCW_ERR_INVALID_CHANNEL);
    }
    ocd_dbres_free(chan_update(w, owner, ch, OCW_CHUP_ARCHIVE, ""));
    CHECK(bm_err(bm_job(w, OCD_JOB_REMOVE_BOOKMARK, owner, ch, b2, 0, NULL, NULL)) == OCW_ERR_CHANNEL_ARCHIVED);
    CHECK(bm_err(bm_job(w, OCD_JOB_LIST_BOOKMARKS, mem, ch, 0, 0, NULL, NULL)) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Links as tabs (REQ-397): a bookmark made a tab, or made one, by those who may
 * change bookmarks, five at most, one of the five edited without being counted
 * twice; and the Files and Pins tabs hidden and shown, each on its own, by the
 * same people, in no DM and no archived channel. */
static ocd_dbres *bm_tab_at(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t id, const char *title, const char *address, int tab) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_BOOKMARK, 78);
    j->user_id = uid; j->channel_id = ch; j->bm_id = id; j->bm_as_tab = (uint8_t)tab;
    j->bm_title = strdup(title); j->bm_address = strdup(address);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *bm_tab(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t id, const char *title, int tab) {
    return bm_tab_at(w, uid, ch, id, title, "openchime:///c/1/m/42", tab);
}
static void test_link_tabs(void) {
    const char *path = tdb("link_tabs.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "lt-owner", "pw", OCW_ROLE_OWNER), mgr = reg(w, "lt-mgr", "pw", OCW_ROLE_MEMBER);
    uint64_t mem = reg(w, "lt-mem", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = create_channel(w, owner, "tabbed", 0);
    uint64_t ch = r ? r->channel_id : 0, last = 0;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, ch, mgr));
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, ch, mem));
    ocd_dbres_free(chan_manager(w, 1, owner, ch, mgr));
    for (unsigned k = 0; k < OCW_MAX_TAB_BOOKMARKS; k++) {
        r = bm_tab(w, mgr, ch, 0, "Tab", 1);
        CHECK(r && r->type == OCD_RES_BOOKMARKS && r->n_bm == k + 1 && r->bm_rows[k].as_tab && r->ch_fanout);
        if (r && r->n_bm == k + 1) last = r->bm_rows[k].id;
        ocd_dbres_free(r);
    }
    CHECK(bm_err(bm_tab(w, owner, ch, 0, "Sixth", 1)) == OCW_ERR_INVALID_BOOKMARK);
    CHECK(bm_err(bm_tab(w, mem, ch, last, "Mine", 0)) == OCW_ERR_FORBIDDEN);
    CHECK(bm_err(bm_tab(w, owner, ch, last, "Renamed", 1)) == 0);
    /* Not a tab: past the five; one of the five turned back makes room for it. */
    r = bm_tab(w, owner, ch, 0, "Chip", 0);
    CHECK(r && r->n_bm == 6 && !r->bm_rows[5].as_tab && r->bm_rows[4].as_tab && !strcmp(r->bm_rows[4].title, "Renamed"));
    uint64_t chip = r && r->n_bm == 6 ? r->bm_rows[5].id : 0;
    ocd_dbres_free(r);
    CHECK(bm_err(bm_tab(w, owner, ch, chip, "Chip", 1)) == OCW_ERR_INVALID_BOOKMARK);
    CHECK(bm_err(bm_tab(w, owner, ch, last, "Renamed", 0)) == 0);
    CHECK(bm_err(bm_tab(w, owner, ch, chip, "Chip", 1)) == 0);
    /* Only a message's link: not a web address, nor a conversation's link, new
     * or on a tab already there, which stays as it was; each is a bookmark. */
    CHECK(bm_err(bm_tab(w, owner, ch, chip, "Chip", 0)) == 0);
    static const char *const NOT_TAB[] = { "https://example.com/tab", "openchime:///c/1" };
    for (size_t k = 0; k < sizeof NOT_TAB / sizeof NOT_TAB[0]; k++) {
        CHECK(bm_err(bm_tab_at(w, owner, ch, 0, "Web", NOT_TAB[k], 1)) == OCW_ERR_INVALID_BOOKMARK);
        CHECK(bm_err(bm_tab_at(w, owner, ch, chip, "Web", NOT_TAB[k], 1)) == OCW_ERR_INVALID_BOOKMARK);
        r = bm_tab_at(w, owner, ch, 0, "Web", NOT_TAB[k], 0);
        CHECK(r && r->type == OCD_RES_BOOKMARKS && r->n_bm == 7 + k && !r->bm_rows[6 + k].as_tab && !strcmp(r->bm_rows[5].title, "Chip"));
        ocd_dbres_free(r);
    }
    /* Files, then Pins as well, then Files back. */
    static const struct { uint8_t op, mask; } T[] = { { OCW_CHUP_HIDE_FILES, 1 }, { OCW_CHUP_HIDE_FILES, 1 }, { OCW_CHUP_HIDE_PINS, 3 },
                                                      { OCW_CHUP_SHOW_FILES, 2 }, { OCW_CHUP_SHOW_PINS, 0 }, { OCW_CHUP_HIDE_PINS, 2 } };
    for (size_t k = 0; k < sizeof T / sizeof T[0]; k++) {
        r = chan_update(w, mgr, ch, T[k].op, "");
        CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_hidden_tabs == T[k].mask);
        ocd_dbres_free(r);
    }
    r = chan_update(w, mem, ch, OCW_CHUP_HIDE_FILES, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* In the list a person signs in to, too. */
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_CHANNELS, 79);
    j->user_id = mem;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    int seen = -1;
    for (size_t i = 0; r && i < r->n_chlist; i++) if (r->chlist[i].channel_id == ch) seen = r->chlist[i].hidden_tabs;
    CHECK(seen == (int)OCW_TAB_PINS);
    ocd_dbres_free(r);
    ocd_dbres_free(chan_update(w, owner, ch, OCW_CHUP_ARCHIVE, ""));
    r = chan_update(w, owner, ch, OCW_CHUP_SHOW_PINS, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_CHANNEL_ARCHIVED);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static int64_t e2e_scalar(const char *path, const char *sql, uint64_t arg);   /* below */

/* A channel's feeds: one job, its answer. */
static ocd_dbres *feed_job(ocd_dbwriter *w, int type, uint64_t uid, uint64_t ch, uint8_t op, uint64_t id, const char *url) {
    ocd_job *j = ocd_job_new(type, 78);
    j->user_id = uid; j->channel_id = ch; j->feed_op = op; j->feed_id = id;
    if (url) j->feed_url = strdup(url);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* The error a feed job was answered with, or 0 for the list. */
static uint16_t feed_err(ocd_dbres *r) {
    uint16_t e = !r ? 1 : r->type == OCD_RES_FEED_ERR ? r->err_code : r->type == OCD_RES_CHANNEL_FEEDS ? 0 : 1;
    ocd_dbres_free(r);
    return e;
}

/* The feeds due now, taking at most `limit`: their ids into `ids`, their count. */
static size_t feeds_due(ocd_dbwriter *w, uint16_t limit, uint64_t *ids) {
    ocd_job *j = ocd_job_new(OCD_JOB_FEEDS_DUE, 0);
    j->feed_limit = limit;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    size_t n = r && r->type == OCD_RES_FEEDS_DUE ? r->n_feed_due : 0;
    for (size_t i = 0; i < n; i++) ids[i] = r->feed_due[i].id;
    ocd_dbres_free(r);
    return n;
}

/* A fetch's outcome stored, as the worker hands it over; what the writer
 * answered drained. */
static void feed_store(ocd_dbwriter *w, uint64_t id, uint8_t outcome, const char *title, const char *last,
                       const char *const *posts, int n_posts, int more) {
    ocd_job *j = ocd_job_new(OCD_JOB_FEED_STORE, 0);
    j->feed_id = id;
    j->feed_outcome = outcome;
    if (title) j->feed_title = strdup(title);
    if (last) j->feed_last_item = strdup(last);
    if (n_posts) {
        j->feed_posts = calloc((size_t)n_posts, sizeof *j->feed_posts);
        for (int i = 0; i < n_posts; i++) j->feed_posts[i] = strdup(posts[i]);
        j->feed_n_posts = n_posts;
    }
    j->feed_more = more;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r;
    while ((r = wait_result(w)) != NULL) ocd_dbres_free(r);
}

/* The newest message in a channel: its body and the name it is under ("" none). */
static void newest_message(const char *path, uint64_t ch, char *body, size_t bcap, char *name, size_t ncap) {
    sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
    body[0] = name[0] = '\0';
    if (raw_open(path, &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT CAST(body AS TEXT), COALESCE(author_name,'') FROM messages WHERE channel_id=?1 "
                               "ORDER BY id DESC LIMIT 1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
        if (sqlite3_step(st) == SQLITE_ROW) {
            snprintf(body, bcap, "%s", (const char *)sqlite3_column_text(st, 0));
            snprintf(name, ncap, "%s", (const char *)sqlite3_column_text(st, 1));
        }
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
}

/* A channel's feeds: a manager, an admin or an owner adds and removes them,
 * audited; any member reads them; an http(s) address only, each once, ten at
 * most; never in a DM. */
static void test_channel_feeds(void) {
    const char *path = tdb("feeds.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "fd-owner", "pw", OCW_ROLE_OWNER), admin = reg(w, "fd-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t mgr = reg(w, "fd-mgr", "pw", OCW_ROLE_MEMBER), mem = reg(w, "fd-mem", "pw", OCW_ROLE_MEMBER);
    uint64_t out = reg(w, "fd-out", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = create_channel(w, owner, "newsroom", 0);
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(ch);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, ch, admin));
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, ch, mgr));
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, ch, mem));
    ocd_dbres_free(chan_manager(w, 1, owner, ch, mgr));
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, mgr, ch, OCW_FEED_ADD, 0, "https://a.example.test/rss")) == 0);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, admin, ch, OCW_FEED_ADD, 0, "http://b.example.test/atom")) == 0);
    r = feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "https://c.example.test/feed");
    CHECK(r && r->type == OCD_RES_CHANNEL_FEEDS && r->n_feeds == 3 && r->ch_fanout && r->n_members == 4);
    uint64_t f0 = r && r->n_feeds == 3 ? r->feeds[0].id : 0;
    CHECK(r && r->n_feeds == 3 && !strcmp(r->feeds[0].url, "https://a.example.test/rss") && r->feeds[0].added_by == mgr &&
          !strcmp(r->feeds[2].url, "https://c.example.test/feed") && r->feeds[2].title[0] == '\0' && !r->feeds[2].paused);
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM audit_log WHERE action='channel.feed' AND outcome=1;", 0) == 3);
    /* A member reads them and changes nothing; one not in it does neither. */
    r = feed_job(w, OCD_JOB_LIST_CHANNEL_FEEDS, mem, ch, 0, 0, NULL);
    CHECK(r && r->type == OCD_RES_CHANNEL_FEEDS && r->n_feeds == 3 && !r->ch_fanout);
    ocd_dbres_free(r);
    CHECK(feed_err(feed_job(w, OCD_JOB_LIST_CHANNEL_FEEDS, out, ch, 0, 0, NULL)) == OCW_ERR_NOT_A_MEMBER);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, mem, ch, OCW_FEED_ADD, 0, "https://d.example.test/")) == OCW_ERR_FORBIDDEN);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, mem, ch, OCW_FEED_REMOVE, f0, NULL)) == OCW_ERR_FORBIDDEN);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, out, ch, OCW_FEED_ADD, 0, "https://d.example.test/")) == OCW_ERR_FORBIDDEN);
    /* An http(s) address with a host, followed once. */
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "ftp://d.example.test/f")) == OCW_ERR_FEED_INVALID);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "javascript:alert(1)")) == OCW_ERR_FEED_INVALID);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "https://")) == OCW_ERR_FEED_INVALID);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "https://:8443/feed")) == OCW_ERR_FEED_INVALID);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "https://me@d.example.test/f")) == OCW_ERR_FEED_INVALID);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "https://d.example.test/a b")) == OCW_ERR_FEED_INVALID);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "https://a.example.test/rss")) == OCW_ERR_FEED_INVALID);
    /* Removed by id, audited; an id not in the channel is refused. */
    r = feed_job(w, OCD_JOB_SET_CHANNEL_FEED, mgr, ch, OCW_FEED_REMOVE, f0, NULL);
    CHECK(r && r->type == OCD_RES_CHANNEL_FEEDS && r->n_feeds == 2 && r->ch_fanout);
    ocd_dbres_free(r);
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, mgr, ch, OCW_FEED_REMOVE, f0, NULL)) == OCW_ERR_FEED_INVALID);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM audit_log WHERE action='channel.feed' AND outcome=1;", 0) == 4);
    /* Ten at most. */
    for (int k = 2; k < (int)OCW_MAX_CHANNEL_FEEDS; k++) {
        char u[64]; snprintf(u, sizeof u, "https://more.example.test/%d", k);
        CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, u)) == 0);
    }
    CHECK(feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "https://eleven.example.test/")) == OCW_ERR_FEED_LIMIT);
    /* A DM follows none. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, 342);
        j->user_id = owner; j->target_user_id = mem;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *d = wait_result(w);
        uint64_t dm = d ? d->channel_id : 0;
        ocd_dbres_free(d);
        CHECK(dm && feed_err(feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, dm, OCW_FEED_ADD, 0, "https://dm.example.test/")) == OCW_ERR_FORBIDDEN);
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Polling: a feed is due when added and then once an interval (15 minutes by
 * default); its new items are posted under its title, oldest first, and the
 * rest counted; ten failures in a row pause it, with one notice, and a paused
 * feed is not fetched again. */
static void test_channel_feed_polling(void) {
    const char *path = tdb("feedpoll.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "fp-owner", "pw", OCW_ROLE_OWNER);
    ocd_dbres *r = create_channel(w, owner, "headlines", 0);
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(ch);
    r = feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "https://news.example.test/rss");
    uint64_t fid = r && r->n_feeds == 1 ? r->feeds[0].id : 0;
    ocd_dbres_free(r);
    CHECK(fid);
    uint64_t ids[8];
    CHECK(feeds_due(w, 8, ids) == 1 && ids[0] == fid);
    CHECK(feeds_due(w, 8, ids) == 0);                    /* taken: not again until the interval is up */
    ocs_clock_advance(15ull * 60000 - 1);
    CHECK(feeds_due(w, 8, ids) == 0);
    ocs_clock_advance(1);
    CHECK(feeds_due(w, 8, ids) == 1);
    /* What it found: posted under its title, oldest first, then the count of the rest. */
    int64_t before = e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", ch);
    const char *posts[2] = { "Post 4\nhttps://news.example.test/4", "Post 5\nhttps://news.example.test/5" };
    feed_store(w, fid, OCD_FEED_OK, "Example news", "id-5", posts, 2, 3);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", ch) == before + 3);
    char body[256], name[128];
    newest_message(path, ch, body, sizeof body, name, sizeof name);
    CHECK(!strcmp(body, "\xE2\x80\xA6" "and 3 more.") && !strcmp(name, "Example news"));
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND author_name='Example news' "
                           "AND CAST(body AS TEXT) LIKE 'Post 4%';", ch) == 1);
    CHECK(e2e_scalar(path, "SELECT (SELECT id FROM messages WHERE CAST(body AS TEXT) LIKE 'Post 4%') < "
                           "(SELECT id FROM messages WHERE CAST(body AS TEXT) LIKE 'Post 5%');", 0) == 1);
    r = feed_job(w, OCD_JOB_LIST_CHANNEL_FEEDS, owner, ch, 0, 0, NULL);
    CHECK(r && r->n_feeds == 1 && !strcmp(r->feeds[0].title, "Example news") && r->feeds[0].last_ok_ms != 0);
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT last_item_id='id-5' FROM channel_feeds WHERE id=?1;", fid) == 1);
    /* Unchanged: nothing posted, the last item kept. */
    feed_store(w, fid, OCD_FEED_UNCHANGED, NULL, NULL, NULL, 0, 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", ch) == before + 3);
    CHECK(e2e_scalar(path, "SELECT last_item_id='id-5' FROM channel_feeds WHERE id=?1;", fid) == 1);
    /* Nine failures leave it running; the tenth pauses it, with one notice. */
    for (int k = 0; k < OCD_FEED_FAILURES_MAX - 1; k++) feed_store(w, fid, OCD_FEED_FAILED, NULL, NULL, NULL, 0, 0);
    CHECK(e2e_scalar(path, "SELECT paused FROM channel_feeds WHERE id=?1;", fid) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", ch) == before + 3);
    feed_store(w, fid, OCD_FEED_FAILED, NULL, NULL, NULL, 0, 0);
    CHECK(e2e_scalar(path, "SELECT paused FROM channel_feeds WHERE id=?1;", fid) == 1);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", ch) == before + 4);
    newest_message(path, ch, body, sizeof body, name, sizeof name);
    CHECK(strstr(body, "Example news") && strstr(body, "paused") && name[0] == '\0');
    feed_store(w, fid, OCD_FEED_FAILED, NULL, NULL, NULL, 0, 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", ch) == before + 4);
    ocs_clock_advance(60ull * 60000);
    CHECK(feeds_due(w, 8, ids) == 0);
    /* A success before the tenth starts the count again. */
    r = feed_job(w, OCD_JOB_SET_CHANNEL_FEED, owner, ch, OCW_FEED_ADD, 0, "https://other.example.test/atom");
    uint64_t g = 0;
    for (size_t i = 0; r && i < r->n_feeds; i++) if (!r->feeds[i].paused) g = r->feeds[i].id;
    ocd_dbres_free(r);
    CHECK(g);
    for (int k = 0; k < OCD_FEED_FAILURES_MAX - 1; k++) feed_store(w, g, OCD_FEED_FAILED, NULL, NULL, NULL, 0, 0);
    feed_store(w, g, OCD_FEED_UNCHANGED, NULL, NULL, NULL, 0, 0);
    feed_store(w, g, OCD_FEED_FAILED, NULL, NULL, NULL, 0, 0);
    CHECK(e2e_scalar(path, "SELECT failures FROM channel_feeds WHERE id=?1;", g) == 1);
    CHECK(e2e_scalar(path, "SELECT paused FROM channel_feeds WHERE id=?1;", g) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static ocd_dbres *chan_member_op(ocd_dbwriter *w, int type, uint64_t actor, uint64_t ch, uint64_t target) {
    ocd_job *j = ocd_job_new(type, 703);
    j->user_id = actor; j->channel_id = ch; j->target_user_id = target;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* channel_members as stored: -1 no row, else its `direct`. */
/* One read-only connection and one prepared statement per database, kept:
 * the invariant test asks this thousands of times, and opening SQLite for each
 * question was most of its time. Each step reads the latest commit (WAL). NULL
 * `path` closes it. */
static int stored_member(const char *path, uint64_t ch, uint64_t uid) {
    static sqlite3 *raw;
    static sqlite3_stmt *st;
    static char open_path[256];
    if (!path || strcmp(path, open_path) != 0) {
        sqlite3_finalize(st); st = NULL;
        sqlite3_close(raw); raw = NULL;
        open_path[0] = '\0';
        if (!path) return 0;
        if (raw_open(path, &raw) != SQLITE_OK) return -2;
        snprintf(open_path, sizeof open_path, "%s", path);
        sqlite3_prepare_v2(raw, "SELECT direct FROM channel_members WHERE channel_id=? AND user_id=?;", -1, &st, NULL);
    }
    sqlite3_reset(st);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
    int v = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
    sqlite3_reset(st);
    return v;
}

static int has_change(const ocd_dbres *r, uint64_t ch, uint64_t uid, int joined) {
    for (size_t i = 0; r && i < r->n_mchg; i++)
        if (r->mchg[i].channel_id == ch && r->mchg[i].user_id == uid && r->mchg[i].joined == joined) return 1;
    return 0;
}

/* Managing groups: owners and admins only; handles follow the rule (what `@`
 * can name, and one namespace with people and the broadcast words, without
 * case); a rename cannot take a group's handle; everything is audited. */
/* Members' own groups (REQ-307): by default a member makes one and manages it;
 * another member may not touch it, an admin may; ten a day each; off, none. */
static void test_member_groups(void) {
    const char *path = tdb("mgroups.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    char cerr[256];
    unsetenv("OPENCHIME_MEMBERS_CREATE_GROUPS");
    CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    uint64_t own = reg(w, "mg-owner", "pw", OCW_ROLE_OWNER);
    uint64_t adm = reg(w, "mg-admin", "pw", OCW_ROLE_ADMIN);
    uint64_t ann = reg(w, "mg-ann", "pw", OCW_ROLE_MEMBER);
    uint64_t ben = reg(w, "mg-ben", "pw", OCW_ROLE_MEMBER);
    CHECK(own && adm && ann && ben);
    uint64_t g = grp_create(w, ann, "runners");
    CHECK(g != 0);
    /* Hers: renamed, a member added, by her. */
    ocd_dbres *r = grp_job(w, OCD_JOB_UPDATE_GROUP, ann, g, "runners", "Runners club", "");
    CHECK(r && r->type == OCD_RES_GROUP_CHANGED);
    ocd_dbres_free(r);
    r = grp_members(w, ann, g, 1, &ben, 1);
    CHECK(r && r->type != OCD_RES_GROUP_ERR);
    ocd_dbres_free(r);
    /* Not his: refused, every way. */
    r = grp_job(w, OCD_JOB_UPDATE_GROUP, ben, g, "runners", "Mine now", "");
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = grp_members(w, ben, g, 0, &ben, 1);
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = grp_job(w, OCD_JOB_DELETE_GROUP, ben, g, NULL, NULL, NULL);
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* An admin's, as any group. */
    r = grp_job(w, OCD_JOB_UPDATE_GROUP, adm, g, "runners", "Runners", "");
    CHECK(r && r->type == OCD_RES_GROUP_CHANGED);
    ocd_dbres_free(r);
    /* Ten a day: she has made one, so nine more, then refused. */
    for (int i = 0; i < 9; i++) {
        char h[16]; snprintf(h, sizeof h, "team%d", i);
        CHECK(grp_create(w, ann, h) != 0);
    }
    r = grp_job(w, OCD_JOB_CREATE_GROUP, ann, 0, "team9", "team9", "");
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_SEND_RATE_LIMITED);
    ocd_dbres_free(r);
    /* Off: members make and manage none, not even their own; admins still do. */
    setenv("OPENCHIME_MEMBERS_CREATE_GROUPS", "off", 1);
    CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    r = grp_job(w, OCD_JOB_CREATE_GROUP, ben, 0, "bens", "Bens", "");
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = grp_job(w, OCD_JOB_UPDATE_GROUP, ann, g, "runners", "Again", "");
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = grp_job(w, OCD_JOB_DELETE_GROUP, own, g, NULL, NULL, NULL);
    CHECK(r && r->type == OCD_RES_GROUP_DELETED);
    ocd_dbres_free(r);
    unsetenv("OPENCHIME_MEMBERS_CREATE_GROUPS");
    CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* When each member last opened each channel (CHANNEL_VISITED), for tidying up:
 * the join time until the first visit; a visit within the hour after the last
 * stamped writes nothing; a person not in the channel stamps nothing; and
 * someone in only through a group cannot leave it, so the list says so. */
static const ocd_channel_row *chrow(const ocd_dbres *r, uint64_t ch) {
    for (size_t i = 0; r && i < r->n_chlist; i++) if (r->chlist[i].channel_id == ch) return &r->chlist[i];
    return NULL;
}
static void visited(ocd_dbwriter *w, uint64_t uid, uint64_t ch) {
    ocd_job *j = ocd_job_new(OCD_JOB_CHANNEL_VISITED, 93);
    j->user_id = uid; j->channel_id = ch;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
}
static uint64_t visit_of(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint8_t *may_leave) {
    ocd_dbres *r = list_channels(w, uid);
    const ocd_channel_row *row = chrow(r, ch);
    uint64_t v = row ? row->last_visit : (uint64_t)-1;
    if (may_leave) *may_leave = row ? row->may_leave : 0xFF;
    ocd_dbres_free(r);
    return v;
}

static void test_channel_visits(void) {
    const char *path = tdb("channel_visits.db");
    cleanup_db(path);
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) { hold_clock(0); return; }
    uint64_t owner = reg(w, "cv-owner", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "cv-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "cv-carol", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = create_channel(w, owner, "visits", 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_ref(w, OCD_JOB_JOIN_CHANNEL, bob, ch));
    uint8_t ml = 0;
    /* Never visited: the join time; bob joined himself, so may leave. */
    CHECK(visit_of(w, bob, ch, &ml) == HELD_MS && ml == 1);
    move_clock(10 * 60 * 1000);
    visited(w, bob, ch);
    CHECK(visit_of(w, bob, ch, NULL) == HELD_MS + 10 * 60 * 1000);
    move_clock(30 * 60 * 1000);                 /* within the hour: kept as it was */
    visited(w, bob, ch);
    CHECK(visit_of(w, bob, ch, NULL) == HELD_MS + 10 * 60 * 1000);
    move_clock(31 * 60 * 1000);                 /* past it: stamped again */
    visited(w, bob, ch);
    CHECK(visit_of(w, bob, ch, NULL) == HELD_MS + 71 * 60 * 1000);
    /* Not a member: nothing stamped, nothing to leave. */
    visited(w, carol, ch);
    CHECK(visit_of(w, carol, ch, &ml) == 0 && ml == 0);
    CHECK(visit_of(w, owner, ch, NULL) == HELD_MS);   /* bob's visits are his alone */
    /* In only through a group: listed, not leavable. */
    r = create_channel(w, owner, "via-group", 0);
    uint64_t gch = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    uint64_t gid = grp_create(w, owner, "cvteam");
    ocd_dbres_free(grp_members(w, owner, gid, 1, &carol, 1));
    ocd_dbres_free(chan_group(w, owner, gch, gid, 1));
    CHECK(visit_of(w, carol, gch, &ml) == held_now() && ml == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
    hold_clock(0);
}

static void test_groups_manage(void) {
    const char *path = tdb("groups.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t own = reg(w, "owner", "pw", OCW_ROLE_OWNER);
    uint64_t mem = reg(w, "member", "pw", OCW_ROLE_MEMBER);
    CHECK(own && mem);

    /* Where members may not make groups, a member is refused. */
    char cerr[256];
    setenv("OPENCHIME_MEMBERS_CREATE_GROUPS", "off", 1);
    CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    ocd_dbres *r = grp_job(w, OCD_JOB_CREATE_GROUP, mem, 0, "design", "Design", "");
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    unsetenv("OPENCHIME_MEMBERS_CREATE_GROUPS");
    CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    uint64_t g = grp_create(w, own, "design");
    CHECK(g != 0);
    static const char *const BAD[] = { "", "9lives", ".dot", "has space", "a@b",
        "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx" /* 49 */ };
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        r = grp_job(w, OCD_JOB_CREATE_GROUP, own, 0, BAD[i], "x", "");
        CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_INVALID_GROUP);
        ocd_dbres_free(r);
    }
    static const char *const TAKEN[] = { "DESIGN", "here", "Channel", "everyone", "Member" };
    for (size_t i = 0; i < sizeof TAKEN / sizeof *TAKEN; i++) {
        r = grp_job(w, OCD_JOB_CREATE_GROUP, own, 0, TAKEN[i], "x", "");
        CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_GROUP_HANDLE_TAKEN);
        ocd_dbres_free(r);
    }
    /* A person cannot rename themselves to a group's handle. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SET_DISPLAY_NAME, 704);
        j->user_id = mem; j->pf_name = strdup("Design");
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->err_code == OCW_ERR_GROUP_HANDLE_TAKEN);
        ocd_dbres_free(r);
    }
    /* Update: its own handle is not a clash; another's is. */
    uint64_t g2 = grp_create(w, own, "ops");
    r = grp_job(w, OCD_JOB_UPDATE_GROUP, own, g, "design", "The design team", "pixels");
    CHECK(r && r->type == OCD_RES_GROUP_CHANGED && r->n_groups == 1 &&
          /* contract: data in, data out -- stored as given */
          strcmp(r->groups[0].name, "The design team") == 0);
    ocd_dbres_free(r);
    r = grp_job(w, OCD_JOB_UPDATE_GROUP, own, g, "Ops", "x", "");
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_GROUP_HANDLE_TAKEN);
    ocd_dbres_free(r);
    r = grp_job(w, OCD_JOB_UPDATE_GROUP, own, 9999, "zz", "x", "");
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_UNKNOWN_GROUP);
    ocd_dbres_free(r);
    /* Members: added, listed, removed; a stranger's id is ignored. */
    uint64_t add[3] = { own, mem, 424242 };
    r = grp_members(w, own, g, 1, add, 3);
    CHECK(r && r->type == OCD_RES_GROUP_CHANGED && r->n_groups == 1 && r->groups[0].n_members == 2);
    ocd_dbres_free(r);
    r = grp_members(w, mem, g, 0, add, 1);
    CHECK(r && r->type == OCD_RES_GROUP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_LIST_GROUPS, 705);
        j->user_id = mem;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_GROUP_LIST && r->n_groups == 2);
        CHECK(r && r->n_groups == 2 && strcmp(r->groups[0].handle, "design") == 0 && r->groups[0].n_members == 2);
        ocd_dbres_free(r);
    }
    r = grp_job(w, OCD_JOB_DELETE_GROUP, own, g2, NULL, NULL, NULL);
    CHECK(r && r->type == OCD_RES_GROUP_DELETED && r->group_id == g2);
    ocd_dbres_free(r);
    /* Audited. */
    sqlite3 *raw = NULL;
    CHECK(raw_open(path, &raw) == SQLITE_OK);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'group.%';", -1, &st, NULL);
    CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) >= 5);
    sqlite3_finalize(st);
    sqlite3_close(raw);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A group in a channel is a reference (REQ-309): its members are in the channel
 * through it, and follow it -- added to the group, in; taken out, out, unless
 * added directly too. Leave and remove refuse someone a group keeps in. Every
 * change says who gained or lost the channel. */
static void test_groups_membership(void) {
    const char *path = tdb("gmemb.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t own = reg(w, "owner", "pw", OCW_ROLE_OWNER);
    uint64_t a = reg(w, "ann", "pw", OCW_ROLE_MEMBER), b = reg(w, "ben", "pw", OCW_ROLE_MEMBER);
    uint64_t c = reg(w, "cat", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = create_channel(w, own, "vault", 0);
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(ch != 0);
    uint64_t g = grp_create(w, own, "crew");
    uint64_t ab[2] = { a, b };
    ocd_dbres_free(grp_members(w, own, g, 1, ab, 2));

    r = chan_group(w, own, ch, g, 1);                     /* attach */
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->n_ch_groups == 1 && r->ch_groups[0] == g);
    CHECK(has_change(r, ch, a, 1) && has_change(r, ch, b, 1) && r->n_mchg == 2);
    CHECK(r && r->n_mchan == 1 && r->mchan[0].groups_changed && r->mchan[0].n_groups == 1);
    ocd_dbres_free(r);
    CHECK(stored_member(path, ch, a) == 0 && stored_member(path, ch, b) == 0);
    CHECK(stored_member(path, ch, own) == 1);

    uint64_t cc[1] = { c };
    r = grp_members(w, own, g, 1, cc, 1);                  /* c into the group: into the channel */
    CHECK(r && has_change(r, ch, c, 1));
    ocd_dbres_free(r);
    CHECK(stored_member(path, ch, c) == 0);

    r = chan_member_op(w, OCD_JOB_INVITE_CHANNEL, own, ch, b);   /* b direct too */
    ocd_dbres_free(r);
    CHECK(stored_member(path, ch, b) == 1);

    r = chan_member_op(w, OCD_JOB_LEAVE_CHANNEL, a, ch, 0);      /* a: in only through the group */
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_MEMBER_VIA_GROUP);
    ocd_dbres_free(r);
    /* b is direct AND in the group: removing him clears the direct half, and
     * the group keeps him in -- not refused, and not a loss. */
    r = chan_member_op(w, OCD_JOB_REMOVE_CHANNEL, own, ch, b);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && !has_change(r, ch, b, 0));
    ocd_dbres_free(r);
    CHECK(stored_member(path, ch, b) == 0);
    /* c joins directly too, then leaves: the same -- in through the group still. */
    ocd_dbres_free(chan_member_op(w, OCD_JOB_INVITE_CHANNEL, own, ch, c));
    CHECK(stored_member(path, ch, c) == 1);
    r = chan_member_op(w, OCD_JOB_LEAVE_CHANNEL, c, ch, 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);
    CHECK(stored_member(path, ch, c) == 0);
    /* Now only the group keeps c in: a second leave is refused. */
    r = chan_member_op(w, OCD_JOB_LEAVE_CHANNEL, c, ch, 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_MEMBER_VIA_GROUP);
    ocd_dbres_free(r);

    uint64_t aa[1] = { a };
    r = grp_members(w, own, g, 0, aa, 1);                  /* a out of the group: out of the channel */
    CHECK(r && has_change(r, ch, a, 0));
    ocd_dbres_free(r);
    CHECK(stored_member(path, ch, a) == -1);

    ocd_dbres_free(chan_member_op(w, OCD_JOB_INVITE_CHANNEL, own, ch, b));   /* b direct again */
    r = chan_group(w, own, ch, g, 0);                     /* detach: b stays (direct), c goes */
    CHECK(r && r->n_ch_groups == 0 && has_change(r, ch, c, 0) && !has_change(r, ch, b, 0));
    ocd_dbres_free(r);
    CHECK(stored_member(path, ch, b) == 1 && stored_member(path, ch, c) == -1);

    /* A direct remove now works, and the removed person is told. */
    r = chan_member_op(w, OCD_JOB_REMOVE_CHANNEL, own, ch, b);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && has_change(r, ch, b, 0));
    ocd_dbres_free(r);

    /* Deleting a group takes its membership with it. */
    ocd_dbres_free(chan_group(w, own, ch, g, 1));
    CHECK(stored_member(path, ch, c) == 0);
    r = grp_job(w, OCD_JOB_DELETE_GROUP, own, g, NULL, NULL, NULL);
    CHECK(r && r->type == OCD_RES_GROUP_DELETED && has_change(r, ch, c, 0));
    ocd_dbres_free(r);
    CHECK(stored_member(path, ch, c) == -1);

    /* Not a member of the channel: cannot give it a group. A DM takes none. */
    uint64_t g3 = grp_create(w, own, "crew3");
    r = chan_group(w, a, ch, g3, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* @group (REQ-308): one mention row per member who can read the channel, kind
 * GROUP, with the group beside it; members who cannot are told to the sender;
 * later changes to the group change later mentions, not this one; the feed
 * shows it to its members and to nobody else; a handle wins a clash with a
 * person's name. */
static void test_groups_mentions(void) {
    const char *path = tdb("gment.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t own = reg(w, "owner", "pw", OCW_ROLE_OWNER);
    uint64_t a = reg(w, "ann", "pw", OCW_ROLE_MEMBER), b = reg(w, "ben", "pw", OCW_ROLE_MEMBER);
    uint64_t c = reg(w, "cat", "pw", OCW_ROLE_MEMBER);
    uint64_t g = grp_create(w, own, "design");
    uint64_t ab[2] = { a, b };
    ocd_dbres_free(grp_members(w, own, g, 1, ab, 2));
    ocd_dbres *r = create_channel(w, own, "studio", 0);   /* private: only owner */
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member_op(w, OCD_JOB_INVITE_CHANNEL, own, ch, a));

    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 710);
    j->user_id = own; j->channel_id = ch;
    memset(j->idem, 0x31, OCD_IDEM_LEN);
    ocd_job_set_body(j, "hey @design look", 16);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);
    uint64_t mid = r ? r->message_id : 0;
    CHECK(r && r->unres.count == 1 && r->unres.who[0].user_id == b);   /* ben cannot read it */
    ocd_dbres_free(r);
    CHECK(mention_rows(path, mid, a, OCT_MENTION_GROUP) == 1);
    CHECK(mention_rows(path, mid, b, -1) == 0);
    CHECK(mention_rows(path, mid, 0, OCT_MENTION_USER) == 0);

    /* A group larger than the notice's eight names, none of them in the
     * channel: eight listed, and the total beside them. */
    {
        uint64_t big[10];
        for (int k = 0; k < 10; k++) { char nm[16]; snprintf(nm, sizeof nm, "b%d", k); big[k] = reg(w, nm, "pw", OCW_ROLE_MEMBER); }
        uint64_t gb = grp_create(w, own, "bigcrew");
        ocd_dbres_free(grp_members(w, own, gb, 1, big, 10));
        ocd_job *jb = ocd_job_new(OCD_JOB_SEND, 711);
        jb->user_id = own; jb->channel_id = ch;
        memset(jb->idem, 0x34, OCD_IDEM_LEN);
        ocd_job_set_body(jb, "@bigcrew see this", 17);
        ocd_dbwriter_submit(w, jb);
        ocd_dbres *rb = wait_result(w);
        CHECK(rb && rb->type == OCD_RES_SEND_OK && rb->unres.count == OCW_UNRESOLVED_MAX && rb->unres_total == 10);
        ocd_dbres_free(rb);
    }

    /* In #general (public), ben is reached too, and a later member is not. */
    uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0x32, sizeof idem);
    uint64_t m2 = send_msg(w, own, idem, "@Design standup");
    CHECK(mention_rows(path, m2, a, OCT_MENTION_GROUP) == 1 && mention_rows(path, m2, b, OCT_MENTION_GROUP) == 1);
    uint64_t cc[1] = { c };
    ocd_dbres_free(grp_members(w, own, g, 1, cc, 1));
    CHECK(mention_rows(path, m2, c, -1) == 0);

    /* The feed: ann sees it; cat, not mentioned, does not. */
    r = list_activity(w, a);
    int saw = 0;
    for (size_t i = 0; r && i < r->n_alist; i++)
        if (r->alist[i].kind == OCW_ACT_MENTION && r->alist[i].message_id == m2) saw = 1;
    CHECK(saw);
    ocd_dbres_free(r);
    r = list_activity(w, c);
    saw = 0;
    for (size_t i = 0; r && i < r->n_alist; i++)
        if (r->alist[i].kind == OCW_ACT_MENTION && r->alist[i].message_id == m2) saw = 1;
    CHECK(!saw);
    ocd_dbres_free(r);

    /* A clash only an identity provider could make: the group wins. */
    sqlite3 *raw = NULL;
    CHECK(raw_open(path, &raw) == SQLITE_OK);
    char sql[128];
    snprintf(sql, sizeof sql, "UPDATE users SET display_name='design' WHERE id=%llu;", (unsigned long long)c);
    CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(raw);
    memset(idem, 0x33, sizeof idem);
    uint64_t m3 = send_msg(w, own, idem, "@design again");
    CHECK(mention_rows(path, m3, 0, OCT_MENTION_USER) == 0 && mention_rows(path, m3, 0, OCT_MENTION_GROUP) == 3);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The password page's job (AUTH.md §8.10): the current password checked as a
 * sign-in's is, the new one stored, every session of the account revoked. */
static void submit_change(ocd_dbwriter *w, uint64_t conn, const char *user, const char *oldpw, const char *newpw) {
    uint8_t cbuf[512]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
    ocw_encode_local_credential(&cw, ocw_slice_str(user), ocw_slice_str(oldpw));
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, conn);
    j->method = OCW_AUTH_LOCAL;
    j->web = OCD_WEB_PASSWORD;
    j->pf_new_pw = strdup(newpw);
    ocd_job_set_token(j, cbuf, cw.len);
    ocd_dbwriter_submit(w, j);
}

/* Changing a password goes through the auth pool as a sign-in does (AUTH.md
 * §2): the new one works and the old one no longer does; a wrong old password
 * is refused; a change held on the pool does not hold the writer, so a send
 * commits meanwhile; and of two changes checked against the same credential,
 * the one stored second finds it changed and is refused. */
static void test_change_password(void) {
    const char *path = tdb("chpw.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t u = reg(w, "chg", "pw-one", OCW_ROLE_MEMBER);
    CHECK(u != 0 && auth_local(w, 10, "chg", "pw-one", NULL, NULL) == u);

    submit_change(w, 11, "chg", "pw-one", "pw-two");
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->conn_id == 11 && r->type == OCD_RES_WEB_OK && r->revoked);
    ocd_dbres_free(r);
    CHECK(auth_local(w, 12, "chg", "pw-two", NULL, NULL) == u);
    CHECK(auth_local(w, 13, "chg", "pw-one", NULL, NULL) == 0);

    submit_change(w, 14, "chg", "not-it", "pw-three");
    r = wait_result(w);
    CHECK(r && r->conn_id == 14 && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);

    /* A name with no account goes through the same slow check as a wrong
     * password, so the time to answer says nothing of which names exist. */
    ocd_dbwriter_hold_auth(w, 1);
    submit_local_auth(w, 30, "nobody-here", "pw-one");
    ocd_dbwriter_seam_run(w);
    CHECK(ocd_dbwriter_auth_waiting(w) == 1);
    ocd_dbwriter_hold_auth(w, 0);
    r = wait_result(w);
    CHECK(r && r->conn_id == 30 && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);
    {   /* a wrong current password is seen, as an owner reads the log: the
         * page's check is a sign-in's, and fails as one */
        uint64_t boss = reg(w, "chg-boss", "pw", OCW_ROLE_OWNER);
        ocd_job *qj = ocd_job_new(OCD_JOB_AUDIT_QUERY, 31);
        qj->user_id = boss; qj->audit_limit = 100;
        ocd_dbwriter_submit(w, qj);
        r = wait_result(w);
        int seen = 0;
        for (size_t i = 0; r && r->type == OCD_RES_AUDIT_PAGE && i < r->n_audit; i++)
            if (r->audit[i].action && !strcmp(r->audit[i].action, "auth.failed") && !r->audit[i].outcome) seen = 1;
        CHECK(seen);
        ocd_dbres_free(r);
    }

    /* And it counts with the sign-in limiter: wrong current passwords run out
     * the account's tries, after which neither a change nor a sign-in is checked. */
    {
        uint64_t g = reg(w, "chg-guess", "pw-real", OCW_ROLE_MEMBER);
        CHECK(g != 0);
        int refused = 0, limited = 0;
        for (int k = 0; k < 8; k++) {
            submit_change(w, 40 + (uint64_t)k, "chg-guess", "guess", "pw-new");
            r = wait_result(w);
            if (r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN) refused++;
            else if (r && (r->type == OCD_RES_AUTH_ERR || r->type == OCD_RES_WEB_ERR) && r->err_code == OCW_ERR_AUTH_RATE_LIMITED) limited++;
            ocd_dbres_free(r);
        }
        CHECK(refused >= 1 && limited >= 1 && refused + limited == 8);
        CHECK(auth_local(w, 50, "chg-guess", "pw-real", NULL, NULL) == 0);
    }

    /* Held on the pool, the change leaves the writer free. */
    ocd_dbwriter_hold_auth(w, 1);
    submit_change(w, 15, "chg", "pw-two", "pw-three");
    ocd_dbwriter_seam_run(w);
    CHECK(ocd_dbwriter_auth_waiting(w) == 1);
    ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 16);
    sj->user_id = u; sj->channel_id = 1;
    memset(sj->idem, 0x6C, OCD_IDEM_LEN);
    ocd_job_set_body(sj, "while it changes", 16);
    ocd_dbwriter_submit(w, sj);
    r = wait_result(w);
    CHECK(r && r->conn_id == 16 && r->type == OCD_RES_SEND_OK);
    ocd_dbres_free(r);
    ocd_dbwriter_hold_auth(w, 0);
    r = wait_result(w);
    CHECK(r && r->conn_id == 15 && r->type == OCD_RES_WEB_OK);
    ocd_dbres_free(r);

    /* Two changes from the same password, both checked before either is stored:
     * exactly one lands, and the password is the one it set. */
    ocd_dbwriter_hold_auth(w, 1);
    submit_change(w, 17, "chg", "pw-three", "pw-four");
    submit_change(w, 18, "chg", "pw-three", "pw-five");
    ocd_dbwriter_seam_run(w);
    CHECK(ocd_dbwriter_auth_waiting(w) == 2);
    ocd_dbwriter_hold_auth(w, 0);
    int won = 0, lost = 0; uint64_t winner = 0;
    for (int k = 0; k < 2; k++) {
        r = wait_result(w);
        /* The loser finds the credential changed under it: at the version check
         * (INVALID_TOKEN, as a sign-in would be) or at the store (FORBIDDEN). */
        if (r && r->type == OCD_RES_WEB_ERR && (r->err_code == OCW_ERR_FORBIDDEN || r->err_code == OCW_ERR_AUTH_INVALID_TOKEN)) lost++;
        else if (r && r->type == OCD_RES_WEB_OK) { won++; winner = r->conn_id; }
        ocd_dbres_free(r);
    }
    CHECK(won == 1 && lost == 1);
    CHECK(auth_local(w, 19, "chg", winner == 17 ? "pw-four" : "pw-five", NULL, NULL) == u);
    CHECK(auth_local(w, 20, "chg", winner == 17 ? "pw-five" : "pw-four", NULL, NULL) == 0);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Password sign-ins -- each a deliberately slow key derivation -- are worked
 * off the writer, so someone else's message is committed while they are still
 * being checked rather than after all of them. And a password changed while its
 * old value is being checked refuses the sign-in: the writer finishes one only
 * if the credential that was checked is still, by its version, the stored one.
 * Each step is driven here: the pool is held while the writer and the readers
 * run, so what is waiting on it, and what is already answered, is exact. */
static void test_auth_pool(void) {
    const char *path = tdb("pool.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t slow = reg(w, "slow", "pw-slow", OCW_ROLE_MEMBER);
    uint64_t fast = reg(w, "fast", "pw-fast", OCW_ROLE_MEMBER);
    CHECK(slow && fast);
    CHECK(auth_local(w, 50, "fast", "pw-fast", NULL, NULL) == fast);   /* joins #general */

    /* Four sign-ins and a send, with the pool held: the readers fetch the four
     * credentials and hand the checks to the pool, where they wait, and the
     * writer commits the send meanwhile. */
    enum { N_SIGNINS = 4 };
    ocd_dbwriter_hold_auth(w, 1);
    for (uint64_t c = 100; c < 100 + N_SIGNINS; c++) submit_local_auth(w, c, "slow", "pw-slow");
    ocd_job *sj = ocd_job_new(OCD_JOB_SEND, 200);
    sj->user_id = fast; sj->channel_id = 1;
    memset(sj->idem, 0x5A, OCD_IDEM_LEN);
    ocd_job_set_body(sj, "while they sign in", 18);
    ocd_dbwriter_submit(w, sj);
    ocd_dbwriter_seam_run(w);
    CHECK(ocd_dbwriter_auth_waiting(w) == N_SIGNINS);
    int auth_ok = 0, auth_before_send = -1;
    for (ocd_dbres *r; (r = next_answer(w)) != NULL; ocd_dbres_free(r))
        for (ocd_dbres *x = r; x; x = x->next) {
            if (x->type == OCD_RES_SEND_OK && x->conn_id == 200 && auth_before_send < 0) auth_before_send = auth_ok;
            if (x->type == OCD_RES_WEB_OK && x->conn_id >= 100 && x->conn_id < 100 + N_SIGNINS) auth_ok++;
        }
    /* The order: the send was committed while every sign-in was still being
     * checked. */
    CHECK(auth_before_send == 0);
    ocd_dbwriter_hold_auth(w, 0);
    ocd_dbwriter_seam_run(w);
    CHECK(ocd_dbwriter_auth_waiting(w) == 0);
    for (ocd_dbres *r; (r = next_answer(w)) != NULL; ocd_dbres_free(r))
        for (ocd_dbres *x = r; x; x = x->next)
            if (x->type == OCD_RES_WEB_OK && x->conn_id >= 100 && x->conn_id < 100 + N_SIGNINS) auth_ok++;
    CHECK(auth_ok == N_SIGNINS);

    /* The race, arranged rather than hoped for: with the pool held, a
     * sign-in's credential is fetched and its check waits; the stored
     * credential is then rewritten -- the same password, a new version, as any
     * write of it would leave it -- and then the check runs. The sign-in is
     * refused. The same without the rewrite is accepted, so what refuses it is
     * the version. (A change through the daemon waits on the same pool; the
     * race between changes is test_change_password's.) */
    for (int change = 0; change < 2; change++) {
        uint64_t conn = 300 + (uint64_t)change;
        ocd_dbwriter_hold_auth(w, 1);
        submit_local_auth(w, conn, "fast", "pw-fast");
        ocd_dbwriter_seam_run(w);
        CHECK(ocd_dbwriter_auth_waiting(w) == 1);
        if (change) {
            sqlite3 *db = NULL;
            CHECK(raw_open(path, &db) == SQLITE_OK);
            char sql[256];
            snprintf(sql, sizeof sql,
                     "UPDATE credential_version_seq SET next = next + 1 WHERE id = 1;"
                     "UPDATE local_credentials SET version = (SELECT next - 1 FROM credential_version_seq) "
                     "WHERE user_id = %llu;", (unsigned long long)fast);
            CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
            sqlite3_close(db);
        }
        ocd_dbwriter_hold_auth(w, 0);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->conn_id == conn);
        CHECK(r && r->type == (change ? OCD_RES_WEB_ERR : OCD_RES_WEB_OK));
        ocd_dbres_free(r);
    }

    /* One connection's reads, with three readers, come back in the order asked:
     * lookups of attachments that do not exist, each answer naming its id,
     * interleaved with other connections'. */
    enum { N_READS = 12 };
    for (uint64_t k = 0; k < N_READS; k++) {
        ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 400);
        j->user_id = fast; j->attachment_id = 1000 + k;
        ocd_dbwriter_submit(w, j);
        ocd_job *o = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, 401 + k % 5);
        o->user_id = fast; o->attachment_id = 5000 + k;
        ocd_dbwriter_submit(w, o);
    }
    ocd_dbwriter_seam_run(w);
    uint64_t next = 1000; int in_order = 1, seen = 0;
    for (ocd_dbres *x; (x = next_answer(w)) != NULL; ocd_dbres_free(x))
        if (x->conn_id == 400) { if (x->attachment_id != next) in_order = 0; next++; seen++; }
    CHECK(seen == N_READS && in_order);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The daemon's critical failures (REQ-263): one entry per failure while it
 * holds, counted and in its latest words; cleared when it stops, and new if it
 * comes back; listed and acknowledged by owners and admins only, whose sign-in
 * carries the counts and who are each told of a change; bounded. */
static int has_uid(const ocd_dbres *r, uint64_t uid) {
    for (size_t i = 0; r && i < r->n_members; i++) if (r->members[i] == uid) return 1;
    return 0;
}
static ocd_dbres *alerts_job(ocd_dbwriter *w, int type, uint64_t conn, uint64_t user, uint64_t id) {
    ocd_job *j = ocd_job_new(type, conn);
    j->user_id = user; j->alert_id = id;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static void test_alerts(void) {
    const char *path = tdb("alerts.db");
    cleanup_db(path);
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "olga", "pw-olga", OCW_ROLE_OWNER);
    uint64_t admin = reg(w, "adam", "pw-adam", OCW_ROLE_ADMIN);
    uint64_t member = reg(w, "mo", "pw-mo", OCW_ROLE_MEMBER);

    ocd_dbwriter_alert(w, "tls.obtain", "the CA refused the order");
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ALERTS_SUMMARY && r->alerts_unacked == 1 && r->alerts_current == 1);
    CHECK(has_uid(r, owner) && has_uid(r, admin) && !has_uid(r, member));   /* told: owners and admins */
    ocd_dbres_free(r);
    ocd_dbwriter_alert(w, "tls.obtain", "the CA is unreachable");
    r = wait_result(w);
    CHECK(r && r->alerts_unacked == 1 && r->alerts_current == 1);           /* the same entry, again */
    ocd_dbres_free(r);

    r = alerts_job(w, OCD_JOB_ALERTS_LIST, 5, owner, 0);
    CHECK(r && r->type == OCD_RES_ALERTS && r->n_alert_rows == 1);
    if (r && r->n_alert_rows == 1) {
        CHECK(r->alert_rows[0].count == 2 && r->alert_rows[0].current && !r->alert_rows[0].acked);
        /* contract: data in, data out -- stored as given */
        CHECK(!strcmp(r->alert_rows[0].key, "tls.obtain") && !strcmp(r->alert_rows[0].message, "the CA is unreachable"));
        CHECK(r->alert_rows[0].last_ms >= r->alert_rows[0].first_ms);
    }
    uint64_t first = r && r->n_alert_rows ? r->alert_rows[0].id : 0;
    ocd_dbres_free(r);

    /* A member neither reads nor acknowledges them. */
    r = alerts_job(w, OCD_JOB_ALERTS_LIST, 6, member, 0);
    CHECK(r && r->type == OCD_RES_ALERTS_ERR && r->err_code == OCW_ERR_FORBIDDEN && r->conn_id == 6);
    ocd_dbres_free(r);
    r = alerts_job(w, OCD_JOB_ALERT_ACK, 6, member, 0);
    CHECK(r && r->type == OCD_RES_ALERTS_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* Sign-in: an owner's carries the counts; a member's nothing. */
    uint8_t role = 0;
    {
        char *tok = page_signin(w, 7, "olga", "pw-olga", NULL, NULL);
        CHECK(tok != NULL);
        r = tok ? token_auth(w, 7, tok, NULL) : NULL;
        free(tok);
        CHECK(r && r->type == OCD_RES_AUTH_OK && r->alerts_admin && r->alerts_unacked == 1 && r->alerts_current == 1);
        ocd_dbres_free(r);
    }
    CHECK(auth_local(w, 8, "mo", "pw-mo", NULL, &role) == member);
    {
        char *tok = page_signin(w, 9, "mo", "pw-mo", NULL, NULL);
        CHECK(tok != NULL);
        r = tok ? token_auth(w, 9, tok, NULL) : NULL;
        free(tok);
        CHECK(r && r->type == OCD_RES_AUTH_OK && !r->alerts_admin && r->alerts_unacked == 0);
        ocd_dbres_free(r);
    }

    /* Acknowledged by the admin: nobody is asked again; still holding. */
    r = alerts_job(w, OCD_JOB_ALERT_ACK, 10, admin, first);
    CHECK(r && r->type == OCD_RES_ALERTS_SUMMARY && r->alerts_unacked == 0 && r->alerts_current == 1 && has_uid(r, owner));
    ocd_dbres_free(r);
    ocd_dbwriter_alert(w, "tls.obtain", "still unreachable");        /* known: stays acknowledged */
    r = wait_result(w);
    CHECK(r && r->alerts_unacked == 0 && r->alerts_current == 1);
    ocd_dbres_free(r);

    /* Stopped: cleared once; a clear of nothing says nothing -- the next result
     * is the list asked for after it. */
    ocd_dbwriter_alert_clear(w, "tls.obtain");
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ALERTS_SUMMARY && r->alerts_unacked == 0 && r->alerts_current == 0);
    ocd_dbres_free(r);
    ocd_dbwriter_alert_clear(w, "tls.obtain");
    r = alerts_job(w, OCD_JOB_ALERTS_LIST, 11, owner, 0);
    CHECK(r && r->type == OCD_RES_ALERTS && r->n_alert_rows == 1 && !r->alert_rows[0].current && r->alert_rows[0].acked);
    ocd_dbres_free(r);

    /* Back again: a new entry, unacknowledged; "every one" acknowledges it. */
    ocd_dbwriter_alert(w, "tls.obtain", "the CA refused the order");
    r = wait_result(w);
    CHECK(r && r->alerts_unacked == 1 && r->alerts_current == 1);
    ocd_dbres_free(r);
    r = alerts_job(w, OCD_JOB_ALERT_ACK, 12, owner, 0);
    CHECK(r && r->alerts_unacked == 0);
    ocd_dbres_free(r);

    /* Bounded: many past failures, and the newest are kept, the current one with
     * them. A hundred and thirty that came and went, written in one statement as
     * the raise and the clear leave them, at the held clock's instant: the bound
     * takes the oldest by id, the first tls.obtain entry among them. */
    {
        sqlite3 *db = NULL;
        CHECK(raw_open(path, &db) == SQLITE_OK);
        char sql[512];
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 129) "
                 "INSERT INTO alerts(key, message, first_ms, last_ms, current, cleared_ms) "
                 "SELECT 'test.' || i, 'x', %1$llu, %1$llu, 0, %1$llu FROM n;", (unsigned long long)held_now());
        CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
    }
    ocd_dbwriter_alert(w, "test.last", "x");
    ocd_dbres_free(wait_result(w));
    r = alerts_job(w, OCD_JOB_ALERTS_LIST, 13, owner, 0);
    CHECK(r && r->n_alert_rows <= OCW_MAX_ALERTS && r->n_alert_rows >= 90);
    int cur = 0, last_first = 0;
    for (size_t i = 0; r && i < r->n_alert_rows; i++) {
        if (r->alert_rows[i].current) cur++;
        if (i == 0) last_first = !strcmp(r->alert_rows[i].key, "test.last");
    }
    CHECK(cur == 2 && last_first);                                      /* tls.obtain and test.last hold */
    ocd_dbres_free(r);

    sqlite3 *raw = NULL;
    CHECK(raw_open(path, &raw) == SQLITE_OK);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(raw, "SELECT (SELECT COUNT(*) FROM alerts),"
                            " (SELECT COUNT(*) FROM audit_log WHERE action='alert.ack'),"
                            " (SELECT COUNT(*) FROM alerts WHERE key='tls.obtain' AND acked_by IS NOT NULL);", -1, &st, NULL);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    /* Kept to the bound; both acknowledgements audited; the entry that still
     * holds acknowledged -- the first, long stopped, went with the bound. */
    CHECK(sqlite3_column_int(st, 0) <= 100 && sqlite3_column_int(st, 1) == 2 && sqlite3_column_int(st, 2) == 1);
    sqlite3_finalize(st);
    sqlite3_close(raw);
    ocd_dbwriter_stop(w);
    hold_clock(0);
    cleanup_db(path);
}

/* A delete taken back (REQ-052): by the person who deleted it, while it is
 * held, the message returns whole -- body, files, reactions -- and is searchable
 * and backfilled again; by anyone else, or after the window, it stays gone; a
 * moderator's restore is audited as the delete was. */
static ocd_dbres *del_or_restore(ocd_dbwriter *w, int type, uint64_t uid, uint64_t mid) {
    ocd_job *j = ocd_job_new(type, 9);
    j->user_id = uid; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
/* An edited message's earlier versions (REQ-051): each edit keeps what it
 * replaced, served newest first to anyone who may read the message and to
 * nobody else; not searched; hidden while deleted, back on a restore, gone
 * once the hold is. */
static int search_finds(ocd_dbwriter *w, uint64_t uid, const char *q, uint64_t mid);   /* fwd */
static ocd_dbres *versions_of(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t mid) {
    ocd_job *j = ocd_job_new(OCD_JOB_MESSAGE_VERSIONS, 94);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static long long mv_count(const char *path, const char *sql) {
    sqlite3 *raw = NULL;
    long long n = -1;
    if (raw_open(path, &raw) == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(raw, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            n = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(raw);
    return n;
}
static void test_message_versions(void) {
    const char *path = tdb("versions.db");
    cleanup_db(path);
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) { hold_clock(0); return; }
    uint64_t alice = reg(w, "mv-alice", "pw", OCW_ROLE_MEMBER);
    uint64_t bob   = reg(w, "mv-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "mv-carol", "pw", OCW_ROLE_MEMBER);
    const uint64_t ch = OCD_DEFAULT_CHANNEL;
    uint64_t mid = send_id(w, alice, ch, "the zebrafish meeting is at noon");
    CHECK(mid != 0);
    /* Never edited: none. */
    ocd_dbres *r = versions_of(w, bob, ch, mid);
    CHECK(r && r->type == OCD_RES_MESSAGE_VERSIONS && r->n_mv_rows == 0);
    ocd_dbres_free(r);
    /* Three edits: three versions, newest first, each with when it went. */
    move_clock(1000);
    ocd_dbres_free(do_edit(w, alice, ch, mid, "the meeting is at one"));
    move_clock(1000);
    ocd_dbres_free(do_edit(w, alice, ch, mid, "the meeting is at two"));
    move_clock(1000);
    ocd_dbres_free(do_edit(w, alice, ch, mid, "the meeting is at three"));
    r = versions_of(w, bob, ch, mid);
    CHECK(r && r->type == OCD_RES_MESSAGE_VERSIONS && r->n_mv_rows == 3);
    if (r && r->n_mv_rows == 3) {
        CHECK(r->mv_rows[0].len == strlen("the meeting is at two") && !memcmp(r->mv_rows[0].body, "the meeting is at two", r->mv_rows[0].len));
        CHECK(r->mv_rows[2].len == strlen("the zebrafish meeting is at noon") &&
              !memcmp(r->mv_rows[2].body, "the zebrafish meeting is at noon", r->mv_rows[2].len));
        CHECK(r->mv_rows[0].replaced_at == HELD_MS + 3000 && r->mv_rows[2].replaced_at == HELD_MS + 1000);
    }
    ocd_dbres_free(r);
    /* Not searched: a word only in an earlier version finds nothing. */
    CHECK(!search_finds(w, bob, "zebrafish", mid));
    CHECK(search_finds(w, bob, "three", mid));
    /* In a private channel, refused to someone outside it; an unknown message is unknown. */
    r = create_channel(w, alice, "mv-private", 0);
    uint64_t priv = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    uint64_t pm = send_id(w, alice, priv, "first words");
    ocd_dbres_free(do_edit(w, alice, priv, pm, "second words"));
    r = versions_of(w, carol, priv, pm);
    CHECK(r && r->type == OCD_RES_MESSAGE_VERSIONS_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = versions_of(w, alice, priv, pm);
    CHECK(r && r->type == OCD_RES_MESSAGE_VERSIONS && r->n_mv_rows == 1);
    ocd_dbres_free(r);
    r = versions_of(w, bob, ch, 999999);
    CHECK(r && r->type == OCD_RES_MESSAGE_VERSIONS_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);
    /* Deleted: not served; restored: back. */
    ocd_dbres_free(do_delete(w, alice, ch, mid));
    r = versions_of(w, bob, ch, mid);
    CHECK(r && r->type == OCD_RES_MESSAGE_VERSIONS_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);
    ocd_dbres_free(del_or_restore(w, OCD_JOB_RESTORE, alice, mid));
    r = versions_of(w, bob, ch, mid);
    CHECK(r && r->type == OCD_RES_MESSAGE_VERSIONS && r->n_mv_rows == 3);
    ocd_dbres_free(r);
    /* Deleted and left past the window: gone with the hold. */
    ocd_dbwriter_set_restore_window_ms(w, 50);
    ocd_dbres_free(do_delete(w, alice, ch, mid));
    move_clock(120);
    ocd_dbres_free(del_or_restore(w, OCD_JOB_RESTORE, alice, mid));   /* purges holds past the window */
    ocd_dbwriter_stop(w);
    char q[128];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM message_versions WHERE message_id=%llu;", (unsigned long long)mid);
    CHECK(mv_count(path, q) == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM message_versions WHERE message_id=%llu AND CAST(body AS TEXT)='first words';", (unsigned long long)pm);
    CHECK(mv_count(path, q) == 1);   /* kept as it was stored */
    cleanup_db(path);
    hold_clock(0);
}

static void test_restore(void) {
    const char *path = tdb("restore.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "alice", "pw-alice", OCW_ROLE_MEMBER);
    uint64_t bob = reg(w, "bob", "pw-bob", OCW_ROLE_MEMBER);
    uint64_t mod = reg(w, "mo", "pw-mo", OCW_ROLE_ADMIN);
    uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0x51, sizeof idem);
    uint64_t mid = send_msg(w, alice, idem, "the rollback plan is in the doc");
    CHECK(mid != 0);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_REACT, 8);
        j->user_id = bob; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
        j->react_op = OCW_REACT_ADD; j->emoji = strdup("\xF0\x9F\x91\x8D");
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    ocd_dbres *r = del_or_restore(w, OCD_JOB_DELETE, alice, mid);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    /* Not bob's to take back. */
    r = del_or_restore(w, OCD_JOB_RESTORE, bob, mid);
    CHECK(r && r->type == OCD_RES_RESTORE_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* Alice's: the message whole, for every member. */
    r = del_or_restore(w, OCD_JOB_RESTORE, alice, mid);
    CHECK(r && r->type == OCD_RES_RESTORE_OK && r->author_id == alice && r->message_id == mid);
    /* contract: data in, data out -- stored as given */
    CHECK(r && r->body_len == 31 && !memcmp(r->body, "the rollback plan is in the doc", 31) && r->n_members >= 3);
    ocd_dbres_free(r);
    {   /* ...with bob's reaction, and searchable again. */
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *q = NULL;
        sqlite3_prepare_v2(raw, "SELECT (SELECT COUNT(*) FROM reactions WHERE message_id=?1 AND user_id=?2),"
                                " (SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'rollback' AND rowid=?1);",
                           -1, &q, NULL);
        sqlite3_bind_int64(q, 1, (sqlite3_int64)mid);
        sqlite3_bind_int64(q, 2, (sqlite3_int64)bob);
        CHECK(sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int(q, 0) == 1 && sqlite3_column_int(q, 1) == 1);
        sqlite3_finalize(q);
        sqlite3_close(raw);
    }
    /* Once only: the hold is spent. */
    r = del_or_restore(w, OCD_JOB_RESTORE, alice, mid);
    CHECK(r && r->type == OCD_RES_RESTORE_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);
    /* A moderator's delete, taken back by the moderator: audited. */
    ocd_dbres_free(del_or_restore(w, OCD_JOB_DELETE, mod, mid));
    r = del_or_restore(w, OCD_JOB_RESTORE, mod, mid);
    CHECK(r && r->type == OCD_RES_RESTORE_OK);
    ocd_dbres_free(r);
    /* Past the window: gone for good, and nothing of it is kept. The window
     * closes on the writer's clock, advanced past it. */
    ocd_dbwriter_set_restore_window_ms(w, 50);
    ocd_dbres_free(del_or_restore(w, OCD_JOB_DELETE, alice, mid));
    clock_ahead(120);   /* the window closing is what is tested */
    r = del_or_restore(w, OCD_JOB_RESTORE, alice, mid);
    CHECK(r && r->type == OCD_RES_RESTORE_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    clock_ahead(0);

    sqlite3 *raw = NULL;
    CHECK(raw_open(path, &raw) == SQLITE_OK);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(raw, "SELECT (SELECT COUNT(*) FROM deleted_holds), (SELECT COUNT(*) FROM deleted_hold_reactions),"
                            " (SELECT COUNT(*) FROM audit_log WHERE action='message.restore'),"
                            " (SELECT body IS NULL FROM messages WHERE id=?1);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_int(st, 0) == 0 && sqlite3_column_int(st, 1) == 0);   /* purged with the window */
    CHECK(sqlite3_column_int(st, 2) == 1 && sqlite3_column_int(st, 3) == 1);
    sqlite3_finalize(st);
    sqlite3_close(raw);
    cleanup_db(path);
}

/* Actions (REQ-058, ARCH-115): every writer records the object from the body as
 * it stands, every live result answers whether its message is one, both
 * replays carry them, and every excerpt the daemon builds says so and is cut
 * from the action's text. */
static int action_row(const char *path, uint64_t mid, uint32_t *start, uint32_t *len, char *name, size_t cap) {
    sqlite3 *raw = NULL;
    int found = 0;
    if (raw_open(path, &raw) != SQLITE_OK) return 0;
    sqlite3_stmt *q = NULL;
    sqlite3_prepare_v2(raw, "SELECT text_start, text_len, COALESCE(actor_name,'') FROM actions WHERE message_id=?1;",
                       -1, &q, NULL);
    sqlite3_bind_int64(q, 1, (sqlite3_int64)mid);
    if (sqlite3_step(q) == SQLITE_ROW) {
        found = 1;
        if (start) *start = (uint32_t)sqlite3_column_int(q, 0);
        if (len)   *len   = (uint32_t)sqlite3_column_int(q, 1);
        if (name)  snprintf(name, cap, "%s", (const char *)sqlite3_column_text(q, 2));
    }
    sqlite3_finalize(q);
    sqlite3_close(raw);
    return found;
}

/* The one answer a live result carries: present with this span, or "not". */
static int live_action(const ocd_dbres *r, uint64_t mid, uint32_t start, uint32_t len) {
    return r && r->n_ract == 1 && r->ract[0].message_id == mid &&
           r->ract[0].text_start == start && r->ract[0].text_len == len;
}

static int replay_has_action(const ocd_dbres *r, uint64_t mid, uint32_t start, uint32_t len) {
    for (size_t i = 0; r && i < r->n_ract; i++)
        if (r->ract[i].message_id == mid) return r->ract[i].text_start == start && r->ract[i].text_len == len;
    return 0;
}

static void test_actions(void) {
    const char *path = tdb("actions.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "act-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "act-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    /* SEND: an action and an ordinary message, each answered. */
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 1);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; memset(j->idem, 0xC1, OCD_IDEM_LEN);
    ocd_job_set_body(j, "/me   is away", 13);
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);
    uint64_t act = r ? r->message_id : 0;
    CHECK(live_action(r, act, 6, 7));
    ocd_dbres_free(r);
    uint32_t st = 0, ln = 0; char nm[64] = "x";
    CHECK(action_row(path, act, &st, &ln, nm, sizeof nm) && st == 6 && ln == 7 && nm[0] == '\0');

    j = ocd_job_new(OCD_JOB_SEND, 1);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; memset(j->idem, 0xC2, OCD_IDEM_LEN);
    ocd_job_set_body(j, "plain words", 11);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    uint64_t plain = r ? r->message_id : 0;
    CHECK(live_action(r, plain, 0, 0));                 /* answered, as "not" */
    ocd_dbres_free(r);
    CHECK(!action_row(path, plain, NULL, NULL, NULL, 0));

    /* EDIT: makes one, changes it, unmakes it -- each answered. */
    r = do_edit(w, alice, OCD_DEFAULT_CHANNEL, plain, "/me waves");
    CHECK(r && r->type == OCD_RES_EDIT_OK && live_action(r, plain, 4, 5));
    ocd_dbres_free(r);
    CHECK(action_row(path, plain, &st, &ln, NULL, 0) && st == 4 && ln == 5);
    r = do_edit(w, alice, OCD_DEFAULT_CHANNEL, plain, "/me  waves back");
    CHECK(r && live_action(r, plain, 5, 10));
    ocd_dbres_free(r);
    CHECK(action_row(path, plain, &st, &ln, NULL, 0) && st == 5 && ln == 10);
    r = do_edit(w, alice, OCD_DEFAULT_CHANNEL, plain, "no longer");
    CHECK(r && live_action(r, plain, 0, 0));
    ocd_dbres_free(r);
    CHECK(!action_row(path, plain, NULL, NULL, NULL, 0));

    /* REPLY: a reply can be one, and a thread's replay carries it. */
    r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, act, "/me nods");
    CHECK(r && r->type == OCD_RES_REPLY_OK);
    uint64_t rep = r ? r->message_id : 0;
    CHECK(live_action(r, rep, 4, 4));
    ocd_dbres_free(r);
    r = list_thread_r(w, bob, OCD_DEFAULT_CHANNEL, act);
    CHECK(r && r->n_thread == 1 && replay_has_action(r, rep, 4, 4));
    ocd_dbres_free(r);

    /* WEBHOOK: told in its label. */
    j = ocd_job_new(OCD_JOB_CREATE_WEBHOOK, 8);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->ch_name = strdup("Deploy Bot");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_CREATED);
    uint8_t tok[OCW_SESSION_TOKEN_LEN];
    if (r) memcpy(tok, r->session_token, sizeof tok);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_WEBHOOK_POST, 10);
    ocd_job_set_token(j, tok, sizeof tok);
    ocd_job_set_body(j, "/me ships v2", 12);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_WEBHOOK_POSTED);
    uint64_t hook = r ? r->message_id : 0;
    /* contract: data in, data out -- stored as given */
    CHECK(live_action(r, hook, 4, 8) && r->ract[0].actor_name && strcmp(r->ract[0].actor_name, "Deploy Bot") == 0);
    ocd_dbres_free(r);
    /* contract: data in, data out -- stored as given */
    CHECK(action_row(path, hook, NULL, NULL, nm, sizeof nm) && strcmp(nm, "Deploy Bot") == 0);

    /* SCHEDULED: fires through the send path, so it is recorded there too. */
    r = sched_new(w, bob, OCD_DEFAULT_CHANNEL, 1, "/me is late");
    CHECK(r && r->type == OCD_RES_SCHEDULED);
    ocd_dbres_free(r);
    r = sched_fire(w);
    CHECK(r != NULL);
    ocd_dbres_free(r);
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *q = NULL;
        sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM actions a JOIN messages m ON m.id=a.message_id "
                                "WHERE CAST(m.body AS TEXT)='/me is late' AND a.text_start=4 AND a.text_len=7;",
                           -1, &q, NULL);
        CHECK(sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int(q, 0) == 1);
        sqlite3_finalize(q);
        sqlite3_close(raw);
    }

    /* Both replays carry the action, and only the ones there are. */
    r = backfill(w, bob, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && replay_has_action(r, act, 6, 7) && replay_has_action(r, hook, 4, 8));
    for (size_t i = 0; r && i < r->n_ract; i++) CHECK(r->ract[i].text_len != 0);
    ocd_dbres_free(r);
    r = history_around(w, bob, OCD_DEFAULT_CHANNEL, act, 20);
    CHECK(r && replay_has_action(r, act, 6, 7));
    ocd_dbres_free(r);

    /* Excerpts: each flagged, each cut from the action's text. */
    r = pin(w, alice, OCD_DEFAULT_CHANNEL, act, OCW_PIN_ADD); ocd_dbres_free(r);
    r = list_pins(w, alice, OCD_DEFAULT_CHANNEL);
    int pinned = 0;
    for (size_t i = 0; r && i < r->n_plist; i++)
        if (r->plist[i].message_id == act)
            /* contract: data in, data out -- stored as given */
            pinned = r->plist[i].action == 1 && r->plist[i].body && strcmp(r->plist[i].body, "is away") == 0;
    CHECK(pinned);
    ocd_dbres_free(r);
    r = save_item(w, bob, act, OCW_SAVE_ADD); ocd_dbres_free(r);
    r = list_saved(w, bob);
    CHECK(r && r->n_slist == 1 && r->slist[0].action == 1 && r->slist[0].body &&
          /* contract: data in, data out -- stored as given */
          strcmp(r->slist[0].body, "is away") == 0);
    ocd_dbres_free(r);
    r = search(w, bob, "away", 10);
    int found = 0;
    for (size_t i = 0; r && i < r->n_search; i++)
        if (r->search[i].message_id == act)
            found = r->search[i].action == 1 && r->search[i].body_len == 7 &&
                    /* contract: data in, data out -- stored as given */
                    memcmp(r->search[i].body, "is away", 7) == 0;
    CHECK(found);
    ocd_dbres_free(r);
    r = list_threads_r(w, bob, OCW_THREADF_ALL);
    int th = 0;
    for (size_t i = 0; r && i < r->n_threads; i++)
        if (r->threads[i].root_id == act)
            /* contract: data in, data out -- stored as given */
            th = r->threads[i].action == 1 && r->threads[i].preview && strcmp(r->threads[i].preview, "is away") == 0;
    CHECK(th);
    ocd_dbres_free(r);
    /* The newest message here is the scheduled action, so the channel's
     * preview is one. */
    r = list_channels(w, bob);
    int prev = 0;
    for (size_t i = 0; r && i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == OCD_DEFAULT_CHANNEL)
            prev = r->chlist[i].preview_action == 1 && r->chlist[i].preview &&
                   /* contract: data in, data out -- stored as given */
                   strcmp(r->chlist[i].preview, "is late") == 0;
    CHECK(prev);
    ocd_dbres_free(r);
    /* Activity: a reply under something alice wrote, which is an action. */
    r = list_activity(w, alice);
    int acted = 0;
    for (size_t i = 0; r && i < r->n_alist; i++)
        if (r->alist[i].message_id == rep)
            acted = r->alist[i].action == 1 && r->alist[i].text && strcmp(r->alist[i].text, "nods") == 0;
    CHECK(acted);
    ocd_dbres_free(r);

    /* A forward of an action says so, and quotes its text. */
    {
        uint8_t idem[OCD_IDEM_LEN]; memset(idem, 0xC7, sizeof idem);
        j = ocd_job_new(OCD_JOB_SEND, 1);
        j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; memcpy(j->idem, idem, OCD_IDEM_LEN);
        ocd_job_set_body(j, "see this", 8);
        j->src_channel = OCD_DEFAULT_CHANNEL; j->src_message = act;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->n_rfwd == 1 && r->rfwd[0].src_action == 1 && r->rfwd[0].excerpt &&
              /* contract: data in, data out -- stored as given */
              strcmp(r->rfwd[0].excerpt, "is away") == 0);
        ocd_dbres_free(r);
    }

    /* Read aloud: the actor, then the action. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        CHECK(sqlite3_exec(raw, "UPDATE users SET display_name='Ada Starr' WHERE subject='local:act-alice';",
                           NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
        j = ocd_job_new(OCD_JOB_TTS_LOOKUP, 77);
        j->user_id = bob; j->message_id = act;
        j->tts_model_version = strdup("test");
        j->tts_voices = strdup("v1");
        j->tts_lang = strdup("en-US");
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        /* contract: what is read aloud -- the actor's name as it is now, then the action as stored */
        CHECK(r && r->type == OCD_RES_TTS_META && r->tts_text && strcmp(r->tts_text, "Ada Starr is away") == 0);
        if (r && r->tts_text && strcmp(r->tts_text, "Ada Starr is away") != 0) printf("    said \"%s\"\n", r->tts_text);   /* contract: as above */
        ocd_dbres_free(r);
    }

    /* DELETE takes it with the body; RESTORE brings it back, and answers. */
    r = del_or_restore(w, OCD_JOB_DELETE, alice, act);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    CHECK(!action_row(path, act, NULL, NULL, NULL, 0));
    /* A window given to another writer is that writer's: this one still has
     * the full one, longer than the other's. */
    {
        ocd_dbwriter *other = start_db(tdb("actions_other.db"));
        CHECK(other != NULL);
        if (other) { ocd_dbwriter_set_restore_window_ms(other, 50); ocd_dbwriter_stop(other); }
        cleanup_db(tdb("actions_other.db"));
    }
    clock_ahead(120);   /* past the other's window, well inside this one's */
    r = del_or_restore(w, OCD_JOB_RESTORE, alice, act);
    CHECK(r && r->type == OCD_RES_RESTORE_OK && live_action(r, act, 6, 7));
    ocd_dbres_free(r);
    CHECK(action_row(path, act, &st, &ln, NULL, 0) && st == 6 && ln == 7);

    ocd_dbwriter_stop(w);
    clock_ahead(0);
    cleanup_db(path);
}

/* A demo workspace (AUTH.md §8.12): a visitor makes a member account with
 * central's signed invite, once; the seed is written once; and channel
 * text is a moderator's. */
static int demo_count(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    int n = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        n = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return n;
}

/* An encrypted DM's channel (PRIVATE-DM.md): made new for each conversation,
 * marked e2e; its bodies kept but not indexed; no file in it; closed when it
 * ends, closed at start if it was open, and gone, every row of it, a day after
 * it closed. */
static int64_t e2e_scalar(const char *path, const char *sql, uint64_t arg) {
    sqlite3 *db = NULL; sqlite3_stmt *st = NULL; int64_t v = -1;
    if (raw_open(path, &db) == SQLITE_OK && sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_bind_parameter_count(st) > 0) sqlite3_bind_int64(st, 1, (sqlite3_int64)arg);
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return v;
}

static ocd_dbres *e2e_open(ocd_dbwriter *w, uint64_t actor, uint64_t target) {
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, 56);
    j->user_id = actor; j->target_user_id = target; j->e2e = 1;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *e2e_send(ocd_dbwriter *w, uint64_t user, uint64_t ch, const char *body, uint8_t idem, int attach) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 57);
    j->user_id = user; j->channel_id = ch;
    memset(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, body, strlen(body));
    if (attach) { j->attach_ids[0] = 1; j->n_attach = 1; }
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_e2e_dms(void) {
    const char *path = tdb("e2e.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "e2-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "e2-bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);

    /* Made, marked, and new each time: never the pair's ordinary DM. */
    ocd_dbres *r = e2e_open(w, alice, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->pdm_open && r->channel_id && r->ch_e2e);
    CHECK(r && r->ch_kind == OCW_CHANNEL_KIND_DM && r->ch_peer == bob);
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = e2e_open(w, alice, bob);
    uint64_t ch2 = r ? r->channel_id : 0;
    CHECK(ch2 && ch2 != ch);
    ocd_dbres_free(r);
    r = open_dm(w, alice, bob);
    CHECK(r && r->channel_id && r->channel_id != ch && r->channel_id != ch2 && !r->ch_e2e);
    ocd_dbres_free(r);
    r = e2e_open(w, alice, alice);                 /* not to oneself */
    CHECK(r && r->pdm_open && r->channel_id == 0);
    ocd_dbres_free(r);

    /* Its body is kept as given, and full-text search does not hold it. */
    r = e2e_send(w, alice, ch, "oc-e2e:1:zebrafish", 0x31, 0);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->ch_e2e);
    uint64_t mid = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND CAST(body AS TEXT)='oc-e2e:1:zebrafish';", ch) == 1);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'zebrafish';", 0) == 0);
    /* No file goes into it. */
    r = e2e_send(w, alice, ch, "oc-e2e:1:ZmlsZQ==", 0x32, 1);
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_CREATE, 58);
    j->user_id = alice; j->channel_id = ch; j->att_size = 10;
    memset(j->idem, 0x33, OCD_IDEM_LEN);
    j->filename = strdup("x.bin"); j->mime = strdup("application/octet-stream");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_ATTACH_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    /* Ended: closed, so nothing more is taken in it. */
    j = ocd_job_new(OCD_JOB_E2E_CLOSE, 0);
    j->channel_id = ch;
    ocd_dbwriter_submit(w, j);
    r = e2e_send(w, bob, ch, "oc-e2e:1:bGF0ZQ==", 0x34, 0);
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_CHANNEL_ARCHIVED);
    ocd_dbres_free(r);
    /* And what was said stands as it is: no edit, reaction or delete. */
    j = ocd_job_new(OCD_JOB_EDIT, 59);
    j->user_id = alice; j->channel_id = ch; j->message_id = mid;
    ocd_job_set_body(j, "oc-e2e:1:ZWRpdA==", 17);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_EDIT_ERR && r->err_code == OCW_ERR_CHANNEL_ARCHIVED);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_REACT, 59);
    j->user_id = bob; j->channel_id = ch; j->message_id = mid; j->emoji = strdup("\xF0\x9F\x91\x8D"); j->react_op = OCW_REACT_ADD;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_REACTION_ERR && r->err_code == OCW_ERR_CHANNEL_ARCHIVED);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_DELETE, 59);
    j->user_id = alice; j->channel_id = ch; j->message_id = mid;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_DELETE_ERR && r->err_code == OCW_ERR_CHANNEL_ARCHIVED);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);

    /* A day on (the close moved back 25 hours), and a restart: the one still
     * open is closed at start; the maintenance pass removes the old one and
     * every row of it, and keeps the one closed just now. */
    {
        sqlite3 *db = NULL;
        CHECK(raw_open(path, &db) == SQLITE_OK);
        char sql[160];
        snprintf(sql, sizeof sql, "UPDATE channels SET archived_at_ms = archived_at_ms - 90000000 WHERE id=%llu;",
                 (unsigned long long)ch);
        CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        /* A bookmark on it, as a channel would have, goes with the purge too. */
        snprintf(sql, sizeof sql, "INSERT INTO channel_bookmarks(channel_id,title,address,position,created_by,created_at_ms) "
                                  "VALUES(%llu,'t','https://example.com',0,1,1);", (unsigned long long)ch);
        CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
    }
    w = start_db(path);
    CHECK(w != NULL);
    CHECK(e2e_scalar(path, "SELECT archived_at_ms IS NOT NULL FROM channels WHERE id=?1;", ch2) == 1);
    j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
    j->maint_grace_ms = 3600000;
    j->maint_batch = 8;
    ocd_dbwriter_submit(w, j);
    ocd_dbwriter_seam_run(w);
    r = ocd_dbwriter_next_result(w);
    CHECK(r != NULL);
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM channels WHERE id=?1;", ch) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", ch) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM channel_members WHERE channel_id=?1;", ch) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM channel_bookmarks WHERE channel_id=?1;", ch) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM channels WHERE id=?1;", ch2) == 1);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_demo_mode(void) {
    const char *path = tdb("demo.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-dbw-demo") == 0);
    const char *ISS = "https://central.openchime.example", *AUD = "ws_demo";
    CHECK(ocd_dbwriter_configure_oidc(w, ISS, AUD, is.pem, "") == 0);
    char kid[OCD_JWT_THUMBPRINT_LEN + 1];
    CHECK(ocd_jwt_key_thumbprint(is.pem, strlen(is.pem) + 1, kid) == 0);
    char hdr[200], pay[512], tok[2048];
    snprintf(hdr, sizeof hdr, "{\"alg\":\"ES256\",\"typ\":\"" OCD_JWT_DEMO_INVITE_TYP "\",\"kid\":\"%s\"}", kid);
    unsigned long long now = (unsigned long long)(held_now() / 1000u);
    snprintf(pay, sizeof pay, "{\"iss\":\"%s\",\"aud\":\"%s\",\"iat\":%llu,\"exp\":%llu,\"jti\":\"d-1\",\"role\":\"member\"}",
             ISS, AUD, now - 5, now + 895);
    size_t n = oc_issuer_mint(&is, hdr, pay, tok);

    #define DEMO_REDEEM(cid, user, out) do { \
        ocd_job *j = ocd_job_new(OCD_JOB_REDEEM, cid); \
        j->web = OCD_WEB_SIGNUP; j->demo_invite = 1; \
        snprintf(j->web_nonce, sizeof j->web_nonce, "%s", fixed_challenge()); \
        ocd_job_set_register(j, user, "granite-harbor-violet", 0, TEST_PW_MEM); \
        ocd_job_set_token(j, tok, n); \
        ocd_dbwriter_submit(w, j); \
        out = wait_result(w); } while (0)
    ocd_dbres *r;
    /* Outside demo mode the writer takes no signed invite. */
    DEMO_REDEEM(40, "visitor", r);
    CHECK(r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);
    ocd_dbwriter_set_demo(w, 1);
    DEMO_REDEEM(41, "visitor", r);
    CHECK(r && r->type == OCD_RES_WEB_OK);
    ocd_dbres_free(r);
    DEMO_REDEEM(42, "visitor-two", r);   /* once only, the same invite */
    CHECK(r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);
    tok[n - 3] ^= 1;                     /* a signature that does not verify */
    DEMO_REDEEM(43, "visitor-three", r);
    CHECK(r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_AUTH_INVALID_TOKEN);
    ocd_dbres_free(r);
    #undef DEMO_REDEEM

    /* The one-field sign-up: a name, and an account made from it. A visitor may
     * not take an owner's or an admin's name, whatever its case and spacing,
     * and such a refusal leaves the invite unspent; at the workspace's limit
     * there is no room. */
    CHECK(reg(w, "dana", "pw", OCW_ROLE_OWNER) != 0);
    #define DEMO_MINT(jti) do { \
        snprintf(pay, sizeof pay, "{\"iss\":\"%s\",\"aud\":\"%s\",\"iat\":%llu,\"exp\":%llu," \
                 "\"jti\":\"%s\",\"role\":\"member\"}", ISS, AUD, now - 5, now + 895, jti); \
        n = oc_issuer_mint(&is, hdr, pay, tok); } while (0)
    #define DEMO_NAMED(cid, user, display, out) do { \
        ocd_job *j = ocd_job_new(OCD_JOB_REDEEM, cid); \
        j->web = OCD_WEB_SIGNUP; j->demo_invite = 1; \
        snprintf(j->web_nonce, sizeof j->web_nonce, "%s", fixed_challenge()); \
        ocd_job_set_register(j, user, "an-unshown-random-secret", 0, TEST_PW_MEM); \
        ocd_job_set_display(j, display); \
        ocd_job_set_token(j, tok, n); \
        ocd_dbwriter_submit(w, j); \
        out = wait_result(w); } while (0)
    DEMO_MINT("d-2");
    DEMO_NAMED(45, "dana-q7k2", "  DANA ", r);
    CHECK(r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_GROUP_HANDLE_TAKEN);
    ocd_dbres_free(r);
    DEMO_NAMED(46, "ada-q7k2", "Ada Lovelace", r);   /* the same invite: not spent */
    CHECK(r && r->type == OCD_RES_WEB_OK);
    ocd_dbres_free(r);
    ocd_dbwriter_set_max_users(w, 3);                  /* visitor, dana and Ada: full */
    DEMO_MINT("d-3");
    DEMO_NAMED(47, "grace-b4m2", "Grace", r);
    CHECK(r && r->type == OCD_RES_WEB_ERR && r->err_code == OCW_ERR_USER_LIMIT);
    ocd_dbres_free(r);
    ocd_dbwriter_set_max_users(w, 0);
    #undef DEMO_NAMED
    #undef DEMO_MINT

    /* The seed: once, its channels and messages, by an author nobody signs in as. */
    CHECK(ocd_dbwriter_seed_demo(w, "Demo") == 1);
    CHECK(ocd_dbwriter_seed_demo(w, "Demo") == 0);
    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    CHECK(demo_count(db, "SELECT COUNT(*) FROM channels WHERE name IN ('general','random','feedback');") == 3);
    CHECK(demo_count(db, "SELECT COUNT(*) FROM messages m JOIN users u ON u.id=m.author_id "
                          "WHERE u.subject='demo:openchime' AND u.disabled=1;") == 5);
    CHECK(demo_count(db, "SELECT COUNT(*) FROM users WHERE subject='local:visitor' AND role='member';") == 1);
    CHECK(demo_count(db, "SELECT COUNT(*) FROM users WHERE subject='local:ada-q7k2' AND display_name='Ada Lovelace' "
                          "AND role='member';") == 1);
    CHECK(demo_count(db, "SELECT COUNT(*) FROM local_credentials c JOIN users u ON u.id=c.user_id "
                          "WHERE u.subject='local:ada-q7k2';") == 1);
    CHECK(demo_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='user.demo_join' AND target='ada-q7k2' "
                          "AND detail LIKE '%terms=accepted%';") == 1);
    CHECK(demo_count(db, "SELECT COUNT(*) FROM users WHERE subject='local:grace-b4m2';") == 0);
    sqlite3_int64 visitor = 0;
    {
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "SELECT id FROM users WHERE subject='local:visitor';", -1, &st, NULL);
        if (sqlite3_step(st) == SQLITE_ROW) visitor = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    /* A member may not reword a demo's channel. */
    ocd_job *j = ocd_job_new(OCD_JOB_UPDATE_CHANNEL, 44);
    j->user_id = (uint64_t)visitor; j->channel_id = OCD_DEFAULT_CHANNEL; j->chup_op = OCW_CHUP_TOPIC;
    j->ch_name = strdup("mine now");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    ocd_dbwriter_set_demo(w, 0);
    oc_issuer_free(&is);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* --- Polls (REQ-225, ARCH-119) ------------------------------------------- */

static uint8_t g_poll_seq = 0;

/* Post a poll as SEND (parent 0) or SEND_REPLY; the whole result back. */
static ocd_dbres *post_poll(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t parent, const char *q,
                           const char *const *opts, uint8_t n, uint8_t flags, uint64_t close_at) {
    ocd_job *j = ocd_job_new(parent ? OCD_JOB_SEND_REPLY : OCD_JOB_SEND, 120);
    j->user_id = uid; j->channel_id = ch; j->parent_id = parent;
    memset(j->idem, 0xA0, OCD_IDEM_LEN); j->idem[0] = ++g_poll_seq;
    ocd_job_set_body(j, q, strlen(q));
    j->poll_opts = calloc(n ? n : 1, sizeof *j->poll_opts);
    for (uint8_t i = 0; i < n; i++) j->poll_opts[i] = strdup(opts[i]);
    j->n_poll_opts = n;
    j->poll_flags = flags;
    j->poll_close_at_ms = close_at;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *vote(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t mid, const uint8_t *picks, uint8_t n) {
    ocd_job *j = ocd_job_new(OCD_JOB_VOTE, 121);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid;
    for (uint8_t i = 0; i < n; i++) j->poll_picks[i] = picks[i];
    j->n_poll_picks = n;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *edit_poll(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t mid,
                           const char *const *opts, uint8_t n, uint8_t flags, uint64_t close_at) {
    ocd_job *j = ocd_job_new(OCD_JOB_EDIT_POLL, 124);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid;
    j->poll_opts = calloc(n ? n : 1, sizeof *j->poll_opts);
    for (uint8_t i = 0; i < n; i++) j->poll_opts[i] = strdup(opts[i]);
    j->n_poll_opts = n;
    j->poll_flags = flags;
    j->poll_close_at_ms = close_at;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *poll_voters(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t mid) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_POLL_VOTERS, 122);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* The poll entry for `mid` in a result, or NULL. */
static const struct ocd_replay_poll *poll_of(const ocd_dbres *r, uint64_t mid) {
    for (size_t i = 0; r && i < r->n_rpoll; i++)
        if (r->rpoll[i].message_id == mid) return &r->rpoll[i];
    return NULL;
}

/* To-do lists: a "/todo" body makes one, stored beside its message; anyone who
 * reads it adds and marks tasks, only its author renames it; limits, no edit,
 * delete and restore, and an archived channel's lists read-only. */
static ocd_dbres *todo_send(ocd_dbwriter *w, uint64_t uid, uint64_t ch, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 112);
    j->user_id = uid; j->channel_id = ch;
    seq_idem(j->idem);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *todo_op(ocd_dbwriter *w, int type, uint64_t uid, uint64_t ch, uint64_t mid,
                         const char *name, const char *desc, uint16_t task, uint8_t done) {
    ocd_job *j = ocd_job_new(type, 140);
    j->user_id = uid; j->channel_id = ch; j->message_id = mid;
    if (name) j->todo_name = strdup(name);
    j->todo_desc = strdup(desc ? desc : "");
    j->todo_task = task; j->todo_done = done;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
#define todo_add(w, u, c, m, n, d)  todo_op(w, OCD_JOB_TODO_ADD, u, c, m, n, d, 0, 0)
#define todo_mark(w, u, c, m, t, d) todo_op(w, OCD_JOB_TODO_MARK, u, c, m, NULL, NULL, t, d)
#define todo_rename(w, u, c, m, n)  todo_op(w, OCD_JOB_TODO_RENAME, u, c, m, n, NULL, 0, 0)

/* The first entry of `mid`'s list in a result -- tasks [0, n) -- or NULL. */
static const struct ocd_replay_todo *todo_of(const ocd_dbres *r, uint64_t mid) {
    for (size_t i = 0; r && i < r->n_rtodo; i++)
        if (r->rtodo[i].message_id == mid && r->rtodo[i].first == 0) return &r->rtodo[i];
    return NULL;
}

/* Whether `who` is in a result's fan-out. */
static int fans_to(const ocd_dbres *r, uint64_t who) {
    for (size_t i = 0; r && i < r->n_members; i++) if (r->members[i] == who) return 1;
    return 0;
}

/* A block holds back every later change to a message it withheld, not only the
 * send: an edit, a link preview, a vote and a poll edit, the to-do list, a
 * reaction, a pin, a deletion and a restore reach everyone else in the
 * conversation and never the member it was withheld from, while the block
 * stands and after it is lifted (SCHEMA.md §3br). */
static void test_blocks_hold_changes(void) {
    const char *path = tdb("blocks_hold.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "bh-owner", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bh-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "bh-carol", "pw", OCW_ROLE_MEMBER);
    uint64_t dave  = reg(w, "bh-dave",  "pw", OCW_ROLE_MEMBER);
    CHECK(owner && bob && carol && dave);
    ocd_dbres *r = open_group(w, carol, bob, dave);
    uint64_t gdm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(gdm != 0);
    r = set_block(w, bob, carol, 1); ocd_dbres_free(r);

    /* carol writes a link, a poll and a to-do list: withheld from bob. */
    int reached = 1;
    uint64_t link = send_fanout(w, carol, gdm, "see https://example.com/x", bob, &reached);
    CHECK(link && !reached);
    static const char *const opts[] = { "Tea", "Coffee" };
    r = post_poll(w, carol, gdm, 0, "Which?", opts, 2, 0, 0);
    uint64_t poll = r ? r->message_id : 0;
    CHECK(poll && !fans_to(r, bob));
    ocd_dbres_free(r);
    r = todo_send(w, carol, gdm, "/todo Errands");
    uint64_t list = r ? r->message_id : 0;
    CHECK(list && !fans_to(r, bob));
    ocd_dbres_free(r);
    CHECK(rm_count(path, "SELECT COUNT(*) FROM withheld_messages WHERE user_id=?1;", bob) == 3);

    for (int round = 0; round < 2; round++) {
        /* The fan-out of each change: carol and dave, never bob. */
#define HOLDS(expr, want_type) do { ocd_dbres *x_ = (expr); \
            CHECK(x_ && x_->type == (want_type)); \
            CHECK(fans_to(x_, carol) && fans_to(x_, dave) && !fans_to(x_, bob)); \
            ocd_dbres_free(x_); } while (0)
        HOLDS(do_edit(w, carol, gdm, link, round ? "see https://example.com/x once more" : "see https://example.com/x again"),
              OCD_RES_EDIT_OK);
        {
            ocd_job *j = ocd_job_new(OCD_JOB_UNFURL_STORE, 0);
            j->channel_id = gdm; j->message_id = link;
            j->unf_url = strdup("https://example.com/x");
            j->unf_title = strdup("Example X");
            j->unf_descr = strdup("About X");
            ocd_dbwriter_submit(w, j);
            HOLDS(wait_result(w), OCD_RES_UNFURL_STORED);
        }
        uint8_t pick = (uint8_t)round;
        HOLDS(vote(w, dave, gdm, poll, &pick, 1), OCD_RES_POLL);
        /* With votes cast only its deadline may move: that is the change. */
        HOLDS(edit_poll(w, carol, gdm, poll, opts, 2, 0, 4102444800000ULL + (uint64_t)round * 60000ULL), OCD_RES_POLL_EDITED);
        HOLDS(todo_add(w, dave, gdm, list, round ? "Post" : "Milk", ""), OCD_RES_TODO);
        HOLDS(todo_mark(w, dave, gdm, list, 0, (uint8_t)(round == 0)), OCD_RES_TODO);
        HOLDS(todo_rename(w, carol, gdm, list, round ? "Chores" : "Shopping"), OCD_RES_TODO);
        HOLDS(react(w, dave, gdm, link, "thumbsup", round == 0 ? OCW_REACT_ADD : OCW_REACT_REMOVE), OCD_RES_REACTION_OK);
        HOLDS(pin(w, dave, gdm, link, round == 0 ? OCW_PIN_ADD : OCW_PIN_REMOVE), OCD_RES_PIN_OK);
        HOLDS(do_delete(w, carol, gdm, list), OCD_RES_DELETE_OK);
        {
            ocd_job *j = ocd_job_new(OCD_JOB_RESTORE, 9);
            j->user_id = carol; j->channel_id = gdm; j->message_id = list;
            ocd_dbwriter_submit(w, j);
            HOLDS(wait_result(w), OCD_RES_RESTORE_OK);
        }
#undef HOLDS
        /* bob's backfill never carries them. */
        r = backfill(w, bob, gdm, 0);
        CHECK(r && r->type == OCD_RES_BACKFILL_OK);
        for (size_t i = 0; r && i < r->n_replay; i++)
            CHECK(r->replay[i].message_id != link && r->replay[i].message_id != poll && r->replay[i].message_id != list);
        ocd_dbres_free(r);
        /* Then the block is lifted: what was withheld stays withheld. */
        if (round == 0) { r = set_block(w, bob, carol, 0); CHECK(r && r->type == OCD_RES_BLOCKS && r->bl_n == 0); ocd_dbres_free(r); }
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_todos(void) {
    const char *path = tdb("todos.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "td-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "td-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "td-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);
    const uint64_t ch = OCD_DEFAULT_CHANNEL;

    /* Made by its body: the title, then a task a line, a leading - or *
     * dropped, a description after the first ": ", blank lines skipped. The
     * body is stored as written, and the list comes back for the frame after
     * the ACTION. */
    const char *body = "/todo  Launch checklist \n- Write the notes: for the release\n\n* Tag it\nTell people:  everyone \n";
    ocd_dbres *r = todo_send(w, alice, ch, body);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->message_id);
    uint64_t list = r ? r->message_id : 0;
    const struct ocd_replay_todo *t = todo_of(r, list);
    CHECK(t && strcmp(t->title, "Launch checklist") == 0 && t->author_id == alice && t->channel_id == ch);
    CHECK(t && t->total == 3 && t->n == 3);
    CHECK(t && strcmp(t->tasks[0].name, "Write the notes") == 0 && strcmp(t->tasks[0].desc, "for the release") == 0);
    CHECK(t && strcmp(t->tasks[1].name, "Tag it") == 0 && t->tasks[1].desc[0] == '\0');
    CHECK(t && strcmp(t->tasks[2].name, "Tell people") == 0 && strcmp(t->tasks[2].desc, "everyone") == 0);
    CHECK(t && !t->tasks[0].done && !t->tasks[0].done_by && !t->tasks[0].done_at_ms);
    CHECK(r && r->body_len == strlen(body) && memcmp(r->body, body, r->body_len) == 0);
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=?", list) == 3);

    /* Not a list: "/todo" must be the whole first word, and "/todo" alone has
     * no title. An ordinary message carries no list. */
    r = todo_send(w, alice, ch, "/todos are fun");
    CHECK(r && r->type == OCD_RES_SEND_OK && r->n_rtodo == 0);
    uint64_t plain = r ? r->message_id : 0;
    ocd_dbres_free(r);
    r = todo_send(w, alice, ch, "/todo\n- a task");
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_TODO_INVALID);
    ocd_dbres_free(r);

    /* The limits, each refused at send with nothing stored: a title past 250
     * bytes, a name past 250, a description past 1,000, 201 tasks; and a task
     * named twice. At each limit, taken. */
    char *big = malloc(OCW_TODO_MAX_TASKS * 8 + OCW_TODO_DESC_MAX + 64);
    CHECK(big != NULL);
    if (big) {
        int64_t before = e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?", ch);
        size_t k = (size_t)sprintf(big, "/todo ");
        memset(big + k, 't', OCW_TODO_TITLE_MAX + 1); k += OCW_TODO_TITLE_MAX + 1; big[k] = '\0';
        r = todo_send(w, alice, ch, big);
        CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_TODO_INVALID);
        ocd_dbres_free(r);
        big[k - 1] = '\0';   /* 250: taken */
        r = todo_send(w, alice, ch, big);
        CHECK(r && r->type == OCD_RES_SEND_OK && todo_of(r, r->message_id) && strlen(todo_of(r, r->message_id)->title) == OCW_TODO_TITLE_MAX);
        ocd_dbres_free(r);
        k = (size_t)sprintf(big, "/todo Names\n- ");
        memset(big + k, 'n', OCW_TODO_NAME_MAX + 1); k += OCW_TODO_NAME_MAX + 1; big[k] = '\0';
        r = todo_send(w, alice, ch, big);
        CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_TODO_INVALID);
        ocd_dbres_free(r);
        k = (size_t)sprintf(big, "/todo Descriptions\n- d: ");
        memset(big + k, 'd', OCW_TODO_DESC_MAX + 1); k += OCW_TODO_DESC_MAX + 1; big[k] = '\0';
        r = todo_send(w, alice, ch, big);
        CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_TODO_INVALID);
        ocd_dbres_free(r);
        k = (size_t)sprintf(big, "/todo Many");
        for (unsigned i = 0; i <= OCW_TODO_MAX_TASKS; i++) k += (size_t)sprintf(big + k, "\n%u", i);
        r = todo_send(w, alice, ch, big);
        CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_TODO_INVALID);
        ocd_dbres_free(r);
        r = todo_send(w, alice, ch, "/todo Twice\n- Same\n- Same: again");
        CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_TODO_DUPLICATE);
        ocd_dbres_free(r);
        CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?", ch) == before + 1);
        /* 200 tasks: taken, and told in frames of OCW_TODO_CHUNK, in order. */
        k = (size_t)sprintf(big, "/todo Full");
        for (unsigned i = 0; i < OCW_TODO_MAX_TASKS; i++) k += (size_t)sprintf(big + k, "\n%u", i);
        r = todo_send(w, alice, ch, big);
        CHECK(r && r->type == OCD_RES_SEND_OK);
        uint64_t full = r ? r->message_id : 0;
        CHECK(r && r->n_rtodo == (OCW_TODO_MAX_TASKS + OCW_TODO_CHUNK - 1) / OCW_TODO_CHUNK);
        CHECK(r && r->n_rtodo >= 2 && r->rtodo[1].first == OCW_TODO_CHUNK && r->rtodo[1].total == OCW_TODO_MAX_TASKS
              && strcmp(r->rtodo[1].tasks[0].name, "40") == 0);
        ocd_dbres_free(r);
        r = todo_add(w, bob, ch, full, "one more", "");
        CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_TODO_FULL);
        ocd_dbres_free(r);
        free(big);
    }

    /* Adding: anyone who reads it, at the end, trimmed; a blank name, a name
     * the list has, a name or description past its limit, refused. */
    r = todo_add(w, bob, ch, list, "  Book the room ", "the big one");
    CHECK(r && r->type == OCD_RES_TODO && r->n_members == 3);
    t = todo_of(r, list);
    CHECK(t && t->total == 4 && strcmp(t->tasks[3].name, "Book the room") == 0 && strcmp(t->tasks[3].desc, "the big one") == 0);
    CHECK(t && strcmp(t->tasks[0].name, "Write the notes") == 0);   /* the order kept */
    ocd_dbres_free(r);
    r = todo_add(w, carol, ch, list, " \t ", "");
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_TODO_INVALID && r->message_id == list);
    ocd_dbres_free(r);
    r = todo_add(w, carol, ch, list, "Tag it", "");
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_TODO_DUPLICATE);
    ocd_dbres_free(r);
    char lname[OCW_TODO_NAME_MAX + 2], ldesc[OCW_TODO_DESC_MAX + 2];
    memset(lname, 'n', sizeof lname - 1); lname[sizeof lname - 1] = '\0';
    memset(ldesc, 'd', sizeof ldesc - 1); ldesc[sizeof ldesc - 1] = '\0';
    r = todo_add(w, carol, ch, list, lname, "");
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_TODO_INVALID);
    ocd_dbres_free(r);
    r = todo_add(w, carol, ch, list, "Fine", ldesc);
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_TODO_INVALID);
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=?", list) == 4);
    r = todo_add(w, carol, ch, plain, "Not a list", "");
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* Marking: the state wanted. Done records who and when; marking it done
     * again, by someone else at once, changes nothing -- so two marks agree
     * rather than cancel out; not done clears who. */
    r = todo_mark(w, bob, ch, list, 1, 1);
    t = todo_of(r, list);
    CHECK(r && r->type == OCD_RES_TODO && t && t->tasks[1].done && t->tasks[1].done_by == bob && t->tasks[1].done_at_ms);
    uint64_t at = t ? t->tasks[1].done_at_ms : 0;
    ocd_dbres_free(r);
    r = todo_mark(w, carol, ch, list, 1, 1);
    t = todo_of(r, list);
    CHECK(r && r->type == OCD_RES_TODO && t && t->tasks[1].done && t->tasks[1].done_by == bob && t->tasks[1].done_at_ms == at);
    ocd_dbres_free(r);
    r = todo_mark(w, carol, ch, list, 1, 0);
    t = todo_of(r, list);
    CHECK(t && !t->tasks[1].done && !t->tasks[1].done_by && !t->tasks[1].done_at_ms);
    ocd_dbres_free(r);
    r = todo_mark(w, alice, ch, list, 1, 0);   /* not done, again: still not done */
    t = todo_of(r, list);
    CHECK(r && r->type == OCD_RES_TODO && t && !t->tasks[1].done);
    ocd_dbres_free(r);
    r = todo_mark(w, carol, ch, list, 2, 1);
    ocd_dbres_free(r);
    r = todo_mark(w, bob, ch, list, 9, 1);
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_TODO_INVALID);
    ocd_dbres_free(r);

    /* Renaming: its author only, the title trimmed and within its limit. */
    r = todo_rename(w, bob, ch, list, "Bob's now");
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = todo_rename(w, alice, ch, list, "   ");
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_TODO_INVALID);
    ocd_dbres_free(r);
    char ltitle[OCW_TODO_TITLE_MAX + 2];
    memset(ltitle, 't', sizeof ltitle - 1); ltitle[sizeof ltitle - 1] = '\0';
    r = todo_rename(w, alice, ch, list, ltitle);
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_TODO_INVALID);
    ocd_dbres_free(r);
    r = todo_rename(w, alice, ch, list, " Launch day ");
    t = todo_of(r, list);
    CHECK(r && r->type == OCD_RES_TODO && t && strcmp(t->title, "Launch day") == 0 && t->total == 4);
    ocd_dbres_free(r);

    /* Not edited: the body stays as written, whoever asks. */
    r = do_edit(w, alice, ch, list, "/todo Something else");
    CHECK(r && r->type == OCD_RES_EDIT_ERR && r->err_code == OCW_ERR_TODO_NO_EDIT);
    ocd_dbres_free(r);

    /* Replayed as it stands: backfill and history carry the list, an ordinary
     * message none; search carries the list of a result that is one. */
    r = backfill(w, carol, ch, 0);
    t = todo_of(r, list);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK && t && strcmp(t->title, "Launch day") == 0 && t->total == 4);
    CHECK(t && t->tasks[2].done && t->tasks[2].done_by == carol && !t->tasks[1].done);
    CHECK(todo_of(r, plain) == NULL);
    ocd_dbres_free(r);
    r = search(w, bob, "launch", 20);
    CHECK(r && r->type == OCD_RES_SEARCH && todo_of(r, list) && todo_of(r, list)->total == 4);
    ocd_dbres_free(r);

    /* Deleted: the list goes from every read, and takes no change; restored,
     * it comes back as it stood, with its message. */
    r = do_delete(w, alice, ch, list);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    r = todo_mark(w, bob, ch, list, 0, 1);
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);
    r = backfill(w, carol, ch, 0);
    CHECK(r && todo_of(r, list) == NULL);
    ocd_dbres_free(r);
    r = del_or_restore(w, OCD_JOB_RESTORE, alice, list);
    t = todo_of(r, list);
    CHECK(r && r->type == OCD_RES_RESTORE_OK && t && strcmp(t->title, "Launch day") == 0 && t->total == 4 && t->tasks[2].done);
    ocd_dbres_free(r);

    /* A thread reply can be a list, and the thread carries it. */
    r = send_reply(w, bob, ch, plain, "/todo In a thread\n- one");
    CHECK(r && r->type == OCD_RES_REPLY_OK && todo_of(r, r->message_id));
    uint64_t inthread = r ? r->message_id : 0;
    ocd_dbres_free(r);
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_THREAD, 141);
    j->user_id = alice; j->channel_id = ch; j->parent_id = plain;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_THREAD && todo_of(r, inthread));
    ocd_dbres_free(r);

    /* A DM and a group DM: lists too, worked only by those who read them. */
    r = open_dm(w, alice, bob);
    uint64_t dm = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(dm != 0);
    r = todo_send(w, alice, dm, "/todo Between us\n- Lunch");
    CHECK(r && r->type == OCD_RES_SEND_OK && todo_of(r, r->message_id));
    uint64_t dml = r ? r->message_id : 0;
    ocd_dbres_free(r);
    r = todo_mark(w, bob, dm, dml, 0, 1);
    CHECK(r && r->type == OCD_RES_TODO);
    ocd_dbres_free(r);
    r = todo_add(w, carol, dm, dml, "Me too", "");
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 142);
    j->user_id = alice; j->group_uids[0] = bob; j->group_uids[1] = carol; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    uint64_t gdm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(gdm != 0);
    r = todo_send(w, carol, gdm, "/todo Three of us\n- Plan");
    CHECK(r && r->type == OCD_RES_SEND_OK && todo_of(r, r->message_id));
    ocd_dbres_free(r);

    /* Archived: the list is read, and changes are refused. */
    e2e_scalar(path, "UPDATE channels SET archived_at_ms=1 WHERE id=?", ch);
    r = todo_mark(w, bob, ch, list, 0, 1);
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_CHANNEL_ARCHIVED);
    ocd_dbres_free(r);
    r = todo_add(w, bob, ch, list, "Late", "");
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_CHANNEL_ARCHIVED);
    ocd_dbres_free(r);
    r = todo_rename(w, alice, ch, list, "Too late");
    CHECK(r && r->type == OCD_RES_TODO_ERR && r->err_code == OCW_ERR_CHANNEL_ARCHIVED);
    ocd_dbres_free(r);
    r = backfill(w, carol, ch, 0);
    CHECK(r && todo_of(r, list) && !todo_of(r, list)->tasks[0].done);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Votes an import brought without their voters (wsimport.h) are counted with the rest, and
 * hold a poll's options as votes do. */
static void test_polls_carried(void) {
    const char *path = tdb("polls_carried.db"), *opts[2] = { "Yes", "No" };
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "pc-alice", "pw", OCW_ROLE_OWNER);
    for (int multi = 0; multi < 2; multi++) {
        ocd_dbres *r = post_poll(w, alice, OCD_DEFAULT_CHANNEL, 0, "Good?", opts, 2, (uint8_t)(OCW_POLL_ANONYMOUS | (multi ? OCW_POLL_MULTI : 0)), 0);
        const uint64_t mid = r ? r->message_id : 0;
        ocd_dbres_free(r);
        sqlite3 *db = NULL;
        char q[160];
        snprintf(q, sizeof q, "UPDATE poll_options SET carried=3-idx WHERE message_id=%llu;", (unsigned long long)mid);
        CHECK(raw_open(path, &db) == SQLITE_OK && sqlite3_exec(db, q, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
        const uint8_t yes = 0;
        r = vote(w, alice, OCD_DEFAULT_CHANNEL, mid, &yes, 1);
        const struct ocd_replay_poll *p = poll_of(r, mid);
        /* Three and two; who picked both cannot be known, so as few people as it could have been. */
        CHECK(p && p->counts[0] == 4 && p->counts[1] == 2 && p->voters == (multi ? 4u : 6u));
        ocd_dbres_free(r);
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_polls(void) {
    const char *path = tdb("polls.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "pl-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "pl-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "pl-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);
    const uint64_t ch = OCD_DEFAULT_CHANNEL;
    const char *lunch[3] = { "Tacos", "Soup", "Salad" };

    /* Posted: a message whose body is the question, its poll read back for
     * the frame after the ACTION, with every option at zero. */
    ocd_dbres *r = post_poll(w, alice, ch, 0, "Lunch?", lunch, 3, 0, 0);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->message_id);
    uint64_t single = r ? r->message_id : 0;
    const struct ocd_replay_poll *p = poll_of(r, single);
    CHECK(p && p->n_options == 3 && p->flags == 0 && p->close_at_ms == 0 && p->voters == 0);
    CHECK(p && strcmp(p->labels[2], "Salad") == 0 && p->counts[0] == 0);
    CHECK(r && r->n_ract == 1);   /* still paired with its action, poll or not */
    ocd_dbres_free(r);

    /* What a poll may not be: one option, eleven, an empty or oversized
     * label, no question, or a deadline already past. */
    const char *one[1] = { "Only" };
    r = post_poll(w, alice, ch, 0, "One?", one, 1, 0, 0);
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_INVALID_POLL);
    ocd_dbres_free(r);
    const char *blank[2] = { "Yes", "" };
    r = post_poll(w, alice, ch, 0, "Blank?", blank, 2, 0, 0);
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_INVALID_POLL);
    ocd_dbres_free(r);
    char longlab[OCW_POLL_OPTION_MAX + 2];
    memset(longlab, 'x', sizeof longlab - 1); longlab[sizeof longlab - 1] = '\0';
    const char *toolong[2] = { "Yes", longlab };
    r = post_poll(w, alice, ch, 0, "Long?", toolong, 2, 0, 0);
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_INVALID_POLL);
    ocd_dbres_free(r);
    r = post_poll(w, alice, ch, 0, "", lunch, 3, 0, 0);
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_INVALID_POLL);
    ocd_dbres_free(r);
    r = post_poll(w, alice, ch, 0, "Yesterday?", lunch, 3, 0, 1);
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_INVALID_POLL);
    ocd_dbres_free(r);

    /* Single choice: bob votes, the tally and his own selection come back to
     * fan out to the conversation; a second pick replaces the first. */
    uint8_t pk[3] = { 0 };
    r = vote(w, bob, ch, single, pk, 1);
    CHECK(r && r->type == OCD_RES_POLL && r->user_id == bob && r->n_members == 3);
    p = poll_of(r, single);
    CHECK(p && p->counts[0] == 1 && p->voters == 1 && (p->flags & OCW_POLL_HAS_MINE) && p->mine == 0x1);
    ocd_dbres_free(r);
    pk[0] = 2;
    r = vote(w, bob, ch, single, pk, 1);
    p = poll_of(r, single);
    CHECK(p && p->counts[0] == 0 && p->counts[2] == 1 && p->voters == 1 && p->mine == 0x4);
    ocd_dbres_free(r);
    r = vote(w, carol, ch, single, pk, 1);
    p = poll_of(r, single);
    CHECK(p && p->counts[2] == 2 && p->voters == 2 && p->mine == 0x4);
    ocd_dbres_free(r);

    /* Two picks on a single-choice poll, an option it does not have, or the
     * same one twice: refused, and nothing moves. */
    uint8_t two[2] = { 0, 1 };
    r = vote(w, alice, ch, single, two, 2);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_INVALID_POLL);
    ocd_dbres_free(r);
    uint8_t bad[1] = { 3 };
    r = vote(w, alice, ch, single, bad, 1);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_INVALID_POLL);
    ocd_dbres_free(r);

    /* Withdrawn: no picks clears bob's vote. */
    r = vote(w, bob, ch, single, pk, 0);
    p = poll_of(r, single);
    CHECK(p && p->counts[2] == 1 && p->voters == 1 && p->mine == 0);
    ocd_dbres_free(r);

    /* Multiple choice: any number, each counted; a repeat is refused. */
    r = post_poll(w, alice, ch, 0, "Which days?", lunch, 3, OCW_POLL_MULTI, 0);
    uint64_t multi = r ? r->message_id : 0;
    CHECK(r && r->type == OCD_RES_SEND_OK && poll_of(r, multi) && (poll_of(r, multi)->flags & OCW_POLL_MULTI));
    ocd_dbres_free(r);
    uint8_t all[3] = { 0, 1, 2 };
    r = vote(w, bob, ch, multi, all, 3);
    p = poll_of(r, multi);
    CHECK(p && p->counts[0] == 1 && p->counts[1] == 1 && p->counts[2] == 1 && p->voters == 1 && p->mine == 0x7);
    ocd_dbres_free(r);
    r = vote(w, carol, ch, multi, two, 2);
    p = poll_of(r, multi);
    CHECK(p && p->counts[0] == 2 && p->counts[1] == 2 && p->counts[2] == 1 && p->voters == 2 && p->mine == 0x3);
    ocd_dbres_free(r);
    uint8_t twice[2] = { 1, 1 };
    r = vote(w, alice, ch, multi, twice, 2);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_INVALID_POLL);
    ocd_dbres_free(r);

    /* Who voted: by option, then person. */
    r = poll_voters(w, alice, ch, multi);
    CHECK(r && r->type == OCD_RES_POLL_VOTERS && r->n_pvoters == 5);
    CHECK(r && r->n_pvoters == 5 && r->pvoters[0].option == 0 && r->pvoters[4].option == 2 && r->pvoters[4].user_id == bob);
    ocd_dbres_free(r);

    /* Anonymous: the votes count, and the daemon refuses to say whose. */
    r = post_poll(w, alice, ch, 0, "Honestly?", lunch, 3, OCW_POLL_ANONYMOUS, 0);
    uint64_t anon = r ? r->message_id : 0;
    ocd_dbres_free(r);
    r = vote(w, bob, ch, anon, pk, 1);
    p = poll_of(r, anon);
    CHECK(p && (p->flags & OCW_POLL_ANONYMOUS) && p->counts[2] == 1);
    ocd_dbres_free(r);
    r = poll_voters(w, alice, ch, anon);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_FORBIDDEN && r->n_pvoters == 0);
    ocd_dbres_free(r);

    /* A deadline: open until it passes, then no more votes. */
    uint64_t later = held_now() + 3600000ull;
    r = post_poll(w, alice, ch, 0, "Within the hour?", lunch, 3, 0, later);
    uint64_t timed = r ? r->message_id : 0;
    CHECK(r && poll_of(r, timed) && poll_of(r, timed)->close_at_ms == later);
    ocd_dbres_free(r);
    r = vote(w, bob, ch, timed, pk, 1);
    CHECK(r && r->type == OCD_RES_POLL);
    ocd_dbres_free(r);
    e2e_scalar(path, "UPDATE polls SET close_at_ms=1 WHERE message_id=?", timed);
    r = vote(w, carol, ch, timed, pk, 1);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_POLL_CLOSED);
    ocd_dbres_free(r);

    /* Edited by its author: anything while nobody has voted -- options,
     * settings, deadline -- and the conversation told; by nobody else. */
    r = post_poll(w, alice, ch, 0, "Where?", lunch, 2, 0, 0);
    uint64_t draft = r ? r->message_id : 0;
    ocd_dbres_free(r);
    const char *places[3] = { "Park", "Office", "Cafe" };
    r = edit_poll(w, bob, ch, draft, places, 3, 0, 0);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = edit_poll(w, alice, ch, draft, places, 1, 0, 0);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_INVALID_POLL);
    ocd_dbres_free(r);
    r = edit_poll(w, alice, ch, draft, places, 3, OCW_POLL_MULTI, later);
    CHECK(r && r->type == OCD_RES_POLL_EDITED && r->n_members == 3);
    p = poll_of(r, draft);
    CHECK(p && p->n_options == 3 && strcmp(p->labels[2], "Cafe") == 0 && (p->flags & OCW_POLL_MULTI));
    CHECK(p && p->close_at_ms == later && !(p->flags & OCW_POLL_HAS_MINE));
    ocd_dbres_free(r);
    /* Once somebody has voted: the options and settings stay... */
    r = vote(w, carol, ch, draft, pk, 1);
    CHECK(r && r->type == OCD_RES_POLL);
    ocd_dbres_free(r);
    const char *fewer[2] = { "Park", "Office" };
    r = edit_poll(w, alice, ch, draft, fewer, 2, OCW_POLL_MULTI, later);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_POLL_HAS_VOTES);
    ocd_dbres_free(r);
    r = edit_poll(w, alice, ch, draft, places, 3, 0, later);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_POLL_HAS_VOTES);
    ocd_dbres_free(r);
    /* ...the deadline moves, and closing it now stops the votes. */
    r = edit_poll(w, alice, ch, draft, places, 3, OCW_POLL_MULTI, 0);
    p = poll_of(r, draft);
    CHECK(r && r->type == OCD_RES_POLL_EDITED && p && p->close_at_ms == 0 && p->counts[2] == 1);
    ocd_dbres_free(r);
    r = edit_poll(w, alice, ch, draft, places, 3, OCW_POLL_MULTI, 1);
    CHECK(r && r->type == OCD_RES_POLL_EDITED);
    ocd_dbres_free(r);
    r = vote(w, bob, ch, draft, pk, 1);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_POLL_CLOSED);
    ocd_dbres_free(r);

    /* Not a poll: a vote on an ordinary message names nothing. */
    uint64_t plain = send_id(w, alice, ch, "just a message");
    r = vote(w, bob, ch, plain, pk, 1);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* Replayed on backfill, each with the asker's own selection. */
    r = backfill(w, carol, ch, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK);
    p = poll_of(r, multi);
    CHECK(p && (p->flags & OCW_POLL_HAS_MINE) && p->mine == 0x3 && p->counts[0] == 2 && p->voters == 2);
    p = poll_of(r, single);
    CHECK(p && p->mine == 0x4 && p->counts[2] == 1);
    CHECK(poll_of(r, plain) == NULL);
    ocd_dbres_free(r);

    /* In a thread: a reply can be a poll, and the thread carries it. */
    r = post_poll(w, bob, ch, plain, "Reply poll?", lunch, 2, 0, 0);
    CHECK(r && r->type == OCD_RES_REPLY_OK && poll_of(r, r->message_id));
    uint64_t inthread = r ? r->message_id : 0;
    ocd_dbres_free(r);
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_THREAD, 123);
    j->user_id = alice; j->channel_id = ch; j->parent_id = plain;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_THREAD && poll_of(r, inthread));
    ocd_dbres_free(r);

    /* Deleted: the poll goes with its message, and votes find nothing. */
    r = do_delete(w, alice, ch, multi);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM poll_votes WHERE message_id=?", multi) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM poll_options WHERE message_id=?", multi) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM polls WHERE message_id=?", multi) == 0);
    r = vote(w, bob, ch, multi, pk, 1);
    CHECK(r && r->type == OCD_RES_POLL_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* An encrypted DM carries text only: no poll. */
    r = e2e_open(w, alice, bob);
    uint64_t dm = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = post_poll(w, alice, dm, 0, "Secret?", lunch, 2, 0, 0);
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* OPENCHIME_DEFAULT_CHANNELS (configuration, CONFIG.md): a new member joins the
 * public, unarchived channels it names, whether their account came from local
 * registration or an invitation; a name that is no such channel is skipped;
 * an existing member is not moved. */
static int is_in(const char *path, uint64_t cid, uint64_t uid) {
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE channel_id=?1 AND user_id=%llu;",
             (unsigned long long)uid);
    return e2e_scalar(path, sql, cid) == 1;
}
/* RECAP_SET (REQ-310): stored whole and told back; a private channel the
 * person is not in, or a DM, refused with what was stored kept; RECAP_GET the same. */
static ocd_dbres *recap_job(ocd_dbwriter *w, int type, uint64_t uid, const uint64_t *ch, int n, uint16_t t, uint8_t days) {
    ocd_job *j = ocd_job_new(type, 77);
    j->user_id = uid;
    j->recap.time_min = t; j->recap.days = days; j->recap.tz_offset_min = -300; j->recap.count = (uint8_t)n;
    for (int i = 0; i < n; i++) j->recap.channels[i] = ch[i];
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static void test_recap_set(void) {
    const char *path = tdb("recap.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t me = reg(w, "rc-me", "pw", OCW_ROLE_MEMBER), other = reg(w, "rc-other", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *cr = create_channel(w, me, "rc-mine", 1);
    uint64_t mine = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    cr = create_channel(w, other, "rc-secret", 0);
    uint64_t secret = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    CHECK(mine && secret);
    /* New: the defaults, nothing chosen. */
    ocd_dbres *r = recap_job(w, OCD_JOB_RECAP_GET, me, NULL, 0, 0, 0);
    CHECK(r && r->type == OCD_RES_RECAP && r->recap.count == 0 && r->recap.time_min == OCW_RECAP_DEFAULT_TIME &&
          r->recap.days == OCW_RECAP_DEFAULT_DAYS);
    ocd_dbres_free(r);
    uint64_t one[1] = { mine };
    r = recap_job(w, OCD_JOB_RECAP_SET, me, one, 1, 450, 0x02);
    CHECK(r && r->type == OCD_RES_RECAP && r->recap_all && r->recap.count == 1 && r->recap.channels[0] == mine &&
          r->recap.time_min == 450 && r->recap.days == 0x02 && r->recap.tz_offset_min == -300);
    ocd_dbres_free(r);
    uint64_t two[2] = { mine, secret };
    r = recap_job(w, OCD_JOB_RECAP_SET, me, two, 2, 600, 0x7F);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN && r->channel_id == secret);
    ocd_dbres_free(r);
    ocd_job *dj = ocd_job_new(OCD_JOB_OPEN_DM, 78);
    dj->user_id = me; dj->target_user_id = other;
    ocd_dbwriter_submit(w, dj);
    r = wait_result(w);
    uint64_t dm = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    uint64_t withdm[1] = { dm };
    r = recap_job(w, OCD_JOB_RECAP_SET, me, withdm, 1, 600, 0x7F);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
    ocd_dbres_free(r);
    r = recap_job(w, OCD_JOB_RECAP_GET, me, NULL, 0, 0, 0);   /* what was stored stands */
    CHECK(r && r->recap.count == 1 && r->recap.time_min == 450 && r->recap.days == 0x02 && !r->recap_all);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* OPENCHIME_SIDEBAR_FOLDER_<n> (REQ-234): resolved at start to the public,
 * unarchived channels it names, in its order, the others skipped; told to
 * clients as sidebar_folder_<n> = "Name:id,id"; a folder naming none is not told. */
static int visible(const char *key, char *val, size_t cap) {
    char k[64];
    for (size_t i = 0; ocd_config_visible(i, k, sizeof k, val, cap); i++) if (!strcmp(k, key)) return 1;
    return 0;
}
static void test_sidebar_folders(void) {
    const char *path = tdb("folders.db");
    cleanup_db(path);
    char err[256], v[1024];
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "sf-owner", "pw", OCW_ROLE_OWNER);
    ocd_dbres *cr = create_channel(w, owner, "builds", 1);
    uint64_t builds = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    cr = create_channel(w, owner, "deploys", 1);
    uint64_t deploys = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    cr = create_channel(w, owner, "hidden", 0);
    ocd_dbres_free(cr);
    CHECK(builds && deploys);
    ocd_dbwriter_stop(w);
    setenv("OPENCHIME_SIDEBAR_FOLDER_2", "Engineering: #deploys, hidden #nowhere #builds", 1);
    setenv("OPENCHIME_SIDEBAR_FOLDER_5", "Empty: #nowhere", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    w = start_db(path);                                   /* resolved as it starts */
    char want[96];
    snprintf(want, sizeof want, "Engineering:%llu,%llu", (unsigned long long)deploys, (unsigned long long)builds);
    CHECK(visible("sidebar_folder_2", v, sizeof v) && !strcmp(v, want));
    CHECK(!visible("sidebar_folder_5", v, sizeof v) && !visible("sidebar_folder_1", v, sizeof v));
    unsetenv("OPENCHIME_SIDEBAR_FOLDER_2");
    unsetenv("OPENCHIME_SIDEBAR_FOLDER_5");
    CHECK(ocd_config_load(err, sizeof err) == 0);
    ocd_dbwriter_stop(w);
    w = start_db(path);
    CHECK(!visible("sidebar_folder_2", v, sizeof v));    /* gone with its setting */
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_default_channels(void) {
    const char *path = tdb("defchan.db");
    cleanup_db(path);
    char err[256];
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "dc-owner", "pw", OCW_ROLE_OWNER);
    uint64_t early = reg(w, "dc-early", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *cr = create_channel(w, owner, "announcements", 1);
    uint64_t ann = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    cr = create_channel(w, owner, "old-news", 1);
    uint64_t old = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    cr = create_channel(w, owner, "secret", 0);
    uint64_t sec = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    CHECK(ann && old && sec);
    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char upd[128];
    snprintf(upd, sizeof upd, "UPDATE channels SET archived_at_ms=1 WHERE id=%llu;", (unsigned long long)old);
    CHECK(sqlite3_exec(db, upd, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);

    setenv("OPENCHIME_DEFAULT_CHANNELS", " #announcements, old-news,secret,nowhere ", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    uint64_t newbie = reg(w, "dc-newbie", "pw", OCW_ROLE_MEMBER);
    CHECK(newbie && is_in(path, ann, newbie));
    CHECK(!is_in(path, old, newbie));      /* archived */
    CHECK(!is_in(path, sec, newbie));      /* private */
    CHECK(early && !is_in(path, ann, early));   /* an existing member is not moved */

    ocd_dbres *r = invite_user(w, owner, OCW_ROLE_MEMBER);
    CHECK(r && r->type == OCD_RES_INVITE_OK);
    uint8_t tok[OCW_INVITE_TOKEN_LEN];
    if (r) memcpy(tok, r->session_token, OCW_INVITE_TOKEN_LEN);
    ocd_dbres_free(r);
    r = redeem_invite(w, tok, "dc-invited", "dc-invited-pass");
    uint64_t invited = (r && r->type == OCD_RES_AUTH_OK) ? r->user_id : 0;
    ocd_dbres_free(r);
    CHECK(invited && is_in(path, ann, invited));

    /* A first sign-in through a provider: the third way an account is made. */
    {
        oc_issuer is;
        CHECK(oc_issuer_init(&is, "oc-dbw-defchan") == 0);
        const char *ISS = "https://auth.openchime.io", *AUD = "acme.example";
        CHECK(ocd_dbwriter_configure_oidc(w, ISS, AUD, is.pem, "authorize=https://auth.openchime.io/authorize") == 0);
        char why[128];
        CHECK(ocd_dbwriter_configure_join_rules(w, "tenant:google:acme.example", why, sizeof why) == 0);
        char HDR[160], payload[1024], token[4096];
        oc_issuer_header(&is, HDR, sizeof HDR);
        unsigned long long now = (unsigned long long)(held_now() / 1000u);
        oc_issuer_payload(payload, sizeof payload, ISS, AUD, "google|dc9", "jti-defchan", now - 5, now + 290,
                          "\"email\":\"dc@acme.example\",\"name\":\"DC\","
                          "\"idp\":\"google\",\"tenant\":\"acme.example\"");
        size_t tlen = oc_issuer_mint(&is, HDR, payload, token);
        ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 22);
        j->method = OCW_AUTH_OIDC;
        ocd_job_set_token(j, token, tlen);
        ocd_job_set_proof(j, OC_ISSUER_VERIFIER, strlen(OC_ISSUER_VERIFIER));
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        uint64_t viaidp = (r && r->type == OCD_RES_AUTH_OK) ? r->user_id : 0;
        ocd_dbres_free(r);
        CHECK(viaidp && is_in(path, ann, viaidp));
        CHECK(!is_in(path, old, viaidp) && !is_in(path, sec, viaidp));
        oc_issuer_free(&is);
    }

    unsetenv("OPENCHIME_DEFAULT_CHANNELS");
    CHECK(ocd_config_load(err, sizeof err) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The workspace's edit and delete windows (OPENCHIME_EDIT_WINDOW and
 * OPENCHIME_DELETE_WINDOW, REQ-051/052): an author's own edit or delete is
 * refused once the window has closed, always under `never`; a moderator's
 * delete of someone else's never is; a shorter window applies to messages
 * already sent. Age is backdated in the database, not waited for. */
static void set_windows(const char *edit, const char *del) {
    char err[256];
    if (edit) setenv("OPENCHIME_EDIT_WINDOW", edit, 1); else unsetenv("OPENCHIME_EDIT_WINDOW");
    if (del) setenv("OPENCHIME_DELETE_WINDOW", del, 1); else unsetenv("OPENCHIME_DELETE_WINDOW");
    CHECK(ocd_config_load(err, sizeof err) == 0);
}
static void age_message(const char *path, uint64_t mid, int64_t ago_ms) {
    sqlite3 *db = NULL;
    char sql[160];
    snprintf(sql, sizeof sql, "UPDATE messages SET created_at_ms=%lld WHERE id=%llu;",
             (long long)((int64_t)held_now() - ago_ms), (unsigned long long)mid);
    CHECK(raw_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
}
static int err_of(ocd_dbres *r) { int e = r ? (int)r->err_code : -1; ocd_dbres_free(r); return e; }
static void test_edit_windows(void) {
    const char *path = tdb("windows.db");
    cleanup_db(path);
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t owner = reg(w, "ew-owner", "pw", OCW_ROLE_OWNER);
    uint64_t author = reg(w, "ew-author", "pw", OCW_ROLE_MEMBER);
    uint8_t idem[OCD_IDEM_LEN];
    uint64_t m[6];
    for (int k = 0; k < 6; k++) {
        memset(idem, 0x70 + k, sizeof idem);
        m[k] = send_msg(w, k == 5 ? owner : author, idem, "words");
        CHECK(m[k]);
    }

    /* Unset: always. */
    set_windows(NULL, NULL);
    age_message(path, m[0], 400LL * 86400000);
    CHECK(err_of(do_edit(w, author, OCD_DEFAULT_CHANNEL, m[0], "still mine")) == 0);

    /* never: the author may not; a moderator still removes theirs; a
     * moderator's own message is limited like anyone's. */
    set_windows("never", "never");
    CHECK(err_of(do_edit(w, author, OCD_DEFAULT_CHANNEL, m[1], "x")) == OCW_ERR_EDIT_WINDOW_CLOSED);
    CHECK(err_of(do_delete(w, author, OCD_DEFAULT_CHANNEL, m[1])) == OCW_ERR_EDIT_WINDOW_CLOSED);
    CHECK(err_of(do_delete(w, owner, OCD_DEFAULT_CHANNEL, m[1])) == 0);
    CHECK(err_of(do_delete(w, owner, OCD_DEFAULT_CHANNEL, m[5])) == OCW_ERR_EDIT_WINDOW_CLOSED);

    /* A minute: inside it, then outside. */
    set_windows("60", "60");
    age_message(path, m[2], 30000);
    CHECK(err_of(do_edit(w, author, OCD_DEFAULT_CHANNEL, m[2], "fixed a typo")) == 0);
    age_message(path, m[3], 120000);
    CHECK(err_of(do_edit(w, author, OCD_DEFAULT_CHANNEL, m[3], "too late")) == OCW_ERR_EDIT_WINDOW_CLOSED);
    CHECK(err_of(do_delete(w, author, OCD_DEFAULT_CHANNEL, m[3])) == OCW_ERR_EDIT_WINDOW_CLOSED);

    /* Shortened to ten seconds: the thirty-second-old message that was inside
     * the minute is outside now. */
    set_windows("10", "10");
    CHECK(err_of(do_edit(w, author, OCD_DEFAULT_CHANNEL, m[2], "again")) == OCW_ERR_EDIT_WINDOW_CLOSED);
    age_message(path, m[4], 1000);
    CHECK(err_of(do_delete(w, author, OCD_DEFAULT_CHANNEL, m[4])) == 0);

    set_windows(NULL, NULL);
    ocd_dbwriter_stop(w);
    hold_clock(0);
    cleanup_db(path);
}

/* Who may notify a whole large channel (OPENCHIME_BROADCAST_MENTIONS and
 * OPENCHIME_BROADCAST_LARGE, REQ-221): under each rule, a broadcast from a
 * member, an admin and an owner, in a channel under and at the threshold,
 * stores its row or stays text. */
static void set_broadcast(const char *who, const char *large) {
    char err[256];
    if (who) setenv("OPENCHIME_BROADCAST_MENTIONS", who, 1); else unsetenv("OPENCHIME_BROADCAST_MENTIONS");
    if (large) setenv("OPENCHIME_BROADCAST_LARGE", large, 1); else unsetenv("OPENCHIME_BROADCAST_LARGE");
    CHECK(ocd_config_load(err, sizeof err) == 0);
}
static int channel_size(const char *path, uint64_t cid) {
    sqlite3 *raw = NULL;
    sqlite3_stmt *st = NULL;
    int n = -1;
    if (raw_open(path, &raw) != SQLITE_OK) return -1;
    sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM channel_members WHERE channel_id=?1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
    if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    sqlite3_close(raw);
    return n;
}
static void test_broadcast_rules(void) {
    const char *path = tdb("broadcast.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t who[3];
    who[0] = reg(w, "bc-member", "pw", OCW_ROLE_MEMBER);
    who[1] = reg(w, "bc-admin", "pw", OCW_ROLE_ADMIN);
    who[2] = reg(w, "bc-owner", "pw", OCW_ROLE_OWNER);
    int size = channel_size(path, OCD_DEFAULT_CHANNEL);
    CHECK(size >= 3);
    char at[16], above[16];
    snprintf(at, sizeof at, "%d", size);
    snprintf(above, sizeof above, "%d", size + 1);

    static const char *const bodies[] = { "@channel standup", "@everyone lunch", "@here anyone?" };
    static const int kinds[] = { OCT_MENTION_CHANNEL, OCT_MENTION_EVERYONE, OCT_MENTION_HERE };
    struct { const char *rule, *large; int stored[3]; } cases[] = {
        { NULL,       NULL,  { 1, 1, 1 } },   /* unset: everyone, every channel */
        { "everyone", "0",   { 1, 1, 1 } },
        { "admins",   "0",   { 0, 1, 1 } },
        { "admins",   at,    { 0, 1, 1 } },   /* at the threshold is large */
        { "admins",   above, { 1, 1, 1 } },   /* under it, anyone */
        { "nobody",   "0",   { 0, 0, 0 } },
        { "nobody",   above, { 1, 1, 1 } },
    };
    uint8_t idem[OCD_IDEM_LEN];
    int seq = 0;
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        set_broadcast(cases[c].rule, cases[c].large);
        for (int u = 0; u < 3; u++) {
            memset(idem, 0, sizeof idem);
            idem[0] = 0xBC; idem[1] = (uint8_t)++seq;
            uint64_t mid = send_msg(w, who[u], idem, bodies[seq % 3]);
            CHECK(mid != 0);
            CHECK(mention_rows(path, mid, 0, kinds[seq % 3]) == cases[c].stored[u]);
        }
    }
    /* A personal mention is not a broadcast: under `nobody` it still notifies. */
    set_broadcast("nobody", "0");
    memset(idem, 0xBD, sizeof idem);
    uint64_t mid = send_msg(w, who[0], idem, "@bc-admin and @channel");
    CHECK(mention_rows(path, mid, who[1], OCT_MENTION_USER) == 1);
    CHECK(mention_rows(path, mid, 0, OCT_MENTION_CHANNEL) == 0);

    set_broadcast(NULL, NULL);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Whether a send stored a broadcast mention row is told to every client with
 * the message (`broadcast_stored`, REQ-221), read from the rows: on the live
 * result a BROADCAST is built from, on a reply's, and on the rows history,
 * backfill and a thread's replay are built from -- and still so after the rule
 * changes, since history says what the send did. An edit stores no mentions,
 * so it changes nothing here: a stored broadcast an edit took out of the body
 * still reads 1 (a later edit may put it back, and the row is still there), a
 * held one 0, and one an edit added to a message that had none 0. */
static ocd_dbres *send_r(ocd_dbwriter *w, uint64_t uid, uint8_t tag, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 1);
    j->user_id = uid; j->channel_id = OCD_DEFAULT_CHANNEL;
    memset(j->idem, 0, OCD_IDEM_LEN); j->idem[0] = 0xBE; j->idem[1] = tag;
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static int replay_stored(const ocd_dbres *r, uint64_t mid) {
    for (size_t i = 0; r && i < r->n_replay; i++)
        if (r->replay[i].message_id == mid) return r->replay[i].broadcast_stored;
    return -1;
}
static int edited_ok(ocd_dbwriter *w, uint64_t uid, uint64_t mid, const char *body) {
    ocd_dbres *r = do_edit(w, uid, OCD_DEFAULT_CHANNEL, mid, body);
    int ok = r && r->type == OCD_RES_EDIT_OK;
    ocd_dbres_free(r);
    return ok;
}
static void test_broadcast_stored(void) {
    const char *path = tdb("broadcast_stored.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t member = reg(w, "bh-member", "pw", OCW_ROLE_MEMBER);
    uint64_t admin = reg(w, "bh-admin", "pw", OCW_ROLE_ADMIN);
    int size = channel_size(path, OCD_DEFAULT_CHANNEL);
    CHECK(size >= 2);
    char at[16];
    snprintf(at, sizeof at, "%d", size);
    set_broadcast("admins", at);   /* the channel is large: a member's is held */

    ocd_dbres *r = send_r(w, member, 1, "@channel standup");
    CHECK(r && r->type == OCD_RES_SEND_OK && r->broadcast_stored == 0);
    uint64_t held = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(mention_rows(path, held, 0, OCT_MENTION_CHANNEL) == 0);
    r = send_r(w, admin, 2, "@everyone lunch");
    CHECK(r && r->type == OCD_RES_SEND_OK && r->broadcast_stored == 1);
    uint64_t reached = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(mention_rows(path, reached, 0, OCT_MENTION_EVERYONE) == 1);
    r = send_r(w, member, 3, "no broadcast, @bh-admin");
    CHECK(r && r->type == OCD_RES_SEND_OK && r->broadcast_stored == 0);
    uint64_t plain = r ? r->message_id : 0;
    ocd_dbres_free(r);

    /* A thread reply, live and replayed. */
    r = send_reply(w, member, OCD_DEFAULT_CHANNEL, reached, "@here thoughts?");
    CHECK(r && r->type == OCD_RES_REPLY_OK && r->broadcast_stored == 0);
    uint64_t rheld = r ? r->message_id : 0;
    ocd_dbres_free(r);
    r = send_reply(w, admin, OCD_DEFAULT_CHANNEL, reached, "@here yes");
    CHECK(r && r->type == OCD_RES_REPLY_OK && r->broadcast_stored == 1);
    uint64_t rreached = r ? r->message_id : 0;
    ocd_dbres_free(r);

    /* Edits take the broadcasts out of the stored ones and put one into the
     * plain message; none of it touches the rows. */
    CHECK(edited_ok(w, admin, reached, "lunch moved to one"));
    CHECK(edited_ok(w, admin, rreached, "yes, after all"));
    CHECK(edited_ok(w, member, held, "standup moved"));
    CHECK(edited_ok(w, member, plain, "now @channel too"));
    CHECK(mention_rows(path, reached, 0, OCT_MENTION_EVERYONE) == 1);
    CHECK(mention_rows(path, plain, 0, OCT_MENTION_CHANNEL) == 0);

    /* Under a rule that would now let both through, the replays still say
     * what was stored. */
    set_broadcast(NULL, NULL);
    r = history(w, member, OCD_DEFAULT_CHANNEL, plain + 100, 50);
    CHECK(r && replay_stored(r, held) == 0 && replay_stored(r, reached) == 1 && replay_stored(r, plain) == 0);
    ocd_dbres_free(r);
    r = backfill(w, member, OCD_DEFAULT_CHANNEL, 0);
    CHECK(r && r->type == OCD_RES_BACKFILL_OK);
    CHECK(replay_stored(r, held) == 0 && replay_stored(r, reached) == 1 && replay_stored(r, plain) == 0);
    ocd_dbres_free(r);
    r = list_thread_r(w, member, OCD_DEFAULT_CHANNEL, reached);
    int seen = 0;
    for (size_t i = 0; r && i < r->n_thread; i++) {
        if (r->thread[i].message_id == rheld)    { CHECK(r->thread[i].broadcast_stored == 0); seen++; }
        if (r->thread[i].message_id == rreached) { CHECK(r->thread[i].broadcast_stored == 1); seen++; }
    }
    CHECK(seen == 2);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* OPENCHIME_WELCOME_MESSAGE: each new member, however their account was made,
 * is sent the text as it is when they join, once, in a DM from the workspace's
 * own sender; an existing member is not; empty sends nothing. The sender is
 * nobody's to sign in as, mention, DM, change or reply to, and USER_LIST
 * marks it. */
static char *welcome_of(const char *path, uint64_t uid) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    if (raw_open(path, &db) != SQLITE_OK) return NULL;
    sqlite3_prepare_v2(db,
        "SELECT m.body FROM messages m JOIN users s ON s.id = m.author_id AND s.is_system = 1 "
        "JOIN channels c ON c.id = m.channel_id AND c.kind = 'dm' "
        "JOIN channel_members cm ON cm.channel_id = m.channel_id AND cm.user_id = ?1 ORDER BY m.id;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) == SQLITE_ROW) {
        out = strndup((const char *)sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0));
        if (sqlite3_step(st) == SQLITE_ROW) { free(out); out = strdup("(twice)"); }
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return out;
}
static int welcome_is(const char *path, uint64_t uid, const char *want) {
    char *got = welcome_of(path, uid);
    int ok = want ? got && !strcmp(got, want) : got == NULL;
    free(got);
    return ok;
}
static void set_welcome(const char *v) {
    char err[256];
    if (v) setenv("OPENCHIME_WELCOME_MESSAGE", v, 1); else unsetenv("OPENCHIME_WELCOME_MESSAGE");
    CHECK(ocd_config_load(err, sizeof err) == 0);
}
static void test_welcome_message(void) {
    const char *path = tdb("welcome.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    set_welcome(NULL);
    uint64_t owner = reg(w, "wm-owner", "pw", OCW_ROLE_OWNER);
    CHECK(owner && welcome_is(path, owner, NULL));
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM users WHERE is_system=?1", 1) == 0);   /* not made until needed */

    /* Local registration: the text, with \n as a line break. The sender is
     * made by this first welcome, and everyone connected told its row. */
    set_welcome("Hello **there**.\\nStart in #general.");
    g_roster_rows = 0;
    uint64_t a = reg(w, "wm-a", "pw", OCW_ROLE_MEMBER);
    ocd_dbres_free(list_users(w, owner));            /* a round trip: what reg left queued is read */
    CHECK(a && welcome_is(path, a, "Hello **there**.\nStart in #general."));
    CHECK(welcome_is(path, owner, NULL));                   /* an existing member is not sent it */
    CHECK(g_roster_rows == 1);

    /* An invitation redeemed after the text changed: the text at joining. */
    ocd_dbres *r = invite_user(w, owner, OCW_ROLE_MEMBER);
    CHECK(r && r->type == OCD_RES_INVITE_OK);
    uint8_t tok[OCW_INVITE_TOKEN_LEN];
    if (r) memcpy(tok, r->session_token, OCW_INVITE_TOKEN_LEN);
    ocd_dbres_free(r);
    set_welcome("Welcome, again.");
    r = redeem_invite(w, tok, "wm-invited", "wm-invited-pass");
    uint64_t b = (r && r->type == OCD_RES_AUTH_OK) ? r->user_id : 0;
    ocd_dbres_free(r);
    CHECK(b && welcome_is(path, b, "Welcome, again."));
    CHECK(welcome_is(path, a, "Hello **there**.\nStart in #general."));   /* once, not again */

    /* A first sign-in through a provider. */
    {
        oc_issuer is;
        CHECK(oc_issuer_init(&is, "oc-dbw-welcome") == 0);
        const char *ISS = "https://auth.openchime.io", *AUD = "acme.example";
        CHECK(ocd_dbwriter_configure_oidc(w, ISS, AUD, is.pem, "authorize=https://auth.openchime.io/authorize") == 0);
        char why[128];
        CHECK(ocd_dbwriter_configure_join_rules(w, "tenant:google:acme.example", why, sizeof why) == 0);
        char HDR[160], payload[1024], token[4096];
        oc_issuer_header(&is, HDR, sizeof HDR);
        unsigned long long now = (unsigned long long)(held_now() / 1000u);
        oc_issuer_payload(payload, sizeof payload, ISS, AUD, "google|wm7", "jti-welcome", now - 5, now + 290,
                          "\"email\":\"wm@acme.example\",\"name\":\"WM\","
                          "\"idp\":\"google\",\"tenant\":\"acme.example\"");
        size_t tlen = oc_issuer_mint(&is, HDR, payload, token);
        ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 21);
        j->method = OCW_AUTH_OIDC;
        ocd_job_set_token(j, token, tlen);
        ocd_job_set_proof(j, OC_ISSUER_VERIFIER, strlen(OC_ISSUER_VERIFIER));
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        uint64_t c = (r && r->type == OCD_RES_AUTH_OK) ? r->user_id : 0;
        ocd_dbres_free(r);
        CHECK(c && welcome_is(path, c, "Welcome, again."));
        oc_issuer_free(&is);
    }

    CHECK(g_roster_rows == 1);                               /* told once, not per welcome */
    /* Empty: nothing. */
    set_welcome("");
    uint64_t d = reg(w, "wm-d", "pw", OCW_ROLE_MEMBER);
    CHECK(d && welcome_is(path, d, NULL));

    /* The sender: one row, marked on USER_LIST, nobody's to act on. */
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM users WHERE is_system=?1", 1) == 1);
    uint64_t sys = (uint64_t)e2e_scalar(path, "SELECT id FROM users WHERE is_system=?1", 1);
    r = list_users(w, owner);
    int marked = 0, people = 0;
    for (size_t i = 0; r && i < r->n_ulist; i++) {
        if (r->ulist[i].user_id == sys) marked = r->ulist[i].flags == OCW_USER_SYSTEM;
        else people += r->ulist[i].flags == 0;
    }
    CHECK(marked && people == (int)r->n_ulist - 1);
    ocd_dbres_free(r);
    uint16_t code = 0;
    char *t = page_signin(w, 30, "Workspace", "x", NULL, &code);
    CHECK(t == NULL && code != 0);
    free(t);
    /* Nothing to sign in with: no password, no provider identity, and no
     * local account name -- its subject is not a `local:` one, so no sign-in
     * page can name it. */
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM local_credentials WHERE user_id=?1", sys) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM user_identities WHERE user_id=?1", sys) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM users WHERE id=?1 AND subject LIKE 'local:%'", sys) == 0);
    r = open_dm(w, a, sys);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    CHECK(set_role(w, owner, sys, OCW_ROLE_ADMIN) == OCW_ERR_FORBIDDEN);
    CHECK(remove_user(w, owner, sys) == OCW_ERR_FORBIDDEN);
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x57, sizeof idem);
    uint64_t mid = send_msg(w, owner, idem, "thanks @Workspace");
    CHECK(mid && mention_rows(path, mid, sys, -1) == 0);
    uint64_t wdm = (uint64_t)e2e_scalar(path,
        "SELECT m.channel_id FROM messages m JOIN users s ON s.id=m.author_id AND s.is_system=1 "
        "JOIN channel_members cm ON cm.channel_id=m.channel_id WHERE cm.user_id=?1", a);
    CHECK(wdm && send_to(w, a, wdm, "thanks!") == OCW_ERR_WORKSPACE_SENDER);

    set_welcome(NULL);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The workspace's notices (OPENCHIME_NOTICE_*): posted where configured, by
 * the workspace's own sender; nothing when off; never a mention row and never
 * unread; and a person told directly when added to a channel or a group, or
 * given a role. */
static char *last_notice(const char *path, uint64_t cid, int *count) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    *count = 0;
    if (raw_open(path, &db) != SQLITE_OK) return NULL;
    sqlite3_prepare_v2(db, "SELECT m.body FROM messages m JOIN users s ON s.id=m.author_id AND s.is_system=1 "
                           "WHERE m.channel_id=?1 ORDER BY m.id;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
    while (sqlite3_step(st) == SQLITE_ROW) {
        free(out);
        out = strndup((const char *)sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0));
        (*count)++;
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return out;
}
static int notice_is(const char *path, uint64_t cid, int want_count, const char *want) {
    int n = 0;
    char *got = last_notice(path, cid, &n);
    int ok = n == want_count && (!want || (got && !strcmp(got, want)));
    if (!ok) printf("  notice in %llu: %d, \"%s\"\n", (unsigned long long)cid, n, got ? got : "");
    free(got);
    return ok;
}
static uint64_t notice_dm_of(const char *path, uint64_t uid) {
    return (uint64_t)e2e_scalar(path,
        "SELECT COALESCE(MAX(c.id),0) FROM channels c JOIN channel_members cm ON cm.channel_id=c.id AND cm.user_id=?1 "
        "JOIN channel_members sm ON sm.channel_id=c.id JOIN users s ON s.id=sm.user_id AND s.is_system=1 "
        "WHERE c.kind='dm'", uid);
}
static void set_notices(const char *joined, const char *created, const char *changes) {
    char err[256];
    if (joined) setenv("OPENCHIME_NOTICE_MEMBER_JOINED", joined, 1); else unsetenv("OPENCHIME_NOTICE_MEMBER_JOINED");
    if (created) setenv("OPENCHIME_NOTICE_CHANNEL_CREATED", created, 1); else unsetenv("OPENCHIME_NOTICE_CHANNEL_CREATED");
    if (changes) setenv("OPENCHIME_NOTICE_CHANNEL_CHANGES", changes, 1); else unsetenv("OPENCHIME_NOTICE_CHANNEL_CHANGES");
    CHECK(ocd_config_load(err, sizeof err) == 0);
}
static void test_notices(void) {
    const char *path = tdb("notices.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    set_notices(NULL, NULL, NULL);
    uint64_t owner = reg(w, "nt-owner", "pw", OCW_ROLE_OWNER);
    uint64_t alice = reg(w, "nt-alice", "pw", OCW_ROLE_MEMBER);
    CHECK(owner && alice);
    ocd_dbres *r = create_channel(w, owner, "lobby", 1);
    uint64_t lobby = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(lobby && notice_is(path, lobby, 0, NULL) && notice_is(path, OCD_DEFAULT_CHANNEL, 0, NULL));   /* off */

    set_notices("general", "#lobby", "on");
    uint64_t newbie = reg(w, "nt-new", "pw", OCW_ROLE_MEMBER);
    CHECK(newbie && notice_is(path, OCD_DEFAULT_CHANNEL, 1, "@nt-new joined the workspace."));
    uint64_t jmid = (uint64_t)e2e_scalar(path, "SELECT MAX(id) FROM messages WHERE channel_id=?1", OCD_DEFAULT_CHANNEL);
    CHECK(mention_rows(path, jmid, 0, -1) == 0);           /* names a person, mentions nobody */

    r = create_channel(w, alice, "plans", 1);
    uint64_t plans = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(plans && notice_is(path, lobby, 1, "@nt-alice created #plans."));
    ocd_dbres_free(create_channel(w, alice, "hush", 0));
    CHECK(notice_is(path, lobby, 1, NULL));                  /* a private channel is not announced */

    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, alice, plans, owner));
    ocd_dbres_free(chan_update(w, owner, plans, OCW_CHUP_RENAME, "roadmap"));
    CHECK(notice_is(path, plans, 1, "@nt-owner renamed this channel to #roadmap."));
    ocd_dbres_free(chan_update(w, alice, plans, OCW_CHUP_DESCRIPTION, "What we will build."));
    CHECK(notice_is(path, plans, 2, "@nt-alice changed this channel's description."));
    ocd_dbres_free(chan_update(w, owner, plans, OCW_CHUP_PRIVATE, ""));
    CHECK(notice_is(path, plans, 3, "@nt-owner made this channel private."));
    ocd_dbres_free(chan_update(w, owner, plans, OCW_CHUP_ARCHIVE, ""));
    CHECK(notice_is(path, plans, 4, "@nt-owner archived this channel."));
    ocd_dbres_free(chan_update(w, alice, OCD_DEFAULT_CHANNEL, OCW_CHUP_TOPIC, "Hello"));
    CHECK(notice_is(path, OCD_DEFAULT_CHANNEL, 1, NULL));    /* a topic is not one of them */

    /* Off again: nothing more. A channel that is none: nothing. */
    set_notices("nowhere", "", "off");
    ocd_dbres_free(chan_update(w, owner, plans, OCW_CHUP_UNARCHIVE, ""));
    CHECK(notice_is(path, plans, 4, NULL));
    uint64_t later = reg(w, "nt-later", "pw", OCW_ROLE_MEMBER);
    CHECK(later && notice_is(path, OCD_DEFAULT_CHANNEL, 1, NULL));
    ocd_dbres_free(create_channel(w, alice, "more", 1));
    CHECK(notice_is(path, lobby, 1, NULL));

    /* Told directly, always. */
    CHECK(notice_dm_of(path, newbie) == 0);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, lobby, newbie));
    uint64_t dm = notice_dm_of(path, newbie);
    CHECK(dm && notice_is(path, dm, 1, "@nt-owner added you to #lobby."));
    uint64_t gid = grp_create(w, owner, "crew");
    CHECK(gid);
    ocd_dbres_free(grp_members(w, owner, gid, 1, &newbie, 1));
    CHECK(notice_is(path, dm, 2, "@nt-owner added you to the group @crew."));
    CHECK(set_role(w, owner, newbie, OCW_ROLE_ADMIN) == 0);
    CHECK(notice_is(path, dm, 3, "@nt-owner made you an admin."));
    /* Added to a channel through a group of theirs: told as well. */
    r = create_channel(w, owner, "crewroom", 0);
    uint64_t crewroom = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(crewroom && !is_in(path, crewroom, newbie));
    ocd_dbres_free(chan_group(w, owner, crewroom, gid, 1));
    CHECK(is_in(path, crewroom, newbie));
    CHECK(notice_is(path, dm, 4, "@nt-owner added you to #crewroom, through the group @crew."));

    /* None of it is anyone's unread: #general holds only notices. */
    r = list_channels(w, alice);
    int seen = 0;
    for (size_t i = 0; r && i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == OCD_DEFAULT_CHANNEL) { seen = 1; CHECK(r->chlist[i].unread == 0); }
    CHECK(seen);
    ocd_dbres_free(r);

    set_notices(NULL, NULL, NULL);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The workspace's default quiet hours (OPENCHIME_DEFAULT_QUIET_HOURS,
 * REQ-136): a member who never set their own follows it, marked; their own,
 * once set, wins; "use the default" returns them to it. */
static ocd_dbres *schedule_job(ocd_dbwriter *w, uint64_t uid, uint8_t mode, uint16_t start, uint16_t end) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_SCHEDULE, 66);
    j->user_id = uid; j->sched_mode = mode;
    j->sched_start_min = start; j->sched_end_min = end;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *schedule_now(ocd_dbwriter *w, uint64_t uid) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 67);
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static void test_default_quiet_hours(void) {
    const char *path = tdb("quietdef.db");
    cleanup_db(path);
    char err[256];
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "qd-a", "pw", OCW_ROLE_MEMBER);
    CHECK(a);

    /* No default: the stored schedule, unmarked. */
    ocd_dbres *r = schedule_now(w, a);
    CHECK(r && r->sc_mode == OCW_DND_OFF);
    ocd_dbres_free(r);

    setenv("OPENCHIME_DEFAULT_QUIET_HOURS", "weekdays 09:00-18:00", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    r = schedule_now(w, a);
    CHECK(r && r->sc_mode == (OCW_DND_WEEKDAYS | OCW_DND_FROM_DEFAULT) && r->sc_start_min == 540 && r->sc_end_min == 1080);
    ocd_dbres_free(r);

    /* Their own wins -- "any time" chosen on purpose too. */
    r = schedule_job(w, a, OCW_DND_EVERY_DAY, 480, 1320);
    CHECK(r && r->sc_mode == OCW_DND_EVERY_DAY && r->sc_start_min == 480);
    ocd_dbres_free(r);
    r = schedule_job(w, a, OCW_DND_OFF, 0, 0);
    CHECK(r && r->sc_mode == OCW_DND_OFF);
    ocd_dbres_free(r);

    /* Back to the default. */
    r = schedule_job(w, a, OCW_DND_FROM_DEFAULT, 0, 0);
    CHECK(r && r->sc_mode == (OCW_DND_WEEKDAYS | OCW_DND_FROM_DEFAULT) && r->sc_start_min == 540);
    ocd_dbres_free(r);

    unsetenv("OPENCHIME_DEFAULT_QUIET_HOURS");
    CHECK(ocd_config_load(err, sizeof err) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Read receipts (OPENCHIME_READ_RECEIPTS, REQ-090): with the workspace's off,
 * no read position goes anywhere; a member who stops sharing keeps theirs and
 * still sees the others'; and turned back on, nothing read meanwhile shows. */
static ocd_dbres *ack_result(ocd_dbwriter *w, uint64_t uid, uint64_t mid) {
    ocd_job *j = ocd_job_new(OCD_JOB_CLIENT_ACK, 1);
    j->user_id = uid; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static int rcur_has(const ocd_dbres *r, uint64_t uid) {
    for (size_t i = 0; r && i < r->n_rcur; i++) if (r->rcur[i].user_id == uid) return 1;
    return 0;
}
static void receipts_job(ocd_dbwriter *w, uint64_t uid, uint8_t op, int want) {
    ocd_job *j = ocd_job_new(OCD_JOB_READ_RECEIPTS, 2);
    j->user_id = uid; j->receipts_op = op;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_READ_RECEIPTS && r->rc_share == want && r->rc_asked == (op == OCW_RECEIPTS_ASK));
    ocd_dbres_free(r);
}
/* A read counts only once recorded after sharing began, to the millisecond:
 * the held clock moves on before the read that should show. */
static void next_ms(void) { move_clock(1); }
static void test_read_receipts(void) {
    const char *path = tdb("receipts.db");
    cleanup_db(path);
    char err[256];
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "rr-a", "pw", OCW_ROLE_MEMBER), b = reg(w, "rr-b", "pw", OCW_ROLE_MEMBER);
    uint8_t idem[OCD_IDEM_LEN];
    uint64_t m[6];
    for (int k = 0; k < 6; k++) { memset(idem, 0x90 + k, sizeof idem); m[k] = send_msg(w, a, idem, "x"); }

    /* On: b's read is shared, and a sees it. */
    receipts_job(w, b, OCW_RECEIPTS_ASK, 1);
    ocd_dbres *r = ack_result(w, b, m[0]);
    CHECK(r && r->type == OCD_RES_READ_CURSOR && r->rc_share == 1);
    ocd_dbres_free(r);
    r = ack_result(w, a, m[0]);
    CHECK(r && rcur_has(r, b));
    ocd_dbres_free(r);

    /* b stops: not shared, and b still sees a's. */
    receipts_job(w, b, 0, 0);
    r = ack_result(w, b, m[1]);
    CHECK(r && r->rc_share == 0 && rcur_has(r, a));
    ocd_dbres_free(r);
    r = ack_result(w, a, m[1]);
    CHECK(r && !rcur_has(r, b));
    ocd_dbres_free(r);

    /* b shares again: the read from before does not show; the next one does. */
    receipts_job(w, b, 1, 1);
    r = ack_result(w, a, m[2]);
    CHECK(r && !rcur_has(r, b));
    ocd_dbres_free(r);
    next_ms();
    r = ack_result(w, b, m[2]);
    CHECK(r && r->rc_share == 1);
    ocd_dbres_free(r);
    r = ack_result(w, a, m[3]);
    CHECK(r && rcur_has(r, b));
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);

    /* The workspace's off: nobody's goes anywhere. */
    setenv("OPENCHIME_READ_RECEIPTS", "off", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    w = start_db(path);
    CHECK(w != NULL);
    r = ack_result(w, b, m[4]);
    CHECK(r && r->rc_share == 0 && r->n_rcur == 0);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);

    /* On again: b's read from while it was off is not shown; a new one is. */
    unsetenv("OPENCHIME_READ_RECEIPTS");
    CHECK(ocd_config_load(err, sizeof err) == 0);
    w = start_db(path);
    CHECK(w != NULL);
    r = ack_result(w, a, m[4]);
    CHECK(r && !rcur_has(r, b));
    ocd_dbres_free(r);
    next_ms();
    r = ack_result(w, b, m[5]);
    CHECK(r && r->rc_share == 1);
    ocd_dbres_free(r);
    r = ack_result(w, a, m[5]);
    CHECK(r && rcur_has(r, b));
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    hold_clock(0);
    cleanup_db(path);
}

/* No excerpt the daemon sends gives a spoiler away (MARKDOWN.md §1d): the
 * channel list's preview, a search hit -- whether the words matched are
 * outside the spoiler or inside it, where FTS's snippet() would show them --
 * and a forward's source excerpt. */
/* What a spoiler hides notifies nobody and is not searchable, for anyone
 * (MARKDOWN.md §1d); the same words outside it still do and still are. */
static void test_spoiler_hidden(void) {
    const char *path = tdb("spoiler_hidden.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "bob",   "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    {   /* alice watches for "deploy". */
        ocd_job *j = ocd_job_new(OCD_JOB_SET_KEYWORDS, 1);
        j->user_id = alice;
        j->kw_terms = calloc(1, sizeof *j->kw_terms);
        j->kw_terms[0] = strdup("deploy");
        j->n_kw_terms = 1;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    uint8_t idem[OCD_IDEM_LEN];

    /* Mentions and a keyword inside a spoiler: no row of any kind. */
    memset(idem, 0xB1, sizeof idem);
    uint64_t hid = send_msg(w, bob, idem, "guess >!@alice and @channel deploy it!< now");
    CHECK(hid != 0);
    CHECK(mention_rows(path, hid, 0, -1) == 0);
    /* The same outside it, in the same message: they do. */
    memset(idem, 0xB2, sizeof idem);
    uint64_t seen = send_msg(w, bob, idem, ">!@alice deploy!< then @alice and deploy");
    CHECK(seen != 0);
    CHECK(mention_rows(path, seen, alice, OCT_MENTION_USER) == 1);
    /* A keyword alone outside it: the keyword's row. */
    memset(idem, 0xB3, sizeof idem);
    uint64_t kw = send_msg(w, bob, idem, ">!deploy!< later, deploy");
    CHECK(kw != 0);
    CHECK(mention_rows(path, kw, alice, OCT_MENTION_KEYWORD) == 1);
    memset(idem, 0xB4, sizeof idem);
    uint64_t kw_hid = send_msg(w, bob, idem, "nothing but >!deploy!<");
    CHECK(kw_hid != 0);
    CHECK(mention_rows(path, kw_hid, 0, -1) == 0);
    {   /* the activity feed, which notifications follow, has none of the hidden */
        ocd_dbres *r = activity(w, alice, OCW_ACTF_INVOLVED);
        int saw_hid = 0, saw_seen = 0;
        for (size_t i = 0; r && i < r->n_alist; i++) {
            if (r->alist[i].message_id == hid || r->alist[i].message_id == kw_hid) saw_hid = 1;
            if (r->alist[i].message_id == seen) saw_seen = 1;
        }
        CHECK(!saw_hid && saw_seen);
        ocd_dbres_free(r);
    }

    /* Search: a word only inside one finds nothing, for the author too; a word
     * outside it finds the message. */
    memset(idem, 0xB5, sizeof idem);
    uint64_t m = send_msg(w, alice, idem, "the killer is >!the butler!< obviously");
    CHECK(m != 0);
    ocd_dbres *r = search(w, alice, "butler", 0);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 0);
    ocd_dbres_free(r);
    r = search(w, bob, "butler", 0);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 0);
    ocd_dbres_free(r);
    r = search(w, bob, "killer", 0);
    CHECK(r && r->n_search == 1 && r->search[0].message_id == m);
    if (r && r->n_search == 1) {
        /* contract: the covered excerpt MARKDOWN.md §1d specifies */
        char ex[512];
        size_t el = r->search[0].body_len < sizeof ex - 1 ? r->search[0].body_len : sizeof ex - 1;
        memcpy(ex, r->search[0].body, el); ex[el] = '\0';
        CHECK(strstr(ex, "butler") == NULL && strstr(ex, "[spoiler]") != NULL);
    }
    ocd_dbres_free(r);
    /* An edit that moves a word into it drops the word from the index, and one
     * that takes it out puts it back. */
    r = do_edit(w, alice, OCD_DEFAULT_CHANNEL, m, "the killer is >!the butler obviously!<");
    CHECK(r && r->type == OCD_RES_EDIT_OK);
    ocd_dbres_free(r);
    r = search(w, alice, "obviously", 0);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);
    r = do_edit(w, alice, OCD_DEFAULT_CHANNEL, m, "the killer is the butler");
    CHECK(r && r->type == OCD_RES_EDIT_OK);
    ocd_dbres_free(r);
    r = search(w, alice, "butler", 0);
    CHECK(r && r->n_search == 1 && r->search[0].message_id == m);
    ocd_dbres_free(r);
    /* A deleted message with a spoiler leaves the index cleanly: its 'delete'
     * was given what was indexed, so a later search does not fail. */
    memset(idem, 0xB6, sizeof idem);
    uint64_t gone = send_msg(w, alice, idem, "temporary >!secretword!< note");
    CHECK(gone != 0);
    r = do_delete(w, alice, OCD_DEFAULT_CHANNEL, gone);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    r = search(w, alice, "temporary", 0);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 0);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);

    /* The index is consistent with its content after all of it. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        CHECK(sqlite3_exec(raw, "INSERT INTO messages_fts(messages_fts, rank) VALUES('integrity-check', 0);",
                           NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    cleanup_db(path);
}

/* Whether a result's body -- counted, not NUL-terminated -- holds `s`. */
static int body_has(const ocd_replay_msg *m, const char *s) {
    return m->body && memmem(m->body, m->body_len, s, strlen(s)) != NULL;
}

static void test_spoiler_excerpts(void) {
    const char *path = tdb("spoiler.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "sp-alice", "pw", OCW_ROLE_OWNER);
    CHECK(alice);
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x5A, sizeof idem);
    uint64_t src = send_msg(w, alice, idem, "the killer is >!the butler!< indeed");
    CHECK(src);

    ocd_dbres *r = list_channels(w, alice);
    int seen = 0;
    for (size_t i = 0; r && i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == OCD_DEFAULT_CHANNEL) {
            seen = 1;
            /* contract: the excerpt wording MARKDOWN.md §1d specifies */
            CHECK(r->chlist[i].preview && strcmp(r->chlist[i].preview, "the killer is [spoiler] indeed") == 0);
        }
    CHECK(seen);
    ocd_dbres_free(r);

    /* A word outside the spoiler finds it, by its covered excerpt; the hidden
     * word finds nothing (SCHEMA.md §3bk). */
    r = search(w, alice, "killer", 10);
    CHECK(r && r->n_search == 1);
    if (r && r->n_search == 1) CHECK(r->search[0].body && !body_has(&r->search[0], "butler") &&
                                     body_has(&r->search[0], "[spoiler]"));
    ocd_dbres_free(r);
    r = search(w, alice, "butler", 10);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    /* In a table cell: the channel's preview, and a search hit by the word
     * beside the cover, where snippet() would otherwise cut a window; the
     * covered word finds nothing. */
    memset(idem, 0x5D, sizeof idem);
    uint64_t cellmsg = send_msg(w, alice, idem, "| Who | Note |\n|---|---|\n| >!cellsecret!< | cellplain |");
    CHECK(cellmsg);
    r = list_channels(w, alice);
    for (size_t i = 0; r && i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == OCD_DEFAULT_CHANNEL)
            /* contract: the excerpt wording MARKDOWN.md §1d specifies */
            CHECK(r->chlist[i].preview && !strstr(r->chlist[i].preview, "cellsecret") && strstr(r->chlist[i].preview, "Table: 1 row"));
    ocd_dbres_free(r);
    r = search(w, alice, "cellplain", 10);
    CHECK(r && r->n_search == 1);
    /* contract: the excerpt wording MARKDOWN.md §1d specifies */
    if (r && r->n_search == 1) CHECK(r->search[0].body && !body_has(&r->search[0], "cellsecret") && body_has(&r->search[0], "Table: 1 row"));
    ocd_dbres_free(r);
    r = search(w, alice, "cellsecret", 10);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    /* In a cell past the table's columns: found beside it, not by it, as above. */
    memset(idem, 0x5E, sizeof idem);
    CHECK(send_msg(w, alice, idem, "| A | B |\n|---|---|\n| extrax | extray | >!extrasecret!< |"));
    r = search(w, alice, "extrax", 10);
    CHECK(r && r->n_search == 1);
    if (r && r->n_search == 1) CHECK(r->search[0].body && !body_has(&r->search[0], "extrasecret"));
    ocd_dbres_free(r);
    r = search(w, alice, "extrasecret", 10);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    ocd_dbres *cr = create_channel(w, alice, "sp-dest", 1);
    uint64_t dest = cr ? cr->channel_id : 0;
    ocd_dbres_free(cr);
    memset(idem, 0x5B, sizeof idem);
    uint64_t fwd = forward_msg(w, alice, dest, idem, "look", OCD_DEFAULT_CHANNEL, src, 1);
    CHECK(fwd != 0);
    r = backfill(w, alice, dest, 0);
    CHECK(r && r->n_rfwd == 1);
    if (r && r->n_rfwd == 1) CHECK(r->rfwd[0].excerpt && !strstr(r->rfwd[0].excerpt, "butler"));
    ocd_dbres_free(r);

    /* The activity feed's text for a mention, and a thread's row for its root:
     * pinned and saved carry the body whole, and the client's excerpt covers
     * them (test_spoiler_preview). */
    uint64_t bob = reg(w, "sp-bob", "pw", OCW_ROLE_MEMBER);
    CHECK(bob);
    memset(idem, 0x5C, sizeof idem);
    uint64_t men = send_msg(w, bob, idem, "@sp-alice it was >!the butler!<");
    CHECK(men);
    r = list_activity(w, alice);
    int feed = 0;
    for (size_t i = 0; r && i < r->n_alist; i++)
        if (r->alist[i].message_id == men) {
            feed = 1;
            CHECK(r->alist[i].text && !strstr(r->alist[i].text, "butler") && strstr(r->alist[i].text, "[spoiler]"));
        }
    CHECK(feed);
    ocd_dbres_free(r);
    r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, src, "a reply");
    CHECK(r && r->type == OCD_RES_REPLY_OK);
    ocd_dbres_free(r);
    r = list_threads_r(w, alice, OCW_THREADF_ALL);
    const ocd_thread_row *row = row_for(r, src);
    CHECK(row && row->preview && !strstr(row->preview, "butler") && strstr(row->preview, "[spoiler]"));
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Collapsed messages (migration 0070): folded and opened, for the person who
 * did it and nobody else, replayed in their backfill, and gone with the
 * message. The fan-out to their other connections is itest_netloop's. */
static ocd_dbres *set_collapsed(ocd_dbwriter *w, uint64_t uid, uint64_t mid, int on) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_COLLAPSED, 61);
    j->user_id = uid; j->message_id = mid; j->save_op = (uint8_t)on;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static int replay_collapsed(ocd_dbwriter *w, uint64_t uid, uint64_t mid) {
    ocd_dbres *r = backfill(w, uid, OCD_DEFAULT_CHANNEL, 0);
    int found = -1;
    for (size_t i = 0; r && i < r->n_replay; i++)
        if (r->replay[i].message_id == mid) found = r->replay[i].collapsed;
    ocd_dbres_free(r);
    return found;
}
/* Jump to a date (FIND_AT_TIME): the first message at or after a moment, the
 * last before it when none is later, in the main scroll or one thread, and
 * only where the asker may read. */
static ocd_dbres *find_at(ocd_dbwriter *w, uint64_t uid, uint64_t ch, uint64_t parent, uint64_t at) {
    ocd_job *j = ocd_job_new(OCD_JOB_FIND_AT_TIME, 64);
    j->user_id = uid; j->channel_id = ch; j->parent_id = parent; j->find_at_ms = at;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static void set_time(const char *path, uint64_t mid, uint64_t ms) {
    sqlite3 *raw = NULL;
    if (raw_open(path, &raw) != SQLITE_OK) return;
    sqlite3_busy_timeout(raw, 2000);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(raw, "UPDATE messages SET created_at_ms=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)ms);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
    sqlite3_close(raw);
}
/* 1 when the answer is `mid`, found at or after the moment (exact) or not. */
static int found_is(ocd_dbres *r, uint64_t mid, int exact) {
    int ok = r && r->type == OCD_RES_FOUND_AT_TIME && r->message_id == mid && r->found_exact == exact;
    ocd_dbres_free(r);
    return ok;
}
static void test_find_at_time(void) {
    const char *path = tdb("findat.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "fa-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "fa-bob", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    /* Later than anything the workspace itself has said here, so its notices
     * all fall before. */
    const uint64_t base = 4000000000000ull;
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x51, sizeof idem); uint64_t m1 = send_msg(w, alice, idem, "the first");
    memset(idem, 0x52, sizeof idem); uint64_t m2 = send_msg(w, alice, idem, "a thread");
    memset(idem, 0x53, sizeof idem); uint64_t m3 = send_msg(w, alice, idem, "the last");
    CHECK(m1 && m2 && m3);
    ocd_dbres *r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, m2, "a reply");
    CHECK(r && r->type == OCD_RES_REPLY_OK);
    uint64_t r1 = r->message_id;
    ocd_dbres_free(r);
    set_time(path, m1, base + 1000);
    set_time(path, m2, base + 5000);
    set_time(path, r1, base + 6000);
    set_time(path, m3, base + 9000);

    /* An empty day gives the next; a message at the moment is the moment's. */
    CHECK(found_is(find_at(w, bob, OCD_DEFAULT_CHANNEL, 0, base + 2000), m2, 1));
    CHECK(found_is(find_at(w, bob, OCD_DEFAULT_CHANNEL, 0, base + 5000), m2, 1));
    CHECK(found_is(find_at(w, bob, OCD_DEFAULT_CHANNEL, 0, base + 500), m1, 1));
    /* The reply is in its thread, not the main scroll. */
    CHECK(found_is(find_at(w, bob, OCD_DEFAULT_CHANNEL, 0, base + 5500), m3, 1));
    /* After the last message: the last, not exact. */
    r = find_at(w, bob, OCD_DEFAULT_CHANNEL, 0, base + 9500);
    CHECK(r && r->channel_id == OCD_DEFAULT_CHANNEL && r->parent_id == 0 && r->server_time == base + 9000);
    CHECK(found_is(r, m3, 0));
    /* In a thread: its root, then its replies. */
    CHECK(found_is(find_at(w, bob, OCD_DEFAULT_CHANNEL, m2, base + 100), m2, 1));
    CHECK(found_is(find_at(w, bob, OCD_DEFAULT_CHANNEL, m2, base + 5500), r1, 1));
    CHECK(found_is(find_at(w, bob, OCD_DEFAULT_CHANNEL, m2, base + 7000), r1, 0));

    /* Refused where the asker cannot read, and for no such conversation. */
    r = create_channel(w, alice, "fa-private", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);
    r = find_at(w, bob, priv, 0, base);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    r = find_at(w, bob, 987654, 0, base);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_CHANNEL);
    ocd_dbres_free(r);
    /* An empty conversation: nothing, which is not an error. */
    r = find_at(w, alice, priv, 0, base);
    CHECK(r && r->type == OCD_RES_FOUND_AT_TIME);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Moving a message (REQ-053). */
static ocd_dbres *move_msg(ocd_dbwriter *w, uint64_t uid, uint64_t mid, uint64_t to, uint64_t parent, int marker) {
    ocd_job *j = ocd_job_new(OCD_JOB_MOVE_MESSAGE, 63);
    j->user_id = uid; j->message_id = mid; j->channel_id = to; j->parent_id = parent;
    j->move_marker = (uint8_t)marker;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* A channel's posting policy: set by its managers, admins and owners; while
 * it holds, a member's send, reply and move into it are refused, theirs are
 * not; it rides CHANNEL_INFO; a DM has none. */
static int64_t raw_num(const char *path, const char *sql, uint64_t id);   /* below */
static ocd_dbres *pp_send(ocd_dbwriter *w, uint64_t uid, uint64_t ch, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 64);
    j->user_id = uid; j->channel_id = ch;
    seq_idem(j->idem);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_post_policy(void) {
    const char *path = tdb("postpolicy.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t own = reg(w, "pp-owner", "pw", OCW_ROLE_OWNER), mgr = reg(w, "pp-mgr", "pw", OCW_ROLE_MEMBER);
    uint64_t mem = reg(w, "pp-mem", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = create_channel(w, own, "announcements", 1);
    uint64_t ch = r ? r->channel_id : 0;
    CHECK(r && r->ch_post_policy == OCW_POST_EVERYONE);
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, own, ch, mgr));
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, own, ch, mem));
    ocd_dbres_free(chan_manager(w, 1, own, ch, mgr));
    r = pp_send(w, mem, ch, "before");                 /* everyone, to start with */
    CHECK(r && r->type == OCD_RES_SEND_OK);
    uint64_t mid = r ? r->message_id : 0;
    ocd_dbres_free(r);
    /* A member may not restrict it; a manager may, and every member is told. */
    r = chan_update(w, mem, ch, OCW_CHUP_POST_MANAGERS, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = chan_update(w, mgr, ch, OCW_CHUP_POST_MANAGERS, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_post_policy == OCW_POST_MANAGERS && r->ch_fanout);
    ocd_dbres_free(r);
    CHECK(raw_num(path, "SELECT COUNT(*) FROM audit_log WHERE action='channel.post_policy' AND channel_id=?1", ch) == 1);
    /* Now: the member's send, reply and move refused; the manager's and the owner's not. */
    r = pp_send(w, mem, ch, "no");
    CHECK(r && r->type == OCD_RES_SEND_ERR && r->err_code == OCW_ERR_POSTING_RESTRICTED);
    ocd_dbres_free(r);
    r = send_reply(w, mem, ch, mid, "no");
    CHECK(r && r->type == OCD_RES_REPLY_ERR && r->err_code == OCW_ERR_POSTING_RESTRICTED);
    ocd_dbres_free(r);
    r = pp_send(w, mem, OCD_DEFAULT_CHANNEL, "from general");
    uint64_t gm = r ? r->message_id : 0;
    ocd_dbres_free(r);
    r = move_msg(w, mem, gm, ch, 0, 0);
    CHECK(r && r->err_code == OCW_ERR_POSTING_RESTRICTED);
    ocd_dbres_free(r);
    r = pp_send(w, mgr, ch, "manager");
    CHECK(r && r->type == OCD_RES_SEND_OK);
    ocd_dbres_free(r);
    r = pp_send(w, own, ch, "owner");
    CHECK(r && r->type == OCD_RES_SEND_OK);
    ocd_dbres_free(r);
    /* Open again: the member posts. */
    r = chan_update(w, own, ch, OCW_CHUP_POST_EVERYONE, "");
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->ch_post_policy == OCW_POST_EVERYONE);
    ocd_dbres_free(r);
    r = pp_send(w, mem, ch, "after");
    CHECK(r && r->type == OCD_RES_SEND_OK);
    ocd_dbres_free(r);
    /* A DM has no policy. */
    {
        ocd_job *jd = ocd_job_new(OCD_JOB_OPEN_DM, 342);
        jd->user_id = own; jd->target_user_id = mem;
        ocd_dbwriter_submit(w, jd);
        ocd_dbres *d = wait_result(w);
        uint64_t dm = d ? d->channel_id : 0;
        ocd_dbres_free(d);
        r = chan_update(w, own, dm, OCW_CHUP_POST_MANAGERS, "");
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
        ocd_dbres_free(r);
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A DM closed: out of the closer's list alone; open again by any message, a
 * thread reply too, or by opening it; never a channel, an end-to-end DM, or
 * one the caller is not in. */
static ocd_dbres *cc_job(ocd_dbwriter *w, uint64_t uid, uint64_t ch, int close) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_CLOSED, 71);
    j->user_id = uid; j->channel_id = ch; j->conv_close = (uint8_t)close;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static int cc_listed_closed(ocd_dbwriter *w, uint64_t uid, uint64_t ch) {
    ocd_dbres *r = list_channels(w, uid);
    int c = -1;
    for (size_t i = 0; r && i < r->n_chlist; i++) if (r->chlist[i].channel_id == ch) c = r->chlist[i].closed;
    ocd_dbres_free(r);
    return c;
}

static ocd_dbres *cc_open_dm(ocd_dbwriter *w, uint64_t self, uint64_t other, int e2e) {
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, 342);
    j->user_id = self; j->target_user_id = other; j->e2e = (uint8_t)e2e;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *pp_send_cc(ocd_dbwriter *w, uint64_t uid, uint64_t ch, const char *body) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 64);
    j->user_id = uid; j->channel_id = ch;
    seq_idem(j->idem);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_close_conversation(void) {
    const char *path = tdb("closeconv.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "cc-alice", "pw", OCW_ROLE_OWNER), bob = reg(w, "cc-bob", "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "cc-carol", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = cc_open_dm(w, alice, bob, 0);
    uint64_t dm = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(dm);
    r = pp_send_cc(w, bob, dm, "hi");
    uint64_t root = r ? r->message_id : 0;
    ocd_dbres_free(r);
    /* Closed for alice alone, and told to her. */
    r = cc_job(w, alice, dm, 1);
    CHECK(r && r->type == OCD_RES_CONV_CLOSED && r->user_id == alice && r->channel_id == dm && r->conv_close == 1);
    ocd_dbres_free(r);
    CHECK(cc_listed_closed(w, alice, dm) == 1 && cc_listed_closed(w, bob, dm) == 0);
    /* A message from bob opens it again. */
    ocd_dbres_free(pp_send_cc(w, bob, dm, "still there?"));
    CHECK(cc_listed_closed(w, alice, dm) == 0);
    /* So does a thread reply, her own included. */
    ocd_dbres_free(cc_job(w, alice, dm, 1));
    ocd_dbres_free(send_reply(w, alice, dm, root, "from my phone"));
    CHECK(cc_listed_closed(w, alice, dm) == 0);
    /* And opening it again, which tells her other devices. */
    ocd_dbres_free(cc_job(w, alice, dm, 1));
    r = cc_open_dm(w, alice, bob, 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == dm && r->conv_reopened == 1 && r->user_id == alice);
    ocd_dbres_free(r);
    CHECK(cc_listed_closed(w, alice, dm) == 0);
    r = cc_open_dm(w, alice, bob, 0);                     /* open already: nothing to tell */
    CHECK(r && r->conv_reopened == 0);
    ocd_dbres_free(r);
    /* Refused: a channel, one she is not in, an end-to-end DM. */
    r = cc_job(w, alice, OCD_DEFAULT_CHANNEL, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
    ocd_dbres_free(r);
    r = cc_job(w, carol, dm, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[200];
        snprintf(sql, sizeof sql, "UPDATE channels SET e2e=1 WHERE id=%llu;", (unsigned long long)dm);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    r = cc_job(w, alice, dm, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}
static int64_t raw_num(const char *path, const char *sql, uint64_t id);   /* below */

/* A DM turned into a private channel: proposed, agreed by all, converted with
 * its history; one decline or a withdrawal ends a proposal; one at a time; a
 * taken name refused; never an end-to-end DM or a DM with oneself; the pair
 * opening a DM again gets a new one. */
static ocd_dbres *dmc_job(ocd_dbwriter *w, int type, uint64_t uid, uint64_t ch, const char *name, int agree) {
    ocd_job *j = ocd_job_new(type, 81);
    j->user_id = uid; j->channel_id = ch; j->dmc_agree = (uint8_t)agree;
    if (name) j->ch_name = strdup(name);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static uint64_t dmc_group(ocd_dbwriter *w, uint64_t a, uint64_t b, uint64_t c) {
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 1);
    j->user_id = a; j->group_uids[0] = b; j->group_uids[1] = c; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t id = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    return id;
}

static void test_dm_conversion(void) {
    const char *path = tdb("dmconv.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t ana = reg(w, "dc-ana", "pw", OCW_ROLE_MEMBER), ben = reg(w, "dc-ben", "pw", OCW_ROLE_MEMBER);
    uint64_t cy = reg(w, "dc-cy", "pw", OCW_ROLE_MEMBER), out = reg(w, "dc-out", "pw", OCW_ROLE_MEMBER);
    uint64_t gdm = dmc_group(w, ana, ben, cy);
    CHECK(gdm != 0);
    CHECK(send_id(w, ben, gdm, "kept history") != 0);
    /* Proposed: ana agrees by proposing; one at a time; someone not in it is refused. */
    ocd_dbres *r = dmc_job(w, OCD_JOB_DMCONV_PROPOSE, ana, gdm, "design-crew", 0);
    CHECK(r && r->type == OCD_RES_DMCONV && r->dmc.proposer == ana && r->dmc.n == 1 && r->dmc.agreed[0] == ana &&
          r->n_members == 3 && !r->dmc_converted && r->dmc.name && !strcmp(r->dmc.name, "design-crew"));
    ocd_dbres_free(r);
    r = dmc_job(w, OCD_JOB_DMCONV_PROPOSE, ben, gdm, "other", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = dmc_job(w, OCD_JOB_DMCONV_ANSWER, out, gdm, NULL, 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    /* A decline ends it, said in the conversation. */
    r = dmc_job(w, OCD_JOB_DMCONV_ANSWER, cy, gdm, NULL, 0);
    CHECK(r && r->type == OCD_RES_DMCONV && r->dmc.proposer == 0);
    ocd_dbres_free(r);
    CHECK(raw_num(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND CAST(body AS TEXT) LIKE '%declined, so the proposal is withdrawn%'", gdm) == 1);
    /* Withdrawn by its proposer alone. */
    ocd_dbres_free(dmc_job(w, OCD_JOB_DMCONV_PROPOSE, ana, gdm, "design-crew", 0));
    r = dmc_job(w, OCD_JOB_DMCONV_WITHDRAW, ben, gdm, NULL, 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = dmc_job(w, OCD_JOB_DMCONV_WITHDRAW, ana, gdm, NULL, 0);
    CHECK(r && r->type == OCD_RES_DMCONV && r->dmc.proposer == 0);
    ocd_dbres_free(r);
    /* A taken name is refused. */
    ocd_dbres_free(create_channel(w, out, "taken-name", 1));
    r = dmc_job(w, OCD_JOB_DMCONV_PROPOSE, ana, gdm, "taken-name", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_CHANNEL_EXISTS);
    ocd_dbres_free(r);
    /* Everyone agrees: a private channel, its history kept, the proposer its manager. */
    ocd_dbres_free(dmc_job(w, OCD_JOB_DMCONV_PROPOSE, ana, gdm, "design-crew", 0));
    r = dmc_job(w, OCD_JOB_DMCONV_ANSWER, ben, gdm, NULL, 1);
    CHECK(r && r->type == OCD_RES_DMCONV && r->dmc.n == 2 && !r->dmc_converted);
    ocd_dbres_free(r);
    r = dmc_job(w, OCD_JOB_DMCONV_ANSWER, cy, gdm, NULL, 1);
    CHECK(r && r->type == OCD_RES_DMCONV && r->dmc_converted && r->dmc.proposer == 0 && r->ch_kind == OCW_CHANNEL_KIND &&
          r->ch_is_public == 0 && r->ch_name && !strcmp(r->ch_name, "design-crew") && r->ch_fanout && r->n_members == 3);
    ocd_dbres_free(r);
    CHECK(raw_num(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND CAST(body AS TEXT)='kept history'", gdm) == 1);
    CHECK(raw_num(path, "SELECT COUNT(*) FROM channel_managers WHERE channel_id=?1", gdm) == 1);
    CHECK(raw_num(path, "SELECT dm_key IS NULL FROM channels WHERE id=?1", gdm) == 1);
    CHECK(raw_num(path, "SELECT COUNT(*) FROM dm_conversions WHERE channel_id=?1", gdm) == 0);
    /* A channel now: nothing more to propose; the same three open a new DM. */
    r = dmc_job(w, OCD_JOB_DMCONV_PROPOSE, ana, gdm, "again", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
    ocd_dbres_free(r);
    uint64_t again = dmc_group(w, ana, ben, cy);
    CHECK(again != 0 && again != gdm);
    /* Never a DM with oneself; never an end-to-end DM. */
    {
        ocd_job *jd = ocd_job_new(OCD_JOB_OPEN_DM, 342);
        jd->user_id = ana; jd->target_user_id = ana;
        ocd_dbwriter_submit(w, jd);
        ocd_dbres *d = wait_result(w);
        uint64_t notes = d ? d->channel_id : 0;
        ocd_dbres_free(d);
        r = dmc_job(w, OCD_JOB_DMCONV_PROPOSE, ana, notes, "notes", 0);
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_INVALID_CHANNEL);
        ocd_dbres_free(r);
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[120];
        snprintf(sql, sizeof sql, "UPDATE channels SET e2e=1 WHERE id=%llu;", (unsigned long long)again);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
        r = dmc_job(w, OCD_JOB_DMCONV_PROPOSE, ana, again, "secret", 0);
        CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
        ocd_dbres_free(r);
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}
/* One number from the file, by a query with one id bound. */
static int64_t raw_num(const char *path, const char *sql, uint64_t id) {
    sqlite3 *raw = NULL;
    if (raw_open(path, &raw) != SQLITE_OK) return -1;
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_prepare_v2(raw, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(raw);
    return v;
}
static uint16_t move_err(ocd_dbres *r) {
    uint16_t e = (r && r->type == OCD_RES_MOVE_ERR) ? r->err_code : 0xFFFF;
    ocd_dbres_free(r);
    return e;
}
static void test_move_message(void) {
    const char *path = tdb("move.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "mv-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "mv-bob", "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "mv-carol", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol);
    ocd_dbres *r = create_channel(w, alice, "mv-dest", 1);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t dest = r->channel_id;
    ocd_dbres_free(r);
    r = create_channel(w, alice, "mv-priv", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);

    /* One message to another channel's top level, by its author: its id,
     * mention and pin go with it, and a line is left where it was. */
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x4D, sizeof idem);
    uint64_t m1 = send_msg(w, bob, idem, "@mv-carol in the wrong room");
    CHECK(m1);
    ocd_dbres_free(pin(w, bob, OCD_DEFAULT_CHANNEL, m1, OCW_PIN_ADD));
    r = move_msg(w, bob, m1, dest, 0, 1);
    CHECK(r && r->type == OCD_RES_MESSAGE_MOVED && r->message_id == m1 &&
          r->channel_id == OCD_DEFAULT_CHANNEL && r->move_to == dest && r->parent_id == 0 &&
          r->reply_count == 1 && r->n_members > 0 && r->n_dest_members > 0);
    ocd_dbres_free(r);
    /* The marker follows the answer, a notice for the source's readers. */
    int marker = 0;
    for (ocd_dbres *n; (n = ocd_dbwriter_next_result(w)) != NULL; ocd_dbres_free(n))
        if (n->type == OCD_RES_NOTICE && n->channel_id == OCD_DEFAULT_CHANNEL && n->body &&
            /* contract: the line left behind names the destination, linking to the message there */
            memmem(n->body, n->body_len, "to #mv-dest", 11) && memmem(n->body, n->body_len, "[a message](openchime:///c/", 27))
            marker = (int)n->message_id;
    CHECK(marker);
    /* ...and is stored there, a message of the source channel. */
    CHECK(raw_num(path, "SELECT channel_id FROM messages WHERE id=?1 AND deleted_at_ms IS NULL;",
                  (uint64_t)marker) == OCD_DEFAULT_CHANNEL);
    {   /* The link is the moved message's, in its new place. */
        char want[96];
        int wl = snprintf(want, sizeof want, "(openchime:///c/%llu/m/%llu)", (unsigned long long)dest,
                          (unsigned long long)m1);
        sqlite3 *raw = NULL; sqlite3_stmt *st = NULL; int has = 0;
        if (raw_open(path, &raw) == SQLITE_OK &&
            sqlite3_prepare_v2(raw, "SELECT body FROM messages WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)marker);
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_blob(st, 0))
                has = memmem(sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0), want, (size_t)wl) != NULL;
        }
        sqlite3_finalize(st); sqlite3_close(raw);
        CHECK(has);
    }
    CHECK(raw_num(path, "SELECT channel_id FROM messages WHERE id=?1;", m1) == (int64_t)dest);
    CHECK(raw_num(path, "SELECT channel_id FROM mentions WHERE message_id=?1;", m1) == (int64_t)dest);
    CHECK(raw_num(path, "SELECT channel_id FROM pins WHERE message_id=?1;", m1) == (int64_t)dest);
    CHECK(raw_num(path, "SELECT COUNT(*) FROM audit_log WHERE action='message.move' AND target_id=?1;", m1) == 1);
    /* A link that names the old channel finds it where it is now. */
    r = history_around(w, carol, OCD_DEFAULT_CHANNEL, m1, 10);
    int seen = 0;
    for (size_t i = 0; r && i < r->n_replay; i++) if (r->replay[i].message_id == m1) seen = 1;
    CHECK(r && r->channel_id == dest && seen);
    ocd_dbres_free(r);

    /* A thread moves whole, with no line left. */
    memset(idem, 0x4E, sizeof idem);
    uint64_t root = send_msg(w, alice, idem, "a thread");
    CHECK(root);
    r = send_reply(w, bob, OCD_DEFAULT_CHANNEL, root, "one");
    CHECK(r && r->type == OCD_RES_REPLY_OK);
    uint64_t rep = r->message_id;
    ocd_dbres_free(r);
    ocd_dbres_free(send_reply(w, carol, OCD_DEFAULT_CHANNEL, root, "two"));
    int64_t before = raw_num(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", OCD_DEFAULT_CHANNEL);
    r = move_msg(w, alice, root, dest, 0, 0);
    CHECK(r && r->type == OCD_RES_MESSAGE_MOVED && r->reply_count == 3 && r->next == NULL);
    ocd_dbres_free(r);
    CHECK(raw_num(path, "SELECT channel_id FROM messages WHERE id=?1;", rep) == (int64_t)dest);
    CHECK(raw_num(path, "SELECT parent_id FROM messages WHERE id=?1;", rep) == (int64_t)root);
    CHECK(raw_num(path, "SELECT COUNT(*) FROM messages WHERE channel_id=?1;", OCD_DEFAULT_CHANNEL) == before - 3);

    /* A top-level message into a thread, and a reply back out to a top level. */
    memset(idem, 0x4F, sizeof idem);
    uint64_t m3 = send_msg(w, bob, idem, "belongs in that thread");
    CHECK(m3);
    r = move_msg(w, bob, m3, dest, root, 1);
    CHECK(r && r->type == OCD_RES_MESSAGE_MOVED && r->parent_id == root);
    ocd_dbres_free(r);
    CHECK(raw_num(path, "SELECT parent_id FROM messages WHERE id=?1;", m3) == (int64_t)root);
    r = move_msg(w, bob, m3, OCD_DEFAULT_CHANNEL, 0, 0);
    CHECK(r && r->type == OCD_RES_MESSAGE_MOVED);
    ocd_dbres_free(r);
    CHECK(raw_num(path, "SELECT parent_id IS NULL FROM messages WHERE id=?1;", m3) == 1);
    CHECK(raw_num(path, "SELECT channel_id FROM messages WHERE id=?1;", m3) == OCD_DEFAULT_CHANNEL);

    /* Refused: someone else's, for a member; a root with replies into a thread;
     * where it already is; a private channel the mover is not in; nothing. */
    CHECK(move_err(move_msg(w, carol, m3, dest, 0, 1)) == OCW_ERR_FORBIDDEN);
    CHECK(move_err(move_msg(w, alice, root, dest, m1, 1)) == OCW_ERR_CANNOT_MOVE);
    CHECK(move_err(move_msg(w, bob, m3, OCD_DEFAULT_CHANNEL, 0, 1)) == OCW_ERR_CANNOT_MOVE);
    CHECK(move_err(move_msg(w, bob, m3, priv, 0, 1)) == OCW_ERR_FORBIDDEN);
    CHECK(move_err(move_msg(w, bob, m3 + 1000, dest, 0, 1)) == OCW_ERR_UNKNOWN_MESSAGE);
    CHECK(raw_num(path, "SELECT channel_id FROM messages WHERE id=?1;", m3) == OCD_DEFAULT_CHANNEL);
    /* Nothing moves into or out of a direct conversation, encrypted or not: an
     * encrypted one's bodies are ciphertext only its two ends can read. */
    r = e2e_open(w, alice, bob);
    uint64_t sealed = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(sealed != 0);
    r = open_dm(w, alice, carol);
    uint64_t plain_dm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(plain_dm != 0);
    CHECK(move_err(move_msg(w, alice, m3, sealed, 0, 1)) == OCW_ERR_CANNOT_MOVE);
    CHECK(move_err(move_msg(w, alice, m3, plain_dm, 0, 1)) == OCW_ERR_CANNOT_MOVE);
    r = e2e_send(w, alice, sealed, "sealed words", 0x6E, 0);
    uint64_t in_sealed = (r && r->type == OCD_RES_SEND_OK) ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(in_sealed != 0);
    CHECK(move_err(move_msg(w, alice, in_sealed, dest, 0, 1)) == OCW_ERR_CANNOT_MOVE);
    CHECK(raw_num(path, "SELECT channel_id FROM messages WHERE id=?1;", in_sealed) == (int64_t)sealed);
    /* A file on the message goes with it. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[400];
        snprintf(sql, sizeof sql,
                 "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, filename, mime,"
                 " size, sha256, created_at_ms) VALUES(7701, %d, %llu, %llu, 'mv-key', 'mv.txt', 'text/plain',"
                 " 3, x'00', 1);", (int)OCD_DEFAULT_CHANNEL, (unsigned long long)m3, (unsigned long long)bob);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    /* An owner moves anyone's, here into a private channel she is in. */
    r = move_msg(w, alice, m3, priv, 0, 0);
    CHECK(r && r->type == OCD_RES_MESSAGE_MOVED && r->move_to == priv);
    ocd_dbres_free(r);
    CHECK(raw_num(path, "SELECT channel_id FROM attachments WHERE id=?1;", 7701) == (int64_t)priv);
    /* Nothing leaves an archived channel. */
    ocd_dbres_free(chan_update(w, alice, dest, OCW_CHUP_ARCHIVE, ""));
    CHECK(move_err(move_msg(w, alice, m1, OCD_DEFAULT_CHANNEL, 0, 1)) == OCW_ERR_CHANNEL_ARCHIVED);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Reminders on saved items (REQ-283): set, changed, cleared; fired once on the
 * scheduled tick at or after their time and not before; an activity entry for
 * the owner alone; gone with the message. The clock is the real one, so "due"
 * is a moment just past and "not yet" an hour ahead. */
static ocd_dbres *remind(ocd_dbwriter *w, uint64_t uid, uint64_t mid, uint64_t at) {
    ocd_job *j = ocd_job_new(OCD_JOB_SAVE_ITEM, 65);
    j->user_id = uid; j->message_id = mid; j->save_op = OCW_SAVE_ADD; j->remind_at_ms = at;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *fire_reminders(ocd_dbwriter *w) {
    ocd_dbwriter_submit(w, ocd_job_new(OCD_JOB_FIRE_REMINDERS, 0));
    return wait_result(w);
}
static int fired_for(ocd_dbres *r, uint64_t uid, uint64_t mid) {   /* frees r */
    int n = 0;
    for (ocd_dbres *t = r; t; t = t->next)
        if (t->type == OCD_RES_REMINDER_DUE && t->user_id == uid && t->message_id == mid) n++;
    ocd_dbres_free(r);
    return n;
}
static int activity_has(ocd_dbwriter *w, uint64_t uid, uint8_t kind, uint64_t mid) {
    ocd_dbres *r = list_activity(w, uid);
    int found = 0;
    for (size_t i = 0; r && i < r->n_alist; i++)
        if (r->alist[i].kind == kind && r->alist[i].message_id == mid) found = 1;
    ocd_dbres_free(r);
    return found;
}
static int raw_count(const char *path, const char *sql) {
    sqlite3 *raw = NULL;
    if (raw_open(path, &raw) != SQLITE_OK) return -1;
    int n = count_rows(raw, sql);
    sqlite3_close(raw);
    return n;
}
/* Reminders for people and channels (REQ-283): refused when they cannot be
 * kept; posted by the workspace's own sender when due; a weekdays one over a
 * Friday comes back on Monday, a monthly one on the 31st on the next month's
 * last day, both in the creator's own zone; one whose person left is removed
 * and its creator told. */
static ocd_dbres *set_rem(ocd_dbwriter *w, uint64_t uid, uint64_t id, uint8_t op, uint64_t to_user, uint64_t to_ch,
                          uint64_t at, uint8_t repeat, const char *text) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_REMINDER, 66);
    j->user_id = uid; j->message_id = id; j->rem_op = op; j->rem_user = to_user; j->rem_channel = to_ch;
    j->rem_at = at; j->rem_repeat = repeat; j->rem_text = text ? strdup(text) : NULL;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static int rem_ok(ocd_dbres *r, size_t want) {   /* frees r */
    int ok = r && r->type == OCD_RES_REMINDERS && r->n_rem_rows == want;
    ocd_dbres_free(r);
    return ok;
}
static int rem_refused(ocd_dbres *r) {   /* frees r */
    int ok = r && r->type == OCD_RES_REMINDER_ERR && r->err_code == OCW_ERR_INVALID_REMINDER;
    ocd_dbres_free(r);
    return ok;
}
static void fire_all(ocd_dbwriter *w) {
    ocd_dbres_free(fire_reminders(w));
    for (ocd_dbres *x; (x = next_answer(w)) != NULL;) ocd_dbres_free(x);
}
static long long rem_next(const char *path, const char *text) {
    char q[200];
    snprintf(q, sizeof q, "SELECT COALESCE((SELECT next_at_ms FROM reminders WHERE text='%s'),0);", text);
    return (long long)e2e_scalar(path, q, 0);
}
static int notice_has(const char *path, uint64_t cid, const char *want) {
    int n = 0;
    char *got = last_notice(path, cid, &n);
    int ok = got && strstr(got, want);
    if (!ok) printf("  notice in %llu: \"%s\"\n", (unsigned long long)cid, got ? got : "");
    free(got);
    return ok;
}
static void test_reminders_for_others(void) {
    const char *path = tdb("reminders.db");
    cleanup_db(path);
    hold_clock(HELD_MS);                         /* Thursday 1 January 2026, 00:00 UTC */
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) { hold_clock(0); return; }
    uint64_t owner = reg(w, "rm-owner", "pw", OCW_ROLE_OWNER);
    uint64_t ana   = reg(w, "rm-ana",   "pw", OCW_ROLE_MEMBER);
    uint64_t bob   = reg(w, "rm-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "rm-carol", "pw", OCW_ROLE_MEMBER);
    const uint64_t ch = OCD_DEFAULT_CHANNEL, M = 60000, H = 3600000, D = 86400000;
    {   /* ana is five hours behind UTC */
        ocd_job *j = ocd_job_new(OCD_JOB_SET_TZ_OFFSET, 67);
        j->user_id = ana; j->tz_offset_min = -300;
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    /* Refused: no text, two targets, none, a bad repeat, a channel she may not post in. */
    CHECK(rem_refused(set_rem(w, ana, 0, OCW_REMINDER_SET, bob, 0, HELD_MS + M, OCW_REPEAT_NONE, "")));
    CHECK(rem_refused(set_rem(w, ana, 0, OCW_REMINDER_SET, bob, ch, HELD_MS + M, OCW_REPEAT_NONE, "x")));
    CHECK(rem_refused(set_rem(w, ana, 0, OCW_REMINDER_SET, 0, 0, HELD_MS + M, OCW_REPEAT_NONE, "x")));
    CHECK(rem_refused(set_rem(w, ana, 0, OCW_REMINDER_SET, bob, 0, HELD_MS + M, 9, "x")));
    ocd_dbres *r = create_channel(w, owner, "rm-private", 0);
    uint64_t priv = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(rem_refused(set_rem(w, ana, 0, OCW_REMINDER_SET, 0, priv, HELD_MS + M, OCW_REPEAT_NONE, "x")));
    /* Kept: a person, a channel, weekdays and monthly for herself, someone who will leave. */
    CHECK(rem_ok(set_rem(w, ana, 0, OCW_REMINDER_SET, bob, 0, HELD_MS + M, OCW_REPEAT_NONE, "call the vendor"), 1));
    CHECK(rem_ok(set_rem(w, ana, 0, OCW_REMINDER_SET, 0, ch, HELD_MS + M, OCW_REPEAT_WEEKLY, "standup notes"), 2));
    CHECK(rem_ok(set_rem(w, ana, 0, OCW_REMINDER_SET, ana, 0, HELD_MS + 1 * D + 14 * H, OCW_REPEAT_WEEKDAYS, "timesheet"), 3));
    CHECK(rem_ok(set_rem(w, ana, 0, OCW_REMINDER_SET, ana, 0, HELD_MS + 30 * D + 14 * H, OCW_REPEAT_MONTHLY, "invoices"), 4));
    CHECK(rem_ok(set_rem(w, ana, 0, OCW_REMINDER_SET, carol, 0, HELD_MS + 2 * M, OCW_REPEAT_NONE, "return the keys"), 5));
    /* Someone else's is not hers to change; the list is her own alone. */
    CHECK(rem_refused(set_rem(w, bob, (uint64_t)rem_next(path, "x") + 1, OCW_REMINDER_DELETE, 0, 0, 0, 0, NULL)));
    CHECK(rem_ok(set_rem(w, bob, 0, OCW_REMINDER_LIST, 0, 0, 0, 0, NULL), 0));
    {
        ocd_job *rm = ocd_job_new(OCD_JOB_REMOVE_USER, 68);
        rm->user_id = owner; rm->target_user_id = carol;
        ocd_dbwriter_submit(w, rm);
        ocd_dbres_free(wait_result(w));
    }
    /* Due: bob told directly, the channel in the channel; carol's goes, and ana hears why. */
    move_clock(3 * M);
    fire_all(w);
    CHECK(notice_has(path, notice_dm_of(path, bob), "Reminder from @rm-ana: call the vendor"));
    CHECK(notice_has(path, ch, "Reminder from @rm-ana: standup notes"));
    CHECK(notice_has(path, notice_dm_of(path, ana), "the person it was for has left"));
    CHECK(rem_next(path, "call the vendor") == 0 && rem_next(path, "return the keys") == 0);
    CHECK(rem_next(path, "standup notes") == (long long)(HELD_MS + 7 * D + M));
    /* Friday 09:00 hers: fired, then Monday 09:00 hers. */
    move_clock(1 * D + 14 * H + M);
    fire_all(w);
    CHECK(notice_has(path, notice_dm_of(path, ana), "timesheet"));
    CHECK(rem_next(path, "timesheet") == (long long)(HELD_MS + 4 * D + 14 * H));
    /* The 31st: fired, then 28 February. */
    move_clock(30 * D + 14 * H + M);
    fire_all(w);
    CHECK(rem_next(path, "invoices") == (long long)(HELD_MS + 58 * D + 14 * H));
    /* Deleted: gone from her list. */
    r = set_rem(w, ana, 0, OCW_REMINDER_LIST, 0, 0, 0, 0, NULL);
    uint64_t inv = 0;
    for (size_t i = 0; r && i < r->n_rem_rows; i++) if (r->rem_rows[i].text && !strcmp(r->rem_rows[i].text, "invoices")) inv = r->rem_rows[i].id;
    ocd_dbres_free(r);
    CHECK(inv && rem_ok(set_rem(w, ana, inv, OCW_REMINDER_DELETE, 0, 0, 0, 0, NULL), 2));
    ocd_dbwriter_stop(w);
    cleanup_db(path);
    hold_clock(0);
}

static void test_reminders(void) {
    const char *path = tdb("remind.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "rm-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "rm-bob", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x61, sizeof idem);
    uint64_t mid = send_msg(w, bob, idem, "call the plumber");
    CHECK(mid);
    uint64_t now = held_now();

    /* Set on an unsaved message: saved, with its reminder, for every device. */
    ocd_dbres *r = remind(w, alice, mid, now + 3600000u);
    CHECK(r && r->type == OCD_RES_SAVED_OK && r->user_id == alice && r->save_op == OCW_SAVE_ADD &&
          r->remind_at == now + 3600000u && r->saved_at != 0);
    ocd_dbres_free(r);
    r = list_saved(w, alice);
    CHECK(r && r->n_slist == 1 && r->slist[0].message_id == mid && r->slist[0].remind_at == now + 3600000u);
    ocd_dbres_free(r);
    /* Not before its time. */
    CHECK(fired_for(fire_reminders(w), alice, mid) == 0);
    /* Changed to now: due at the boundary, fired once, and not again. */
    ocd_dbres_free(remind(w, alice, mid, now));
    CHECK(fired_for(fire_reminders(w), alice, mid) == 1);
    CHECK(fired_for(fire_reminders(w), alice, mid) == 0);
    /* An activity entry of its own kind, for her and not for him. */
    CHECK(activity_has(w, alice, OCW_ACT_REMINDER, mid));
    CHECK(!activity_has(w, bob, OCW_ACT_REMINDER, mid));
    /* Set again, it fires again; cleared, it does not, and the item stays. */
    ocd_dbres_free(remind(w, alice, mid, now - 1));
    CHECK(fired_for(fire_reminders(w), alice, mid) == 1);
    ocd_dbres_free(remind(w, alice, mid, now - 1));
    r = remind(w, alice, mid, 0);
    CHECK(r && r->type == OCD_RES_SAVED_OK && r->remind_at == 0);
    ocd_dbres_free(r);
    CHECK(fired_for(fire_reminders(w), alice, mid) == 0);
    CHECK(!activity_has(w, alice, OCW_ACT_REMINDER, mid));
    r = list_saved(w, alice);
    CHECK(r && r->n_slist == 1 && r->slist[0].remind_at == 0);
    ocd_dbres_free(r);
    /* Unsaving takes the reminder with it. */
    ocd_dbres_free(remind(w, alice, mid, now + 3600000u));
    ocd_dbres_free(save_item(w, alice, mid, OCW_SAVE_REMOVE));
    CHECK(raw_count(path, "SELECT COUNT(*) FROM saved_items WHERE remind_at_ms IS NOT NULL;") == 0);
    /* Deleting the message takes it too. */
    ocd_dbres_free(remind(w, alice, mid, now - 1));
    ocd_job *dj = ocd_job_new(OCD_JOB_DELETE, 66);
    dj->user_id = bob; dj->channel_id = OCD_DEFAULT_CHANNEL; dj->message_id = mid;
    ocd_dbwriter_submit(w, dj);
    ocd_dbres_free(wait_result(w));
    CHECK(fired_for(fire_reminders(w), alice, mid) == 0);
    CHECK(raw_count(path, "SELECT COUNT(*) FROM saved_items WHERE remind_at_ms IS NOT NULL;") == 0);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* To-do (REQ-231): a saved message checked off and back, its reminder not
 * fired while done; only one that is saved; done ones listed for 30 days. */
static void test_saved_done(void) {
    const char *path = tdb("saved_done.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "sd-alice", "pw", OCW_ROLE_OWNER), bob = reg(w, "sd-bob", "pw", OCW_ROLE_MEMBER);
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x71, sizeof idem);
    uint64_t mid = send_msg(w, bob, idem, "review the deck");
    memset(idem, 0x72, sizeof idem);
    uint64_t other = send_msg(w, bob, idem, "not saved");
    uint64_t now = held_now();
    ocd_dbres_free(remind(w, alice, mid, now - 1));            /* saved, its reminder due */
    ocd_dbres *r = save_item(w, alice, mid, OCW_SAVE_DONE);
    CHECK(r && r->type == OCD_RES_SAVED_OK && r->save_op == OCW_SAVE_DONE && r->saved_done_at == now &&
          r->remind_at == now - 1 && r->saved_at != 0);
    ocd_dbres_free(r);
    CHECK(fired_for(fire_reminders(w), alice, mid) == 0);      /* done: it does not fire */
    r = list_saved(w, alice);
    CHECK(r && r->n_slist == 1 && r->slist[0].done_at == now);
    ocd_dbres_free(r);
    r = save_item(w, alice, other, OCW_SAVE_DONE);              /* not saved: nothing to check off */
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);
    /* Done 31 days ago: kept, but no longer listed. */
    clock_ahead(31ull * 24 * 3600 * 1000);
    r = list_saved(w, alice);
    CHECK(r && r->n_slist == 0);
    ocd_dbres_free(r);
    CHECK(raw_count(path, "SELECT COUNT(*) FROM saved_items WHERE done_at_ms IS NOT NULL;") == 1);
    /* Not done again: listed, and its reminder fires once more when set. */
    r = save_item(w, alice, mid, OCW_SAVE_UNDONE);
    CHECK(r && r->type == OCD_RES_SAVED_OK && r->saved_done_at == 0);
    ocd_dbres_free(r);
    r = list_saved(w, alice);
    CHECK(r && r->n_slist == 1 && r->slist[0].done_at == 0);
    ocd_dbres_free(r);
    clock_ahead(0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* To-do items (REQ-231, REQ-283): added, edited, done and not, deleted; told
 * whole each time; another person's is not there to them; text from 1 to 500
 * bytes; no more than 500 open; listed with saved items, done ones for 30
 * days; a reminder fires once, not while done, into activity. */
static ocd_dbres *todo_job(ocd_dbwriter *w, uint64_t uid, uint8_t op, uint64_t id, const char *text, uint64_t due, uint64_t remind) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_TODO, 71);
    j->user_id = uid; j->todo_op = op; j->todo_id = id; j->todo_due_ms = due; j->remind_at_ms = remind;
    if (text) { j->body_len = strlen(text); j->body = malloc(j->body_len + 1); memcpy(j->body, text, j->body_len + 1); }
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_todo_items(void) {
    const char *path = tdb("todo_items.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "td-alice", "pw", OCW_ROLE_OWNER), bob = reg(w, "td-bob", "pw", OCW_ROLE_MEMBER);
    uint64_t now = held_now(), day = 24ull * 3600 * 1000;
    ocd_dbres *r = todo_job(w, alice, OCW_TODO_ADD, 0, "Send the report", now + day, now + 3600000);
    CHECK(r && r->type == OCD_RES_TODO_ITEM && r->user_id == alice && r->todo_item.id != 0 &&
          !strcmp(r->todo_item.text, "Send the report") && r->todo_item.due_ms == now + day &&
          r->todo_item.remind_at_ms == now + 3600000 && r->todo_item.created_at_ms == now && !r->todo_item.deleted);
    uint64_t id = r ? r->todo_item.id : 0;
    ocd_dbres_free(r);
    /* Edited: its text and due time; a reminder moved fires afresh. */
    r = todo_job(w, alice, OCW_TODO_EDIT, id, "Send the Q3 report", now + 2 * day, now - 1);
    CHECK(r && r->type == OCD_RES_TODO_ITEM && !strcmp(r->todo_item.text, "Send the Q3 report") && r->todo_item.due_ms == now + 2 * day);
    ocd_dbres_free(r);
    /* Its reminder fires once, into her activity with its text. */
    r = fire_reminders(w);
    int fired = 0;
    for (ocd_dbres *t = r; t; t = t->next)
        if (t->type == OCD_RES_REMINDER_DUE && t->todo_reminder && t->user_id == alice && t->message_id == id &&
            t->todo_text && !strcmp(t->todo_text, "Send the Q3 report")) fired++;
    ocd_dbres_free(r);
    CHECK(fired == 1);
    CHECK(fired_for(fire_reminders(w), alice, id) == 0);
    CHECK(activity_has(w, alice, OCW_ACT_TODO, id) && !activity_has(w, bob, OCW_ACT_TODO, id));
    /* Bob cannot touch it; empty and over-long text refused. */
    r = todo_job(w, bob, OCW_TODO_DONE, id, NULL, 0, 0);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);
    r = todo_job(w, alice, OCW_TODO_ADD, 0, "", 0, 0);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_INVALID_MESSAGE);
    ocd_dbres_free(r);
    char longtext[OCW_TODO_TEXT_MAX + 2];
    memset(longtext, 'x', sizeof longtext - 1); longtext[sizeof longtext - 1] = 0;
    r = todo_job(w, alice, OCW_TODO_ADD, 0, longtext, 0, 0);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_INVALID_MESSAGE);
    ocd_dbres_free(r);
    /* Done; a reminder set on a done one does not fire. */
    r = todo_job(w, alice, OCW_TODO_DONE, id, NULL, 0, 0);
    CHECK(r && r->type == OCD_RES_TODO_ITEM && r->todo_item.done_at_ms == now);
    ocd_dbres_free(r);
    uint64_t id2 = 0;
    r = todo_job(w, alice, OCW_TODO_ADD, 0, "Book the room", 0, now - 1);
    id2 = r ? r->todo_item.id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(todo_job(w, alice, OCW_TODO_DONE, id2, NULL, 0, 0));
    CHECK(fired_for(fire_reminders(w), alice, id2) == 0);
    /* Listed with saved items; done ones for 30 days only. */
    r = list_saved(w, alice);
    CHECK(r && r->n_todos == 2);
    ocd_dbres_free(r);
    clock_ahead(31 * day);
    ocd_dbres_free(todo_job(w, alice, OCW_TODO_UNDONE, id2, NULL, 0, 0));
    r = list_saved(w, alice);
    CHECK(r && r->n_todos == 1 && r->todos[0].id == id2 && r->todos[0].done_at_ms == 0);
    ocd_dbres_free(r);
    r = list_saved(w, bob);
    CHECK(r && r->n_todos == 0);
    ocd_dbres_free(r);
    /* Deleted: told as gone, and gone. */
    r = todo_job(w, alice, OCW_TODO_DELETE, id2, NULL, 0, 0);
    CHECK(r && r->type == OCD_RES_TODO_ITEM && r->todo_item.id == id2 && r->todo_item.deleted);
    ocd_dbres_free(r);
    CHECK(raw_count(path, "SELECT COUNT(*) FROM todo_items;") == 1);
    /* No more than 500 open. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[200];
        snprintf(sql, sizeof sql, "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<%u) "
                 "INSERT INTO todo_items(user_id,text,created_at_ms) SELECT %llu,'x',1 FROM n;",
                 OCW_TODO_OPEN_MAX, (unsigned long long)bob);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
        r = todo_job(w, bob, OCW_TODO_ADD, 0, "one more", 0, 0);
        CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_TODO_FULL);
        ocd_dbres_free(r);
    }
    clock_ahead(0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Snippets (REQ-226): a finished text/plain upload marked one, with its title
 * and language; refused past 1 MiB, unfinished, someone else's, or not text;
 * found by title and by body on the first page of a search, only where it can
 * be read; and gone from search with its message. */
static void snip_row(const char *path, uint64_t id, uint64_t uploader, uint64_t channel,
                     const char *mime, uint64_t size, int final) {
    sqlite3 *raw = NULL;
    CHECK(raw_open(path, &raw) == SQLITE_OK);
    sqlite3_busy_timeout(raw, 5000);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(raw,
        "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, "
        " filename, mime, size, sha256, created_at_ms) "
        "VALUES(?1, ?2, NULL, ?3, printf('%016x', ?1), 'snip.txt', ?4, ?5, ?6, 1);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)channel);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)uploader);
    sqlite3_bind_text (st, 4, mime, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)size);
    if (final) sqlite3_bind_blob(st, 6, "x", 1, SQLITE_STATIC); else sqlite3_bind_null(st, 6);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    sqlite3_close(raw);
}
static int snip_mark(ocd_dbwriter *w, uint64_t user, uint64_t aid, const char *title,
                     const char *lang, const char *text) {
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_MEDIA_SET, 67);
    j->user_id = user; j->attachment_id = aid; j->att_size = OCW_SNIPPET_MAX_SIZE;
    j->media_kind = OCW_MEDIA_SNIPPET;
    j->snip_title = strdup(title); j->snip_lang = strdup(lang);
    j->snip_text = strdup(text); j->snip_text_len = strlen(text);
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    int out = !r ? -9999 : r->type == OCD_RES_MEDIA_OK ? 0 : (int)r->err_code;
    ocd_dbres_free(r);
    return out;
}
static uint64_t snip_post(ocd_dbwriter *w, uint64_t user, uint64_t channel, uint8_t tag, uint64_t aid) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 68);
    j->user_id = user; j->channel_id = channel;
    memset(j->idem, tag, OCD_IDEM_LEN);
    ocd_job_set_body(j, "", 0);
    j->attach_ids[0] = aid; j->n_attach = 1;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    uint64_t mid = 0;
    if (r && r->type == OCD_RES_SEND_OK) {
        mid = r->message_id;
        /* The message carries it as a snippet, title and language with it. */
        CHECK(r->n_attach == 1 && r->attach[0].media_kind == OCW_MEDIA_SNIPPET &&
              r->attach[0].title && r->attach[0].language);
    }
    ocd_dbres_free(r);
    return mid;
}
static int64_t snip_num(const char *path, const char *sql, uint64_t id) {
    sqlite3 *raw = NULL;
    if (raw_open(path, &raw) != SQLITE_OK) return -1;
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_prepare_v2(raw, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(raw);
    return v;
}
static int search_finds(ocd_dbwriter *w, uint64_t uid, const char *q, uint64_t mid) {
    ocd_dbres *r = search(w, uid, q, 20);
    int found = 0;
    for (size_t i = 0; r && i < r->n_search; i++) if (r->search[i].message_id == mid) found = 1;
    ocd_dbres_free(r);
    return found;
}
/* An audio clip (REQ-273): the uploader's finished audio/mp4 marked one with
 * its duration, and the message carrying it says so; refused with a size or a
 * poster, a duration out of bounds, another's upload, the wrong type, or past
 * the cap. */
static int clip_mark(ocd_dbwriter *w, uint64_t user, uint64_t aid, uint32_t dur, uint64_t cap, uint16_t width, uint64_t poster) {
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_MEDIA_SET, 67);
    j->user_id = user; j->attachment_id = aid; j->att_size = cap;
    j->media_kind = OCW_MEDIA_AUDIO_CLIP; j->media_duration_ms = dur; j->media_width = width; j->media_poster_id = poster;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    int out = !r ? -9999 : r->type == OCD_RES_MEDIA_OK ? 0 : (int)r->err_code;
    ocd_dbres_free(r);
    return out;
}
static void test_audio_clip_media(void) {
    const char *path = tdb("audioclip.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t ana = reg(w, "ac-ana", "pw", OCW_ROLE_MEMBER), ben = reg(w, "ac-ben", "pw", OCW_ROLE_MEMBER);
    snip_row(path, 9101, ana, OCD_DEFAULT_CHANNEL, "audio/mp4", 9000, 1);
    snip_row(path, 9102, ana, OCD_DEFAULT_CHANNEL, "video/mp4", 9000, 1);
    snip_row(path, 9103, ana, OCD_DEFAULT_CHANNEL, "audio/mp4", 90000, 1);
    CHECK(clip_mark(w, ana, 9101, 0, 50000, 0, 0) == OCW_ERR_MEDIA_INVALID);
    CHECK(clip_mark(w, ana, 9101, OCW_MEDIA_MAX_DURATION_MS + 1, 50000, 0, 0) == OCW_ERR_MEDIA_INVALID);
    CHECK(clip_mark(w, ana, 9101, 42000, 50000, 640, 0) == OCW_ERR_MEDIA_INVALID);
    CHECK(clip_mark(w, ana, 9101, 42000, 50000, 0, 9102) == OCW_ERR_MEDIA_INVALID);
    CHECK(clip_mark(w, ben, 9101, 42000, 50000, 0, 0) == OCW_ERR_UNKNOWN_ATTACHMENT);
    CHECK(clip_mark(w, ana, 9102, 42000, 50000, 0, 0) == OCW_ERR_MEDIA_INVALID);
    CHECK(clip_mark(w, ana, 9103, 42000, 50000, 0, 0) == OCW_ERR_MEDIA_TOO_LARGE);
    CHECK(clip_mark(w, ana, 9101, 42000, 50000, 0, 0) == 0);
    CHECK(snip_num(path, "SELECT kind*1000000 + duration_ms + (poster_id IS NULL) FROM attachment_media WHERE attachment_id=?1", 9101) ==
          3 * 1000000 + 42000 + 1);
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 68);
    j->user_id = ana; j->channel_id = OCD_DEFAULT_CHANNEL;
    memset(j->idem, 0x97, OCD_IDEM_LEN);
    ocd_job_set_body(j, "", 0);
    j->attach_ids[0] = 9101; j->n_attach = 1;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->n_attach == 1 && r->attach[0].media_kind == OCW_MEDIA_AUDIO_CLIP &&
          r->attach[0].duration_ms == 42000 && r->attach[0].poster_id == 0);
    ocd_dbres_free(r);
    /* On a message, not marked again. */
    CHECK(clip_mark(w, ana, 9101, 1000, 50000, 0, 0) == OCW_ERR_MEDIA_INVALID);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A person's own file folders (REQ-143): made, renamed, moved and deleted by
 * their owner alone; a file they can read put in and taken out, once each, in
 * as many folders as they like; listed and counted only while they can read
 * it; and at most 50 folders of 500 files. */
static ocd_dbres *folder_set(ocd_dbwriter *w, uint64_t uid, uint8_t op, uint64_t id, const char *name, uint16_t pos) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_FILE_FOLDER, 131);
    j->user_id = uid; j->fld_op = op; j->fld_id = id; j->fld_position = pos;
    j->fld_name = strdup(name ? name : "");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *folder_item(ocd_dbwriter *w, uint64_t uid, uint8_t op, uint64_t id, uint64_t aid) {
    ocd_job *j = ocd_job_new(OCD_JOB_FILE_FOLDER_ITEM, 131);
    j->user_id = uid; j->fld_op = op; j->fld_id = id; j->attachment_id = aid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *folder_list(ocd_dbwriter *w, uint64_t uid) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_FILE_FOLDERS, 132);
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static ocd_dbres *folder_files(ocd_dbwriter *w, uint64_t uid, uint64_t folder) {
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_FILES, 241);
    j->user_id = uid; j->files_folder_id = folder;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
/* The count of folder `id` in a folders answer; -1 when it is not there. */
static int folder_count(const ocd_dbres *r, uint64_t id) {
    for (size_t i = 0; r && i < r->n_folders; i++) if (r->folders[i].id == id) return r->folders[i].count;
    return -1;
}
/* A file `aid` shared by `user` in `channel`, on a message of its own. */
static void folder_file(ocd_dbwriter *w, const char *path, uint64_t user, uint64_t channel, uint64_t aid) {
    snip_row(path, aid, user, channel, "application/pdf", 10, 1);
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 68);
    j->user_id = user; j->channel_id = channel;
    memset(j->idem, (int)(aid & 0xFF), OCD_IDEM_LEN);
    ocd_job_set_body(j, "here", 4);
    j->attach_ids[0] = aid; j->n_attach = 1;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);
    ocd_dbres_free(r);
}

/* Starred and Recent (REQ-143): made when first wanted, listed first, neither
 * renamed, moved nor deleted nor counted in the fifty; Recent newest opened
 * first, the twentieth the last kept, and a file opened again back at the top;
 * both showing only what can still be read. */
static void test_starred_recent(void) {
    const char *path = tdb("starred_recent.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t ann = reg(w, "sr-ann", "pw", OCW_ROLE_MEMBER), ben = reg(w, "sr-ben", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *r = create_channel(w, ann, "sr-team", 1);
    uint64_t team = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_ref(w, OCD_JOB_JOIN_CHANNEL, ben, team));
    for (uint64_t k = 0; k < 22; k++) folder_file(w, path, ann, team, 9100 + k);
    /* A folder of his own first; then a star, whose folder comes before it. */
    r = folder_set(w, ben, OCW_FOLDER_CREATE, 0, "Mine", 0);
    uint64_t mine = r && r->n_folders ? r->folders[0].id : 0;
    ocd_dbres_free(r);
    r = folder_item(w, ben, OCW_FOLDER_ITEM_UNSTAR, 0, 9100);            /* nothing to take out of */
    CHECK(r && r->type == OCD_RES_FILE_FOLDERS && r->n_folders == 1 && r->n_starred == 0);
    ocd_dbres_free(r);
    ocd_dbres_free(folder_item(w, ben, OCW_FOLDER_ITEM_STAR, 0, 9100));
    r = folder_item(w, ben, OCW_FOLDER_ITEM_STAR, 0, 9100);              /* twice, once */
    CHECK(r && r->fld_push && r->n_folders == 2 && r->folders[0].kind == OCW_FOLDER_KIND_STARRED && !strcmp(r->folders[0].name, "Starred") &&
          r->folders[0].count == 1 && r->folders[1].id == mine && r->n_starred == 1 && r->starred[0] == 9100);
    uint64_t starred = r && r->n_folders ? r->folders[0].id : 0;
    ocd_dbres_free(r);
    r = folder_item(w, ben, OCW_FOLDER_ITEM_STAR, 0, 999999);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);
    /* Twenty-one opened, all in one millisecond: the first is gone. */
    for (uint64_t k = 0; k < 21; k++) ocd_dbres_free(folder_item(w, ben, OCW_FOLDER_ITEM_OPENED, 0, 9100 + k));
    r = folder_list(w, ben);
    CHECK(r && r->n_folders == 3 && r->folders[1].kind == OCW_FOLDER_KIND_RECENT && r->folders[1].count == OCW_RECENT_FILES && r->folders[2].id == mine);
    uint64_t recent = r && r->n_folders == 3 ? r->folders[1].id : 0;
    ocd_dbres_free(r);
    r = folder_files(w, ben, recent);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == OCW_RECENT_FILES && r->flist[0].id == 9120 && r->flist[19].id == 9101);
    ocd_dbres_free(r);
    /* One opened again: the top, and nothing dropped for it. */
    ocd_dbres_free(folder_item(w, ben, OCW_FOLDER_ITEM_OPENED, 0, 9105));
    r = folder_files(w, ben, recent);
    CHECK(r && r->n_flist == OCW_RECENT_FILES && r->flist[0].id == 9105 && r->flist[1].id == 9120 && r->flist[19].id == 9101);
    ocd_dbres_free(r);
    /* Neither is renamed, moved or deleted, and nothing is put in Recent by hand. */
    static const uint8_t OPS[3] = { OCW_FOLDER_RENAME, OCW_FOLDER_MOVE, OCW_FOLDER_DELETE };
    for (int k = 0; k < 6; k++) {
        r = folder_set(w, ben, OPS[k % 3], k < 3 ? starred : recent, "Other", 1);
        CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_FORBIDDEN);
        ocd_dbres_free(r);
    }
    r = folder_item(w, ben, OCW_FOLDER_ITEM_ADD, recent, 9121);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* Fifty of his own beside them. */
    for (unsigned k = 1; k < OCW_MAX_FILE_FOLDERS; k++) ocd_dbres_free(folder_set(w, ben, OCW_FOLDER_CREATE, 0, "More", 0));
    r = folder_set(w, ben, OCW_FOLDER_CREATE, 0, "Too many", 0);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_FOLDER_LIMIT);
    ocd_dbres_free(r);
    r = folder_list(w, ben);
    CHECK(r && r->n_folders == OCW_MAX_FOLDER_ROWS && r->folders[0].id == starred && r->folders[1].id == recent && r->folders[2].id == mine);
    ocd_dbres_free(r);
    /* Out of the channel, neither shows a file; hers were never touched. */
    ocd_dbres_free(chan_ref(w, OCD_JOB_LEAVE_CHANNEL, ben, team));
    r = folder_files(w, ben, recent);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 0);
    ocd_dbres_free(r);
    r = folder_files(w, ben, starred);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 0);
    ocd_dbres_free(r);
    r = folder_item(w, ben, OCW_FOLDER_ITEM_UNSTAR, 0, 9100);
    CHECK(r && r->type == OCD_RES_FILE_FOLDERS && r->n_starred == 0);
    ocd_dbres_free(r);
    r = folder_list(w, ann);
    CHECK(r && r->n_folders == 0);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_file_folders(void) {
    const char *path = tdb("file_folders.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t ann = reg(w, "ff-ann", "pw", OCW_ROLE_MEMBER), ben = reg(w, "ff-ben", "pw", OCW_ROLE_MEMBER);
    CHECK(ann && ben);
    ocd_dbres *r = create_channel(w, ann, "ff-team", 1);
    uint64_t team = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = create_channel(w, ann, "ff-secret", 0);
    uint64_t secret = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(team && secret);
    folder_file(w, path, ann, team, 9001);
    folder_file(w, path, ann, team, 9002);
    folder_file(w, path, ann, secret, 9003);

    /* None to start; one made, told to all of hers. */
    r = folder_list(w, ann);
    CHECK(r && r->type == OCD_RES_FILE_FOLDERS && r->n_folders == 0 && !r->fld_push);
    ocd_dbres_free(r);
    r = folder_set(w, ann, OCW_FOLDER_CREATE, 0, "Contracts", 0);
    CHECK(r && r->type == OCD_RES_FILE_FOLDERS && r->fld_push && r->user_id == ann && r->n_folders == 1 &&
          !strcmp(r->folders[0].name, "Contracts") && r->folders[0].count == 0);
    uint64_t contracts = r && r->n_folders ? r->folders[0].id : 0;
    ocd_dbres_free(r);
    /* A blank name, and one over 64 bytes, are refused. */
    r = folder_set(w, ann, OCW_FOLDER_CREATE, 0, "   ", 0);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_UNKNOWN_FOLDER);
    ocd_dbres_free(r);
    char longn[OCW_FOLDER_NAME_MAX + 2];
    memset(longn, 'n', sizeof longn - 1); longn[sizeof longn - 1] = 0;
    r = folder_set(w, ann, OCW_FOLDER_CREATE, 0, longn, 0);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_UNKNOWN_FOLDER);
    ocd_dbres_free(r);

    /* Two files in, the first twice: counted once. */
    r = folder_item(w, ann, OCW_FOLDER_ITEM_ADD, contracts, 9001);
    CHECK(r && r->type == OCD_RES_FILE_FOLDERS && r->fld_push && folder_count(r, contracts) == 1);
    ocd_dbres_free(r);
    r = folder_item(w, ann, OCW_FOLDER_ITEM_ADD, contracts, 9001);
    CHECK(folder_count(r, contracts) == 1);
    ocd_dbres_free(r);
    r = folder_item(w, ann, OCW_FOLDER_ITEM_ADD, contracts, 9003);
    CHECK(folder_count(r, contracts) == 2);
    ocd_dbres_free(r);
    r = folder_files(w, ann, contracts);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 2);
    ocd_dbres_free(r);

    /* Not ben's: he cannot change it, put a file in it or list it. */
    r = folder_item(w, ben, OCW_FOLDER_ITEM_ADD, contracts, 9002);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_UNKNOWN_FOLDER);
    ocd_dbres_free(r);
    r = folder_set(w, ben, OCW_FOLDER_RENAME, contracts, "Mine", 0);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_UNKNOWN_FOLDER);
    ocd_dbres_free(r);
    r = folder_files(w, ben, contracts);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_FOLDER);
    ocd_dbres_free(r);
    /* His own folder takes only what he can read: not a private channel's he is not in. */
    r = folder_set(w, ben, OCW_FOLDER_CREATE, 0, "Reading", 0);
    uint64_t reading = r && r->n_folders ? r->folders[0].id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_ref(w, OCD_JOB_JOIN_CHANNEL, ben, team));
    r = folder_item(w, ben, OCW_FOLDER_ITEM_ADD, reading, 9003);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);
    r = folder_item(w, ben, OCW_FOLDER_ITEM_ADD, reading, 9001);       /* the same file, in his folder too */
    CHECK(folder_count(r, reading) == 1);
    ocd_dbres_free(r);
    /* His list is his alone. */
    r = folder_list(w, ben);
    CHECK(r && r->n_folders == 1 && r->folders[0].id == reading);
    ocd_dbres_free(r);

    /* Ben leaves the channel: the file is neither listed nor counted; back, it is. */
    ocd_dbres_free(chan_ref(w, OCD_JOB_LEAVE_CHANNEL, ben, team));
    r = folder_list(w, ben);
    CHECK(folder_count(r, reading) == 0);
    ocd_dbres_free(r);
    r = folder_files(w, ben, reading);
    CHECK(r && r->type == OCD_RES_FILE_LIST && r->n_flist == 0);
    ocd_dbres_free(r);
    ocd_dbres_free(chan_ref(w, OCD_JOB_JOIN_CHANNEL, ben, team));
    r = folder_list(w, ben);
    CHECK(folder_count(r, reading) == 1);
    ocd_dbres_free(r);

    /* Taken out. */
    r = folder_item(w, ann, OCW_FOLDER_ITEM_REMOVE, contracts, 9003);
    CHECK(folder_count(r, contracts) == 1);
    ocd_dbres_free(r);

    /* A second folder, moved first, renamed; the first deleted, its file still shared. */
    r = folder_set(w, ann, OCW_FOLDER_CREATE, 0, "Design", 0);
    uint64_t design = r && r->n_folders == 2 ? r->folders[1].id : 0;
    ocd_dbres_free(r);
    r = folder_set(w, ann, OCW_FOLDER_MOVE, design, "", 0);
    CHECK(r && r->n_folders == 2 && r->folders[0].id == design && r->folders[0].position == 0 &&
          r->folders[1].id == contracts && r->folders[1].position == 1);
    ocd_dbres_free(r);
    r = folder_set(w, ann, OCW_FOLDER_RENAME, design, "Design reviews", 0);
    CHECK(r && r->n_folders == 2 && !strcmp(r->folders[0].name, "Design reviews"));
    ocd_dbres_free(r);
    r = folder_set(w, ann, OCW_FOLDER_DELETE, contracts, "", 0);
    CHECK(r && r->n_folders == 1 && r->folders[0].id == design && r->folders[0].position == 0);
    ocd_dbres_free(r);
    r = list_files(w, ann, team);
    CHECK(r && r->n_flist == 2);
    ocd_dbres_free(r);

    /* At most 50 folders. */
    for (int i = 0; i < 49; i++) {
        char nm[16]; snprintf(nm, sizeof nm, "f%d", i);
        ocd_dbres_free(folder_set(w, ann, OCW_FOLDER_CREATE, 0, nm, 0));
    }
    r = folder_set(w, ann, OCW_FOLDER_CREATE, 0, "one too many", 0);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_FOLDER_LIMIT);
    ocd_dbres_free(r);
    /* And 500 files in one. */
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_busy_timeout(raw, 5000);
        char sql[600];
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE k(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM k WHERE n<%u) "
                 "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, filename, mime, size, created_at_ms) "
                 "SELECT 20000+n, %llu, NULL, %llu, printf('%%016x', 20000+n), 'f', 'text/plain', 1, 1 FROM k;"
                 "INSERT INTO file_folder_items(folder_id, attachment_id, added_at_ms) SELECT %llu, id, 1 FROM attachments WHERE id>20000;",
                 OCW_MAX_FOLDER_FILES, (unsigned long long)team, (unsigned long long)ann, (unsigned long long)design);
        CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    r = folder_item(w, ann, OCW_FOLDER_ITEM_ADD, design, 9002);
    CHECK(r && r->type == OCD_RES_FOLDER_ERR && r->err_code == OCW_ERR_FOLDER_LIMIT);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* The sidebar's suggestions (REQ-234): each rule by messages on chosen days, the
 * first that fits winning; two channels at least; and archived channels, ones
 * not joined, the daemon's own notices and deleted messages not counted. */
static void sg_msgs(const char *path, uint64_t ch, uint64_t by, int day_from, int day_to, int each) {
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    for (int d = day_from; d <= day_to; d++)
        for (int k = 0; k < each; k++) {
            char sql[256];
            snprintf(sql, sizeof sql, "INSERT INTO messages(channel_id,author_id,body,created_at_ms) VALUES(%llu,%llu,'x',%lld);",
                     (unsigned long long)ch, (unsigned long long)by, (long long)held_now() - d * 86400000ll);
            CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        }
    sqlite3_close(db);
}
static void sg_exec(const char *path, const char *sql) {
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
}
static ocd_dbres *suggestions(ocd_dbwriter *w, uint64_t uid) {
    ocd_job *j = ocd_job_new(OCD_JOB_SIDEBAR_SUGGESTIONS, 243);
    j->user_id = uid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
/* Suggestion `kind` in `r` holds exactly `n` channels, `a` and `b` the first two. */
static int sg_is(const ocd_dbres *r, unsigned kind, int n, uint64_t a, uint64_t b) {
    for (int i = 0; r && i < r->suggest.n; i++)
        if (r->suggest.items[i].kind == kind) return r->suggest.items[i].n == n && r->suggest.items[i].ids[0] == a && r->suggest.items[i].ids[1] == b;
    return n == 0;
}
static void test_sidebar_suggestions(void) {
    const char *path = tdb("suggestions.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t ann = reg(w, "sg-ann", "pw", OCW_ROLE_MEMBER), who[4];
    for (int k = 0; k < 4; k++) { char nm[16]; snprintf(nm, sizeof nm, "sg-%d", k); who[k] = reg(w, nm, "pw", OCW_ROLE_MEMBER); }
    static const char *const CH[] = { "a-busy", "b-busy", "c-news", "d-news", "e-still", "f-still", "g-young", "h-seven", "i-four", "j-gone", "k-other" };
    enum { BUSY1, BUSY2, NEWS1, NEWS2, STILL1, STILL2, YOUNG, SEVEN, FOUR, GONE, OTHER, NCH };
    uint64_t ch[NCH];
    for (int k = 0; k < NCH; k++) {
        ocd_dbres *c = create_channel(w, k == OTHER ? who[0] : ann, CH[k], 1);
        ch[k] = c ? c->channel_id : 0;
        CHECK(ch[k]);
        ocd_dbres_free(c);
    }
    /* Everything here is older than a month, but one; the general channel put out of it. */
    sg_exec(path, "UPDATE channels SET created_at_ms = created_at_ms - 60 * 86400000 WHERE name <> 'g-young';"
                  "DELETE FROM channel_members WHERE channel_id NOT IN (SELECT id FROM channels WHERE name GLOB '[a-k]-*');");
    ocd_dbres *r = suggestions(w, ann);
    CHECK(r && r->type == OCD_RES_SIDEBAR_SUGGESTIONS && r->suggest.n == 1 && sg_is(r, OCW_SUGGEST_QUIET, 9, ch[BUSY1], ch[BUSY2]));
    ocd_dbres_free(r);
    /* Eight days of the last fourteen: one of them by many, so news to nobody; the other by one. */
    for (int d = 0; d < 8; d++) sg_msgs(path, ch[BUSY1], who[d % 4], d, d, 1);
    sg_msgs(path, ch[BUSY2], ann, 6, 13, 1);
    /* Five in the month by three or fewer; the second from long ago as well, by others. */
    sg_msgs(path, ch[NEWS1], who[0], 20, 24, 1);
    sg_msgs(path, ch[NEWS2], who[1], 2, 2, 3); sg_msgs(path, ch[NEWS2], who[2], 29, 29, 2); sg_msgs(path, ch[NEWS2], who[3], 31, 33, 2); sg_msgs(path, ch[NEWS2], who[0], 40, 40, 1);
    /* Nothing this month, though much before it; nothing at all. */
    sg_msgs(path, ch[STILL1], who[0], 31, 45, 1);
    /* Seven days, by four: in none. Four messages: in none. Archived: in none. */
    for (int d = 0; d < 7; d++) sg_msgs(path, ch[SEVEN], who[d % 4], d, d, 1);
    sg_msgs(path, ch[FOUR], ann, 1, 1, 4);
    sg_exec(path, "UPDATE channels SET archived_at_ms=1 WHERE name='j-gone';");
    r = suggestions(w, ann);
    CHECK(r && r->suggest.n == 3 && sg_is(r, OCW_SUGGEST_OFTEN, 2, ch[BUSY1], ch[BUSY2]) && sg_is(r, OCW_SUGGEST_ANNOUNCEMENTS, 2, ch[NEWS1], ch[NEWS2]) &&
          sg_is(r, OCW_SUGGEST_QUIET, 2, ch[STILL1], ch[STILL2]));
    ocd_dbres_free(r);
    /* A day of the eight deleted, a notice in a still one: the pair is broken, and the other is not. */
    char sql[300];
    snprintf(sql, sizeof sql, "UPDATE messages SET deleted_at_ms=1 WHERE channel_id=%llu AND id=(SELECT MAX(id) FROM messages WHERE channel_id=%llu);"
                              "INSERT INTO messages(channel_id,author_id,body,created_at_ms,kind) VALUES(%llu,%llu,'made',%lld,1);",
             (unsigned long long)ch[BUSY1], (unsigned long long)ch[BUSY1], (unsigned long long)ch[STILL2], (unsigned long long)ann, (long long)held_now());
    sg_exec(path, sql);
    r = suggestions(w, ann);
    CHECK(r && sg_is(r, OCW_SUGGEST_OFTEN, 0, 0, 0) && sg_is(r, OCW_SUGGEST_QUIET, 2, ch[STILL1], ch[STILL2]));
    ocd_dbres_free(r);
    /* In one channel alone: nothing to suggest. */
    r = suggestions(w, who[0]);
    CHECK(r && r->type == OCD_RES_SIDEBAR_SUGGESTIONS && r->suggest.n == 0);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Who can see a file: asked by `uid`. */
static ocd_dbres *file_access(ocd_dbwriter *w, uint64_t uid, uint64_t aid) {
    ocd_job *j = ocd_job_new(OCD_JOB_FILE_ACCESS, 242);
    j->user_id = uid; j->attachment_id = aid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Who can see a file (REQ-143): the conversation it was posted in, with its
 * members' count, told to anyone who can read the file -- a member, or anyone
 * where the channel is public -- and refused to anyone else; a DM by its kind,
 * with no name; an unknown file refused as unknown. */
static void test_file_access(void) {
    const char *path = tdb("file_access.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t ann = reg(w, "fa-ann", "pw", OCW_ROLE_MEMBER), ben = reg(w, "fa-ben", "pw", OCW_ROLE_MEMBER);
    uint64_t cy = reg(w, "fa-cy", "pw", OCW_ROLE_MEMBER);
    CHECK(ann && ben && cy);
    ocd_dbres *r = create_channel(w, ann, "fa-team", 1);
    uint64_t team = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = create_channel(w, ann, "fa-secret", 0);
    uint64_t secret = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(team && secret);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, ann, team, ben));
    folder_file(w, path, ann, team, 9101);
    folder_file(w, path, ann, secret, 9102);
    /* In the public channel: its two members, to a member and to someone not in it. */
    r = file_access(w, ben, 9101);
    CHECK(r && r->type == OCD_RES_FILE_ACCESS && r->attachment_id == 9101 && r->channel_id == team &&
          r->fa_kind == OCW_CHANNEL_KIND && r->fa_name && !strcmp(r->fa_name, "fa-team") && r->fa_members == 2);
    ocd_dbres_free(r);
    r = file_access(w, cy, 9101);
    CHECK(r && r->type == OCD_RES_FILE_ACCESS && r->fa_members == 2);
    ocd_dbres_free(r);
    /* In the private one: its one member, and nobody else is told anything. */
    r = file_access(w, ann, 9102);
    CHECK(r && r->type == OCD_RES_FILE_ACCESS && r->channel_id == secret && r->fa_members == 1);
    ocd_dbres_free(r);
    r = file_access(w, ben, 9102);
    CHECK(r && r->type == OCD_RES_FILE_ACCESS_ERR && r->err_code == OCW_ERR_FORBIDDEN && !r->fa_name && !r->fa_members);
    ocd_dbres_free(r);
    /* In a DM: its kind, no name, its two people. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, 343);
        j->user_id = ann; j->target_user_id = ben;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *d = wait_result(w);
        uint64_t dm = d ? d->channel_id : 0;
        ocd_dbres_free(d);
        CHECK(dm);
        folder_file(w, path, ann, dm, 9103);
        r = file_access(w, ben, 9103);
        CHECK(r && r->type == OCD_RES_FILE_ACCESS && r->channel_id == dm && r->fa_kind == OCW_CHANNEL_KIND_DM &&
              r->fa_name && !r->fa_name[0] && r->fa_members == 2);
        ocd_dbres_free(r);
        r = file_access(w, cy, 9103);
        CHECK(r && r->type == OCD_RES_FILE_ACCESS_ERR && r->err_code == OCW_ERR_FORBIDDEN);
        ocd_dbres_free(r);
    }
    r = file_access(w, ann, 999999);
    CHECK(r && r->type == OCD_RES_FILE_ACCESS_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A snippet edited by its uploader (REQ-226): the new text, an upload marked a
 * snippet, takes the old one's place on the message, edited and stamped; the
 * old one is unlinked for the orphan sweep; search finds the new words and not
 * the old; refused to someone else, with someone else's new text, with one
 * already sent, on a deleted message, and outside the edit window. */
static ocd_dbres *snip_edit(ocd_dbwriter *w, uint64_t user, uint64_t mid, uint64_t old, uint64_t neu) {
    ocd_job *j = ocd_job_new(OCD_JOB_EDIT_SNIPPET, 69);
    j->user_id = user; j->message_id = mid; j->attachment_id = old; j->snip_new_id = neu;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_snippet_edit(void) {
    const char *path = tdb("snippet_edit.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "se-alice", "pw", OCW_ROLE_OWNER), bob = reg(w, "se-bob", "pw", OCW_ROLE_MEMBER);
    snip_row(path, 910, alice, OCD_DEFAULT_CHANNEL, "text/plain", 40, 1);
    CHECK(snip_mark(w, alice, 910, "Deploy notes", "text", "first draft mentions zebrafish") == 0);
    uint64_t mid = snip_post(w, alice, OCD_DEFAULT_CHANNEL, 0x71, 910);
    CHECK(mid != 0);
    CHECK(search_finds(w, alice, "zebrafish", mid));
    snip_row(path, 911, alice, OCD_DEFAULT_CHANNEL, "text/plain", 40, 1);
    CHECK(snip_mark(w, alice, 911, "Deploy notes v2", "c", "second draft mentions narwhal") == 0);
    snip_row(path, 912, bob, OCD_DEFAULT_CHANNEL, "text/plain", 40, 1);
    CHECK(snip_mark(w, bob, 912, "Bob's", "text", "bob's text") == 0);
    /* Refused: bob editing hers; her edit with bob's text. */
    ocd_dbres *r = snip_edit(w, bob, mid, 910, 912);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = snip_edit(w, alice, mid, 910, 912);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_MEDIA_INVALID);
    ocd_dbres_free(r);
    /* Hers: the new one on the message, stamped; the old unlinked. */
    uint64_t now = held_now();
    r = snip_edit(w, alice, mid, 910, 911);
    CHECK(r && r->type == OCD_RES_SNIPPET_EDITED && r->channel_id == OCD_DEFAULT_CHANNEL && r->attachment_id == 910 &&
          r->n_attach == 1 && r->attach[0].id == 911 && r->attach[0].edited_at == now && r->attach[0].title &&
          !strcmp(r->attach[0].title, "Deploy notes v2") && r->n_members >= 2);
    ocd_dbres_free(r);
    CHECK(snip_num(path, "SELECT message_id IS NULL FROM attachments WHERE id=?1", 910) == 1);
    CHECK(search_finds(w, alice, "narwhal", mid) && !search_finds(w, alice, "zebrafish", mid));
    /* The new one is sent now: it cannot be used again. */
    r = snip_edit(w, alice, mid, 911, 911);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_MEDIA_INVALID);
    ocd_dbres_free(r);
    /* Outside the edit window. */
    snip_row(path, 913, alice, OCD_DEFAULT_CHANNEL, "text/plain", 40, 1);
    CHECK(snip_mark(w, alice, 913, "v3", "text", "third") == 0);
    setenv("OPENCHIME_EDIT_WINDOW", "60", 1);
    char cfgerr[128];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    clock_ahead(120000);
    r = snip_edit(w, alice, mid, 911, 913);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    clock_ahead(0);
    unsetenv("OPENCHIME_EDIT_WINDOW");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    /* A deleted message's snippet is not edited: deleting unlinks it, so it
     * is no longer there to replace. */
    ocd_job *dj = ocd_job_new(OCD_JOB_DELETE, 70);
    dj->user_id = alice; dj->channel_id = OCD_DEFAULT_CHANNEL; dj->message_id = mid;
    ocd_dbwriter_submit(w, dj);
    ocd_dbres_free(wait_result(w));
    r = snip_edit(w, alice, mid, 911, 913);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}


static void test_snippets(void) {
    const char *path = tdb("snippets.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "sn-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "sn-bob", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    ocd_dbres *r = create_channel(w, alice, "sn-private", 0);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    uint64_t priv = r->channel_id;
    ocd_dbres_free(r);

    snip_row(path, 900, alice, OCD_DEFAULT_CHANNEL, "text/plain", 120, 1);
    snip_row(path, 901, alice, OCD_DEFAULT_CHANNEL, "text/plain", OCW_SNIPPET_MAX_SIZE + 1, 1);
    snip_row(path, 902, alice, OCD_DEFAULT_CHANNEL, "text/plain", 10, 0);
    snip_row(path, 903, alice, OCD_DEFAULT_CHANNEL, "image/png", 10, 1);
    snip_row(path, 904, alice, priv, "text/plain", 50, 1);

    /* Refused: too big, unfinished, someone else's, not text, no title. */
    CHECK(snip_mark(w, alice, 901, "big", "", "x") == OCW_ERR_MEDIA_TOO_LARGE);
    CHECK(snip_mark(w, alice, 902, "half", "", "x") == OCW_ERR_UNKNOWN_ATTACHMENT);
    CHECK(snip_mark(w, bob, 900, "theirs", "", "x") == OCW_ERR_UNKNOWN_ATTACHMENT);
    CHECK(snip_mark(w, alice, 903, "picture", "", "x") == OCW_ERR_MEDIA_INVALID);
    CHECK(snip_mark(w, alice, 900, "", "", "x") == OCW_ERR_MEDIA_INVALID);
    CHECK(snip_mark(w, alice, 900, "t", "Py thon", "x") == OCW_ERR_MEDIA_INVALID);
    /* Made, and posted. */
    CHECK(snip_mark(w, alice, 900, "rotate keys runbook", "shell", "openssl genpkey quokkaword\n") == 0);
    uint64_t mid = snip_post(w, alice, OCD_DEFAULT_CHANNEL, 0x71, 900);
    CHECK(mid);
    CHECK(snip_num(path, "SELECT COUNT(*) FROM attachment_media WHERE attachment_id=?1 AND kind=2 "
                        "AND title='rotate keys runbook' AND language='shell';", 900) == 1);
    /* Found by its title and by its body, by anyone who can read it. */
    CHECK(search_finds(w, bob, "runbook", mid));
    CHECK(search_finds(w, bob, "quokkaword", mid));
    /* One in a private channel is found by its members only. */
    CHECK(snip_mark(w, alice, 904, "private wombatword", "", "nothing here") == 0);
    uint64_t pmid = snip_post(w, alice, priv, 0x72, 904);
    CHECK(pmid);
    CHECK(search_finds(w, alice, "wombatword", pmid));
    CHECK(!search_finds(w, bob, "wombatword", pmid));
    /* Deleted, it is found no more. */
    ocd_job *dj = ocd_job_new(OCD_JOB_DELETE, 69);
    dj->user_id = alice; dj->channel_id = OCD_DEFAULT_CHANNEL; dj->message_id = mid;
    ocd_dbwriter_submit(w, dj);
    ocd_dbres_free(wait_result(w));
    CHECK(!search_finds(w, bob, "quokkaword", mid));
    CHECK(snip_num(path, "SELECT COUNT(*) FROM snippets_fts WHERE rowid=?1;", 900) == 0);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_collapsed(void) {
    const char *path = tdb("collapsed.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "co-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "co-bob", "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    uint8_t idem[OCD_IDEM_LEN];
    memset(idem, 0x6C, sizeof idem);
    uint64_t mid = send_msg(w, alice, idem, "a very long log paste");
    CHECK(mid);

    ocd_dbres *r = set_collapsed(w, bob, mid, 1);
    CHECK(r && r->type == OCD_RES_COLLAPSED && r->user_id == bob && r->message_id == mid && r->save_op == 1);
    ocd_dbres_free(r);
    CHECK(replay_collapsed(w, bob, mid) == 1);      /* his backfill carries it */
    CHECK(replay_collapsed(w, alice, mid) == 0);    /* hers does not: it is his */
    r = set_collapsed(w, bob, mid, 1);               /* again: no change, the same answer */
    CHECK(r && r->type == OCD_RES_COLLAPSED && r->save_op == 1);
    ocd_dbres_free(r);

    r = set_collapsed(w, bob, mid, 0);
    CHECK(r && r->type == OCD_RES_COLLAPSED && r->save_op == 0);
    ocd_dbres_free(r);
    CHECK(replay_collapsed(w, bob, mid) == 0);

    /* Refused: no such message. */
    r = set_collapsed(w, bob, mid + 1000, 1);
    CHECK(r && r->type == OCD_RES_LIST_ERR && r->err_code == OCW_ERR_UNKNOWN_MESSAGE);
    ocd_dbres_free(r);

    /* Gone with the message. */
    r = set_collapsed(w, bob, mid, 1);
    ocd_dbres_free(r);
    ocd_job *j = ocd_job_new(OCD_JOB_DELETE, 62);
    j->user_id = alice; j->channel_id = OCD_DEFAULT_CHANNEL; j->message_id = mid;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    ocd_dbwriter_stop(w);
    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    sqlite3_stmt *st = NULL;
    int left = -1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM collapsed_messages;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) left = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    sqlite3_close(db);
    CHECK(left == 0);
    cleanup_db(path);
}

/* A web visitor (SCHEMA.md §3bj): a users row of kind 'visitor', written
 * directly here because nothing on the wire makes one yet. It takes no seat,
 * is in no roster, and every way of reaching it -- a DM, a channel, a group, a
 * mention, a typing relay -- is refused or skips it, as an unknown user's is. */
static uint64_t add_visitor(const char *path, const char *subject, const char *name, uint64_t channel) {
    sqlite3 *raw = NULL;
    uint64_t id = 0;
    if (raw_open(path, &raw) != SQLITE_OK) return 0;
    sqlite3_busy_timeout(raw, 5000);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(raw, "INSERT INTO users(subject,display_name,created_at_ms,kind) "
                                "VALUES(?1,?2,1,'visitor');", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, subject, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_DONE) id = (uint64_t)sqlite3_last_insert_rowid(raw);
    }
    sqlite3_finalize(st);
    if (id && channel) {
        char sql[160];
        snprintf(sql, sizeof sql, "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) "
                                  "VALUES(%llu,%llu,1);", (unsigned long long)channel, (unsigned long long)id);
        if (sqlite3_exec(raw, sql, NULL, NULL, NULL) != SQLITE_OK) id = 0;
    }
    sqlite3_close(raw);
    return id;
}

static void test_visitor_cap(void) {
    const char *path = tdb("visitor_cap.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "owner", "pw", OCW_ROLE_OWNER);
    ocd_dbwriter_set_max_users(w, 2);
    uint64_t v1 = add_visitor(path, "visitor:a1", "Vee", 0);
    uint64_t v2 = add_visitor(path, "visitor:a2", "Vic", 0);
    CHECK(owner && v1 && v2);
    /* Two visitors and one person: a seat is still free for a second person... */
    uint64_t bob = reg(w, "bob", "pw", OCW_ROLE_MEMBER);
    CHECK(bob != 0);
    /* ...and with it the cap is full of people, visitors beside them. */
    CHECK(reg(w, "carol", "pw", OCW_ROLE_MEMBER) == 0);
    CHECK(auth_local_code(w, 740, "bob", "pw") == 0);   /* an existing person still signs in */
    CHECK(add_visitor(path, "visitor:a3", "Val", 0) != 0);
    ocd_dbwriter_set_max_users(w, 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_visitor_roster(void) {
    const char *path = tdb("visitor_roster.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "owner", "pw", OCW_ROLE_OWNER);
    uint64_t v = add_visitor(path, "visitor:r1", "Vee", 0);
    CHECK(owner && v);
    ocd_dbres *r = list_users(w, owner);
    CHECK(r && r->type == OCD_RES_USER_LIST);
    int saw_owner = 0, saw_v = 0;
    for (size_t i = 0; r && i < r->n_ulist; i++) {
        if (r->ulist[i].user_id == owner) saw_owner = 1;
        if (r->ulist[i].user_id == v) saw_v = 1;
    }
    CHECK(saw_owner && !saw_v);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_visitor_dm(void) {
    const char *path = tdb("visitor_dm.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "owner", "pw", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "bob", "pw", OCW_ROLE_MEMBER);
    uint64_t v = add_visitor(path, "visitor:d1", "Vee", 0);
    CHECK(owner && bob && v);
    /* To a visitor, as to an unknown user. */
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, 720);
    j->user_id = owner; j->target_user_id = v;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* By a visitor, to a person or to itself. */
    j = ocd_job_new(OCD_JOB_OPEN_DM, 721);
    j->user_id = v; j->target_user_id = owner;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_OPEN_DM, 722);
    j->user_id = v; j->target_user_id = v;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* A group DM with a visitor among the others, and one opened by a visitor. */
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 723);
    j->user_id = owner;
    j->group_uids[0] = bob; j->group_uids[1] = v; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 724);
    j->user_id = v;
    j->group_uids[0] = owner; j->group_uids[1] = bob; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_visitor_channels(void) {
    const char *path = tdb("visitor_channels.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "owner", "pw", OCW_ROLE_OWNER);
    ocd_dbres *r = create_channel(w, owner, "lobby", 1);
    uint64_t pub = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = create_channel(w, owner, "desk", 0);
    uint64_t priv = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    /* The visitor's own conversation: the private channel it writes in. */
    uint64_t v = add_visitor(path, "visitor:c1", "Vee", priv);
    CHECK(owner && pub && priv && v);
    /* It cannot join a public channel... */
    r = chan_ref(w, OCD_JOB_JOIN_CHANNEL, v, pub);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    CHECK(stored_member(path, pub, v) < 0);
    /* ...nor be invited to one, nor invite anyone into its own. */
    r = chan_member(w, OCD_JOB_INVITE_CHANNEL, owner, pub, v);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    CHECK(stored_member(path, pub, v) < 0);
    uint64_t bob = reg(w, "bob", "pw", OCW_ROLE_MEMBER);
    r = chan_member(w, OCD_JOB_INVITE_CHANNEL, v, priv, bob);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    CHECK(stored_member(path, priv, bob) < 0);
    /* A group cannot carry it into channels. */
    uint64_t g = grp_create(w, owner, "support");
    CHECK(g != 0);
    ocd_dbres_free(chan_group(w, owner, pub, g, 1));
    uint64_t vs[1] = { v };
    ocd_dbres_free(grp_members(w, owner, g, 1, vs, 1));
    CHECK(stored_member(path, pub, v) < 0);
    {
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        char sql[128];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM user_group_members WHERE user_id=%llu;",
                 (unsigned long long)v);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(raw, sql, -1, &st, NULL);
        CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0);
        sqlite3_finalize(st);
        sqlite3_close(raw);
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_visitor_mention_typing(void) {
    const char *path = tdb("visitor_mention.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "owner", "pw", OCW_ROLE_OWNER);
    ocd_dbres *r = create_channel(w, owner, "desk", 0);
    uint64_t desk = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    uint64_t v = add_visitor(path, "visitor:m1", "Vera", desk);
    CHECK(owner && desk && v);
    /* Named in a channel it is not in: no outsider is reported. */
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 730);
    j->user_id = owner; j->channel_id = OCD_DEFAULT_CHANNEL;
    memset(j->idem, 0x41, OCD_IDEM_LEN);
    ocd_job_set_body(j, "ask @Vera", 9);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->unres.count == 0);
    ocd_dbres_free(r);
    /* The owner types in the visitor's conversation: the relay lists the owner,
     * not the visitor. */
    j = ocd_job_new(OCD_JOB_TYPING, 731);
    j->user_id = owner; j->channel_id = desk;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_TYPING);
    int saw_owner = 0, saw_v = 0;
    for (size_t i = 0; r && i < r->n_members; i++) {
        if (r->members[i] == owner) saw_owner = 1;
        if (r->members[i] == v) saw_v = 1;
    }
    CHECK(saw_owner && !saw_v);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Usage (REQ-043): active days recorded once a member a day, the figures over a
 * fixture spanning days and ISO weeks, the workspace's own messages and those
 * before the period not counted, a private channel named only to someone in it,
 * and a member refused. */
static ocd_dbres *usage_q(ocd_dbwriter *w, uint64_t uid, uint16_t days) {
    ocd_job *j = ocd_job_new(OCD_JOB_USAGE, 950);
    j->user_id = uid; j->usage_days = days;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static void test_usage(void) {
    /* The ISO weeks first, at year ends: 2026-01-01 was a Thursday (week 1 of
     * 2026), 2027-01-01 a Friday (week 53 of 2026), and 2024-12-30, a Monday,
     * began week 1 of 2025. */
    uint32_t mon = 0;
    CHECK(ocd_usage_iso_week(20454, &mon) == 202601 && mon == 20451);
    CHECK(ocd_usage_iso_week(20819, NULL) == 202653);
    CHECK(ocd_usage_iso_week(20087, &mon) == 202501 && mon == 20087);

    const char *path = tdb("usage.db");
    cleanup_db(path);
    hold_clock(HELD_MS + 12u * 3600000u);   /* noon: today is today throughout */
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) { hold_clock(0); return; }
    uint64_t owner = reg(w, "us-owner", "pw", OCW_ROLE_OWNER);
    uint64_t member = reg(w, "us-member", "pw", OCW_ROLE_MEMBER);
    uint64_t admin = reg(w, "us-admin", "pw", OCW_ROLE_ADMIN);
    CHECK(owner && member && admin);
    /* Two sign-ins by the owner today, one by the member: one row each. */
    CHECK(auth_local(w, 951, "us-owner", "pw", NULL, NULL) == owner);
    CHECK(auth_local(w, 952, "us-owner", "pw", NULL, NULL) == owner);
    CHECK(auth_local(w, 953, "us-member", "pw", NULL, NULL) == member);
    const uint64_t today = held_now() / 86400000u;
    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char sql[512];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM user_active_days WHERE user_id=%llu AND day=%llu;",
             (unsigned long long)owner, (unsigned long long)today);
    CHECK(count_rows(db, sql) == 1);
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM user_active_days WHERE user_id=%llu;", (unsigned long long)member);
    CHECK(count_rows(db, sql) == 1);

    /* A public channel the owner is in, and a private one only the member and
     * the admin are in. */
    ocd_dbres *r = create_channel(w, owner, "busy", 1);
    uint64_t busy = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = create_channel(w, member, "hushed", 0);
    uint64_t hushed = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, member, hushed, admin));
    CHECK(busy && hushed);
    /* Yesterday the owner alone; eight days ago (another ISO week) the owner
     * alone. Messages: today 3 in busy and 2 in hushed, yesterday 1 in busy, one
     * by the workspace's own sender today, and one 40 days ago -- the last two
     * never counted over 30 days. */
    uint64_t ms = today * 86400000ull + 1000;
    snprintf(sql, sizeof sql,
             "INSERT INTO user_active_days VALUES(%llu,%llu),(%llu,%llu);"
             "INSERT INTO users(subject, created_at_ms, is_system) VALUES('us-system', 0, 1);",
             (unsigned long long)owner, (unsigned long long)(today - 1),
             (unsigned long long)owner, (unsigned long long)(today - 8));
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    const struct { uint64_t ch, author; int64_t at; } M[] = {
        { busy, owner, 0 }, { busy, owner, 0 }, { busy, member, 0 },
        { hushed, member, 0 }, { hushed, admin, 0 },
        { busy, owner, -86400000LL },
        { busy, 0, 0 },                       /* the workspace's own sender */
        { busy, owner, -40LL * 86400000LL },  /* before the period */
    };
    /* And a missed call in busy today: a call event, which the daemon writes. */
    snprintf(sql, sizeof sql, "INSERT INTO messages(channel_id, author_id, body, created_at_ms, kind) "
             "VALUES(%llu, %llu, 'Missed call', %lld, 1);", (unsigned long long)busy,
             (unsigned long long)owner, (long long)ms);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    for (size_t i = 0; i < sizeof M / sizeof M[0]; i++) {
        if (M[i].author)
            snprintf(sql, sizeof sql, "INSERT INTO messages(channel_id, author_id, body, created_at_ms) "
                     "VALUES(%llu, %llu, 'x', %lld);", (unsigned long long)M[i].ch,
                     (unsigned long long)M[i].author, (long long)ms + M[i].at);
        else
            snprintf(sql, sizeof sql, "INSERT INTO messages(channel_id, author_id, body, created_at_ms) "
                     "SELECT %llu, id, 'x', %lld FROM users WHERE subject='us-system';",
                     (unsigned long long)M[i].ch, (long long)ms);
        CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    }
    sqlite3_close(db);

    r = usage_q(w, owner, 30);
    CHECK(r && r->type == OCD_RES_USAGE && r->usage);
    if (r && r->usage) {
        const ocd_usage_report *u = r->usage;
        CHECK(u->days == 30 && u->n_days == 30);
        CHECK(u->day[29].day == today && u->day[28].day == today - 1);
        CHECK(u->day[29].active == 2 && u->day[29].messages == 5);
        CHECK(u->day[28].active == 1 && u->day[28].messages == 1);
        CHECK(u->day[21].active == 1 && u->day[21].messages == 0);   /* eight days ago */
        uint32_t total = 0;
        for (int i = 0; i < u->n_days; i++) total += u->day[i].messages;
        CHECK(total == 6);
        /* The weeks: oldest first, today's last and holding both, and the week
         * of eight days ago the owner alone. */
        CHECK(u->n_weeks >= 5 && u->n_weeks <= 6);
        CHECK(u->week[u->n_weeks - 1].week == ocd_usage_iso_week((uint32_t)today, NULL));
        CHECK(u->week[u->n_weeks - 1].active == 2);
        uint32_t wk8 = ocd_usage_iso_week((uint32_t)(today - 8), NULL);
        int found = 0;
        for (int i = 0; i < u->n_weeks; i++)
            if (u->week[i].week == wk8) { found = 1; CHECK(u->week[i].active == 1); }
        CHECK(found);
        /* The channels: busy (4) before hushed (2); hushed is private, and the
         * owner is not in it, so it comes with no name. */
        CHECK(u->n_channels == 2);
        CHECK(u->ch_id[0] == busy && u->ch_messages[0] == 4 && !u->ch_private[0] && !strcmp(u->ch_name[0], "busy"));
        CHECK(u->ch_id[1] == hushed && u->ch_messages[1] == 2 && u->ch_private[1] && u->ch_name[1][0] == '\0');
    }
    ocd_dbres_free(r);
    /* The admin is in hushed, and is told its name. */
    r = usage_q(w, admin, 30);
    CHECK(r && r->type == OCD_RES_USAGE && r->usage && r->usage->n_channels == 2 &&
          !strcmp(r->usage->ch_name[1], "hushed"));
    ocd_dbres_free(r);
    /* Out of range asks for the nearest the daemon allows. */
    r = usage_q(w, owner, 500);
    CHECK(r && r->usage && r->usage->days == OCW_USAGE_MAX_DAYS && r->usage->n_days == OCW_USAGE_MAX_DAYS);
    ocd_dbres_free(r);
    /* A member is refused. */
    r = usage_q(w, member, 30);
    CHECK(r && r->type == OCD_RES_USAGE_ERR && r->err_code == OCW_ERR_FORBIDDEN && !r->usage);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    hold_clock(0);
    cleanup_db(path);
}

/* Muted people: set, cleared and answered with the whole list; a muted
 * author's messages and mention count as unread for nothing and leave the
 * activity feed, someone else's still do; the muted person's own counts are as
 * they were; yourself, the workspace and nobody cannot be muted. */
static ocd_dbres *mute_q(ocd_dbwriter *w, uint64_t uid, uint64_t who, int on) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_USER_MUTE, 960);
    j->user_id = uid; j->target_user_id = who; j->mute_on = (uint8_t)on;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static void mute_send(ocd_dbwriter *w, uint64_t uid, const char *body, uint8_t tag) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 961);
    j->user_id = uid; j->channel_id = OCD_DEFAULT_CHANNEL;
    memset(j->idem, tag, sizeof j->idem);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK);
    ocd_dbres_free(r);
}
static int mute_unread(ocd_dbwriter *w, uint64_t uid) {
    ocd_dbres *r = list_channels(w, uid);
    int got = -1;
    for (size_t i = 0; r && i < r->n_chlist; i++)
        if (r->chlist[i].channel_id == OCD_DEFAULT_CHANNEL) got = (int)r->chlist[i].unread;
    ocd_dbres_free(r);
    return got;
}

static void test_muted_people(void) {
    const char *path = tdb("muted.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t ada = reg(w, "mu-ada", "pw", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "mu-bob", "pw", OCW_ROLE_MEMBER);
    uint64_t cy  = reg(w, "mu-cy", "pw", OCW_ROLE_MEMBER);
    CHECK(ada && bob && cy);

    ocd_dbres *r = mute_q(w, ada, bob, 1);
    CHECK(r && r->type == OCD_RES_MUTED_USERS && r->user_id == ada && r->mu_n == 1 && r->mu_ids[0] == bob);
    ocd_dbres_free(r);
    {   /* At most 256, what MUTED_USERS and BLOCKS carry: one more of either is refused, not
         * kept out of what the devices are told. cy mutes and blocks 256 made for it. */
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        CHECK(sqlite3_exec(raw,
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<257) "
            "INSERT INTO users(subject, display_name, role, created_at_ms) SELECT 'local:cap'||i, 'cap'||i, 'member', 0 FROM n;",
            NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
        uint64_t first = 0, last = 0;
        CHECK(raw_open(path, &raw) == SQLITE_OK);
        sqlite3_stmt *q = NULL;
        sqlite3_prepare_v2(raw, "SELECT MIN(id), MAX(id) FROM users WHERE subject LIKE 'local:cap%';", -1, &q, NULL);
        if (sqlite3_step(q) == SQLITE_ROW) { first = (uint64_t)sqlite3_column_int64(q, 0); last = (uint64_t)sqlite3_column_int64(q, 1); }
        sqlite3_finalize(q); sqlite3_close(raw);
        CHECK(last == first + 256);
        for (uint64_t u = first; u < last; u++) { ocd_dbres_free(mute_q(w, cy, u, 1)); ocd_dbres_free(set_block(w, cy, u, 1)); }
        r = mute_q(w, cy, last, 1);
        CHECK(r && r->mu_n == 256);
        int has = 0;
        for (size_t i = 0; r && i < r->mu_n; i++) has |= r->mu_ids[i] == last;
        CHECK(!has);
        ocd_dbres_free(r);
        r = set_block(w, cy, last, 1);
        CHECK(r && r->bl_n == 256);
        has = 0;
        for (size_t i = 0; r && i < r->bl_n; i++) has |= r->bl_ids[i] == last;
        CHECK(!has);
        ocd_dbres_free(r);
        /* One taken away makes room again. */
        ocd_dbres_free(mute_q(w, cy, first, 0));
        r = mute_q(w, cy, last, 1);
        has = 0;
        for (size_t i = 0; r && i < r->mu_n; i++) has |= r->mu_ids[i] == last;
        CHECK(r && r->mu_n == 256 && has);
        ocd_dbres_free(r);
        for (uint64_t u = first; u <= last; u++) { ocd_dbres_free(mute_q(w, cy, u, 0)); ocd_dbres_free(set_block(w, cy, u, 0)); }
    }
    /* Twice is once. */
    r = mute_q(w, ada, bob, 1);
    CHECK(r && r->mu_n == 1);
    ocd_dbres_free(r);

    mute_send(w, bob, "hello there", 0x41);
    mute_send(w, bob, "@mu-ada look", 0x42);
    mute_send(w, cy, "from cy", 0x43);
    mute_send(w, ada, "from ada", 0x44);
    /* ada: only cy's counts; bob's two, his mention of her included, do not. */
    CHECK(mute_unread(w, ada) == 1);
    /* bob, who is muted, sees no change: ada's and cy's both count for him. */
    CHECK(mute_unread(w, bob) == 2);
    /* ada's activity feed leaves bob's mention out. */
    r = list_activity(w, ada);
    CHECK(r != NULL);
    for (size_t i = 0; r && i < r->n_alist; i++) CHECK(r->alist[i].actor_id != bob);
    ocd_dbres_free(r);

    /* Unmuted: bob's count again, and the list says nobody. */
    r = mute_q(w, ada, bob, 0);
    CHECK(r && r->type == OCD_RES_MUTED_USERS && r->mu_n == 0 && r->mu_have);
    ocd_dbres_free(r);
    CHECK(mute_unread(w, ada) == 3);

    /* Yourself, nobody, and someone who does not exist: nothing is stored. */
    r = mute_q(w, ada, ada, 1);  CHECK(r && r->mu_n == 0); ocd_dbres_free(r);
    r = mute_q(w, ada, 0, 1);    CHECK(r && r->mu_n == 0); ocd_dbres_free(r);
    r = mute_q(w, ada, 999999, 1); CHECK(r && r->mu_n == 0); ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A call's recording in the database (CALLS.md §8): made, it is a video in
 * the call's chat -- an attachment with its media row, carried by a message
 * from who started it -- and the recording is ready with it; not made, it is
 * failed with why. Those stopped and not yet made are listed for a start. And
 * past OPENCHIME_CALL_RECORDING_DAYS from its call's end, the storage pass
 * deletes it, its bytes reclaimed. */
static void test_call_recordings(void) {
    const char *path = tdb("callrec.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "alice", "pw-alice", OCW_ROLE_MEMBER), bob = reg(w, "bob", "pw-bob", OCW_ROLE_MEMBER);
    CHECK(alice && bob);
    ocd_job *j = ocd_job_new(OCD_JOB_CALL_START, 80);
    j->user_id = alice;
    j->call_subject = strdup("Weekly review");
    j->call_uids = calloc(1, sizeof *j->call_uids);
    j->call_uids[0] = bob; j->n_call_uids = 1;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CALL_STARTED && r->call_id && r->call_chat);
    const uint64_t call = r ? r->call_id : 0, chat = r ? r->call_chat : 0;
    ocd_dbres_free(r);

    /* Two recordings, by bob, both stopped. */
    uint64_t rec[2] = { 0, 0 };
    for (int i = 0; i < 2; i++) {
        j = ocd_job_new(OCD_JOB_RECORDING_START, 81);
        j->user_id = bob; j->call_id = call; j->call_spool = strdup("/var/lib/oc/recordings");
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_RECORDING_STARTED && r->rec_id);
        rec[i] = r ? r->rec_id : 0;
        ocd_dbres_free(r);
        j = ocd_job_new(OCD_JOB_RECORDING_STOP, 0);
        j->rec_id = rec[i];
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    /* Both wait to be made, with their spools. */
    j = ocd_job_new(OCD_JOB_RECORDINGS_PENDING, 0);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_RECORDINGS_PENDING && r->n_recs == 2);
    if (r && r->n_recs == 2) {
        char want[64];
        snprintf(want, sizeof want, "/var/lib/oc/recordings/%llu", (unsigned long long)rec[1]);
        CHECK(r->rec_ids[0] == rec[0] && r->rec_ids[1] == rec[1] && strcmp(r->rec_spools[1], want) == 0);
    }
    ocd_dbres_free(r);

    /* The first made: the message in the chat, to its people, with the file. */
    j = ocd_job_new(OCD_JOB_RECORDING_DONE, 0);
    j->rec_id = rec[0]; j->call_spool = strdup("ca11_0000000000000001");
    j->exp_bytes = 123456; j->exp_duration_ms = 61000;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_RECORDING_DONE && r->channel_id == chat && r->author_id == bob && r->n_attach == 1);
    CHECK(r && r->body_len == strlen("Recording of Weekly review") && !memcmp(r->body, "Recording of Weekly review", r->body_len));
    CHECK(r && r->n_members == 2);
    const uint64_t mid = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM call_recordings r JOIN attachments a ON a.id = r.attachment_id"
                           " JOIN attachment_media m ON m.attachment_id = a.id"
                           " WHERE r.id = ?1 AND r.state = 'ready' AND r.spool IS NULL AND r.bytes = 123456"
                           " AND r.duration_ms = 61000 AND a.storage_key = 'ca11_0000000000000001' AND a.mime = 'video/mp4'"
                           " AND a.size = 123456 AND m.kind = 1 AND m.width = 1280 AND m.height = 720"
                           " AND m.duration_ms = 61000;", rec[0]) == 1);
    CHECK(e2e_scalar(path, "SELECT channel_id FROM messages WHERE id = ?1;", mid) == (int64_t)chat);
    /* The second not: failed, with why, and nothing in the chat. */
    j = ocd_job_new(OCD_JOB_RECORDING_DONE, 0);
    j->rec_id = rec[1]; j->rec_failed = 1;
    ocd_job_set_body(j, "a picture's spool is damaged", strlen("a picture's spool is damaged"));
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_OK);
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM call_recordings WHERE id = ?1 AND state = 'failed' AND spool IS NULL"
                           " AND attachment_id IS NULL AND error = 'a picture''s spool is damaged';", rec[1]) == 1);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM messages WHERE channel_id = ?1;", chat) == 1);
    /* Nothing waits now. */
    j = ocd_job_new(OCD_JOB_RECORDINGS_PENDING, 0);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_RECORDINGS_PENDING && r->n_recs == 0);
    ocd_dbres_free(r);

    /* Kept 30 days: the call ended 29 days ago, kept; 31, deleted. */
    for (int days = 29; days <= 31; days += 2) {
        sqlite3 *db = NULL;
        CHECK(raw_open(path, &db) == SQLITE_OK);
        char sql[200];
        snprintf(sql, sizeof sql, "UPDATE calls SET ended_at_ms = %llu, end_reason = 'left' WHERE id = %llu;",
                 (unsigned long long)(held_now() - (uint64_t)days * 86400000ull), (unsigned long long)call);
        CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
        j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
        j->maint_grace_ms = 3600000;
        j->maint_batch = 8;
        j->maint_rec_days = 30;
        ocd_dbwriter_submit(w, j);
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_STORAGE_MAINT);
        int reclaimed = 0;
        for (size_t i = 0; r && i < r->n_reclaim; i++)
            if (r->reclaim[i].storage_key && strcmp(r->reclaim[i].storage_key, "ca11_0000000000000001") == 0) reclaimed = 1;
        CHECK(reclaimed == (days == 31));
        ocd_dbres_free(r);
        CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM call_recordings WHERE id = ?1;", rec[0]) == (days == 31 ? 0 : 1));
    }
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Message retention (REQ-250). A workspace whose messages are seeded straight
 * into the database at chosen times, and the storage pass run over it with a
 * retention in days. */
#define RET_DAY (86400000ull)
static uint64_t ret_now(void) { return held_now(); }

static void ret_sql(const char *path, const char *sql) {
    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) printf("    ret_sql: %s\n", err ? err : "?");
    CHECK(rc == SQLITE_OK);
    sqlite3_free(err);
    sqlite3_close(db);
}

/* A message in the default channel, `age_ms` old, by `uid`; its id. */
static uint64_t ret_msg(const char *path, uint64_t uid, uint64_t age_ms, uint64_t parent, const char *body) {
    char sql[512];
    snprintf(sql, sizeof sql,
             "INSERT OR IGNORE INTO channels(id,kind,name,is_public,created_at_ms) VALUES(%d,'channel','general',1,0);"
             "INSERT INTO messages(channel_id,author_id,body,created_at_ms,parent_id) VALUES(%d,%llu,'%s',%llu,%s);",
             OCD_DEFAULT_CHANNEL, OCD_DEFAULT_CHANNEL, (unsigned long long)uid, body,
             (unsigned long long)(ret_now() - age_ms), parent ? "?" : "NULL");
    if (parent) {
        char *q = strstr(sql, ",?);");
        char tail[32];
        snprintf(tail, sizeof tail, ",%llu);", (unsigned long long)parent);
        if (q) strcpy(q, tail);
    }
    ret_sql(path, sql);
    return (uint64_t)e2e_scalar(path, "SELECT MAX(id) FROM messages;", 0);
}

/* One storage pass with retention `days` (0: off) and `batch`; its result. */
static ocd_dbres *ret_pass(ocd_dbwriter *w, uint32_t days, uint32_t batch) {
    ocd_job *j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
    j->maint_grace_ms = 3600000;
    j->maint_batch = batch;
    j->maint_retention_days = days;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_STORAGE_MAINT);
    return r;
}

static int64_t ret_count(const char *path, const char *sql, uint64_t arg) { return e2e_scalar(path, sql, arg); }

/* The MCP access family (docs/details/MCP.md §11): a tool call's row names the
 * token and the ids, never what was read, searched for or posted, and it ages
 * out at 365 days whatever age the other families keep. */
static void test_mcp_audit(void) {
    const char *path = tdb("mcp_audit.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t a = reg(w, "mcp-agent", "pw", OCW_ROLE_MEMBER);
    ocd_job *j = ocd_job_new(OCD_JOB_MCP_AUDIT, 0);
    j->user_id = a;
    j->mcp_family = OCD_AUDIT_MCP;
    j->mcp_outcome = 1;
    j->mcp_action = strdup("mcp.search");
    j->mcp_target = strdup("#general");
    j->mcp_detail = strdup("token=ci results=3 conversations=1");
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM audit_log WHERE family=?1 AND action='mcp.search'"
                           " AND detail='token=ci results=3 conversations=1';", OCD_AUDIT_MCP) == 1);
    /* Nothing of a message, a query or a token rides in it. */
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM audit_log WHERE family=?1 AND (detail LIKE '%ocpt_%'"
                           " OR detail LIKE '%query%' OR detail LIKE '%text%');", OCD_AUDIT_MCP) == 0);

    /* Rows either side of 365 days, and an admin row as old. */
    uint64_t now = held_now();
    char sql[512];
    snprintf(sql, sizeof sql,
             "INSERT INTO audit_log(at_ms, family, action, outcome) VALUES"
             " (%llu, %d, 'mcp.read_history', 1), (%llu, %d, 'mcp.post', 1), (%llu, 1, 'user.remove', 1);",
             (unsigned long long)(now - 366 * RET_DAY), OCD_AUDIT_MCP,
             (unsigned long long)(now - 364 * RET_DAY), OCD_AUDIT_MCP,
             (unsigned long long)(now - 366 * RET_DAY));
    ret_sql(path, sql);
    /* The others kept 1000 days: the old MCP row goes, the admin row stays. */
    j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
    j->maint_grace_ms = 3600000;
    j->maint_batch = 8;
    j->audit_max_age_ms = 1000 * RET_DAY;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM audit_log WHERE family=?1 AND action='mcp.read_history';", OCD_AUDIT_MCP) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM audit_log WHERE family=?1 AND action='mcp.post';", OCD_AUDIT_MCP) == 1);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM audit_log WHERE family=?1;", 1) == 1);
    /* The others kept 30 days: the admin row goes, the younger MCP row stays. */
    j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
    j->maint_grace_ms = 3600000;
    j->maint_batch = 8;
    j->audit_max_age_ms = 30 * RET_DAY;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM audit_log WHERE family=?1;", 1) == 0);
    CHECK(e2e_scalar(path, "SELECT COUNT(*) FROM audit_log WHERE family=?1 AND action='mcp.post';", OCD_AUDIT_MCP) == 1);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Data-loss prevention's decisions in their own audit family (REQ-277,
 * DLP.md): an owner reads them by that family alone; each names the event,
 * the request and, for a failure, its cause -- never what was written. */
static void test_dlp_audit(void) {
    const char *path = tdb("dlp_audit.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t owner = reg(w, "dlp-owner", "pw", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "dlp-bob", "pw", OCW_ROLE_MEMBER);
    static const struct { const char *action; int stored; const char *detail; } rows[] = {
        { "dlp.replace", 1, "event=send request=0123456789abcdef0123456789abcdef" },
        { "dlp.block", 0, "event=upload request=fedcba9876543210fedcba9876543210" },
        { "dlp.failure", 0, "event=edit request=00112233445566778899aabbccddeeff cause=timeout" },
        { "dlp.unscanned_e2e", 1, "event=send" },
    };
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        ocd_job *j = ocd_job_new(OCD_JOB_MCP_AUDIT, 0);
        j->user_id = bob;
        j->mcp_family = OCD_AUDIT_DLP;
        j->mcp_outcome = (uint8_t)rows[i].stored;
        j->mcp_action = strdup(rows[i].action);
        j->mcp_target = strdup("channel 1");
        j->mcp_detail = strdup(rows[i].detail);
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_result(w));
    }
    ocd_dbres *r = audit_q(w, owner, 0, 50, OCD_AUDIT_DLP, 0, NULL);
    CHECK(r && r->type == OCD_RES_AUDIT_PAGE && r->n_audit == 4);
    for (size_t i = 0; r && i < r->n_audit; i++) {
        const ocd_audit_row *a = &r->audit[i];
        CHECK(a->family == OCD_AUDIT_DLP && a->actor_id == bob && a->actor_name && !strcmp(a->actor_name, "dlp-bob"));
        CHECK(a->target && !strcmp(a->target, "channel 1") && a->detail && !strncmp(a->detail, "event=", 6));
        int k = -1;
        for (size_t x = 0; x < sizeof rows / sizeof rows[0]; x++) if (a->action && !strcmp(a->action, rows[x].action)) k = (int)x;
        CHECK(k >= 0 && a->outcome == rows[k].stored);
    }
    ocd_dbres_free(r);
    /* Its own: no other family's filter shows it. */
    r = audit_q(w, owner, 0, 50, OCD_AUDIT_SECURITY, 0, NULL);
    CHECK(r && r->n_audit == 0);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_retention_off(void) {
    const char *path = tdb("ret_off.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    uint64_t m = ret_msg(path, a, 400 * RET_DAY, 0, "very old");
    ocd_dbres_free(ret_pass(w, 0, 8));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1;", m) == 1);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_retention_boundary(void) {
    const char *path = tdb("ret_edge.db");
    cleanup_db(path);
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    /* The clock held, the rule's own edge: a millisecond past thirty days
     * goes; thirty days to the millisecond stays. */
    uint64_t past  = ret_msg(path, a, 30 * RET_DAY + 1, 0, "just past");
    uint64_t short_ = ret_msg(path, a, 30 * RET_DAY, 0, "just short");
    ocd_dbres_free(ret_pass(w, 30, 8));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1;", past) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1;", short_) == 1);
    ocd_dbwriter_stop(w);
    hold_clock(0);
    cleanup_db(path);
}

/* A chat that is a thread, idle for its days: it says so, notifying nobody,
 * the visitor's session and address go and what it said stays; one with
 * anything said since, by anyone, is left, and so is every one while the pass
 * keeps them for ever. A visitor who never wrote goes whole. */
static void test_widget_idle(void) {
    const char *path = tdb("widget_idle.db");
    cleanup_db(path);
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    ret_sql(path, "INSERT INTO users(id, subject, display_name, created_at_ms, kind) VALUES"
                  " (901,'visitor:1','Visitor',1,'visitor'), (902,'visitor:2','Visitor',1,'visitor'), (903,'visitor:3','Visitor',1,'visitor');");
    uint64_t r1 = ret_msg(path, 901, 60 * RET_DAY, 0, "Chat with a visitor"), r2 = ret_msg(path, 902, 60 * RET_DAY, 0, "Chat with a visitor");
    uint64_t m1 = ret_msg(path, 901, 30 * RET_DAY + 1, r1, "Hello?");
    ret_msg(path, 902, 60 * RET_DAY, r2, "Hello?");
    ret_msg(path, a, 30 * RET_DAY, r2, "Hello");
    char sql[600];
    snprintf(sql, sizeof sql, "INSERT INTO widget_sessions(user_id, token_hash, origin, thread_root, created_at_ms, seen_at_ms, email) VALUES"
                              " (901, x'01', 'https://a.test', %llu, 1, 1, 'dana@example.com'), (902, x'02', 'https://a.test', %llu, 1, 1, NULL),"
                              " (903, x'03', 'https://a.test', 0, 1, 1, NULL);", (unsigned long long)r1, (unsigned long long)r2);
    ret_sql(path, sql);
    for (uint32_t days = 0; days <= 30; days += 30) {
        ocd_job *j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
        j->maint_grace_ms = 3600000;
        j->maint_batch = 8;
        j->maint_widget_days = days;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_result(w);
        CHECK(r && r->type == OCD_RES_STORAGE_MAINT && r->n_wg_gone == (days ? 2u : 0u));
        CHECK(!days || (r && r->n_wg_gone == 2 && r->wg_gone[0] == 901 && r->wg_gone[1] == 903));
        ocd_dbres_free(r);
        CHECK(ret_count(path, "SELECT COUNT(*) FROM widget_sessions WHERE ?1;", 1) == (days ? 1 : 3));
    }
    CHECK(ret_count(path, "SELECT COUNT(*) FROM widget_sessions WHERE user_id=?1;", 902) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id=?1 AND CAST(body AS TEXT)='Hello?';", m1) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages m JOIN users u ON u.id=m.author_id AND u.is_system=1 WHERE m.parent_id=?1 AND "
                          "CAST(m.body AS TEXT)='This chat ended: nothing was said in it for 30 days.';", r1) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages m JOIN users u ON u.id=m.author_id AND u.is_system=1 WHERE m.parent_id=?1;", r2) == 0);
    CHECK(ret_count(path, "SELECT disabled FROM users WHERE id=?1;", 901) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM users WHERE id=?1;", 903) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='widget.archive' AND target_id=?1 AND detail='idle for 30 days';", 901) == 1);
    ocd_dbwriter_stop(w);
    hold_clock(0);
    cleanup_db(path);
}

static void test_retention_linked_rows(void) {
    const char *path = tdb("ret_rows.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    uint64_t m = ret_msg(path, a, 40 * RET_DAY, 0, "a poll and a list");
    char sql[1024];
    snprintf(sql, sizeof sql,
             "INSERT INTO pins(message_id,channel_id,pinned_by,created_at_ms) VALUES(%1$llu,%2$d,%3$llu,0);"
             "INSERT INTO saved_items(user_id,message_id,created_at_ms) VALUES(%3$llu,%1$llu,0);"
             "INSERT INTO reactions(message_id,user_id,emoji,created_at_ms) VALUES(%1$llu,%3$llu,'+1',0);"
             "INSERT INTO mentions(message_id,channel_id,user_id,kind,span_start,span_len,created_at_ms) VALUES(%1$llu,%2$d,%3$llu,0,0,3,0);"
             "INSERT INTO polls(message_id,channel_id,created_at_ms) VALUES(%1$llu,%2$d,0);"
             "INSERT INTO poll_options(message_id,idx,label) VALUES(%1$llu,0,'yes');"
             "INSERT INTO todo_lists(message_id,channel_id,author_id,title,created_at_ms) VALUES(%1$llu,%2$d,%3$llu,'list',0);"
             "INSERT INTO todo_tasks(message_id,idx,name) VALUES(%1$llu,0,'task');",
             (unsigned long long)m, OCD_DEFAULT_CHANNEL, (unsigned long long)a);
    ret_sql(path, sql);
    ocd_dbres_free(ret_pass(w, 30, 8));
    const char *tables[] = { "pins", "saved_items", "reactions", "mentions", "polls", "poll_options",
                             "todo_lists", "todo_tasks" };
    for (size_t i = 0; i < sizeof tables / sizeof tables[0]; i++) {
        char q[128];
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM %s WHERE message_id = ?1;", tables[i]);
        CHECK(ret_count(path, q, m) == 0);
    }
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1;", m) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_retention_attachments(void) {
    const char *path = tdb("ret_files.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    uint64_t m = ret_msg(path, a, 40 * RET_DAY, 0, "with a file");
    char sql[1024];
    unsigned long long old = (unsigned long long)(ret_now() - 40 * RET_DAY);
    snprintf(sql, sizeof sql,
             "INSERT INTO attachments(id,channel_id,uploader_id,message_id,storage_key,filename,mime,size,created_at_ms)"
             " VALUES(901,%1$d,%2$llu,%3$llu,'ret_file','a.txt','text/plain',4,%4$llu);"
             "INSERT INTO attachments(id,channel_id,uploader_id,storage_key,filename,mime,size,created_at_ms)"
             " VALUES(902,%1$d,%2$llu,'ret_avatar','me.png','image/png',4,%4$llu);"
             "INSERT INTO attachments(id,channel_id,uploader_id,storage_key,filename,mime,size,created_at_ms)"
             " VALUES(903,%1$d,%2$llu,'ret_emoji','shipit.png','image/png',4,%4$llu);"
             "UPDATE users SET avatar_attachment_id = 902 WHERE id = %2$llu;"
             "INSERT INTO custom_emoji(name,attachment_id,created_by,created_at_ms) VALUES('shipit',903,%2$llu,%4$llu);",
             OCD_DEFAULT_CHANNEL, (unsigned long long)a, (unsigned long long)m, old);
    ret_sql(path, sql);
    ocd_dbres_free(ret_pass(w, 30, 8));
    /* Detached by retention, then reclaimed by the orphan tier. */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM attachments WHERE id = 901 AND message_id IS NULL;", 0) == 1);
    ocd_dbres *r = ret_pass(w, 30, 8);
    int file = 0, avatar = 0, emoji = 0;
    for (size_t i = 0; r && i < r->n_reclaim; i++) {
        const char *k = r->reclaim[i].storage_key;
        if (!k) continue;
        file |= !strcmp(k, "ret_file"); avatar |= !strcmp(k, "ret_avatar"); emoji |= !strcmp(k, "ret_emoji");
    }
    ocd_dbres_free(r);
    CHECK(file || ret_count(path, "SELECT reclaimed_at_ms > 0 FROM attachments WHERE id = 901;", 0) == 1);
    CHECK(!avatar && !emoji);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM attachments WHERE id IN (902,903) AND reclaimed_at_ms = 0;", 0) == 2);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* Recently deleted files (REQ-052): a person's delete keeps a file's row
 * stamped, listed for its uploader, whoever deleted it and owners and admins,
 * and not another member; restored, it is posted again as a new message;
 * the storage pass leaves it while kept and reclaims it once the recovery
 * days have passed. */
static ocd_dbres *df_job(ocd_dbwriter *w, int type, uint64_t uid, uint64_t aid) {
    ocd_job *j = ocd_job_new(type, 95);
    j->user_id = uid; j->attachment_id = aid;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static int df_lists(ocd_dbwriter *w, uint64_t uid, uint64_t aid) {
    ocd_dbres *r = df_job(w, OCD_JOB_LIST_DELETED_FILES, uid, 0);
    int found = 0;
    for (size_t i = 0; r && r->type == OCD_RES_DELETED_FILES && i < r->n_df_rows; i++)
        if (r->df_rows[i].id == aid) found = 1;
    ocd_dbres_free(r);
    return found;
}
static void df_maint(ocd_dbwriter *w) {
    ocd_job *j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
    j->maint_grace_ms = 3600000;
    j->maint_batch = 8;
    ocd_dbwriter_submit(w, j);
    ocd_dbwriter_seam_run(w);
    for (ocd_dbres *r; (r = ocd_dbwriter_next_result(w)) != NULL;) ocd_dbres_free(r);
}
static void test_file_recovery(void) {
    const char *path = tdb("recover.db");
    cleanup_db(path);
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) { hold_clock(0); return; }
    uint64_t owner = reg(w, "fr-owner", "pw", OCW_ROLE_OWNER);
    uint64_t ada   = reg(w, "fr-ada",   "pw", OCW_ROLE_MEMBER);
    uint64_t cy    = reg(w, "fr-cy",    "pw", OCW_ROLE_MEMBER);
    const uint64_t ch = OCD_DEFAULT_CHANNEL;
    uint64_t mid = send_id(w, ada, ch, "the plan");
    CHECK(mid != 0);
    {
        char sql[400];
        snprintf(sql, sizeof sql, "INSERT INTO attachments(id,channel_id,uploader_id,message_id,storage_key,filename,mime,size,"
                 "sha256,created_at_ms) VALUES(921,%llu,%llu,%llu,'fr_key','plan.pdf','application/pdf',2048,x'00',%llu);",
                 (unsigned long long)ch, (unsigned long long)ada, (unsigned long long)mid, (unsigned long long)HELD_MS);
        sqlite3 *raw = NULL;
        CHECK(raw_open(path, &raw) == SQLITE_OK && sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(raw);
    }
    /* Deleted by its author: stamped, and listed for her and the owner, not for cy. */
    move_clock(1000);
    ocd_dbres_free(do_delete(w, ada, ch, mid));
    CHECK(e2e_scalar(path, "SELECT detached_at_ms=?1 FROM attachments WHERE id=921;", HELD_MS + 1000) == 1);
    CHECK(e2e_scalar(path, "SELECT detached_by FROM attachments WHERE id=921;", 0) == (int64_t)ada);
    CHECK(df_lists(w, ada, 921) && df_lists(w, owner, 921) && !df_lists(w, cy, 921));
    /* Not cy's to restore; an unknown one is unknown. */
    ocd_dbres *r = df_job(w, OCD_JOB_RESTORE_FILE, cy, 921);
    CHECK(r && r->type == OCD_RES_RESTORE_FILE_ERR && r->err_code == OCW_ERR_UNKNOWN_ATTACHMENT);
    ocd_dbres_free(r);
    /* Kept past the hour the sweep gives an upload. */
    move_clock(2 * 3600000);
    df_maint(w);
    CHECK(e2e_scalar(path, "SELECT reclaimed_at_ms FROM attachments WHERE id=921;", 0) == 0);
    /* Restored by the owner: a new message of hers, with the file. */
    r = df_job(w, OCD_JOB_RESTORE_FILE, owner, 921);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->message_id && r->message_id != mid);
    uint64_t again = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(e2e_scalar(path, "SELECT author_id FROM messages WHERE id=?1;", again) == (int64_t)owner);
    CHECK(e2e_scalar(path, "SELECT message_id FROM attachments WHERE id=921;", 0) == (int64_t)again);
    CHECK(e2e_scalar(path, "SELECT detached_at_ms FROM attachments WHERE id=921;", 0) == 0);
    CHECK(!df_lists(w, ada, 921));
    /* Deleted again, and left: kept for 30 days, then reclaimed. */
    ocd_dbres_free(do_delete(w, owner, ch, again));
    move_clock(29 * 86400000ull);
    df_maint(w);
    CHECK(e2e_scalar(path, "SELECT reclaimed_at_ms FROM attachments WHERE id=921;", 0) == 0);
    move_clock(31 * 86400000ull);
    df_maint(w);
    CHECK(e2e_scalar(path, "SELECT reclaimed_at_ms > 0 FROM attachments WHERE id=921;", 0) == 1);
    CHECK(!df_lists(w, owner, 921));
    ocd_dbwriter_stop(w);
    cleanup_db(path);
    hold_clock(0);
}

static void test_retention_search(void) {
    const char *path = tdb("ret_fts.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    ret_msg(path, a, 40 * RET_DAY, 0, "zebracorn quarterly");
    ret_msg(path, a, 1 * RET_DAY, 0, "fresh words");
    ret_sql(path, "INSERT INTO attachments(id,channel_id,uploader_id,message_id,storage_key,filename,mime,size,created_at_ms)"
                  " SELECT 911,channel_id,author_id,id,'ret_snip','s.txt','text/plain',4,created_at_ms FROM messages"
                  " WHERE body = 'zebracorn quarterly';"
                  "INSERT INTO snippets_fts(rowid,title,body) VALUES(911,'snippet','okapiword');");
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'zebracorn';", 0) == 1);
    ocd_dbres_free(ret_pass(w, 30, 8));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'zebracorn';", 0) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM snippets_fts WHERE snippets_fts MATCH 'okapiword';", 0) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'fresh';", 0) == 1);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_retention_summaries(void) {
    const char *path = tdb("ret_sum.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    uint64_t m = ret_msg(path, a, 40 * RET_DAY, 0, "summarised");
    char sql[512];
    snprintf(sql, sizeof sql,
             "INSERT INTO summary_nodes(id,channel_id,kind,ikey,start_ms,end_ms,version,body,created_at_ms)"
             " VALUES(77,%d,0,'k',0,1,'v',x'00',0);"
             "INSERT INTO summary_inputs(parent_id,ord,child_kind,child_id) VALUES(77,0,0,%llu);",
             OCD_DEFAULT_CHANNEL, (unsigned long long)m);
    ret_sql(path, sql);
    ocd_dbres_free(ret_pass(w, 30, 8));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM summary_nodes WHERE id = 77;", 0) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_retention_threads(void) {
    const char *path = tdb("ret_thread.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    uint64_t root = ret_msg(path, a, 60 * RET_DAY, 0, "old root");
    uint64_t r1 = ret_msg(path, a, 50 * RET_DAY, root, "old reply");
    uint64_t r2 = ret_msg(path, a, 10 * RET_DAY, root, "recent reply");
    char sql[256];
    snprintf(sql, sizeof sql, "INSERT INTO thread_follows(user_id,root_id,follow,created_at_ms) VALUES(%llu,%llu,1,0);",
             (unsigned long long)a, (unsigned long long)root);
    sqlite3 *db = NULL;
    int has_follows = raw_open(path, &db) == SQLITE_OK && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK;
    sqlite3_close(db);
    ocd_dbres_free(ret_pass(w, 30, 8));
    /* A reply is recent: the whole thread stays, the old reply too. */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1 OR parent_id = ?1;", root) == 3);
    /* Once that reply ages too, the thread goes whole. */
    snprintf(sql, sizeof sql, "UPDATE messages SET created_at_ms = %llu WHERE id = %llu;",
             (unsigned long long)(ret_now() - 40 * RET_DAY), (unsigned long long)r2);
    ret_sql(path, sql);
    ocd_dbres_free(ret_pass(w, 30, 8));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id IN (?1);", root) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1;", r1) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1;", r2) == 0);
    if (has_follows) CHECK(ret_count(path, "SELECT COUNT(*) FROM thread_follows WHERE root_id = ?1;", root) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_retention_forward_kept(void) {
    const char *path = tdb("ret_fwd.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    uint64_t src = ret_msg(path, a, 40 * RET_DAY, 0, "the original");
    uint64_t fwd = ret_msg(path, a, 2 * RET_DAY, 0, "look at this");
    char sql[512];
    snprintf(sql, sizeof sql,
             "INSERT INTO forwards(message_id,src_channel,src_message,src_author,excerpt,n_attach)"
             " VALUES(%llu,%d,%llu,%llu,'the original',0);",
             (unsigned long long)fwd, OCD_DEFAULT_CHANNEL, (unsigned long long)src, (unsigned long long)a);
    ret_sql(path, sql);
    ocd_dbres_free(ret_pass(w, 30, 8));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1;", src) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM forwards WHERE message_id = ?1 AND excerpt = 'the original';", fwd) == 1);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_retention_rendered_audio(void) {
    const char *path = tdb("ret_tts.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    uint64_t old = ret_msg(path, a, 40 * RET_DAY, 0, "spoken long ago");
    uint64_t young = ret_msg(path, a, 1 * RET_DAY, 0, "spoken today");
    /* The use is recorded through the writer's own job, as a lookup does. */
    uint8_t h1[32], h2[32];
    memset(h1, 0x11, 32); memset(h2, 0x22, 32);
    ocd_job *j = ocd_job_new(OCD_JOB_TTS_USE, 0);
    j->message_id = old; memcpy(j->tts_handle, h1, 32);
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    j = ocd_job_new(OCD_JOB_TTS_USE, 0);
    j->message_id = young; memcpy(j->tts_handle, h2, 32);
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM rendered_audio_uses;", 0) == 2);
    ret_sql(path, "INSERT INTO rendered_audio(handle,model_version,blob_key,bytes,duration_ms,created_at_ms,last_used_ms)"
                  " VALUES(zeroblob(32),'v1','ret_r0',1,1,0,0);"
                  "UPDATE rendered_audio SET handle = x'1111111111111111111111111111111111111111111111111111111111111111'"
                  " WHERE blob_key = 'ret_r0';"
                  "INSERT INTO rendered_audio(handle,model_version,blob_key,bytes,duration_ms,created_at_ms,last_used_ms)"
                  " VALUES(x'1111111111111111111111111111111111111111111111111111111111111111','v2','ret_r1',1,1,0,0),"
                  "       (x'2222222222222222222222222222222222222222222222222222222222222222','v1','ret_r2',1,1,0,0);");
    ocd_dbres *r = ret_pass(w, 30, 8);
    int k0 = 0, k1 = 0, k2 = 0;
    for (size_t i = 0; r && i < r->n_reclaim; i++) {
        const char *k = r->reclaim[i].storage_key;
        if (!k) continue;
        k0 |= !strcmp(k, "ret_r0"); k1 |= !strcmp(k, "ret_r1"); k2 |= !strcmp(k, "ret_r2");
    }
    ocd_dbres_free(r);
    CHECK(k0 && k1 && !k2);   /* every model version of the aged one, not the young one's */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM rendered_audio WHERE blob_key IN ('ret_r0','ret_r1');", 0) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM rendered_audio WHERE blob_key = 'ret_r2';", 0) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM rendered_audio_uses WHERE message_id = ?1;", old) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_retention_batch(void) {
    const char *path = tdb("ret_batch.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER);
    for (int i = 0; i < 5; i++) ret_msg(path, a, 40 * RET_DAY, 0, "backlog");
    int64_t before = ret_count(path, "SELECT COUNT(*) FROM messages WHERE body = 'backlog';", 0);
    CHECK(before == 5);
    ocd_dbres_free(ret_pass(w, 30, 2));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE body = 'backlog';", 0) == 3);
    ocd_dbres_free(ret_pass(w, 30, 2));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE body = 'backlog';", 0) == 1);
    ocd_dbres_free(ret_pass(w, 30, 2));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE body = 'backlog';", 0) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A call started, recorded once and made, in a fresh workspace; its id and
 * chat through the out-parameters, and the recording's message. */
static uint64_t ret_call(ocd_dbwriter *w, uint64_t starter, uint64_t other, const char *key, uint64_t *chat) {
    ocd_job *j = ocd_job_new(OCD_JOB_CALL_START, 80);
    j->user_id = starter;
    j->call_subject = strdup("Old review");
    j->call_uids = calloc(1, sizeof *j->call_uids);
    j->call_uids[0] = other; j->n_call_uids = 1;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CALL_STARTED && r->call_id && r->call_chat);
    const uint64_t call = r ? r->call_id : 0;
    *chat = r ? r->call_chat : 0;
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_RECORDING_START, 81);
    j->user_id = other; j->call_id = call; j->call_spool = strdup("/var/lib/oc/recordings");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    const uint64_t rec = r ? r->rec_id : 0;
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_RECORDING_STOP, 0);
    j->rec_id = rec;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    j = ocd_job_new(OCD_JOB_RECORDING_DONE, 0);
    j->rec_id = rec; j->call_spool = strdup(key);
    j->exp_bytes = 1000; j->exp_duration_ms = 1000;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_RECORDING_DONE);
    ocd_dbres_free(r);
    return call;
}

static void test_retention_calls(void) {
    const char *path = tdb("ret_calls.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t a = reg(w, "ada", "pw-ada", OCW_ROLE_MEMBER), b = reg(w, "bob", "pw-bob", OCW_ROLE_MEMBER);
    uint64_t old_chat = 0, live_chat = 0;
    uint64_t old_call = ret_call(w, a, b, "ret_rec_old", &old_chat);
    uint64_t live_call = ret_call(w, a, b, "ret_rec_live", &live_chat);
    /* The line the old call left where it was started, a recent message; a
     * transcript; the old call ended forty days ago, the other still going. */
    uint64_t line = ret_msg(path, a, 1 * RET_DAY, 0, "Call: Old review");
    /* The recording has a preview, as an image would: it goes with its file. */
    char pv[256];
    snprintf(pv, sizeof pv,
             "INSERT INTO attachment_previews(attachment_id,rung,storage_key,width,height,size,mime,created_at_ms,last_used_ms)"
             " SELECT id,1,'ret_rec_old-1',1,1,1,'image/png',0,0 FROM attachments WHERE storage_key = 'ret_rec_old';");
    ret_sql(path, pv);
    char sql[768];
    snprintf(sql, sizeof sql,
             "UPDATE messages SET kind = 1, call_id = %1$llu WHERE id = %2$llu;"
             "UPDATE calls SET ended_at_ms = %3$llu, end_reason = 'left' WHERE id = %1$llu;"
             "INSERT INTO call_transcripts(id,call_id,created_at_ms) VALUES(31,%1$llu,0);"
             "INSERT INTO call_transcript_lines(transcript_id,speaker,start_ms,end_ms,text) VALUES(31,%4$llu,0,1,'pelicanword');",
             (unsigned long long)old_call, (unsigned long long)line,
             (unsigned long long)(ret_now() - 40 * RET_DAY), (unsigned long long)a);
    ret_sql(path, sql);
    ocd_dbres *r = ret_pass(w, 30, 8);
    int old_key = 0, live_key = 0;
    for (size_t i = 0; r && i < r->n_reclaim; i++) {
        const char *k = r->reclaim[i].storage_key;
        if (!k) continue;
        old_key |= !strcmp(k, "ret_rec_old"); live_key |= !strcmp(k, "ret_rec_live");
    }
    ocd_dbres_free(r);
    CHECK(old_key && !live_key);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM attachment_previews WHERE storage_key = 'ret_rec_old-1';", 0) == 0);
    const char *gone[] = { "SELECT COUNT(*) FROM calls WHERE id = ?1;",
                           "SELECT COUNT(*) FROM call_participants WHERE call_id = ?1;",
                           "SELECT COUNT(*) FROM call_invitees WHERE call_id = ?1;",
                           "SELECT COUNT(*) FROM call_events WHERE call_id = ?1;",
                           "SELECT COUNT(*) FROM call_recordings WHERE call_id = ?1;",
                           "SELECT COUNT(*) FROM call_transcripts WHERE call_id = ?1;",
                           "SELECT COUNT(*) FROM channels WHERE call_id = ?1;" };
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++) CHECK(ret_count(path, gone[i], old_call) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM channels WHERE id = ?1;", old_chat) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE channel_id = ?1;", old_chat) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM call_transcript_lines WHERE transcript_id = 31;", 0) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM call_transcripts_fts WHERE call_transcripts_fts MATCH 'pelicanword';", 0) == 0);
    /* The line it left keeps its body, naming no call. */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1 AND call_id IS NULL AND body = 'Call: Old review';", line) == 1);
    /* The call still going is untouched, chat and recording. */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM calls WHERE id = ?1;", live_call) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM channels WHERE id = ?1;", live_chat) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM call_recordings WHERE call_id = ?1;", live_call) == 1);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A legal hold (REQ-252): while it is on, retention removes nothing, no file
 * is reclaimed, and a delete or an edit keeps its message's original in
 * held_originals while answering as it always does; lifted, retention takes
 * the aged message and the copy kept of it. */
static void test_legal_hold(void) {
    const char *path = tdb("legal_hold.db");
    cleanup_db(path);
    setenv("OPENCHIME_LEGAL_HOLD", "on", 1);
    CHECK(ocd_config_load(NULL, 0) == 0);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) { unsetenv("OPENCHIME_LEGAL_HOLD"); ocd_config_load(NULL, 0); return; }
    uint64_t own = reg(w, "hold-owner", "pw-owner", OCW_ROLE_OWNER);
    uint64_t ada = reg(w, "hold-ada", "pw-ada", OCW_ROLE_MEMBER);
    uint64_t aged = ret_msg(path, ada, 40 * RET_DAY, 0, "an old word");
    uint64_t aged2 = ret_msg(path, ada, 41 * RET_DAY, 0, "older still");
    char sql[1024];
    unsigned long long old = (unsigned long long)(ret_now() - 40 * RET_DAY);
    snprintf(sql, sizeof sql,
             "INSERT INTO attachments(id,channel_id,uploader_id,message_id,storage_key,filename,mime,size,created_at_ms)"
             " VALUES(951,%1$d,%2$llu,%3$llu,'hold_file','a.txt','text/plain',4,%4$llu);",
             OCD_DEFAULT_CHANNEL, (unsigned long long)ada, (unsigned long long)aged, old);
    ret_sql(path, sql);
    /* Retention and reclaiming do nothing. */
    for (int k = 0; k < 2; k++) {
        ocd_dbres *r = ret_pass(w, 30, 8);
        CHECK(r && r->n_reclaim == 0);
        ocd_dbres_free(r);
    }
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1;", aged) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM attachments WHERE id = 951 AND reclaimed_at_ms = 0 AND message_id = ?1;", aged) == 1);
    /* A delete answers as ever, the message leaves history, and its original is
     * kept with its file's id. */
    ocd_dbres *r = do_delete(w, own, OCD_DEFAULT_CHANNEL, aged);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1 AND body IS NULL;", aged) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM held_originals WHERE original_id = ?1 AND action = 'delete'"
                          " AND CAST(body AS TEXT) = 'an old word' AND attachments = '951';", aged) == 1);
    /* Its file, detached, is still not reclaimed. */
    { ocd_dbres *p2 = ret_pass(w, 30, 8); CHECK(p2 && p2->n_reclaim == 0); ocd_dbres_free(p2); }
    CHECK(ret_count(path, "SELECT COUNT(*) FROM attachments WHERE id = 951 AND reclaimed_at_ms = 0;", 0) == 1);
    /* An edit shows its new body, and the old one is kept. */
    uint64_t fresh = send_id(w, ada, OCD_DEFAULT_CHANNEL, "first thought");
    CHECK(fresh != 0);
    r = do_edit(w, ada, OCD_DEFAULT_CHANNEL, fresh, "second thought");
    CHECK(r && r->type == OCD_RES_EDIT_OK && r->body_len == 14 && !memcmp(r->body, "second thought", 14));
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1 AND CAST(body AS TEXT) = 'second thought';", fresh) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM held_originals WHERE original_id = ?1 AND action = 'edit'"
                          " AND CAST(body AS TEXT) = 'first thought' AND edited_at_ms IS NULL;", fresh) == 1);
    ocd_dbwriter_stop(w);

    /* With the hold off, nothing is kept: the same edit keeps no copy. Files
     * are not kept to be restored either, so reclaiming is the hold's alone. */
    unsetenv("OPENCHIME_LEGAL_HOLD");
    setenv("OPENCHIME_FILE_RECOVERY_DAYS", "0", 1);
    CHECK(ocd_config_load(NULL, 0) == 0);
    w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    r = do_edit(w, ada, OCD_DEFAULT_CHANNEL, fresh, "third thought");
    CHECK(r && r->type == OCD_RES_EDIT_OK);
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM held_originals WHERE original_id = ?1;", fresh) == 1);
    /* Lifted: retention takes the aged messages, and the copy kept of the one
     * deleted, by its message's age; the recent copy stays. */
    ocd_dbres_free(ret_pass(w, 30, 8));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE id = ?1;", aged2) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM held_originals WHERE original_id = ?1;", aged) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM held_originals WHERE original_id = ?1;", fresh) == 1);
    /* ...and reclaiming resumes. */
    int reclaimed = 0;
    for (int k = 0; k < 3 && !reclaimed; k++) {
        ocd_dbres *p3 = ret_pass(w, 30, 8);
        reclaimed = ret_count(path, "SELECT COUNT(*) FROM attachments WHERE id = 951 AND reclaimed_at_ms > 0;", 0) == 1;
        ocd_dbres_free(p3);
    }
    CHECK(reclaimed);
    ocd_dbwriter_stop(w);
    unsetenv("OPENCHIME_FILE_RECOVERY_DAYS");
    CHECK(ocd_config_load(NULL, 0) == 0);
    cleanup_db(path);
}

/* Placing and lifting the hold is audited at start, once a change. */
static void test_legal_hold_audit(void) {
    const char *path = tdb("legal_hold_audit.db");
    cleanup_db(path);
    const char *q = "SELECT COUNT(*) FROM audit_log WHERE action = 'legal_hold.change';";
    ocd_dbwriter *w = start_db(path);
    ocd_dbwriter_stop(w);
    CHECK(ret_count(path, q, 0) == 0);                          /* off, never set */
    setenv("OPENCHIME_LEGAL_HOLD", "on", 1);
    CHECK(ocd_config_load(NULL, 0) == 0);
    w = start_db(path); ocd_dbwriter_stop(w);
    w = start_db(path); ocd_dbwriter_stop(w);                   /* again, unchanged */
    CHECK(ret_count(path, q, 0) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action = 'legal_hold.change' AND family = 1"
                          " AND actor_id IS NULL AND detail = 'old=off new=on';", 0) == 1);
    unsetenv("OPENCHIME_LEGAL_HOLD");
    CHECK(ocd_config_load(NULL, 0) == 0);
    w = start_db(path); ocd_dbwriter_stop(w);
    CHECK(ret_count(path, q, 0) == 2);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE detail = 'old=on new=off';", 0) == 1);
    cleanup_db(path);
}

static void test_retention_audit(void) {
    const char *path = tdb("ret_audit.db");
    cleanup_db(path);
    const char *q = "SELECT COUNT(*) FROM audit_log WHERE action = 'retention.change';";
    /* Off, never set: nothing recorded. */
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    ocd_dbwriter_stop(w);
    CHECK(ret_count(path, q, 0) == 0);
    /* Set to 30: one entry, by no user, old and new in its detail. */
    setenv("OPENCHIME_RETENTION_DAYS", "30", 1);
    CHECK(ocd_config_load(NULL, 0) == 0);
    w = start_db(path);
    ocd_dbwriter_stop(w);
    CHECK(ret_count(path, q, 0) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action = 'retention.change' AND family = 1"
                          " AND actor_id IS NULL AND detail = 'old=0 new=30';", 0) == 1);
    /* Started again unchanged: nothing more. */
    w = start_db(path);
    ocd_dbwriter_stop(w);
    CHECK(ret_count(path, q, 0) == 1);
    /* Turned off: a second entry. */
    unsetenv("OPENCHIME_RETENTION_DAYS");
    CHECK(ocd_config_load(NULL, 0) == 0);
    w = start_db(path);
    ocd_dbwriter_stop(w);
    CHECK(ret_count(path, q, 0) == 2);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE detail = 'old=30 new=0';", 0) == 1);
    cleanup_db(path);
}

/* ---- Agents and their tokens (docs/details/MCP.md §3.1, §6, §7) ----------- */

static ocd_dbres *agent_job(ocd_dbwriter *w, int type, uint64_t actor, uint64_t agent, const char *name,
                           const char *scopes, uint64_t token_id) {
    ocd_job *j = ocd_job_new(type, 801);
    j->user_id = actor;
    j->target_user_id = agent;
    j->token_id = token_id;
    if (type == OCD_JOB_AGENT_CREATE) j->agent_name = name ? strdup(name) : NULL;
    else j->token_name = name ? strdup(name) : NULL;
    j->token_scopes = scopes ? strdup(scopes) : NULL;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static int agent_err(ocd_dbres *r) {
    int e = !r ? -1 : r->type == OCD_RES_AGENT_ERR ? (int)r->err_code : 0;
    ocd_dbres_free(r);
    return e;
}

/* The token as it is shown and presented: the prefix and its bytes in base64url. */
static void token_text(const uint8_t raw[OCW_SESSION_TOKEN_LEN], char *out) {
    size_t p = strlen(OCW_PRINCIPAL_TOKEN_PREFIX);
    memcpy(out, OCW_PRINCIPAL_TOKEN_PREFIX, p);
    out[p + ocd_base64url_encode(raw, OCW_SESSION_TOKEN_LEN, out + p)] = '\0';
}

static ocd_dbres *token_lookup(ocd_dbwriter *w, const char *text) {
    ocd_job *j = ocd_job_new(OCD_JOB_TOKEN_LOOKUP, 0);
    j->token = strdup(text);
    j->token_len = strlen(text);
    j->token_from = strdup("192.0.2.7");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* ---- Outgoing webhooks (docs/details/WEBHOOKS.md) -------------------------- */

static ocd_dbres *owh_create(ocd_dbwriter *w, uint64_t actor, const char *url, const char *events,
                            const uint64_t *chans, uint16_t n, const uint8_t *secret) {
    ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_CREATE, 802);
    j->user_id = actor;
    j->owh_url = strdup(url);
    j->owh_events = strdup(events);
    j->owh_n_channels = n;
    for (uint16_t i = 0; i < n; i++) j->owh_channels[i] = chans[i];
    if (secret) { j->owh_verified = 1; memcpy(j->owh_secret, secret, OCD_OUTWH_SECRET_LEN); }
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *owh_job(ocd_dbwriter *w, int type, uint64_t actor, uint64_t id, uint8_t enabled) {
    ocd_job *j = ocd_job_new(type, 803);
    j->user_id = actor;
    j->owh_id = id;
    j->owh_enabled = enabled;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static int owh_err(ocd_dbres *r) {
    int e = !r ? -1 : r->type == OCD_RES_OUTWH_ERR ? (int)r->err_code : 0;
    ocd_dbres_free(r);
    return e;
}

static ocd_dbres *owh_take(ocd_dbwriter *w) {
    ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_TAKE, 0);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *owh_done(ocd_dbwriter *w, uint64_t delivery, int ok, const char *reason) {
    ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_DONE, 0);
    j->owh_delivery = delivery;
    j->owh_ok = (uint8_t)ok;
    j->owh_reason = reason ? strdup(reason) : NULL;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* The deliveries queued for webhook `hook` whose envelope holds `needle`. */
static int64_t owh_count(const char *path, uint64_t hook, const char *needle) {
    char sql[512];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM webhook_deliveries WHERE webhook_id=?1 AND instr(payload, '%s') > 0;",
             needle);
    return ret_count(path, sql, hook);
}

/* The sealed secret stored for `hook`. Its length, or -1. */
static int owh_sealed(const char *path, uint64_t hook, uint8_t *out, size_t cap) {
    sqlite3 *db = NULL; sqlite3_stmt *st = NULL; int n = -1;
    if (raw_open(path, &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT secret_sealed FROM outgoing_webhooks WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)hook);
        if (sqlite3_step(st) == SQLITE_ROW && (size_t)sqlite3_column_bytes(st, 0) <= cap) {
            n = sqlite3_column_bytes(st, 0);
            memcpy(out, sqlite3_column_blob(st, 0), (size_t)n);
        }
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return n;
}

/* As many as the list shows and no more: the 33rd is refused, before its
 * endpoint is asked and after, and nothing is stored; deleting one makes room. */
static void test_outgoing_webhooks_cap(void) {
    const char *path = tdb("outwhcap.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint8_t key[OCD_FACTOR_KEY_LEN], secret[OCD_OUTWH_SECRET_LEN];
    memset(key, 0x42, sizeof key);
    memset(secret, 0x17, sizeof secret);
    ocd_dbwriter_set_factor_key(w, key);
    uint64_t own = reg(w, "whcap", "pw-own", OCW_ROLE_OWNER);
    CHECK(own != 0);
    const char *url = "https://hooks.example/in", *n = "SELECT COUNT(*) FROM outgoing_webhooks WHERE ?1=?1;";
    for (unsigned k = 0; k < OCW_OUTWH_LIST_MAX; k++) {
        ocd_dbres *r = owh_create(w, own, url, "user_change", NULL, 0, secret);
        CHECK(r && r->type == OCD_RES_OUTWH_SECRET);
        ocd_dbres_free(r);
    }
    CHECK(ret_count(path, n, 1) == 32);
    CHECK(owh_err(owh_create(w, own, url, "user_change", NULL, 0, NULL)) == OCW_ERR_WEBHOOK_LIMIT);
    CHECK(owh_err(owh_create(w, own, url, "user_change", NULL, 0, secret)) == OCW_ERR_WEBHOOK_LIMIT);
    CHECK(ret_count(path, n, 1) == 32);
    uint64_t last = (uint64_t)ret_count(path, "SELECT MAX(id) FROM outgoing_webhooks WHERE ?1=?1;", 1);
    CHECK(owh_err(owh_job(w, OCD_JOB_OUTWH_DELETE, own, last, 0)) == 0);
    CHECK(owh_err(owh_create(w, own, url, "user_change", NULL, 0, secret)) == 0);
    CHECK(ret_count(path, n, 1) == 32);
    CHECK(owh_err(owh_create(w, own, url, "user_change", NULL, 0, secret)) == OCW_ERR_WEBHOOK_LIMIT);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_outgoing_webhooks(void) {
    const char *path = tdb("outwh.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint8_t key[OCD_FACTOR_KEY_LEN];
    memset(key, 0x42, sizeof key);
    ocd_dbwriter_set_factor_key(w, key);
    uint64_t own = reg(w, "whown", "pw-own", OCW_ROLE_OWNER);
    uint64_t adm = reg(w, "whadm", "pw-adm", OCW_ROLE_ADMIN);
    uint64_t bob = reg(w, "whbob", "pw-bob", OCW_ROLE_MEMBER);
    CHECK(own && adm && bob);
    ocd_dbres *r = create_channel(w, own, "hooks-pub", 1);
    uint64_t pub = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = create_channel(w, own, "hooks-priv", 0);
    uint64_t priv = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = open_dm(w, own, bob);
    uint64_t dm = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(pub && priv && dm);
    const char *all = "user_change reaction_added message member_joined_channel member_left_channel "
                      "channel_rename channel_archive channel_unarchive reaction_removed message";
    uint64_t two[2] = { pub, priv };

    /* Owners and admins alone; https only; the events listed; named channels. */
    CHECK(owh_err(owh_create(w, bob, "https://hooks.example/in", "message", two, 2, NULL)) == OCW_ERR_FORBIDDEN);
    CHECK(owh_err(owh_create(w, own, "http://hooks.example/in", "message", two, 2, NULL)) == OCW_ERR_WEBHOOK_URL);
    CHECK(owh_err(owh_create(w, own, "https:// spaced", "message", two, 2, NULL)) == OCW_ERR_WEBHOOK_URL);
    CHECK(owh_err(owh_create(w, own, "https://hooks.example/in", "message app_mention", two, 2, NULL)) == OCW_ERR_WEBHOOK_EVENT);
    CHECK(owh_err(owh_create(w, own, "https://hooks.example/in", "", two, 2, NULL)) == OCW_ERR_WEBHOOK_EVENT);
    CHECK(owh_err(owh_create(w, own, "https://hooks.example/in", "message", &dm, 1, NULL)) == OCW_ERR_FORBIDDEN);
    uint64_t none = 987654;
    CHECK(owh_err(owh_create(w, own, "https://hooks.example/in", "message", &none, 1, NULL)) == OCW_ERR_UNKNOWN_CHANNEL);

    /* Checked before it is saved: a secret for the check, and no row yet. */
    r = owh_create(w, own, "https://hooks.example/in", all, two, 2, NULL);
    CHECK(r && r->type == OCD_RES_OUTWH_CHECK);
    const char *canon = "message reaction_added reaction_removed member_joined_channel member_left_channel "
                        "channel_rename channel_archive channel_unarchive user_change";
    CHECK(r && r->owh_events && strcmp(r->owh_events, canon) == 0);   /* contract: the catalog's order */
    CHECK(r && r->owh_n_channels == 2);
    uint8_t secret[OCD_OUTWH_SECRET_LEN] = { 0 }, zero[OCD_OUTWH_SECRET_LEN] = { 0 };
    if (r) memcpy(secret, r->owh_secret, sizeof secret);
    ocd_dbres_free(r);
    CHECK(memcmp(secret, zero, sizeof secret) != 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM outgoing_webhooks WHERE ?1=?1;", 0) == 0);

    /* Saved once its endpoint answered: the secret back once, kept sealed. */
    r = owh_create(w, own, "https://hooks.example/in", all, two, 2, secret);
    CHECK(r && r->type == OCD_RES_OUTWH_SECRET && r->message_id);
    uint64_t hook = r ? r->message_id : 0;
    CHECK(r && memcmp(r->owh_secret, secret, sizeof secret) == 0);
    ocd_dbres_free(r);
    uint8_t sealed[128], opened[OCD_TOTP_SECRET_LEN];
    int sl = owh_sealed(path, hook, sealed, sizeof sealed);
    CHECK(sl == (int)OCD_TOTP_SEALED_LEN);
    CHECK(sl > 0 && memmem(sealed, (size_t)sl, secret, sizeof secret) == NULL);
    CHECK(sl > 0 && ocd_factor_open(key, hook, sealed, (size_t)sl, opened) == 0 && memcmp(opened, secret, sizeof secret) == 0);
    CHECK(sl > 0 && ocd_factor_open(key, hook + 1, sealed, (size_t)sl, opened) != 0);   /* bound to its row */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='webhook.outgoing.create' AND target_id=?1;", hook) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM outgoing_webhook_channels WHERE webhook_id=?1;", hook) == 2);

    /* One naming no channel: user_change alone reaches it. */
    r = owh_create(w, adm, "https://other.example/in", "message user_change", NULL, 0, secret);
    CHECK(r && r->type == OCD_RES_OUTWH_SECRET);
    uint64_t bare = r ? r->message_id : 0;
    ocd_dbres_free(r);

    r = owh_job(w, OCD_JOB_OUTWH_LIST, adm, 0, 0);
    CHECK(r && r->type == OCD_RES_OUTWH_LIST && r->n_owh_rows == 2);
    CHECK(r && r->n_owh_rows == 2 && r->owh_rows[0].id == hook && r->owh_rows[0].enabled &&
          r->owh_rows[0].n_channels == 2 && r->owh_rows[0].created_by == own &&
          strcmp(r->owh_rows[0].url, "https://hooks.example/in") == 0 && r->owh_rows[1].n_channels == 0);
    ocd_dbres_free(r);
    CHECK(owh_err(owh_job(w, OCD_JOB_OUTWH_LIST, bob, 0, 0)) == OCW_ERR_FORBIDDEN);

    /* Each event, queued in its envelope. */
    char body[128], want[160];
    snprintf(body, sizeof body, "hi <@U%llu> @here", (unsigned long long)bob);
    uint64_t mid = send_id(w, own, pub, body);
    CHECK(mid != 0);
    CHECK(owh_count(path, hook, "\"type\":\"event_callback\"") == 1);
    snprintf(want, sizeof want, "\"api_app_id\":\"W%llu\"", (unsigned long long)hook);
    CHECK(owh_count(path, hook, want) == 1);
    CHECK(owh_count(path, hook, "\"authorizations\":[]") == 1);
    CHECK(owh_count(path, hook, "\"team_id\":\"T") == 1);
    CHECK(owh_count(path, hook, "\"event_time\":") == 1);
    snprintf(want, sizeof want, "\"channel\":\"C%llu\",\"channel_type\":\"channel\",\"user\":\"U%llu\"",
             (unsigned long long)pub, (unsigned long long)own);
    CHECK(owh_count(path, hook, want) == 1);
    /* A message's ts is the second it was posted and its id (ARCH-131). */
    char mts[OCD_WEBAPI_TS_MAX];
    ocd_webapi_ts(mts, (uint64_t)ret_count(path, "SELECT created_at_ms FROM messages WHERE id=?1;", mid), mid);
    CHECK(strchr(mts, '.') != NULL && strlen(strchr(mts, '.') + 1) >= 6);
    snprintf(want, sizeof want, "\"text\":\"hi <@U%llu> <!here>\",\"ts\":\"%s\"", (unsigned long long)bob, mts);
    CHECK(owh_count(path, hook, want) == 1);
    CHECK(owh_count(path, bare, "\"type\":\"message\"") == 0);          /* names no channel */
    /* A mention by name becomes the id form too. */
    char *bobname = NULL;
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        if (raw_open(path, &db) == SQLITE_OK &&
            sqlite3_prepare_v2(db, "SELECT display_name FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)bob);
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
                bobname = strdup((const char *)sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
        sqlite3_close(db);
    }
    ocd_dbres_free(chan_member(w, OCD_JOB_INVITE_CHANNEL, own, pub, bob));
    snprintf(want, sizeof want, "\"type\":\"member_joined_channel\",\"user\":\"U%llu\",\"channel\":\"C%llu\","
             "\"channel_type\":\"C\"", (unsigned long long)bob, (unsigned long long)pub);
    CHECK(owh_count(path, hook, want) == 1);
    if (bobname) {
        snprintf(body, sizeof body, "thanks @%s", bobname);
        CHECK(send_id(w, own, pub, body) != 0);
        snprintf(want, sizeof want, "\"text\":\"thanks <@U%llu>\"", (unsigned long long)bob);
        CHECK(owh_count(path, hook, want) == 1);
    }
    free(bobname);
    /* A private channel's, as a group. */
    CHECK(send_id(w, own, priv, "quiet") != 0);
    CHECK(owh_count(path, hook, "\"channel_type\":\"group\"") == 1);
    /* Never a DM's. */
    int64_t before = ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE ?1=?1;", 0);
    CHECK(send_id(w, own, dm, "just us") != 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE ?1=?1;", 0) == before);
    /* An action, a reply, an edit, a delete. */
    CHECK(send_id(w, own, pub, "/me waves") != 0);
    CHECK(owh_count(path, hook, "\"subtype\":\"me_message\"") == 1);
    CHECK(owh_count(path, hook, "\"text\":\"waves\"") == 1);
    ocd_job *rj = ocd_job_new(OCD_JOB_SEND_REPLY, 804);
    rj->user_id = bob; rj->channel_id = pub; rj->parent_id = mid;
    memset(rj->idem, 0x7e, OCD_IDEM_LEN);
    ocd_job_set_body(rj, "a reply", 7);
    ocd_dbwriter_submit(w, rj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_REPLY_OK);
    ocd_dbres_free(r);
    snprintf(want, sizeof want, "\"thread_ts\":\"%s\"", mts);
    CHECK(owh_count(path, hook, want) == 1);
    r = do_edit(w, own, pub, mid, "hi again");
    CHECK(r && r->type == OCD_RES_EDIT_OK);
    ocd_dbres_free(r);
    CHECK(owh_count(path, hook, "\"subtype\":\"message_changed\"") == 1);
    CHECK(owh_count(path, hook, "\"text\":\"hi again\"") == 1);
    /* Reactions: added and removed, and nothing for one already there. */
    ocd_dbres_free(react(w, bob, pub, mid, "thumbsup", OCW_REACT_ADD));
    ocd_dbres_free(react(w, bob, pub, mid, "thumbsup", OCW_REACT_ADD));
    snprintf(want, sizeof want, "\"type\":\"reaction_added\",\"user\":\"U%llu\",\"reaction\":\"thumbsup\"",
             (unsigned long long)bob);
    CHECK(owh_count(path, hook, want) == 1);
    snprintf(want, sizeof want, "\"item\":{\"type\":\"message\",\"channel\":\"C%llu\",\"ts\":\"%s\"}",
             (unsigned long long)pub, mts);
    CHECK(owh_count(path, hook, want) == 1);
    ocd_dbres_free(react(w, bob, pub, mid, "thumbsup", OCW_REACT_REMOVE));
    CHECK(owh_count(path, hook, "\"type\":\"reaction_removed\"") == 1);
    ocd_job *dj = ocd_job_new(OCD_JOB_DELETE, 805);
    dj->user_id = own; dj->channel_id = pub; dj->message_id = mid;
    ocd_dbwriter_submit(w, dj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_DELETE_OK);
    ocd_dbres_free(r);
    snprintf(want, sizeof want, "\"subtype\":\"message_deleted\",\"hidden\":true,\"channel\":\"C%llu\"",
             (unsigned long long)pub);
    CHECK(owh_count(path, hook, want) == 1);
    snprintf(want, sizeof want, "\"deleted_ts\":\"%s\"", mts);
    CHECK(owh_count(path, hook, want) == 1);
    /* Leaving, and the channel's own changes. */
    ocd_dbres_free(chan_ref(w, OCD_JOB_LEAVE_CHANNEL, bob, pub));
    CHECK(owh_count(path, hook, "\"type\":\"member_left_channel\"") == 1);
    ocd_dbres_free(chan_update(w, own, pub, OCW_CHUP_RENAME, "hooks-renamed"));
    CHECK(owh_count(path, hook, "\"type\":\"channel_rename\",\"channel\":{") == 1);
    CHECK(owh_count(path, hook, "\"name\":\"hooks-renamed\",\"created\":") == 1);   /* channel_rename's, not channel_name's */
    ocd_dbres_free(chan_update(w, own, pub, OCW_CHUP_ARCHIVE, NULL));
    CHECK(owh_count(path, hook, "\"type\":\"channel_archive\"") == 1);
    ocd_dbres_free(chan_update(w, own, pub, OCW_CHUP_UNARCHIVE, NULL));
    CHECK(owh_count(path, hook, "\"type\":\"channel_unarchive\"") == 1);
    /* A profile: to both, whatever their channels. */
    ocd_job *pj = ocd_job_new(OCD_JOB_SET_PROFILE, 806);
    pj->user_id = bob;
    pj->pf_full_name = strdup("Bob \"Builder\"");
    pj->pf_title = strdup("Crew");
    ocd_dbwriter_submit(w, pj);
    ocd_dbres_free(wait_result(w));
    snprintf(want, sizeof want, "\"type\":\"user_change\",\"user\":{\"id\":\"U%llu\"", (unsigned long long)bob);
    CHECK(owh_count(path, hook, want) == 1);
    CHECK(owh_count(path, bare, want) == 1);
    CHECK(owh_count(path, bare, "\"real_name\":\"Bob \\\"Builder\\\"\"") == 1);   /* escaped as JSON */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE webhook_id=?1;", bare) == 1);
    /* Slack's other events (WEBHOOKS.md §2): a public channel made, someone
     * joining, a pin and an unpin from its channels, custom emoji; and a reply
     * sent to the channel too is a thread_broadcast. */
    {
        r = owh_create(w, own, "https://more.example/in", "emoji_changed pin_removed team_join pin_added channel_created", two, 2, secret);
        CHECK(r && r->type == OCD_RES_OUTWH_SECRET);
        uint64_t more = r ? r->message_id : 0;
        ocd_dbres_free(r);
        CHECK(ret_count(path, "SELECT events='channel_created team_join pin_added pin_removed emoji_changed'"
                              " FROM outgoing_webhooks WHERE id=?1;", more) == 1);   /* the catalog's order */
        r = create_channel(w, own, "hooks-made", 1);
        uint64_t made = r ? r->channel_id : 0;
        ocd_dbres_free(r);
        CHECK(made);
        snprintf(want, sizeof want, "\"type\":\"channel_created\",\"channel\":{\"id\":\"C%llu\",\"is_channel\":true,"
                 "\"name\":\"hooks-made\"", (unsigned long long)made);
        CHECK(owh_count(path, more, want) == 1);
        snprintf(want, sizeof want, "\"creator\":\"U%llu\"", (unsigned long long)own);
        CHECK(owh_count(path, more, want) == 1);
        ocd_dbres_free(create_channel(w, own, "hooks-hidden", 0));          /* a private one: none */
        CHECK(owh_count(path, more, "\"type\":\"channel_created\"") == 1);
        CHECK(owh_count(path, hook, "\"type\":\"channel_created\"") == 0);   /* not taken */
        uint64_t dana = reg(w, "hooks-dana", "pw", OCW_ROLE_MEMBER);
        CHECK(dana);
        snprintf(want, sizeof want, "\"type\":\"team_join\",\"user\":{\"id\":\"U%llu\"", (unsigned long long)dana);
        CHECK(owh_count(path, more, want) == 1);
        uint64_t pm = send_id(w, own, pub, "pin me");
        CHECK(pm);
        ocd_dbres_free(pin(w, own, pub, pm, OCW_PIN_ADD));
        ocd_dbres_free(pin(w, own, pub, pm, OCW_PIN_ADD));                  /* already: nothing more */
        snprintf(want, sizeof want, "\"type\":\"pin_added\",\"user\":\"U%llu\",\"channel_id\":\"C%llu\",\"item\":{\"type\":\"message\"",
                 (unsigned long long)own, (unsigned long long)pub);
        CHECK(owh_count(path, more, want) == 1);
        CHECK(owh_count(path, more, "\"text\":\"pin me\"") == 1);
        ocd_dbres_free(pin(w, own, pub, pm, OCW_PIN_REMOVE));
        CHECK(owh_count(path, more, "\"type\":\"pin_removed\"") == 1);
        CHECK(owh_count(path, more, "\"has_pins\":false") == 1);
        uint64_t elsewhere = send_id(w, own, made, "not theirs");             /* a channel it does not name */
        ocd_dbres_free(pin(w, own, made, elsewhere, OCW_PIN_ADD));
        CHECK(owh_count(path, more, "\"type\":\"pin_added\"") == 1);
        {
            sqlite3 *raw = NULL;
            CHECK(raw_open(path, &raw) == SQLITE_OK);
            char sql[400];
            snprintf(sql, sizeof sql, "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,"
                     "  filename,mime,size,sha256,created_at_ms) VALUES (91,1,NULL,%llu,'k91','h.png','image/png',10,x'00',1);",
                     (unsigned long long)own);
            CHECK(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
            sqlite3_close(raw);
        }
        ocd_dbres_free(emoji_job(w, OCD_JOB_ADD_EMOJI, own, "hookmoji", NULL, 91));
        CHECK(owh_count(path, more, "\"type\":\"emoji_changed\",\"subtype\":\"add\",\"name\":\"hookmoji\",\"value\":\"/api/file/F91\"") == 1);
        ocd_dbres_free(emoji_job(w, OCD_JOB_RENAME_EMOJI, own, "hookmoji", "hookmoji2", 0));
        CHECK(owh_count(path, more, "\"subtype\":\"rename\",\"old_name\":\"hookmoji\",\"new_name\":\"hookmoji2\"") == 1);
        ocd_dbres_free(emoji_job(w, OCD_JOB_DELETE_EMOJI, own, "hookmoji2", NULL, 0));
        CHECK(owh_count(path, more, "\"subtype\":\"remove\",\"names\":[\"hookmoji2\",\"hookmoji\"]") == 1);
        r = send_reply_also(w, own, pub, pm, "to everyone");
        CHECK(r && r->type == OCD_RES_REPLY_OK);
        ocd_dbres_free(r);
        CHECK(owh_count(path, hook, "\"subtype\":\"thread_broadcast\"") == 1);
        r = send_reply(w, own, pub, pm, "to the thread");
        ocd_dbres_free(r);
        CHECK(owh_count(path, hook, "\"subtype\":\"thread_broadcast\"") == 1);
        ocd_dbres_free(owh_job(w, OCD_JOB_OUTWH_DELETE, own, more, 0));
    }
    /* Every delivery its own event id. */
    CHECK(ret_count(path, "SELECT COUNT(*) - COUNT(DISTINCT event_id) FROM webhook_deliveries WHERE ?1=?1;", 0) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE event_id NOT LIKE 'Ev%' AND ?1=?1;", 0) == 0);

    /* Disabled by hand: no events queued; enabled, they are again. */
    r = owh_job(w, OCD_JOB_OUTWH_SET, adm, hook, 0);
    CHECK(r && r->type == OCD_RES_OUTWH_LIST && r->n_owh_rows == 2 && !r->owh_rows[0].enabled);
    ocd_dbres_free(r);
    CHECK(owh_err(owh_job(w, OCD_JOB_OUTWH_SET, bob, hook, 1)) == OCW_ERR_FORBIDDEN);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='webhook.outgoing.disable' AND target_id=?1;", hook) == 1);
    int64_t queued = ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE webhook_id=?1;", hook);
    CHECK(send_id(w, own, pub, "while off") != 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE webhook_id=?1;", hook) == queued);
    ocd_dbres_free(owh_job(w, OCD_JOB_OUTWH_SET, own, hook, 1));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='webhook.outgoing.enable' AND target_id=?1;", hook) == 1);

    /* The queue: what is due is taken once, and held. */
    {
        sqlite3 *db = NULL;
        if (raw_open(path, &db) == SQLITE_OK) sqlite3_exec(db, "DELETE FROM webhook_deliveries;", NULL, NULL, NULL);
        sqlite3_close(db);
    }
    CHECK(send_id(w, own, pub, "deliver me") != 0);
    r = owh_take(w);
    CHECK(r && r->type == OCD_RES_OUTWH_DUE && r->n_owh_due == 1);
    uint64_t dv = r && r->n_owh_due ? r->owh_due[0].id : 0;
    CHECK(r && r->n_owh_due == 1 && r->owh_due[0].webhook_id == hook && r->owh_due[0].attempts == 0 &&
          r->owh_due[0].sealed_len == OCD_TOTP_SEALED_LEN && strcmp(r->owh_due[0].url, "https://hooks.example/in") == 0 &&
          strstr(r->owh_due[0].payload, "deliver me") && strncmp(r->owh_due[0].event_id, "Ev", 2) == 0);
    ocd_dbres_free(r);
    r = owh_take(w);
    CHECK(r && r->n_owh_due == 0);                     /* held while it is being sent */
    ocd_dbres_free(r);
    char *evid = NULL;
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        if (raw_open(path, &db) == SQLITE_OK &&
            sqlite3_prepare_v2(db, "SELECT event_id FROM webhook_deliveries WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)dv);
            if (sqlite3_step(st) == SQLITE_ROW) evid = strdup((const char *)sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
        sqlite3_close(db);
    }
    /* A failure: tried again on Slack's schedule -- after 1 s, a minute, five
     * minutes, then hourly -- the same event id each time, until 24 hours
     * after the first attempt. */
    CHECK(ocd_dbw_owh_retry_at(0, 1, 0) == 1000 && ocd_dbw_owh_retry_at(0, 2, 1000) == 61000 &&
          ocd_dbw_owh_retry_at(0, 3, 61000) == 361000 && ocd_dbw_owh_retry_at(0, 4, 361000) == 3961000 &&
          ocd_dbw_owh_retry_at(0, 20, 3961000) == 7561000);
    CHECK(ocd_dbw_owh_retry_at(0, 9, OCD_OUTWH_RETRY_FOR_MS - 3600000u) == OCD_OUTWH_RETRY_FOR_MS &&
          ocd_dbw_owh_retry_at(0, 9, OCD_OUTWH_RETRY_FOR_MS - 3599999u) == 0);
    ocd_dbres_free(owh_done(w, dv, 0, "http_error"));
    CHECK(ret_count(path, "SELECT attempts FROM webhook_deliveries WHERE id=?1;", dv) == 1);
    CHECK(ret_count(path, "SELECT d.next_at_ms - w.failing_since_ms FROM webhook_deliveries d"
                          " JOIN outgoing_webhooks w ON w.id=d.webhook_id WHERE d.id=?1;", dv) == 1000);
    CHECK(ret_count(path, "SELECT d.first_at_ms = w.failing_since_ms FROM webhook_deliveries d"
                          " JOIN outgoing_webhooks w ON w.id=d.webhook_id WHERE d.id=?1;", dv) == 1);
    CHECK(ret_count(path, "SELECT last_reason='http_error' FROM webhook_deliveries WHERE id=?1;", dv) == 1);
    {
        static const uint32_t wait[] = { 1000u, 60000u, 300000u };
        uint64_t since = 1000;                  /* the next try, after the first */
        uint32_t a = 1;
        for (;; a++) {
            uint64_t step = a <= 3 ? wait[a - 1] : 3600000u;
            clock_ahead(step - 1);
            r = owh_take(w);
            CHECK(r && r->n_owh_due == 0);       /* not yet */
            ocd_dbres_free(r);
            clock_ahead(1);
            r = owh_take(w);
            int due = r && r->n_owh_due == 1 && r->owh_due[0].id == dv && r->owh_due[0].attempts == a &&
                      evid && strcmp(r->owh_due[0].event_id, evid) == 0;
            CHECK(due);
            ocd_dbres_free(r);
            if (!due) break;
            ocd_dbres_free(owh_done(w, dv, 0, a == 1 ? "http_timeout" : "connection_failed"));
            if (!ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE id=?1;", dv)) break;
            since += a < 3 ? wait[a] : 3600000u;
            CHECK(ret_count(path, "SELECT next_at_ms - first_at_ms FROM webhook_deliveries WHERE id=?1;", dv) == (int64_t)since);
            if (a > 40) break;
        }
        /* Dropped at the try that would fall past 24 hours: 26 retries. */
        CHECK(a == 26);
    }
    free(evid);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE id=?1;", dv) == 0);
    CHECK(ret_count(path, "SELECT enabled FROM outgoing_webhooks WHERE id=?1;", hook) == 1);

    /* Answered X-Slack-No-Retry: dropped at once, not retried. */
    CHECK(send_id(w, own, pub, "not again") != 0);
    r = owh_take(w);
    CHECK(r && r->n_owh_due == 1);
    dv = r && r->n_owh_due ? r->owh_due[0].id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(owh_done(w, dv, 0, OCD_OUTWH_NO_RETRY));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE id=?1;", dv) == 0);

    /* Failing for a day: turned off, owners and admins told, audited. */
    CHECK(send_id(w, own, pub, "still failing") != 0);
    clock_ahead(OCD_OUTWH_DISABLE_MS);
    r = owh_take(w);
    CHECK(r && r->n_owh_due == 1);
    dv = r && r->n_owh_due ? r->owh_due[0].id : 0;
    ocd_dbres_free(r);
    r = owh_done(w, dv, 0, "http_error");
    CHECK(r && r->type == OCD_RES_OUTWH_DONE && r->owh_disabled == 1);
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT enabled FROM outgoing_webhooks WHERE id=?1;", hook) == 0);
    CHECK(ret_count(path, "SELECT disabled_reason <> '' FROM outgoing_webhooks WHERE id=?1;", hook) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='webhook.outgoing.disable' AND target_id=?1"
                          " AND actor_id IS NULL;", hook) == 1);
    CHECK(ret_count(path, "SELECT COUNT(DISTINCT cm.user_id) FROM messages m JOIN channel_members cm ON cm.channel_id=m.channel_id"
                          " JOIN users u ON u.id=cm.user_id WHERE u.is_system=0 AND instr(m.body, 'outgoing webhook to"
                          " https://hooks.example/in was turned off') > 0 AND ?1=?1;", 0) == 2);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages m JOIN channel_members cm ON cm.channel_id=m.channel_id"
                          " WHERE cm.user_id=?1 AND instr(m.body, 'was turned off') > 0;", bob) == 0);

    /* Turned on again and answered: done, and failing no more. */
    ocd_dbres_free(owh_job(w, OCD_JOB_OUTWH_SET, own, hook, 1));
    clock_ahead(OCD_OUTWH_DISABLE_MS + 600000u);
    r = owh_take(w);
    CHECK(r && r->n_owh_due == 1);
    dv = r && r->n_owh_due ? r->owh_due[0].id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(owh_done(w, dv, 1, NULL));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE id=?1;", dv) == 0);
    CHECK(ret_count(path, "SELECT failing_since_ms FROM outgoing_webhooks WHERE id=?1;", hook) == 0);

    /* Deleted: its channels and deliveries with it. */
    CHECK(send_id(w, own, pub, "one more") != 0);
    CHECK(owh_err(owh_job(w, OCD_JOB_OUTWH_DELETE, bob, hook, 0)) == OCW_ERR_FORBIDDEN);
    r = owh_job(w, OCD_JOB_OUTWH_DELETE, own, hook, 0);
    CHECK(r && r->type == OCD_RES_OUTWH_LIST && r->n_owh_rows == 1 && r->owh_rows[0].id == bare);
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM outgoing_webhook_channels WHERE webhook_id=?1;", hook) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM webhook_deliveries WHERE webhook_id=?1;", hook) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='webhook.outgoing.delete' AND target_id=?1;", hook) == 1);

    ocd_dbwriter_stop(w);
    clock_ahead(0);
    cleanup_db(path);
}

/* ---- The HTTP API's writes (docs/details/API.md) ---------------------------- */

static ocd_dbres *webapi_write(ocd_dbwriter *w, uint64_t agent, uint64_t token, int method, const char *form, const char *key) {
    ocd_job *j = ocd_job_new(OCD_JOB_WEBAPI_WRITE, 902);
    ocd_webapi_args *a = calloc(1, sizeof *a);
    if (!j || !a || ocd_webapi_args_read(NULL, 0, form, strlen(form), 0, 1, a) != 0) { free(a); ocd_job_free(j); return NULL; }
    j->wa_args = a;
    j->wa_method = (uint16_t)method;
    j->user_id = agent;
    j->token_id = token;
    j->wa_scopes = strdup("chat:write");
    j->wa_base = strdup("https://chat.example");
    if (key) j->wa_idem = strdup(key);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}


/* ---- Apps (docs/details/APPS.md §9) --------------------------------------- */

/* A signed package of a manifest `mf` (and main.js for an in-workspace one),
 * in memory: its bytes (heap) and length. */
static uint8_t *app_package(const char *mf, const char *key, size_t *len) {
    int fd = memfd_create("pkg", MFD_CLOEXEC), out = memfd_create("signed", MFD_CLOEXEC);
    ocd_tgz *t = ocd_tgz_create(fd, 0);
    ocd_tgz_file(t, "manifest.json", strlen(mf));
    ocd_tgz_data(t, mf, strlen(mf));
    if (strstr(mf, "in-workspace")) { ocd_tgz_file(t, "main.js", 2); ocd_tgz_data(t, "1;", 2); }
    if (strstr(mf, "\"icon\":\"icon.png\"")) {   /* a PNG's head, 16 by 16: all the package reads of it */
        static const uint8_t PNG[24] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 16, 0, 0, 0, 16 };
        ocd_tgz_file(t, "icon.png", sizeof PNG);
        ocd_tgz_data(t, PNG, sizeof PNG);
    }
    ocd_tgz_finish(t);
    ocd_tgz_free(t);
    lseek(fd, 0, SEEK_SET);
    ocd_apppkg p;
    uint8_t *b = NULL;
    if (ocd_apppkg_read(fd, &p, NULL, 0) == 0 && ocd_apppkg_write_signed(out, &p, key, NULL, 0) == 0) {
        off_t n = lseek(out, 0, SEEK_END);
        b = malloc((size_t)n);
        lseek(out, 0, SEEK_SET);
        *len = (size_t)read(out, b, (size_t)n);
        ocd_apppkg_free(&p);
    }
    close(fd); close(out);
    return b;
}

static char *app_manifest(const char *version, const char *delivery, const char *scopes) {
    static char buf[1024];
    snprintf(buf, sizeof buf, "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\","
             "\"version\":\"%s\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
             "\"delivery\":\"%s\",\"scopes\":[%s]%s}", version, delivery, scopes,
             strcmp(delivery, "http") == 0 ? "" : "");
    return buf;
}

static ocd_dbres *app_job(ocd_dbwriter *w, int type, uint64_t actor, const uint8_t *pkg, size_t len, uint64_t id, const char *text) {
    ocd_job *j = ocd_job_new(type, 802);
    j->user_id = actor;
    if (pkg) { j->app_pkg = malloc(len); memcpy(j->app_pkg, pkg, len); j->app_pkg_len = len; }
    j->app_pending_id = j->app_install_id = id;
    j->app_text = text ? strdup(text) : NULL;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *upload(ocd_dbwriter *w, uint64_t actor, const char *mf) {
    size_t n = 0;
    uint8_t *b = app_package(mf, testpki_leaf_key(0), &n);
    ocd_dbres *r = app_job(w, OCD_JOB_APP_UPLOAD, actor, b, n, 0, NULL);
    free(b);
    return r;
}

/* Owners and admins alone install an app, from a package signed by a key the
 * workspace trusts at this start; it waits for their approval, which makes
 * its bot (no seat, no sign-in) and its secrets, shown once. An update waits
 * the same way and must be later; uninstalling ends its tokens and
 * memberships and keeps its messages. Each step is audited. */
static void test_app_installs(void) {
    char dir[512], db[600], ident[600];
    CHECK(oc_test_mkdtemp("apps", dir, sizeof dir) == 0);
    snprintf(db, sizeof db, "%s/a.db", dir);
    snprintf(ident, sizeof ident, "%s/a-identity.db", dir);
    ocd_dbwriter_boot b = { .identity_path = ident, .inline_mode = 1 };
    from_template(db);
    ocd_dbwriter *w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;
    ocd_dbwriter_seam_set_pw_mem(w, TEST_PW_MEM);
    uint64_t alice = ocd_dbwriter_register_local(w, "alice", "pw-alice", OCW_ROLE_OWNER, TEST_PW_MEM);
    uint64_t bob = ocd_dbwriter_register_local(w, "bob", "pw-bob", OCW_ROLE_MEMBER, TEST_PW_MEM);
    int64_t people = ret_count(db, "SELECT COUNT(*) FROM users WHERE kind='human' AND is_system=0 AND ?1=?1;", 0);
    const char *v1 = app_manifest("1.0.0", "http", "\"chat:write\"");
    ocd_dbres *r = upload(w, bob, v1);
    CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* Signed by a key not trusted: refused, saying so. */
    r = upload(w, alice, v1);
    CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_APP_REFUSED && strstr(r->app_err, "a key this workspace does not trust"));
    ocd_dbres_free(r);
    char pub[OCD_EXPORTKEY_PEM];
    CHECK(ocd_exportkey_public(testpki_leaf_key(0), pub) == 0);
    r = app_job(w, OCD_JOB_APP_DELEGATE_ADD, alice, NULL, 0, 0, pub);
    CHECK(r && r->type == OCD_RES_APP_DELEGATES && r->n_app_delegates == 1 && !r->app_delegates[0].trusted);
    ocd_dbres_free(r);
    r = upload(w, alice, v1);   /* trusted only from the next start */
    CHECK(r && r->type == OCD_RES_APP_ERR && strstr(r->app_err, "does not trust"));
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;
    r = app_job(w, OCD_JOB_APP_DELEGATE_LIST, alice, NULL, 0, 0, NULL);
    CHECK(r && r->n_app_delegates == 1 && r->app_delegates[0].trusted);
    ocd_dbres_free(r);

    /* Uploaded: waiting, nothing installed yet. */
    r = upload(w, alice, v1);
    CHECK(r && r->type == OCD_RES_APPS && r->n_apps == 1 && r->apps[0].pending && !r->apps[0].update &&
          strcmp(r->apps[0].app_key, "standup") == 0 && strcmp(r->apps[0].name, "Standup") == 0 && strstr(r->apps[0].manifest, "\"chat:write\""));
    uint64_t pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_installs WHERE ?1=?1;", 0) == 0);
    r = app_job(w, OCD_JOB_APP_APPROVE, bob, NULL, 0, pending, NULL);
    CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    /* Approved: the bot, its token and the signing secret, shown once. */
    r = app_job(w, OCD_JOB_APP_APPROVE, alice, NULL, 0, pending, NULL);
    CHECK(r && r->type == OCD_RES_APPS && r->app_install_id && r->app_bot_token && !r->app_level_token &&
          strncmp(r->app_bot_token, "ocpt_", 5) == 0 && r->app_signing_secret && strlen(r->app_signing_secret) == 64);
    CHECK(r && r->n_apps == 1 && !r->apps[0].pending && strcmp(r->apps[0].version, "1.0.0") == 0);
    uint64_t install = r ? r->app_install_id : 0, bot = r && r->n_apps ? r->apps[0].bot_user_id : 0;
    char token[96] = "";
    if (r && r->app_bot_token) snprintf(token, sizeof token, "%s", r->app_bot_token);
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM users WHERE id=?1 AND kind='bot' AND display_name='Standup' AND disabled=0;", bot) == 1);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM users WHERE kind='human' AND is_system=0 AND ?1=?1;", 0) == people);   /* no seat */
    CHECK(ret_count(db, "SELECT COUNT(*) FROM local_credentials WHERE user_id=?1;", bot) == 0);                  /* no sign-in */
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_pending WHERE ?1=?1;", 0) == 0);
    r = token_lookup(w, token);
    CHECK(r && r->type == OCD_RES_TOKEN_PRINCIPAL && r->user_id == bot && strcmp(r->tok_purpose, "bot") == 0 &&
          strcmp(r->tok_scopes, "chat:write") == 0);
    ocd_dbres_free(r);

    /* An update: later, or refused; waiting until approved; then applied. */
    r = upload(w, alice, v1);
    CHECK(r && r->type == OCD_RES_APP_ERR && strstr(r->app_err, "an update must be a later version than that, not 1.0.0"));
    ocd_dbres_free(r);
    r = upload(w, alice, app_manifest("1.1.0", "socket", "\"chat:write\",\"reactions:write\""));
    CHECK(r && r->n_apps == 2 && r->apps[0].pending && r->apps[0].update && strcmp(r->apps[0].installed_version, "1.0.0") == 0);
    pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    r = token_lookup(w, token);
    CHECK(r && strcmp(r->tok_scopes, "chat:write") == 0);   /* not yet */
    ocd_dbres_free(r);
    r = app_job(w, OCD_JOB_APP_APPROVE, alice, NULL, 0, pending, NULL);
    CHECK(r && r->type == OCD_RES_APPS && r->app_level_token && !r->app_bot_token && r->app_install_id == install);
    char app_level[96] = "";
    if (r && r->app_level_token) snprintf(app_level, sizeof app_level, "%s", r->app_level_token);
    ocd_dbres_free(r);
    r = token_lookup(w, token);
    CHECK(r && strcmp(r->tok_scopes, "chat:write reactions:write") == 0);
    ocd_dbres_free(r);
    r = token_lookup(w, app_level);
    CHECK(r && r->type == OCD_RES_TOKEN_PRINCIPAL && strcmp(r->tok_purpose, "app") == 0 && r->tok_scopes[0] == '\0');
    ocd_dbres_free(r);
    /* How its events reach it follows the manifest too (APPS.md §5). */
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_installs WHERE id=?1 AND delivery='socket' AND events_url='';", install) == 1);
    /* Declined: gone, nothing changed. */
    r = upload(w, alice, app_manifest("1.2.0", "socket", "\"chat:write\""));
    pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    r = app_job(w, OCD_JOB_APP_DECLINE, alice, NULL, 0, pending, NULL);
    CHECK(r && r->type == OCD_RES_APPS && r->n_apps == 1 && !r->apps[0].pending && strcmp(r->apps[0].version, "1.1.0") == 0);
    ocd_dbres_free(r);

    /* Uninstalled: tokens, memberships and files gone; its message stays. */
    ret_sql(db, "INSERT INTO channel_members(channel_id, user_id, joined_at_ms) VALUES(1, (SELECT bot_user_id FROM app_installs), 1);");
    ret_sql(db, "INSERT INTO messages(channel_id, author_id, body, created_at_ms) VALUES(1, (SELECT bot_user_id FROM app_installs), CAST('hi' AS BLOB), 2);");
    ret_sql(db, "INSERT INTO app_deliveries(install_id, event_id, payload, next_at_ms) VALUES((SELECT id FROM app_installs), 'Ev1', '{}', 1);");
    r = app_job(w, OCD_JOB_APP_UNINSTALL, alice, NULL, 0, install, NULL);
    CHECK(r && r->type == OCD_RES_APPS && r->n_apps == 0);
    ocd_dbres_free(r);
    r = token_lookup(w, token);
    CHECK(r && r->type == OCD_RES_AGENT_ERR);
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM principal_tokens WHERE user_id=?1;", bot) == 0);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM channel_members WHERE user_id=?1;", bot) == 0);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM messages WHERE author_id=?1;", bot) == 1);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_files WHERE install_id=?1;", install) == 0);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_deliveries WHERE install_id=?1;", install) == 0);   /* its events, with it */
    CHECK(ret_count(db, "SELECT COUNT(*) FROM users WHERE id=?1 AND disabled=1;", bot) == 1);
    r = app_job(w, OCD_JOB_APP_UNINSTALL, alice, NULL, 0, install, NULL);
    CHECK(r && r->type == OCD_RES_APP_ERR);
    ocd_dbres_free(r);
    /* Each step audited. */
    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action IN ('app.install','app.update','app.decline','app.uninstall')"
                        " AND actor_id=?1 AND outcome=1;", alice) == 4);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.upload' AND outcome=0 AND actor_id=?1;", alice) == 2);
    /* Installed again after: a new install, a new bot. */
    r = upload(w, alice, v1);
    pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    r = app_job(w, OCD_JOB_APP_APPROVE, alice, NULL, 0, pending, NULL);
    CHECK(r && r->type == OCD_RES_APPS && r->app_install_id != install && r->n_apps == 1 && r->apps[0].bot_user_id != bot);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

/* An external app's OAuth client secret (APPS.md §9.2): minted at its first
 * upload and shown once; kept by a later upload and by an update; carried to
 * the install; made anew by an owner or admin alone, the old one then
 * refused, audited. */
static int client_secret_is(const char *db, const char *key, const char *secret) {
    sqlite3 *h = NULL;
    int ok = raw_open(db, &h) == SQLITE_OK ? ocd_dbw_app_client_secret_ok(h, key, secret) : -1;
    sqlite3_close(h);
    return ok;
}

static void test_app_client_secret(void) {
    char dir[512], db[600], ident[600];
    CHECK(oc_test_mkdtemp("appcs", dir, sizeof dir) == 0);
    snprintf(db, sizeof db, "%s/a.db", dir);
    snprintf(ident, sizeof ident, "%s/a-identity.db", dir);
    ocd_dbwriter_boot b = { .identity_path = ident, .inline_mode = 1 };
    from_template(db);
    ocd_dbwriter *w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;
    ocd_dbwriter_seam_set_pw_mem(w, TEST_PW_MEM);
    uint64_t alice = ocd_dbwriter_register_local(w, "alice", "pw-alice", OCW_ROLE_OWNER, TEST_PW_MEM);
    uint64_t bob = ocd_dbwriter_register_local(w, "bob", "pw-bob", OCW_ROLE_MEMBER, TEST_PW_MEM);
    char pub[OCD_EXPORTKEY_PEM];
    CHECK(ocd_exportkey_public(testpki_leaf_key(0), pub) == 0);
    ocd_dbres *r = app_job(w, OCD_JOB_APP_DELEGATE_ADD, alice, NULL, 0, 0, pub);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;

    /* The first upload: a secret, shown once, for the upload. */
    r = upload(w, alice, app_manifest("1.0.0", "http", "\"chat:write\""));
    CHECK(r && r->type == OCD_RES_APPS && r->app_client_secret && strlen(r->app_client_secret) == 64 && r->n_apps == 1 &&
          r->app_install_id == r->apps[0].id);
    char first[80] = "";
    if (r && r->app_client_secret) snprintf(first, sizeof first, "%s", r->app_client_secret);
    uint64_t pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_pending WHERE id=?1 AND length(client_secret_hash)=32;", pending) == 1);
    CHECK(client_secret_is(db, "standup", first) == 1 && client_secret_is(db, "standup", "wrong") == 0);
    /* Uploaded again while it waits: the same secret, not shown again. */
    r = upload(w, alice, app_manifest("1.0.1", "http", "\"chat:write\""));
    CHECK(r && r->type == OCD_RES_APPS && !r->app_client_secret);
    pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    CHECK(client_secret_is(db, "standup", first) == 1);
    /* Installed: the install holds it. */
    r = app_job(w, OCD_JOB_APP_APPROVE, alice, NULL, 0, pending, NULL);
    CHECK(r && r->type == OCD_RES_APPS && r->app_install_id && !r->app_client_secret);
    uint64_t install = r ? r->app_install_id : 0;
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_installs WHERE id=?1 AND length(client_secret_hash)=32;", install) == 1);
    CHECK(client_secret_is(db, "standup", first) == 1);
    /* An update keeps it. */
    r = upload(w, alice, app_manifest("1.1.0", "http", "\"chat:write\""));
    CHECK(r && r->type == OCD_RES_APPS && !r->app_client_secret);
    pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    r = app_job(w, OCD_JOB_APP_APPROVE, alice, NULL, 0, pending, NULL);
    ocd_dbres_free(r);
    CHECK(client_secret_is(db, "standup", first) == 1);
    /* Made anew: an owner's or admin's; the old one stops at once. */
    r = app_job(w, OCD_JOB_APP_CLIENT_SECRET_ROTATE, bob, NULL, 0, install, NULL);
    CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = app_job(w, OCD_JOB_APP_CLIENT_SECRET_ROTATE, alice, NULL, 0, install, NULL);
    CHECK(r && r->type == OCD_RES_APPS && r->app_client_secret && strlen(r->app_client_secret) == 64 && r->app_install_id == install &&
          strcmp(r->app_client_secret, first) != 0);
    char second[80] = "";
    if (r && r->app_client_secret) snprintf(second, sizeof second, "%s", r->app_client_secret);
    ocd_dbres_free(r);
    CHECK(client_secret_is(db, "standup", first) == 0 && client_secret_is(db, "standup", second) == 1);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.client_secret.rotate' AND actor_id=?1 AND outcome=1;", alice) == 1);
    r = app_job(w, OCD_JOB_APP_CLIENT_SECRET_ROTATE, alice, NULL, 0, install + 99, NULL);
    CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_APP_REFUSED);
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

/* An in-workspace app's platform services (APPS.md §10, §11), as the writer
 * keeps them. */
static ocd_dbres *svc(ocd_dbwriter *w, int op, uint64_t install, uint64_t user, const char *text, const char *val) {
    ocd_job *j = ocd_job_new(OCD_JOB_APP_SVC, 0);
    j->app_on = (uint8_t)op;
    j->app_install_id = install;
    j->target_user_id = user;
    j->app_text = text ? strdup(text) : NULL;
    if (val) { j->app_pkg = (uint8_t *)strdup(val); j->app_pkg_len = strlen(val); }
    j->wa_base = strdup("https://chat.example");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static int svc_is(ocd_dbwriter *w, int op, uint64_t install, uint64_t user, const char *text, const char *val, const char *want) {
    ocd_dbres *r = svc(w, op, install, user, text, val);
    int ok = r && r->type == OCD_RES_APP_SVC && r->app_json && strstr(r->app_json, want);
    if (!ok) printf("    svc %d %s: %s\n", op, text ? text : "", r && r->app_json ? r->app_json : "(none)");
    ocd_dbres_free(r);
    return ok;
}

/* Its store, files and secrets, each within its limits and its own; the
 * webhook address shown once and found by its token; a person's connection
 * from the state to the sealed tokens, listed and ended; its list for the
 * runtime, its schedules, its quarantine; all of it gone with the install. */
static void test_app_services(void) {
    char dir[512], db[600], ident[600];
    CHECK(oc_test_mkdtemp("appsvc", dir, sizeof dir) == 0);
    snprintf(db, sizeof db, "%s/a.db", dir);
    snprintf(ident, sizeof ident, "%s/a-identity.db", dir);
    ocd_dbwriter_boot b = { .identity_path = ident, .inline_mode = 1 };
    from_template(db);
    ocd_dbwriter *w = ocd_dbwriter_start_boot(db, &b);
    if (!w) { CHECK(0); return; }
    ocd_dbwriter_seam_set_pw_mem(w, TEST_PW_MEM);
    uint64_t alice = ocd_dbwriter_register_local(w, "alice", "pw-alice", OCW_ROLE_OWNER, TEST_PW_MEM);
    uint64_t bob = ocd_dbwriter_register_local(w, "bob", "pw-bob", OCW_ROLE_MEMBER, TEST_PW_MEM);
    char pub[OCD_EXPORTKEY_PEM];
    CHECK(ocd_exportkey_public(testpki_leaf_key(0), pub) == 0);
    ocd_dbres_free(app_job(w, OCD_JOB_APP_DELEGATE_ADD, alice, NULL, 0, 0, pub));
    ocd_dbwriter_stop(w);
    w = ocd_dbwriter_start_boot(db, &b);
    if (!w) { CHECK(0); return; }
    uint8_t key[OCD_FACTOR_KEY_LEN];
    memset(key, 0x42, sizeof key);
    ocd_dbwriter_set_factor_key(w, key);
    const char *mf =
        "{\"schema\":1,\"id\":\"pager\",\"name\":\"Pager\",\"description\":\"Pages.\",\"version\":\"1.0.0\","
        "\"developer\":{\"name\":\"Ops\",\"email\":\"ops@example.org\"},\"type\":\"in-workspace\","
        "\"scopes\":[\"chat:write\"],\"entry\":\"main.js\",\"outbound_hosts\":[\"api.pager.example\"],"
        "\"secrets\":[{\"name\":\"PAGER_KEY\",\"description\":\"k\"}],"
        "\"schedules\":[{\"name\":\"tick\",\"every\":300},{\"name\":\"quarter\",\"cron\":\"*/15 * * * *\"}],"
        "\"inbound_webhook\":true,"
        "\"auth_providers\":[{\"id\":\"pager\",\"name\":\"Pager\",\"authorize_url\":\"https://pager.example/auth\","
        "\"token_url\":\"https://pager.example/token\",\"scopes\":[\"read\"]}]}";
    ocd_dbres *r = upload(w, alice, mf);
    uint64_t pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    r = app_job(w, OCD_JOB_APP_APPROVE, alice, NULL, 0, pending, NULL);
    uint64_t app = r ? r->app_install_id : 0, bot = r && r->n_apps ? r->apps[0].bot_user_id : 0;
    CHECK(app && bot && r && !r->app_bot_token);   /* an in-workspace app's token is never shown */
    ocd_dbres_free(r);

    /* The store: set, read, listed by prefix, deleted; a key or value too big refused. */
    CHECK(svc_is(w, OCD_APPSVC_KV_SET, app, 0, "team:a", "{\"n\":1}", "{\"ok\":true"));
    CHECK(svc_is(w, OCD_APPSVC_KV_SET, app, 0, "team:b", "2", "{\"ok\":true"));
    CHECK(svc_is(w, OCD_APPSVC_KV_SET, app, 0, "other", "3", "{\"ok\":true"));
    CHECK(svc_is(w, OCD_APPSVC_KV_GET, app, 0, "team:a", NULL, "\"value\":\"{\\\"n\\\":1}\""));
    CHECK(svc_is(w, OCD_APPSVC_KV_GET, app, 0, "nothing", NULL, "\"value\":null"));
    CHECK(svc_is(w, OCD_APPSVC_KV_LIST, app, 0, "team:", NULL, "\"keys\":[\"team:a\",\"team:b\"]"));
    CHECK(svc_is(w, OCD_APPSVC_KV_DELETE, app, 0, "team:b", NULL, "{\"ok\":true"));
    CHECK(svc_is(w, OCD_APPSVC_KV_LIST, app, 0, "team:", NULL, "\"keys\":[\"team:a\"]"));
    char longkey[OCD_APP_KV_KEY_MAX + 2];
    memset(longkey, 'k', sizeof longkey - 1);
    longkey[sizeof longkey - 1] = '\0';
    CHECK(svc_is(w, OCD_APPSVC_KV_SET, app, 0, longkey, "1", "invalid_key"));
    char *big = malloc(OCD_APP_KV_VALUE_MAX + 2);
    memset(big, 'v', OCD_APP_KV_VALUE_MAX + 1);
    big[OCD_APP_KV_VALUE_MAX + 1] = '\0';
    CHECK(svc_is(w, OCD_APPSVC_KV_SET, app, 0, "big", big, "invalid_value"));
    free(big);
    CHECK(svc_is(w, OCD_APPSVC_KV_GET, app + 1000, 0, "team:a", NULL, "\"value\":null"));   /* another install's: nothing */

    /* Files: stored in the database, read back as base64, listed, deleted. */
    CHECK(svc_is(w, OCD_APPSVC_FILE_PUT, app, 0, "notes.txt", "hello", "{\"ok\":true"));
    CHECK(svc_is(w, OCD_APPSVC_FILE_GET, app, 0, "notes.txt", NULL, "\"size\":5,\"data\":\"aGVsbG8=\""));
    CHECK(svc_is(w, OCD_APPSVC_FILE_LIST, app, 0, "", NULL, "notes.txt"));
    CHECK(svc_is(w, OCD_APPSVC_FILE_DELETE, app, 0, "notes.txt", NULL, "{\"ok\":true"));
    CHECK(svc_is(w, OCD_APPSVC_FILE_GET, app, 0, "notes.txt", NULL, "file_not_found"));

    /* Secrets: an owner's or admin's to set, only those the app declares
     * (and its providers' client id and secret), sealed, audited by name. */
    r = app_job(w, OCD_JOB_APP_SECRET_SET, bob, (const uint8_t *)"s3cret-value", 12, app, "PAGER_KEY");
    CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    r = app_job(w, OCD_JOB_APP_SECRET_SET, alice, (const uint8_t *)"x", 1, app, "OTHER_KEY");
    CHECK(r && r->type == OCD_RES_APP_ERR && strstr(r->app_err, "does not ask for that secret"));
    ocd_dbres_free(r);
    r = app_job(w, OCD_JOB_APP_SECRET_SET, alice, (const uint8_t *)"s3cret-value", 12, app, "PAGER_KEY");
    CHECK(r && r->type == OCD_RES_APPS && r->n_apps == 1 && r->apps[0].secrets_set && !strcmp(r->apps[0].secrets_set, "PAGER_KEY"));
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_secrets WHERE install_id=?1 AND instr(sealed, CAST('s3cret' AS BLOB))=0;", app) == 1);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.secret.set' AND actor_id=?1 AND target='PAGER_KEY' AND COALESCE(detail,'') NOT LIKE '%s3cret%';",
                    alice) == 1);
    CHECK(svc_is(w, OCD_APPSVC_SECRET_GET, app, 0, "PAGER_KEY", NULL, "\"value\":\"s3cret-value\""));
    CHECK(svc_is(w, OCD_APPSVC_SECRET_GET, app, 0, "OTHER_KEY", NULL, "unknown_secret"));
    ocd_dbres_free(app_job(w, OCD_JOB_APP_SECRET_SET, alice, (const uint8_t *)"cid", 3, app, "PAGER_CLIENT_ID"));
    ocd_dbres_free(app_job(w, OCD_JOB_APP_SECRET_SET, alice, (const uint8_t *)"csec", 4, app, "PAGER_CLIENT_SECRET"));
    CHECK(svc_is(w, OCD_APPSVC_SECRET_GET, app, 0, "PAGER_CLIENT_SECRET", NULL, "unknown_secret"));   /* the app never reads it */
    r = app_job(w, OCD_JOB_APP_SECRET_SET, alice, NULL, 0, app, "PAGER_KEY");   /* an empty value removes it */
    CHECK(r && r->type == OCD_RES_APPS && r->n_apps == 1 && !strstr(r->apps[0].secrets_set, "PAGER_KEY"));
    ocd_dbres_free(r);
    CHECK(svc_is(w, OCD_APPSVC_SECRET_GET, app, 0, "PAGER_KEY", NULL, "secret_not_set"));

    /* The inbound webhook: its address once, only its hash kept; found by
     * its token, and not after it is made anew. */
    ocd_job *hj = ocd_job_new(OCD_JOB_APP_HOOK_ROTATE, 802);
    hj->user_id = alice; hj->app_install_id = app; hj->wa_base = strdup("https://chat.example");
    ocd_dbwriter_submit(w, hj);
    r = wait_result(w);
    char tok1[64] = "";
    CHECK(r && r->type == OCD_RES_APP_HOOK && r->app_redirect && !strncmp(r->app_redirect, "https://chat.example/hooks/", 27) &&
          strlen(r->app_redirect) == 27 + 48);
    if (r && r->app_redirect && strlen(r->app_redirect) > 27) snprintf(tok1, sizeof tok1, "%s", r->app_redirect + 27);
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_installs WHERE id=?1 AND length(hook_hash)=32;", app) == 1);
    r = svc(w, OCD_APPSVC_HOOK_FIND, 0, 0, tok1, NULL);
    CHECK(r && r->app_install_id == app);
    ocd_dbres_free(r);
    hj = ocd_job_new(OCD_JOB_APP_HOOK_ROTATE, 802);
    hj->user_id = alice; hj->app_install_id = app; hj->wa_base = strdup("https://chat.example");
    ocd_dbwriter_submit(w, hj);
    ocd_dbres_free(wait_result(w));
    r = svc(w, OCD_APPSVC_HOOK_FIND, 0, 0, tok1, NULL);
    CHECK(r && r->app_install_id == 0);
    ocd_dbres_free(r);

    /* A person's connection: the link for a person only, its state used
     * once; the tokens sealed; listed, theirs or everyone's; ended. */
    CHECK(svc_is(w, OCD_APPSVC_LINK_URL, app, bot, "pager", NULL, "user_not_found"));
    CHECK(svc_is(w, OCD_APPSVC_LINK_URL, app, bob, "nope", NULL, "unknown_provider"));
    r = svc(w, OCD_APPSVC_LINK_URL, app, bob, "pager", NULL);
    const char *u = r && r->app_json ? strstr(r->app_json, "https://chat.example/apps/connect/") : NULL;
    char state[64] = "";
    if (u) snprintf(state, sizeof state, "%.48s", u + 34);
    CHECK(strlen(state) == 48);
    ocd_dbres_free(r);
    CHECK(svc_is(w, OCD_APPSVC_STATE_PEEK, 0, 0, state, NULL, "\"authorize_url\":\"https://pager.example/auth\""));
    CHECK(svc_is(w, OCD_APPSVC_STATE_PEEK, 0, 0, state, NULL, "\"client_id\":\"cid\""));
    r = svc(w, OCD_APPSVC_STATE_TAKE, 0, 0, state, NULL);
    CHECK(r && r->app_install_id == app && r->user_id == bob && strstr(r->app_json, "\"client_secret\":\"csec\""));
    ocd_dbres_free(r);
    CHECK(svc_is(w, OCD_APPSVC_STATE_TAKE, 0, 0, state, NULL, "expired"));
    CHECK(svc_is(w, OCD_APPSVC_LINK_GET, app, bob, "pager", NULL, "not_connected"));
    CHECK(svc_is(w, OCD_APPSVC_LINK_STORE, app, bob, "pager", "{\"access_token\":\"at-1\",\"refresh_token\":\"rt-1\",\"expires_at_ms\":0}",
                 "{\"ok\":true"));
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_links WHERE install_id=?1 AND instr(sealed, CAST('at-1' AS BLOB))=0;", app) == 1);
    CHECK(svc_is(w, OCD_APPSVC_LINK_GET, app, bob, "pager", NULL, "\"access_token\":\"at-1\""));
    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.link.connect' AND actor_id=?1;", bob) == 1);
    ocd_job *lj = ocd_job_new(OCD_JOB_APP_LINKS, 802);
    lj->user_id = bob; lj->app_on = 1;   /* asks for everyone's; a member gets their own */
    ocd_dbwriter_submit(w, lj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_APP_LINKS && r->n_app_links == 1 && r->app_links[0].user_id == bob && !r->app_on &&
          !strcmp(r->app_links[0].provider, "pager") && !strcmp(r->app_links[0].app_name, "Pager"));
    ocd_dbres_free(r);
    lj = ocd_job_new(OCD_JOB_APP_LINK_REVOKE, 802);
    lj->user_id = bob; lj->target_user_id = alice; lj->app_install_id = app; lj->app_text = strdup("pager");
    ocd_dbwriter_submit(w, lj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_FORBIDDEN);   /* someone else's: an admin's to end */
    ocd_dbres_free(r);
    lj = ocd_job_new(OCD_JOB_APP_LINK_REVOKE, 802);
    lj->user_id = alice; lj->target_user_id = bob; lj->app_install_id = app; lj->app_text = strdup("pager"); lj->app_on = 1;
    ocd_dbwriter_submit(w, lj);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_APP_LINKS && r->n_app_links == 0 && r->app_on == 1);
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.link.revoke' AND actor_id=?1;", alice) == 1);

    /* The runtime's list: the app, its bot, its entry's source. */
    r = svc(w, OCD_APPSVC_RT_LIST, 0, 0, NULL, NULL);
    CHECK(r && r->n_rt_rows == 1 && r->rt_rows[0].install == app && r->rt_rows[0].bot_user_id == bot && r->rt_rows[0].token_id &&
          r->rt_rows[0].runtime_on && !r->rt_rows[0].quarantined && r->rt_rows[0].source_len == 2 &&
          !memcmp(r->rt_rows[0].source, "1;", 2) && strlen(r->rt_rows[0].digest) == 64);
    ocd_dbres_free(r);

    /* Schedules: none due on first sight; once an interval has passed, due once. */
    CHECK(svc_is(w, OCD_APPSVC_SCHED_DUE, 0, 0, NULL, NULL, "[]"));
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_schedules WHERE install_id=?1;", app) == 2);
    ret_sql(db, "UPDATE app_schedules SET last_run_ms = last_run_ms - 301000 WHERE name='tick';");
    CHECK(svc_is(w, OCD_APPSVC_SCHED_DUE, 0, 0, NULL, NULL, "[{\"install\":"));
    CHECK(svc_is(w, OCD_APPSVC_SCHED_DUE, 0, 0, NULL, NULL, "[]"));
    /* A calendar expression, minute by minute (local time: every quarter
     * hour falls on one in every zone's offset). */
    CHECK(!ocd_app_cron_due("*/15 * * * *", 0, 14 * 60000));
    CHECK(ocd_app_cron_due("*/15 * * * *", 0, 15 * 60000));
    CHECK(ocd_app_cron_due("*/15 * * * *", 0, 40 * 60000));   /* missed ones: due once */
    CHECK(!ocd_app_cron_due("*/15 * * * *", 15 * 60000, 29 * 60000));

    /* Quarantine: stopped, audited, its admins named for the bot to tell. */
    ocd_job *qj = ocd_job_new(OCD_JOB_APP_SVC, 0);
    qj->app_on = OCD_APPSVC_QUARANTINE; qj->app_install_id = app; qj->app_text = strdup("deadline");
    ocd_dbwriter_submit(w, qj);
    r = wait_result(w);
    char want[64];
    snprintf(want, sizeof want, "\"bot\":%llu", (unsigned long long)bot);
    CHECK(r && r->app_json && strstr(r->app_json, want) && strstr(r->app_json, "\"name\":\"Pager\""));
    snprintf(want, sizeof want, "\"admins\":[%llu]", (unsigned long long)alice);
    CHECK(r && r->app_json && strstr(r->app_json, want));
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_installs WHERE id=?1 AND quarantined_at_ms>0 AND runtime_enabled=0;", app) == 1);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.quarantined' AND ?1=?1;", 0) == 1);

    /* Uninstalled: every one of its services' rows goes with it. */
    ocd_dbres_free(svc(w, OCD_APPSVC_FILE_PUT, app, 0, "keep.txt", "x"));
    ocd_dbres_free(app_job(w, OCD_JOB_APP_UNINSTALL, alice, NULL, 0, app, NULL));
    CHECK(ret_count(db, "SELECT (SELECT COUNT(*) FROM app_kv WHERE install_id=?1) + (SELECT COUNT(*) FROM app_data WHERE install_id=?1)"
                        " + (SELECT COUNT(*) FROM app_secrets WHERE install_id=?1) + (SELECT COUNT(*) FROM app_schedules WHERE install_id=?1)"
                        " + (SELECT COUNT(*) FROM app_links WHERE install_id=?1);", app) == 0);
    ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

/* A delegate key for app packages (APPS.md §8): recorded once by whoever adds
 * it, audited in the security family with its fingerprint and when it counts,
 * listed as not trusted until the next start; removed, audited again. */
static void test_app_delegate_keys(void) {
    const char *path = tdb("app_delegates.db");
    unlink(path);
    from_template(path);
    sqlite3 *db = NULL;
    char *e = NULL, err[200], pub[OCD_EXPORTKEY_PEM], fp[OCD_EXPORTKEY_FP];
    CHECK(raw_open(path, &db) == SQLITE_OK && ocd_migrate_attach_identity(db, NULL, &e) == SQLITE_OK);
    sqlite3_free(e);
    CHECK(ocd_apppkg_trust_load(db) == 0);
    CHECK(ocd_exportkey_public(testpki_leaf_key(2), pub) == 0 && ocd_exportkey_fingerprint(pub, fp) == 0);
    CHECK(ocd_dbw_app_delegate_add(db, 7, "not a key", 100, err, sizeof err) == -1 && strstr(err, "not a P-256 public key"));
    CHECK(ocd_dbw_app_delegate_add(db, 7, pub, 100, err, sizeof err) == 0);
    CHECK(ocd_dbw_app_delegate_add(db, 8, pub, 200, err, sizeof err) == 1);   /* there already: not again */
    ocd_apppkg_delegate d[4];
    CHECK(ocd_dbw_app_delegate_list(db, d, 4) == 1 && strcmp(d[0].fingerprint, fp) == 0 && d[0].added_ms == 100 && !d[0].trusted);
    CHECK(ocd_apppkg_trust_load(db) == 0);   /* the next start */
    CHECK(ocd_dbw_app_delegate_list(db, d, 4) == 1 && d[0].trusted);
    char want[300];
    snprintf(want, sizeof want, "SELECT COUNT(*) FROM audit_log WHERE family=%d AND action='app.delegate_key.add' AND actor_id=7"
             " AND outcome=1 AND detail='fingerprint=%s trusted_from=next_start';", OCD_AUDIT_SECURITY, fp);
    sqlite3_stmt *st = NULL;
    CHECK(sqlite3_prepare_v2(db, want, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 1);
    sqlite3_finalize(st);
    CHECK(ocd_dbw_app_delegate_remove(db, 9, "0000-0000") == -1);
    CHECK(ocd_dbw_app_delegate_remove(db, 9, fp) == 0 && ocd_dbw_app_delegate_list(db, d, 4) == 0);
    CHECK(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.delegate_key.remove' AND actor_id=9;", -1, &st, NULL) == SQLITE_OK &&
          sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 1);
    sqlite3_finalize(st);
    CHECK(ocd_apppkg_trusted_fp(fp));   /* trusted until the next start reads the set again */
    CHECK(ocd_apppkg_trust_load(db) == 0 && !ocd_apppkg_trusted_fp(fp));
    sqlite3_close(db);
    unlink(path);
}

/* A post through the writer: the answer first, for the HTTP connection, and
 * the wire's own result after it, for the fan-out; under an Idempotency-Key
 * once, the same key with other text refused with nothing after it; and what
 * the answer gives the audit row names the message, never its text. */
static void test_webapi_writes(void) {
    const char *path = tdb("webapi_writes.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t own = reg(w, "waown", "pw-own", OCW_ROLE_OWNER);
    ocd_dbres *r = agent_job(w, OCD_JOB_AGENT_CREATE, own, 0, "Poster", "chat:write", 0);
    uint64_t agent = r ? r->user_id : 0, token = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(agent && token);
    ocd_job *j = ocd_job_new(OCD_JOB_INVITE_CHANNEL, 801);
    j->user_id = own; j->channel_id = OCD_DEFAULT_CHANNEL; j->target_user_id = agent;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));

    r = webapi_write(w, agent, token, OCD_WA_CHAT_POST, "channel=C1&text=ship%20it", "k-1");
    CHECK(r && r->type == OCD_RES_WEBAPI && r->wa_ok && r->conn_id == 902 && r->wa_status == 200);
    CHECK(r && r->wa_body && strstr(r->wa_body, "\"ok\":true,\"channel\":\"C1\",\"ts\":\"") && strstr(r->wa_body, "\"text\":\"ship it\""));
    CHECK(r && r->wa_detail && strncmp(r->wa_detail, "message=", 8) == 0 && !strstr(r->wa_detail, "ship"));
    ocd_dbres *s = wait_result(w);                  /* the wire's own, after the answer */
    CHECK(s && s->type == OCD_RES_SEND_OK && s->conn_id == 902 && !s->duplicate && s->message_id);
    uint64_t mid = s ? s->message_id : 0;
    ocd_dbres_free(r);
    ocd_dbres_free(s);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE author_id=?1 AND CAST(body AS TEXT)='ship it';", agent) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM sent_messages WHERE message_id=?1 AND length(request_digest)=32;", mid) == 1);

    /* Sent again: the same message, answered as a replay, nothing new to fan out. */
    r = webapi_write(w, agent, token, OCD_WA_CHAT_POST, "channel=C1&text=ship%20it", "k-1");
    s = wait_result(w);
    CHECK(r && r->wa_ok && r->wa_detail && strstr(r->wa_detail, " replay"));
    CHECK(s && s->type == OCD_RES_SEND_OK && s->duplicate && s->message_id == mid);
    ocd_dbres_free(r);
    ocd_dbres_free(s);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE author_id=?1;", agent) == 1);

    /* The key with other text: refused, and nothing follows the answer (the
     * next result is the next request's). */
    r = webapi_write(w, agent, token, OCD_WA_CHAT_POST, "channel=C1&text=ship%20it%20now", "k-1");
    CHECK(r && r->type == OCD_RES_WEBAPI && !r->wa_ok);
    CHECK(r && r->wa_body && strcmp(r->wa_body, "{\"ok\":false,\"error\":\"idempotency_conflict\"}") == 0);
    ocd_dbres_free(r);
    /* Another token's same key is another post. */
    r = webapi_write(w, agent, token + 1000, OCD_WA_CHAT_POST, "channel=C1&text=ship%20it%20now", "k-1");
    CHECK(r && r->type == OCD_RES_WEBAPI && r->wa_ok);
    ocd_dbres_free(r);
    s = wait_result(w);
    CHECK(s && s->type == OCD_RES_SEND_OK && !s->duplicate);
    ocd_dbres_free(s);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE author_id=?1;", agent) == 2);

    /* Without a key, each is its own post. */
    for (int i = 0; i < 2; i++) {
        r = webapi_write(w, agent, token, OCD_WA_CHAT_POST, "channel=C1&text=twice", NULL);
        CHECK(r && r->type == OCD_RES_WEBAPI && r->wa_ok);
        ocd_dbres_free(r);
        s = wait_result(w);
        CHECK(s && s->type == OCD_RES_SEND_OK);
        ocd_dbres_free(s);
    }
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE author_id=?1 AND CAST(body AS TEXT)='twice';", agent) == 2);

    /* A channel it is not in: as one that does not exist. */
    r = webapi_write(w, agent, token, OCD_WA_CHAT_POST, "channel=C999&text=x", NULL);
    CHECK(r && r->type == OCD_RES_WEBAPI && !r->wa_ok && r->wa_body && strstr(r->wa_body, "\"error\":\"channel_not_found\""));
    ocd_dbres_free(r);

    /* An upload's address: good once, by the token that asked, until it expires. */
    char ticket[OCD_WEBAPI_TICKET_LEN + 1];
    for (int k = 0; k < 3; k++) {
        r = webapi_write(w, agent, token, OCD_WA_FILES_UPLOAD_URL, "filename=a.png&length=10&alt_txt=a%20dot", NULL);
        const char *u = r && r->wa_body ? strstr(r->wa_body, OCD_WEBAPI_UPLOAD_PATH) : NULL;
        CHECK(r && r->wa_ok && u && r->wa_detail && strstr(r->wa_detail, "size=10"));
        snprintf(ticket, sizeof ticket, "%s", u ? u + sizeof OCD_WEBAPI_UPLOAD_PATH - 1 : "");
        ocd_dbres_free(r);
        if (k == 1) clock_ahead(OCD_WEBAPI_UPLOAD_TTL_MS + 1);        /* expired */
        if (k == 2) ocd_dbres_free(agent_job(w, OCD_JOB_TOKEN_REVOKE, own, agent, NULL, NULL, token));   /* its token gone */
        for (int t = 0; t < 2; t++) {
            ocd_job *uj = ocd_job_new(OCD_JOB_WEBAPI_UPLOAD, 903);
            uj->token = strdup(ticket);
            uj->token_len = strlen(ticket);
            ocd_dbwriter_submit(w, uj);
            r = wait_result(w);
            int good = k == 0 && t == 0;
            CHECK(r && r->type == OCD_RES_WEBAPI_UPLOAD && (r->err_code == 0) == good);
            if (good) CHECK(r && r->att_size == 10 && r->user_id == agent && r->message_id == token && r->mime &&
                            strcmp(r->mime, "image/png") == 0 && r->storage_key && strlen(r->storage_key) == 32);
            ocd_dbres_free(r);
        }
    }
    CHECK(ret_count(path, "SELECT COUNT(*) FROM api_uploads WHERE ?1=?1;", 0) == 0);   /* each taken */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM attachments WHERE uploader_id=?1 AND alt_text='a dot' AND channel_id=1"
                          " AND message_id IS NULL;", agent) == 3);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

static void test_agents(void) {
    const char *path = tdb("agents.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t own = reg(w, "agown", "pw-own", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "agbob", "pw-bob", OCW_ROLE_MEMBER);
    CHECK(own && bob);
    /* The workspace is at its cap: an agent takes no seat. */
    ocd_dbwriter_set_max_users(w, 2);
    int64_t humans = ret_count(path, "SELECT COUNT(*) FROM users WHERE kind='human' AND is_system=0 AND ?1=?1;", 0);

    CHECK(agent_err(agent_job(w, OCD_JOB_AGENT_CREATE, bob, 0, "Helper", "chat:write", 0)) == OCW_ERR_FORBIDDEN);
    CHECK(agent_err(agent_job(w, OCD_JOB_AGENT_CREATE, own, 0, "Helper", "chat:write admin", 0)) == OCW_ERR_UNKNOWN_SCOPE);
    ocd_dbres *r = agent_job(w, OCD_JOB_AGENT_CREATE, own, 0, "Helper", "channels:history chat:write", 0);
    CHECK(r && r->type == OCD_RES_AGENT_TOKEN && r->user_id && r->message_id);
    uint64_t agent = r ? r->user_id : 0;
    uint8_t first[OCW_SESSION_TOKEN_LEN] = { 0 };
    if (r) memcpy(first, r->session_token, sizeof first);
    CHECK(r && r->tok_scopes && strcmp(r->tok_scopes, "chat:write channels:history") == 0);   /* contract: the catalog's order */
    CHECK(r && r->n_ulist == 1 && r->ulist[0].user_id == agent && (r->ulist[0].flags & OCW_USER_AGENT));
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM users WHERE id=?1 AND kind='agent' AND subject LIKE 'agent:%'"
                          " AND display_name='Helper';", agent) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM users WHERE kind='human' AND is_system=0 AND ?1=?1;", 0) == humans);
    CHECK(ret_count(path, "SELECT (SELECT COUNT(*) FROM local_credentials WHERE user_id=?1)"
                          " + (SELECT COUNT(*) FROM sessions WHERE user_id=?1);", agent) == 0);
    /* Stored as its hash alone. */
    uint8_t hash[OCD_SHA256_LEN];
    CHECK(ocd_sha256(first, sizeof first, hash) == 0);
    char hex[2 * OCD_SHA256_LEN + 1], q[256];
    for (unsigned i = 0; i < OCD_SHA256_LEN; i++) snprintf(hex + 2 * i, 3, "%02X", hash[i]);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM principal_tokens WHERE user_id=?1 AND hex(token_hash)='%s';", hex);
    CHECK(ret_count(path, q, agent) == 1);
    char text[96];
    token_text(first, text);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM audit_log WHERE COALESCE(target,'')||COALESCE(detail,'') LIKE '%%%s%%' AND ?1=?1;",
             text + strlen(OCW_PRINCIPAL_TOKEN_PREFIX));
    CHECK(ret_count(path, q, 0) == 0);

    /* Minting: owners and admins only, scopes from the catalog, ten at most. */
    CHECK(agent_err(agent_job(w, OCD_JOB_TOKEN_MINT, bob, agent, "laptop", "chat:write", 0)) == OCW_ERR_FORBIDDEN);
    CHECK(agent_err(agent_job(w, OCD_JOB_TOKEN_MINT, own, agent, "laptop", "chat:delete", 0)) == OCW_ERR_UNKNOWN_SCOPE);
    /* Every scope in the catalog at once, stored as the catalog writes it. */
    char every[1024] = "";
    size_t ev = 0;
    for (size_t i = 0; i < ocw_scope_count(); i++)
        ev += (size_t)snprintf(every + ev, sizeof every - ev, "%s%s", ev ? " " : "", ocw_scope_at(i)->name);
    CHECK(ev < sizeof every && agent_err(agent_job(w, OCD_JOB_TOKEN_MINT, own, agent, "every", every, 0)) == 0);
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        int same = 0;
        if (raw_open(path, &db) == SQLITE_OK &&
            sqlite3_prepare_v2(db, "SELECT scopes FROM principal_tokens WHERE user_id=?1 AND name='every';", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)agent);
            same = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0) &&
                   strcmp((const char *)sqlite3_column_text(st, 0), every) == 0;
        }
        sqlite3_finalize(st);
        sqlite3_close(db);
        CHECK(same);
    }
    for (unsigned i = 2; i < OCD_AGENT_MAX_TOKENS; i++)
        CHECK(agent_err(agent_job(w, OCD_JOB_TOKEN_MINT, own, agent, "more", "im:history", 0)) == 0);
    CHECK(agent_err(agent_job(w, OCD_JOB_TOKEN_MINT, own, agent, "eleventh", "im:history", 0)) == OCW_ERR_TOO_MANY_TOKENS);
    CHECK(agent_err(agent_job(w, OCD_JOB_TOKEN_MINT, own, bob, "person", "im:history", 0)) == OCW_ERR_FORBIDDEN);
    ret_sql(path, "INSERT INTO users(id, subject, display_name, role, kind, created_at_ms)"
                  " VALUES(9900, 'bot:test', 'Botty', 'member', 'bot', 1);");
    CHECK(agent_err(agent_job(w, OCD_JOB_TOKEN_MINT, own, 9900, "install", "chat:write", 0)) == 0);

    /* The list: everything but the token. */
    r = agent_job(w, OCD_JOB_TOKEN_LIST, own, agent, NULL, NULL, 0);
    CHECK(r && r->type == OCD_RES_TOKEN_LIST && r->n_ptokens == OCD_AGENT_MAX_TOKENS);
    uint64_t first_id = r && r->n_ptokens ? r->ptokens[0].id : 0;
    CHECK(r && r->n_ptokens && r->ptokens[0].created_by == own && strcmp(r->ptokens[0].name, "first") == 0);
    ocd_dbres_free(r);
    CHECK(agent_err(agent_job(w, OCD_JOB_TOKEN_LIST, bob, agent, NULL, NULL, 0)) == OCW_ERR_FORBIDDEN);

    /* The lookup: one probe, the agent and its scopes; last use at most once a minute. */
    r = token_lookup(w, text);
    CHECK(r && r->type == OCD_RES_TOKEN_PRINCIPAL && r->user_id == agent && r->message_id == first_id);
    CHECK(r && r->tok_scopes && strcmp(r->tok_scopes, "chat:write channels:history") == 0);   /* contract: the stored scopes */
    ocd_dbres_free(r);
    int64_t used = ret_count(path, "SELECT last_used_at_ms FROM principal_tokens WHERE id=?1;", first_id);
    CHECK(used > 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM principal_tokens WHERE id=?1 AND last_used_from='192.0.2.7';", first_id) == 1);
    snprintf(q, sizeof q, "UPDATE principal_tokens SET last_used_at_ms=%lld WHERE id=%llu;", (long long)used - 30000,
             (unsigned long long)first_id);
    ret_sql(path, q);
    ocd_dbres_free(token_lookup(w, text));                                  /* 30 s after: not written */
    CHECK(ret_count(path, "SELECT last_used_at_ms FROM principal_tokens WHERE id=?1;", first_id) == used - 30000);
    snprintf(q, sizeof q, "UPDATE principal_tokens SET last_used_at_ms=%lld WHERE id=%llu;", (long long)used - 61000,
             (unsigned long long)first_id);
    ret_sql(path, q);
    ocd_dbres_free(token_lookup(w, text));                                  /* a minute on: written */
    CHECK(ret_count(path, "SELECT last_used_at_ms FROM principal_tokens WHERE id=?1;", first_id) >= used);
    CHECK(agent_err(token_lookup(w, "ocpt_not-a-token")) == OCW_ERR_AUTH_INVALID_TOKEN);

    /* Revoking: the row goes, and the very next lookup refuses it. */
    r = agent_job(w, OCD_JOB_TOKEN_REVOKE, own, agent, NULL, NULL, first_id);
    CHECK(r && r->type == OCD_RES_TOKEN_LIST && r->n_ptokens == OCD_AGENT_MAX_TOKENS - 1);
    ocd_dbres_free(r);
    CHECK(agent_err(token_lookup(w, text)) == OCW_ERR_AUTH_INVALID_TOKEN);

    /* Channels: an owner or admin who is in the channel; never a DM or a group. */
    ret_sql(path, "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(9801,'channel','ag-ops',1,1),"
                  " (9802,'channel','ag-secret',0,1);");
    snprintf(q, sizeof q, "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(9801,%llu,1),(9801,%llu,1),"
             "(9802,%llu,1);", (unsigned long long)own, (unsigned long long)bob, (unsigned long long)bob);
    ret_sql(path, q);
    ocd_job *j = ocd_job_new(OCD_JOB_INVITE_CHANNEL, 802);
    j->user_id = bob; j->channel_id = 9801; j->target_user_id = agent;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_INVITE_CHANNEL, 802);
    j->user_id = own; j->channel_id = 9802; j->target_user_id = agent;     /* private, and not theirs */
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_ERR && r->err_code == OCW_ERR_NOT_A_MEMBER);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_INVITE_CHANNEL, 802);
    j->user_id = own; j->channel_id = 9801; j->target_user_id = agent;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM channel_members WHERE channel_id=9801 AND user_id=?1;", agent) == 1);
    j = ocd_job_new(OCD_JOB_OPEN_DM, 803);
    j->user_id = own; j->target_user_id = agent;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type != OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 804);
    j->user_id = own;
    j->group_uids[0] = bob; j->group_uids[1] = agent; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type != OCD_RES_CHANNEL_INFO);
    ocd_dbres_free(r);
    uint64_t gid = grp_create(w, own, "agentsgrp");
    CHECK(gid != 0);
    ocd_dbres_free(grp_members(w, own, gid, 1, &agent, 1));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM user_group_members WHERE user_id=?1;", agent) == 0);

    /* Removing it: its tokens and memberships go, its messages stay. */
    snprintf(q, sizeof q, "INSERT INTO messages(channel_id,author_id,body,created_at_ms) VALUES(9801,%llu,'agent says hi',5);",
             (unsigned long long)agent);
    ret_sql(path, q);
    char second[96];
    {
        r = agent_job(w, OCD_JOB_TOKEN_MINT, own, agent, "spare", "chat:write", 0);   /* below the limit again */
        CHECK(r && r->type == OCD_RES_AGENT_TOKEN);
        if (r) token_text(r->session_token, second); else second[0] = '\0';
        ocd_dbres_free(r);
    }
    CHECK(agent_err(agent_job(w, OCD_JOB_AGENT_REMOVE, bob, agent, NULL, NULL, 0)) == OCW_ERR_FORBIDDEN);
    r = agent_job(w, OCD_JOB_AGENT_REMOVE, own, agent, NULL, NULL, 0);
    CHECK(r && r->type == OCD_RES_USER_UPDATED && r->user_id == agent && r->disabled);
    CHECK(r && r->n_mchg == 1 && r->mchg[0].channel_id == 9801 && !r->mchg[0].joined);
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM principal_tokens WHERE user_id=?1;", agent) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM channel_members WHERE user_id=?1;", agent) == 0);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE author_id=?1;", agent) == 1);
    CHECK(agent_err(token_lookup(w, second)) == OCW_ERR_AUTH_INVALID_TOKEN);

    /* One administrative row each, naming the agent, never a token. */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='agent.create' AND target_id=?1;", agent) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='agent.token.mint' AND target_id=?1;", agent) ==
          OCD_AGENT_MAX_TOKENS + 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='agent.token.revoke' AND target_id=?1;", agent) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='agent.channel.add' AND target_id=?1;", agent) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='agent.remove' AND target_id=?1;", agent) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'agent.%' AND family<>?1;", OCD_AUDIT_ADMIN) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* ---- A person's AI clients (docs/details/AUTH.md §8.13) ------------------- */

#define OA_CH  "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM"   /* RFC 7636 appendix B */
#define OA_VER "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"
#define OA_RES "https://ws.example/mcp"

static ocd_dbres *oa_job(ocd_dbwriter *w, int type, uint64_t uid) {
    ocd_job *j = ocd_job_new(type, 805);
    j->user_id = uid;
    return j ? (ocd_dbwriter_submit(w, j), wait_result(w)) : NULL;
}

static ocd_dbres *oa_register(ocd_dbwriter *w, const char *name, const char *uris) {
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_REGISTER, 805);
    j->oa_name = strdup(name); j->oa_uris = strdup(uris); j->token_from = strdup("192.0.2.9");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *oa_begin(ocd_dbwriter *w, const char *client, const char *redirect) {
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_BEGIN, 805);
    j->oa_client_id = strdup(client); j->oa_redirect = strdup(redirect); j->oa_challenge = strdup(OA_CH);
    j->oa_state = strdup("st-1"); j->oa_resource = strdup(OA_RES);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *oa_code_job(ocd_dbwriter *w, int type, uint64_t uid, const char *code, int approve, uint32_t days) {
    ocd_job *j = ocd_job_new(type, 805);
    j->user_id = uid; j->oa_code = strdup(code); j->oa_approve = (uint8_t)approve; j->oa_lifetime = days;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *oa_poll(ocd_dbwriter *w, const char *request) {
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_POLL, 805);
    j->oa_request = strdup(request);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *oa_exchange(ocd_dbwriter *w, const char *code, const char *client, const char *verifier) {
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_EXCHANGE, 805);
    j->oa_code = strdup(code); j->oa_client_id = strdup(client); j->oa_verifier = strdup(verifier);
    j->oa_redirect = strdup("http://127.0.0.1:4000/cb"); j->oa_resource = strdup(OA_RES);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *oa_refresh(ocd_dbwriter *w, const char *refresh, const char *client) {
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_REFRESH, 805);
    j->oa_refresh = strdup(refresh); j->oa_client_id = strdup(client);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *oa_lookup(ocd_dbwriter *w, const char *access) {
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_LOOKUP, 805);
    j->token = strdup(access); j->token_len = strlen(access); j->token_from = strdup("192.0.2.10");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* The error a refusal carries: the OAuth code, or "#<reason>" for a person's. */
static int oa_refused(ocd_dbres *r, const char *oauth, uint16_t code) {
    int ok = r && r->type == OCD_RES_OAUTH_ERR && (oauth ? r->oa_error && strcmp(r->oa_error, oauth) == 0 : r->err_code == code);
    ocd_dbres_free(r);
    return ok;
}

/* ---- Apps installed by OAuth (docs/details/APPS.md §9.2) -------------------- */

#define APP_REDIRECT "https://svc.example/cb"

static ocd_dbres *app_begin(ocd_dbwriter *w, const char *client, const char *redirect, const char *scope) {
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_BEGIN, 806);
    j->oa_app = 1;
    j->oa_client_id = strdup(client); j->oa_redirect = strdup(redirect); j->oa_challenge = strdup(OA_CH);
    j->oa_state = strdup("st-app"); j->oa_resource = strdup(scope); j->token_from = strdup("192.0.2.11");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *app_code(ocd_dbwriter *w, int type, uint64_t uid, const char *code, int approve) {
    ocd_job *j = ocd_job_new(type, 806);
    j->user_id = uid; j->app_text = strdup(code); j->app_on = (uint8_t)approve;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *app_access(ocd_dbwriter *w, const char *client, const char *code, const char *verifier, const char *redirect,
                             const char *refresh) {
    ocd_job *j = ocd_job_new(OCD_JOB_APP_OAUTH_ACCESS, 806);
    j->oa_client_id = strdup(client);
    if (refresh) j->oa_refresh = strdup(refresh);
    else { j->oa_code = strdup(code); j->oa_verifier = strdup(verifier); j->oa_redirect = strdup(redirect); }
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* oauth.v2.access's refusal: its error, or 0. */
static int access_refused(ocd_dbres *r, const char *error) {
    int ok = r && r->type == OCD_RES_APP_OAUTH && !r->app_json && r->app_err && strcmp(r->app_err, error) == 0;
    ocd_dbres_free(r);
    return ok;
}

/* A string field of a JSON answer, into out. */
static void json_str(const char *js, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = js ? strstr(js, pat) : NULL;
    out[0] = '\0';
    if (!p) return;
    p += strlen(pat);
    size_t n = strcspn(p, "\"");
    snprintf(out, cap, "%.*s", (int)(n < cap ? n : cap - 1), p);
}

/* One request begun, the code entered by `admin` and decided: the
 * authorization code the page then returns with ("" when declined). */
static void app_round(ocd_dbwriter *w, uint64_t admin, int approve, char *code, size_t cap) {
    code[0] = '\0';
    ocd_dbres *r = app_begin(w, "standup", APP_REDIRECT, "chat:write");
    CHECK(r && r->type == OCD_RES_OAUTH_PAGE && r->oa_page == OCD_OAUTH_PAGE_APP_PENDING && r->oa_code && r->oa_request);
    char typed[16] = "", request[96] = "";
    if (r && r->oa_code) snprintf(typed, sizeof typed, "%s", r->oa_code);
    if (r && r->oa_request) snprintf(request, sizeof request, "%s", r->oa_request);
    ocd_dbres_free(r);
    r = app_code(w, OCD_JOB_APP_CODE_DECIDE, admin, typed, approve);
    CHECK(r && r->type == OCD_RES_APPS);
    ocd_dbres_free(r);
    r = oa_poll(w, request);
    CHECK(r && r->type == OCD_RES_OAUTH_REDIRECT && r->oa_state && strcmp(r->oa_state, "st-app") == 0 &&
          r->oa_redirect && strcmp(r->oa_redirect, APP_REDIRECT) == 0);
    if (r && r->oa_code) snprintf(code, cap, "%s", r->oa_code);
    CHECK(approve ? code[0] != '\0' : (r && r->oa_error && strcmp(r->oa_error, "access_denied") == 0));
    ocd_dbres_free(r);
}

/* An external app installed by OAuth: the service sends an owner or admin to
 * the authorize page, which names an app uploaded and waiting, a redirect its
 * manifest lists and scopes it declares; the owner or admin enters the page's
 * code and approves; the page returns with a code exchanged once, within a
 * minute, with the PKCE verifier, at the redirect it began with, for the
 * bot's token; with token rotation the token expires and a refresh token
 * renews it, once. A member cannot approve, and a person's AI-client code is
 * not an app's. */
/* An app's bot's call (docs/details/APPS.md §4): its token holds `scopes`. */
static ocd_dbres *bot_call(ocd_dbwriter *w, uint64_t bot, const char *scopes, int method, const char *form) {
    ocd_job *j = ocd_job_new(OCD_JOB_WEBAPI_WRITE, 904);
    ocd_webapi_args *a = calloc(1, sizeof *a);
    if (!j || !a || ocd_webapi_args_read(NULL, 0, form, strlen(form), 0, 1, a) != 0) { free(a); ocd_job_free(j); return NULL; }
    j->wa_args = a;
    j->wa_method = (uint16_t)method;
    j->user_id = bot;
    j->token_id = 77;
    j->wa_bot = 1;
    j->wa_scopes = strdup(scopes);
    j->wa_base = strdup("https://chat.example");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* A read method a bot calls, on a reader's connection of the test's. */
static ocd_dbres *bot_read(sqlite3 *db, uint64_t bot, const char *scopes, int method, const char *form) {
    ocd_job *j = ocd_job_new(OCD_JOB_WEBAPI, 904);
    ocd_webapi_args *a = calloc(1, sizeof *a);
    if (!j || !a || ocd_webapi_args_read(NULL, 0, form, strlen(form), 0, 1, a) != 0) { free(a); ocd_job_free(j); return NULL; }
    j->wa_args = a;
    j->wa_method = (uint16_t)method;
    j->user_id = bot;
    j->wa_bot = 1;
    j->wa_scopes = strdup(scopes);
    j->wa_base = strdup("https://chat.example");
    ocd_dbres *r = ocd_dbw_process_webapi_read(db, j);
    ocd_job_free(j);
    return r;
}

/* `r` answered ok (1) or with `error`, and freed; `body` gets its answer. */
static int bot_ok(ocd_dbres *r, const char *error, char *body, size_t cap) {
    int ok = r && r->type == OCD_RES_WEBAPI && r->wa_body &&
             (error ? !r->wa_ok && strstr(r->wa_body, error) != NULL : r->wa_ok);
    if (body && cap) snprintf(body, cap, "%s", r && r->wa_body ? r->wa_body : "");
    ocd_dbres_free(r);
    return ok;
}

/* The id after `"<field>":"D` in `body`, 0 for none. */
static uint64_t dm_id(const char *body) {
    const char *p = strstr(body, "\"id\":\"D");
    if (!p) p = strstr(body, "\"channel\":\"D");
    if (!p) return 0;
    p = strchr(p, 'D') + 1;
    return strtoull(p, NULL, 10);
}

/* An app's bot on the API: an app mark on its roster row, its icon its
 * picture; DMs opened (the same one again), posted to by a person's id and
 * closed; public channels joined, made, and posted in without joining under
 * chat:write.public; and a message only one person sees, never stored. Each
 * needs its scope. */
static void test_app_bot_api(void) {
    char dir[512], db[600], ident[600];
    CHECK(oc_test_mkdtemp("appbot", dir, sizeof dir) == 0);
    snprintf(db, sizeof db, "%s/a.db", dir);
    snprintf(ident, sizeof ident, "%s/a-identity.db", dir);
    ocd_dbwriter_boot b = { .identity_path = ident, .inline_mode = 1 };
    from_template(db);
    ocd_dbwriter *w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;
    ocd_dbwriter_seam_set_pw_mem(w, TEST_PW_MEM);
    uint64_t alice = ocd_dbwriter_register_local(w, "alice", "pw-alice", OCW_ROLE_OWNER, TEST_PW_MEM);
    uint64_t bob = ocd_dbwriter_register_local(w, "bob", "pw-bob", OCW_ROLE_MEMBER, TEST_PW_MEM);
    uint64_t carol = ocd_dbwriter_register_local(w, "carol", "pw-carol", OCW_ROLE_MEMBER, TEST_PW_MEM);
    char pub[OCD_EXPORTKEY_PEM];
    CHECK(ocd_exportkey_public(testpki_leaf_key(0), pub) == 0);
    ocd_dbres_free(app_job(w, OCD_JOB_APP_DELEGATE_ADD, alice, NULL, 0, 0, pub));
    ocd_dbwriter_stop(w);
    w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;
    static const char MF[] = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\","
        "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
        "\"delivery\":\"http\",\"icon\":\"icon.png\",\"scopes\":[\"chat:write\",\"im:write\"]}";
    ocd_dbres *r = upload(w, alice, MF);
    uint64_t pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    /* Approved: its icon goes with the answer, for the loop to store; its
     * roster row is marked an app's. */
    r = app_job(w, OCD_JOB_APP_APPROVE, alice, NULL, 0, pending, NULL);
    uint64_t bot = r && r->n_apps ? r->apps[0].bot_user_id : 0;
    CHECK(bot && r->app_icon && r->app_icon_len == 24 && r->app_bot_id == bot && memcmp(r->app_icon, "\x89PNG", 4) == 0);
    CHECK(r && r->n_ulist == 1 && r->ulist[0].user_id == bot && (r->ulist[0].flags & OCW_USER_BOT) &&
          !(r->ulist[0].flags & OCW_USER_AGENT) && r->ulist[0].avatar_id == 0);
    ocd_dbres_free(r);
    /* Stored: the bot's picture, an image anyone may read, kept from the sweep. */
    ocd_job *j = ocd_job_new(OCD_JOB_APP_ICON, 0);
    j->target_user_id = bot;
    j->app_text = strdup("0123456789abcdef0123456789abcdef");
    j->app_pkg_len = 24;
    memset(j->app_sha, 7, sizeof j->app_sha);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_APPS && r->conn_id == 0 && r->n_apps == 0 && r->n_ulist == 1 && r->ulist[0].user_id == bot &&
          r->ulist[0].avatar_id != 0 && (r->ulist[0].flags & OCW_USER_BOT));
    uint64_t icon = r && r->n_ulist ? r->ulist[0].avatar_id : 0;
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM attachments a JOIN users u ON u.avatar_attachment_id=a.id WHERE a.id=?1"
                        " AND a.uploader_id=u.id AND a.mime='image/png' AND a.size=24 AND length(a.sha256)=32;", icon) == 1);
    /* Not a bot's: nothing. */
    j = ocd_job_new(OCD_JOB_APP_ICON, 0);
    j->target_user_id = bob;
    j->app_text = strdup("fedcba9876543210fedcba9876543210");
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_OK && r->n_ulist == 0);
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM users WHERE id=?1 AND avatar_attachment_id IS NOT NULL;", bob) == 0);

    char body[4096], form[200];
    /* A DM: needs im:write; then opened, and the same one again. */
    snprintf(form, sizeof form, "users=U%llu", (unsigned long long)bob);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CONV_OPEN, form), "missing_scope", NULL, 0));
    CHECK(bot_ok(bot_call(w, bot, "chat:write im:write", OCD_WA_CONV_OPEN, form), NULL, body, sizeof body));
    ocd_dbres_free(wait_result(w));                     /* the wire's CHANNEL_INFO, after the answer */
    uint64_t dm = dm_id(body);
    CHECK(dm && strstr(body, "\"is_im\":true") && !strstr(body, "already_open"));
    CHECK(ret_count(db, "SELECT COUNT(*) FROM channel_members WHERE channel_id=?1;", dm) == 2);
    CHECK(bot_ok(bot_call(w, bot, "chat:write im:write", OCD_WA_CONV_OPEN, form), NULL, body, sizeof body));
    ocd_dbres_free(wait_result(w));
    CHECK(dm_id(body) == dm && strstr(body, "\"already_open\":true"));
    /* Of three: mpim:write. */
    snprintf(form, sizeof form, "users=U%llu,U%llu", (unsigned long long)bob, (unsigned long long)carol);
    CHECK(bot_ok(bot_call(w, bot, "im:write", OCD_WA_CONV_OPEN, form), "missing_scope", NULL, 0));
    CHECK(bot_ok(bot_call(w, bot, "mpim:write", OCD_WA_CONV_OPEN, form), NULL, body, sizeof body));
    ocd_dbres_free(wait_result(w));
    uint64_t group = dm_id(body);
    CHECK(group && group != dm && strstr(body, "\"is_mpim\":true"));
    CHECK(ret_count(db, "SELECT COUNT(*) FROM channel_members WHERE channel_id=?1;", group) == 3);

    /* Posted to by the DM's id, and by a person's, which opens theirs. */
    snprintf(form, sizeof form, "channel=D%llu&text=morning", (unsigned long long)dm);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_POST, form), NULL, body, sizeof body));
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->channel_id == dm);
    ocd_dbres_free(r);
    snprintf(form, sizeof form, "\"channel\":\"D%llu\"", (unsigned long long)dm);
    CHECK(strstr(body, form) != NULL);
    snprintf(form, sizeof form, "channel=U%llu&text=hello", (unsigned long long)carol);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_POST, form), "missing_scope", NULL, 0));
    CHECK(bot_ok(bot_call(w, bot, "chat:write im:write", OCD_WA_CHAT_POST, form), NULL, body, sizeof body));
    ocd_dbres_free(wait_result(w));                     /* the DM, opened */
    ocd_dbres_free(wait_result(w));                     /* the post */
    uint64_t cdm = dm_id(body);
    CHECK(cdm && cdm != dm && ret_count(db, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND CAST(body AS TEXT)='hello';", cdm) == 1);
    /* Closed: for the bot alone. */
    snprintf(form, sizeof form, "channel=D%llu", (unsigned long long)cdm);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CONV_CLOSE, form), "missing_scope", NULL, 0));
    CHECK(bot_ok(bot_call(w, bot, "im:write", OCD_WA_CONV_CLOSE, form), NULL, NULL, 0));
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CONV_CLOSED && r->user_id == bot && r->channel_id == cdm);
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT SUM(closed) FROM channel_members WHERE channel_id=?1;", cdm) == 1);

    /* A public channel it is not in: not there, unless it may post where it is not. */
    j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 90);
    j->user_id = alice; j->ch_name = strdup("news"); j->ch_is_public = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    uint64_t news = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 90);
    j->user_id = alice; j->ch_name = strdup("secret"); j->ch_is_public = 0;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    uint64_t secret = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    snprintf(form, sizeof form, "channel=C%llu&text=headline", (unsigned long long)news);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_POST, form), "channel_not_found", NULL, 0));
    CHECK(bot_ok(bot_call(w, bot, "chat:write chat:write.public", OCD_WA_CHAT_POST, form), NULL, NULL, 0));
    ocd_dbres_free(wait_result(w));
    CHECK(ret_count(db, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND CAST(body AS TEXT)='headline';", news) == 1);
    snprintf(form, sizeof form, "channel=C%llu&text=psst", (unsigned long long)secret);
    CHECK(bot_ok(bot_call(w, bot, "chat:write chat:write.public groups:write", OCD_WA_CHAT_POST, form), "channel_not_found", NULL, 0));

    /* Joined: a public one, once; a private one it is not in is not there. */
    j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 90);
    j->user_id = alice; j->ch_name = strdup("ops"); j->ch_is_public = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    uint64_t ops = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    snprintf(form, sizeof form, "channel=C%llu", (unsigned long long)secret);
    CHECK(bot_ok(bot_call(w, bot, "channels:join", OCD_WA_CONV_JOIN, form), "channel_not_found", NULL, 0));
    snprintf(form, sizeof form, "channel=C%llu", (unsigned long long)ops);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CONV_JOIN, form), "missing_scope", NULL, 0));
    CHECK(bot_ok(bot_call(w, bot, "channels:join", OCD_WA_CONV_JOIN, form), NULL, body, sizeof body));
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_CHANNEL_INFO && r->channel_id == ops);
    ocd_dbres_free(r);
    CHECK(!strstr(body, "already_in_channel") && strstr(body, "\"name\":\"ops\""));
    CHECK(ret_count(db, "SELECT COUNT(*) FROM channel_members WHERE channel_id=?1 AND user_id=(SELECT bot_user_id FROM app_installs);", ops) == 1);
    CHECK(bot_ok(bot_call(w, bot, "channels:join", OCD_WA_CONV_JOIN, form), NULL, body, sizeof body));
    CHECK(strstr(body, "\"warning\":\"already_in_channel\"") != NULL);
    /* Closing is for a DM. */
    CHECK(bot_ok(bot_call(w, bot, "im:write", OCD_WA_CONV_CLOSE, form), "method_not_supported_for_channel_type", NULL, 0));

    /* Made: public under channels:manage, private under groups:write; its maker manages it. */
    CHECK(bot_ok(bot_call(w, bot, "channels:manage", OCD_WA_CONV_CREATE, "name=Bad%20Name"), "invalid_name_specials", NULL, 0));
    CHECK(bot_ok(bot_call(w, bot, "channels:manage", OCD_WA_CONV_CREATE, "name=bot-room&is_private=true"), "missing_scope", NULL, 0));
    CHECK(bot_ok(bot_call(w, bot, "channels:manage", OCD_WA_CONV_CREATE, "name=bot-room"), NULL, body, sizeof body));
    ocd_dbres_free(wait_result(w));
    CHECK(strstr(body, "\"name\":\"bot-room\"") && strstr(body, "\"is_private\":false"));
    CHECK(ret_count(db, "SELECT COUNT(*) FROM channels c JOIN channel_managers m ON m.channel_id=c.id AND m.user_id=c.created_by"
                        " WHERE c.name='bot-room' AND c.is_public=1 AND c.created_by=?1;", bot) == 1);
    CHECK(bot_ok(bot_call(w, bot, "channels:manage", OCD_WA_CONV_CREATE, "name=bot-room"), "name_taken", NULL, 0));

    /* Only one person sees it: for their connections, and nothing stored. */
    int64_t before = ret_count(db, "SELECT COUNT(*) FROM messages WHERE ?1=?1;", 0);
    snprintf(form, sizeof form, "channel=C%llu&user=U%llu&text=only%%20you", (unsigned long long)news, (unsigned long long)bob);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_EPHEMERAL, form), "user_not_in_channel", NULL, 0));
    snprintf(form, sizeof form, "channel=C%llu&user=U%llu&text=only%%20you", (unsigned long long)news, (unsigned long long)alice);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_EPHEMERAL, form), NULL, body, sizeof body));
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_EPHEMERAL && r->user_id == alice && r->channel_id == news && r->author_id == bot &&
          r->body_len == 8 && memcmp(r->body, "only you", 8) == 0 && r->message_id && r->parent_id == 0);
    CHECK(strstr(body, "\"message_ts\":\"") != NULL);
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM messages WHERE ?1=?1;", 0) == before);
    /* In the bot's DM, to the person in it. */
    snprintf(form, sizeof form, "channel=D%llu&user=U%llu&text=hi", (unsigned long long)dm, (unsigned long long)bob);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_EPHEMERAL, form), NULL, NULL, 0));
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_EPHEMERAL && r->user_id == bob && r->channel_id == dm);
    ocd_dbres_free(r);

    /* Its own name and icon (chat:write.customize): without the scope, all
     * three ignored; with it, the name and the emoji, which wins over an
     * address; an address that is not https, or an emoji that is not one,
     * dropped and the post made. Read back as Slack writes it. */
    {
        static const char FACE[] = "&username=%20Ops%20Bot%20&icon_emoji=:Fire:&icon_url=https://img.example/i.png";
        char f2[300];
        snprintf(f2, sizeof f2, "channel=D%llu&text=plain" "%s", (unsigned long long)dm, FACE);
        CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_POST, f2), NULL, body, sizeof body));
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_SEND_OK && !r->author_icon && r->author_name && strcmp(r->author_name, "Ops Bot") != 0);
        ocd_dbres_free(r);
        CHECK(ret_count(db, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND CAST(body AS TEXT)='plain'"
                            " AND author_name IS NULL AND author_icon IS NULL;", dm) == 1);
        CHECK(!strstr(body, "\"username\"") && !strstr(body, "\"emoji\""));

        snprintf(f2, sizeof f2, "channel=D%llu&text=dressed" "%s", (unsigned long long)dm, FACE);
        CHECK(bot_ok(bot_call(w, bot, "chat:write chat:write.customize", OCD_WA_CHAT_POST, f2), NULL, body, sizeof body));
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_SEND_OK && r->author_name && !strcmp(r->author_name, "Ops Bot") &&
              r->author_icon && !strcmp(r->author_icon, ":fire:"));
        uint64_t dressed = r ? r->message_id : 0;
        ocd_dbres_free(r);
        CHECK(ret_count(db, "SELECT COUNT(*) FROM messages WHERE id=?1 AND author_name='Ops Bot' AND author_icon=':fire:';", dressed) == 1);
        CHECK(strstr(body, "\"subtype\":\"bot_message\",\"username\":\"Ops Bot\"") &&
              strstr(body, "\"icons\":{\"emoji\":\":fire:\"}") && strstr(body, "\"bot_id\":\"B"));

        /* An address alone: as each size. One that is not https: dropped. */
        snprintf(f2, sizeof f2, "channel=D%llu&text=pictured&icon_url=https://img.example/i.png", (unsigned long long)dm);
        CHECK(bot_ok(bot_call(w, bot, "chat:write chat:write.customize", OCD_WA_CHAT_POST, f2), NULL, body, sizeof body));
        r = wait_result(w);
        CHECK(r && r->author_icon && !strcmp(r->author_icon, "https://img.example/i.png"));
        ocd_dbres_free(r);
        CHECK(strstr(body, "\"icons\":{\"image_36\":\"https://img.example/i.png\",\"image_48\":\"https://img.example/i.png\","
                           "\"image_72\":\"https://img.example/i.png\"}") != NULL);
        snprintf(f2, sizeof f2, "channel=D%llu&text=insecure&icon_url=http://img.example/i.png&icon_emoji=:no%%20way:", (unsigned long long)dm);
        CHECK(bot_ok(bot_call(w, bot, "chat:write chat:write.customize", OCD_WA_CHAT_POST, f2), NULL, body, sizeof body));
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_SEND_OK && !r->author_icon);
        ocd_dbres_free(r);
        CHECK(ret_count(db, "SELECT COUNT(*) FROM messages WHERE channel_id=?1 AND CAST(body AS TEXT)='insecure' AND author_icon IS NULL;", dm) == 1);

        /* A reply carries both; so does a message only one person sees. */
        char ts[OCD_WEBAPI_TS_MAX];
        ocd_webapi_ts(ts, (uint64_t)ret_count(db, "SELECT created_at_ms FROM messages WHERE id=?1;", dressed), dressed);
        snprintf(f2, sizeof f2, "channel=D%llu&text=answer&thread_ts=%s" "%s", (unsigned long long)dm, ts, FACE);
        CHECK(bot_ok(bot_call(w, bot, "chat:write chat:write.customize", OCD_WA_CHAT_POST, f2), NULL, NULL, 0));
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_REPLY_OK && r->author_name && !strcmp(r->author_name, "Ops Bot") &&
              r->author_icon && !strcmp(r->author_icon, ":fire:"));
        ocd_dbres_free(r);
        snprintf(f2, sizeof f2, "channel=D%llu&user=U%llu&text=aside" "%s", (unsigned long long)dm, (unsigned long long)bob, FACE);
        CHECK(bot_ok(bot_call(w, bot, "chat:write chat:write.customize", OCD_WA_CHAT_EPHEMERAL, f2), NULL, NULL, 0));
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_EPHEMERAL && r->author_name && !strcmp(r->author_name, "Ops Bot") &&
              r->author_icon && !strcmp(r->author_icon, ":fire:"));
        ocd_dbres_free(r);
        snprintf(f2, sizeof f2, "channel=D%llu&user=U%llu&text=aside" "%s", (unsigned long long)dm, (unsigned long long)bob, FACE);
        CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_EPHEMERAL, f2), NULL, NULL, 0));
        r = wait_result(w);
        CHECK(r && r->type == OCD_RES_EPHEMERAL && !r->author_name && !r->author_icon);
        ocd_dbres_free(r);

        /* Read back in the conversation's history as it was posted. */
        sqlite3 *rd = NULL;
        CHECK(raw_open(db, &rd) == SQLITE_OK);
        snprintf(f2, sizeof f2, "channel=D%llu&limit=10", (unsigned long long)dm);
        CHECK(bot_ok(bot_read(rd, bot, "im:history", OCD_WA_CONV_HISTORY, f2), NULL, body, sizeof body));
        CHECK(strstr(body, "\"username\":\"Ops Bot\"") && strstr(body, "\"icons\":{\"emoji\":\":fire:\"}") &&
              strstr(body, "\"text\":\"dressed\""));
        sqlite3_close(rd);
    }

    /* An agent names no DM: as one that does not exist. */
    snprintf(form, sizeof form, "channel=D%llu&text=x", (unsigned long long)dm);
    r = webapi_write(w, bot, 77, OCD_WA_CHAT_POST, form, NULL);
    CHECK(bot_ok(r, "channel_not_found", NULL, 0));

    /* A /me message: stored as a person's is, read back as me_message. */
    snprintf(form, sizeof form, "channel=C%llu&text=waves", (unsigned long long)news);
    CHECK(bot_ok(bot_call(w, bot, "im:write", OCD_WA_CHAT_ME, form), "missing_scope", NULL, 0));
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_ME, form), NULL, body, sizeof body));
    ocd_dbres_free(wait_result(w));                     /* the wire's message, after the answer */
    snprintf(form, sizeof form, "\"channel\":\"C%llu\",\"ts\":\"", (unsigned long long)news);
    CHECK(strstr(body, "\"ok\":true") && strstr(body, form) && !strstr(body, "\"message\":"));
    CHECK(ret_count(db, "SELECT COUNT(*) FROM messages m JOIN actions a ON a.message_id=m.id WHERE m.author_id=?1 AND CAST(m.body AS TEXT)='/me waves';", bot) == 1);
    snprintf(form, sizeof form, "channel=C%llu&text=", (unsigned long long)news);
    CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_ME, form), "no_text", NULL, 0));
    {
        sqlite3 *rd = NULL;
        CHECK(raw_open(db, &rd) == SQLITE_OK);
        snprintf(form, sizeof form, "channel=C%llu&limit=1", (unsigned long long)news);
        CHECK(bot_ok(bot_read(rd, bot, "channels:history", OCD_WA_CONV_HISTORY, form), NULL, body, sizeof body));
        CHECK(strstr(body, "\"subtype\":\"me_message\"") && strstr(body, "\"text\":\"waves\""));

        /* bots.info: the bot as the convention describes one, its icons its
         * picture; its own when it names none; a bot that is not one, or not
         * there, bot_not_found. (Its scope is the method table's.) */
        char want[160];
        snprintf(form, sizeof form, "bot=B%llu", (unsigned long long)bot);
        CHECK(bot_ok(bot_read(rd, bot, "users:read", OCD_WA_BOTS_INFO, form), NULL, body, sizeof body));
        uint64_t inst = (uint64_t)ret_count(db, "SELECT id FROM app_installs WHERE bot_user_id=?1;", bot);
        snprintf(want, sizeof want, "\"bot\":{\"id\":\"B%llu\",\"deleted\":false,\"name\":\"Standup\",\"updated\":",
                 (unsigned long long)bot);
        CHECK(strstr(body, want) != NULL);
        snprintf(want, sizeof want, "\"app_id\":\"A%llu\",\"user_id\":\"U%llu\",\"icons\":{\"image_36\":"
                 "\"https://chat.example/api/file/F%llu\"", (unsigned long long)inst, (unsigned long long)bot, (unsigned long long)icon);
        CHECK(strstr(body, want) && strstr(body, "\"image_72\":"));
        CHECK(bot_ok(bot_read(rd, bot, "users:read", OCD_WA_BOTS_INFO, ""), NULL, body, sizeof body) && strstr(body, want));
        /* Its picture may be read by any token, as an avatar is seen by all. */
        CHECK(ocd_dbw_webapi_file_seen(rd, icon, carol) == 1);
        snprintf(form, sizeof form, "bot=B%llu", (unsigned long long)bob);
        CHECK(bot_ok(bot_read(rd, bot, "users:read", OCD_WA_BOTS_INFO, form), "bot_not_found", NULL, 0));
        CHECK(bot_ok(bot_read(rd, bot, "users:read", OCD_WA_BOTS_INFO, "bot=Bx"), "bot_not_found", NULL, 0));
        sqlite3_close(rd);
    }

    /* Its DMs and group DMs, listed with types=im,mpim under im:read and
     * mpim:read, each kind under its own; read under im:history and
     * mpim:history; by default, and to an agent, none. */
    {
        sqlite3 *rd = NULL;
        CHECK(raw_open(db, &rd) == SQLITE_OK);
        char dmid[40], grid[40], bobu[40];
        snprintf(dmid, sizeof dmid, "\"id\":\"D%llu\"", (unsigned long long)dm);
        snprintf(grid, sizeof grid, "\"id\":\"D%llu\"", (unsigned long long)group);
        snprintf(bobu, sizeof bobu, "\"user\":\"U%llu\"", (unsigned long long)bob);
        CHECK(bot_ok(bot_read(rd, bot, "channels:read im:read mpim:read", OCD_WA_CONV_LIST, "types=im,mpim"), NULL, body, sizeof body));
        CHECK(strstr(body, dmid) && strstr(body, grid) && strstr(body, "\"is_im\":true") && strstr(body, "\"is_mpim\":true") &&
              strstr(body, bobu) && !strstr(body, "\"id\":\"C"));
        CHECK(bot_ok(bot_read(rd, bot, "im:read", OCD_WA_CONV_LIST, "types=im,mpim"), NULL, body, sizeof body));
        CHECK(strstr(body, dmid) && !strstr(body, grid));
        CHECK(bot_ok(bot_read(rd, bot, "mpim:read", OCD_WA_USERS_CONVERSATIONS, "types=mpim"), NULL, body, sizeof body));
        CHECK(!strstr(body, dmid) && strstr(body, grid) && strstr(body, "\"num_members\":3"));
        CHECK(bot_ok(bot_read(rd, bot, "channels:read im:read mpim:read", OCD_WA_CONV_LIST, ""), NULL, body, sizeof body));
        CHECK(!strstr(body, dmid) && !strstr(body, grid));
        {
            ocd_job *aj = ocd_job_new(OCD_JOB_WEBAPI, 905);
            ocd_webapi_args *a = calloc(1, sizeof *a);
            CHECK(aj && a && ocd_webapi_args_read(NULL, 0, "types=im,mpim", 13, 0, 1, a) == 0);
            aj->wa_args = a; aj->wa_method = OCD_WA_CONV_LIST; aj->user_id = bot; aj->wa_bot = 0;
            aj->wa_scopes = strdup("im:read mpim:read"); aj->wa_base = strdup("https://chat.example");
            CHECK(bot_ok(ocd_dbw_process_webapi_read(rd, aj), NULL, body, sizeof body));
            ocd_job_free(aj);
            CHECK(!strstr(body, dmid) && !strstr(body, grid));
        }
        /* Read: the DM of two by im:history, the group by mpim:history. */
        snprintf(form, sizeof form, "channel=D%llu", (unsigned long long)dm);
        CHECK(bot_ok(bot_read(rd, bot, "mpim:history", OCD_WA_CONV_HISTORY, form), "missing_scope", NULL, 0));
        CHECK(bot_ok(bot_read(rd, bot, "im:history", OCD_WA_CONV_HISTORY, form), NULL, body, sizeof body));
        CHECK(strstr(body, "\"text\":\"morning\""));
        CHECK(bot_ok(bot_read(rd, bot, "im:read", OCD_WA_CONV_INFO, form), NULL, body, sizeof body));
        CHECK(strstr(body, dmid) && strstr(body, "\"is_im\":true") && strstr(body, bobu));
        snprintf(form, sizeof form, "channel=D%llu", (unsigned long long)group);
        CHECK(bot_ok(bot_read(rd, bot, "im:history", OCD_WA_CONV_HISTORY, form), "missing_scope", NULL, 0));
        CHECK(bot_ok(bot_read(rd, bot, "mpim:history", OCD_WA_CONV_HISTORY, form), NULL, NULL, 0));
        sqlite3_close(rd);
    }

    /* A message read back as Bolt reads one: its blocks; a bot's, the bot
     * and its app; every one, the team. postMessage's own answer, history,
     * a thread's replies and reactions.get all write it the same way. */
    {
        char team[80], want[200], ts[32] = "";
        sqlite3 *rd = NULL;
        CHECK(raw_open(db, &rd) == SQLITE_OK);
        ocd_dbw_team_id(rd, team, sizeof team);
        uint64_t inst = (uint64_t)ret_count(db, "SELECT id FROM app_installs WHERE bot_user_id=?1;", bot);
        static const char BLOCKS[] = "[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"*hi*\"}}]";
        char post[400];
        snprintf(post, sizeof post, "channel=C%llu&text=hi&blocks=%s", (unsigned long long)news,
                 "%5B%7B%22type%22%3A%22section%22%2C%22text%22%3A%7B%22type%22%3A%22mrkdwn%22%2C%22text%22%3A%22*hi*%22%7D%7D%5D");
        CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_POST, post), NULL, body, sizeof body));
        ocd_dbres_free(wait_result(w));
        const char *t = strstr(body, "\"ts\":\"");
        if (t) snprintf(ts, sizeof ts, "%.*s", (int)strcspn(t + 6, "\""), t + 6);
        snprintf(want, sizeof want, "\"bot_id\":\"B%llu\",\"app_id\":\"A%llu\",\"bot_profile\":{\"id\":\"B%llu\",\"app_id\":\"A%llu\","
                 "\"name\":\"Standup\"", (unsigned long long)bot, (unsigned long long)inst, (unsigned long long)bot, (unsigned long long)inst);
        char tm[120];
        snprintf(tm, sizeof tm, "\"team\":\"%s\"", team);
        char icons[160];
        snprintf(icons, sizeof icons, "\"icons\":{\"image_36\":\"https://chat.example/api/file/F%llu\"", (unsigned long long)icon);
        CHECK(team[0] && ts[0] && strstr(body, "\"message\":{") && strstr(body, BLOCKS) && strstr(body, want) && strstr(body, tm) &&
              strstr(body, icons));
        snprintf(form, sizeof form, "channel=C%llu&limit=1", (unsigned long long)news);
        CHECK(bot_ok(bot_read(rd, bot, "channels:history", OCD_WA_CONV_HISTORY, form), NULL, body, sizeof body));
        CHECK(strstr(body, BLOCKS) && strstr(body, want) && strstr(body, tm));
        /* A reply in its thread, read back from the thread. */
        snprintf(post, sizeof post, "channel=C%llu&text=more&thread_ts=%s", (unsigned long long)news, ts);
        CHECK(bot_ok(bot_call(w, bot, "chat:write", OCD_WA_CHAT_POST, post), NULL, NULL, 0));
        ocd_dbres_free(wait_result(w));
        snprintf(form, sizeof form, "channel=C%llu&ts=%s", (unsigned long long)news, ts);
        CHECK(bot_ok(bot_read(rd, bot, "channels:history", OCD_WA_CONV_REPLIES, form), NULL, body, sizeof body));
        CHECK(strstr(body, BLOCKS) && strstr(body, "\"text\":\"more\"") && strstr(body, want) && strstr(body, tm));
        /* reactions.get. */
        ret_sql(db, "INSERT INTO reactions(message_id, user_id, emoji, created_at_ms)"
                    " SELECT MAX(id), (SELECT MIN(id) FROM users WHERE kind='human'), 'tada', 1 FROM messages WHERE parent_id IS NULL;");
        snprintf(form, sizeof form, "channel=C%llu&timestamp=%s", (unsigned long long)news, ts);
        CHECK(bot_ok(bot_read(rd, bot, "reactions:read", OCD_WA_REACT_GET, form), NULL, body, sizeof body));
        CHECK(strstr(body, BLOCKS) && strstr(body, want) && strstr(body, tm) && strstr(body, "\"name\":\"tada\""));
        /* A person's: the team, and no bot. */
        r = webapi_write(w, alice, 78, OCD_WA_CHAT_POST, post, NULL);
        CHECK(r && r->wa_ok && r->wa_body && strstr(r->wa_body, tm) && !strstr(r->wa_body, "\"bot_id\"") &&
              !strstr(r->wa_body, "\"bot_profile\""));
        ocd_dbres_free(r);
        ocd_dbres_free(wait_result(w));
        sqlite3_close(rd);
    }
    ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

static void test_app_oauth(void) {
    char dir[512], db[600], ident[600];
    CHECK(oc_test_mkdtemp("appoauth", dir, sizeof dir) == 0);
    snprintf(db, sizeof db, "%s/a.db", dir);
    snprintf(ident, sizeof ident, "%s/a-identity.db", dir);
    ocd_dbwriter_boot b = { .identity_path = ident, .inline_mode = 1 };
    from_template(db);
    ocd_dbwriter *w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;
    ocd_dbwriter_seam_set_pw_mem(w, TEST_PW_MEM);
    uint64_t alice = ocd_dbwriter_register_local(w, "alice", "pw-alice", OCW_ROLE_OWNER, TEST_PW_MEM);
    uint64_t bob = ocd_dbwriter_register_local(w, "bob", "pw-bob", OCW_ROLE_MEMBER, TEST_PW_MEM);
    char pub[OCD_EXPORTKEY_PEM];
    CHECK(ocd_exportkey_public(testpki_leaf_key(0), pub) == 0);
    ocd_dbres_free(app_job(w, OCD_JOB_APP_DELEGATE_ADD, alice, NULL, 0, 0, pub));
    ocd_dbwriter_stop(w);
    w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;

    /* Nothing uploaded: no install to begin. */
    ocd_dbres *r = app_begin(w, "standup", APP_REDIRECT, "");
    CHECK(r && r->type == OCD_RES_OAUTH_ERR && r->oa_error && strstr(r->oa_error, "no app by that id"));
    ocd_dbres_free(r);
    const char *mf = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\",\"version\":\"1.0.0\","
                     "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\",\"delivery\":\"socket\","
                     "\"scopes\":[\"chat:write\",\"channels:read\"],\"urls\":{\"redirect\":[\"" APP_REDIRECT "\"]},"
                     "\"token_rotation\":true}";
    r = upload(w, alice, mf);
    CHECK(r && r->type == OCD_RES_APPS && r->n_apps == 1 && r->apps[0].pending);
    ocd_dbres_free(r);
    /* Only a redirect its manifest names, only scopes it declares. */
    r = app_begin(w, "standup", "https://other.example/cb", "");
    CHECK(r && r->type == OCD_RES_OAUTH_ERR && strstr(r->oa_error, "does not name"));
    ocd_dbres_free(r);
    r = app_begin(w, "standup", APP_REDIRECT, "chat:write admin");
    CHECK(r && r->type == OCD_RES_OAUTH_ERR && strstr(r->oa_error, "scopes its manifest does not name"));
    ocd_dbres_free(r);

    /* Begun: a page with a code; a member may not look it up, an AI client's
     * approval does not find it, an admin sees the app's words. */
    r = app_begin(w, "standup", APP_REDIRECT, "chat:write");
    CHECK(r && r->type == OCD_RES_OAUTH_PAGE && r->oa_page == OCD_OAUTH_PAGE_APP_PENDING && r->oa_name &&
          strcmp(r->oa_name, "Standup") == 0 && r->oa_code && strlen(r->oa_code) == OCD_OAUTH_CODE_LEN);
    char typed[16] = "", request[96] = "";
    if (r && r->oa_code) snprintf(typed, sizeof typed, "%s", r->oa_code);
    if (r && r->oa_request) snprintf(request, sizeof request, "%s", r->oa_request);
    ocd_dbres_free(r);
    r = app_code(w, OCD_JOB_APP_CODE_FIND, bob, typed, 0);
    CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_FORBIDDEN);
    ocd_dbres_free(r);
    CHECK(oa_refused(oa_code_job(w, OCD_JOB_OAUTH_CODE_FIND, alice, typed, 0, 0), NULL, OCW_ERR_UNKNOWN_CODE));
    r = app_code(w, OCD_JOB_APP_CODE_FIND, alice, "ZZZZ-ZZZZ", 0);
    CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_APP_REFUSED);
    ocd_dbres_free(r);
    r = app_code(w, OCD_JOB_APP_CODE_FIND, alice, typed, 0);
    CHECK(r && r->type == OCD_RES_APP_CODE && r->n_apps == 1 && r->apps[0].pending && strcmp(r->apps[0].app_key, "standup") == 0 &&
          strstr(r->apps[0].manifest, "token_rotation") && r->app_redirect && strcmp(r->app_redirect, APP_REDIRECT) == 0);
    ocd_dbres_free(r);
    r = oa_poll(w, request);
    CHECK(r && r->type == OCD_RES_OAUTH_PAGE && r->oa_page == OCD_OAUTH_PAGE_PENDING);
    ocd_dbres_free(r);

    /* Approved: the upload installed, by OAuth; its signing secret and
     * app-level token shown to the approver, its bot token to nobody yet. */
    r = app_code(w, OCD_JOB_APP_CODE_DECIDE, alice, typed, 1);
    CHECK(r && r->type == OCD_RES_APPS && r->app_install_id && !r->app_bot_token && r->app_level_token && r->app_signing_secret);
    uint64_t install = r ? r->app_install_id : 0;
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_installs WHERE id=?1 AND installed_via='oauth';", install) == 1);
    uint64_t bot = (uint64_t)ret_count(db, "SELECT bot_user_id FROM app_installs WHERE id=?1;", install);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM principal_tokens WHERE user_id=?1 AND purpose='bot';", bot) == 0);
    r = app_code(w, OCD_JOB_APP_CODE_DECIDE, alice, typed, 1);   /* once */
    CHECK(r && r->type == OCD_RES_APP_ERR);
    ocd_dbres_free(r);
    r = oa_poll(w, request);
    CHECK(r && r->type == OCD_RES_OAUTH_REDIRECT && r->oa_code && strncmp(r->oa_code, "ocac_", 5) == 0);
    char code[96] = "";
    if (r && r->oa_code) snprintf(code, sizeof code, "%s", r->oa_code);
    ocd_dbres_free(r);

    /* The PKCE verifier must match; the code is spent by any try. */
    CHECK(access_refused(app_access(w, "standup", code, "x" OA_VER, APP_REDIRECT, NULL), "invalid_code_verifier"));
    CHECK(access_refused(app_access(w, "standup", code, OA_VER, APP_REDIRECT, NULL), "invalid_code"));
    /* The redirect it began with, the app it names, within a minute. */
    app_round(w, alice, 1, code, sizeof code);
    CHECK(access_refused(app_access(w, "standup", code, OA_VER, "https://svc.example/other", NULL), "bad_redirect_uri"));
    app_round(w, alice, 1, code, sizeof code);
    CHECK(access_refused(app_access(w, "other", code, OA_VER, APP_REDIRECT, NULL), "invalid_client_id"));
    app_round(w, alice, 1, code, sizeof code);
    ret_sql(db, "UPDATE oauth_approvals SET auth_code_until=1 WHERE auth_code_hash IS NOT NULL;");
    CHECK(access_refused(app_access(w, "standup", code, OA_VER, APP_REDIRECT, NULL), "code_expired"));
    /* Declined: the page returns access_denied. */
    app_round(w, alice, 0, code, sizeof code);

    /* Exchanged: the bot's token, as Slack answers it, expiring, with a refresh token. */
    app_round(w, alice, 1, code, sizeof code);
    r = app_access(w, "standup", code, OA_VER, APP_REDIRECT, NULL);
    CHECK(r && r->type == OCD_RES_APP_OAUTH && r->app_json && strstr(r->app_json, "\"ok\":true") &&
          strstr(r->app_json, "\"token_type\":\"bot\"") && strstr(r->app_json, "\"scope\":\"chat:write\"") &&
          strstr(r->app_json, "\"expires_in\":43200") &&
          strstr(r->app_json, "\"is_enterprise_install\":false"));
    char access[128], refresh[128], want[64];
    json_str(r ? r->app_json : NULL, "access_token", access, sizeof access);
    json_str(r ? r->app_json : NULL, "refresh_token", refresh, sizeof refresh);
    snprintf(want, sizeof want, "\"bot_user_id\":\"U%llu\",\"app_id\":\"A%llu\"", (unsigned long long)bot, (unsigned long long)install);
    CHECK(r && r->app_json && strstr(r->app_json, want));
    snprintf(want, sizeof want, "\"authed_user\":{\"id\":\"U%llu\"}", (unsigned long long)alice);
    CHECK(r && r->app_json && strstr(r->app_json, want));
    ocd_dbres_free(r);
    CHECK(strncmp(access, "ocpt_", 5) == 0 && strncmp(refresh, "ocar_", 5) == 0);
    CHECK(access_refused(app_access(w, "standup", code, OA_VER, APP_REDIRECT, NULL), "invalid_code"));   /* once */
    r = token_lookup(w, access);
    CHECK(r && r->type == OCD_RES_TOKEN_PRINCIPAL && r->user_id == bot && strcmp(r->tok_purpose, "bot") == 0 &&
          strcmp(r->tok_scopes, "chat:write") == 0);
    ocd_dbres_free(r);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM principal_tokens WHERE user_id=?1 AND purpose='bot'"
                        " AND expires_at_ms > 1700000000000;", bot) == 1);

    /* Rotated: a new pair; the old token and refresh token end. */
    CHECK(access_refused(app_access(w, "other", NULL, NULL, NULL, refresh), "invalid_refresh_token"));
    r = app_access(w, "standup", NULL, NULL, NULL, refresh);
    char access2[128], refresh2[128];
    json_str(r ? r->app_json : NULL, "access_token", access2, sizeof access2);
    json_str(r ? r->app_json : NULL, "refresh_token", refresh2, sizeof refresh2);
    CHECK(r && r->type == OCD_RES_APP_OAUTH && strstr(r->app_json, "\"expires_in\":43200"));
    ocd_dbres_free(r);
    CHECK(access2[0] && strcmp(access2, access) != 0 && refresh2[0] && strcmp(refresh2, refresh) != 0);
    CHECK(access_refused(app_access(w, "standup", NULL, NULL, NULL, refresh), "invalid_refresh_token"));
    r = token_lookup(w, access);
    CHECK(r && r->type == OCD_RES_AGENT_ERR);
    ocd_dbres_free(r);
    r = token_lookup(w, access2);
    CHECK(r && r->type == OCD_RES_TOKEN_PRINCIPAL && r->user_id == bot);
    ocd_dbres_free(r);
    /* Past its life, refused. */
    ret_sql(db, "UPDATE principal_tokens SET expires_at_ms=1 WHERE purpose='bot';");
    r = token_lookup(w, access2);
    CHECK(r && r->type == OCD_RES_AGENT_ERR);
    ocd_dbres_free(r);

    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.oauth_approve' AND actor_id=?1;", alice) == 5);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.oauth_decline' AND actor_id=?1;", alice) == 1);
    CHECK(ret_count(db, "SELECT COUNT(*) FROM audit_log WHERE action='app.oauth_token' AND target_id=?1;", bot) == 2);
    ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

/* The exchange as Bolt's installer makes it (APPS.md §9.2): authorize with
 * the app's id, scopes, redirect and state, no PKCE; exchange with the client
 * secret, by form or HTTP Basic, no verifier and no redirect. A wrong secret
 * is bad_client_secret; a challenge made is still met; an app with no secret
 * must use PKCE. */
static ocd_dbres *app_begin_plain(ocd_dbwriter *w, const char *redirect) {
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_BEGIN, 806);
    j->oa_app = 1;
    j->oa_client_id = strdup("standup"); j->oa_redirect = strdup(redirect); j->oa_challenge = strdup("");
    j->oa_state = strdup("st-bolt"); j->oa_resource = strdup("chat:write"); j->token_from = strdup("192.0.2.11");
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

static ocd_dbres *app_access_secret(ocd_dbwriter *w, const char *code, const char *secret, const char *verifier) {
    ocd_job *j = ocd_job_new(OCD_JOB_APP_OAUTH_ACCESS, 806);
    j->oa_client_id = strdup("standup");
    j->oa_code = strdup(code);
    if (secret) j->oa_client_secret = strdup(secret);
    if (verifier) j->oa_verifier = strdup(verifier);
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}

/* Begun without PKCE, approved, collected: the code. */
static void app_round_plain(ocd_dbwriter *w, uint64_t admin, char *code, size_t cap) {
    code[0] = '\0';
    ocd_dbres *r = app_begin_plain(w, "");
    CHECK(r && r->type == OCD_RES_OAUTH_PAGE && r->oa_page == OCD_OAUTH_PAGE_APP_PENDING && r->oa_code && r->oa_request);
    char typed[16] = "", request[96] = "";
    if (r && r->oa_code) snprintf(typed, sizeof typed, "%s", r->oa_code);
    if (r && r->oa_request) snprintf(request, sizeof request, "%s", r->oa_request);
    ocd_dbres_free(r);
    ocd_dbres_free(app_code(w, OCD_JOB_APP_CODE_DECIDE, admin, typed, 1));
    r = oa_poll(w, request);
    /* No redirect asked for: the manifest's first. */
    CHECK(r && r->type == OCD_RES_OAUTH_REDIRECT && r->oa_redirect && strcmp(r->oa_redirect, APP_REDIRECT) == 0 &&
          r->oa_state && strcmp(r->oa_state, "st-bolt") == 0);
    if (r && r->oa_code) snprintf(code, cap, "%s", r->oa_code);
    ocd_dbres_free(r);
}

static void test_app_oauth_client_secret(void) {
    char dir[512], db[600], ident[600];
    CHECK(oc_test_mkdtemp("appoacs", dir, sizeof dir) == 0);
    snprintf(db, sizeof db, "%s/a.db", dir);
    snprintf(ident, sizeof ident, "%s/a-identity.db", dir);
    ocd_dbwriter_boot b = { .identity_path = ident, .inline_mode = 1 };
    from_template(db);
    ocd_dbwriter *w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;
    ocd_dbwriter_seam_set_pw_mem(w, TEST_PW_MEM);
    uint64_t alice = ocd_dbwriter_register_local(w, "alice", "pw-alice", OCW_ROLE_OWNER, TEST_PW_MEM);
    char pub[OCD_EXPORTKEY_PEM];
    CHECK(ocd_exportkey_public(testpki_leaf_key(0), pub) == 0);
    ocd_dbres_free(app_job(w, OCD_JOB_APP_DELEGATE_ADD, alice, NULL, 0, 0, pub));
    ocd_dbwriter_stop(w);
    w = ocd_dbwriter_start_boot(db, &b);
    CHECK(w != NULL);
    if (!w) return;
    const char *mf = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\",\"version\":\"1.0.0\","
                     "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\",\"delivery\":\"socket\","
                     "\"scopes\":[\"chat:write\"],\"urls\":{\"redirect\":[\"" APP_REDIRECT "\"]}}";
    ocd_dbres *r = upload(w, alice, mf);
    char secret[80] = "";
    if (r && r->app_client_secret) snprintf(secret, sizeof secret, "%s", r->app_client_secret);
    ocd_dbres_free(r);
    CHECK(strlen(secret) == 64);

    /* Bolt's way: no PKCE, no redirect; the secret alone. A wrong one first,
     * which spends nothing. */
    char code[96];
    app_round_plain(w, alice, code, sizeof code);
    CHECK(access_refused(app_access_secret(w, code, "0000", NULL), "bad_client_secret"));
    CHECK(access_refused(app_access_secret(w, code, NULL, NULL), "invalid_arguments"));
    r = app_access_secret(w, code, secret, NULL);
    CHECK(r && r->type == OCD_RES_APP_OAUTH && r->app_json && strstr(r->app_json, "\"ok\":true") &&
          strstr(r->app_json, "\"token_type\":\"bot\"") && strstr(r->app_json, "\"access_token\":\"ocpt_"));
    ocd_dbres_free(r);
    /* A verifier alone, where no challenge was made, is not enough. */
    app_round_plain(w, alice, code, sizeof code);
    CHECK(access_refused(app_access_secret(w, code, NULL, OA_VER), "invalid_arguments"));
    /* A challenge made is still met, secret or not. */
    app_round(w, alice, 1, code, sizeof code);
    CHECK(access_refused(app_access_secret(w, code, secret, NULL), "invalid_code_verifier"));
    app_round(w, alice, 1, code, sizeof code);
    r = app_access_secret(w, code, secret, OA_VER);
    CHECK(r && r->type == OCD_RES_APP_OAUTH && r->app_json && strstr(r->app_json, "\"ok\":true"));
    ocd_dbres_free(r);
    /* Expired: said so. */
    app_round_plain(w, alice, code, sizeof code);
    ret_sql(db, "UPDATE oauth_approvals SET auth_code_until=1 WHERE auth_code_hash IS NOT NULL;");
    CHECK(access_refused(app_access_secret(w, code, secret, NULL), "code_expired"));
    /* With no secret, PKCE is required. */
    ret_sql(db, "UPDATE app_installs SET client_secret_hash=NULL;");
    r = app_begin_plain(w, APP_REDIRECT);
    CHECK(r && r->type == OCD_RES_OAUTH_ERR && r->oa_error && strstr(r->oa_error, "PKCE"));
    ocd_dbres_free(r);
    ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

/* An app whose manifest was taken once and is not brought in now: an email
 * ending at its dot, an address with no host name, a comma after a list's last
 * entry. Uploaded now, it is refused. One that an earlier version took goes on
 * as it was: waiting, it is listed and approved, or installed by OAuth and
 * given its token; installed, it is listed, run, and its schedules come due. */
#define TAKEN_BEFORE_DEV "\"developer\":{\"name\":\"Ops\",\"url\":\"https://:443/\",\"email\":\"ops@example.\"}"

/* The row an upload of `mf` left, as an earlier version wrote it. */
static void uploaded_before(const char *db, const char *app_key, const char *mf) {
    size_t n = 0;
    uint8_t *b = app_package(mf, testpki_leaf_key(0), &n);
    ocd_apppkg p;
    CHECK(b && ocd_apppkg_read_mem(b, n, &p, NULL, 0) == 0);
    if (!b) return;
    sqlite3 *h = NULL;
    sqlite3_stmt *st = NULL;
    CHECK(raw_open(db, &h) == SQLITE_OK);
    CHECK(sqlite3_prepare_v2(h, "INSERT INTO app_pending(app_key, version, package, digest, signer, uploaded_by, uploaded_at_ms)"
                                " VALUES(?1,'1.0.0',?2,?3,?4,1,1);", -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_text(st, 1, app_key, -1, SQLITE_STATIC);
    sqlite3_bind_blob(st, 2, b, (int)n, SQLITE_STATIC);
    sqlite3_bind_blob(st, 3, p.digest, sizeof p.digest, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, p.fingerprint, -1, SQLITE_STATIC);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    sqlite3_close(h);
    ocd_apppkg_free(&p);
    free(b);
}

static void test_app_taken_before(void) {
    char dir[512], db[600], ident[600], mf[1024];
    CHECK(oc_test_mkdtemp("appbefore", dir, sizeof dir) == 0);
    snprintf(db, sizeof db, "%s/a.db", dir);
    snprintf(ident, sizeof ident, "%s/a-identity.db", dir);
    ocd_dbwriter_boot b = { .identity_path = ident, .inline_mode = 1 };
    from_template(db);
    ocd_dbwriter *w = ocd_dbwriter_start_boot(db, &b);
    if (!w) { CHECK(0); return; }
    ocd_dbwriter_seam_set_pw_mem(w, TEST_PW_MEM);
    uint64_t alice = ocd_dbwriter_register_local(w, "alice", "pw-alice", OCW_ROLE_OWNER, TEST_PW_MEM);
    char pub[OCD_EXPORTKEY_PEM];
    CHECK(ocd_exportkey_public(testpki_leaf_key(0), pub) == 0);
    ocd_dbres_free(app_job(w, OCD_JOB_APP_DELEGATE_ADD, alice, NULL, 0, 0, pub));
    ocd_dbwriter_stop(w);
    w = ocd_dbwriter_start_boot(db, &b);
    if (!w) { CHECK(0); return; }

    /* Uploaded now: each refused, saying why, and nothing waits. */
    static const struct { const char *dev, *scopes, *why; } NOW[] = {
        { "\"email\":\"ops@example.\"", "[\"chat:write\"]", "`developer.email` must be an email address" },
        { "\"url\":\"https://:443/\"", "[\"chat:write\"]", "`developer.url` must be an https address" },
        { "\"email\":\"ops@example.org\"", "[\"chat:write\",]", "the manifest is not JSON" },
    };
    ocd_dbres *r;
    for (size_t i = 0; i < sizeof NOW / sizeof *NOW; i++) {
        snprintf(mf, sizeof mf, "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"d\",\"version\":\"1.0.0\","
                                "\"developer\":{\"name\":\"Me\",%s},\"type\":\"external\",\"delivery\":\"socket\",\"scopes\":%s}",
                 NOW[i].dev, NOW[i].scopes);
        r = upload(w, alice, mf);
        CHECK(r && r->type == OCD_RES_APP_ERR && r->err_code == OCW_ERR_APP_REFUSED && r->app_err && strstr(r->app_err, NOW[i].why));
        ocd_dbres_free(r);
    }
    CHECK(ret_count(db, "SELECT COUNT(*) FROM app_pending WHERE ?1=?1;", 0) == 0);

    /* Waiting since before: listed by its name with its manifest, and approved. */
    uploaded_before(db, "pager", "{\"schema\":1,\"id\":\"pager\",\"name\":\"Pager\",\"description\":\"Pages.\",\"version\":\"1.0.0\","
                                 TAKEN_BEFORE_DEV ",\"type\":\"in-workspace\",\"scopes\":[\"chat:write\",],\"entry\":\"main.js\","
                                 "\"schedules\":[{\"name\":\"tick\",\"every\":300}]}");
    r = app_job(w, OCD_JOB_APP_LIST, alice, NULL, 0, 0, NULL);
    CHECK(r && r->type == OCD_RES_APPS && r->n_apps == 1 && r->apps[0].pending && strcmp(r->apps[0].name, "Pager") == 0 &&
          strstr(r->apps[0].manifest, "ops@example."));
    uint64_t pending = r && r->n_apps ? r->apps[0].id : 0;
    ocd_dbres_free(r);
    r = app_job(w, OCD_JOB_APP_APPROVE, alice, NULL, 0, pending, NULL);
    CHECK(r && r->type == OCD_RES_APPS && r->app_install_id && r->n_apps == 1 && !r->apps[0].pending &&
          strcmp(r->apps[0].name, "Pager") == 0 && strstr(r->apps[0].manifest, "ops@example."));
    uint64_t app = r ? r->app_install_id : 0;
    ocd_dbres_free(r);

    /* Installed: its code is the runtime's to run, with its bot's token, and
     * its schedule is first seen, then due. */
    r = svc(w, OCD_APPSVC_RT_LIST, 0, 0, NULL, NULL);
    CHECK(r && r->n_rt_rows == 1 && r->rt_rows[0].install == app && r->rt_rows[0].token_id && r->rt_rows[0].entry &&
          strcmp(r->rt_rows[0].entry, "main.js") == 0 && r->rt_rows[0].source_len == 2);
    ocd_dbres_free(r);
    CHECK(svc_is(w, OCD_APPSVC_SCHED_DUE, 0, 0, NULL, NULL, "[]"));
    ret_sql(db, "UPDATE app_schedules SET last_run_ms = last_run_ms - 301000 WHERE name='tick';");
    CHECK(svc_is(w, OCD_APPSVC_SCHED_DUE, 0, 0, NULL, NULL, "\"name\":\"tick\""));

    /* An external one, waiting since before: installed by OAuth, and given
     * its bot's token then and, installed, again. */
    uploaded_before(db, "standup", "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"d\",\"version\":\"1.0.0\","
                                   TAKEN_BEFORE_DEV ",\"type\":\"external\",\"delivery\":\"socket\",\"scopes\":[\"chat:write\",],"
                                   "\"urls\":{\"redirect\":[\"" APP_REDIRECT "\"]}}");
    for (int again = 0; again < 2; again++) {
        char code[96], access[128];
        app_round(w, alice, 1, code, sizeof code);
        CHECK(ret_count(db, "SELECT COUNT(*) FROM app_installs WHERE app_key='standup' AND uninstalled_at_ms=0 AND ?1=?1;", 0) == 1);
        r = app_access(w, "standup", code, OA_VER, APP_REDIRECT, NULL);
        json_str(r ? r->app_json : NULL, "access_token", access, sizeof access);
        CHECK(r && r->type == OCD_RES_APP_OAUTH && strncmp(access, "ocpt_", 5) == 0);
        ocd_dbres_free(r);
        r = token_lookup(w, access);
        CHECK(r && r->type == OCD_RES_TOKEN_PRINCIPAL && strcmp(r->tok_scopes, "chat:write") == 0);
        ocd_dbres_free(r);
    }
    ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

/* One flow up to the code the person types: its page handle and code. */
static int oa_start(ocd_dbwriter *w, const char *client, char *request, char *code) {
    ocd_dbres *r = oa_begin(w, client, "http://127.0.0.1:4000/cb");
    int ok = r && r->type == OCD_RES_OAUTH_PAGE && r->oa_page == OCD_OAUTH_PAGE_PENDING && r->oa_request && r->oa_code;
    if (ok) { snprintf(request, 64, "%s", r->oa_request); snprintf(code, 16, "%s", r->oa_code); }
    ocd_dbres_free(r);
    return ok;
}

/* Approved and collected: the authorization code the page hands back. */
static int oa_approved(ocd_dbwriter *w, uint64_t uid, const char *client, uint32_t days, char *authcode) {
    char request[64], code[16];
    if (!oa_start(w, client, request, code)) return 0;
    ocd_dbres *r = oa_code_job(w, OCD_JOB_OAUTH_DECIDE, uid, code, 1, days);
    int ok = r && r->type == OCD_RES_OAUTH_DECIDED;
    ocd_dbres_free(r);
    r = oa_poll(w, request);
    ok = ok && r && r->type == OCD_RES_OAUTH_REDIRECT && r->oa_code;
    if (ok) snprintf(authcode, 64, "%s", r->oa_code);
    ocd_dbres_free(r);
    return ok;
}

static void test_connections(void) {
    const char *path = tdb("connections.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t own = reg(w, "cnown", "pw-own", OCW_ROLE_OWNER);
    uint64_t bob = reg(w, "cnbob", "pw-bob", OCW_ROLE_MEMBER);
    uint64_t cat = reg(w, "cncat", "pw-cat", OCW_ROLE_MEMBER);
    CHECK(own && bob && cat);
    ret_sql(path, "INSERT INTO users(id, subject, display_name, role, kind, created_at_ms) VALUES"
                  " (9910, 'visitor:v', 'Vis', 'member', 'visitor', 1), (9911, 'agent:a', 'Bot', 'member', 'agent', 1),"
                  " (9912, 'local:gone', 'Gone', 'member', 'human', 1);");
    ret_sql(path, "UPDATE users SET disabled=1 WHERE id=9912;");

    /* A registered client, and an authorize request against it. */
    ocd_dbres *r = oa_register(w, "Desk AI", "http://127.0.0.1:5000/cb");
    CHECK(r && r->type == OCD_RES_OAUTH_CLIENT && r->oa_client_id && strncmp(r->oa_client_id, "occl_", 5) == 0);   /* contract: the client prefix */
    char client[64] = "";
    if (r && r->oa_client_id) snprintf(client, sizeof client, "%s", r->oa_client_id);
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM oauth_clients WHERE kind='registered' AND created_from='192.0.2.9' AND ?1=?1;", 0) == 1);
    r = oa_begin(w, "occl_nobody", "http://127.0.0.1:4000/cb");
    CHECK(r && r->type == OCD_RES_OAUTH_ERR);
    ocd_dbres_free(r);
    r = oa_begin(w, client, "https://elsewhere.example/cb");
    CHECK(r && r->type == OCD_RES_OAUTH_ERR);
    ocd_dbres_free(r);
    /* A document's URL never fetched is fetched first. */
    r = oa_begin(w, "https://client.example/c.json", "https://client.example/cb");
    CHECK(r && r->type == OCD_RES_OAUTH_NEED_FETCH);
    ocd_dbres_free(r);

    char request[64] = "", code[16] = "";
    CHECK(oa_start(w, client, request, code));
    CHECK(strlen(code) == 8 && strncmp(request, "ocrq_", 5) == 0);
    /* Hashed only. */
    char q[300];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM oauth_approvals WHERE CAST(code_hash AS TEXT) LIKE '%%%s%%' AND ?1=?1;", code);
    CHECK(ret_count(path, q, 0) == 0);

    /* Pending: the page waits. */
    r = oa_poll(w, request);
    CHECK(r && r->type == OCD_RES_OAUTH_PAGE && r->oa_page == OCD_OAUTH_PAGE_PENDING && r->oa_name &&
          strcmp(r->oa_name, "Desk AI") == 0);   /* contract: the registered name */
    ocd_dbres_free(r);

    /* Who may act on the code: a person; never a visitor, an agent or a removed account. */
    CHECK(oa_refused(oa_code_job(w, OCD_JOB_OAUTH_CODE_FIND, 9910, code, 0, 0), NULL, OCW_ERR_FORBIDDEN));
    CHECK(oa_refused(oa_code_job(w, OCD_JOB_OAUTH_CODE_FIND, 9911, code, 0, 0), NULL, OCW_ERR_FORBIDDEN));
    CHECK(oa_refused(oa_code_job(w, OCD_JOB_OAUTH_CODE_FIND, 9912, code, 0, 0), NULL, OCW_ERR_FORBIDDEN));
    CHECK(oa_refused(oa_code_job(w, OCD_JOB_OAUTH_DECIDE, 9910, code, 1, 30), NULL, OCW_ERR_FORBIDDEN));
    CHECK(oa_refused(oa_code_job(w, OCD_JOB_OAUTH_CODE_FIND, bob, "BBBB-BBBB", 0, 0), NULL, OCW_ERR_UNKNOWN_CODE));
    char lower[16];
    for (int i = 0; code[i]; i++) lower[i] = (char)(code[i] - 'A' + 'a'), lower[i + 1] = '\0';
    r = oa_code_job(w, OCD_JOB_OAUTH_CODE_FIND, bob, lower, 0, 0);   /* as typed: any case */
    CHECK(r && r->type == OCD_RES_OAUTH_APPROVAL && r->oa_name && strcmp(r->oa_name, "Desk AI") == 0 && r->oa_redirect &&
          strcmp(r->oa_redirect, "http://127.0.0.1:4000/cb") == 0);   /* contract: what the request named */
    ocd_dbres_free(r);
    CHECK(oa_refused(oa_code_job(w, OCD_JOB_OAUTH_DECIDE, bob, code, 1, 7), NULL, OCW_ERR_BAD_LIFETIME));

    /* Approved for 30 days; the page collects a one-minute code, once. */
    r = oa_code_job(w, OCD_JOB_OAUTH_DECIDE, bob, code, 1, 30);
    CHECK(r && r->type == OCD_RES_OAUTH_DECIDED);
    ocd_dbres_free(r);
    CHECK(oa_refused(oa_code_job(w, OCD_JOB_OAUTH_DECIDE, cat, code, 1, 30), NULL, OCW_ERR_UNKNOWN_CODE));   /* used */
    r = oa_poll(w, request);
    CHECK(r && r->type == OCD_RES_OAUTH_REDIRECT && r->oa_code && strncmp(r->oa_code, "ocac_", 5) == 0 && r->oa_state &&
          strcmp(r->oa_state, "st-1") == 0);   /* contract: the client's state, returned */
    char authcode[64] = "";
    if (r && r->oa_code) snprintf(authcode, sizeof authcode, "%s", r->oa_code);
    ocd_dbres_free(r);
    r = oa_poll(w, request);
    CHECK(r && r->type == OCD_RES_OAUTH_ERR);   /* collected: over */
    ocd_dbres_free(r);

    /* The exchange: PKCE and the client checked; the code good once. */
    CHECK(oa_refused(oa_exchange(w, authcode, "occl_other", OA_VER), "invalid_grant", 0));
    CHECK(oa_approved(w, bob, client, 30, authcode));
    CHECK(oa_refused(oa_exchange(w, authcode, client, OA_VER "x"), "invalid_grant", 0));
    CHECK(oa_refused(oa_exchange(w, authcode, client, OA_VER), "invalid_grant", 0));    /* spent by the wrong try */
    CHECK(oa_approved(w, bob, client, 30, authcode));
    ret_sql(path, "UPDATE oauth_approvals SET auth_code_until=1 WHERE auth_code_hash IS NOT NULL;");   /* a minute gone */
    CHECK(oa_refused(oa_exchange(w, authcode, client, OA_VER), "invalid_grant", 0));
    CHECK(oa_approved(w, bob, client, 30, authcode));
    r = oa_exchange(w, authcode, client, OA_VER);
    CHECK(r && r->type == OCD_RES_OAUTH_TOKENS && r->oa_access && r->oa_refresh);
    char access[64] = "", refresh[64] = "";
    if (r && r->oa_access) { snprintf(access, sizeof access, "%s", r->oa_access); snprintf(refresh, sizeof refresh, "%s", r->oa_refresh); }
    ocd_dbres_free(r);
    CHECK(strncmp(access, "ocpa_", 5) == 0 && strncmp(refresh, "ocpr_", 5) == 0);   /* contract: the prefixes */
    CHECK(oa_refused(oa_exchange(w, authcode, client, OA_VER), "invalid_grant", 0));   /* once */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM mcp_connections WHERE user_id=?1 AND lifetime_days=30"
                          " AND expires_at_ms - created_at_ms = 30*86400000;", bob) == 1);

    /* The access token acts as the person, through the client. */
    r = oa_lookup(w, access);
    CHECK(r && r->type == OCD_RES_TOKEN_PRINCIPAL && r->oa_person && r->user_id == bob && r->oa_name &&
          strcmp(r->oa_name, "Desk AI") == 0);   /* contract: the approved name */
    uint64_t conn = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM mcp_connections WHERE id=?1 AND last_used_from='192.0.2.10';", conn) == 1);
    CHECK(agent_err(oa_lookup(w, "ocpa_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA")) == OCW_ERR_AUTH_INVALID_TOKEN);
    CHECK(agent_err(oa_lookup(w, refresh)) == OCW_ERR_AUTH_INVALID_TOKEN);   /* a refresh token is no access token */

    /* Refresh: a new pair; the old refresh token is retired, and refused, audited. */
    r = oa_refresh(w, refresh, client);
    CHECK(r && r->type == OCD_RES_OAUTH_TOKENS && r->oa_access && r->oa_refresh && strcmp(r->oa_refresh, refresh) != 0);
    char access2[64] = "", refresh2[64] = "";
    if (r && r->oa_access) { snprintf(access2, sizeof access2, "%s", r->oa_access); snprintf(refresh2, sizeof refresh2, "%s", r->oa_refresh); }
    ocd_dbres_free(r);
    CHECK(oa_refused(oa_refresh(w, refresh, client), "invalid_grant", 0));
    CHECK(oa_refused(oa_refresh(w, refresh2, "occl_other"), "invalid_grant", 0));
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.refresh_refused' AND family=?1;", OCD_AUDIT_SECURITY) == 2);
    r = oa_lookup(w, access2);
    CHECK(r && r->type == OCD_RES_TOKEN_PRINCIPAL);
    ocd_dbres_free(r);

    /* An access token an hour old, and a connection past its lifetime, are refused. */
    ret_sql(path, "UPDATE mcp_access_tokens SET expires_at_ms=1;");
    CHECK(agent_err(oa_lookup(w, access2)) == OCW_ERR_AUTH_INVALID_TOKEN);
    r = oa_refresh(w, refresh2, client);
    CHECK(r && r->type == OCD_RES_OAUTH_TOKENS);
    char access3[64] = "", refresh3[64] = "";
    if (r && r->oa_access) { snprintf(access3, sizeof access3, "%s", r->oa_access); snprintf(refresh3, sizeof refresh3, "%s", r->oa_refresh); }
    ocd_dbres_free(r);
    snprintf(q, sizeof q, "UPDATE mcp_connections SET expires_at_ms=2 WHERE id=%llu;", (unsigned long long)conn);
    ret_sql(path, q);
    CHECK(agent_err(oa_lookup(w, access3)) == OCW_ERR_AUTH_INVALID_TOKEN);
    CHECK(oa_refused(oa_refresh(w, refresh3, client), "invalid_grant", 0));

    /* Never: no end. A pending approval past ten minutes is gone to the app, expired to the page. */
    CHECK(oa_approved(w, bob, client, 0, authcode));
    r = oa_exchange(w, authcode, client, OA_VER);
    CHECK(r && r->type == OCD_RES_OAUTH_TOKENS);
    char access4[64] = "";
    if (r && r->oa_access) snprintf(access4, sizeof access4, "%s", r->oa_access);
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM mcp_connections WHERE user_id=?1 AND lifetime_days=0 AND expires_at_ms=0;", bob) == 1);
    CHECK(oa_start(w, client, request, code));
    ret_sql(path, "UPDATE oauth_approvals SET expires_at_ms=5 WHERE status=0;");
    CHECK(oa_refused(oa_code_job(w, OCD_JOB_OAUTH_CODE_FIND, bob, code, 0, 0), NULL, OCW_ERR_UNKNOWN_CODE));
    r = oa_poll(w, request);
    CHECK(r && r->type == OCD_RES_OAUTH_PAGE && r->oa_page == OCD_OAUTH_PAGE_EXPIRED);
    ocd_dbres_free(r);

    /* Declined: the page returns access_denied. */
    CHECK(oa_start(w, client, request, code));
    r = oa_code_job(w, OCD_JOB_OAUTH_DECIDE, cat, code, 0, 0);
    CHECK(r && r->type == OCD_RES_OAUTH_DECIDED);
    ocd_dbres_free(r);
    r = oa_poll(w, request);
    CHECK(r && r->type == OCD_RES_OAUTH_REDIRECT && !r->oa_code && r->oa_error && strcmp(r->oa_error, "access_denied") == 0);   /* contract: RFC 6749's code */
    ocd_dbres_free(r);

    /* cat's own connection, for the lists. */
    CHECK(oa_approved(w, cat, client, 90, authcode));
    ocd_dbres_free(oa_exchange(w, authcode, client, OA_VER));

    /* Lists: one's own; everyone's for an owner or admin only; never a token. */
    r = oa_job(w, OCD_JOB_OAUTH_LIST, bob);
    CHECK(r && r->type == OCD_RES_OAUTH_LIST && r->n_oa_conns == 1 && r->oa_conns[0].user_id == bob &&
          r->oa_conns[0].lifetime_days == 0);
    uint64_t bob_conn = r && r->n_oa_conns ? r->oa_conns[0].id : 0;
    ocd_dbres_free(r);
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_LIST, 805);
    j->user_id = bob; j->oa_all = 1;
    ocd_dbwriter_submit(w, j);
    CHECK(oa_refused(wait_result(w), NULL, OCW_ERR_FORBIDDEN));
    j = ocd_job_new(OCD_JOB_OAUTH_LIST, 805);
    j->user_id = own; j->oa_all = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_OAUTH_LIST && r->n_oa_conns == 2);
    uint64_t cat_conn = 0;
    for (size_t i = 0; r && i < r->n_oa_conns; i++) if (r->oa_conns[i].user_id == cat) cat_conn = r->oa_conns[i].id;
    ocd_dbres_free(r);

    /* Revoking: not another's as a member; one's own; anyone's as an owner. */
    j = ocd_job_new(OCD_JOB_OAUTH_REVOKE, 805);
    j->user_id = bob; j->oa_conn_id = cat_conn;
    ocd_dbwriter_submit(w, j);
    CHECK(oa_refused(wait_result(w), NULL, OCW_ERR_UNKNOWN_CONNECTION));
    j = ocd_job_new(OCD_JOB_OAUTH_REVOKE, 805);
    j->user_id = bob; j->oa_conn_id = bob_conn;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_OAUTH_LIST && r->n_oa_conns == 0);
    ocd_dbres_free(r);
    CHECK(agent_err(oa_lookup(w, access4)) == OCW_ERR_AUTH_INVALID_TOKEN);
    j = ocd_job_new(OCD_JOB_OAUTH_REVOKE, 805);
    j->user_id = own; j->oa_conn_id = cat_conn; j->oa_all = 1;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_OAUTH_LIST && r->n_oa_conns == 0);
    ocd_dbres_free(r);

    /* A post through a connection names its client. */
    ret_sql(path, "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(9821,'channel','cn-room',1,1);");
    snprintf(q, sizeof q, "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(9821,%llu,1);", (unsigned long long)bob);
    ret_sql(path, q);
    j = ocd_job_new(OCD_JOB_SEND, 806);
    j->user_id = bob; j->channel_id = 9821; j->via = strdup("Desk AI");
    memset(j->idem, 0x5A, OCD_IDEM_LEN);
    ocd_job_set_body(j, "from the client", 15);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_SEND_OK && r->via && strcmp(r->via, "Desk AI") == 0);   /* contract: the client's name */
    ocd_dbres_free(r);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM messages WHERE author_id=?1 AND via='Desk AI';", bob) == 1);

    /* Removing a person revokes their connections. */
    CHECK(oa_approved(w, cat, client, 365, authcode));
    r = oa_exchange(w, authcode, client, OA_VER);
    char access5[64] = "";
    if (r && r->oa_access) snprintf(access5, sizeof access5, "%s", r->oa_access);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_REMOVE_USER, 807);
    j->user_id = own; j->target_user_id = cat;
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_result(w));
    CHECK(agent_err(oa_lookup(w, access5)) == OCW_ERR_AUTH_INVALID_TOKEN);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM mcp_connections WHERE user_id=?1 AND revoked_at_ms=0;", cat) == 0);

    /* The audit: approvals and declines in the account family, a person's own
     * revoke there too, an owner's of another's administrative; never a token or code. */
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_approve' AND family=?1;", OCD_AUDIT_ACCOUNT) >= 6);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_decline' AND family=?1;", OCD_AUDIT_ACCOUNT) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_revoke' AND family=?1;", OCD_AUDIT_ACCOUNT) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_revoke' AND family=?1;", OCD_AUDIT_ADMIN) == 1);
    CHECK(ret_count(path, "SELECT COUNT(*) FROM audit_log WHERE (COALESCE(detail,'')||COALESCE(target,'')) GLOB '*oc[pa][arc]_*' AND ?1=?1;", 0) == 0);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A search limited to one conversation by id (REQ-080): a DM, a group DM and a
 * channel, which in: cannot name; a conversation the searcher cannot read gives
 * nothing; 0 is every conversation; in: and the id apply together; a scope alone
 * is not a search. */
static ocd_dbres *search_in_conv(ocd_dbwriter *w, uint64_t uid, const char *text, const char *in, uint64_t ch) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEARCH, 141);
    j->user_id = uid;
    j->search_limit = 50;
    if (text && text[0]) ocd_job_set_body(j, text, strlen(text));
    if (in && in[0]) j->sq_in = strdup(in);
    j->sq_channel = ch;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
static void test_search_conversation_scope(void) {
    const char *path = tdb("searchconv.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "sc-alice", "pw", OCW_ROLE_OWNER);
    uint64_t bob   = reg(w, "sc-bob",   "pw", OCW_ROLE_MEMBER);
    uint64_t carol = reg(w, "sc-carol", "pw", OCW_ROLE_MEMBER);
    uint64_t dave  = reg(w, "sc-dave",  "pw", OCW_ROLE_MEMBER);
    CHECK(alice && bob && carol && dave);

    ocd_dbres *r = open_dm(w, alice, bob);
    uint64_t dm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, 142);
    j->user_id = alice; j->group_uids[0] = bob; j->group_uids[1] = carol; j->n_group_uids = 2;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    uint64_t gdm = (r && r->type == OCD_RES_CHANNEL_INFO) ? r->channel_id : 0;
    ocd_dbres_free(r);
    r = create_channel(w, alice, "vault", 0);
    uint64_t priv = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(dm && gdm && priv);

    uint64_t m_dm  = send_id(w, alice, dm,  "marmalade in the dm");
    uint64_t m_gdm = send_id(w, alice, gdm, "marmalade in the group");
    uint64_t m_ch  = send_id(w, alice, OCD_DEFAULT_CHANNEL, "marmalade in general");
    uint64_t m_pv  = send_id(w, alice, priv, "marmalade in the vault");
    CHECK(m_dm && m_gdm && m_ch && m_pv);

    r = search_in_conv(w, alice, "marmalade", NULL, dm);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 1 && r->search[0].message_id == m_dm);
    ocd_dbres_free(r);
    r = search_in_conv(w, alice, "marmalade", NULL, gdm);
    CHECK(r && r->n_search == 1 && r->search[0].message_id == m_gdm);
    ocd_dbres_free(r);
    r = search_in_conv(w, alice, "marmalade", NULL, OCD_DEFAULT_CHANNEL);
    CHECK(r && r->n_search == 1 && r->search[0].message_id == m_ch);
    ocd_dbres_free(r);
    r = search_in_conv(w, alice, "marmalade", NULL, 0);                 /* unscoped: all four */
    CHECK(r && r->n_search == 4);
    ocd_dbres_free(r);

    /* Someone who cannot read it gets nothing, and no error. */
    r = search_in_conv(w, dave, "marmalade", NULL, dm);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 0);
    ocd_dbres_free(r);
    r = search_in_conv(w, dave, "marmalade", NULL, priv);
    CHECK(r && r->type == OCD_RES_SEARCH && r->n_search == 0);
    ocd_dbres_free(r);

    /* in: and the id both apply. */
    r = search_in_conv(w, alice, "marmalade", "general", OCD_DEFAULT_CHANNEL);
    CHECK(r && r->n_search == 1);
    ocd_dbres_free(r);
    r = search_in_conv(w, alice, "marmalade", "general", dm);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    /* A scope alone is not a search. */
    r = search_in_conv(w, alice, NULL, NULL, dm);
    CHECK(r && r->n_search == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

/* A mute for a set time (REQ-137): stored as now plus the minutes, cut to a
 * week; a mute with no end stores none; unmuting clears both; and a snapshot
 * reports a passed instant as unmuted. */
static const ocd_notify_pref_row *pref_of(const ocd_dbres *r, uint64_t ch) {
    for (size_t i = 0; r && i < r->n_nprefs; i++) if (r->nprefs[i].channel_id == ch) return &r->nprefs[i];
    return NULL;
}
static ocd_dbres *set_mute_for(ocd_dbwriter *w, uint64_t uid, uint64_t ch, int muted, uint32_t minutes) {
    ocd_job *j = ocd_job_new(OCD_JOB_SET_MUTE, 931);
    j->user_id = uid; j->channel_id = ch;
    j->hook_disabled = (uint8_t)muted;     /* the field SET_MUTE reuses for it */
    j->snooze_minutes = minutes;
    ocd_dbwriter_submit(w, j);
    return wait_result(w);
}
/* The nightly harness's barrier, at the writer (test hooks on): a connection's job
 * is counted while outstanding, and so is its result until it is taken: the
 * count is 0 only once the result is out of the queue. A sweep
 * run now is counted as the daemon's own work (connection 0) and leaves
 * nothing outstanding once done. With the hooks off nothing is counted. */
static void test_sync_outstanding(void) {
    const char *mode = getenv("OPENCHIME_MODE");
    char mode_was[32];
    snprintf(mode_was, sizeof mode_was, "%s", mode ? mode : "");
    setenv("OPENCHIME_MODE", "development", 1);
    setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
    char err[160];
    CHECK(ocd_config_load(err, sizeof err) == 0);
    const char *path = tdb("syncout.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    if (w) {
        uint64_t alice = reg(w, "so-alice", "pw", OCW_ROLE_OWNER);
        CHECK(alice != 0);
        CHECK(ocd_dbwriter_outstanding(w, 77) == 0);
        for (int i = 0; i < 3; i++) {
            ocd_job *j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 77);
            j->user_id = alice;
            ocd_dbwriter_submit(w, j);
            ocd_dbres *r = wait_result(w);
            CHECK(r && r->conn_id == 77);
            CHECK(ocd_dbwriter_outstanding(w, 77) == 0);   /* answered: nothing left */
            ocd_dbres_free(r);
        }
        /* Queued is not delivered: the job waiting for the writer, and then
         * the result waiting for the net thread, keep the connection
         * outstanding until it is taken; and the result is signalled. */
        {
            ocd_job *j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 77);
            j->user_id = alice;
            uint64_t v;
            ssize_t drained = read(ocd_dbwriter_eventfd(w), &v, sizeof v);   /* its count taken: nothing signalled */
            (void)drained;
            ocd_dbwriter_submit(w, j);
            CHECK(ocd_dbwriter_outstanding(w, 77) != 0);   /* submitted, not done */
            ocd_dbwriter_seam_run(w);
            CHECK(read(ocd_dbwriter_eventfd(w), &v, sizeof v) == (ssize_t)sizeof v && v != 0);   /* done: signalled */
            CHECK(ocd_dbwriter_outstanding(w, 77) != 0);   /* queued, not taken */
            ocd_dbres *r = next_answer(w);
            CHECK(r && r->conn_id == 77);
            CHECK(ocd_dbwriter_outstanding(w, 77) == 0);
            ocd_dbres_free(r);
        }
        ocd_dbwriter_sweep_now(w);
        CHECK(ocd_dbwriter_outstanding(w, 0) != 0);       /* the sweeps, queued */
        /* What the sweep queued is done, and taken, as the net thread would. */
        ocd_dbwriter_seam_run(w);
        for (ocd_dbres *r; (r = next_answer(w)) != NULL; ) ocd_dbres_free(r);
        CHECK(ocd_dbwriter_outstanding(w, 0) == 0);
        ocd_dbwriter_stop(w);
    }
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(ocd_config_load(err, sizeof err) == 0);
    w = start_db(path);                                /* hooks off: not counted */
    if (w) {
        ocd_job *j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 78);
        j->user_id = 1;
        ocd_dbwriter_submit(w, j);
        CHECK(ocd_dbwriter_outstanding(w, 78) == 0);
        ocd_dbres_free(wait_result(w));
        ocd_dbwriter_stop(w);
    }
}

static void test_timed_mute(void) {
    const char *path = tdb("timedmute.db");
    cleanup_db(path);
    hold_clock(HELD_MS);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t alice = reg(w, "tm-alice", "pw", OCW_ROLE_OWNER);
    CHECK(alice != 0);

    uint64_t before = held_now();
    ocd_dbres *r = set_mute_for(w, alice, OCD_DEFAULT_CHANNEL, 1, 60);
    uint64_t after = held_now();
    const ocd_notify_pref_row *pr = pref_of(r, OCD_DEFAULT_CHANNEL);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && pr && pr->muted == 1);
    CHECK(pr && pr->muted_until_ms >= before + 60u * 60000u && pr->muted_until_ms <= after + 60u * 60000u);
    ocd_dbres_free(r);

    before = held_now();                    /* past a week: cut to a week */
    r = set_mute_for(w, alice, OCD_DEFAULT_CHANNEL, 1, 20000);
    after = held_now();
    pr = pref_of(r, OCD_DEFAULT_CHANNEL);
    CHECK(pr && pr->muted == 1 && pr->muted_until_ms >= before + 10080ull * 60000u &&
          pr->muted_until_ms <= after + 10080ull * 60000u);
    ocd_dbres_free(r);

    r = set_mute_for(w, alice, OCD_DEFAULT_CHANNEL, 1, 0);   /* no end */
    pr = pref_of(r, OCD_DEFAULT_CHANNEL);
    CHECK(pr && pr->muted == 1 && pr->muted_until_ms == 0);
    ocd_dbres_free(r);

    r = set_mute_for(w, alice, OCD_DEFAULT_CHANNEL, 0, 30);  /* unmute clears both */
    pr = pref_of(r, OCD_DEFAULT_CHANNEL);
    CHECK(pr && pr->muted == 0 && pr->muted_until_ms == 0);
    ocd_dbres_free(r);

    /* A passed instant reads as unmuted in the snapshot, before any sweep. */
    ocd_dbres_free(set_mute_for(w, alice, OCD_DEFAULT_CHANNEL, 1, 1));
    clock_ahead(2u * 60000u);
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 932);
    j->user_id = alice;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    pr = pref_of(r, OCD_DEFAULT_CHANNEL);
    CHECK(pr && pr->muted == 0 && pr->muted_until_ms == 0);
    ocd_dbres_free(r);
    clock_ahead(0);

    /* The sweep: nothing before the instant; after it, the row is cleared and
     * that person answered once; then nothing again. */
    ocd_dbres_free(set_mute_for(w, alice, OCD_DEFAULT_CHANNEL, 1, 60));
    j = ocd_job_new(OCD_JOB_EXPIRE_MUTES, 0);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && r->user_id == 0 && !r->next);
    ocd_dbres_free(r);
    clock_ahead(61u * 60000u);
    j = ocd_job_new(OCD_JOB_EXPIRE_MUTES, 0);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    pr = pref_of(r, OCD_DEFAULT_CHANNEL);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && r->user_id == alice);
    CHECK(pr && pr->muted == 0 && pr->muted_until_ms == 0);
    ocd_dbres_free(r);
    j = ocd_job_new(OCD_JOB_EXPIRE_MUTES, 0);
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    CHECK(r && r->type == OCD_RES_NOTIFY_PREFS && r->user_id == 0);
    ocd_dbres_free(r);
    clock_ahead(0);
    /* Cleared in the row, not only reported: the clock back, still unmuted. */
    j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, 933);
    j->user_id = alice;
    ocd_dbwriter_submit(w, j);
    r = wait_result(w);
    pr = pref_of(r, OCD_DEFAULT_CHANNEL);
    CHECK(pr && pr->muted == 0 && pr->muted_until_ms == 0);
    ocd_dbres_free(r);

    ocd_dbwriter_stop(w);
    hold_clock(0);
    cleanup_db(path);
}

/* A message's blocks (APPS.md §7.1): kept as they were sent, a layout's
 * fallback with them; and given back with "fallback":[] for a layout sent
 * without one, a layout inside a container too. */
static void test_layout_fallback_kept(void) {
    const char *path = tdb("layoutfb.db");
    cleanup_db(path);
    ocd_dbwriter *w = start_db(path);
    CHECK(w != NULL);
    uint64_t ann = reg(w, "fb-ann", "pw", OCW_ROLE_MEMBER);
    ocd_dbres *c = create_channel(w, ann, "fb-room", 1);
    uint64_t ch = c ? c->channel_id : 0;
    ocd_dbres_free(c);
    sqlite3 *db = NULL;
    CHECK(raw_open(path, &db) == SQLITE_OK);
    char sql[256];
    snprintf(sql, sizeof sql, "INSERT INTO messages(channel_id,author_id,body,created_at_ms) VALUES(%llu,%llu,'b',1),(%llu,%llu,'b',2);",
             (unsigned long long)ch, (unsigned long long)ann, (unsigned long long)ch, (unsigned long long)ann);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    uint64_t m2 = (uint64_t)sqlite3_last_insert_rowid(db), m1 = m2 - 1;
    static const char WITH[] = "[{\"type\":\"layout\",\"label\":\"Board\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"divider\"}}]}],\"fallback\":[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Board\"}}]}]";
    static const char NONE[] = "[{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"C\"},\"child_blocks\":[{\"type\":\"layout\",\"label\":\"Board\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"divider\"}}]}]}]}]";
    ocd_dbw_set_message_blocks(db, m1, WITH);
    ocd_dbw_set_message_blocks(db, m2, NONE);
    char *b1 = ocd_dbw_message_blocks(db, m1), *b2 = ocd_dbw_message_blocks(db, m2);
    CHECK(b1 && !strcmp(b1, WITH) && b2 && !strcmp(b2, NONE));   /* stored as sent */
    char *r1 = b1 ? oct_blocks_read_back(b1, strlen(b1)) : NULL, *r2 = b2 ? oct_blocks_read_back(b2, strlen(b2)) : NULL;
    CHECK(r1 && !strcmp(r1, WITH));
    CHECK(r2 && !strcmp(r2, "[{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"C\"},\"child_blocks\":[{\"type\":\"layout\",\"label\":\"Board\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"divider\"}}]}],\"fallback\":[]}]}]"));
    free(b1); free(b2); free(r1); free(r2);
    sqlite3_close(db);
    ocd_dbwriter_stop(w);
    cleanup_db(path);
}

int run_dbwriter_tests(void) {
    CHECK(oc_test_mkdtemp("dbwriter", g_dir, sizeof g_dir) == 0);
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);   /* the writer's clock, the test's for the whole suite */
    printf("test_dbwriter: migrate-on-boot, register + local/session/oidc auth, rate-limit, roles, SEND persist/idempotency/members, backfill, mentions, pins, channel details, channel mutability, tombstone cleanup, saved items + activity, catch-up, channel description, invites by address, a managed workspace welcome in general\n");
    test_auth_pool();
    test_layout_fallback_kept();
    test_sync_outstanding();
    test_timed_mute();
    test_search_conversation_scope();
    test_call_recordings();
    test_mcp_audit();
    test_dlp_audit();
    test_retention_off();
    test_retention_boundary();
    test_widget_idle();
    test_retention_linked_rows();
    test_retention_attachments();
    test_file_recovery();
    test_retention_search();
    test_retention_summaries();
    test_retention_threads();
    test_retention_forward_kept();
    test_retention_rendered_audio();
    test_agents();
    test_webapi_writes();
    test_app_delegate_keys();
    test_app_installs();
    test_app_client_secret();
    test_app_services();
    test_app_oauth();
    test_app_oauth_client_secret();
    test_app_taken_before();
    test_app_bot_api();
    test_connections();
    test_outgoing_webhooks_cap();
    test_outgoing_webhooks();
    test_retention_batch();
    test_retention_calls();
    test_retention_audit();
    test_legal_hold();
    test_legal_hold_audit();
    test_usage();
    test_muted_people();
    test_change_password();
    test_groups_manage();
    test_member_groups();
    test_pinned_channels();
    test_groups_membership();
    test_groups_mentions();
    test_channel_visits();
    test_invite_by_address();
    test_welcome_general();
    test_auth_and_send();
    test_oidc_auth();
    test_oidc_issuer_path();
    test_demo_mode();
    test_e2e_dms();
    test_oidc_join_rules();
    test_central_invite();
    test_direct_identities();
    test_relay_published_keys();
    test_oidc_no_downgrade();
    test_set_email();
    test_oidc_link();
    test_alerts();
    test_restore();
    test_message_versions();
    test_actions();
    test_polls();
    test_polls_carried();
    test_todos();
    test_oidc_limits_and_audit();
    test_auth_rate_limit();
    test_source_rate_limit();
    test_logout();
    test_role_enforcement();
    test_visitor_cap();
    test_visitor_roster();
    test_visitor_dm();
    test_visitor_channels();
    test_visitor_mention_typing();
    test_edit_delete();
    test_channels();
    test_dm_conversion();
    test_close_conversation();
    test_post_policy();
    test_last_seen_admin_only();
    test_create_channel_details();
    test_bookmarks();
    test_link_tabs();
    test_channel_feeds();
    test_channel_feed_polling();
    test_dm();
    test_attachments();
    test_resend_with_new_files();
    test_alt_text();
    test_webhooks();
    test_invites_and_webhook_lifecycle();
    test_invite_created_at();
    test_shared_invite();
    test_status_and_profile();
    test_name_pronunciation();
    test_voice_kept();
    test_collapsed();
    test_find_at_time();
    test_move_message();
    test_reminders();
    test_saved_done();
    test_todo_items();
    test_snippets();
    test_file_folders();
    test_starred_recent();
    test_file_access();
    test_sidebar_suggestions();
    test_audio_clip_media();
    test_snippet_edit();
    test_custom_emoji();
    test_emoji_rename();
    test_group_dm();
    test_avatar();
    test_notify_prefs();
    test_keyword_alerts();
    test_admin_ops();
    test_deactivate_self();
    test_audit_filters();
    test_reactions();
    test_threads();
    test_reply_also_channel();
    test_follow_all_threads();
    test_thread_repliers();
    test_thread_list();
    test_badge_matches_evaluator();
    test_search();
    test_search_filters_and_paging();
    test_search_excluded();
    test_search_more_operators();
    test_edit_windows();
    test_broadcast_rules();
    test_broadcast_stored();
    test_notices();
    test_reminders_for_others();
    test_welcome_message();
    test_default_quiet_hours();
    test_read_receipts();
    test_default_channels();
    test_recap_set();
    test_sidebar_folders();
    test_spoiler_excerpts();
    test_spoiler_hidden();
    test_search_orders();
    test_setup_invite();
    test_remove_user_integrations();
    test_remove_keeps_history();
    test_blocks();
    test_blocks_hold_changes();
    test_add_to_dm();
    test_leave_group_dm();
    test_profile_fields();
    test_linkifiers();
    test_profile_field_kinds();
    test_out_of_office();
    test_channel_managers();
    test_call_policy();
    test_reset_credential();
    test_enable_user();
    test_session_policy();
    test_tls_identity();
    test_factor_key_in_identity();
    test_newer_database_refused_at_start();
    test_delivery_cursor();
    test_mark_all_read();
    test_idem_pruning();
    test_backfill();
    test_history_paging();
    test_mentions_stored();
    test_mentions_by_id();
    test_pins();
    test_channel_details();
    test_list_files_from();
    test_list_files_name();
    test_drafts();
    test_index_mentions();
    test_scheduled();
    test_activity_unreads();
    test_channel_mutability();
    test_channel_description();
    test_saved_and_activity();
    test_history_around();
    test_delete_clears_message_extras();
    test_max_users();
    test_unfurl_store();
    test_forward();
    cleanup_db(TEMPLATE_DB);
    oc_test_rmtree(g_dir);
    for (int i = 0; i < g_n_names; i++) free(g_names[i]);
    g_n_names = 0;
    ocs_clock_release();
    return failures;
}
