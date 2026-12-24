/* The workspace import (wsimport.h, docs/details/EXPORT.md §6): a workspace exported and read
 * into another, which then says the same in everything but ids; into one in use, where names
 * are taken and people are here already; twice; and what fails, which changes nothing. And the
 * log of each. */
#define _POSIX_C_SOURCE 200809L
#include "check.h"
#include "testenv.h"
#include "ocd/blobstore.h"
#include "ocd/exportkey.h"
#include "ocd/migrate.h"
#include "ocd/wsexport.h"
#include "ocd/wsimport.h"

#include <sqlite3.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NOW 900000

/* Ann (owner), Bo (deactivated, no email), Cy, the daemon's own sender, and an agent; #general,
 * #plans (archived, private), a DM, a group DM, an encrypted DM, and a call's chat. */
static const char FROM[] =
    "INSERT INTO users(id,subject,email,display_name,full_name,role,disabled,created_at_ms,is_system,kind,title,pronouns,pronunciation,phone,timezone) VALUES"
    " (10,'local:ann','ann@example.com','Ann','Ann Example','owner',0,1000,0,'human','Lead','they/them','an','555','Europe/Oslo'),"
    " (11,'oidc:https://idp.example|u-11',NULL,'Bo',NULL,'member',1,1001,0,'human',NULL,NULL,NULL,NULL,NULL),"
    " (12,'local:cy','Cy@Example.com','Cy',NULL,'admin',0,1002,0,'human',NULL,NULL,NULL,NULL,NULL),"
    " (13,'system:workspace',NULL,'OpenChime',NULL,'member',1,1,1,'human',NULL,NULL,NULL,NULL,NULL),"
    " (14,'agent:helper',NULL,'Helper',NULL,'member',0,1003,0,'agent',NULL,NULL,NULL,NULL,NULL);"
    "INSERT INTO profile_fields(id,label,kind,position,created_at_ms,section) VALUES (90,'Manager','person',0,1700,'Work'),(91,'Desk','text',1,1701,'');"
    "INSERT INTO profile_field_values(user_id,field_id,value) VALUES (12,90,'10'),(12,91,'4b');"
    "INSERT INTO user_groups(id,handle,name,description,created_by,created_at_ms) VALUES (80,'design','Design','Makers',10,1800);"
    "INSERT INTO user_group_members(group_id,user_id,added_at_ms) VALUES (80,11,1800),(80,12,1800);"
    "INSERT INTO calls(id,subject,starter,started_at_ms,ended_at_ms,end_reason) VALUES (50,'Standup',10,5000,6000,'left');"
    "INSERT INTO channels(id,kind,name,is_public,created_at_ms,topic,description,e2e,call_id,dm_key,archived_at_ms,post_policy) VALUES"
    " (20,'channel','general',1,2000,'All of us','Say it here',0,NULL,NULL,NULL,1), (25,'channel','plans',0,2001,NULL,NULL,0,NULL,NULL,2500,0),"
    " (21,'dm',NULL,0,2002,NULL,NULL,0,NULL,'10,12',NULL,0), (22,'dm',NULL,0,2003,NULL,NULL,0,NULL,'10,11,12',NULL,0),"
    " (23,'dm',NULL,0,2004,NULL,NULL,1,NULL,'e2e',NULL,0), (24,'dm',NULL,0,5000,NULL,NULL,0,50,NULL,NULL,0);"
    "INSERT INTO channel_members(channel_id,user_id,joined_at_ms,direct) VALUES (20,10,2000,1),(20,11,2000,0),(20,12,2000,1),(20,14,2000,1),(25,10,2001,1),"
    " (21,10,2002,1),(21,12,2002,1),(22,10,2003,1),(22,11,2003,1),(22,12,2003,1),(23,10,2004,1),(23,12,2004,1),(24,10,5000,1),(24,12,5000,1);"
    "INSERT INTO channel_managers(channel_id,user_id,granted_by,granted_at_ms) VALUES (20,10,10,2000);"
    "INSERT INTO channel_groups(channel_id,group_id,added_by,added_at_ms) VALUES (20,80,10,2000);"
    "UPDATE calls SET from_channel=20;"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,edited_at_ms,parent_id,also_channel,kind,call_id,author_name,via) VALUES"
    " (30,20,10,'Hello, \"world\"'||char(10)||'line two',3000,3500,NULL,0,0,NULL,NULL,''), (31,20,12,'A reply, @Bo',3001,NULL,30,1,0,NULL,NULL,''),"
    " (33,20,10,'Standup',5000,NULL,NULL,0,1,50,NULL,''), (34,21,12,'just us',3003,NULL,NULL,0,0,NULL,NULL,''),"
    " (35,23,10,'SECRET-E2E',3004,NULL,NULL,0,0,NULL,NULL,''), (36,24,10,'the recording',6001,NULL,NULL,0,0,NULL,NULL,''),"
    " (37,20,10,'Lunch?',7000,NULL,NULL,0,0,NULL,NULL,''), (38,20,12,'Happy?',7001,NULL,NULL,0,0,NULL,NULL,''),"
    " (39,20,14,'deployed :shipit:',7002,NULL,NULL,0,0,NULL,'Deploys','Helper'), (40,22,10,'/me waves',7003,NULL,NULL,0,0,NULL,NULL,''),"
    " (41,20,10,'ask <@U12> and <@U11|bo>, not <@U99>; see openchime://chat.example/c/20/m/30 and openchime://chat.example/c/21/m/42.',7004,NULL,NULL,0,0,NULL,NULL,''),"
    " (42,21,12,'later',7005,NULL,NULL,0,0,NULL,NULL,''), (43,20,12,'as said',7006,NULL,NULL,0,0,NULL,NULL,''), (44,25,10,'plan',7007,NULL,NULL,0,0,NULL,NULL,'');"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,deleted_at_ms,deleted_by) VALUES (32,20,12,NULL,3002,3002,12);"
    "UPDATE messages SET author_icon=':rocket:' WHERE id=39;"
    "INSERT INTO forwards(message_id,src_channel,src_message,src_author,excerpt,n_attach,attach_name) VALUES (43,20,30,10,'Hello',1,'old.bin');"
    "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,filename,mime,size,created_at_ms,reclaimed_at_ms) VALUES"
    " (60,20,31,12,'a060','notes.txt','text/plain',5,3001,0),(61,20,30,10,'a061','old.bin','application/octet-stream',3,3000,4000),"
    " (63,24,36,10,'a063','call.mp4','video/mp4',6,6001,0),(65,20,NULL,10,'a065','ann.png','image/png',4,1000,0),(66,20,NULL,12,'a066','ship.png','image/png',7,2200,0);"
    "UPDATE users SET avatar_attachment_id=65 WHERE id=10;"
    "INSERT INTO custom_emoji(name,attachment_id,created_by,created_at_ms) VALUES ('shipit',66,12,2200);"
    "INSERT INTO custom_emoji_aliases(alias,name) VALUES ('ship','shipit');"
    "INSERT INTO channel_bookmarks(channel_id,title,address,position,created_by,created_at_ms,as_tab) VALUES (20,'First','https://one.example',0,10,2100,0),(20,'Second','https://two.example',1,10,2101,1);"
    "INSERT INTO reactions(message_id,user_id,emoji,created_at_ms) VALUES (30,11,'thumbsup',3000),(30,12,'shipit',3000);"
    "INSERT INTO pins(message_id,channel_id,pinned_by,created_at_ms) VALUES (30,20,10,3600);"
    "INSERT INTO polls(message_id,channel_id,multi,anonymous,close_at_ms,created_at_ms) VALUES (37,20,1,0,9000,7000),(38,20,0,1,9000,7001);"
    "INSERT INTO poll_options(message_id,idx,label) VALUES (37,0,'Yes'),(37,1,'No'),(38,0,'Very'),(38,1,'No');"
    "INSERT INTO poll_votes(message_id,user_id,idx,voted_at_ms) VALUES (37,10,0,7050),(37,12,1,7100),(38,10,1,7200),(38,12,1,7201);"
    "INSERT INTO call_invitees(call_id,user_id,invited_by,invited_at_ms,declined_at_ms) VALUES (50,12,10,5001,NULL),(50,11,10,5001,5002);"
    "INSERT INTO call_participants(call_id,user_id,joined_at_ms,left_at_ms) VALUES (50,10,5000,6000),(50,12,5100,5900);"
    "INSERT INTO call_events(call_id,at_ms,user_id,kind,detail) VALUES (50,5200,10,'subject','Standup');"
    "INSERT INTO call_recordings(call_id,started_by,started_at_ms,stopped_at_ms,state,attachment_id,duration_ms) VALUES (50,10,5300,5800,'ready',63,500);"
    "INSERT INTO call_transcripts(id,call_id,created_at_ms,language) VALUES (70,50,5000,'en');"
    "INSERT INTO call_transcript_lines(transcript_id,speaker,start_ms,end_ms,text) VALUES (70,10,0,900,'Morning'),(70,NULL,900,1000,'Hm');";

/* Everything a workspace says, each thing by what it is called and not by its id. */
#define WHO(c) "(SELECT display_name FROM users WHERE id=" c ")"
#define CH(c)  "(SELECT COALESCE(name, (SELECT group_concat(n,'+') FROM (SELECT " WHO("m.user_id") " n FROM channel_members m WHERE m.channel_id=c.id ORDER BY 1)) || CASE WHEN c.call_id IS NULL THEN '' ELSE '/call' END) FROM channels c WHERE c.id=" c ")"
#define MSG(m) "(SELECT created_at_ms FROM messages WHERE id=" m ")"
#define FILE_(a) "(SELECT filename FROM attachments WHERE id=" a ")"
static const char *const SAYS[] = {
    "SELECT display_name, full_name, email, created_at_ms, is_system, kind, title, pronouns, pronunciation, phone, timezone, " FILE_("avatar_attachment_id") " FROM users ORDER BY created_at_ms",
    "SELECT label, kind, position, created_at_ms, section FROM profile_fields ORDER BY position",
    "SELECT " WHO("user_id") ", f.label, CASE f.kind WHEN 'person' THEN " WHO("CAST(value AS INTEGER)") " ELSE value END FROM profile_field_values JOIN profile_fields f ON f.id=field_id ORDER BY 1,2",
    "SELECT handle, name, description, " WHO("created_by") ", created_at_ms FROM user_groups ORDER BY 1",
    "SELECT handle, " WHO("user_id") " FROM user_group_members JOIN user_groups g ON g.id=group_id ORDER BY 1,2",
    "SELECT " CH("x.id") ", kind, is_public, created_at_ms, topic, description, archived_at_ms, post_policy, call_id IS NULL, dm_key IS NULL FROM channels x WHERE e2e=0 ORDER BY 1,4",
    "SELECT " CH("channel_id") ", " WHO("user_id") ", direct, joined_at_ms FROM channel_members WHERE channel_id IN (SELECT id FROM channels WHERE e2e=0) ORDER BY 1,2",
    "SELECT " CH("channel_id") ", " WHO("user_id") " FROM channel_managers ORDER BY 1,2",
    "SELECT " CH("channel_id") ", g.handle FROM channel_groups JOIN user_groups g ON g.id=group_id ORDER BY 1,2",
    "SELECT " CH("channel_id") ", " WHO("author_id") ", CASE WHEN CAST(body AS TEXT) LIKE 'ask %' THEN 'ask' ELSE CAST(body AS TEXT) END, created_at_ms, edited_at_ms, deleted_at_ms, " WHO("deleted_by") ", " MSG("parent_id") ", author_name, kind, also_channel, call_id IS NULL, via, author_icon "
        "FROM messages WHERE channel_id IN (SELECT id FROM channels WHERE e2e=0) ORDER BY id",
    "SELECT " MSG("message_id") ", " MSG("src_message") ", " CH("src_channel") ", " WHO("src_author") ", excerpt, n_attach, attach_name, src_action FROM forwards ORDER BY 1",
    "SELECT filename, mime, size, " MSG("message_id") ", " WHO("uploader_id") ", reclaimed_at_ms<>0 FROM attachments ORDER BY 1",
    "SELECT name, " FILE_("attachment_id") ", " WHO("created_by") ", created_at_ms FROM custom_emoji ORDER BY 1", "SELECT alias, name FROM custom_emoji_aliases ORDER BY 1",
    "SELECT " CH("channel_id") ", title, address, position, " WHO("created_by") ", created_at_ms, as_tab FROM channel_bookmarks ORDER BY 1,4",
    "SELECT " MSG("message_id") ", " WHO("user_id") ", emoji FROM reactions ORDER BY 1,2", "SELECT " MSG("message_id") ", " CH("channel_id") ", " WHO("pinned_by") ", created_at_ms FROM pins ORDER BY 1",
    "SELECT " MSG("message_id") ", " CH("channel_id") ", multi, anonymous, close_at_ms, created_at_ms FROM polls ORDER BY 1",
    "SELECT " MSG("message_id") ", idx, label, carried + (SELECT COUNT(*) FROM poll_votes v WHERE v.message_id=o.message_id AND v.idx=o.idx) FROM poll_options o ORDER BY 1,2",
    "SELECT " MSG("v.message_id") ", " WHO("user_id") ", idx, voted_at_ms FROM poll_votes v JOIN polls p ON p.message_id=v.message_id WHERE anonymous=0 ORDER BY 1,2,3",
    "SELECT subject, " WHO("starter") ", " CH("from_channel") ", started_at_ms, ended_at_ms, end_reason FROM calls ORDER BY started_at_ms",
    "SELECT " WHO("user_id") ", " WHO("invited_by") ", invited_at_ms, declined_at_ms FROM call_invitees ORDER BY 1", "SELECT " WHO("user_id") ", joined_at_ms, left_at_ms FROM call_participants ORDER BY 1",
    "SELECT " WHO("user_id") ", at_ms, kind, detail FROM call_events ORDER BY 1,2", "SELECT " WHO("started_by") ", started_at_ms, stopped_at_ms, state, duration_ms, " FILE_("attachment_id") " FROM call_recordings ORDER BY 1",
    "SELECT language FROM call_transcripts", "SELECT " WHO("speaker") ", start_ms, end_ms, text FROM call_transcript_lines ORDER BY start_ms",
};
#define N_SAYS (sizeof SAYS / sizeof SAYS[0])

typedef struct { char dir[700]; sqlite3 *db; ocd_blobstore *bs; } ws;
static ws g_from;
static char g_one[800], g_dir[512], g_key[OCD_EXPORTKEY_PEM], g_fp[OCD_EXPORTKEY_FP];

static char *rows(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    char *s = NULL;
    size_t n = 0;
    FILE *f = open_memstream(&s, &n);
    CHECK(sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK);
    if (!st) fprintf(stderr, "  %s\n  %s\n", sqlite3_errmsg(db), sql);
    while (st && sqlite3_step(st) == SQLITE_ROW) {
        for (int i = 0; i < sqlite3_column_count(st); i++) { const unsigned char *t = sqlite3_column_text(st, i); fprintf(f, "%s%s", i ? "|" : "", t ? (const char *)t : "-"); }
        fputc('\n', f);
    }
    sqlite3_finalize(st);
    fclose(f);
    return s;
}
static int says(sqlite3 *db, const char *sql, const char *want) {
    char *s = rows(db, sql);
    const int ok = s && !strcmp(s, want);
    if (!ok) fprintf(stderr, "  %s\n  said: %s  not:  %s", sql, s ? s : "?", want);
    free(s);
    return ok;
}
static void sql(ws *w, const char *q) {
    char *e = NULL;
    CHECK(sqlite3_exec(w->db, q, NULL, NULL, &e) == SQLITE_OK);
    if (e) fprintf(stderr, "  %s\n", e);
    sqlite3_free(e);
}
static void ws_open(ws *w, const char *name) {
    char p[800];
    snprintf(w->dir, sizeof w->dir, "%s/%s", g_dir, name);
    mkdir(w->dir, 0700);
    snprintf(p, sizeof p, "%s/db", w->dir);
    CHECK(sqlite3_open(p, &w->db) == SQLITE_OK);
    ocd_migrate_functions(w->db);
    CHECK(ocd_migrate_default(w->db, NULL) == SQLITE_OK);
    snprintf(p, sizeof p, "%s/blobs", w->dir);
    mkdir(p, 0700);
    CHECK((w->bs = ocd_blobstore_open(p, NULL)) != NULL);
}
static void ws_close(ws *w) { sqlite3_close(w->db); ocd_blobstore_close(w->bs); }
static void put(ws *w, const char *key, const char *bytes) {
    ocd_blob_writer *b = ocd_blob_put_begin(w->bs, key, strlen(bytes));
    CHECK(b && ocd_blob_put_chunk(b, bytes, strlen(bytes)) == 0 && ocd_blob_put_commit(b) == 0);
}
static void ws_from(ws *w) {
    ws_open(w, "from");
    sql(w, FROM);
    put(w, "a060", "hello"); put(w, "a063", "movie!"); put(w, "a065", "face"); put(w, "a066", "shipped");
}
static void ws_export(ws *w, char *file, size_t cap, const char *name) {
    char err[300] = "";
    snprintf(file, cap, "%s/%s.tar.gz", g_dir, name);
    ocd_wsexport_opts o = { .workspace = "Example", .daemon = "t", .now_ms = 8000, .key_pem = g_key };
    CHECK(ocd_wsexport_write(w->db, w->bs, file, &o, err, sizeof err) == 0);
    if (err[0]) fprintf(stderr, "  %s\n", err);
}

/* One import, with its log in `log`. */
static int imported(ws *w, const char *file, const char *fp, ocd_wsimport_counts *n, char *err, char **log) {
    size_t k = 0;
    FILE *f = open_memstream(log, &k);
    ocd_wsimport_opts o = { .fingerprint = fp, .now_ms = NOW, .log = f };
    const int rc = ocd_wsimport_read(w->db, w->bs, file, &o, n, err, 300);
    fclose(f);
    CHECK(says(w->db, "SELECT COUNT(*) FROM pragma_foreign_key_check", "0\n"));
    return rc;
}
/* The attachments that have their bytes, each under its own key: all that should. */
static int blobs(const ws *w) {
    int n = 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(w->db, "SELECT storage_key, size FROM attachments WHERE reclaimed_at_ms=0;", -1, &st, NULL);
    while (sqlite3_step(st) == SQLITE_ROW) {
        uint64_t have = 0;
        ocd_blob_reader *r = ocd_blob_get_begin(w->bs, (const char *)sqlite3_column_text(st, 0), &have);
        CHECK(r && have == (uint64_t)sqlite3_column_int64(st, 1));
        if (r) { n++; ocd_blob_get_close(r); }
    }
    sqlite3_finalize(st);
    return n;
}

/* Into an empty workspace: the same, in everything. */
static void test_round_trip(void) {
    const char *file = g_one;
    ws to;
    ocd_wsimport_counts n;
    char err[300] = "", *log = NULL;
    ws_open(&to, "to");
    /* So that no id can be right by being the same. */
    sql(&to, "INSERT INTO sqlite_sequence(name,seq) VALUES('messages',500),('calls',600);");
    CHECK(imported(&to, file, g_fp, &n, err, &log) == 0);
    if (err[0]) fprintf(stderr, "  %s\n", err);
    for (size_t i = 0; i < N_SAYS; i++) { char *want = rows(g_from.db, SAYS[i]); CHECK(want && want[0] && says(to.db, SAYS[i], want)); free(want); }
    CHECK(n.messages == 14 && n.made == 3 && n.matched == 0 && n.channels == 2 && n.dms == 3 && n.renamed == 0 && n.files == 4 && n.files_gone == 1 && n.polls == 2 && n.calls == 1 && n.pins == 1 && n.reactions == 2);
    CHECK(blobs(&to) == 4);
    CHECK(says(to.db, "SELECT COUNT(*) FROM users WHERE disabled=0 OR role<>'member'", "0\n"));       /* no way in, and no say */
    CHECK(says(to.db, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%SECRET%'", "0\n"));
    /* What names by id names the same: people, one it never had, a line before it and one after. */
    char want[300];
    snprintf(want, sizeof want, "SELECT CAST(m.body AS TEXT) = 'ask <@U'||(SELECT id FROM users WHERE display_name='Cy')||'> and <@U'||(SELECT id FROM users WHERE display_name='Bo')||'|bo>, not <@U99>; see openchime:///c/'"
                                "||a.channel_id||'/m/'||a.id||' and openchime:///c/'||b.channel_id||'/m/'||b.id||'.'");
    char q[700];
    snprintf(q, sizeof q, "%s FROM messages m, messages a, messages b WHERE m.created_at_ms=7004 AND a.created_at_ms=3000 AND b.created_at_ms=7005", want);
    CHECK(says(to.db, q, "1\n"));
    CHECK(says(to.db, "SELECT u.display_name FROM mentions m JOIN users u ON u.id=m.user_id ORDER BY 1", "Bo\nBo\nCy\n"));
    CHECK(says(to.db, "SELECT COUNT(*) FROM actions", "1\n"));                                        /* /me waves */
    CHECK(says(to.db, "SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'reply'", "1\n"));    /* found by searching */
    /* Nobody has any of it to read. */
    CHECK(says(to.db, "SELECT COUNT(*) FROM channel_members m JOIN messages s ON s.channel_id=m.channel_id LEFT JOIN delivery_cursors d ON d.channel_id=m.channel_id AND d.user_id=m.user_id WHERE s.id > COALESCE(d.message_id,0)", "0\n"));
    CHECK(says(to.db, "SELECT u.display_name, t.last_read_reply_id=m.id FROM messages m JOIN thread_reads t ON t.root_id=m.parent_id JOIN users u ON u.id=t.user_id ORDER BY 1", "Ann|1\nBo|1\nCy|1\n"));
    /* A DM is the one its people open. */
    CHECK(says(to.db, "SELECT dm_key = (SELECT min(id)||','||max(id) FROM users WHERE display_name IN ('Ann','Cy')) FROM channels WHERE kind='dm' AND dm_key IS NOT NULL AND length(dm_key)-length(replace(dm_key,',',''))=1", "1\n"));
    /* The log says who and where, what is not as it was, and never what anybody said. */
    CHECK(log && strstr(log, "Ann <ann@example.com> has no account here: made, deactivated") && strstr(log, "#general made") && strstr(log, "#general: 9 messages, 1 of them replies, 2 attachments"));
    CHECK(log && strstr(log, "\"old.bin\" in #general was gone when the export was made") && !strstr(log, "Hello") && !strstr(log, "just us"));
    char *r = log ? strstr(log, " REPORT ") : NULL;
    CHECK(r && strstr(r, "Result        finished; 1 thing to look at") && strstr(r, "Workspace     Example") && strstr(r, g_fp) && strstr(r, "Messages      14 of 14") && strstr(r, "Needs attention\n") &&
          strstr(r, "Made, deactivated") && strstr(r, "  Cy <Cy@Example.com>\n") && strstr(r, "Bo (no email"));
    free(log);

    /* Again: nothing new. */
    char *was[N_SAYS];
    for (size_t i = 0; i < N_SAYS; i++) was[i] = rows(to.db, SAYS[i]);
    CHECK(imported(&to, file, g_fp, &n, err, &log) == 0);
    CHECK(n.messages == 0 && n.made == 0 && n.channels == 0 && n.files == 0 && n.already > 0 && strstr(log, "Here already"));
    for (size_t i = 0; i < N_SAYS; i++) { CHECK(says(to.db, SAYS[i], was[i])); free(was[i]); }
    free(log);

    /* And a later one of the same workspace: what is new in it, where it belongs. */
    char later[800];
    sql(&g_from, "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,parent_id) VALUES (45,20,12,'and another',7100,30);");
    ws_export(&g_from, later, sizeof later, "later");
    CHECK(imported(&to, later, g_fp, &n, err, &log) == 0);
    CHECK(n.messages == 1 && n.channels == 0 && n.made == 0);
    CHECK(says(to.db, "SELECT c.name, p.created_at_ms FROM messages m JOIN messages p ON p.id=m.parent_id JOIN channels c ON c.id=m.channel_id WHERE m.created_at_ms=7100", "general|3000\n"));
    sql(&g_from, "DELETE FROM messages WHERE id=45;");
    free(log);
    ws_close(&to);
}

/* Into one in use: its people and names stand. */
static void test_in_use(void) {
    const char *file = g_one;
    ws to;
    ocd_wsimport_counts n;
    char err[300] = "", *log = NULL;
    ws_open(&to, "used");
    put(&to, "b001", "other");
    sql(&to, "INSERT INTO users(id,subject,email,display_name,role,created_at_ms,title) VALUES (1,'local:me','ANN@example.com','Annie','admin',1,'Boss'),(2,'oidc:x|c',NULL,'Cyrus','member',2,NULL);"
             "INSERT INTO user_identities(user_id,issuer,subject,email,email_verified,first_seen_ms,last_login_ms) VALUES (2,'x','c','cy@example.com',1,1,1);"
             "INSERT INTO channels(id,kind,name,is_public,created_at_ms,topic,dm_key) VALUES (1,'channel','General',1,1,'Ours',NULL),(2,'channel','plans',1,2,'Empty',NULL),(3,'dm',NULL,0,3,NULL,'1,2');"
             "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES (1,1,1),(3,1,3),(3,2,3);"
             "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES (1,1,1,'ours',5),(2,3,1,'hi',6);"
             "INSERT INTO user_groups(id,handle,name,created_by,created_at_ms) VALUES (1,'Design','D',1,1);"
             "INSERT INTO attachments(id,channel_id,uploader_id,storage_key,filename,mime,size,created_at_ms) VALUES (1,1,1,'b001','x.png','image/png',5,1);"
             "INSERT INTO custom_emoji(name,attachment_id,created_by,created_at_ms) VALUES ('shipit',1,1,1);");
    CHECK(imported(&to, file, g_fp, &n, err, &log) == 0);
    CHECK(n.matched == 2 && n.made == 1 && n.renamed == 1 && n.messages == 14);
    CHECK(says(to.db, "SELECT display_name, role, title, disabled FROM users WHERE id<3 ORDER BY id", "Annie|admin|Boss|0\nCyrus|member|-|0\n"));
    CHECK(says(to.db, "SELECT name, topic, (SELECT COUNT(*) FROM messages m WHERE m.channel_id=c.id) FROM channels c WHERE kind='channel' ORDER BY name", "General|Ours|1\ndm-imported|-|2\ngeneral-imported|All of us|9\nplans|Empty|1\n"));
    CHECK(says(to.db, "SELECT is_public FROM channels WHERE name IN ('plans','dm-imported')", "0\n0\n"));
    CHECK(says(to.db, "SELECT handle FROM user_groups ORDER BY id", "Design\ndesign-imported\n"));
    /* The emoji they used is the one they meant. */
    CHECK(says(to.db, "SELECT name FROM custom_emoji ORDER BY name", "shipit\nshipit-imported\n"));
    CHECK(says(to.db, "SELECT CAST(body AS TEXT) FROM messages WHERE created_at_ms=7002", "deployed :shipit-imported:\n"));
    CHECK(says(to.db, "SELECT emoji FROM reactions ORDER BY emoji", "shipit-imported\nthumbsup\n"));
    CHECK(strstr(log, "Cy <Cy@Example.com> is \"Cyrus\" here") && strstr(strstr(log, " REPORT "), "#general is #general-imported here: that name was taken") && strstr(strstr(log, " REPORT "), "@design is @design-imported here"));
    free(log);
    /* And what they called it is remembered. */
    CHECK(imported(&to, file, g_fp, &n, err, &log) == 0 && n.messages == 0 && n.emoji == 0);
    free(log);
    ws_close(&to);
}

static int g_files;
static int one_file(const char *p, const struct stat *st, int flag, struct FTW *f) { (void)p; (void)st; (void)f; g_files += flag == FTW_F; return 0; }

/* Another's export, one changed, one that is not there, and one that fails part way: nothing is changed. */
static void test_failures(void) {
    const char *file = g_one;
    ws to;
    ocd_wsimport_counts n;
    char err[300] = "", *log = NULL, bad[800];
    ws_open(&to, "bad");
    sql(&to, "INSERT INTO channels(id,kind,name,is_public,created_at_ms) VALUES (1,'channel','general',1,1);");
    char *was = rows(to.db, "SELECT name FROM channels");
    CHECK(imported(&to, file, "0000-0000-0000-0000-0000-0000-0000-0000", &n, err, &log) == -1 && err[0]);
    CHECK(strstr(log, "FAILED, and nothing was changed") && strstr(log, err));
    free(log);
    snprintf(bad, sizeof bad, "%s/none.tar.gz", g_dir);
    CHECK(imported(&to, bad, g_fp, &n, err, &log) == -1 && strstr(err, "No such file"));
    free(log);
    snprintf(bad, sizeof bad, "%s/bad.tar.gz", g_dir);
    FILE *a = fopen(file, "rb"), *b = fopen(bad, "wb");
    long at = 0;
    for (int c; a && b && (c = fgetc(a)) != EOF; at++) fputc(at == 900 ? c ^ 0x10 : c, b);
    if (a) fclose(a);
    if (b) fclose(b);
    CHECK(at > 1000 && imported(&to, bad, g_fp, &n, err, &log) == -1);
    free(log);
    /* Every file is in the store, and most of the messages, when one is refused. */
    sql(&to, "CREATE TRIGGER stop BEFORE INSERT ON messages WHEN NEW.created_at_ms=7006 BEGIN SELECT RAISE(ABORT,'no room'); END;");
    CHECK(imported(&to, file, g_fp, &n, err, &log) == -1 && strstr(err, "no room"));
    CHECK(strstr(log, "FAILED, and nothing was changed\nWhy           the database: no room") && strstr(log, "Messages      12 of 14") && !strstr(log, "Made, deactivated"));
    free(log);
    CHECK(says(to.db, "SELECT name FROM channels", was) && says(to.db, "SELECT (SELECT COUNT(*) FROM users)+(SELECT COUNT(*) FROM messages)+(SELECT COUNT(*) FROM imported)+(SELECT COUNT(*) FROM attachments)", "0\n"));
    free(was);
    /* And the store as it was: no file left in it, of any size. */
    char dir[800];
    snprintf(dir, sizeof dir, "%s/blobs", to.dir);
    g_files = 0;
    nftw(dir, one_file, 16, FTW_PHYS);
    CHECK(g_files == 0);
    /* With nothing in its way it goes in: what failed left nothing behind that says it is here. */
    sql(&to, "DROP TRIGGER stop;");
    CHECK(imported(&to, file, g_fp, &n, err, &log) == 0 && n.messages == 14 && n.renamed == 0);
    free(log);
    ws_close(&to);
}

/* The workspace the rest is imported from, exported and signed. */
static void test_source(void) {
    sqlite3 *k = NULL;
    CHECK(sqlite3_open(":memory:", &k) == SQLITE_OK && ocd_migrate_attach_identity(k, NULL, NULL) == SQLITE_OK && ocd_exportkey_load(k, 1, 1, g_key) == 0);
    sqlite3_close(k);
    ws_from(&g_from);
    ws_export(&g_from, g_one, sizeof g_one, "one");
    ocd_wsexport_report r;
    char err[300];
    CHECK(ocd_wsexport_check(g_one, NULL, &r, err, sizeof err) == 0);
    snprintf(g_fp, sizeof g_fp, "%s", r.fingerprint);
}

int run_wsimport_tests(void) {
    printf("test_wsimport: a workspace's export read into another -- the same in everything but ids; into one in use, its people by email and its names kept; "
           "twice, and a later one; what fails, which changes nothing; the log and its report\n");
    if (oc_test_mkdtemp("wsimport", g_dir, sizeof g_dir) != 0) { failures++; return failures; }
    test_source();
    test_round_trip();
    test_in_use();
    test_failures();
    ws_close(&g_from);
    oc_test_rmtree(g_dir);
    return failures;
}
