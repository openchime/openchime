/* The workspace export (wsexport.h, docs/details/EXPORT.md): a fixture
 * workspace written to its one file and read back -- each file's records, the
 * manifest's counts and hashes, the bytes of the files, what is never
 * exported, one snapshot, and the refusals; and the check of one, which holds for
 * what was signed and for nothing changed in it since. */
#define _POSIX_C_SOURCE 200809L
#include "check.h"
#include "testenv.h"
#include "ocd/wsexport.h"
#include "ocd/exportkey.h"
#include "ocd/tgz.h"
#include "ocd/blobstore.h"
#include "ocd/migrate.h"

#include <sqlite3.h>
#include <mbedtls/sha256.h>

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The fixture, by id:
 *   users 10 (local:ann, owner), 11 (oidc, deactivated), 12 (local:cy);
 *   channel 20 #general (public, topic), 21 a DM of 10 and 11, 22 a group DM of
 *   10, 11, 12, 23 an encrypted DM of 10 and 12, 24 the chat of call 50;
 *   messages 30 (root, edited), 31 (reply to 30, with file 40), 32 (deleted),
 *   33 (a call message, call 50), 34 in the DM, 35 in the encrypted DM (file 42);
 *   file 41 reclaimed on 30; reactions and pins on 30, and on 35;
 *   call 50 from #general, invitees, stays, events, a ready recording (file
 *   43 on message 36 in its chat) and a transcript;
 *   a draft;
 *   ann's profile and picture (file 45), a field of the workspace's and her value of
 *   it; group 80 @design of 11 and 12, which brings 12 to #general, where 10 and 11 are
 *   for themselves; 10 its manager, its posting limited, two bookmarks; emoji :shipit:
 *   (file 46), once :ship:; a poll on 37, and an anonymous one on 38. */
static const char FIXTURE[] =
    "INSERT INTO users(id,subject,email,display_name,full_name,role,disabled,created_at_ms) VALUES"
    " (10,'local:ann','ann@example.com','Ann','Ann Example','owner',0,1000),"
    " (11,'oidc:https://idp.example|u-11',NULL,'Bo',NULL,'member',1,1001),"
    " (12,'local:cy',NULL,'Cy \"the\" one',NULL,'admin',0,1002);"
    /* An app's bot, and the install that names it. */
    "INSERT INTO users(id,subject,display_name,role,disabled,created_at_ms,kind) VALUES"
    " (13,'bot:standup:00112233445566ff','Standup','member',0,1003,'bot');"
    "INSERT INTO app_installs(id,app_key,bot_user_id,type,name,version,manifest,package_digest,signer,signing_secret,"
    "  installed_by,installed_via,installed_at_ms,updated_at_ms) VALUES"
    " (1,'standup',13,'external','Standup','1.0.0','{}',x'00','k',x'00',10,'upload',1003,1003);"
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
    "INSERT INTO drafts(user_id,channel_id,thread_root,recipients,body,updated_ms) VALUES (10,20,0,'','SECRET-DRAFT',3300);"
    "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,filename,mime,size,sha256,created_at_ms) VALUES"
    " (45,20,NULL,10,'a045','ann.png','image/png',4,NULL,1500),(46,20,NULL,12,'a046','ship.png','image/png',7,NULL,1600);"
    "UPDATE users SET title='Director', pronouns='she/her', pronunciation='an', phone='+1 555', timezone='Europe/London', avatar_attachment_id=45 WHERE id=10;"
    "INSERT INTO profile_fields(id,label,kind,position,created_at_ms,section) VALUES (90,'Manager','person',0,1700,'Work');"
    "INSERT INTO profile_field_values(user_id,field_id,value) VALUES (10,90,'12');"
    "INSERT INTO user_groups(id,handle,name,description,created_by,created_at_ms) VALUES (80,'design','Design',NULL,10,1800);"
    "INSERT INTO user_group_members(group_id,user_id,added_at_ms) VALUES (80,11,1801),(80,12,1801);"
    "INSERT INTO channel_groups(channel_id,group_id,added_by,added_at_ms) VALUES (20,80,10,1900);"
    "UPDATE channel_members SET direct=0 WHERE channel_id=20 AND user_id=12;"
    "INSERT INTO channel_managers(channel_id,user_id,granted_by,granted_at_ms) VALUES (20,10,10,2000);"
    "UPDATE channels SET post_policy=1 WHERE id=20;"
    "INSERT INTO channel_bookmarks(channel_id,title,address,position,created_by,created_at_ms,as_tab) VALUES"
    " (20,'Second','https://two.example',1,10,2101,1),(20,'First','https://one.example',0,10,2100,0),(23,'SECRET-E2E-LINK','https://x.example',0,10,2102,0);"
    "INSERT INTO custom_emoji(name,attachment_id,created_by,created_at_ms) VALUES ('shipit',46,12,2200);"
    "INSERT INTO custom_emoji_aliases(alias,name) VALUES ('ship','shipit');"
    "INSERT INTO messages(id,channel_id,author_id,body,created_at_ms) VALUES (37,21,10,'Lunch?',7000),(38,21,11,'Happy?',7001);"
    "INSERT INTO polls(message_id,channel_id,multi,anonymous,close_at_ms,created_at_ms) VALUES (37,21,1,0,9000,7000),(38,21,0,1,NULL,7001);"
    "INSERT INTO poll_options(message_id,idx,label) VALUES (37,0,'Yes'),(37,1,'No'),(38,0,'Very'),(38,1,'No');"
    "INSERT INTO poll_votes(message_id,user_id,idx,voted_at_ms) VALUES (37,11,1,7100),(37,10,0,7050),(38,10,1,7200),(38,11,1,7201);"
    "UPDATE messages SET also_channel=1 WHERE id=31; UPDATE messages SET author_name='Deploys', author_icon=':rocket:', via='Helper' WHERE id=36;"
    "INSERT INTO forwards(message_id,src_channel,src_message,src_author,excerpt,n_attach,attach_name) VALUES (36,20,30,10,'Hello',1,'old.bin');";

typedef struct { char dir[512], db_path[600], blobs[600], out[600]; sqlite3 *db; ocd_blobstore *bs; } fx;

static void put_blob(ocd_blobstore *bs, const char *key, const char *bytes) {
    ocd_blob_writer *w = ocd_blob_put_begin(bs, key, strlen(bytes));
    CHECK(w != NULL);
    if (!w) return;
    CHECK(ocd_blob_put_chunk(w, bytes, strlen(bytes)) == 0);
    CHECK(ocd_blob_put_commit(w) == 0);
}

/* The key a workspace signs with: made once, kept, and its own. Those made here sign the exports below: one for all, and another's. */
static char g_key[OCD_EXPORTKEY_PEM], g_other[OCD_EXPORTKEY_PEM];
static void test_keys(void) {
    char *k[2] = { g_key, g_other };
    for (int i = 0; i < 2; i++) {
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(":memory:", &db) == SQLITE_OK && ocd_migrate_attach_identity(db, NULL, NULL) == SQLITE_OK);
        CHECK(ocd_exportkey_load(db, 0, 1, k[i]) == -1);              /* none there, and none made by looking */
        CHECK(ocd_exportkey_load(db, 1, 1, k[i]) == 0);
        char again[OCD_EXPORTKEY_PEM];
        CHECK(ocd_exportkey_load(db, 1, 2, again) == 0 && !strcmp(again, k[i]));      /* one a workspace, kept */
        sqlite3_close(db);
    }
    CHECK(strcmp(g_key, g_other) != 0);
}

/* An archive opened out into a folder, for the tests to look in. */
typedef struct { char dir[600]; FILE *fp; int n; } into;
static int into_file(void *ctx, const char *name, uint64_t size) {
    into *t = ctx;
    char p[1024];
    (void)size;
    const size_t root = strlen(OCD_WSEXPORT_ROOT);
    CHECK(strncmp(name, OCD_WSEXPORT_ROOT, root) == 0);
    snprintf(p, sizeof p, "%s/attachments", t->dir);
    mkdir(t->dir, 0700); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/%s", t->dir, name + root);
    t->fp = fopen(p, "wbx");
    CHECK(t->fp != NULL);
    t->n++;
    return t->fp ? 0 : -1;
}
static int into_data(void *ctx, const uint8_t *p, size_t n) { return fwrite(p, 1, n, ((into *)ctx)->fp) == n ? 0 : -1; }
static int into_whole(void *ctx) { return fclose(((into *)ctx)->fp); }
static int opened(const char *archive, const char *dir) {
    static const ocd_tgz_reader R = { into_file, into_data, into_whole };
    into t = { .n = 0 };
    char err[200] = "";
    snprintf(t.dir, sizeof t.dir, "%s", dir);
    int fd = open(archive, O_RDONLY), rc = fd < 0 ? -1 : ocd_tgz_read(fd, &R, &t, err, sizeof err);
    if (fd >= 0) close(fd);
    if (rc) fprintf(stderr, "  %s: %s\n", archive, err);
    return rc ? -1 : t.n;
}
/* The fixture exported, and opened out at f->out: the files there were, or -1. */
static int exported(fx *f, ocd_wsexport_opts *o, char *err, size_t cap) {
    char file[700];
    snprintf(file, sizeof file, "%s.tar.gz", f->out);
    o->key_pem = g_key;
    return ocd_wsexport_write(f->db, f->bs, file, o, err, cap) == 0 ? opened(file, f->out) : -1;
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
        put_blob(f->bs, "a045", "face");
        put_blob(f->bs, "a046", "shipped");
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
    ocd_wsexport_opts o = { .workspace = "Example Co", .daemon = "build-1", .now_ms = 9999, .progress = quiet };
    CHECK(exported(&f, &o, err, sizeof err) == 18);                  /* eleven kinds, four attachments, and the three that vouch for them */
    if (quiet) fclose(quiet);
    const char *d = f.out;
    /* Users: every account, the deactivated one too; a local one's username. */
    CHECK(has_line(d, "users.jsonl", "{\"id\":\"10\",\"subject\":\"local:ann\",\"username\":\"ann\",\"display_name\":\"Ann\","
                                     "\"full_name\":\"Ann Example\",\"email\":\"ann@example.com\",\"role\":\"owner\","
                                     "\"deactivated\":false,\"created_ms\":1000,\"kind\":\"person\",\"title\":\"Director\",\"pronouns\":\"she/her\",\"pronunciation\":\"an\",\"phone\":\"+1 555\","
                                     "\"time_zone\":\"Europe/London\",\"picture\":\"45\",\"fields\":[{\"field\":\"90\",\"value\":\"12\"}]}"));
    CHECK(has_line(d, "users.jsonl", "{\"id\":\"11\",\"subject\":\"oidc:https://idp.example|u-11\",\"username\":null,"
                                     "\"display_name\":\"Bo\",\"full_name\":null,\"email\":null,\"role\":\"member\","
                                     "\"deactivated\":true,\"created_ms\":1001,\"kind\":\"person\",\"title\":null,\"pronouns\":null,\"pronunciation\":null,\"phone\":null,\"time_zone\":null,\"picture\":null,\"fields\":[]}"));
    CHECK(has_line(d, "users.jsonl", "{\"id\":\"12\",\"subject\":\"local:cy\",\"username\":\"cy\",\"display_name\":\"Cy \\\"the\\\" one\","
                                     "\"full_name\":null,\"email\":null,\"role\":\"admin\",\"deactivated\":false,\"created_ms\":1002,\"kind\":\"person\",\"title\":null,\"pronouns\":null,\"pronunciation\":null,\"phone\":null,\"time_zone\":null,\"picture\":null,\"fields\":[]}"));
    /* An app's bot: its kind, and its app's id. */
    CHECK(has_line(d, "users.jsonl", "{\"id\":\"13\",\"subject\":\"bot:standup:00112233445566ff\",\"username\":null,\"display_name\":\"Standup\","
                                     "\"full_name\":null,\"email\":null,\"role\":\"member\",\"deactivated\":false,\"created_ms\":1003,\"kind\":\"bot\",\"title\":null,\"pronouns\":null,\"pronunciation\":null,\"phone\":null,\"time_zone\":null,\"picture\":null,\"app\":\"standup\",\"fields\":[]}"));
    /* Channels: a channel, a DM, a group DM, a call's chat; the encrypted DM not at all. */
    CHECK(has_line(d, "channels.jsonl", "{\"id\":\"20\",\"kind\":\"channel\",\"name\":\"general\",\"topic\":\"All of us\","
                                        "\"description\":null,\"visibility\":\"public\",\"archived_ms\":null,"
                                        "\"members\":[\"10\",\"11\",\"12\"],\"direct\":[\"10\",\"11\"],\"managers\":[\"10\"],\"groups\":[\"80\"],\"posting\":\"managers\",\"created_ms\":2000,\"call\":null}"));
    CHECK(has_line(d, "channels.jsonl", "{\"id\":\"21\",\"kind\":\"dm\",\"name\":null,\"topic\":null,\"description\":null,"
                                        "\"visibility\":\"private\",\"archived_ms\":null,\"members\":[\"10\",\"11\"],"
                                        "\"direct\":[\"10\",\"11\"],\"managers\":[],\"groups\":[],\"posting\":\"everyone\",\"created_ms\":2001,\"call\":null}"));
    CHECK(has_line(d, "channels.jsonl", "{\"id\":\"22\",\"kind\":\"group_dm\",\"name\":null,\"topic\":null,\"description\":null,"
                                        "\"visibility\":\"private\",\"archived_ms\":null,\"members\":[\"10\",\"11\",\"12\"],"
                                        "\"direct\":[\"10\",\"11\",\"12\"],\"managers\":[],\"groups\":[],\"posting\":\"everyone\",\"created_ms\":2002,\"call\":null}"));
    CHECK(has_line(d, "channels.jsonl", "{\"id\":\"24\",\"kind\":\"dm\",\"name\":null,\"topic\":null,\"description\":null,"
                                        "\"visibility\":\"private\",\"archived_ms\":null,\"members\":[\"10\",\"12\"],"
                                        "\"direct\":[\"10\",\"12\"],\"managers\":[],\"groups\":[],\"posting\":\"everyone\",\"created_ms\":5000,\"call\":\"50\"}"));
    /* Messages: edited, a reply with its file, deleted (no body), a call message. */
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"30\",\"channel\":\"20\",\"author\":\"10\",\"created_ms\":3000,"
                                        "\"body\":\"Hello, \\\"world\\\"\\nline two\",\"edited_ms\":3500,\"thread_root\":null,"
                                        "\"kind\":\"message\",\"call\":null,\"attachments\":[\"41\"],\"poll\":null,\"posted_as\":null,\"posted_icon\":null,\"via\":null,\"in_channel\":false,\"forward\":null}"));
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"31\",\"channel\":\"20\",\"author\":\"12\",\"created_ms\":3001,"
                                        "\"body\":\"A reply\",\"edited_ms\":null,\"thread_root\":\"30\",\"kind\":\"message\","
                                        "\"call\":null,\"attachments\":[\"40\"],\"poll\":null,\"posted_as\":null,\"posted_icon\":null,\"via\":null,\"in_channel\":true,\"forward\":null}"));
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"32\",\"channel\":\"20\",\"author\":\"11\",\"created_ms\":3002,"
                                        "\"body\":null,\"edited_ms\":null,\"thread_root\":null,\"kind\":\"message\","
                                        "\"call\":null,\"attachments\":[],\"poll\":null,\"posted_as\":null,\"posted_icon\":null,\"via\":null,\"in_channel\":false,\"forward\":null}"));
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"33\",\"channel\":\"20\",\"author\":\"10\",\"created_ms\":5000,"
                                        "\"body\":\"Standup\",\"edited_ms\":null,\"thread_root\":null,\"kind\":\"call\","
                                        "\"call\":\"50\",\"attachments\":[],\"poll\":null,\"posted_as\":null,\"posted_icon\":null,\"via\":null,\"in_channel\":false,\"forward\":null}"));
    /* One a connection posted under a name of its own, with what it forwarded. */
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"36\",\"channel\":\"24\",\"author\":\"10\",\"created_ms\":6001,\"body\":\"the recording\",\"edited_ms\":null,\"thread_root\":null,"
                                        "\"kind\":\"message\",\"call\":null,\"attachments\":[\"43\"],\"poll\":null,\"posted_as\":\"Deploys\",\"posted_icon\":\":rocket:\",\"via\":\"Helper\",\"in_channel\":false,"
                                        "\"forward\":{\"channel\":\"20\",\"message\":\"30\",\"author\":\"10\",\"excerpt\":\"Hello\",\"files\":1,\"file\":\"old.bin\",\"action\":false}}"));
    /* Polls: options in their order and each vote; an anonymous one's counts, and nobody's name. */
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"37\",\"channel\":\"21\",\"author\":\"10\",\"created_ms\":7000,\"body\":\"Lunch?\",\"edited_ms\":null,\"thread_root\":null,"
                                        "\"kind\":\"message\",\"call\":null,\"attachments\":[],\"poll\":{\"multiple\":true,\"anonymous\":false,\"close_ms\":9000,\"options\":[\"Yes\",\"No\"],"
                                        "\"counts\":[1,1],\"votes\":[{\"user\":\"10\",\"option\":0,\"at_ms\":7050},{\"user\":\"11\",\"option\":1,\"at_ms\":7100}]},\"posted_as\":null,\"posted_icon\":null,\"via\":null,\"in_channel\":false,\"forward\":null}"));
    CHECK(has_line(d, "messages.jsonl", "{\"id\":\"38\",\"channel\":\"21\",\"author\":\"11\",\"created_ms\":7001,\"body\":\"Happy?\",\"edited_ms\":null,\"thread_root\":null,"
                                        "\"kind\":\"message\",\"call\":null,\"attachments\":[],\"poll\":{\"multiple\":false,\"anonymous\":true,\"close_ms\":null,\"options\":[\"Very\",\"No\"],"
                                        "\"counts\":[0,2],\"votes\":null},\"posted_as\":null,\"posted_icon\":null,\"via\":null,\"in_channel\":false,\"forward\":null}"));
    CHECK(lines_of(d, "messages.jsonl") == 8);                    /* 30-34 and 36-38: not 35 */
    /* The workspace's own: its profile fields, groups, bookmarks in their order, and emoji with the names they had. */
    CHECK(has_line(d, "profile_fields.jsonl", "{\"id\":\"90\",\"label\":\"Manager\",\"kind\":\"person\",\"section\":\"Work\",\"position\":0,\"created_ms\":1700}"));
    CHECK(has_line(d, "groups.jsonl", "{\"id\":\"80\",\"handle\":\"design\",\"name\":\"Design\",\"description\":null,\"members\":[\"11\",\"12\"],\"by\":\"10\",\"created_ms\":1800}"));
    CHECK(has_line(d, "emoji.jsonl", "{\"name\":\"shipit\",\"aliases\":[\"ship\"],\"image\":\"46\",\"by\":\"12\",\"created_ms\":2200}"));
    {
        char *b = slurp(d, "bookmarks.jsonl", NULL);
        CHECK(b && !strcmp(b, "{\"channel\":\"20\",\"title\":\"First\",\"address\":\"https://one.example\",\"tab\":false,\"by\":\"10\",\"created_ms\":2100}\n"
                              "{\"channel\":\"20\",\"title\":\"Second\",\"address\":\"https://two.example\",\"tab\":true,\"by\":\"10\",\"created_ms\":2101}\n"));
        free(b);
    }
    /* Reactions and pins, in message order. */
    CHECK(has_line(d, "reactions.jsonl", "{\"message\":\"30\",\"user\":\"11\",\"emoji\":\"thumbsup\"}"));
    CHECK(has_line(d, "reactions.jsonl", "{\"message\":\"30\",\"user\":\"12\",\"emoji\":\"tada\"}"));
    CHECK(lines_of(d, "reactions.jsonl") == 2);
    CHECK(has_line(d, "pins.jsonl", "{\"message\":\"30\",\"by\":\"12\",\"at_ms\":3200}"));
    CHECK(lines_of(d, "pins.jsonl") == 1);
    /* Attachments: the bytes by id, their digest worked out where none was kept; a
     * reclaimed one's record with no path; the
     * file no message carries not at all. */
    CHECK(has_line(d, "attachments.jsonl", "{\"id\":\"40\",\"filename\":\"notes.txt\",\"mime\":\"text/plain\",\"size\":5,"
                                           "\"sha256\":\"2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824\",\"path\":\"attachments/40\"}"));
    CHECK(has_line(d, "attachments.jsonl", "{\"id\":\"41\",\"filename\":\"old.bin\",\"mime\":\"application/octet-stream\","
                                           "\"size\":3,\"sha256\":null,\"path\":null}"));
    CHECK(has_line(d, "attachments.jsonl", "{\"id\":\"45\",\"filename\":\"ann.png\",\"mime\":\"image/png\",\"size\":4,\"sha256\":\"0282d9b79f42c74c1550b20ff2dd16aafc3fe5d8ae9a00b2f66996d0ae882775\",\"path\":\"attachments/45\"}"));
    CHECK(lines_of(d, "attachments.jsonl") == 5);                 /* 40, 41, 43; a picture and an emoji's image */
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
        static const char *const files[] = { "users.jsonl", "channels.jsonl", "messages.jsonl", "reactions.jsonl", "pins.jsonl", "attachments.jsonl", "calls.jsonl",
                                             "profile_fields.jsonl", "groups.jsonl", "bookmarks.jsonl", "emoji.jsonl" };
        for (int i = 0; i < 11; i++) CHECK(manifest_matches(d, files[i]));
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
    ocd_wsexport_opts o = { .daemon = "b", .now_ms = 1 };
    CHECK(exported(&f, &o, err, sizeof err) > 0);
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
    ocd_wsexport_opts o = { .daemon = "b", .now_ms = 1, .between = late_write, .between_ctx = f.db_path };
    CHECK(exported(&f, &o, err, sizeof err) > 0);
    CHECK(!folder_has(f.out, "LATE") && lines_of(f.out, "messages.jsonl") == 8);
    /* ...and it is in the database, for the next export. */
    snprintf(f.out, sizeof f.out, "%s/again", f.dir);
    o.between = NULL;
    CHECK(exported(&f, &o, err, sizeof err) > 0);
    CHECK(folder_has(f.out, "LATE"));
    fx_close(&f);
}

/* What is there is never written over; and a failure part way leaves nothing, at the name
 * asked for or beside it, and says why. */
static int left_behind(const char *dir) {
    DIR *d = opendir(dir);
    int n = 0;
    for (struct dirent *e; d && (e = readdir(d)) != NULL; ) n += !strncmp(e->d_name, "new.tar.gz", 10) || !strncmp(e->d_name, ".openchime-export", 17);
    if (d) closedir(d);
    return n;
}
static void test_export_refusals(void) {
    fx f;
    CHECK(fx_open(&f, "wsexport") == 0);
    char err[256], file[700];
    ocd_wsexport_opts o = { .daemon = "b", .now_ms = 1, .key_pem = g_key };
    snprintf(file, sizeof file, "%s/mine.tar.gz", f.dir);
    FILE *k = fopen(file, "w"); if (k) { fputs("mine", k); fclose(k); }
    CHECK(ocd_wsexport_write(f.db, f.bs, file, &o, err, sizeof err) != 0 && strstr(err, "is there already"));
    char *was = slurp(f.dir, "mine.tar.gz", NULL);
    CHECK(was && !strcmp(was, "mine"));
    free(was);
    CHECK(ocd_wsexport_write(f.db, f.bs, f.dir, &o, err, sizeof err) != 0 && strstr(err, "is a folder"));
    snprintf(file, sizeof file, "%s/new.tar.gz", f.dir);
    o.key_pem = NULL;
    CHECK(ocd_wsexport_write(f.db, f.bs, file, &o, err, sizeof err) != 0 && strstr(err, "no key"));
    o.key_pem = g_key;
    /* Bytes that are not the ones uploaded, and then none. */
    sqlite3 *w = NULL;
    CHECK(sqlite3_open(f.db_path, &w) == SQLITE_OK && sqlite3_exec(w, "UPDATE attachments SET sha256=zeroblob(32) WHERE id=43;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(ocd_wsexport_write(f.db, f.bs, file, &o, err, sizeof err) != 0 && strstr(err, "attachment 43") && strstr(err, "not the ones"));
    CHECK(sqlite3_exec(w, "UPDATE attachments SET sha256=NULL WHERE id=43;", NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(w);
    CHECK(ocd_blob_delete(f.bs, "a040") == 0);
    CHECK(ocd_wsexport_write(f.db, f.bs, file, &o, err, sizeof err) != 0 && strstr(err, "attachment 40"));
    CHECK(left_behind(f.dir) == 0);
    fx_close(&f);
}

/* ==== The check ==================================================================== */

/* An export as a list of files, to be changed and put together again. */
typedef struct { char name[120]; uint8_t *d; size_t n; } piece;
typedef struct { piece p[32]; int n; } pieces;
static int piece_file(void *ctx, const char *name, uint64_t size) { pieces *s = ctx; piece *p = &s->p[s->n++]; snprintf(p->name, sizeof p->name, "%s", name); p->d = calloc(1, (size_t)size + 1); p->n = 0; return p->d ? 0 : -1; }
static int piece_data(void *ctx, const uint8_t *d, size_t n) { pieces *s = ctx; piece *p = &s->p[s->n - 1]; memcpy(p->d + p->n, d, n); p->n += n; return 0; }
static int piece_whole(void *ctx) { (void)ctx; return 0; }
static void taken_apart(const char *file, pieces *s) {
    static const ocd_tgz_reader R = { piece_file, piece_data, piece_whole };
    char err[100];
    int fd = open(file, O_RDONLY);
    memset(s, 0, sizeof *s);
    CHECK(fd >= 0 && ocd_tgz_read(fd, &R, s, err, sizeof err) == 0);
    if (fd >= 0) close(fd);
}
static void let_go(pieces *s) { for (int i = 0; i < s->n; i++) free(s->p[i].d); s->n = 0; }
static void put_together(const char *file, const pieces *s) {
    unlink(file);
    int fd = open(file, O_WRONLY | O_CREAT | O_EXCL, 0600);
    ocd_tgz *t = ocd_tgz_create(fd, 1);
    CHECK(fd >= 0 && t);
    for (int i = 0; t && i < s->n; i++) if (s->p[i].name[0]) CHECK(ocd_tgz_file(t, s->p[i].name, s->p[i].n) == 0 && ocd_tgz_data(t, s->p[i].d, s->p[i].n) == 0);
    CHECK(t && ocd_tgz_finish(t) == 0);
    ocd_tgz_free(t);
    if (fd >= 0) close(fd);
}
static piece *of(pieces *s, const char *name) {
    for (int i = 0; i < s->n; i++) if (strcmp(s->p[i].name + strlen(OCD_WSEXPORT_ROOT), name) == 0) return &s->p[i];
    return NULL;
}
/* `file` refused, for a reason that says `why`. */
static int refused(const char *file, const char *fp, const char *why) {
    ocd_wsexport_report r;
    char err[300] = "";
    int no = ocd_wsexport_check(file, fp, &r, err, sizeof err) == -1 && strstr(err, why) != NULL;
    if (!no) fprintf(stderr, "  not refused for \"%s\": \"%s\"\n", why, err);
    return no;
}

static void test_check(void) {
    fx f;
    CHECK(fx_open(&f, "wsexport") == 0);
    char err[300], file[700], changed[700], pub[OCD_EXPORTKEY_PEM], fp[OCD_EXPORTKEY_FP], other[OCD_EXPORTKEY_FP];
    ocd_wsexport_opts o = { .workspace = "Example Co", .daemon = "b", .now_ms = 1234, .key_pem = g_key };
    ocd_wsexport_report r;
    snprintf(file, sizeof file, "%s/e.tar.gz", f.dir);
    snprintf(changed, sizeof changed, "%s/changed.tar.gz", f.dir);
    CHECK(ocd_wsexport_write(f.db, f.bs, file, &o, err, sizeof err) == 0);
    CHECK(ocd_exportkey_public(g_other, pub) == 0 && ocd_exportkey_fingerprint(pub, other) == 0);
    CHECK(ocd_exportkey_public(g_key, pub) == 0 && ocd_exportkey_fingerprint(pub, fp) == 0 && strlen(fp) == 39);
    /* As it was written: sound, and whose; its fingerprint typed as people do. */
    CHECK(ocd_wsexport_check(file, NULL, &r, err, sizeof err) == 0 && !strcmp(r.fingerprint, fp) && !strcmp(r.workspace, "Example Co") &&
          r.exported_ms == 1234 && r.messages == 8 && r.attachments == 5);
    char typed[80] = " ";
    for (const char *p = fp; *p; p++) if (*p != '-') snprintf(typed + strlen(typed), 4, "%c ", *p >= 'A' ? *p + 32 : *p);
    CHECK(ocd_wsexport_check(file, typed, &r, err, sizeof err) == 0);
    CHECK(refused(file, other, "signed by another key"));
    CHECK(refused(file, "", "signed by another key") && refused(file, "0A1B", "signed by another key"));

    /* Anything in it changed, taken out or put in, the rest as it was. */
    pieces s;
    static const struct { const char *file; int how; const char *why; } K[] = {
        { "messages.jsonl", 0, "messages.jsonl was changed" }, { "users.jsonl", 1, "users.jsonl is missing" }, { "attachments/40", 0, "attachment 40 was changed" },
        { "attachments/40", 1, "attachment 40 is missing" }, { "attachments/43", 2, "attachment 99 was added" }, { "pins.jsonl", 2, "attachment 99 was added" },
        { "calls.jsonl", 3, "extra.jsonl was added" }, { "calls.jsonl", 4, "it holds calls.jsonl twice" }, { "manifest.json", 0, "signature does not hold" },
        { "manifest.sig", 0, "signature does not hold" }, { "manifest.sig", 1, "manifest.sig is missing" }, { "signer.pem", 1, "signer.pem is missing" },
        { "signer.pem", 0, "cannot be read" }, { "calls.jsonl", 5, "no part of an export" }, { "calls.jsonl", 6, "not an OpenChime export" },
    };
    for (size_t i = 0; i < sizeof K / sizeof K[0]; i++) {
        taken_apart(file, &s);
        piece *p = of(&s, K[i].file);
        CHECK(p != NULL);
        if (p && K[i].how == 0) p->d[p->n / 2] ^= 1;
        if (p && K[i].how == 1) p->name[0] = '\0';
        if (p && K[i].how >= 2) {
            static const char *const AS[] = { "attachments/99", "extra.jsonl", "calls.jsonl", "../../etc/passwd" };
            piece *q = &s.p[s.n++];
            snprintf(q->name, sizeof q->name, "%s%s", K[i].how == 6 ? "elsewhere/" : OCD_WSEXPORT_ROOT, K[i].how == 6 ? "a" : AS[K[i].how - 2]);
            q->d = calloc(1, 1); q->n = 0;
        }
        put_together(changed, &s);
        CHECK(refused(changed, NULL, K[i].why));
        let_go(&s);
    }
    /* Changed, and signed afresh by whoever changed it: sound by itself, and caught by whose it is. */
    taken_apart(file, &s);
    put_together(changed, &s);
    CHECK(ocd_wsexport_check(changed, fp, &r, err, sizeof err) == 0);     /* put together again as it was, it is as good */
    piece *m = of(&s, "manifest.json"), *sig = of(&s, "manifest.sig"), *key = of(&s, "signer.pem");
    uint8_t made[OCD_EXPORTKEY_SIG];
    size_t mn = 0;
    CHECK(m && sig && key && ocd_exportkey_sign(g_other, m->d, m->n, made, &mn) == 0 && ocd_exportkey_public(g_other, pub) == 0);
    if (m && sig && key) {
        free(sig->d); sig->d = malloc(mn); memcpy(sig->d, made, mn); sig->n = mn;
        free(key->d); key->d = (uint8_t *)strdup(pub); key->n = strlen(pub);
        put_together(changed, &s);
        CHECK(ocd_wsexport_check(changed, NULL, &r, err, sizeof err) == 0 && !strcmp(r.fingerprint, other));
        CHECK(refused(changed, fp, "signed by another key"));
    }
    let_go(&s);
    /* A manifest of another version, soundly signed by the same key: not read. */
    taken_apart(file, &s);
    m = of(&s, "manifest.json"); sig = of(&s, "manifest.sig");
    char was[32], now[32];
    snprintf(was, sizeof was, "{\"version\":%d,", OCD_WSEXPORT_VERSION);
    snprintf(now, sizeof now, "{\"version\":%d,", OCD_WSEXPORT_VERSION + 1);
    CHECK(m && sig && strlen(was) == strlen(now) && m->n > strlen(was) && !memcmp(m->d, was, strlen(was)));
    if (m && sig && strlen(was) == strlen(now) && m->n > strlen(was)) {
        memcpy(m->d, now, strlen(now));
        CHECK(ocd_exportkey_sign(g_key, m->d, m->n, made, &mn) == 0);
        free(sig->d); sig->d = malloc(mn); memcpy(sig->d, made, mn); sig->n = mn;
        put_together(changed, &s);
        CHECK(refused(changed, fp, "written by a newer OpenChime"));
    }
    let_go(&s);
    /* The file itself: cut anywhere, a byte of it wrong, something after it, no archive at all. */
    size_t n = 0;
    char *all = slurp(f.dir, "e.tar.gz", &n);
    CHECK(all && n > 200);
    for (size_t cut = 0; all && cut < n; cut += n / 23 + 1) {
        FILE *w = fopen(changed, "wb"); if (w) { fwrite(all, 1, cut, w); fclose(w); }
        CHECK(ocd_wsexport_check(changed, NULL, &r, err, sizeof err) == -1 && err[0]);
        w = fopen(changed, "wb"); if (w) { fwrite(all, 1, cut, w); fputc(all[cut] ^ 0x20, w); fwrite(all + cut + 1, 1, n - cut - 1, w); fclose(w); }
        if (cut >= 10) CHECK(ocd_wsexport_check(changed, NULL, &r, err, sizeof err) == -1);      /* past gzip's own header, which says nothing of it */
    }
    FILE *w = fopen(changed, "wb"); if (w) { fwrite(all, 1, n, w); fputc('x', w); fclose(w); }
    CHECK(refused(changed, NULL, "something after"));
    free(all);
    CHECK(refused(f.db_path, NULL, "not a .tar.gz"));
    CHECK(refused("/nonexistent/e.tar.gz", NULL, "No such file"));
    fx_close(&f);
}

/* ==== The archive ================================================================== */

/* Sizes around a block and a buffer, through and back; the same files the same archive; and what
 * repeats made far smaller. */
static void test_archive(void) {
    static const size_t SIZE[] = { 0, 1, 511, 512, 513, 65535, 65536, 300000 };
    char dir[512], a[700], b[700], name[32];
    CHECK(oc_test_mkdtemp("tgz", dir, sizeof dir) == 0);
    snprintf(a, sizeof a, "%s/a", dir); snprintf(b, sizeof b, "%s/b", dir);
    static uint8_t src[300000];
    static const char LINE[] = "{\"id\":\"1\",\"body\":\"hello\"}\n";
    for (size_t i = 0; i < sizeof src; i++) src[i] = (uint8_t)(LINE[i % (sizeof LINE - 1)] + (i / 977 % 3 == 0));
    for (int k = 0; k < 2; k++) {
        int fd = open(k ? b : a, O_WRONLY | O_CREAT, 0600);
        ocd_tgz *t = ocd_tgz_create(fd, 77);
        for (int i = 0; i < 8; i++) {
            snprintf(name, sizeof name, "f%d", i);
            CHECK(ocd_tgz_file(t, name, SIZE[i]) == 0);
            for (size_t at = 0, n; at < SIZE[i]; at += n) { n = SIZE[i] - at < 7001 ? SIZE[i] - at : 7001; CHECK(ocd_tgz_data(t, src + at, n) == 0); }
        }
        CHECK(ocd_tgz_finish(t) == 0);
        ocd_tgz_free(t);
        close(fd);
    }
    pieces s;
    taken_apart(a, &s);
    CHECK(s.n == 8);
    for (int i = 0; i < s.n; i++) CHECK(s.p[i].n == SIZE[i] && memcmp(s.p[i].d, src, SIZE[i]) == 0);
    let_go(&s);
    size_t an = 0, bn = 0;
    char *x = slurp(dir, "a", &an), *y = slurp(dir, "b", &bn);
    CHECK(x && y && an == bn && memcmp(x, y, an) == 0 && an < 20000);          /* of 432,000 */
    free(x); free(y);
    /* Less than was promised, or more. */
    int fd = open(b, O_WRONLY | O_TRUNC);
    ocd_tgz *t = ocd_tgz_create(fd, 1);
    CHECK(ocd_tgz_file(t, "short", 10) == 0 && ocd_tgz_data(t, "123", 3) == 0 && ocd_tgz_finish(t) == -1);
    ocd_tgz_free(t);
    t = ocd_tgz_create(fd, 1);
    CHECK(ocd_tgz_file(t, "long", 2) == 0 && ocd_tgz_data(t, "123", 3) == -1);
    ocd_tgz_free(t);
    close(fd);
    oc_test_rmtree(dir);
}

int run_wsexport_tests(void) {
    printf("test_wsexport: the workspace export -- users, channels, messages, reactions, pins, attachments and calls "
           "as EXPORT.md gives them; the manifest's counts and digests; the files' bytes; nothing encrypted, no drafts; "
           "one snapshot; nothing written over, and nothing left of one that failed; the check of one, and all that fails it\n");
    test_keys();
    test_export_files();
    test_export_excludes();
    test_export_snapshot();
    test_export_refusals();
    test_check();
    test_archive();
    return failures;
}
