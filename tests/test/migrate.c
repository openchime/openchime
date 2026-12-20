/* Unit tests for the schema migrations runner (ARCH-27, docs/details/TESTING.md §2.2).
 * Links migrate.c's object (TESTING.md §2.1) and the vendored SQLite.
 * All tests run against in-memory databases — no files touched. */

#include "ocd/migrate.h"
#include "check.h"
#include "oct/action.h"

#include <string.h>

static sqlite3 *open_mem(void) {
    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        printf("  FAIL could not open :memory: db\n");
        failures++;
    }
    return db;
}

static int table_exists(sqlite3 *db, const char *name) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    int found = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    return found;
}

static int scalar(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    int v = (sqlite3_step(st) == SQLITE_ROW) ? sqlite3_column_int(st, 0) : -1;
    sqlite3_finalize(st);
    return v;
}

/* A controlled two-step set for exercising the runner itself. */
static const ocd_migration TWO[] = {
    { 1, "CREATE TABLE t1 (x);" },
    { 2, "CREATE TABLE t2 (y);" },
};

static void test_fresh_apply(void) {
    sqlite3 *db = open_mem();
    CHECK(ocd_schema_version(db) == 0);              /* no schema_version table yet */

    char *err = NULL;
    CHECK(ocd_migrate(db, TWO, 2, &err) == SQLITE_OK);
    CHECK(err == NULL);
    CHECK(ocd_schema_version(db) == 2);
    CHECK(table_exists(db, "t1"));
    CHECK(table_exists(db, "t2"));
    sqlite3_close(db);
}

static void test_idempotent_rerun(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, TWO, 2, &err) == SQLITE_OK);
    /* Re-running applies nothing and does not error on the existing tables. */
    CHECK(ocd_migrate(db, TWO, 2, &err) == SQLITE_OK);
    CHECK(err == NULL);
    CHECK(ocd_schema_version(db) == 2);
    CHECK(scalar(db, "SELECT COUNT(*) FROM schema_version;") == 2);
    sqlite3_close(db);
}

static void test_resume_partial(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    /* Apply only step 1... */
    CHECK(ocd_migrate(db, TWO, 1, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 1);
    CHECK(table_exists(db, "t1") && !table_exists(db, "t2"));
    /* ...then the full set applies only the remaining step 2. */
    CHECK(ocd_migrate(db, TWO, 2, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 2);
    CHECK(table_exists(db, "t2"));
    sqlite3_close(db);
}

static void test_failure_rolls_back(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    const ocd_migration bad[] = {
        { 1, "CREATE TABLE ok (x);" },
        { 2, "CREATE TABLE ok (x);" },   /* fails: table already exists */
    };
    int rc = ocd_migrate(db, bad, 2, &err);
    CHECK(rc != SQLITE_OK);
    CHECK(err != NULL);                  /* a message was produced */
    sqlite3_free(err);
    /* Step 1 committed; the failed step 2 left the version at 1. */
    CHECK(ocd_schema_version(db) == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM schema_version;") == 1);
    sqlite3_close(db);
}

static void test_embedded_schema(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate_default(db, &err) == SQLITE_OK);
    CHECK(err == NULL);
    CHECK(ocd_schema_version(db) == 137);   /* + reactions/threads/FTS/cursors/identity/attachments/webhooks/notify/client_settings/enrollment/mute/drafts/scheduled/snooze/schedule/keywords/threads/upload-idempotency/forwards/video-media/read-aloud/call-events/identities/invite-address/channel-description/credential-version/user-groups/tls-certificate/local-issuer/alerts/delete-holds/second-step/credential-resets/passkeys/actions/summaries/summary-queue/summary-notices/mentions-indexed/invite-uses/argon2id/encrypted-dms/polls/system-user/own-quiet-hours/read-receipts/invite-created/collapsed/user-kind/unspoiled-search/reply-also-channel/follow-threads/reminders/active-days/muted-people/snippets/blocks/profile-fields/out-of-office/channel-managers/emoji-aliases/audit-channel/todo-lists/exported-video/calls/image-previews/rendered-audio-uses/principal-tokens/mcp-connections/outgoing-webhooks/timed-mute/search-excluded/held-originals/history-floor/alt-text/profile-kinds/timed-mute/timed-mute/timed-mute/timed-mute/timed-mute/timed-mute/timed-mute/timed-mute/timed-mute/timed-mute/todo-items/file-summaries/timed-mute/call-policy/file-folders/scim-external-id/video-transcripts/widget-sessions/pronunciation/named-drafts/search-channels/channel-feeds/invited-by/snippet-edits/summary-watchers/reserved-folders/link-tabs/email/mail-in/group-disabled/apps/app-client-secret/delivery-first-at/author-icon/user-tokens */

    const char *tables[] = { "held_originals", "drafts", "scheduled_messages", "users", "channels", "channel_members",
                             "messages", "sent_messages",
                             "sessions", "local_credentials", "invites", "reactions",
                             "messages_fts", "delivery_cursors",
                             "attachments", "webhooks", "notification_prefs",
                             "client_settings", "audit_log", "rendered_audio",
                             "user_identities", "actions", "polls", "poll_options", "poll_votes",
                             "user_active_days", "muted_users",
                             "blocks", "withheld_messages",
                             "profile_fields", "profile_field_values",
                             "channel_managers",
                             "custom_emoji_aliases",
                             "todo_lists", "todo_tasks",
                             "calls", "call_participants", "call_invitees", "call_events",
                             "call_recordings", "call_transcripts", "call_transcript_lines",
                             "call_transcripts_fts", "attachment_previews", "principal_tokens", "app_installs", "app_files", "app_pending",
                             "oauth_clients", "oauth_approvals", "mcp_connections", "mcp_access_tokens",
                             "outgoing_webhooks", "outgoing_webhook_channels", "webhook_deliveries" };

    for (size_t i = 0; i < sizeof tables / sizeof tables[0]; i++) {
        CHECK(table_exists(db, tables[i]));
    }

    /* 0002 added users.role, defaulting to 'member' (ARCH-60); 0003 added
     * users.disabled, defaulting to 0 (REQ-033). */
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,created_at_ms) VALUES(9,'s9',0);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM users WHERE id=9 AND role='member' AND disabled=0;") == 1);

    /* message ids are strictly increasing (ARCH-43): seed a user + channel,
     * insert two messages, check the second id exceeds the first. */
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|sub',0);"
        "INSERT INTO channels(id,kind,created_at_ms) VALUES(1,'channel',0);"
        "INSERT INTO messages(channel_id,author_id,body,created_at_ms) VALUES(1,1,'a',1);"
        "INSERT INTO messages(channel_id,author_id,body,created_at_ms) VALUES(1,1,'b',2);",
        NULL, NULL, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT MAX(id) > MIN(id) FROM messages;") == 1);

    /* 0042: a rendering is cached per (handle, model version), so the same text
     * under a new model is another row rather than an overwrite, and the same
     * pair twice is refused (REQ-293, ARCH-111). */
    CHECK(sqlite3_exec(db,
        "INSERT INTO rendered_audio(handle,model_version,blob_key,bytes,duration_ms,created_at_ms,last_used_ms)"
        " VALUES(x'0102',    'voice-1', 'k1', 10, 100, 1, 1),"
        "       (x'0102',    'voice-2', 'k2', 10, 100, 1, 1),"
        "       (x'0203',    'voice-1', 'k3', 10, 100, 1, 1);",
        NULL, NULL, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM rendered_audio;") == 3);
    CHECK(sqlite3_exec(db,
        "INSERT INTO rendered_audio(handle,model_version,blob_key,bytes,duration_ms,created_at_ms,last_used_ms)"
        " VALUES(x'0102','voice-1','again',10,100,1,1);",
        NULL, NULL, NULL) != SQLITE_OK);
    /* 0042 also gave users a voice, absent until the daemon picks one. */
    CHECK(scalar(db, "SELECT COUNT(*) FROM users WHERE id=9 AND voice_id IS NULL;") == 1);

    /* the kind CHECK constraint rejects an invalid channel kind */
    CHECK(sqlite3_exec(db,
        "INSERT INTO channels(id,kind,created_at_ms) VALUES(2,'bogus',0);",
        NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

/* 0044 files existing OIDC accounts as (issuer, subject) rows, and leaves alone
 * what is not one: a local account, and a string with no second bar. */
static void test_identity_backfill(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 43, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,email,created_at_ms) VALUES"
        "(1,'oidc:https://auth.openchime.io|https://accounts.google.com|1234','a@x.example',7),"
        "(2,'oidc:https://auth.openchime.io|https://login.microsoftonline.com/t/v2.0|ab|cd',NULL,8),"
        "(3,'local:dana',NULL,9),"
        "(4,'oidc:https://auth.openchime.io|nobar',NULL,10),"
        "(5,'oidc:https://auth.openchime.io|trailing|',NULL,11);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, ocd_migrations_count, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM user_identities;") == 2);
    CHECK(scalar(db, "SELECT COUNT(*) FROM user_identities WHERE user_id=1 AND "
                     "issuer='https://accounts.google.com' AND subject='1234' AND "
                     "email='a@x.example' AND email_verified=0 AND first_seen_ms=7;") == 1);
    /* The issuer ends at the FIRST bar after central's: a subject may hold one. */
    CHECK(scalar(db, "SELECT COUNT(*) FROM user_identities WHERE user_id=2 AND "
                     "issuer='https://login.microsoftonline.com/t/v2.0' AND subject='ab|cd';") == 1);
    /* One person, one row. */
    CHECK(sqlite3_exec(db, "INSERT INTO user_identities(user_id,issuer,subject,first_seen_ms,"
                           "last_login_ms) VALUES(3,'https://accounts.google.com','1234',0,0);",
                       NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

/* 0056 states libs/octext/src/oct/action.c's rule in SQL to backfill existing messages; the
 * two must give the same answer for every body, so each fixture is asked of
 * both. A call event and a tombstone are never actions; a webhook's label is
 * kept; a forward's excerpt is asked the same question. */
static void test_action_backfill(void) {
    static const char *const bodies[] = {
        "/me is away", "/me    waves", "/me waves  ", "/me waves\nand leaves", "/me /me",
        "/me \xC3\xA9tudie", "\xC3\xA9 /me x", "/me", "/me ", "/me    ", "/me \nwaves", "/me \twaves",
        "/me \r\nwaves", "/me\twaves", "/mewaves", "/mex waves", " /me waves", "/ME waves",
        "me waves", "", "plain text",
    };
    const int n = (int)(sizeof bodies / sizeof bodies[0]);
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 55, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'local:ada',1);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(1,'channel','general',1,1);",
        NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_stmt *st = NULL;
    /* Each body twice: as a blob, the way the send path stores it, and as text,
     * the way a restore does. A blob never equals a text literal, so a rule
     * that forgot the first would pass on the second alone. */
    sqlite3_prepare_v2(db, "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES(?,1,1,?,?);",
                       -1, &st, NULL);
    for (int i = 0; i < 2 * n; i++) {
        const char *b = bodies[i % n];
        sqlite3_bind_int(st, 1, i + 1);
        if (i < n) sqlite3_bind_blob(st, 2, b, (int)strlen(b), SQLITE_STATIC);
        else       sqlite3_bind_text(st, 2, b, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 3, 100 + i);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    CHECK(sqlite3_exec(db,
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,author_name) "
        "  VALUES(901,1,1,'/me deploys',5,'GitHub CI');"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,kind) VALUES(902,1,1,'/me called',6,1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,deleted_at_ms) VALUES(903,1,1,NULL,7,8);"
        "INSERT INTO forwards(message_id,src_channel,src_message,src_author,excerpt,n_attach) VALUES"
        "  (1,1,901,1,'/me   deploys',0),(2,1,902,1,'/me',0),(3,1,903,1,'plain',0),"
        "  (4,1,901,1,CAST('/me ships' AS BLOB),0);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, ocd_migrations_count, &err) == SQLITE_OK);

    sqlite3_prepare_v2(db, "SELECT text_start, text_len, actor_id, actor_name IS NULL, created_at_ms "
                           "FROM actions WHERE message_id=?;", -1, &st, NULL);
    for (int i = 0; i < 2 * n; i++) {
        uint32_t ws = 0, wl = 0;
        int want = oct_action_parse(bodies[i % n], strlen(bodies[i % n]), &ws, &wl);
        sqlite3_bind_int(st, 1, i + 1);
        int got = sqlite3_step(st) == SQLITE_ROW;
        int same = got == want && (!got || ((uint32_t)sqlite3_column_int(st, 0) == ws &&
                                            (uint32_t)sqlite3_column_int(st, 1) == wl &&
                                            sqlite3_column_int(st, 2) == 1 && sqlite3_column_int(st, 3) == 1 &&
                                            sqlite3_column_int(st, 4) == 100 + i));
        if (!same) printf("    backfill disagrees with the rule on body %d\n", i);
        CHECK(same);
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    CHECK(scalar(db, "SELECT COUNT(*) FROM actions WHERE message_id=901 AND actor_name='GitHub CI' "
                     "AND text_start=4 AND text_len=7;") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM actions WHERE message_id IN (902,903);") == 0);
    CHECK(scalar(db, "SELECT COUNT(*) FROM forwards WHERE message_id=1 AND src_action=1 AND excerpt='deploys';") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM forwards WHERE message_id=2 AND src_action=0 AND excerpt='/me';") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM forwards WHERE message_id=3 AND src_action=0 AND excerpt='plain';") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM forwards WHERE message_id=4 AND src_action=1 AND excerpt='ships';") == 1);
    /* One row per message. */
    CHECK(sqlite3_exec(db, "INSERT INTO actions(message_id,channel_id,actor_id,text_start,text_len,created_at_ms) "
                           "VALUES(1,1,1,4,1,0);", NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

/* 0064 moves the identity into a database of its own (ARCH-66b): the rows an
 * upgraded box had go with it, and the copies in the data are gone. */
static void test_identity_moves_out(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 63, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO server_identity VALUES(1,'CERT','KEY',1);"
        "INSERT INTO enrollment VALUES(1,'PK','aud-1','active',2,1);"
        "INSERT INTO local_issuer VALUES(1,'IKEY','iss-1',1);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate_default(db, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM ident.server_identity WHERE cert_pem='CERT';") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM ident.enrollment WHERE audience='aud-1' AND state='active';") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM ident.local_issuer WHERE issuer='iss-1';") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM ident.factor_key;") == 0);
    const char *moved[] = { "server_identity", "enrollment", "acme_account", "tls_certificate", "local_issuer" };
    for (size_t i = 0; i < sizeof moved / sizeof moved[0]; i++) CHECK(!table_exists(db, moved[i]));
    sqlite3_close(db);
}

/* A database begun again beside an identity kept from before takes the kept
 * one: the new database's own first identity is not copied over it. */
static void test_kept_identity_wins(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate_attach_identity(db, NULL, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "CREATE TABLE ident.server_identity (id INTEGER PRIMARY KEY CHECK (id = 1), cert_pem TEXT NOT NULL,"
        "  key_pem TEXT NOT NULL, created_at_ms INTEGER NOT NULL);"
        "INSERT INTO ident.server_identity VALUES(1,'KEPT','KEPTKEY',1);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 63, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO main.server_identity VALUES(1,'NEW','NEWKEY',2);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate_default(db, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM ident.server_identity WHERE cert_pem='KEPT';") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM ident.server_identity;") == 1);
    sqlite3_close(db);
}

/* The identity is copied out of the data in a transaction of its own before
 * 0064 runs: two WAL databases do not commit atomically together, so 0064's
 * drop must never be able to land without the copy. Here 0064 fails and rolls
 * back, and the copy made before it is in the identity all the same. */
static void test_identity_copied_before_0064(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 63, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO server_identity VALUES(1,'CERT','KEY',1);", NULL, NULL, NULL) == SQLITE_OK);
    ocd_migration set[64];
    memcpy(set, ocd_migrations, sizeof set);
    set[63].sql = "SELECT no_such_function();";
    CHECK(set[63].version == 64);
    CHECK(ocd_migrate(db, set, 64, &err) != SQLITE_OK);
    sqlite3_free(err); err = NULL;
    CHECK(ocd_schema_version(db) == 63);
    CHECK(scalar(db, "SELECT COUNT(*) FROM ident.server_identity WHERE cert_pem='CERT';") == 1);
    CHECK(table_exists(db, "server_identity"));
    CHECK(ocd_migrate_default(db, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM ident.server_identity;") == 1);
    CHECK(!table_exists(db, "server_identity"));
    sqlite3_close(db);
}

/* A database a newer daemon wrote is refused before anything is written. */
/* 0071: every existing row is a person, and a kind outside the four is
 * refused. */
static void test_user_kind(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 70, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,created_at_ms) VALUES"
                           "(1,'local:dana',1),(2,'oidc:x|y',2);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, ocd_migrations_count, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM users WHERE kind='human';") == 2);
    CHECK(sqlite3_exec(db, "INSERT INTO users(subject,created_at_ms,kind) VALUES"
                           "('visitor:a',3,'visitor'),('agent:b',4,'agent'),('bot:c',5,'bot');",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO users(subject,created_at_ms,kind) VALUES('x:d',6,'robot');",
                       NULL, NULL, NULL) != SQLITE_OK);
    CHECK(sqlite3_exec(db, "UPDATE users SET kind=NULL WHERE id=1;", NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

static int fts_hits(sqlite3 *db, const char *word) {
    char *sql = sqlite3_mprintf("SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH %Q;", word);
    int n = scalar(db, sql);
    sqlite3_free(sql);
    return n;
}

/* 0072: the index leaves out what a spoiler hides, and messages written before
 * it are indexed again that way; the rest are found as before, and the index
 * stays whole through later writes. */
static void test_spoilers_reindexed(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 71, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(1,'channel','general',1,1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES"
        "(1,1,1,'the killer is >!the butler!< obviously',1),"
        "(2,1,1,'Before\n```spoiler Ending\nShe survives.\n```\nAfter',2),"
        "(3,1,1,'plain words about a gardener',3),"
        "(4,1,1,'an arrow >! with no closer gardener',4);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(fts_hits(db, "butler") == 1);                  /* before: hidden text found */
    CHECK(ocd_migrate(db, ocd_migrations, ocd_migrations_count, &err) == SQLITE_OK);
    CHECK(fts_hits(db, "butler") == 0);
    CHECK(fts_hits(db, "survives") == 0);
    CHECK(fts_hits(db, "killer") == 1);
    CHECK(fts_hits(db, "obviously") == 1);
    CHECK(fts_hits(db, "Ending") == 1);                  /* a label is shown, so found */
    CHECK(fts_hits(db, "After") == 1);
    CHECK(fts_hits(db, "gardener") == 2);                /* picked by the test, no spoiler */
    /* Later writes, on this connection, keep it whole. */
    CHECK(sqlite3_exec(db,
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES(5,1,1,'new >!secret!< text',5);"
        "UPDATE messages SET body='the killer is the butler' WHERE id=1;"
        "DELETE FROM messages WHERE id=2;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(fts_hits(db, "secret") == 0 && fts_hits(db, "text") == 1);
    CHECK(fts_hits(db, "butler") == 1 && fts_hits(db, "obviously") == 0);
    CHECK(fts_hits(db, "Ending") == 0);
    CHECK(sqlite3_exec(db, "INSERT INTO messages_fts(messages_fts, rank) VALUES('integrity-check', 0);",
                       NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
}

/* 0073: a reply also in the channel is a flag on its row; every row before it
 * reads 0, and nothing else about the row changes. */
static void test_also_channel(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 72, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(1,'channel','general',1,1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES(1,1,1,'root',1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,parent_id) VALUES(2,1,1,'reply',2,1);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, ocd_migrations_count, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM messages WHERE also_channel=0;") == 2);
    CHECK(scalar(db, "SELECT parent_id FROM messages WHERE id=2;") == 1);
    sqlite3_close(db);
}

/* Outgoing webhooks (0092), from 0090: the three tables are made; a webhook
 * keeps its sealed secret as written, its channels are one row each, and a
 * delivery is due by its index. */
/* A mute for a set time (0093), from 0092: the column is added, an existing
 * mute reads as one with no end, and a timed one keeps its instant. */
/* When each member last opened each channel (0099): every member already in
 * one reads 0, which a list reads as the join time. */
static void test_channel_visits_0099(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 98, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','general',1,1);"
        "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(7,1,55);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 99, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 99);
    CHECK(scalar(db, "SELECT last_visit_ms FROM channel_members WHERE channel_id=7 AND user_id=1;") == 0);
    CHECK(scalar(db, "SELECT joined_at_ms FROM channel_members WHERE channel_id=7 AND user_id=1;") == 55);
    sqlite3_close(db);
}

/* An edited message's earlier versions (0101): an empty table, a message's
 * kept in order. */
static void test_message_versions_0101(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 101, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 101);
    CHECK(scalar(db, "SELECT COUNT(*) FROM message_versions;") == 0);
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','general',1,1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES(5,7,1,'now',1);"
        "INSERT INTO message_versions(message_id,body,replaced_at_ms) VALUES(5,'first',2),(5,'second',3);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT replaced_at_ms FROM message_versions WHERE message_id=5 ORDER BY id DESC LIMIT 1;") == 3);
    sqlite3_close(db);
}

/* Reminders (0102): the five repeats, and no other. */
static void test_reminders_0102(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 102, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 102);
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
                           "INSERT INTO reminders(creator_id,target_user_id,text,next_at_ms,repeat,created_at_ms) "
                           "VALUES(1,1,'a',5,'weekdays',0),(1,1,'b',6,'monthly',0);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO reminders(creator_id,target_user_id,text,next_at_ms,repeat,created_at_ms) "
                           "VALUES(1,1,'c',7,'hourly',0);", NULL, NULL, NULL) != SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM reminders;") == 2);
    sqlite3_close(db);
}

/* A thread's summary (0103): a queued request names its thread, 0 for a span. */
static void test_summary_root_0103(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 102, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO summary_requests(user_id,channel_id,start_ms,end_ms,created_at_ms) VALUES(1,2,0,5,0);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 103, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT root_id FROM summary_requests;") == 0);
    sqlite3_close(db);
}

/* Recently deleted files (0104): every file from before reads as never detached. */
static void test_file_recovery_0104(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 103, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
                           "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','general',1,1);"
                           "INSERT INTO attachments(id,channel_id,uploader_id,storage_key,filename,mime,size,created_at_ms) "
                           "VALUES(3,7,1,'k','a.txt','text/plain',1,0);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 104, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT detached_at_ms + detached_by FROM attachments WHERE id=3;") == 0);
    sqlite3_close(db);
}

/* To-do (0109), from 0108: a saved item kept, not done; the to-do table, empty,
 * taking an item. */
static void test_todo_items_0109(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 108, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','general',1,1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES(5,7,1,'hi',1);"
        "INSERT INTO saved_items(user_id,message_id,created_at_ms) VALUES(1,5,2);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 109, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM saved_items WHERE done_at_ms IS NULL;") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM todo_items;") == 0);
    CHECK(sqlite3_exec(db, "INSERT INTO todo_items(user_id,text,created_at_ms) VALUES(1,'Send the report',3);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM todo_items WHERE done_at_ms IS NULL AND due_ms IS NULL;") == 1);
    sqlite3_close(db);
}

/* A text file's summary (0110), from 0109: a request names no file until one is given. */
static void test_file_summaries_0110(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 109, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO summary_requests(user_id,channel_id,start_ms,end_ms,created_at_ms) VALUES(1,7,0,1,1);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 110, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT attachment_id FROM summary_requests;") == 0);
    sqlite3_close(db);
}

/* Who may start calls (0112), from 0111: every channel there was lets everyone. */
static void test_call_policy_0112(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 111, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','general',1,1);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 112, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 112);
    CHECK(scalar(db, "SELECT call_policy FROM channels WHERE id=7;") == 0);
    sqlite3_close(db);
}

/* File folders (0113), from 0112: the two tables are made; a folder's files
 * go with it, and with their attachment. */
static void test_file_folders_0113(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 112, &err) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 113, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 113);
    CHECK(sqlite3_exec(db,
        "PRAGMA foreign_keys=ON;"
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','general',1,1);"
        "INSERT INTO attachments(id,channel_id,uploader_id,storage_key,filename,mime,size,created_at_ms) VALUES(3,7,1,'k3','a','text/plain',1,1);"
        "INSERT INTO attachments(id,channel_id,uploader_id,storage_key,filename,mime,size,created_at_ms) VALUES(4,7,1,'k4','b','text/plain',1,1);"
        "INSERT INTO file_folders(id,user_id,name,position) VALUES(10,1,'Contracts',0);"
        "INSERT INTO file_folders(id,user_id,name,position) VALUES(11,1,'Design',1);"
        "INSERT INTO file_folder_items(folder_id,attachment_id,added_at_ms) VALUES(10,3,1),(10,4,1),(11,3,1);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "DELETE FROM file_folders WHERE id=10;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM file_folder_items;") == 1);
    CHECK(sqlite3_exec(db, "DELETE FROM attachments WHERE id=3;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM file_folder_items;") == 0);
    sqlite3_close(db);
}

/* Starred and recent files (0124): a folder made before is a person's own; each
 * person has at most one Starred and one Recent, and any number of their own. */
static void test_reserved_folders_0124(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 123, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0),(2,'iss|b',0);"
                           "INSERT INTO file_folders(id,user_id,name,position) VALUES(10,1,'Contracts',0);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 124, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 124);
    CHECK(scalar(db, "SELECT kind FROM file_folders WHERE id=10;") == 0);
    CHECK(sqlite3_exec(db, "INSERT INTO file_folders(user_id,name,kind) VALUES(1,'Starred',1),(1,'Recent',2),(2,'Starred',1),(1,'Design',0);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO file_folders(user_id,name,kind) VALUES(1,'Starred',1);", NULL, NULL, NULL) != SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM file_folders;") == 5);
    sqlite3_close(db);
}

/* 0119 rebuilds `channels` to admit search channels: on a database with rows
 * in it, foreign keys on as the writer has them, every row and every
 * reference survives, the search index still follows messages, a search
 * channel may be made, and foreign keys are on again afterwards. */
static void test_search_channels_0119(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(sqlite3_exec(db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 118, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms,topic,created_by,post_policy,call_policy) VALUES(7,'channel','general',1,1,'all',1,1,2);"
        "INSERT INTO channels(id,kind,dm_key,created_at_ms) VALUES(8,'dm','1:2',2);"
        "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(7,1,3);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES(11,7,1,'release notes ready',4);",
        NULL, NULL, &err) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 119, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 119);
    CHECK(scalar(db, "SELECT COUNT(*) FROM channels;") == 2);
    CHECK(scalar(db, "SELECT COUNT(*) FROM channels WHERE id=7 AND name='general' AND topic='all' AND created_by=1;") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM channels WHERE id=7 AND post_policy=1 AND call_policy=2;") == 1);   /* kept through the rebuild */
    CHECK(scalar(db, "SELECT COUNT(*) FROM channel_members WHERE channel_id=7;") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'release';") == 1);
    CHECK(sqlite3_exec(db, "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES(12,7,1,'second release',5);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'release';") == 2);
    CHECK(sqlite3_exec(db, "INSERT INTO channels(id,kind,name,created_at_ms) VALUES(9,'search','releases',6);"
                           "INSERT INTO search_channels(channel_id,query,scope,created_by,created_at_ms) VALUES(9,'release',0,1,6);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO channels(id,kind,name,created_at_ms) VALUES(10,'other','x',6);", NULL, NULL, NULL) != SQLITE_OK);
    CHECK(scalar(db, "PRAGMA foreign_keys;") == 1);
    CHECK(sqlite3_exec(db, "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(99,1,3);", NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

/* Who else watches a summary (0123): with its request, and gone with it. */
static void test_summary_watchers_0123(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 122, &err) == SQLITE_OK && !table_exists(db, "summary_watchers"));
    CHECK(sqlite3_exec(db, "INSERT INTO summary_requests(id,conn_id,req_id,user_id,channel_id,start_ms,end_ms,created_at_ms) VALUES(4,9,1,1,7,0,1,1);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 123, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT conn_id FROM summary_requests WHERE id=4;") == 9);      /* a request waiting stays as it was */
    CHECK(sqlite3_exec(db, "PRAGMA foreign_keys=ON; INSERT INTO summary_watchers(request_id,conn_id,req_id) VALUES(4,8,2);"
                           "DELETE FROM summary_requests WHERE id=4;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM summary_watchers;") == 0);
    sqlite3_close(db);
}

/* A snippet's edit (0122), from 0121: a media row never edited. */
static void test_snippet_edits_0122(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 121, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO attachment_media(attachment_id,kind,duration_ms,width,height,created_at_ms) VALUES(5,2,0,0,0,1);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 122, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT edited_at_ms FROM attachment_media WHERE attachment_id=5;") == 0);
    sqlite3_close(db);
}

static void test_timed_mute_0093(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 92, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','general',1,1);"
        "INSERT INTO notification_prefs(user_id,channel_id,level,muted) VALUES(1,7,0,1);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 93, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 93);
    CHECK(scalar(db, "SELECT muted_until_ms FROM notification_prefs WHERE user_id=1 AND channel_id=7;") == 0);
    CHECK(sqlite3_exec(db, "UPDATE notification_prefs SET muted_until_ms=1234 WHERE channel_id=7;",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT muted_until_ms FROM notification_prefs WHERE channel_id=7;") == 1234);
    sqlite3_close(db);
}

/* Search exclusions (0094), from 0093: the table, one row a person and conversation. */
static void test_search_excluded_0094(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 93, &err) == SQLITE_OK);
    CHECK(!table_exists(db, "search_excluded"));
    CHECK(ocd_migrate(db, ocd_migrations, 94, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 94 && table_exists(db, "search_excluded"));
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
                           "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','alerts',1,1);"
                           "INSERT INTO search_excluded(user_id,channel_id,created_at_ms) VALUES(1,7,5);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO search_excluded(user_id,channel_id,created_at_ms) VALUES(1,7,6);", NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

/* An image's description (0097), from 0096: the column, empty for what is there. */
static void test_alt_text_0097(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 96, &err) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 97, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 97);
    CHECK(scalar(db, "SELECT COUNT(*) FROM pragma_table_info('attachments') WHERE name='alt_text';") == 1);
    sqlite3_close(db);
}

/* Profile fields' kinds and sections (0098), from 0097: the table is made
 * again, its rows, ids and values kept, a section of "" for each; a date and a
 * person may be stored, nothing else. */
static void test_profile_kinds_0098(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 97, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO profile_fields(id,label,kind,position,created_at_ms) VALUES(5,'Department','text',1,0),(6,'Home','link',2,0);"
        "INSERT INTO profile_field_values(user_id,field_id,value) VALUES(1,5,'Sales'),(1,6,'https://x.example');",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 98, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 98);
    CHECK(scalar(db, "SELECT COUNT(*) FROM profile_fields WHERE section='' AND ((id=5 AND kind='text') OR (id=6 AND kind='link'));") == 2);
    CHECK(scalar(db, "SELECT COUNT(*) FROM profile_field_values v JOIN profile_fields f ON f.id=v.field_id;") == 2);
    CHECK(sqlite3_exec(db, "INSERT INTO profile_fields(label,kind,position,created_at_ms,section) VALUES('Start','date',3,0,'Work'),"
                           "('Manager','person',4,0,'Work');", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO profile_fields(label,kind,position,created_at_ms) VALUES('Odd','image',5,0);",
                       NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

/* Named drafts (0118), from 0117: the composer's draft keeps its row with no
 * name, still one a conversation; named ones are rows beside it. */
static void test_named_drafts_0118(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 117, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','general',1,1);"
        "INSERT INTO drafts(user_id,channel_id,thread_root,body,updated_ms) VALUES(1,7,0,'in the box',1);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 118, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 118);
    CHECK(scalar(db, "SELECT COUNT(*) FROM drafts WHERE channel_id=7 AND name='';") == 1);
    /* Named ones beside it... */
    CHECK(sqlite3_exec(db,
        "INSERT INTO drafts(user_id,channel_id,thread_root,body,name,updated_ms) VALUES(1,7,0,'a','plan',2);"
        "INSERT INTO drafts(user_id,channel_id,thread_root,body,name,updated_ms) VALUES(1,7,0,'b','plan 2',3);",
        NULL, NULL, NULL) == SQLITE_OK);
    /* ...and still one composer's draft a conversation. */
    CHECK(sqlite3_exec(db, "INSERT INTO drafts(user_id,channel_id,thread_root,body,updated_ms) VALUES(1,7,0,'again',4);",
                       NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

/* A channel's bookmarks (0100), from 0099: the table, empty. */
static void test_bookmarks_0100(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 99, &err) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 100, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 100);
    CHECK(scalar(db, "SELECT COUNT(*) FROM channel_bookmarks;") == 0);
    CHECK(scalar(db, "SELECT COUNT(*) FROM pragma_table_info('channel_bookmarks') WHERE name='message_id';") == 0);
    sqlite3_close(db);
}

/* Links as tabs (0125): a bookmark there before is no tab, and a channel hides none. */
static void test_link_tabs_0125(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 124, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(70,'channel','older',1,1);"
                           "INSERT INTO channel_bookmarks(channel_id,title,address,position,created_by,created_at_ms) VALUES(70,'Doc','https://example.com',0,1,1);",
                       NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 125, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT as_tab FROM channel_bookmarks WHERE channel_id=70;") == 0);
    CHECK(scalar(db, "SELECT hidden_tabs FROM channels WHERE id=70;") == 0);
    sqlite3_close(db);
}

/* Who may post (0105), from 0104: everyone, for every channel there is. */
static void test_post_policy_0105(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 104, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO channels(kind,name,is_public,created_at_ms) VALUES('channel','older',1,1);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 105, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT post_policy FROM channels WHERE name='older';") == 0);
    sqlite3_close(db);
}

/* A DM closed (0107), from 0106: every membership open. */
static void test_closed_0107(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 106, &err) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 107, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM pragma_table_info('channel_members') WHERE name='closed' AND dflt_value='0';") == 1);
    sqlite3_close(db);
}

/* A DM's conversion (0108), from 0107: its two tables, empty. */
static void test_dm_conversions_0108(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 107, &err) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 108, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM dm_conversions;") == 0 && scalar(db, "SELECT COUNT(*) FROM dm_conversion_votes;") == 0);
    sqlite3_close(db);
}

/* The daily recap (0111), from 0110: its tables empty, the person's defaults
 * 08:00 Monday to Friday, and a summary request is no recap's. */
static void test_recap_0111(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 110, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 111, &err) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM recap_channels;") == 0 && scalar(db, "SELECT COUNT(*) FROM recap_runs;") == 0);
    CHECK(scalar(db, "SELECT recap_time_min FROM users WHERE id=1;") == 480 && scalar(db, "SELECT recap_days FROM users WHERE id=1;") == 62);
    sqlite3_close(db);
}

/* How a name is said (0117), from 0116: the column is added, empty for anyone
 * already there, and holds what is written. */
static void test_pronunciation_0117(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 116, &err) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 117, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 117);
    CHECK(scalar(db, "SELECT COUNT(*) FROM users WHERE id=1 AND pronunciation IS NULL;") == 1);
    CHECK(sqlite3_exec(db, "UPDATE users SET pronunciation='DAH-na' WHERE id=1;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM users WHERE pronunciation='DAH-na';") == 1);
    sqlite3_close(db);
}

static void test_outgoing_webhooks_0092(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 90, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 90);
    CHECK(!table_exists(db, "outgoing_webhooks"));
    CHECK(ocd_migrate(db, ocd_migrations, 92, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 92);
    CHECK(table_exists(db, "outgoing_webhooks"));
    CHECK(table_exists(db, "outgoing_webhook_channels"));
    CHECK(table_exists(db, "webhook_deliveries"));
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(7,'channel','general',1,1);"
        "INSERT INTO outgoing_webhooks(id,url,events,secret_sealed,created_by,created_at_ms)"
        " VALUES(3,'https://example.test/hook','message',x'0102',1,5);"
        "INSERT INTO outgoing_webhook_channels(webhook_id,channel_id) VALUES(3,7);"
        "INSERT INTO webhook_deliveries(webhook_id,event_id,payload,next_at_ms)"
        " VALUES(3,'Ev1','{}',9);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT enabled FROM outgoing_webhooks WHERE id=3;") == 1);
    CHECK(scalar(db, "SELECT failing_since_ms FROM outgoing_webhooks WHERE id=3;") == 0);
    CHECK(scalar(db, "SELECT length(secret_sealed) FROM outgoing_webhooks WHERE id=3;") == 2);
    CHECK(scalar(db, "SELECT attempts FROM webhook_deliveries WHERE event_id='Ev1';") == 0);
    CHECK(scalar(db, "SELECT COUNT(*) FROM outgoing_webhook_channels WHERE channel_id=7;") == 1);
    sqlite3_close(db);
}

/* Which messages a rendering was looked up for (0089), from 0088: the table
 * is made, a use is one row per message and handle, and a second use of the
 * same pair is no second row. */
static void test_rendered_audio_uses_0089(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 88, &err) == SQLITE_OK);
    CHECK(!table_exists(db, "rendered_audio_uses"));
    CHECK(ocd_migrate(db, ocd_migrations, ocd_migrations_count, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == ocd_migrations_count);
    CHECK(table_exists(db, "rendered_audio_uses"));
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(1,'channel','general',1,1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES(7,1,1,'hello',5);"
        "INSERT INTO rendered_audio_uses(message_id,handle) VALUES(7,x'01');"
        "INSERT OR IGNORE INTO rendered_audio_uses(message_id,handle) VALUES(7,x'01');",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM rendered_audio_uses;") == 1);
    sqlite3_close(db);
}

/* Calls as objects (0087), from 0086: the call tables are made, channels and
 * messages gain call_id, and a missed-call line already stored is untouched --
 * still kind 1, its body as written, naming no call. A transcript line is
 * found by its index and leaves it when deleted. */
static void test_calls_0087(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 86, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 86);
    CHECK(!table_exists(db, "calls"));
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO users(id,subject,created_at_ms) VALUES(2,'iss|b',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(1,'channel','general',1,1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,kind) VALUES(7,1,1,'Missed call',5,1);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 87, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 87);
    const char *tables[] = { "calls", "call_participants", "call_invitees", "call_events",
                             "call_recordings", "call_transcripts", "call_transcript_lines",
                             "call_transcripts_fts" };
    for (size_t i = 0; i < sizeof tables / sizeof tables[0]; i++) CHECK(table_exists(db, tables[i]));
    CHECK(scalar(db, "SELECT COUNT(*) FROM messages WHERE id=7 AND kind=1 AND body='Missed call' "
                     "AND author_id=1 AND call_id IS NULL;") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM channels WHERE call_id IS NULL;") == 1);
    /* A call, its chat and the message it left, its people and timeline. */
    CHECK(sqlite3_exec(db,
        "INSERT INTO calls(id,subject,starter,from_channel,started_at_ms) VALUES(1,'Q3 pricing',1,1,10);"
        "INSERT INTO call_invitees(call_id,user_id,invited_by,invited_at_ms) VALUES(1,1,1,10),(1,2,1,10);"
        "INSERT INTO call_participants(call_id,user_id,joined_at_ms) VALUES(1,1,10);"
        "INSERT INTO call_events(call_id,at_ms,user_id,kind,detail) VALUES(1,11,1,'subject','Q3 pricing review');"
        "INSERT INTO channels(id,kind,is_public,created_at_ms,call_id) VALUES(2,'dm',0,10,1);"
        "INSERT INTO messages(channel_id,author_id,body,created_at_ms,kind,call_id) VALUES(1,1,'a call',10,1,1);"
        "INSERT INTO call_recordings(call_id,started_by,started_at_ms) VALUES(1,1,12);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT state='recording' FROM call_recordings WHERE call_id=1;") == 1);
    /* How a call ended is one of three; a second chat for one call is refused. */
    CHECK(sqlite3_exec(db, "UPDATE calls SET ended_at_ms=20, end_reason='gone' WHERE id=1;", NULL, NULL, NULL) != SQLITE_OK);
    CHECK(sqlite3_exec(db, "UPDATE calls SET ended_at_ms=20, end_reason='stopped' WHERE id=1;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO channels(id,kind,created_at_ms,call_id) VALUES(3,'dm',10,1);", NULL, NULL, NULL) != SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO call_events(call_id,at_ms,user_id,kind) VALUES(1,1,1,'dance');", NULL, NULL, NULL) != SQLITE_OK);
    /* The transcript's index. */
    CHECK(sqlite3_exec(db,
        "INSERT INTO call_transcripts(id,call_id,created_at_ms) VALUES(1,1,30);"
        "INSERT INTO call_transcript_lines(id,transcript_id,speaker,start_ms,end_ms,text) "
        "VALUES(1,1,2,0,900,'the margin on the enterprise tier');",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT rowid FROM call_transcripts_fts WHERE call_transcripts_fts MATCH 'margin';") == 1);
    CHECK(sqlite3_exec(db, "DELETE FROM call_transcript_lines WHERE id=1;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM call_transcripts_fts WHERE call_transcripts_fts MATCH 'margin';") == 0);
    sqlite3_close(db);
}

/* The first column of `sql`'s first row, as text, into `out`. */
static void text_of(sqlite3 *db, const char *sql, char *out, size_t cap) {
    out[0] = '\0';
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        snprintf(out, cap, "%s", t ? (const char *)t : "");
    }
    sqlite3_finalize(st);
}

/* A connection of a test's own, given ocd_migrate_functions and nothing else,
 * has every SQL function the daemon's connections have: the excerpt helper,
 * the spoiler test and the search index's oc_unspoiled, each answering as the
 * daemon's does. */
/* 0088, image previews (ARCH-137): an attachment uploaded before it keeps its
 * row, with no dimensions; a preview row is one per attachment and rung, and
 * the least-recently-used index is there for the reclaim. */
static void test_previews_0088(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 87, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 87);
    CHECK(!table_exists(db, "attachment_previews"));
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'iss|a',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(1,'channel','general',1,1);"
        "INSERT INTO attachments(id,channel_id,uploader_id,storage_key,filename,mime,size,created_at_ms)"
        " VALUES(5,1,1,'00ff','a.jpg','image/jpeg',100,1);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 88, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 88);
    CHECK(table_exists(db, "attachment_previews"));
    CHECK(scalar(db, "SELECT COUNT(*) FROM attachments WHERE id=5 AND width IS NULL AND height IS NULL;") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='attachment_previews_lru';") == 1);
    CHECK(sqlite3_exec(db,
        "UPDATE attachments SET width=4000, height=3000 WHERE id=5;"
        "INSERT INTO attachment_previews(attachment_id,rung,storage_key,width,height,size,mime,created_at_ms,last_used_ms)"
        " VALUES(5,1,'00ff-1',480,360,9000,'image/jpeg',2,2);"
        "INSERT INTO attachment_previews(attachment_id,rung,storage_key,width,height,size,mime,created_at_ms,last_used_ms)"
        " VALUES(5,2,'00ff-2',1600,1200,90000,'image/jpeg',2,2);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=5;") == 2);
    /* One row per rung: a second rung 1 is refused. */
    CHECK(sqlite3_exec(db,
        "INSERT INTO attachment_previews(attachment_id,rung,storage_key,width,height,size,mime,created_at_ms,last_used_ms)"
        " VALUES(5,1,'00ff-x',1,1,1,'image/jpeg',3,3);", NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

/* A person's AI-client connections (0091), from 0090: the four tables, a
 * message's `via` defaulting to '' for what was there, a client id and a
 * refresh token's hash each unique, and a client's kind one of the two. */
static void test_connections_0091(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate(db, ocd_migrations, 90, &err) == SQLITE_OK);
    CHECK(!table_exists(db, "mcp_connections"));
    CHECK(sqlite3_exec(db,
        "INSERT INTO users(id,subject,created_at_ms) VALUES(1,'local:ann',0);"
        "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES(1,'channel','general',1,1);"
        "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES(7,1,1,'hello',5);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate(db, ocd_migrations, 91, &err) == SQLITE_OK);
    CHECK(ocd_schema_version(db) == 91);
    CHECK(table_exists(db, "oauth_clients") && table_exists(db, "oauth_approvals") &&
          table_exists(db, "mcp_connections") && table_exists(db, "mcp_access_tokens"));
    CHECK(scalar(db, "SELECT COUNT(*) FROM messages WHERE id=7 AND via='';") == 1);
    CHECK(sqlite3_exec(db,
        "INSERT INTO oauth_clients(client_id,kind,name,redirect_uris,created_at_ms) VALUES('c1','registered','Desk','http://127.0.0.1/cb',1);"
        "INSERT INTO mcp_connections(id,user_id,client_id,client_name,resource,created_at_ms,refresh_hash)"
        " VALUES(1,1,'c1','Desk','https://x/mcp',1,x'01');"
        "INSERT INTO mcp_access_tokens(token_hash,connection_id,expires_at_ms) VALUES(x'02',1,9);"
        "INSERT INTO oauth_approvals(request_hash,code_hash,client_id,client_name,redirect_uri,code_challenge,state,"
        " resource,created_at_ms,expires_at_ms) VALUES(x'03',x'04','c1','Desk','http://127.0.0.1/cb','ch','st','https://x/mcp',1,2);",
        NULL, NULL, NULL) == SQLITE_OK);
    CHECK(scalar(db, "SELECT COUNT(*) FROM mcp_connections WHERE id=1 AND lifetime_days=0 AND expires_at_ms=0 AND revoked_at_ms=0;") == 1);
    CHECK(scalar(db, "SELECT COUNT(*) FROM oauth_approvals WHERE status=0 AND auth_code_hash IS NULL;") == 1);
    CHECK(sqlite3_exec(db, "INSERT INTO oauth_clients(client_id,kind,name,redirect_uris,created_at_ms) VALUES('c1','registered','B','',1);",
                       NULL, NULL, NULL) != SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO oauth_clients(client_id,kind,name,redirect_uris,created_at_ms) VALUES('c2','other','B','',1);",
                       NULL, NULL, NULL) != SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO mcp_connections(user_id,client_id,client_name,resource,created_at_ms,refresh_hash)"
                           " VALUES(1,'c1','Desk','https://x/mcp',1,x'01');", NULL, NULL, NULL) != SQLITE_OK);
    sqlite3_close(db);
}

static void test_sql_functions(void) {
    sqlite3 *db = open_mem();
    ocd_migrate_functions(db);
    char t[256];
    CHECK(scalar(db, "SELECT oc_has_spoiler('a >!secret!< c');") == 1);
    CHECK(scalar(db, "SELECT oc_has_spoiler('nothing hidden');") == 0);
    text_of(db, "SELECT oc_excerpt('before >!secret!< after', 160);", t, sizeof t);
    CHECK(strstr(t, "before") != NULL && strstr(t, "after") != NULL && strstr(t, "secret") == NULL);
    text_of(db, "SELECT oc_unspoiled('before >!secret!< after');", t, sizeof t);
    CHECK(strstr(t, "before") != NULL && strstr(t, "secret") == NULL);
    CHECK(scalar(db, "SELECT oc_excerpt(NULL, 10) IS NULL;") == 1);
    sqlite3_close(db);
    /* And any connection a suite opens has them without asking (tests/test/main.c),
     * so a write or a query on one runs as on the daemon's. */
    sqlite3 *plain = open_mem();
    CHECK(scalar(plain, "SELECT oc_has_spoiler('>!x!<');") == 1);
    text_of(plain, "SELECT oc_excerpt('seen >!hidden!<', 160);", t, sizeof t);
    CHECK(strstr(t, "seen") != NULL && strstr(t, "hidden") == NULL);
    text_of(plain, "SELECT oc_unspoiled('seen >!hidden!<');", t, sizeof t);
    CHECK(strstr(t, "hidden") == NULL);
    sqlite3_close(plain);
}

static void test_newer_database_refused(void) {
    sqlite3 *db = open_mem();
    char *err = NULL;
    CHECK(ocd_migrate_default(db, &err) == SQLITE_OK);
    int newest = ocd_migrations[ocd_migrations_count - 1].version;
    char *sql = sqlite3_mprintf("INSERT INTO schema_version(version) VALUES(%d);", newest + 1);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_free(sql);
    CHECK(ocd_migrate_default(db, &err) == OCD_MIGRATE_TOO_NEW);
    CHECK(ocd_schema_version(db) == newest + 1);
    sqlite3_close(db);
}

int run_migrate_tests(void) {
    printf("test_migrate: fresh apply, idempotent rerun, resume, rollback,\n");
    printf("              embedded core schema\n");
    test_fresh_apply();
    test_idempotent_rerun();
    test_resume_partial();
    test_failure_rolls_back();
    test_embedded_schema();
    test_identity_backfill();
    test_action_backfill();
    test_identity_moves_out();
    test_kept_identity_wins();
    test_identity_copied_before_0064();
    test_user_kind();
    test_spoilers_reindexed();
    test_also_channel();
    test_calls_0087();
    test_previews_0088();
    test_rendered_audio_uses_0089();
    test_connections_0091();
    test_outgoing_webhooks_0092();
    test_timed_mute_0093();
    test_search_excluded_0094();
    test_alt_text_0097();
    test_profile_kinds_0098();
    test_channel_visits_0099();
    test_bookmarks_0100();
    test_link_tabs_0125();
    test_message_versions_0101();
    test_reminders_0102();
    test_summary_root_0103();
    test_file_recovery_0104();
    test_post_policy_0105();
    test_closed_0107();
    test_dm_conversions_0108();
    test_todo_items_0109();
    test_file_summaries_0110();
    test_recap_0111();
    test_call_policy_0112();
    test_file_folders_0113();
    test_reserved_folders_0124();
    test_pronunciation_0117();
    test_named_drafts_0118();
    test_search_channels_0119();
    test_snippet_edits_0122();
    test_summary_watchers_0123();
    test_sql_functions();
    test_newer_database_refused();
    return failures;
}
