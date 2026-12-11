/* The workspace export (wsexport.h, docs/details/EXPORT.md): a fixture
 * workspace written to a folder and read back -- each file's records, the
 * manifest's counts and hashes, the bytes of the files, what is never
 * exported, one snapshot, and the refusals. */
#define _POSIX_C_SOURCE 200809L
#include "check.h"
#include "testenv.h"
#include "ocd/wsexport.h"
#include "ocd/blobstore.h"
#include "ocd/migrate.h"

#include <sqlite3.h>
#include <mbedtls/sha256.h>

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* The fixture, by id:
 *   users 10 (local:ann, owner), 11 (oidc, deactivated), 12 (local:cy);
 *   channel 20 #general (public, topic), 21 a DM of 10 and 11, 22 a group DM of
 *   10, 11, 12, 23 an encrypted DM of 10 and 12, 24 the chat of call 50;
 *   messages 30 (root, edited), 31 (reply to 30, with file 40), 32 (deleted),
 *   33 (a call message, call 50), 34 in the DM, 35 in the encrypted DM (file 42);
 *   file 41 reclaimed on 30; reactions and pins on 30, and on 35;
 *   call 50 from #general, invitees, stays, events, a ready recording (file
 *   43 on message 36 in its chat) and a transcript;
 *   a draft. */
static const char FIXTURE[] =
    "INSERT INTO users(id,subject,email,display_name,full_name,role,disabled,created_at_ms) VALUES"
    " (10,'local:ann','ann@example.com','Ann','Ann Example','owner',0,1000),"
    " (11,'oidc:https://idp.example|u-11',NULL,'Bo',NULL,'member',1,1001),"
    " (12,'local:cy',NULL,'Cy \"the\" one',NULL,'admin',0,1002);"
    "INSERT INTO channels(id,kind,name,is_public,created_at_ms,topic,description,e2e) VALUES"
    " (20,'channel','general',1,2000,'All of us',NULL,0),"
    " (21,'dm',NULL,0,2001,NULL,NULL,0),"
    " (22,'dm',NULL,0,2002,NULL,NULL,0),"
    " (23,'dm',NULL,0,2003,NULL,NULL,1);"
    "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES"
    " (20,10,2000),(20,11,2000),(20,12,2000),(21,10,2001),(21,11,2001),"
    " (22,10,2002),(22,11,2002),(22,12,2002),(23,10,2003),(23,12,2003);"
    "INSERT INTO calls(id,subject,starter,from_channel,started_at_ms,ended_at_ms,end_reason) VALUES"
    " (50,'Standup',10,20,5000,6000,'ended');"
    "INSERT INTO channels(id,kind,name,is_public,created_at_ms,e2e,call_id) VALUES (24,'dm',NULL,0,5000,0,50);"
    "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES (24,10,5000),(24,12,5000);"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,edited_at_ms) VALUES"
    " (30,20,10,'Hello, \"world\"\nline two',3000,3500);"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,parent_id) VALUES (31,20,12,'A reply',3001,30);"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,deleted_at_ms,deleted_by) VALUES (32,20,11,NULL,3002,3100,11);"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms,kind,call_id) VALUES (33,20,10,'Standup',5000,1,50);"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES (34,21,11,'just us',3003);"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES (35,23,10,'SECRET-E2E-CIPHERTEXT',3004);"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES (36,24,10,'the recording',6001);"
    "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,filename,mime,size,sha256,created_at_ms) VALUES"
    " (40,20,31,12,'a040','notes.txt','text/plain',5,NULL,3001),"
    " (41,20,30,10,'a041','old.bin','application/octet-stream',3,NULL,3000),"
    " (42,23,35,10,'a042','SECRET-E2E-FILE.txt','text/plain',4,NULL,3004),"
    " (43,24,36,10,'a043','call.mp4','video/mp4',6,NULL,6001),"
    " (44,20,NULL,10,'a044','never-sent.txt','text/plain',2,NULL,3005);"
    "UPDATE attachments SET reclaimed_at_ms=4000 WHERE id=41;"
    "INSERT INTO reactions(message_id,user_id,emoji,created_at_ms) VALUES (30,11,'thumbsup',3100),(30,12,'tada',3101),(35,12,'SECRET-E2E-REACTION',3102);"
    "INSERT INTO pins(message_id,channel_id,pinned_by,created_at_ms) VALUES (30,20,12,3200),(35,23,10,3201);"
    "INSERT INTO call_invitees(call_id,user_id,invited_by,invited_at_ms,declined_at_ms) VALUES (50,11,10,5000,5001),(50,12,10,5000,NULL);"
    "INSERT INTO call_participants(id,call_id,user_id,joined_at_ms,left_at_ms) VALUES (1,50,10,5000,6000),(2,50,12,5010,5500),(3,50,12,5600,6000);"
    "INSERT INTO call_events(id,call_id,at_ms,user_id,kind,detail) VALUES (1,50,5020,12,'camera_on',NULL),(2,50,5030,10,'subject','Standup');"
    "INSERT INTO call_recordings(id,call_id,started_by,started_at_ms,stopped_at_ms,state,attachment_id,duration_ms) VALUES"
    " (60,50,10,5100,5900,'ready',43,800);"
    "INSERT INTO call_transcripts(id,call_id,created_at_ms,language) VALUES (70,50,6000,'en');"
    "INSERT INTO call_transcript_lines(id,transcript_id,speaker,start_ms,end_ms,text) VALUES (1,70,10,100,900,'Morning all');"
    "INSERT INTO drafts(user_id,channel_id,thread_root,recipients,body,updated_ms) VALUES (10,20,0,'','SECRET-DRAFT',3300);";

typedef struct { char dir[512], db_path[600], blobs[600], out[600]; sqlite3 *db; ocd_blobstore *bs; } fx;

static void put_blob(ocd_blobstore *bs, const char *key, const char *bytes) {
    ocd_blob_writer *w = ocd_blob_put_begin(bs, key, strlen(bytes));
    CHECK(w != NULL);
    if (!w) return;
    CHECK(ocd_blob_put_chunk(w, bytes, strlen(bytes)) == 0);
    CHECK(ocd_blob_put_commit(w) == 0);
}

static int fx_open(fx *f, const char *who) {
    memset(f, 0, sizeof *f);
    if (oc_test_mkdtemp(who, f->dir, sizeof f->dir) != 0) return -1;
    snprintf(f->db_path, sizeof f->db_path, "%s/openchime.db", f->dir);
    snprintf(f->blobs, sizeof f->blobs, "%s/blobs", f->dir);
    snprintf(f->out, sizeof f->out, "%s/export", f->dir);
    sqlite3 *w = NULL;
    char *err = NULL;
    CHECK(sqlite3_open(f->db_path, &w) == SQLITE_OK);
    CHECK(sqlite3_exec(w, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_migrate_default(w, &err) == SQLITE_OK);
    if (err) { fprintf(stderr, "migrate: %s\n", err); sqlite3_free(err); err = NULL; }
    int rc = sqlite3_exec(w, FIXTURE, NULL, NULL, &err);
    if (rc != SQLITE_OK) fprintf(stderr, "fixture: %s\n", err ? err : "?");
    sqlite3_free(err);
    CHECK(rc == SQLITE_OK);
    sqlite3_close(w);
    mkdir(f->blobs, 0700);
    f->bs = ocd_blobstore_open(f->blobs, NULL);
    CHECK(f->bs != NULL);
    if (f->bs) {
        put_blob(f->bs, "a040", "hello");
        put_blob(f->bs, "a042", "SECR");
        put_blob(f->bs, "a043", "movie!");
        put_blob(f->bs, "a044", "no");
    }
    CHECK(sqlite3_open_v2(f->db_path, &f->db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    return f->bs && f->db ? 0 : -1;
}

static void fx_close(fx *f) {
    if (f->db) sqlite3_close(f->db);
    if (f->bs) ocd_blobstore_close(f->bs);
    oc_test_rmtree(f->dir);
}

static char *slurp(const char *dir, const char *name, size_t *len) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, fp) != (size_t)n) { free(b); b = NULL; }
    if (b) b[n] = '\0';
    fclose(fp);
    if (len) *len = (size_t)n;
    return b;
}

/* The line of `file` that starts with `prefix`, exactly `want`. */
static int has_line(const char *dir, const char *file, const char *want) {
    char *b = slurp(dir, file, NULL);
    if (!b) return 0;
    int found = 0;
    for (char *line = b, *nl; line && *line && !found; line = nl ? nl + 1 : NULL) {
        nl = strchr(line, '\n');
        size_t n = nl ? (size_t)(nl - line) : strlen(line);
        if (n == strlen(want) && !memcmp(line, want, n)) found = 1;
    }
    if (!found) fprintf(stderr, "  %s has no line: %s\n", file, want);
    free(b);
    return found;
}

static int lines_of(const char *dir, const char *file) {
    char *b = slurp(dir, file, NULL);
    if (!b) return -1;
    int n = 0;
    for (char *c = b; *c; c++) if (*c == '\n') n++;
    free(b);
    return n;
}

static int manifest_matches(const char *dir, const char *file) {
    size_t len = 0;
    char *b = slurp(dir, file, &len), *m = slurp(dir, "manifest.json", NULL);
    int ok = 0;
    if (b && m) {
        unsigned char d[32];
        mbedtls_sha256((const unsigned char *)b, len, d, 0);
        char want[256], hex[65];
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
        snprintf(want, sizeof want, "\"%s\":{\"count\":%d,\"sha256\":\"%s\"}", file, lines_of(dir, file), hex);
        ok = strstr(m, want) != NULL;
        if (!ok) fprintf(stderr, "  manifest has not %s\n", want);
    }
    free(b); free(m);
    return ok;
}

static void test_export_files(void) {
    fx f;
    CHECK(fx_open(&f, "wsexport") == 0);
    char err[256];
    FILE *quiet = fopen("/dev/null", "w");
    ocd_wsexport_opts o = { "Example Co", "build-1", 9999, quiet, NULL, NULL };
    CHECK(ocd_wsexport_write(f.db, f.bs, f.out, &o, err, sizeof err) == 0);
    if (quiet) fclose(quiet);
    const char *d = f.out;
    /* Users: every account, the deactivated one too; a local one's username. */
    CHECK(has_line(d, "users.jsonl", "{\"id\":\"10\",\"subject\":\"local:ann\",\"username\":\"ann\",\"display_name\":\"Ann\","
                                     "\"full_name\":\"Ann Example\",\"email\":\"ann@example.com\",\"role\":\"owner\","
                                     "\"deactivated\":false,\"created_ms\":1000}"));
    CHECK(has_line(d, "users.jsonl", "{\"id\":\"11\",\"subject\":\"oidc:https://idp.example|u-11\",\"username\":null,"
                                     "\"display_name\":\"Bo\",\"full_name\":null,\"email\":null,\"role\":\"member\","
                                     "\"deactivated\":true,\"created_ms\":1001}"));
    CHECK(has_line(d, "users.jsonl", "{\"id\":\"12\",\"subject\":\"local:cy\",\"username\":\"cy\",\"display_name\":\"Cy \\\"the\\\" one\","
                                     "\"full_name\":null,\"email\":null,\"role\":\"admin\",\"deactivated\":false,\"created_ms\":1002}"));
    /* Channels: a channel, a DM, a group DM, a call's chat; the encrypted DM not at all. */
    CHECK(has_line(d, "channels.jsonl", "{\"id\":\"20\",\"kind\":\"channel\",\"name\":\"general\",\"topic\":\"All of us\","
                                        "\"description\":null,\"visibility\":\"public\",\"archived_ms\":null,"
                                        "\"members\":[\"10\",\"11\",\"12\"],\"created_ms\":2000,\"call\":null}"));
    CHECK(has_line(d, "channels.jsonl", "{\"id\":\"21\",\"kind\":\"dm\",\"name\":null,\"topic\":null,\"description\":null,"
                                        "\"visibility\":\"private\",\"archived_ms\":null,\"members\":[\"10\",\"11\"],"
                                        "\"created_ms\":2001,\"call\":null}"));
    CHECK(has_line(d, "channels.jsonl", "{\"id\":\"22\",\"kind\":\"group_dm\",\"name\":null,\"topic\":null,\"description\":null,"
                                        "\"visibility\":\"private\",\"archived_ms\":null,\"members\":[\"10\",\"11\",\"12\"],"
                                        "\"created_ms\":2002,\"call\":null}"));
    CHECK(has_line(d, "channels.jsonl", "{\"id\":\"24\",\"kind\":\"dm\",\"name\":null,\"topic\":null,\"description\":null,"
                                        "\"visibility\":\"private\",\"archived_ms\":null,\"members\":[\"10\",\"12\"],"
                                        "\"created_ms\":5000,\"call\":\"50\"}"));
    /* Messages: edited, a reply with its file, deleted (no body), a call message. */
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"30\",\"channel\":\"20\",\"author\":\"10\",\"created_ms\":3000,"
                                        "\"body\":\"Hello, \\\"world\\\"\\nline two\",\"edited_ms\":3500,\"thread_root\":null,"
                                        "\"kind\":\"message\",\"call\":null,\"attachments\":[\"41\"]}"));
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"31\",\"channel\":\"20\",\"author\":\"12\",\"created_ms\":3001,"
                                        "\"body\":\"A reply\",\"edited_ms\":null,\"thread_root\":\"30\",\"kind\":\"message\","
                                        "\"call\":null,\"attachments\":[\"40\"]}"));
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"32\",\"channel\":\"20\",\"author\":\"11\",\"created_ms\":3002,"
                                        "\"body\":null,\"edited_ms\":null,\"thread_root\":null,\"kind\":\"message\","
                                        "\"call\":null,\"attachments\":[]}"));
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"33\",\"channel\":\"20\",\"author\":\"10\",\"created_ms\":5000,"
                                        "\"body\":\"Standup\",\"edited_ms\":null,\"thread_root\":null,\"kind\":\"call\","
                                        "\"call\":\"50\",\"attachments\":[]}"));
    CHECK(lines_of(d, "messages.jsonl") == 6);                    /* 30-34 and 36: not 35 */
    /* Reactions and pins, in message order. */
    CHECK(has_line(d, "reactions.jsonl", "{\"message\":\"30\",\"user\":\"11\",\"emoji\":\"thumbsup\"}"));
    CHECK(has_line(d, "reactions.jsonl", "{\"message\":\"30\",\"user\":\"12\",\"emoji\":\"tada\"}"));
    CHECK(lines_of(d, "reactions.jsonl") == 2);
    CHECK(has_line(d, "pins.jsonl", "{\"message\":\"30\",\"by\":\"12\",\"at_ms\":3200}"));
    CHECK(lines_of(d, "pins.jsonl") == 1);
    /* Attachments: the bytes by id; a reclaimed one's record with no path; the
     * file no message carries not at all. */
    CHECK(has_line(d, "attachments.jsonl", "{\"id\":\"40\",\"filename\":\"notes.txt\",\"mime\":\"text/plain\",\"size\":5,"
                                           "\"sha256\":null,\"path\":\"attachments/40\"}"));
    CHECK(has_line(d, "attachments.jsonl", "{\"id\":\"41\",\"filename\":\"old.bin\",\"mime\":\"application/octet-stream\","
                                           "\"size\":3,\"sha256\":null,\"path\":null}"));
    CHECK(lines_of(d, "attachments.jsonl") == 3);                 /* 40, 41, 43 */
    {
        char *b40 = slurp(d, "attachments/40", NULL), *b43 = slurp(d, "attachments/43", NULL), *b41 = slurp(d, "attachments/41", NULL);
        CHECK(b40 && !strcmp(b40, "hello") && b43 && !strcmp(b43, "movie!") && !b41);
        free(b40); free(b43); free(b41);
    }
    /* The call, with all of its record. */
    CHECK(has_line(d, "calls.jsonl",
        "{\"id\":\"50\",\"subject\":\"Standup\",\"starter\":\"10\",\"from_channel\":\"20\",\"chat\":\"24\","
        "\"started_ms\":5000,\"ended_ms\":6000,\"end_reason\":\"ended\","
        "\"invitees\":[{\"user\":\"11\",\"by\":\"10\",\"at_ms\":5000,\"declined_ms\":5001},"
                      "{\"user\":\"12\",\"by\":\"10\",\"at_ms\":5000,\"declined_ms\":null}],"
        "\"stays\":[{\"user\":\"10\",\"joined_ms\":5000,\"left_ms\":6000},{\"user\":\"12\",\"joined_ms\":5010,\"left_ms\":5500},"
                   "{\"user\":\"12\",\"joined_ms\":5600,\"left_ms\":6000}],"
        "\"events\":[{\"at_ms\":5020,\"user\":\"12\",\"kind\":\"camera_on\",\"detail\":null},"
                    "{\"at_ms\":5030,\"user\":\"10\",\"kind\":\"subject\",\"detail\":\"Standup\"}],"
        "\"recordings\":[{\"id\":\"60\",\"by\":\"10\",\"started_ms\":5100,\"stopped_ms\":5900,\"state\":\"ready\","
                        "\"duration_ms\":800,\"attachment\":\"43\"}],"
        "\"transcript\":{\"language\":\"en\",\"lines\":[{\"speaker\":\"10\",\"start_ms\":100,\"end_ms\":900,"
                        "\"text\":\"Morning all\"}]}}"));
    /* The manifest: the version, the workspace, the build, and every file's
     * count and digest as written. */
    {
        char *m = slurp(d, "manifest.json", NULL);
        CHECK(m && !strncmp(m, "{\"version\":1,\"workspace\":\"Example Co\",\"exported_ms\":9999,\"daemon\":\"build-1\",", 75));
        CHECK(m && !strstr(m, "incomplete"));
        free(m);
        static const char *const files[] = { "users.jsonl", "channels.jsonl", "messages.jsonl", "reactions.jsonl",
                                             "pins.jsonl", "attachments.jsonl", "calls.jsonl" };
        for (int i = 0; i < 7; i++) CHECK(manifest_matches(d, files[i]));
    }
    fx_close(&f);
}

/* Nothing §4 leaves out appears anywhere in the folder: the encrypted DM, its
 * message, reaction, pin and file, and the draft. */
static int folder_has(const char *dir, const char *needle) {
    DIR *dd = opendir(dir);
    if (!dd) return 0;
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(dd)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { found = folder_has(p, needle); continue; }
        char *b = slurp(dir, e->d_name, NULL);
        if (b && strstr(b, needle)) found = 1;
        free(b);
    }
    closedir(dd);
    return found;
}

static void test_export_excludes(void) {
    fx f;
    CHECK(fx_open(&f, "wsexport") == 0);
    char err[256];
    ocd_wsexport_opts o = { NULL, "b", 1, NULL, NULL, NULL };
    CHECK(ocd_wsexport_write(f.db, f.bs, f.out, &o, err, sizeof err) == 0);
    CHECK(!folder_has(f.out, "SECRET"));
    CHECK(!folder_has(f.out, "\"23\""));                         /* the encrypted DM's id, nowhere */
    char p[700];
    snprintf(p, sizeof p, "%s/attachments/42", f.out);
    struct stat st;
    CHECK(stat(p, &st) != 0);
    char *m = slurp(f.out, "manifest.json", NULL);
    CHECK(m && strstr(m, "\"workspace\":null"));                 /* none set */
    free(m);
    fx_close(&f);
}

/* A message committed while the export is reading is not in it: one snapshot. */
static void late_write(void *ctx) {
    const char *path = ctx;
    sqlite3 *w = NULL;
    CHECK(sqlite3_open(path, &w) == SQLITE_OK);
    CHECK(sqlite3_exec(w, "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES (99,20,10,'LATE',9000);",
                       NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(w);
}

static void test_export_snapshot(void) {
    fx f;
    CHECK(fx_open(&f, "wsexport") == 0);
    char err[256];
    ocd_wsexport_opts o = { NULL, "b", 1, NULL, late_write, f.db_path };
    CHECK(ocd_wsexport_write(f.db, f.bs, f.out, &o, err, sizeof err) == 0);
    CHECK(!folder_has(f.out, "LATE") && lines_of(f.out, "messages.jsonl") == 6);
    /* ...and it is in the database, for the next export. */
    char again[700];
    snprintf(again, sizeof again, "%s/again", f.dir);
    o.between = NULL;
    CHECK(ocd_wsexport_write(f.db, f.bs, again, &o, err, sizeof err) == 0);
    CHECK(folder_has(again, "LATE"));
    fx_close(&f);
}

/* A folder with something in it is refused, untouched; a failure part way
 * leaves the folder's manifest marked incomplete, and says why. */
static void test_export_refusals(void) {
    fx f;
    CHECK(fx_open(&f, "wsexport") == 0);
    char err[256];
    ocd_wsexport_opts o = { NULL, "b", 1, NULL, NULL, NULL };
    mkdir(f.out, 0700);
    char keep[700];
    snprintf(keep, sizeof keep, "%s/keep.txt", f.out);
    FILE *k = fopen(keep, "w"); if (k) { fputs("mine", k); fclose(k); }
    CHECK(ocd_wsexport_write(f.db, f.bs, f.out, &o, err, sizeof err) != 0 && strstr(err, "not empty"));
    CHECK(lines_of(f.out, "manifest.json") < 0);                 /* nothing written */
    /* The bytes of file 40 gone from the store: the export fails at it. */
    CHECK(ocd_blob_delete(f.bs, "a040") == 0);
    char out2[700];
    snprintf(out2, sizeof out2, "%s/second", f.dir);
    CHECK(ocd_wsexport_write(f.db, f.bs, out2, &o, err, sizeof err) != 0 && strstr(err, "attachment 40"));
    char *m = slurp(out2, "manifest.json", NULL);
    CHECK(m && strstr(m, "\"incomplete\":true") && strstr(m, "\"users.jsonl\"") && !strstr(m, "\"attachments.jsonl\""));
    free(m);
    fx_close(&f);
}

int run_wsexport_tests(void) {
    printf("test_wsexport: the workspace export -- users, channels, messages, reactions, pins, attachments and calls "
           "as EXPORT.md gives them; the manifest's counts and digests; the files' bytes; nothing encrypted, no drafts; "
           "one snapshot; a folder not empty refused; a failure marked incomplete\n");
    test_export_files();
    test_export_excludes();
    test_export_snapshot();
    test_export_refusals();
    return failures;
}
