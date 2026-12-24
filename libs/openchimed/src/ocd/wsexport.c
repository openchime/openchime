/* The workspace export (wsexport.h, docs/details/EXPORT.md). One read
 * transaction over the whole export, so every file is the same instant of the
 * workspace; each .jsonl hashed as it is written, the manifest last, and its
 * signature. The attachments go into the archive as they are read; the .jsonl
 * files wait beside it, nameless, since an archive says a file's size first. */

#include "ocd/wsexport.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

#include "ocd/config.h"
#include "ocd/exportkey.h"
#include "ocd/migrate.h"
#include "ocd/tgz.h"
#include "ocs/clock.h"
#include "ocw/build_id.h"

/* --- a growing line ----------------------------------------------------------- */

typedef struct { char *p; size_t n, cap; int oom; } sbuf;

static void sb_put(sbuf *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        while (nc < b->n + n + 1) nc *= 2;
        char *g = realloc(b->p, nc);
        if (!g) { b->oom = 1; return; }
        b->p = g; b->cap = nc;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}
static void sb_s(sbuf *b, const char *s) { sb_put(b, s, strlen(s)); }
static void sb_f(sbuf *b, const char *fmt, ...) {
    char t[512];
    va_list ap; va_start(ap, fmt);
    int k = vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (k < 0) { b->oom = 1; return; }
    if ((size_t)k < sizeof t) { sb_put(b, t, (size_t)k); return; }
    char *big = malloc((size_t)k + 1);            /* longer than any format here; never cut short */
    if (!big) { b->oom = 1; return; }
    va_start(ap, fmt);
    vsnprintf(big, (size_t)k + 1, fmt, ap);
    va_end(ap);
    sb_put(b, big, (size_t)k);
    free(big);
}

/* A JSON string, or null. The text is the database's, UTF-8 already: only what
 * JSON forbids raw is escaped. */
static void sb_jstr(sbuf *b, const char *s) {
    if (!s) { sb_s(b, "null"); return; }
    sb_s(b, "\"");
    for (const unsigned char *c = (const unsigned char *)s; *c; c++) {
        if (*c == '"') sb_s(b, "\\\"");
        else if (*c == '\\') sb_s(b, "\\\\");
        else if (*c == '\n') sb_s(b, "\\n");
        else if (*c == '\r') sb_s(b, "\\r");
        else if (*c == '\t') sb_s(b, "\\t");
        else if (*c < 0x20) sb_f(b, "\\u%04x", *c);
        else sb_put(b, (const char *)c, 1);
    }
    sb_s(b, "\"");
}

/* Column `i` of `st` as the format writes each kind (EXPORT.md §1): an id is a
 * string, a time an integer, an absent value null. */
static void sb_col_id(sbuf *b, sqlite3_stmt *st, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL || sqlite3_column_int64(st, i) == 0) { sb_s(b, "null"); return; }
    sb_f(b, "\"%lld\"", (long long)sqlite3_column_int64(st, i));
}
static void sb_col_ms(sbuf *b, sqlite3_stmt *st, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL || sqlite3_column_int64(st, i) == 0) { sb_s(b, "null"); return; }
    sb_f(b, "%lld", (long long)sqlite3_column_int64(st, i));
}
static void sb_col_text(sbuf *b, sqlite3_stmt *st, int i) {
    sb_jstr(b, sqlite3_column_type(st, i) == SQLITE_NULL ? NULL : (const char *)sqlite3_column_text(st, i));
}

/* --- one .jsonl file ------------------------------------------------------------ */

typedef struct {
    const char *name;
    int fd;
    uint64_t count, size;
    mbedtls_sha256_context h;
    uint8_t digest[32];
    int open;
} jfile;

static int write_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t k = write(fd, c, n);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        c += k; n -= (size_t)k;
    }
    return 0;
}

/* A file of no name beside the archive: gone with this process, however it ends. */
static int jf_open(jfile *f, const char *out, const char *name) {
    char path[4096];
    const char *slash = strrchr(out, '/');
    snprintf(path, sizeof path, "%.*s.openchime-export-XXXXXX", slash ? (int)(slash - out) + 1 : 0, out);
    f->name = name;
    f->fd = mkostemp(path, O_CLOEXEC);
    if (f->fd < 0) return -1;
    unlink(path);
    mbedtls_sha256_init(&f->h);
    mbedtls_sha256_starts(&f->h, 0);
    f->open = 1;
    return 0;
}

/* The record in `b`, ended by a line feed. */
static int jf_line(jfile *f, sbuf *b) {
    sb_s(b, "\n");
    if (b->oom) return -1;
    if (write_all(f->fd, b->p, b->n) != 0) return -1;
    mbedtls_sha256_update(&f->h, (const unsigned char *)b->p, b->n);
    f->count++;
    f->size += b->n;
    b->n = 0;
    if (b->p) b->p[0] = '\0';
    return 0;
}

static void jf_close(jfile *f) {
    if (!f->open) return;
    mbedtls_sha256_free(&f->h);
    close(f->fd);
    f->open = 0;
}

/* --- the export ----------------------------------------------------------------- */

enum { F_USERS, F_FIELDS, F_GROUPS, F_CHANNELS, F_BOOKMARKS, F_MESSAGES, F_REACTIONS, F_PINS, F_EMOJI, F_ATTACHMENTS, F_CALLS, F_N };
static const char *const FILES[F_N] = {
    "users.jsonl", "profile_fields.jsonl", "groups.jsonl", "channels.jsonl", "bookmarks.jsonl", "messages.jsonl",
    "reactions.jsonl", "pins.jsonl", "emoji.jsonl", "attachments.jsonl", "calls.jsonl",
};

typedef struct {
    sqlite3 *db;
    ocd_blobstore *bs;
    ocd_tgz *t;
    const ocd_wsexport_opts *o;
    jfile f[F_N];
    sbuf b;
    char *err; size_t errcap;
} ex;

static int fail(ex *x, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(x->err, x->errcap, fmt, ap);
    va_end(ap);
    return -1;
}

static sqlite3_stmt *prep(ex *x, const char *sql) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db, sql, -1, &st, NULL) != SQLITE_OK) {
        fail(x, "reading the database: %s", sqlite3_errmsg(x->db));
        sqlite3_finalize(st);
        return NULL;
    }
    return st;
}

/* The channels the export holds: every one but an encrypted DM (§4). */
#define EXPORTED_CH "(SELECT id FROM channels WHERE e2e=0)"

/* A JSON array of the ids `sql` (one bound id) yields. */
static int id_list(ex *x, const char *sql, sqlite3_int64 bind) {
    sqlite3_stmt *st = prep(x, sql);
    if (!st) return -1;
    sqlite3_bind_int64(st, 1, bind);
    sb_s(&x->b, "[");
    int first = 1, rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (!first) sb_s(&x->b, ",");
        first = 0;
        sb_f(&x->b, "\"%lld\"", (long long)sqlite3_column_int64(st, 0));
    }
    sb_s(&x->b, "]");
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : fail(x, "reading the database: %s", sqlite3_errmsg(x->db));
}

static int step_done(ex *x, int rc) {
    return rc == SQLITE_DONE ? 0 : fail(x, "reading the database: %s", sqlite3_errmsg(x->db));
}

/* A list of the record being written: `sql` with the id `of` bound, each row written by
 * `row`. */
static int list_of(ex *x, const char *key, const char *sql, sqlite3_int64 of,
                   void (*row)(sbuf *b, sqlite3_stmt *st)) {
    sqlite3_stmt *st = prep(x, sql);
    if (!st) return -1;
    sqlite3_bind_int64(st, 1, of);
    sb_f(&x->b, ",\"%s\":[", key);
    int first = 1, rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (!first) sb_s(&x->b, ",");
        first = 0;
        row(&x->b, st);
    }
    sb_s(&x->b, "]");
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static void row_field(sbuf *b, sqlite3_stmt *st) {
    sb_s(b, "{\"field\":"); sb_col_id(b, st, 0);
    sb_s(b, ",\"value\":"); sb_col_text(b, st, 1);
    sb_s(b, "}");
}
static void row_text(sbuf *b, sqlite3_stmt *st) { sb_col_text(b, st, 0); }
static void row_count(sbuf *b, sqlite3_stmt *st) { sb_f(b, "%lld", (long long)sqlite3_column_int64(st, 0)); }
static void row_vote(sbuf *b, sqlite3_stmt *st) {
    sb_f(b, "{\"user\":\"%lld\",\"option\":%d,\"at_ms\":%lld}", (long long)sqlite3_column_int64(st, 0), sqlite3_column_int(st, 1), (long long)sqlite3_column_int64(st, 2));
}

static int write_fields(ex *x) {
    jfile *f = &x->f[F_FIELDS];
    sqlite3_stmt *st = prep(x, "SELECT id, label, kind, section, position, created_at_ms FROM profile_fields ORDER BY id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sb_f(&x->b, "{\"id\":\"%lld\",\"label\":", (long long)sqlite3_column_int64(st, 0));
        sb_col_text(&x->b, st, 1);
        sb_s(&x->b, ",\"kind\":");    sb_col_text(&x->b, st, 2);
        sb_s(&x->b, ",\"section\":"); sb_col_text(&x->b, st, 3);
        sb_f(&x->b, ",\"position\":%d,\"created_ms\":%lld}", sqlite3_column_int(st, 4), (long long)sqlite3_column_int64(st, 5));
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static int write_groups(ex *x) {
    jfile *f = &x->f[F_GROUPS];
    sqlite3_stmt *st = prep(x, "SELECT id, handle, name, description, created_by, created_at_ms FROM user_groups ORDER BY id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 id = sqlite3_column_int64(st, 0);
        sb_f(&x->b, "{\"id\":\"%lld\",\"handle\":", (long long)id);
        sb_col_text(&x->b, st, 1);
        sb_s(&x->b, ",\"name\":");        sb_col_text(&x->b, st, 2);
        sb_s(&x->b, ",\"description\":"); sb_col_text(&x->b, st, 3);
        sb_s(&x->b, ",\"members\":");
        if (id_list(x, "SELECT user_id FROM user_group_members WHERE group_id=?1 ORDER BY user_id;", id) != 0) { sqlite3_finalize(st); return -1; }
        sb_s(&x->b, ",\"by\":"); sb_col_id(&x->b, st, 4);
        sb_f(&x->b, ",\"created_ms\":%lld}", (long long)sqlite3_column_int64(st, 5));
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static int write_bookmarks(ex *x) {
    jfile *f = &x->f[F_BOOKMARKS];
    sqlite3_stmt *st = prep(x, "SELECT channel_id, title, address, as_tab, created_by, created_at_ms FROM channel_bookmarks "
                               " WHERE channel_id IN " EXPORTED_CH " ORDER BY channel_id, position, id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sb_f(&x->b, "{\"channel\":\"%lld\",\"title\":", (long long)sqlite3_column_int64(st, 0));
        sb_col_text(&x->b, st, 1);
        sb_s(&x->b, ",\"address\":"); sb_col_text(&x->b, st, 2);
        sb_f(&x->b, ",\"tab\":%s,\"by\":", sqlite3_column_int(st, 3) ? "true" : "false");
        sb_col_id(&x->b, st, 4);
        sb_f(&x->b, ",\"created_ms\":%lld}", (long long)sqlite3_column_int64(st, 5));
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static int write_emoji(ex *x) {
    jfile *f = &x->f[F_EMOJI];
    sqlite3_stmt *st = prep(x, "SELECT e.rowid, e.name, e.attachment_id, e.created_by, e.created_at_ms FROM custom_emoji e ORDER BY e.name;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sb_s(&x->b, "{\"name\":"); sb_col_text(&x->b, st, 1);
        if (list_of(x, "aliases", "SELECT a.alias FROM custom_emoji_aliases a JOIN custom_emoji e ON e.name=a.name WHERE e.rowid=?1 ORDER BY a.alias;",
                    sqlite3_column_int64(st, 0), row_text) != 0) { sqlite3_finalize(st); return -1; }
        sb_s(&x->b, ",\"image\":"); sb_col_id(&x->b, st, 2);
        sb_s(&x->b, ",\"by\":");    sb_col_id(&x->b, st, 3);
        sb_f(&x->b, ",\"created_ms\":%lld}", (long long)sqlite3_column_int64(st, 4));
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static int write_users(ex *x) {
    jfile *f = &x->f[F_USERS];
    sqlite3_stmt *st = prep(x, "SELECT id, subject, display_name, full_name, email, role, disabled, created_at_ms, "
                               "       CASE WHEN is_system=1 OR subject LIKE 'system:%' THEN 'system' WHEN kind='human' THEN 'person' ELSE kind END, "
                               "       NULLIF(title,''), NULLIF(pronouns,''), NULLIF(pronunciation,''), NULLIF(phone,''), NULLIF(timezone,''), "
                               "       (SELECT a.id FROM attachments a WHERE a.id=avatar_attachment_id), "
                               /* A bot's app (docs/details/APPS.md §4): its id, the manifest's. */
                               "       (SELECT i.app_key FROM app_installs i WHERE i.bot_user_id=users.id) "
                               "FROM users ORDER BY id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char *subject = (const char *)sqlite3_column_text(st, 1);
        sb_f(&x->b, "{\"id\":\"%lld\",\"subject\":", (long long)sqlite3_column_int64(st, 0));
        sb_jstr(&x->b, subject ? subject : "");
        sb_s(&x->b, ",\"username\":");
        sb_jstr(&x->b, subject && !strncmp(subject, "local:", 6) ? subject + 6 : NULL);
        sb_s(&x->b, ",\"display_name\":"); sb_col_text(&x->b, st, 2);
        sb_s(&x->b, ",\"full_name\":");    sb_col_text(&x->b, st, 3);
        sb_s(&x->b, ",\"email\":");        sb_col_text(&x->b, st, 4);
        sb_s(&x->b, ",\"role\":");         sb_col_text(&x->b, st, 5);
        sb_f(&x->b, ",\"deactivated\":%s,\"created_ms\":", sqlite3_column_int(st, 6) ? "true" : "false");
        sb_f(&x->b, "%lld,\"kind\":", (long long)sqlite3_column_int64(st, 7));
        sb_col_text(&x->b, st, 8);
        static const char *const OWN[] = { "title", "pronouns", "pronunciation", "phone", "time_zone" };
        for (int i = 0; i < 5; i++) { sb_f(&x->b, ",\"%s\":", OWN[i]); sb_col_text(&x->b, st, 9 + i); }
        sb_s(&x->b, ",\"picture\":"); sb_col_id(&x->b, st, 14);
        if (sqlite3_column_type(st, 15) != SQLITE_NULL) { sb_s(&x->b, ",\"app\":"); sb_col_text(&x->b, st, 15); }
        if (list_of(x, "fields", "SELECT field_id, value FROM profile_field_values WHERE user_id=?1 ORDER BY field_id;", sqlite3_column_int64(st, 0), row_field) != 0) {
            sqlite3_finalize(st); return -1;
        }
        sb_s(&x->b, "}");
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static int write_channels(ex *x) {
    jfile *f = &x->f[F_CHANNELS];
    sqlite3_stmt *st = prep(x,
        "SELECT c.id, c.kind, c.name, c.topic, c.description, c.is_public, c.archived_at_ms, c.created_at_ms, c.call_id, "
        "       (SELECT COUNT(*) FROM channel_members m WHERE m.channel_id=c.id), c.post_policy "
        "  FROM channels c WHERE c.e2e=0 ORDER BY c.id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 id = sqlite3_column_int64(st, 0);
        const char *kind = (const char *)sqlite3_column_text(st, 1);
        int dm = kind && !strcmp(kind, "dm");
        int n = sqlite3_column_int(st, 9);
        sb_f(&x->b, "{\"id\":\"%lld\",\"kind\":\"%s\",\"name\":", (long long)id,
             !dm ? "channel" : n >= 3 ? "group_dm" : "dm");
        if (dm) sb_s(&x->b, "null"); else sb_col_text(&x->b, st, 2);
        sb_s(&x->b, ",\"topic\":");       sb_col_text(&x->b, st, 3);
        sb_s(&x->b, ",\"description\":"); sb_col_text(&x->b, st, 4);
        sb_f(&x->b, ",\"visibility\":\"%s\",\"archived_ms\":", !dm && sqlite3_column_int(st, 5) ? "public" : "private");
        sb_col_ms(&x->b, st, 6);
        sb_s(&x->b, ",\"members\":");
        if (id_list(x, "SELECT user_id FROM channel_members WHERE channel_id=?1 ORDER BY user_id;", id) != 0) {
            sqlite3_finalize(st); return -1;
        }
        /* Who is in it for themselves, and the groups that bring the rest. */
        sb_s(&x->b, ",\"direct\":");
        if (id_list(x, "SELECT user_id FROM channel_members WHERE channel_id=?1 AND direct=1 ORDER BY user_id;", id) != 0) { sqlite3_finalize(st); return -1; }
        sb_s(&x->b, ",\"managers\":");
        if (id_list(x, "SELECT user_id FROM channel_managers WHERE channel_id=?1 ORDER BY user_id;", id) != 0) { sqlite3_finalize(st); return -1; }
        sb_s(&x->b, ",\"groups\":");
        if (id_list(x, "SELECT group_id FROM channel_groups WHERE channel_id=?1 ORDER BY group_id;", id) != 0) { sqlite3_finalize(st); return -1; }
        sb_f(&x->b, ",\"posting\":\"%s\"", sqlite3_column_int(st, 10) ? "managers" : "everyone");
        sb_f(&x->b, ",\"created_ms\":%lld,\"call\":", (long long)sqlite3_column_int64(st, 7));
        sb_col_id(&x->b, st, 8);
        sb_s(&x->b, "}");
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

/* A message's poll: its options in their order, and how it was voted on. An anonymous one's
 * voters are nobody's to see, here as in the app: the counts alone, and their names in
 * neither place. */
static int write_poll(ex *x, sqlite3_int64 id) {
    sqlite3_stmt *st = prep(x, "SELECT multi, anonymous, close_at_ms FROM polls WHERE message_id=?1;");
    if (!st) return -1;
    sqlite3_bind_int64(st, 1, id);
    if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); return fail(x, "reading the poll of message %lld", (long long)id); }
    const int anonymous = sqlite3_column_int(st, 1);
    sb_f(&x->b, "{\"multiple\":%s,\"anonymous\":%s,\"close_ms\":", sqlite3_column_int(st, 0) ? "true" : "false", anonymous ? "true" : "false");
    sb_col_ms(&x->b, st, 2);
    sqlite3_finalize(st);
    if (list_of(x, "options", "SELECT label FROM poll_options WHERE message_id=?1 ORDER BY idx;", id, row_text) != 0 ||
        list_of(x, "counts", "SELECT o.carried + (SELECT COUNT(*) FROM poll_votes v WHERE v.message_id=o.message_id AND v.idx=o.idx) FROM poll_options o WHERE o.message_id=?1 ORDER BY o.idx;", id, row_count) != 0) return -1;
    if (anonymous) sb_s(&x->b, ",\"votes\":null");
    else if (list_of(x, "votes", "SELECT user_id, idx, voted_at_ms FROM poll_votes WHERE message_id=?1 ORDER BY voted_at_ms, user_id, idx;", id, row_vote) != 0) return -1;
    sb_s(&x->b, "}");
    return 0;
}

/* What a forwarded message showed of the one it was forwarded from, kept with it. */
static int write_forward(ex *x, sqlite3_int64 id) {
    sqlite3_stmt *st = prep(x, "SELECT src_channel, src_message, src_author, excerpt, n_attach, NULLIF(attach_name,''), src_action FROM forwards WHERE message_id=?1;");
    if (!st) return -1;
    sqlite3_bind_int64(st, 1, id);
    if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); return fail(x, "reading what message %lld forwards", (long long)id); }
    sb_s(&x->b, "{\"channel\":");  sb_col_id(&x->b, st, 0);
    sb_s(&x->b, ",\"message\":");  sb_col_id(&x->b, st, 1);
    sb_s(&x->b, ",\"author\":");   sb_col_id(&x->b, st, 2);
    sb_s(&x->b, ",\"excerpt\":");  sb_col_text(&x->b, st, 3);
    sb_f(&x->b, ",\"files\":%lld,\"file\":", (long long)sqlite3_column_int64(st, 4));
    sb_col_text(&x->b, st, 5);
    sb_f(&x->b, ",\"action\":%s}", sqlite3_column_int(st, 6) ? "true" : "false");
    sqlite3_finalize(st);
    return 0;
}

static int write_messages(ex *x) {
    jfile *f = &x->f[F_MESSAGES];
    sqlite3_stmt *st = prep(x,
        "SELECT id, channel_id, author_id, created_at_ms, body, edited_at_ms, parent_id, kind, call_id, deleted_at_ms, "
        "       EXISTS(SELECT 1 FROM polls p WHERE p.message_id=messages.id), "
        "       NULLIF(author_name,''), NULLIF(via,''), also_channel, EXISTS(SELECT 1 FROM forwards w WHERE w.message_id=messages.id), "
        "       NULLIF(author_icon,'') "
        "  FROM messages WHERE channel_id IN " EXPORTED_CH " ORDER BY id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 id = sqlite3_column_int64(st, 0);
        int deleted = sqlite3_column_type(st, 9) != SQLITE_NULL && sqlite3_column_int64(st, 9) != 0;
        sb_f(&x->b, "{\"id\":\"%lld\",\"channel\":\"%lld\",\"author\":\"%lld\",\"created_ms\":%lld,\"body\":",
             (long long)id, (long long)sqlite3_column_int64(st, 1), (long long)sqlite3_column_int64(st, 2),
             (long long)sqlite3_column_int64(st, 3));
        if (deleted) sb_s(&x->b, "null"); else sb_col_text(&x->b, st, 4);   /* a deleted message keeps no body */
        sb_s(&x->b, ",\"edited_ms\":");   sb_col_ms(&x->b, st, 5);
        sb_s(&x->b, ",\"thread_root\":"); sb_col_id(&x->b, st, 6);
        int call = sqlite3_column_int(st, 7) == 1;
        sb_f(&x->b, ",\"kind\":\"%s\",\"call\":", call ? "call" : "message");
        if (call) sb_col_id(&x->b, st, 8); else sb_s(&x->b, "null");
        sb_s(&x->b, ",\"attachments\":");
        if (id_list(x, "SELECT id FROM attachments WHERE message_id=?1 ORDER BY id;", id) != 0) {
            sqlite3_finalize(st); return -1;
        }
        sb_s(&x->b, ",\"poll\":");
        if (!deleted && sqlite3_column_int(st, 10)) { if (write_poll(x, id) != 0) { sqlite3_finalize(st); return -1; } }
        else sb_s(&x->b, "null");
        sb_s(&x->b, ",\"posted_as\":"); sb_col_text(&x->b, st, 11);
        sb_s(&x->b, ",\"posted_icon\":"); sb_col_text(&x->b, st, 15);
        sb_s(&x->b, ",\"via\":");       sb_col_text(&x->b, st, 12);
        sb_f(&x->b, ",\"in_channel\":%s,\"forward\":", sqlite3_column_int(st, 13) ? "true" : "false");
        if (!deleted && sqlite3_column_int(st, 14)) { if (write_forward(x, id) != 0) { sqlite3_finalize(st); return -1; } }
        else sb_s(&x->b, "null");
        sb_s(&x->b, "}");
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static int write_reactions(ex *x) {
    jfile *f = &x->f[F_REACTIONS];
    sqlite3_stmt *st = prep(x,
        "SELECT r.message_id, r.user_id, r.emoji FROM reactions r JOIN messages m ON m.id=r.message_id "
        " WHERE m.channel_id IN " EXPORTED_CH " ORDER BY r.message_id, r.created_at_ms, r.user_id, r.emoji;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sb_f(&x->b, "{\"message\":\"%lld\",\"user\":\"%lld\",\"emoji\":",
             (long long)sqlite3_column_int64(st, 0), (long long)sqlite3_column_int64(st, 1));
        sb_col_text(&x->b, st, 2);
        sb_s(&x->b, "}");
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static int write_pins(ex *x) {
    jfile *f = &x->f[F_PINS];
    sqlite3_stmt *st = prep(x,
        "SELECT p.message_id, p.pinned_by, p.created_at_ms FROM pins p JOIN messages m ON m.id=p.message_id "
        " WHERE m.channel_id IN " EXPORTED_CH " ORDER BY p.message_id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sb_f(&x->b, "{\"message\":\"%lld\",\"by\":", (long long)sqlite3_column_int64(st, 0));
        sb_col_id(&x->b, st, 1);
        sb_f(&x->b, ",\"at_ms\":%lld}", (long long)sqlite3_column_int64(st, 2));
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static void hex_of(const uint8_t d[32], char hex[65]) { for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]); }

/* An attachment's bytes, from the store to attachments/<id>, and their digest. */
static int copy_bytes(ex *x, sqlite3_int64 id, const char *key, sqlite3_int64 size, uint8_t digest[32]) {
    uint64_t have = 0;
    ocd_blob_reader *r = ocd_blob_get_begin(x->bs, key, &have);
    if (!r) return fail(x, "attachment %lld: its bytes could not be read: %s", (long long)id, strerror(errno));
    if (size < 0 || have != (uint64_t)size) {
        ocd_blob_get_close(r);
        return fail(x, "attachment %lld: the store holds %llu bytes, its record says %lld", (long long)id, (unsigned long long)have, (long long)size);
    }
    char name[64];
    snprintf(name, sizeof name, OCD_WSEXPORT_ROOT "attachments/%lld", (long long)id);
    static char buf[1 << 16];
    long k = 0;
    uint64_t total = 0;
    mbedtls_sha256_context h;
    mbedtls_sha256_init(&h);
    mbedtls_sha256_starts(&h, 0);
    int wrote = ocd_tgz_file(x->t, name, have) == 0;
    while (wrote && total < have && (k = ocd_blob_get_chunk(r, buf, sizeof buf)) > 0) {
        total += (uint64_t)k;
        mbedtls_sha256_update(&h, (const unsigned char *)buf, (size_t)k);
        wrote = ocd_tgz_data(x->t, buf, (size_t)k) == 0;
    }
    ocd_blob_get_close(r);
    mbedtls_sha256_finish(&h, digest);
    mbedtls_sha256_free(&h);
    if (!wrote) return fail(x, "attachment %lld: writing it: %s", (long long)id, strerror(errno));
    if (k < 0 || total != have) return fail(x, "attachment %lld: copying its bytes failed", (long long)id);
    return 0;
}

static int write_attachments(ex *x) {
    jfile *f = &x->f[F_ATTACHMENTS];
    sqlite3_stmt *st = prep(x,
        "SELECT a.id, a.filename, a.mime, a.size, a.sha256, a.reclaimed_at_ms, a.storage_key "
        "  FROM attachments a LEFT JOIN messages m ON m.id=a.message_id "
        " WHERE m.channel_id IN " EXPORTED_CH
        "    OR a.id IN (SELECT avatar_attachment_id FROM users) OR a.id IN (SELECT attachment_id FROM custom_emoji) ORDER BY a.id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 id = sqlite3_column_int64(st, 0), size = sqlite3_column_int64(st, 3);
        int reclaimed = sqlite3_column_int64(st, 5) != 0;
        const unsigned char *h = sqlite3_column_blob(st, 4);
        const int known = h && sqlite3_column_bytes(st, 4) == 32;
        uint8_t is[32];
        char hex[65];
        if (!reclaimed) {
            if (copy_bytes(x, id, (const char *)sqlite3_column_text(st, 6), size, is) != 0) { sqlite3_finalize(st); return -1; }
            if (known && memcmp(h, is, 32) != 0) {
                sqlite3_finalize(st);
                return fail(x, "attachment %lld: the store's bytes are not the ones that were uploaded", (long long)id);
            }
        } else if (known) memcpy(is, h, 32);
        sb_f(&x->b, "{\"id\":\"%lld\",\"filename\":", (long long)id);
        sb_col_text(&x->b, st, 1);
        sb_s(&x->b, ",\"mime\":"); sb_col_text(&x->b, st, 2);
        sb_f(&x->b, ",\"size\":%lld,\"sha256\":", (long long)size);
        if (!reclaimed || known) { hex_of(is, hex); sb_jstr(&x->b, hex); } else sb_s(&x->b, "null");
        if (reclaimed) sb_s(&x->b, ",\"path\":null}");    /* the bytes are gone; the record stays */
        else sb_f(&x->b, ",\"path\":\"attachments/%lld\"}", (long long)id);
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static void row_invitee(sbuf *b, sqlite3_stmt *st) {
    sb_f(b, "{\"user\":\"%lld\",\"by\":\"%lld\",\"at_ms\":%lld,\"declined_ms\":",
         (long long)sqlite3_column_int64(st, 0), (long long)sqlite3_column_int64(st, 1),
         (long long)sqlite3_column_int64(st, 2));
    sb_col_ms(b, st, 3);
    sb_s(b, "}");
}
static void row_stay(sbuf *b, sqlite3_stmt *st) {
    sb_f(b, "{\"user\":\"%lld\",\"joined_ms\":%lld,\"left_ms\":",
         (long long)sqlite3_column_int64(st, 0), (long long)sqlite3_column_int64(st, 1));
    sb_col_ms(b, st, 2);
    sb_s(b, "}");
}
static void row_event(sbuf *b, sqlite3_stmt *st) {
    sb_f(b, "{\"at_ms\":%lld,\"user\":\"%lld\",\"kind\":",
         (long long)sqlite3_column_int64(st, 0), (long long)sqlite3_column_int64(st, 1));
    sb_col_text(b, st, 2);
    sb_s(b, ",\"detail\":"); sb_col_text(b, st, 3);
    sb_s(b, "}");
}
static void row_recording(sbuf *b, sqlite3_stmt *st) {
    const char *state = (const char *)sqlite3_column_text(st, 4);
    sb_f(b, "{\"id\":\"%lld\",\"by\":\"%lld\",\"started_ms\":%lld,\"stopped_ms\":",
         (long long)sqlite3_column_int64(st, 0), (long long)sqlite3_column_int64(st, 1),
         (long long)sqlite3_column_int64(st, 2));
    sb_col_ms(b, st, 3);
    sb_s(b, ",\"state\":"); sb_jstr(b, state ? state : "failed");
    sb_s(b, ",\"duration_ms\":");
    if (sqlite3_column_type(st, 5) == SQLITE_NULL) sb_s(b, "null");
    else sb_f(b, "%lld", (long long)sqlite3_column_int64(st, 5));
    sb_s(b, ",\"attachment\":");
    if (state && !strcmp(state, "ready")) sb_col_id(b, st, 6); else sb_s(b, "null");
    sb_s(b, "}");
}
static void row_line(sbuf *b, sqlite3_stmt *st) {
    sb_s(b, "{\"speaker\":");
    sb_col_id(b, st, 0);
    sb_f(b, ",\"start_ms\":%lld,\"end_ms\":%lld,\"text\":",
         (long long)sqlite3_column_int64(st, 1), (long long)sqlite3_column_int64(st, 2));
    sb_col_text(b, st, 3);
    sb_s(b, "}");
}

static int write_calls(ex *x) {
    jfile *f = &x->f[F_CALLS];
    sqlite3_stmt *st = prep(x,
        "SELECT c.id, c.subject, c.starter, "
        "       CASE WHEN c.from_channel IN " EXPORTED_CH " THEN c.from_channel END, "
        "       (SELECT ch.id FROM channels ch WHERE ch.call_id=c.id AND ch.e2e=0 ORDER BY ch.id LIMIT 1), "
        "       c.started_at_ms, c.ended_at_ms, c.end_reason "
        "  FROM calls c ORDER BY c.id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 id = sqlite3_column_int64(st, 0);
        sb_f(&x->b, "{\"id\":\"%lld\",\"subject\":", (long long)id);
        sb_col_text(&x->b, st, 1);
        sb_f(&x->b, ",\"starter\":\"%lld\",\"from_channel\":", (long long)sqlite3_column_int64(st, 2));
        sb_col_id(&x->b, st, 3);
        sb_s(&x->b, ",\"chat\":");       sb_col_id(&x->b, st, 4);
        sb_f(&x->b, ",\"started_ms\":%lld,\"ended_ms\":", (long long)sqlite3_column_int64(st, 5));
        sb_col_ms(&x->b, st, 6);
        sb_s(&x->b, ",\"end_reason\":"); sb_col_text(&x->b, st, 7);
        int bad =
            list_of(x, "invitees", "SELECT user_id, invited_by, invited_at_ms, declined_at_ms FROM call_invitees "
                                     "WHERE call_id=?1 ORDER BY invited_at_ms, user_id;", id, row_invitee) ||
            list_of(x, "stays", "SELECT user_id, joined_at_ms, left_at_ms FROM call_participants "
                                  "WHERE call_id=?1 ORDER BY joined_at_ms, id;", id, row_stay) ||
            list_of(x, "events", "SELECT at_ms, user_id, kind, detail FROM call_events "
                                   "WHERE call_id=?1 ORDER BY at_ms, id;", id, row_event) ||
            list_of(x, "recordings", "SELECT id, started_by, started_at_ms, stopped_at_ms, state, duration_ms, "
                                       "attachment_id FROM call_recordings WHERE call_id=?1 ORDER BY id;", id, row_recording);
        if (bad) { sqlite3_finalize(st); return -1; }
        /* The transcript: null, or its language and lines. */
        sqlite3_stmt *ts = prep(x, "SELECT id, language FROM call_transcripts WHERE call_id=?1;");
        if (!ts) { sqlite3_finalize(st); return -1; }
        sqlite3_bind_int64(ts, 1, id);
        if (sqlite3_step(ts) == SQLITE_ROW) {
            sqlite3_int64 tid = sqlite3_column_int64(ts, 0);
            sb_s(&x->b, ",\"transcript\":{\"language\":");
            sb_col_text(&x->b, ts, 1);
            sqlite3_finalize(ts);
            /* call_list's leading comma and key, inside the object */
            if (list_of(x, "lines", "SELECT speaker, start_ms, end_ms, text FROM call_transcript_lines "
                                      "WHERE transcript_id=?1 ORDER BY start_ms, id;", tid, row_line) != 0) {
                sqlite3_finalize(st); return -1;
            }
            sb_s(&x->b, "}");
        } else {
            sqlite3_finalize(ts);
            sb_s(&x->b, ",\"transcript\":null");
        }
        sb_s(&x->b, "}");
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

/* A .jsonl file, written whole, into the archive. */
static int archive_jf(ex *x, jfile *f) {
    static char buf[1 << 16];
    char name[64];
    snprintf(name, sizeof name, OCD_WSEXPORT_ROOT "%s", f->name);
    int ok = lseek(f->fd, 0, SEEK_SET) == 0 && ocd_tgz_file(x->t, name, f->size) == 0;
    for (uint64_t left = f->size; ok && left; ) {
        ssize_t k = read(f->fd, buf, sizeof buf);
        if (k < 0 && errno == EINTR) continue;
        ok = k > 0 && (uint64_t)k <= left && ocd_tgz_data(x->t, buf, (size_t)k) == 0;
        if (ok) left -= (uint64_t)k;
    }
    return ok ? 0 : fail(x, "writing %s: %s", f->name, strerror(errno));
}

static int archive_bytes(ex *x, const char *name, const void *p, size_t n) { return ocd_tgz_file(x->t, name, n) == 0 && ocd_tgz_data(x->t, p, n) == 0 ? 0 : fail(x, "writing the archive: %s", strerror(errno)); }

/* manifest.json: the files as written; then its signature, and the key that made it. */
static int write_manifest(ex *x) {
    sbuf m = {0};
    const ocd_wsexport_opts *o = x->o;
    sb_f(&m, "{\"version\":%d,\"workspace\":", OCD_WSEXPORT_VERSION);
    sb_jstr(&m, o->workspace && o->workspace[0] ? o->workspace : NULL);
    sb_f(&m, ",\"exported_ms\":%llu,\"daemon\":", (unsigned long long)o->now_ms);
    sb_jstr(&m, o->daemon ? o->daemon : OCW_BUILD_ID);
    sb_s(&m, ",\"files\":{");
    for (int i = 0; i < F_N; i++) {
        char hex[65];
        hex_of(x->f[i].digest, hex);
        sb_f(&m, "%s\"%s\":{\"count\":", i ? "," : "", FILES[i]);
        sb_f(&m, "%llu,\"sha256\":\"", (unsigned long long)x->f[i].count);
        sb_s(&m, hex);
        sb_s(&m, "\"}");
    }
    sb_s(&m, "}}\n");
    char pub[OCD_EXPORTKEY_PEM];
    uint8_t sig[OCD_EXPORTKEY_SIG];
    size_t n = 0;
    int rc = m.oom ? fail(x, "out of memory")
           : ocd_exportkey_public(o->key_pem, pub) != 0 || ocd_exportkey_sign(o->key_pem, m.p, m.n, sig, &n) != 0 ? fail(x, "the export could not be signed")
           : archive_bytes(x, OCD_WSEXPORT_ROOT "manifest.json", m.p, m.n) || archive_bytes(x, OCD_WSEXPORT_ROOT "manifest.sig", sig, n) ||
             archive_bytes(x, OCD_WSEXPORT_ROOT "signer.pem", pub, strlen(pub)) ? -1 : 0;
    free(m.p);
    return rc;
}

/* Every record, and the archive whole. */
static int write_all_of(ex *x, const char *out) {
    static int (*const WRITERS[F_N])(ex *) = {
        write_users, write_fields, write_groups, write_channels, write_bookmarks, write_messages, write_reactions, write_pins, write_emoji, write_attachments, write_calls,
    };
    const ocd_wsexport_opts *o = x->o;
    for (int i = 0; i < F_N; i++) {
        if (jf_open(&x->f[i], out, FILES[i]) != 0) return fail(x, "writing %s: %s", FILES[i], strerror(errno));
        if (WRITERS[i](x) != 0) return -1;
        mbedtls_sha256_finish(&x->f[i].h, x->f[i].digest);
        if (o->progress) fprintf(o->progress, "openchimed: export: %s: %llu records\n", FILES[i], (unsigned long long)x->f[i].count);
        if (i == 0 && o->between) o->between(o->between_ctx);
    }
    for (int i = 0; i < F_N; i++) if (archive_jf(x, &x->f[i]) != 0) return -1;
    if (write_manifest(x) != 0) return -1;
    return ocd_tgz_finish(x->t) == 0 ? 0 : fail(x, "writing the archive: %s", strerror(errno));
}

int ocd_wsexport_write(sqlite3 *db, ocd_blobstore *bs, const char *path, const ocd_wsexport_opts *o,
                       char *err, size_t errcap) {
    ex x;
    struct stat is;
    char part[4096];
    memset(&x, 0, sizeof x);
    x.db = db; x.bs = bs; x.o = o; x.err = err; x.errcap = errcap;
    if (err && errcap) err[0] = '\0';
    if (!db || !bs || !path || !path[0] || !o || !o->key_pem) return fail(&x, "nothing to export from, no file named, or no key to sign with");
    if (lstat(path, &is) == 0) return fail(&x, S_ISDIR(is.st_mode) ? "%s is a folder: an export is one file, name it" : "%s is there already: an export is written only to a new file", path);
    if (snprintf(part, sizeof part, "%s.partial", path) >= (int)sizeof part) return fail(&x, "that name is too long");
    int fd = open(part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return errno == EEXIST ? fail(&x, "%s is there already, from an export that was cut short or is running: remove it", part) : fail(&x, "making %s: %s", part, strerror(errno));
    int rc = (x.t = ocd_tgz_create(fd, o->now_ms / 1000)) ? 0 : fail(&x, "out of memory");
    /* One read transaction for all of it: the first read fixes the snapshot. */
    if (rc == 0 && sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL) != SQLITE_OK) rc = fail(&x, "reading the database: %s", sqlite3_errmsg(db));
    if (rc == 0) {
        rc = write_all_of(&x, path);
        sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    }
    for (int i = 0; i < F_N; i++) jf_close(&x.f[i]);
    free(x.b.p);
    ocd_tgz_free(x.t);
    if (fsync(fd) != 0 && rc == 0) rc = fail(&x, "writing %s: %s", part, strerror(errno));
    if (close(fd) != 0 && rc == 0) rc = fail(&x, "writing %s: %s", part, strerror(errno));
    /* Under its name only now that it is whole, and never over another file. */
    if (rc == 0 && link(part, path) != 0) {
        if (errno == EEXIST) rc = fail(&x, "%s is there already: an export is written only to a new file", path);
        else if (rename(part, path) != 0) rc = fail(&x, "naming it %s: %s", path, strerror(errno));   /* a disk with no links */
    }
    unlink(part);
    if (rc == 0 && o->progress) fprintf(o->progress, "openchimed: export: written to %s\n", path);
    return rc;
}

/* The box's export key, read and nothing written, with what people compare. */
static int own_key(const ocd_config *cfg, char pem[OCD_EXPORTKEY_PEM], char fp[OCD_EXPORTKEY_FP]) {
    char ident[1200], pub[OCD_EXPORTKEY_PEM];
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    pem[0] = fp[0] = '\0';
    snprintf(ident, sizeof ident, "%s/identity/identity.db", cfg->data_dir);
    int ok = sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_URI, NULL) == SQLITE_OK;
    sqlite3_busy_timeout(db, 5000);
    ok = ok && access(ident, F_OK) == 0 && sqlite3_prepare_v2(db, "ATTACH DATABASE 'file:' || ?1 || '?mode=ro' AS ident;", -1, &st, NULL) == SQLITE_OK;
    if (ok) { sqlite3_bind_text(st, 1, ident, -1, SQLITE_STATIC); ok = sqlite3_step(st) == SQLITE_DONE; }
    sqlite3_finalize(st);
    ok = ok && ocd_exportkey_load(db, 0, 0, pem) == 0 && ocd_exportkey_public(pem, pub) == 0 && ocd_exportkey_fingerprint(pub, fp) == 0;
    sqlite3_close(db);
    return ok ? 0 : -1;
}

int ocd_wsexport_check_cli(const char *path, const char *fingerprint) {
    char err[512], pem[OCD_EXPORTKEY_PEM], own[OCD_EXPORTKEY_FP] = "";
    ocd_wsexport_report r;
    if (!fingerprint && ocd_config_load(err, sizeof err) == 0) own_key(ocd_config_get(), pem, own);       /* this box's own, known without being told */
    mbedtls_platform_zeroize(pem, sizeof pem);
    if (ocd_wsexport_check(path, fingerprint, &r, err, sizeof err) != 0) { fprintf(stderr, "openchimed: %s: not a sound export: %s\n", path, err); return 1; }
    char when[40] = "?";
    time_t t = (time_t)(r.exported_ms / 1000);
    struct tm tm;
    if (gmtime_r(&t, &tm)) strftime(when, sizeof when, "%Y-%m-%d %H:%M UTC", &tm);
    printf("%s: whole, and unchanged since it was signed\n  workspace   %s\n  exported    %s\n  messages    %llu\n  attachments %llu\n  signed by   %s\n", path, r.workspace[0] ? r.workspace : "(no name)", when,
           (unsigned long long)r.messages, (unsigned long long)r.attachments, r.fingerprint);
    if (fingerprint) { printf("That is the key you named.\n"); return 0; }
    if (own[0] && strcmp(own, r.fingerprint) == 0) { printf("That is this server's own key.\n"); return 0; }
    printf("Compare that with what the server that exported it printed: anybody can sign a file with a key of their own.\n");
    return 3;
}

int ocd_wsexport_cli(const char *path) {
    char err[512];
    if (ocd_config_load(err, sizeof err) != 0) { fprintf(stderr, "openchimed: config error: %s\n", err); return 1; }
    const ocd_config *cfg = ocd_config_get();
    if (access(cfg->db_path, F_OK) != 0) {
        fprintf(stderr, "openchimed: %s: no database here to export\n", cfg->db_path);
        return 1;
    }
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(cfg->db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        fprintf(stderr, "openchimed: %s: cannot open: %s\n", cfg->db_path, db ? sqlite3_errmsg(db) : "out of memory");
        sqlite3_close(db);
        return 1;
    }
    sqlite3_busy_timeout(db, 5000);
    int have = ocd_schema_version(db), newest = ocd_migrations[ocd_migrations_count - 1].version;
    if (have != newest) {
        fprintf(stderr, "openchimed: %s is at schema %d and this daemon writes %d: export with the daemon that runs it\n",
                cfg->db_path, have, newest);
        sqlite3_close(db);
        return 1;
    }
    /* With S3, the cache in front of it without its uploader: the export reads,
     * and leaves the running daemon's queue and cache to it. */
    ocd_blobstore *bs = cfg->s3.endpoint ? ocd_blobstore_open_stepped(cfg->blob_dir, &cfg->s3)
                                         : ocd_blobstore_open(cfg->blob_dir, NULL);
    if (!bs) {
        fprintf(stderr, "openchimed: the file store could not be opened\n");
        sqlite3_close(db);
        return 1;
    }
    char pem[OCD_EXPORTKEY_PEM], fp[OCD_EXPORTKEY_FP];
    int rc = -1;
    if (own_key(cfg, pem, fp) != 0) snprintf(err, sizeof err, "this workspace has no export key yet: start the daemon once, which makes it");
    else {
        ocd_wsexport_opts o = { .workspace = cfg->workspace_name, .daemon = OCW_BUILD_ID, .now_ms = ocs_clock_wall_ms(), .progress = stderr, .key_pem = pem };
        rc = ocd_wsexport_write(db, bs, path, &o, err, sizeof err);
    }
    mbedtls_platform_zeroize(pem, sizeof pem);
    if (rc == 0) fprintf(stderr, "openchimed: export: signed by this server, whose export fingerprint is\n\n    %s\n\n"
                                 "Keep that apart from the file: whoever checks or imports it compares the two.\n", fp);
    if (rc != 0) fprintf(stderr, "openchimed: export failed: %s\n", err);
    ocd_blobstore_close(bs);
    sqlite3_close(db);
    return rc == 0 ? 0 : 1;
}
