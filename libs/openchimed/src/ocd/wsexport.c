/* The workspace export (wsexport.h, docs/details/EXPORT.md). One read
 * transaction over the whole export, so every file is the same instant of the
 * workspace; each .jsonl hashed as it is written, the manifest last. */

#define _POSIX_C_SOURCE 200809L
#include "ocd/wsexport.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <mbedtls/sha256.h>

#include "ocd/config.h"
#include "ocd/migrate.h"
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
    uint64_t count;
    mbedtls_sha256_context h;
    uint8_t digest[32];
    int open, done;
} jfile;

static int open_private(const char *path) {
    return open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
}

static int write_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t k = write(fd, c, n);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        c += k; n -= (size_t)k;
    }
    return 0;
}

static int jf_open(jfile *f, const char *dir, const char *name) {
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    f->name = name;
    f->fd = open_private(path);
    if (f->fd < 0) return -1;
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
    b->n = 0;
    if (b->p) b->p[0] = '\0';
    return 0;
}

static int jf_close(jfile *f) {
    if (!f->open) return 0;
    mbedtls_sha256_finish(&f->h, f->digest);
    mbedtls_sha256_free(&f->h);
    f->open = 0;
    int rc = fsync(f->fd);
    if (close(f->fd) != 0) rc = -1;
    f->done = rc == 0;
    return rc;
}

/* --- the export ----------------------------------------------------------------- */

enum { F_USERS, F_CHANNELS, F_MESSAGES, F_REACTIONS, F_PINS, F_ATTACHMENTS, F_CALLS, F_N };
static const char *const FILES[F_N] = {
    "users.jsonl", "channels.jsonl", "messages.jsonl", "reactions.jsonl",
    "pins.jsonl", "attachments.jsonl", "calls.jsonl",
};

typedef struct {
    sqlite3 *db;
    ocd_blobstore *bs;
    const char *dir;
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

static int write_users(ex *x) {
    jfile *f = &x->f[F_USERS];
    sqlite3_stmt *st = prep(x, "SELECT id, subject, display_name, full_name, email, role, disabled, created_at_ms "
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
        sb_f(&x->b, "%lld}", (long long)sqlite3_column_int64(st, 7));
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static int write_channels(ex *x) {
    jfile *f = &x->f[F_CHANNELS];
    sqlite3_stmt *st = prep(x,
        "SELECT c.id, c.kind, c.name, c.topic, c.description, c.is_public, c.archived_at_ms, c.created_at_ms, c.call_id, "
        "       (SELECT COUNT(*) FROM channel_members m WHERE m.channel_id=c.id) "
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
        sb_f(&x->b, ",\"created_ms\":%lld,\"call\":", (long long)sqlite3_column_int64(st, 7));
        sb_col_id(&x->b, st, 8);
        sb_s(&x->b, "}");
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

static int write_messages(ex *x) {
    jfile *f = &x->f[F_MESSAGES];
    sqlite3_stmt *st = prep(x,
        "SELECT id, channel_id, author_id, created_at_ms, body, edited_at_ms, parent_id, kind, call_id, deleted_at_ms "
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

/* An attachment's bytes, from the store to attachments/<id>. */
static int copy_bytes(ex *x, sqlite3_int64 id, const char *key, sqlite3_int64 size) {
    uint64_t have = 0;
    ocd_blob_reader *r = ocd_blob_get_begin(x->bs, key, &have);
    if (!r) return fail(x, "attachment %lld: its bytes could not be read: %s", (long long)id, strerror(errno));
    char path[4096];
    snprintf(path, sizeof path, "%s/attachments/%lld", x->dir, (long long)id);
    int fd = open_private(path);
    if (fd < 0) { ocd_blob_get_close(r); return fail(x, "writing %s: %s", path, strerror(errno)); }
    static char buf[1 << 16];
    long k;
    uint64_t total = 0;
    while ((k = ocd_blob_get_chunk(r, buf, sizeof buf)) > 0) {
        if (write_all(fd, buf, (size_t)k) != 0) { k = -2; break; }
        total += (uint64_t)k;
    }
    ocd_blob_get_close(r);
    int ok = k == 0 && fsync(fd) == 0;
    if (close(fd) != 0) ok = 0;
    if (!ok) return fail(x, "attachment %lld: copying its bytes failed", (long long)id);
    if (size >= 0 && total != (uint64_t)size)
        return fail(x, "attachment %lld: the store holds %llu bytes, its record says %lld",
                    (long long)id, (unsigned long long)total, (long long)size);
    return 0;
}

static int write_attachments(ex *x) {
    jfile *f = &x->f[F_ATTACHMENTS];
    char adir[4096];
    snprintf(adir, sizeof adir, "%s/attachments", x->dir);
    if (mkdir(adir, 0700) != 0) return fail(x, "making %s: %s", adir, strerror(errno));
    sqlite3_stmt *st = prep(x,
        "SELECT a.id, a.filename, a.mime, a.size, a.sha256, a.reclaimed_at_ms, a.storage_key "
        "  FROM attachments a JOIN messages m ON m.id=a.message_id "
        " WHERE m.channel_id IN " EXPORTED_CH " ORDER BY a.id;");
    if (!st) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 id = sqlite3_column_int64(st, 0), size = sqlite3_column_int64(st, 3);
        int reclaimed = sqlite3_column_int64(st, 5) != 0;
        sb_f(&x->b, "{\"id\":\"%lld\",\"filename\":", (long long)id);
        sb_col_text(&x->b, st, 1);
        sb_s(&x->b, ",\"mime\":"); sb_col_text(&x->b, st, 2);
        sb_f(&x->b, ",\"size\":%lld,\"sha256\":", (long long)size);
        const unsigned char *h = sqlite3_column_blob(st, 4);
        if (h && sqlite3_column_bytes(st, 4) == 32) {
            char hex[65];
            for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
            sb_jstr(&x->b, hex);
        } else {
            sb_s(&x->b, "null");
        }
        if (reclaimed) sb_s(&x->b, ",\"path\":null}");    /* the bytes are gone; the record stays */
        else sb_f(&x->b, ",\"path\":\"attachments/%lld\"}", (long long)id);
        if (!reclaimed && copy_bytes(x, id, (const char *)sqlite3_column_text(st, 6), size) != 0) {
            sqlite3_finalize(st); return -1;
        }
        if (jf_line(f, &x->b) != 0) { sqlite3_finalize(st); return fail(x, "writing %s: %s", f->name, strerror(errno)); }
    }
    sqlite3_finalize(st);
    return step_done(x, rc);
}

/* One of a call's lists: `sql` with the call's id bound, each row written by
 * `row`. */
static int call_list(ex *x, const char *key, const char *sql, sqlite3_int64 call,
                     void (*row)(sbuf *b, sqlite3_stmt *st)) {
    sqlite3_stmt *st = prep(x, sql);
    if (!st) return -1;
    sqlite3_bind_int64(st, 1, call);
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
            call_list(x, "invitees", "SELECT user_id, invited_by, invited_at_ms, declined_at_ms FROM call_invitees "
                                     "WHERE call_id=?1 ORDER BY invited_at_ms, user_id;", id, row_invitee) ||
            call_list(x, "stays", "SELECT user_id, joined_at_ms, left_at_ms FROM call_participants "
                                  "WHERE call_id=?1 ORDER BY joined_at_ms, id;", id, row_stay) ||
            call_list(x, "events", "SELECT at_ms, user_id, kind, detail FROM call_events "
                                   "WHERE call_id=?1 ORDER BY at_ms, id;", id, row_event) ||
            call_list(x, "recordings", "SELECT id, started_by, started_at_ms, stopped_at_ms, state, duration_ms, "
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
            if (call_list(x, "lines", "SELECT speaker, start_ms, end_ms, text FROM call_transcript_lines "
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

/* manifest.json, last: the files as written, and `incomplete` when the export
 * failed part way, so a reader knows not to trust it. */
static int write_manifest(ex *x, int incomplete) {
    sbuf m = {0};
    const ocd_wsexport_opts *o = x->o;
    sb_f(&m, "{\"version\":%d,\"workspace\":", OCD_WSEXPORT_VERSION);
    sb_jstr(&m, o && o->workspace && o->workspace[0] ? o->workspace : NULL);
    sb_f(&m, ",\"exported_ms\":%llu,\"daemon\":", (unsigned long long)(o ? o->now_ms : 0));
    sb_jstr(&m, o && o->daemon ? o->daemon : OCW_BUILD_ID);
    sb_s(&m, ",\"files\":{");
    int first = 1;
    for (int i = 0; i < F_N; i++) {
        if (!x->f[i].done) continue;
        char hex[65];
        for (int k = 0; k < 32; k++) snprintf(hex + 2 * k, 3, "%02x", x->f[i].digest[k]);
        sb_f(&m, "%s\"%s\":{\"count\":", first ? "" : ",", FILES[i]);
        sb_f(&m, "%llu,\"sha256\":\"", (unsigned long long)x->f[i].count);
        sb_s(&m, hex);
        sb_s(&m, "\"}");
        first = 0;
    }
    sb_s(&m, "}");
    if (incomplete) sb_s(&m, ",\"incomplete\":true");
    sb_s(&m, "}\n");
    char path[4096];
    snprintf(path, sizeof path, "%s/manifest.json", x->dir);
    int fd = open_private(path);
    int rc = fd >= 0 && !m.oom && write_all(fd, m.p, m.n) == 0 && fsync(fd) == 0 ? 0 : -1;
    if (fd >= 0 && close(fd) != 0) rc = -1;
    free(m.p);
    return rc;
}

/* `dir` absent (made now) or an empty folder; 0, or -1 with nothing touched. */
static int claim_dir(ex *x) {
    if (mkdir(x->dir, 0700) == 0) return 0;
    if (errno != EEXIST) return fail(x, "making %s: %s", x->dir, strerror(errno));
    DIR *d = opendir(x->dir);
    if (!d) return fail(x, "%s: %s", x->dir, strerror(errno));
    struct dirent *e;
    int empty = 1;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) { empty = 0; break; }
    closedir(d);
    return empty ? 0 : fail(x, "%s is not empty: an export is written only into an empty or new folder", x->dir);
}

int ocd_wsexport_write(sqlite3 *db, ocd_blobstore *bs, const char *dir, const ocd_wsexport_opts *o,
                       char *err, size_t errcap) {
    ex x;
    memset(&x, 0, sizeof x);
    x.db = db; x.bs = bs; x.dir = dir; x.o = o; x.err = err; x.errcap = errcap;
    if (err && errcap) err[0] = '\0';
    if (!db || !bs || !dir || !dir[0]) return fail(&x, "nothing to export from, or no folder named");
    if (claim_dir(&x) != 0) return -1;
    /* One read transaction for all of it: the first read fixes the snapshot. */
    if (sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL) != SQLITE_OK) {
        fail(&x, "reading the database: %s", sqlite3_errmsg(db));
        write_manifest(&x, 1);
        return -1;
    }
    static int (*const WRITERS[F_N])(ex *) = {
        write_users, write_channels, write_messages, write_reactions, write_pins, write_attachments, write_calls,
    };
    int rc = 0;
    for (int i = 0; i < F_N && rc == 0; i++) {
        if (jf_open(&x.f[i], dir, FILES[i]) != 0) { rc = fail(&x, "writing %s: %s", FILES[i], strerror(errno)); break; }
        rc = WRITERS[i](&x);
        if (jf_close(&x.f[i]) != 0 && rc == 0) rc = fail(&x, "writing %s: %s", FILES[i], strerror(errno));
        if (rc != 0) x.f[i].done = 0;          /* a file cut short is not one the manifest vouches for */
        if (rc == 0 && o && o->progress)
            fprintf(o->progress, "openchimed: export: %s: %llu records\n", FILES[i], (unsigned long long)x.f[i].count);
        if (rc == 0 && i == 0 && o && o->between) o->between(o->between_ctx);
    }
    for (int i = 0; i < F_N; i++) if (x.f[i].open) { jf_close(&x.f[i]); x.f[i].done = 0; }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    free(x.b.p);
    if (write_manifest(&x, rc != 0) != 0 && rc == 0) rc = fail(&x, "writing manifest.json: %s", strerror(errno));
    if (rc == 0 && o && o->progress) fprintf(o->progress, "openchimed: export: written to %s\n", dir);
    return rc;
}

int ocd_wsexport_cli(const char *dir) {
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
    ocd_wsexport_opts o = { cfg->workspace_name, OCW_BUILD_ID, ocs_clock_wall_ms(), stderr, NULL, NULL };
    int rc = ocd_wsexport_write(db, bs, dir, &o, err, sizeof err);
    if (rc != 0) fprintf(stderr, "openchimed: export failed: %s\n", err);
    ocd_blobstore_close(bs);
    sqlite3_close(db);
    return rc == 0 ? 0 : 1;
}
