/* The workspace import (wsimport.h, docs/details/EXPORT.md §6). The export is checked whole
 * before anything is written (ocd_wsexport_check). Then its .jsonl files are laid out beside
 * it without names, its attachments go into the file store under keys of their own, and one
 * transaction takes every record in, each after those it names. Whatever goes wrong, the
 * transaction is undone and the files go.
 *
 * Every id is another here: `imported` remembers which became which, by the key the export is
 * signed with, so links and mentions are put right and a second import adds only what is new. */

#include "ocd/activity.h"
#include "ocd/wsimport.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ocd/auth.h"
#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "ocd/exportkey.h"
#include "ocd/migrate.h"
#include "ocd/tgz.h"
#include "ocd/wsexport.h"
#include "ocs/clock.h"
#include "oct/json.h"
#include "ocw/protocol.h"

/* ==== What became what ============================================================== */

#define GONE (-1)                /* brought before, and removed here since: not brought back */

typedef struct { uint64_t *k; int64_t *v; size_t n, cap; } idmap;
static size_t slot_of(const idmap *m, uint64_t k) {
    size_t i = (size_t)(k * 0x9E3779B97F4A7C15ull) & (m->cap - 1);
    while (m->k[i] && m->k[i] != k) i = (i + 1) & (m->cap - 1);
    return i;
}
static int64_t map_get(const idmap *m, uint64_t k) {
    if (!m->cap || !k) return 0;
    size_t i = slot_of(m, k);
    return m->k[i] ? m->v[i] : 0;
}
static int map_put(idmap *m, uint64_t k, int64_t v) {
    if ((m->n + 1) * 4 > m->cap * 3) {
        idmap g = { .cap = m->cap ? m->cap * 2 : 1024 };
        g.k = calloc(g.cap, sizeof *g.k); g.v = calloc(g.cap, sizeof *g.v);
        if (!g.k || !g.v) { free(g.k); free(g.v); return -1; }
        for (size_t i = 0; i < m->cap; i++) if (m->k[i]) { size_t s = slot_of(&g, m->k[i]); g.k[s] = m->k[i]; g.v[s] = m->v[i]; g.n++; }
        free(m->k); free(m->v);
        *m = g;
    }
    size_t i = slot_of(m, k);
    if (!m->k[i]) { m->k[i] = k; m->n++; }
    m->v[i] = v;
    return 0;
}
static void map_free(idmap *m) { free(m->k); free(m->v); memset(m, 0, sizeof *m); }

/* ==== The import ===================================================================== */

enum { USERS, FIELDS, GROUPS, CHANNELS, BOOKMARKS, MESSAGES, REACTIONS, PINS, EMOJI, ATTACHMENTS, CALLS, N_FILES };
static const char *const FILES[N_FILES] = { "users.jsonl", "profile_fields.jsonl", "groups.jsonl", "channels.jsonl", "bookmarks.jsonl", "messages.jsonl",
                                            "reactions.jsonl", "pins.jsonl", "emoji.jsonl", "attachments.jsonl", "calls.jsonl" };
/* What has an id of its own, and what its rows are in. */
enum { K_USER, K_FIELD, K_GROUP, K_CHANNEL, K_MESSAGE, K_FILE, K_CALL, N_KINDS };
static const struct { const char *name, *table; } KIND[N_KINDS] = { { "user", "users" }, { "field", "profile_fields" }, { "group", "user_groups" }, { "channel", "channels" },
                                                                    { "message", "messages" }, { "file", "attachments" }, { "call", "calls" } };

typedef struct { char key[33]; uint64_t id; } stored;
typedef struct { uint64_t src; int64_t here; char name[80]; uint64_t had, messages, replies, files; int fresh, told; } chan;

typedef struct {
    sqlite3 *db;
    ocd_blobstore *bs;
    const ocd_wsimport_opts *o;
    ocd_wsimport_counts *n;
    ocd_wsexport_report is;
    char *err; size_t errcap;
    struct { const char *sql; sqlite3_stmt *st; } st[96]; int n_st;
    FILE *f[N_FILES];
    char *line; size_t line_cap;
    oct_json d;
    idmap map[N_KINDS], came, ci, blob, at;  /* ids; people new to this import, 2 for an account it made; a channel's place in `c`; an attachment's place in `s`; its record's in attachments.jsonl */
    stored *s; size_t ns, caps;
    chan *c; size_t nc, capc;
    int64_t any_channel;                 /* one to hang a picture on, which belongs to none */
    uint64_t links_left, *late; size_t n_late, cap_late;   /* messages whose links name one further on */
    struct { char was[OCW_EMOJI_NAME_MAX + 1], now[OCW_EMOJI_NAME_MAX + 1]; } *em; size_t n_em, cap_em;
    char *attn, *made; size_t n_attn, n_made;
    /* Into the store, as the archive is read. */
    const char *beside;
    ocd_blob_writer *w; FILE *out; uint64_t id;
} im;

static int fail(im *x, const char *fmt, ...) {
    if (!x->err[0]) { va_list ap; va_start(ap, fmt); vsnprintf(x->err, x->errcap, fmt, ap); va_end(ap); }
    return -1;
}

/* A line of the log. What people wrote is in it only as names, and on one line. */
static void vsay(im *x, int loud, const char *fmt, va_list ap) {
    char t[1200], when[16];
    vsnprintf(t, sizeof t, fmt, ap);
    for (char *p = t; *p; p++) if ((unsigned char)*p < 0x20 || *p == 0x7F) *p = ' ';
    time_t s = (time_t)(ocs_clock_wall_ms() / 1000);
    struct tm tm;
    strftime(when, sizeof when, "%H:%M:%S", gmtime_r(&s, &tm));
    if (x->o->log) fprintf(x->o->log, "%s  %s\n", when, t);
    if (loud && x->o->screen) fprintf(x->o->screen, "openchimed: import: %s\n", t);
}
__attribute__((format(printf, 2, 3))) static void say(im *x, const char *fmt, ...) { va_list ap; va_start(ap, fmt); vsay(x, 0, fmt, ap); va_end(ap); }
__attribute__((format(printf, 2, 3))) static void tell(im *x, const char *fmt, ...) { va_list ap; va_start(ap, fmt); vsay(x, 1, fmt, ap); va_end(ap); }

static void keep(char **to, size_t *n, const char *s) {
    const size_t k = strlen(s);
    char *g = realloc(*to, *n + k + 4);
    if (!g) return;
    *n += (size_t)sprintf(g + *n, "  %s\n", s);
    for (char *p = g + *n - k - 1; *p != '\n'; p++) if ((unsigned char)*p < 0x20) *p = ' ';
    *to = g;
}
/* Said where it happened, and again in the report. */
__attribute__((format(printf, 2, 3))) static void attend(im *x, const char *fmt, ...) {
    char t[700];
    va_list ap;
    va_start(ap, fmt); vsnprintf(t, sizeof t, fmt, ap); va_end(ap);
    say(x, "%s", t);
    keep(&x->attn, &x->n_attn, t);
    x->n->attention++;
}

/* --- the database --------------------------------------------------------------------- */

static sqlite3_stmt *prep(im *x, const char *sql) {
    for (int i = 0; i < x->n_st; i++) if (x->st[i].sql == sql) { sqlite3_reset(x->st[i].st); sqlite3_clear_bindings(x->st[i].st); return x->st[i].st; }
    sqlite3_stmt *st = NULL;
    if (x->n_st == (int)(sizeof x->st / sizeof x->st[0]) || sqlite3_prepare_v2(x->db, sql, -1, &st, NULL) != SQLITE_OK) { fail(x, "the database: %s", sqlite3_errmsg(x->db)); return NULL; }
    x->st[x->n_st].sql = sql;
    x->st[x->n_st++].st = st;
    return st;
}
/* `how` is a letter a value: i a number, n a number or NULL for 0, t a text or NULL, b a
 * blob and its length. */
static sqlite3_stmt *bound(im *x, const char *sql, const char *how, va_list ap) {
    sqlite3_stmt *st = prep(x, sql);
    for (int i = 1; st && *how; how++, i++) {
        if (*how == 't') sqlite3_bind_text(st, i, va_arg(ap, const char *), -1, SQLITE_TRANSIENT);
        else if (*how == 'b') { const void *p = va_arg(ap, const void *); size_t k = va_arg(ap, size_t); if (p) sqlite3_bind_blob(st, i, p, (int)k, SQLITE_TRANSIENT); }
        else { int64_t v = va_arg(ap, int64_t); if (v || *how == 'i') sqlite3_bind_int64(st, i, v); }
    }
    return st;
}
/* Every statement's text is a literal, whose address is how it is found again. */
static int run(im *x, const char *sql, const char *how, ...) {
    va_list ap;
    va_start(ap, how);
    sqlite3_stmt *st = bound(x, sql, how, ap);
    va_end(ap);
    if (!st) return -1;
    const int rc = sqlite3_step(st);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) return fail(x, "the database: %s", sqlite3_errmsg(x->db));
    sqlite3_reset(st);
    return 0;
}
/* The first column of the first row, or 0. */
static int64_t one(im *x, const char *sql, const char *how, ...) {
    va_list ap;
    va_start(ap, how);
    sqlite3_stmt *st = bound(x, sql, how, ap);
    va_end(ap);
    int64_t v = st && sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : 0;
    if (st) sqlite3_reset(st);
    return v;
}
static int64_t last(im *x) { return sqlite3_last_insert_rowid(x->db); }

static int64_t here(im *x, int kind, uint64_t src) { int64_t v = map_get(&x->map[kind], src); return v > 0 ? v : 0; }
static int became(im *x, int kind, uint64_t src, int64_t id) {
    if (map_put(&x->map[kind], src, id) != 0) return fail(x, "out of memory");
    return run(x, "INSERT INTO imported(source, kind, source_id, local_id) VALUES(?1,?2,?3,?4);", "ttii", x->is.fingerprint, KIND[kind].name, (int64_t)src, id);
}
/* What earlier imports of this workspace's exports brought. */
static int remember(im *x) {
    for (int k = 0; k < N_KINDS; k++) {
        char sql[200];
        sqlite3_stmt *st = NULL;
        snprintf(sql, sizeof sql, "SELECT i.source_id, CASE WHEN t.id IS NULL THEN -1 ELSE t.id END FROM imported i LEFT JOIN %s t ON t.id=i.local_id WHERE i.source=?1 AND i.kind=?2;", KIND[k].table);
        if (sqlite3_prepare_v2(x->db, sql, -1, &st, NULL) != SQLITE_OK) return fail(x, "the database: %s", sqlite3_errmsg(x->db));
        sqlite3_bind_text(st, 1, x->is.fingerprint, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, KIND[k].name, -1, SQLITE_STATIC);
        int rc;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) if (map_put(&x->map[k], (uint64_t)sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1)) != 0) { rc = SQLITE_NOMEM; break; }
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) return fail(x, "reading what was imported before failed");
    }
    return 0;
}

/* --- a record ------------------------------------------------------------------------- */

/* The next line of `file`, read: 1; 0 at its end. */
static int next(im *x, int file) {
    oct_json_free(&x->d);
    memset(&x->d, 0, sizeof x->d);
    const ssize_t n = getline(&x->line, &x->line_cap, x->f[file]);
    if (n <= 0) return ferror(x->f[file]) ? fail(x, "reading %s: %s", FILES[file], strerror(errno)) : 0;
    if (oct_json_parse(&x->d, x->line, (size_t)n) != 0 || x->d.t[0].type != JSMN_OBJECT) return fail(x, "a record in %s cannot be read", FILES[file]);
    return 1;
}
static uint64_t id_at(im *x, int t) {
    char s[32], *end;
    if (t < 0 || x->d.t[t].type != JSMN_STRING || oct_json_str(&x->d, t, s, sizeof s) != 0 || s[0] < '1' || s[0] > '9') return 0;
    const unsigned long long v = strtoull(s, &end, 10);
    return *end || v > INT64_MAX ? 0 : v;
}
static uint64_t id_in(im *x, int obj, const char *key) { return id_at(x, oct_json_get(&x->d, obj, key)); }
static uint64_t id_(im *x, const char *key) { return id_in(x, 0, key); }
static int64_t num_in(im *x, int obj, const char *key) { uint64_t v = 0; int t = oct_json_get(&x->d, obj, key); return t >= 0 && oct_json_u64(&x->d, t, &v) == 0 && v <= INT64_MAX ? (int64_t)v : 0; }
static int64_t num(im *x, const char *key) { return num_in(x, 0, key); }
static int yes_in(im *x, int obj, const char *key) { int t = oct_json_get(&x->d, obj, key); return t >= 0 && oct_json_true(&x->d, t); }
/* The string there, the caller's to free; NULL for null or none. */
static char *str_at(im *x, int t) {
    if (t < 0 || x->d.t[t].type != JSMN_STRING) return NULL;
    const size_t cap = (size_t)(x->d.t[t].end - x->d.t[t].start) + 1;
    char *s = malloc(cap);
    if (s && oct_json_str(&x->d, t, s, cap) != 0) { free(s); s = NULL; }
    return s;
}
static char *str_in(im *x, int obj, const char *key) { return str_at(x, oct_json_get(&x->d, obj, key)); }
static char *str(im *x, const char *key) { return str_in(x, 0, key); }
/* Each element of the array `key` in `obj`: its token in `t`. */
#define EACH(x, obj, key, t) \
    for (int a_ = oct_json_get(&(x)->d, (obj), (key)), k_ = 0, t = a_ + 1; a_ >= 0 && (x)->d.t[a_].type == JSMN_ARRAY && k_ < (x)->d.t[a_].size; k_++, t = oct_json_skip(&(x)->d, t))

/* `s` with `end` after it, within `max` bytes and whole characters; `n`, over 1, too. */
static void with_end(const char *s, const char *end, int n, size_t max, char *out, size_t cap) {
    char tail[40];
    if (n > 1) snprintf(tail, sizeof tail, "%s-%d", end, n); else snprintf(tail, sizeof tail, "%s", end);
    size_t k = strlen(s);
    if (k + strlen(tail) > max) { k = max - strlen(tail); while (k && ((unsigned char)s[k] & 0xC0) == 0x80) k--; }
    snprintf(out, cap, "%.*s%s", (int)k, s, tail);
}

/* ==== Out of the archive ============================================================== */

static int on_file(void *ctx, const char *full, uint64_t size) {
    im *x = ctx;
    const char *name = full + strlen(OCD_WSEXPORT_ROOT);
    x->w = NULL; x->out = NULL; x->id = 0;
    for (int i = 0; i < N_FILES; i++) if (strcmp(name, FILES[i]) == 0) { x->out = x->f[i]; return 0; }
    if (strncmp(name, "attachments/", 12) != 0) return 0;                 /* the manifest and its own; or what this daemon does not know */
    x->id = strtoull(name + 12, NULL, 10);
    if (map_get(&x->map[K_FILE], x->id)) { x->id = 0; return 0; }         /* here already */
    if (x->ns == x->caps) {
        size_t cap = x->caps ? x->caps * 2 : 256;
        stored *g = realloc(x->s, cap * sizeof *g);
        if (!g) return fail(x, "out of memory");
        x->s = g; x->caps = cap;
    }
    uint8_t rnd[16];
    stored *s = &x->s[x->ns];
    if (ocd_rand_bytes(rnd, sizeof rnd) != 0) return fail(x, "no random bytes to name a file with");
    for (int i = 0; i < 16; i++) snprintf(s->key + 2 * i, 3, "%02x", rnd[i]);
    s->id = x->id;
    if (!(x->w = ocd_blob_put_begin(x->bs, s->key, size))) return fail(x, "attachment %llu could not be stored: %s", (unsigned long long)x->id, strerror(errno));
    return 0;
}
static int on_data(void *ctx, const uint8_t *p, size_t n) {
    im *x = ctx;
    if (x->out) return fwrite(p, 1, n, x->out) == n ? 0 : fail(x, "laying the export out beside itself: %s", strerror(errno));
    return !x->w || ocd_blob_put_chunk(x->w, p, n) == 0 ? 0 : fail(x, "attachment %llu could not be stored", (unsigned long long)x->id);
}
static int on_whole(void *ctx) {
    im *x = ctx;
    if (!x->w) return 0;
    ocd_blob_writer *w = x->w;
    x->w = NULL;
    if (ocd_blob_put_commit(w) < 0) return fail(x, "attachment %llu could not be stored", (unsigned long long)x->id);
    if (map_put(&x->blob, x->id, (int64_t)++x->ns) != 0) return fail(x, "out of memory");
    return 0;
}

static int lay_out(im *x, int fd) {
    static const ocd_tgz_reader READ = { on_file, on_data, on_whole };
    const char *slash = strrchr(x->beside, '/');
    for (int i = 0; i < N_FILES; i++) {
        char p[4096];
        snprintf(p, sizeof p, "%.*s.openchime-import-XXXXXX", slash ? (int)(slash - x->beside) + 1 : 0, x->beside);
        int t = mkostemp(p, O_CLOEXEC);
        if (t >= 0) unlink(p);
        if (t < 0 || !(x->f[i] = fdopen(t, "w+"))) { if (t >= 0) close(t); return fail(x, "laying the export out beside itself: %s", strerror(errno)); }
    }
    char why[200] = "";
    if (lseek(fd, 0, SEEK_SET) != 0 || ocd_tgz_read(fd, &READ, x, why, sizeof why) != 0) {
        if (x->w) { ocd_blob_put_abort(x->w); x->w = NULL; }
        return fail(x, "%s", why[0] ? why : "the export could not be read again");
    }
    for (int i = 0; i < N_FILES; i++) if (fflush(x->f[i]) != 0 || fseeko(x->f[i], 0, SEEK_SET) != 0) return fail(x, "laying the export out beside itself: %s", strerror(errno));
    return 0;
}

/* ==== People ========================================================================== */

static int take_fields(im *x) {
    for (int r; (r = next(x, FIELDS)) != 0; ) {
        if (r < 0) return -1;
        const uint64_t src = id_(x, "id");
        if (!src) return fail(x, "a record in profile_fields.jsonl has no id");
        if (map_get(&x->map[K_FIELD], src)) { x->n->already++; continue; }
        char *label = str(x, "label"), *kind = str(x, "kind"), *section = str(x, "section");
        int rc = 0;
        int64_t id = label ? one(x, "SELECT id FROM profile_fields WHERE lower(label)=lower(?1) AND kind=?2;", "tt", label, kind ? kind : "text") : 0;
        if (id) say(x, "profile field  \"%s\" is here already", label);
        else if (!label || !kind || (strcmp(kind, "text") && strcmp(kind, "link") && strcmp(kind, "date") && strcmp(kind, "person"))) attend(x, "The profile field \"%s\" is of a kind this server does not have, and was left out", label ? label : "?");
        else if (one(x, "SELECT COUNT(*) FROM profile_fields;", "") >= OCW_MAX_PROFILE_FIELDS) attend(x, "The profile field \"%s\" was left out: there are %d already, the most there may be", label, OCW_MAX_PROFILE_FIELDS);
        else {
            rc = run(x, "INSERT INTO profile_fields(label, kind, position, created_at_ms, section) VALUES(?1,?2,(SELECT COALESCE(MAX(position)+1,0) FROM profile_fields),?3,?4);", "ttit", label, kind, num(x, "created_ms"), section ? section : "");
            id = last(x);
            x->n->fields++;
            say(x, "profile field  \"%s\" added", label);
        }
        if (rc == 0 && id) rc = became(x, K_FIELD, src, id);
        free(label); free(kind); free(section);
        if (rc) return -1;
    }
    return 0;
}

/* The account mail at `email` finds here: a person's own, or one their provider vouched for. */
static int64_t account_of(im *x, const char *email) {
    return one(x, "SELECT u.id FROM users u LEFT JOIN user_identities i ON i.user_id=u.id AND lower(i.email)=lower(?1) "
                  "WHERE u.is_system=0 AND u.kind='human' AND (lower(u.email)=lower(?1) OR i.id IS NOT NULL) ORDER BY u.disabled, u.id LIMIT 1;", "t", email);
}

static int take_user(im *x) {
    const uint64_t src = id_(x, "id");
    if (!src) return fail(x, "a record in users.jsonl has no id");
    if (map_get(&x->map[K_USER], src)) { x->n->already++; return 0; }
    char *name = str(x, "display_name"), *email = str(x, "email"), *kind = str(x, "kind"), *subject = str(x, "subject");
    const int system = kind && !strcmp(kind, "system"), person = !kind || !strcmp(kind, "person");
    const char *called = name && name[0] ? name : email && email[0] ? email : "(no name)";
    int rc = 0, made = 0;
    int64_t id = system && subject ? one(x, "SELECT id FROM users WHERE subject=?1;", "t", subject) : person && email && email[0] ? account_of(x, email) : 0;
    if (id && !system) {
        char *now = NULL;
        sqlite3_stmt *st = prep(x, "SELECT display_name FROM users WHERE id=?1;");
        if (st) { sqlite3_bind_int64(st, 1, id); if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0)) now = strdup((const char *)sqlite3_column_text(st, 0)); sqlite3_reset(st); }
        say(x, "person   %s <%s> is \"%s\" here", called, email, now ? now : "?");
        free(now);
        x->n->matched++;
    } else if (!id) {
        char sub[120];
        if (system && subject) snprintf(sub, sizeof sub, "%s", subject);
        else snprintf(sub, sizeof sub, "imported:%s:%llu", x->is.fingerprint, (unsigned long long)src);
        static const char *const OWN[] = { "title", "pronouns", "pronunciation", "phone", "time_zone" };
        char *own[5], *full = str(x, "full_name");
        for (int i = 0; i < 5; i++) own[i] = str(x, OWN[i]);
        rc = run(x, "INSERT INTO users(subject, email, display_name, full_name, created_at_ms, role, disabled, is_system, kind, title, pronouns, pronunciation, phone, timezone, activity_seen_ms) "
                    "VALUES(?1,?2,?3,?4,?5,'member',0,?6,?7,?8,?9,?10,?11,?12,?13);", "ttttiitttttti",
                 sub, email, name ? name : "", full, num(x, "created_ms"), (int64_t)(system ? 1 : 0),
                 !strcmp(kind ? kind : "", "agent") || !strcmp(kind ? kind : "", "bot") || !strcmp(kind ? kind : "", "visitor") ? kind : "human",
                 own[0], own[1], own[2], own[3], own[4], (int64_t)x->o->now_ms);
        id = last(x);
        made = 1;
        for (int i = 0; i < 5; i++) free(own[i]);
        free(full);
        if (rc == 0 && person) {
            char t[400];
            snprintf(t, sizeof t, "%s%s%s%s", called, email && email[0] ? " <" : "", email ? email : "", email && email[0] ? ">" : " (no email: an invitation cannot find them)");
            say(x, "person   %s has no account here: made, deactivated", t);
            keep(&x->made, &x->n_made, t);
            x->n->made++;
        } else if (rc == 0) say(x, "account  %s (%s): made, deactivated", called, kind ? kind : "person");
    }
    if (rc == 0) rc = became(x, K_USER, src, id);
    if (rc == 0 && map_put(&x->came, src, made ? 2 : 1) != 0) rc = fail(x, "out of memory");
    free(name); free(email); free(kind); free(subject);
    return rc;
}
static int take_users(im *x) {
    for (int r; (r = next(x, USERS)) != 0; ) if (r < 0 || take_user(x) != 0) return -1;
    /* What they say of themselves, where they say nothing here. One that names a person
     * holds an id, so everyone is here first. */
    rewind(x->f[USERS]);
    for (int r; (r = next(x, USERS)) != 0; ) {
        if (r < 0) return -1;
        const uint64_t src = id_(x, "id");
        const int64_t u = here(x, K_USER, src);
        if (!u || !map_get(&x->came, src)) continue;
        EACH(x, 0, "fields", t) {
            const int64_t f = here(x, K_FIELD, id_in(x, t, "field"));
            char *v = f ? str_in(x, t, "value") : NULL, who[24];
            int rc = 0;
            if (v && one(x, "SELECT kind='person' FROM profile_fields WHERE id=?1;", "i", f)) {
                const int64_t w = here(x, K_USER, id_in(x, t, "value"));
                snprintf(who, sizeof who, "%lld", (long long)w);
                free(v);
                v = w ? strdup(who) : NULL;
            }
            if (v && v[0]) rc = run(x, "INSERT OR IGNORE INTO profile_field_values(user_id, field_id, value) VALUES(?1,?2,?3);", "iit", u, f, v);
            free(v);
            if (rc) return -1;
        }
    }
    return 0;
}

static int take_groups(im *x) {
    for (int r; (r = next(x, GROUPS)) != 0; ) {
        if (r < 0) return -1;
        const uint64_t src = id_(x, "id");
        if (!src) return fail(x, "a record in groups.jsonl has no id");
        int64_t id = map_get(&x->map[K_GROUP], src);
        if (id) x->n->already++;
        else {
            char *handle = str(x, "handle"), *name = str(x, "name"), *what = str(x, "description"), as[OCW_GROUP_HANDLE_MAX + 1];
            snprintf(as, sizeof as, "%s", handle ? handle : "group");
            for (int i = 1; one(x, "SELECT 1 FROM user_groups WHERE lower(handle)=lower(?1);", "t", as); i++) with_end(handle ? handle : "group", "-imported", i, OCW_GROUP_HANDLE_MAX, as, sizeof as);
            int rc = 0;
            if (one(x, "SELECT COUNT(*) FROM user_groups;", "") >= OCW_MAX_GROUPS) attend(x, "The group @%s was left out: there are %u already, the most there may be", as, OCW_MAX_GROUPS);
            else {
                rc = run(x, "INSERT INTO user_groups(handle, name, description, created_by, created_at_ms) VALUES(?1,?2,?3,?4,?5);", "tttni", as, name ? name : as, what, here(x, K_USER, id_(x, "by")), num(x, "created_ms"));
                id = last(x);
                if (rc == 0) rc = became(x, K_GROUP, src, id);
                x->n->groups++;
                if (handle && strcmp(handle, as)) attend(x, "The group @%s is @%s here: that handle was taken", handle, as);
                else say(x, "group    @%s", as);
            }
            free(handle); free(name); free(what);
            if (rc) return -1;
        }
        if (id > 0) EACH(x, 0, "members", t) {
            const int64_t u = here(x, K_USER, id_at(x, t));
            if (u && run(x, "INSERT OR IGNORE INTO user_group_members(group_id, user_id, added_at_ms) VALUES(?1,?2,?3);", "iii", id, u, num(x, "created_ms")) != 0) return -1;
        }
    }
    return 0;
}

/* ==== Conversations =================================================================== */

static chan *chan_of(im *x, uint64_t src) {
    const int64_t i = map_get(&x->ci, src);
    return i ? &x->c[i - 1] : NULL;
}

static int by_num(const void *a, const void *b) { const int64_t p = *(const int64_t *)a, q = *(const int64_t *)b; return p < q ? -1 : p > q; }
/* A DM's key here: who is in it, each once and in order (dbwriter.dms.c). "" for nobody. */
static char *dm_key(im *x) {
    int64_t who[64];
    int n = 0, k = 0;
    EACH(x, 0, "members", t) { const int64_t u = here(x, K_USER, id_at(x, t)); if (u && n < 64) who[n++] = u; }
    qsort(who, (size_t)n, sizeof who[0], by_num);
    char *key = calloc(1, (size_t)n * 21 + 1);
    for (int i = 0, at = 0; key && i < n; i++) if (!i || who[i] != who[i - 1]) at += sprintf(key + at, "%s%lld", k++ ? "," : "", (long long)who[i]);
    return key;
}

/* A name no channel here has, made of `want`. */
static void free_name(im *x, const char *like, char *as, size_t cap) {
    char want[OCW_MAX_CHANNEL_NAME + 1];
    snprintf(want, sizeof want, "%s", like);
    for (int i = 1; i == 1 || one(x, "SELECT 1 FROM channels WHERE kind='channel' AND lower(name)=lower(?1);", "t", as); i++) with_end(want, "-imported", i, OCW_MAX_CHANNEL_NAME, as, cap);
}

static int take_channel(im *x) {
    const uint64_t src = id_(x, "id"), call = id_(x, "call");
    if (!src) return fail(x, "a record in channels.jsonl has no id");
    char *kind = str(x, "kind"), *name = str(x, "name"), *topic = str(x, "topic"), *what = str(x, "description"), *see = str(x, "visibility"), *posting = str(x, "posting"), *key = NULL;
    const int dm = kind && strcmp(kind, "channel") != 0;
    int64_t id = map_get(&x->map[K_CHANNEL], src);
    char as[OCW_MAX_CHANNEL_NAME + 1] = "";
    int rc = 0, used = 0, fresh = 0;
    if (id) x->n->already++;
    else {
        const int64_t made = num(x, "created_ms");
        if (!dm) {
            snprintf(as, sizeof as, "%s", name && name[0] ? name : "channel");
            const int64_t there = one(x, "SELECT id FROM channels WHERE kind='channel' AND lower(name)=lower(?1);", "t", as);
            /* One of that name with nothing in it, as a new workspace's #general is: used. */
            if (there && !one(x, "SELECT 1 FROM messages WHERE channel_id=?1 LIMIT 1;", "i", there)) {
                id = there; used = 1;
                rc = run(x, "UPDATE channels SET topic=COALESCE(?2,topic), description=COALESCE(?3,description), is_public=?4, created_at_ms=?5 WHERE id=?1;", "ittii", id, topic, what, (int64_t)(see && !strcmp(see, "public")), made);
            } else if (there) free_name(x, as, as, sizeof as);
        } else if (call) {
            if (!here(x, K_CALL, call)) rc = fail(x, "channel %llu is the chat of a call that is not there", (unsigned long long)src);
        } else {
            key = dm_key(x);
            if (!key) rc = fail(x, "out of memory");
            const int64_t there = key && key[0] ? one(x, "SELECT id FROM channels WHERE kind='dm' AND dm_key=?1;", "t", key) : 0;
            if (there && !one(x, "SELECT 1 FROM messages WHERE channel_id=?1 LIMIT 1;", "i", there)) { id = there; used = 1; }
            else if (there) {
                /* They have talked here since: their old messages, under newer ids, would stand
                 * after the new ones. So the old conversation is a private channel of theirs. */
                free(key); key = NULL;
                free_name(x, "dm", as, sizeof as);
                attend(x, "A direct conversation between people who have one here already is the private channel #%s", as);
            } else if (key && !key[0]) { free(key); key = NULL; }
        }
        if (rc == 0 && !id) {
            const int as_channel = !dm || as[0];
            rc = run(x, "INSERT INTO channels(kind, name, is_public, created_at_ms, dm_key, topic, description, archived_at_ms, call_id, post_policy, created_by) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11);", "ttiitttnnin",
                     as_channel ? "channel" : "dm", as_channel ? as : NULL, (int64_t)(!dm && see && !strcmp(see, "public")), made, key, topic, what, num(x, "archived_ms"), here(x, K_CALL, call),
                     (int64_t)(posting && !strcmp(posting, "managers") ? OCW_POST_MANAGERS : OCW_POST_EVERYONE), (int64_t)0);
            id = last(x);
            fresh = 1;
        }
        if (rc == 0) rc = became(x, K_CHANNEL, src, id);
        if (dm) x->n->dms++; else x->n->channels++;
        if (rc == 0 && !dm && name && strcmp(name, as)) { x->n->renamed++; attend(x, "#%s is #%s here: that name was taken", name, as); }
        else if (rc == 0 && !dm) say(x, "channel  #%s %s", as, used ? "was here with nothing in it, and is used" : "made");
    }
    /* Who is in it: for themselves, or through a group it has. Everyone has read all of it. */
    int in = 0;
    if (rc == 0 && id > 0) {
        const int said = oct_json_get(&x->d, 0, "direct") >= 0;
        const int64_t made = num(x, "created_ms");
        EACH(x, 0, "members", t) {
            const int64_t u = here(x, K_USER, id_at(x, t));
            in += u != 0;
            if (rc == 0 && u) rc = run(x, "INSERT OR IGNORE INTO channel_members(channel_id, user_id, joined_at_ms, direct, last_visit_ms) VALUES(?1,?2,?3,?4,?5);", "iiiii", id, u, made, (int64_t)!said, (int64_t)x->o->now_ms);
        }
        EACH(x, 0, "direct", t) { const int64_t u = here(x, K_USER, id_at(x, t)); if (rc == 0 && u) rc = run(x, "UPDATE channel_members SET direct=1 WHERE channel_id=?1 AND user_id=?2;", "ii", id, u); }
        EACH(x, 0, "managers", t) { const int64_t u = here(x, K_USER, id_at(x, t)); if (rc == 0 && u) rc = run(x, "INSERT OR IGNORE INTO channel_managers(channel_id, user_id, granted_by, granted_at_ms) VALUES(?1,?2,NULL,?3);", "iii", id, u, made); }
        EACH(x, 0, "groups", t) { const int64_t g = here(x, K_GROUP, id_at(x, t)); if (rc == 0 && g) rc = run(x, "INSERT OR IGNORE INTO channel_groups(channel_id, group_id, added_by, added_at_ms) VALUES(?1,?2,NULL,?3);", "iii", id, g, made); }
        if (!dm || as[0]) x->any_channel = x->any_channel ? x->any_channel : id;
    }
    if (rc == 0) {
        if (x->nc == x->capc) {
            size_t cap = x->capc ? x->capc * 2 : 128;
            chan *g = realloc(x->c, cap * sizeof *g);
            if (g) { x->c = g; x->capc = cap; } else rc = fail(x, "out of memory");
        }
        if (rc == 0) {
            chan *c = &x->c[x->nc++];
            if (map_put(&x->ci, src, (int64_t)x->nc) != 0) rc = fail(x, "out of memory");
            memset(c, 0, sizeof *c);
            c->src = src; c->here = id; c->fresh = fresh || used;
            if (!dm || as[0]) snprintf(c->name, sizeof c->name, "#%s", as[0] ? as : name ? name : "?");
            else snprintf(c->name, sizeof c->name, call ? "a call's chat, %d people" : "a direct conversation, %d people", in);
        }
    }
    free(kind); free(name); free(topic); free(what); free(see); free(posting); free(key);
    return rc;
}
static int take_channels(im *x) {
    for (int r; (r = next(x, CHANNELS)) != 0; ) if (r < 0 || take_channel(x) != 0) return -1;
    if (!x->any_channel) x->any_channel = one(x, "SELECT id FROM channels WHERE kind='channel' ORDER BY id LIMIT 1;", "");
    return 0;
}

/* ==== What was said =================================================================== */

typedef struct { char *p; size_t n, cap; int bad; } text;
static void put(text *t, const char *s, size_t n) {
    if (t->n + n + 1 > t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 256;
        while (cap < t->n + n + 1) cap *= 2;
        char *g = realloc(t->p, cap);
        if (!g) { t->bad = 1; return; }
        t->p = g; t->cap = cap;
    }
    memcpy(t->p + t->n, s, n);
    t->p[t->n += n] = '\0';
}
static uint64_t digits(const char **p) {
    uint64_t v = 0;
    const char *s = *p;
    if (*s < '1' || *s > '9') return 0;
    for (; *s >= '0' && *s <= '9'; s++) { if (v > INT64_MAX / 10 - 1) return 0; v = v * 10 + (uint64_t)(*s - '0'); }
    *p = s;
    return v;
}

/* `s` with what it names by id put right: a person, <@U42>, and a line of this workspace,
 * openchime://<where>/c/<channel>/m/<message>. The export does not say what it was called, so
 * a link is this workspace's when both its ids are the export's and belong together: it then
 * names this workspace however it is reached. *later when it names a message not here yet. */
static char *put_right(im *x, const char *s, int *later) {
    text t = { 0 };
    while (*s) {
        const char *at = strstr(s, "<@U"), *ln = strstr(s, "openchime://"), *p;
        if (!at && !ln) break;
        char b[80];
        if (at && (!ln || at < ln)) {
            p = at + 3;
            const int64_t u = here(x, K_USER, digits(&p));
            put(&t, s, (size_t)(at - s));
            if (u && (*p == '>' || *p == '|')) put(&t, b, (size_t)snprintf(b, sizeof b, "<@U%lld", (long long)u));
            else put(&t, at, (size_t)(p - at));
            s = p;
            continue;
        }
        p = ln + 12;
        put(&t, s, (size_t)(ln - s));
        const size_t where = strcspn(p, "/ \t\r\n<>()[]");
        const char *q = p + where;
        uint64_t c = strncmp(q, "/c/", 3) == 0 ? (q += 3, digits(&q)) : 0, m = c && strncmp(q, "/m/", 3) == 0 ? (q += 3, digits(&q)) : 0;
        const chan *ch = m ? chan_of(x, c) : NULL;
        const int64_t mid = ch && ch->here > 0 ? here(x, K_MESSAGE, m) : 0;
        if (mid && one(x, "SELECT channel_id FROM messages WHERE id=?1;", "i", mid) == ch->here) {
            put(&t, b, (size_t)snprintf(b, sizeof b, "openchime:///c/%lld/m/%lld", (long long)ch->here, (long long)mid));
            s = q;
        } else {
            if (later && ch && ch->here > 0 && !map_get(&x->map[K_MESSAGE], m)) *later = 1;
            put(&t, ln, 12);
            s = ln + 12;
        }
    }
    put(&t, s, strlen(s));
    if (t.bad) { free(t.p); return NULL; }
    return t.p;
}

/* Custom emoji whose name meant another image here are called something else. */
static char *emoji_right(im *x, char *s) {
    for (size_t i = 0; s && i < x->n_em; i++) {
        char was[OCW_EMOJI_NAME_MAX + 3], now[OCW_EMOJI_NAME_MAX + 3];
        const size_t k = (size_t)snprintf(was, sizeof was, ":%s:", x->em[i].was), j = (size_t)snprintf(now, sizeof now, ":%s:", x->em[i].now);
        if (!strstr(s, was)) continue;
        text t = { 0 };
        const char *p = s;
        for (const char *q; (q = strstr(p, was)) != NULL; p = q + k) { put(&t, p, (size_t)(q - p)); put(&t, now, j); }
        put(&t, p, strlen(p));
        free(s);
        s = t.bad ? (free(t.p), (char *)NULL) : t.p;
    }
    return s;
}

/* Where each attachment's record is, to be read when what it is on is taken in. */
static int find_files(im *x) {
    for (;;) {
        const off_t off = ftello(x->f[ATTACHMENTS]);
        const int r = next(x, ATTACHMENTS);
        if (r <= 0) return r;
        if (map_put(&x->at, id_(x, "id"), (int64_t)off + 1) != 0) return fail(x, "out of memory");
    }
}

/* Attachment `src`, in `channel`, on `message` (0 for a picture): its id here. 0 when the export
 * has no record of it, or -1 on a failure. */
static int64_t take_file(im *x, uint64_t src, int64_t channel, int64_t message, int64_t by, int64_t at_ms, char *called, size_t cap, int *gone) {
    *gone = 0;
    const int64_t have = map_get(&x->map[K_FILE], src), off = map_get(&x->at, src);
    if (have) return have > 0 ? have : 0;
    if (!off) return 0;
    /* Its record, read aside: the message's own is in x->d. */
    oct_json was = x->d;
    char *line = x->line;
    size_t line_cap = x->line_cap;
    memset(&x->d, 0, sizeof x->d);
    x->line = NULL; x->line_cap = 0;
    int64_t id = -1;
    if (fseeko(x->f[ATTACHMENTS], (off_t)(off - 1), SEEK_SET) == 0 && next(x, ATTACHMENTS) == 1) {
        char *name = str(x, "filename"), *mime = str(x, "mime"), *alt = str(x, "alt"), *sha = str(x, "sha256");
        uint8_t h[32];
        int known = sha && strlen(sha) == 64;
        for (int i = 0; known && i < 32; i++) { unsigned v; known = sscanf(sha + 2 * i, "%2x", &v) == 1; h[i] = (uint8_t)v; }
        const int64_t s = map_get(&x->blob, src);
        *gone = !s;
        snprintf(called, cap, "%s", name ? name : "?");
        if (run(x, "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, filename, mime, size, sha256, created_at_ms, reclaimed_at_ms, width, height, alt_text) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13);", "initttibiinnt",
                channel, message, by, s ? x->s[s - 1].key : "", name ? name : "file", mime ? mime : "application/octet-stream", num(x, "size"), known ? (const void *)h : NULL, (size_t)32, at_ms,
                (int64_t)(s ? 0 : x->o->now_ms), num(x, "width"), num(x, "height"), alt ? alt : "") == 0) {
            id = last(x);
            if (s) x->n->files++; else x->n->files_gone++;
            if (became(x, K_FILE, src, id) != 0) id = -1;
        }
        free(name); free(mime); free(alt); free(sha);
    }
    oct_json_free(&x->d);
    free(x->line);
    x->d = was; x->line = line; x->line_cap = line_cap;
    return id;
}

static int take_poll(im *x, int p, int64_t id, int64_t channel, int64_t at_ms, const chan *c) {
    const int secret = yes_in(x, p, "anonymous");
    int64_t close = num_in(x, p, "close_ms");
    int idx = 0;
    /* Nobody can say who voted in it, so nobody may vote again: it is closed as it stood. */
    if (secret && (!close || close > (int64_t)x->o->now_ms)) { close = (int64_t)x->o->now_ms; attend(x, "An anonymous poll in %s was still open: it is closed, with the votes it had", c->name); }
    int rc = run(x, "INSERT INTO polls(message_id, channel_id, multi, anonymous, close_at_ms, created_at_ms) VALUES(?1,?2,?3,?4,?5,?6);", "iiiini", id, channel, (int64_t)yes_in(x, p, "multiple"), (int64_t)secret, close, at_ms);
    EACH(x, p, "options", t) {
        char *l = str_at(x, t);
        if (rc == 0 && idx < OCW_POLL_MAX_OPTIONS) rc = run(x, "INSERT INTO poll_options(message_id, idx, label) VALUES(?1,?2,?3);", "iit", id, (int64_t)idx, l ? l : "");
        free(l);
        idx++;
    }
    if (secret) {
        idx = 0;
        EACH(x, p, "counts", t) { uint64_t v = 0; if (rc == 0 && oct_json_u64(&x->d, t, &v) == 0 && v) rc = run(x, "UPDATE poll_options SET carried=?3 WHERE message_id=?1 AND idx=?2;", "iii", id, (int64_t)idx, (int64_t)(v > UINT32_MAX ? UINT32_MAX : v)); idx++; }
    } else EACH(x, p, "votes", t) {
        const int64_t u = here(x, K_USER, id_in(x, t, "user"));
        if (rc == 0 && u) rc = run(x, "INSERT OR IGNORE INTO poll_votes(message_id, user_id, idx, voted_at_ms) VALUES(?1,?2,?3,?4);", "iiii", id, u, num_in(x, t, "option"), num_in(x, t, "at_ms"));
    }
    x->n->polls++;
    return rc;
}

static int take_message(im *x, uint64_t at) {
    const uint64_t src = id_(x, "id"), csrc = id_(x, "channel"), root = id_(x, "thread_root");
    chan *c = chan_of(x, csrc);
    if (!src || !c) return fail(x, "message %llu is in no channel of the export", (unsigned long long)src);
    if (map_get(&x->map[K_MESSAGE], src) || c->here <= 0) { x->n->already++; c->had++; return 0; }
    const int64_t by = here(x, K_USER, id_(x, "author")), at_ms = num(x, "created_ms"), call = here(x, K_CALL, id_(x, "call")), parent = root ? here(x, K_MESSAGE, root) : 0;
    if (!by) return fail(x, "message %llu has an author the export does not", (unsigned long long)src);
    char *body = str(x, "body"), *kind = str(x, "kind"), *as = str(x, "posted_as"), *via = str(x, "via"), *icon = str(x, "posted_icon");
    int rc = 0, later = 0;
    /* An icon is an emoji's `:name:` or an https address, as a post takes one. */
    if (icon && (strlen(icon) > OCW_AUTHOR_ICON_MAX || (icon[0] != ':' && strncmp(icon, "https://", 8) != 0))) { free(icon); icon = NULL; }
    if (body) {
        char *r = emoji_right(x, put_right(x, body, &later));
        free(body);
        if (!(body = r)) rc = fail(x, "out of memory");
    }
    if (root && !parent) attend(x, "Message %llu in %s was a reply to one that was removed here: it stands by itself", (unsigned long long)src, c->name);
    if (rc == 0) rc = run(x, "INSERT INTO messages(channel_id, author_id, body, created_at_ms, edited_at_ms, deleted_at_ms, deleted_by, parent_id, author_name, kind, also_channel, call_id, via, author_icon) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14);", "iibinnnntiintt",
                          c->here, by, (const void *)body, body ? strlen(body) : (size_t)0, at_ms, num(x, "edited_ms"), (int64_t)(body ? 0 : at_ms), (int64_t)(body ? 0 : by), parent, as,
                          (int64_t)(kind && !strcmp(kind, "call")), (int64_t)yes_in(x, 0, "in_channel"), call, via ? via : "", icon);
    const int64_t id = last(x);
    if (rc == 0) rc = became(x, K_MESSAGE, src, id);
    if (rc == 0 && later) {
        if (x->n_late == x->cap_late) { size_t cap = x->cap_late ? x->cap_late * 2 : 64; uint64_t *g = realloc(x->late, cap * sizeof *g); if (g) { x->late = g; x->cap_late = cap; } else rc = fail(x, "out of memory"); }
        if (rc == 0) x->late[x->n_late++] = at;
    }
    EACH(x, 0, "attachments", t) {
        char called[200];
        int gone;
        const uint64_t a = id_at(x, t);
        if (rc) break;
        const int64_t f = take_file(x, a, c->here, id, by, at_ms, called, sizeof called, &gone);
        if (f < 0) rc = fail(x, "attachment %llu could not be taken in", (unsigned long long)a);
        else if (!f) attend(x, "Message %llu in %s names an attachment the export does not have", (unsigned long long)src, c->name);
        else { c->files++; if (gone) attend(x, "\"%s\" in %s was gone when the export was made: its message says a file was there", called, c->name); }
    }
    const int p = oct_json_get(&x->d, 0, "poll");
    if (rc == 0 && p >= 0 && x->d.t[p].type == JSMN_OBJECT) rc = take_poll(x, p, id, c->here, at_ms, c);
    const int w = oct_json_get(&x->d, 0, "forward");
    if (rc == 0 && w >= 0 && x->d.t[w].type == JSMN_OBJECT) {
        /* One of the export's own, earlier; or 0, which opens nothing, the excerpt standing. */
        const chan *fc = chan_of(x, id_in(x, w, "channel"));
        char *ex = str_in(x, w, "excerpt"), *file = str_in(x, w, "file");
        const int64_t fm = fc && fc->here > 0 ? here(x, K_MESSAGE, id_in(x, w, "message")) : 0;
        rc = run(x, "INSERT INTO forwards(message_id, src_channel, src_message, src_author, excerpt, n_attach, attach_name, src_action) VALUES(?1,?2,?3,?4,?5,?6,?7,?8);", "iiiititi", id, fm ? fc->here : (int64_t)0, fm,
                 here(x, K_USER, id_in(x, w, "author")), ex ? ex : "", num_in(x, w, "files"), file ? file : "", (int64_t)yes_in(x, w, "action"));
        if (!fm) attend(x, "Message %llu in %s forwards one the export does not have: what it quotes is here, its link is not", (unsigned long long)src, c->name);
        free(ex); free(file);
    }
    if (rc == 0 && body) ocd_dbwriter_index_message(x->db, (uint64_t)id, (uint64_t)c->here, body, strlen(body), (uint64_t)at_ms);
    if (rc == 0) { x->n->messages++; c->messages++; c->replies += root != 0; }
    if (rc == 0 && x->n->messages % 50000 == 0) tell(x, "%llu of %llu messages", (unsigned long long)x->n->messages, (unsigned long long)x->is.messages);
    free(body); free(kind); free(as); free(via); free(icon);
    return rc;
}

static int take_messages(im *x) {
    const int64_t before = one(x, "SELECT MAX(id) FROM messages;", "");
    for (;;) {
        const off_t off = ftello(x->f[MESSAGES]);
        const int r = next(x, MESSAGES);
        if (r < 0 || (r && take_message(x, (uint64_t)off) != 0)) return -1;
        if (!r) break;
    }
    /* The links that named a message further on, now that it is here. */
    for (size_t i = 0; i < x->n_late; i++) {
        if (fseeko(x->f[MESSAGES], (off_t)x->late[i], SEEK_SET) != 0 || next(x, MESSAGES) != 1) return fail(x, "reading messages.jsonl again failed");
        char *body = str(x, "body"), *r = body ? emoji_right(x, put_right(x, body, NULL)) : NULL;
        const int rc = r ? run(x, "UPDATE messages SET body=?2 WHERE id=?1;", "ib", here(x, K_MESSAGE, id_(x, "id")), (const void *)r, strlen(r)) : fail(x, "out of memory");
        free(body); free(r);
        if (rc) return -1;
    }
    for (size_t i = 0; i < x->nc; i++) {
        const chan *c = &x->c[i];
        if (c->messages || !c->had) say(x, "channel  %s: %llu messages, %llu of them replies, %llu attachments", c->name, (unsigned long long)c->messages, (unsigned long long)c->replies, (unsigned long long)c->files);
        /* Read, by everyone who was there: it is old news, and no mail is owed for it. */
        if (c->here > 0 && c->messages && run(x, "INSERT INTO delivery_cursors(user_id, channel_id, message_id, updated_at_ms) SELECT user_id, channel_id, (SELECT MAX(id) FROM messages WHERE channel_id=?1), ?2 FROM channel_members WHERE channel_id=?1 "
                                                 "ON CONFLICT(user_id, channel_id) DO UPDATE SET message_id=excluded.message_id, updated_at_ms=excluded.updated_at_ms;", "ii", c->here, (int64_t)x->o->now_ms) != 0) return -1;
    }
    /* A thread's replies are read apart from its channel, by whoever is in it or named in it. */
    if (run(x, "INSERT INTO thread_reads(user_id, root_id, last_read_reply_id, updated_ms) "
               "SELECT p.who, p.root, (SELECT MAX(id) FROM messages WHERE parent_id=p.root), ?2 FROM ("
               " SELECT author_id AS who, parent_id AS root FROM messages WHERE id>?1 AND parent_id IS NOT NULL"
               " UNION SELECT r.author_id, r.id FROM messages m JOIN messages r ON r.id=m.parent_id WHERE m.id>?1"
               " UNION SELECT mn.user_id, m.parent_id FROM mentions mn JOIN messages m ON m.id=mn.message_id WHERE m.id>?1 AND m.parent_id IS NOT NULL AND mn.user_id IS NOT NULL) p WHERE 1 "
               "ON CONFLICT(user_id, root_id) DO UPDATE SET last_read_reply_id=excluded.last_read_reply_id, updated_ms=excluded.updated_ms;", "ii", before, (int64_t)x->o->now_ms) != 0) return -1;
    return 0;
}

/* Emoji before what is said with them: a name here may be another's. */
static int take_emoji(im *x) {
    for (int r; (r = next(x, EMOJI)) != 0; ) {
        if (r < 0) return -1;
        char *name = str(x, "name"), as[OCW_EMOJI_NAME_MAX + 1], called[200];
        const uint64_t image = id_(x, "image");
        const int64_t known = map_get(&x->map[K_FILE], image);
        int rc = 0, gone = 0;
        if (!name || !image) { free(name); return fail(x, "a record in emoji.jsonl cannot be read"); }
        if (known) {                                   /* brought before: under which name, if it is not its own */
            sqlite3_stmt *st = prep(x, "SELECT name FROM custom_emoji WHERE attachment_id=?1;");
            as[0] = '\0';
            if (st) { sqlite3_bind_int64(st, 1, known); if (sqlite3_step(st) == SQLITE_ROW) snprintf(as, sizeof as, "%s", (const char *)sqlite3_column_text(st, 0)); sqlite3_reset(st); }
            x->n->already++;
        } else {
            static const char TAKEN[] = "SELECT 1 FROM custom_emoji WHERE name=?1 UNION ALL SELECT 1 FROM custom_emoji_aliases WHERE alias=?1 LIMIT 1;";
            snprintf(as, sizeof as, "%s", name);
            for (int i = 1; one(x, TAKEN, "t", as); i++) with_end(name, "-imported", i, OCW_EMOJI_NAME_MAX, as, sizeof as);
            const int64_t by = here(x, K_USER, id_(x, "by")), at_ms = num(x, "created_ms");
            const int64_t f = by && x->any_channel && map_get(&x->blob, image) ? take_file(x, image, x->any_channel, 0, by, at_ms, called, sizeof called, &gone) : 0;
            if (f < 0) rc = -1;
            else if (!f) { attend(x, "The emoji :%s: was left out: the export does not have its image", name); as[0] = '\0'; }
            else {
                rc = run(x, "INSERT INTO custom_emoji(name, attachment_id, created_by, created_at_ms) VALUES(?1,?2,?3,?4);", "tiii", as, f, by, at_ms);
                EACH(x, 0, "aliases", t) { char *a = str_at(x, t); if (rc == 0 && a && !one(x, TAKEN, "t", a)) rc = run(x, "INSERT INTO custom_emoji_aliases(alias, name) VALUES(?1,?2);", "tt", a, as); free(a); }
                x->n->emoji++;
                if (strcmp(as, name)) attend(x, "The emoji :%s: is :%s: here: that name was taken", name, as); else say(x, "emoji    :%s:", name);
            }
        }
        if (rc == 0 && as[0] && strcmp(as, name)) {
            if (x->n_em == x->cap_em) { size_t cap = x->cap_em ? x->cap_em * 2 : 16; void *g = realloc(x->em, cap * sizeof *x->em); if (g) { x->em = g; x->cap_em = cap; } else rc = fail(x, "out of memory"); }
            if (rc == 0) { snprintf(x->em[x->n_em].was, sizeof x->em[0].was, "%s", name); snprintf(x->em[x->n_em++].now, sizeof x->em[0].now, "%s", as); }
        }
        free(name);
        if (rc) return -1;
    }
    return 0;
}

/* Pictures, once there is a channel to hang them on. One's own is never replaced. */
static int take_pictures(im *x) {
    rewind(x->f[USERS]);
    for (int r; (r = next(x, USERS)) != 0; ) {
        if (r < 0) return -1;
        const uint64_t pic = id_(x, "picture");
        const int64_t u = here(x, K_USER, id_(x, "id"));
        char called[200];
        int gone;
        if (!pic || !u || !x->any_channel || !map_get(&x->blob, pic) || one(x, "SELECT avatar_attachment_id FROM users WHERE id=?1;", "i", u)) continue;
        const int64_t f = take_file(x, pic, x->any_channel, 0, u, num(x, "created_ms"), called, sizeof called, &gone);
        if (f < 0 || (f && run(x, "UPDATE users SET avatar_attachment_id=?2 WHERE id=?1;", "ii", u, f) != 0)) return -1;
    }
    return 0;
}

static int take_reactions(im *x) {
    for (int r; (r = next(x, REACTIONS)) != 0; ) {
        if (r < 0) return -1;
        const int64_t m = here(x, K_MESSAGE, id_(x, "message")), u = here(x, K_USER, id_(x, "user"));
        char *e = str(x, "emoji");
        int rc = 0;
        for (size_t i = 0; e && i < x->n_em; i++) if (strcmp(e, x->em[i].was) == 0) { free(e); e = strdup(x->em[i].now); break; }
        if (m && u && e) { rc = run(x, "INSERT OR IGNORE INTO reactions(message_id, user_id, emoji, created_at_ms) SELECT ?1, ?2, ?3, created_at_ms FROM messages WHERE id=?1;", "iit", m, u, e); x->n->reactions += sqlite3_changes(x->db) > 0; }
        free(e);
        if (rc) return -1;
    }
    return 0;
}
static int take_pins(im *x) {
    for (int r; (r = next(x, PINS)) != 0; ) {
        if (r < 0) return -1;
        const int64_t m = here(x, K_MESSAGE, id_(x, "message"));
        if (!m) continue;
        if (run(x, "INSERT OR IGNORE INTO pins(message_id, channel_id, pinned_by, created_at_ms) SELECT ?1, channel_id, ?2, ?3 FROM messages WHERE id=?1;", "ini", m, here(x, K_USER, id_(x, "by")), num(x, "at_ms")) != 0) return -1;
        x->n->pins += sqlite3_changes(x->db) > 0;
    }
    return 0;
}
static int take_bookmarks(im *x) {
    for (int r; (r = next(x, BOOKMARKS)) != 0; ) {
        if (r < 0) return -1;
        const chan *c = chan_of(x, id_(x, "channel"));
        const int64_t by = here(x, K_USER, id_(x, "by"));
        if (!c || !c->fresh || !by) continue;                 /* one brought before has what people have made of it since */
        char *title = str(x, "title"), *to = str(x, "address"), *right = to ? put_right(x, to, NULL) : NULL;
        const int rc = !title || !right ? 0 : run(x, "INSERT INTO channel_bookmarks(channel_id, title, address, position, created_by, created_at_ms, as_tab) VALUES(?1,?2,?3,(SELECT COALESCE(MAX(position)+1,0) FROM channel_bookmarks WHERE channel_id=?1),?4,?5,?6);", "ittiii",
                                                  c->here, title, right, by, num(x, "created_ms"), (int64_t)yes_in(x, 0, "tab"));
        x->n->bookmarks += title && right;
        free(title); free(to); free(right);
        if (rc) return -1;
    }
    return 0;
}

/* ==== Calls =========================================================================== */

/* The calls themselves, before the chats and the messages that name them. */
static int take_calls(im *x) {
    for (int r; (r = next(x, CALLS)) != 0; ) {
        if (r < 0) return -1;
        const uint64_t src = id_(x, "id");
        const int64_t by = here(x, K_USER, id_(x, "starter"));
        if (!src || !by) return fail(x, "a record in calls.jsonl cannot be read");
        if (map_get(&x->map[K_CALL], src)) { x->n->already++; continue; }
        char *subject = str(x, "subject"), *why = str(x, "end_reason");
        const int64_t began = num(x, "started_ms"), ended = num(x, "ended_ms");
        /* One that was going on when the export was made ended with the server it was on. */
        int rc = run(x, "INSERT INTO calls(subject, starter, started_at_ms, ended_at_ms, end_reason) VALUES(?1,?2,?3,?4,?5);", "tiiit", subject ? subject : "", by, began, ended ? ended : began,
                     why && (!strcmp(why, "left") || !strcmp(why, "ended")) ? why : "stopped");
        free(subject); free(why);
        if (rc || became(x, K_CALL, src, last(x)) != 0) return -1;
        x->n->calls++;
    }
    return 0;
}
/* And all that was in them, once everything they name is here. */
static int take_call_records(im *x) {
    rewind(x->f[CALLS]);
    for (int r; (r = next(x, CALLS)) != 0; ) {
        if (r < 0) return -1;
        const int64_t id = here(x, K_CALL, id_(x, "id")), began = num(x, "started_ms");
        if (!id || one(x, "SELECT 1 FROM call_participants WHERE call_id=?1 UNION ALL SELECT 1 FROM call_events WHERE call_id=?1 UNION ALL SELECT 1 FROM call_invitees WHERE call_id=?1 LIMIT 1;", "i", id)) continue;
        const chan *from = chan_of(x, id_(x, "from_channel"));
        int rc = from && from->here > 0 ? run(x, "UPDATE calls SET from_channel=?2 WHERE id=?1;", "ii", id, from->here) : 0;
        EACH(x, 0, "invitees", t) {
            const int64_t u = here(x, K_USER, id_in(x, t, "user")), by = here(x, K_USER, id_in(x, t, "by"));
            if (rc == 0 && u && by) rc = run(x, "INSERT OR IGNORE INTO call_invitees(call_id, user_id, invited_by, invited_at_ms, declined_at_ms) VALUES(?1,?2,?3,?4,?5);", "iiiin", id, u, by, num_in(x, t, "at_ms"), num_in(x, t, "declined_ms"));
        }
        EACH(x, 0, "stays", t) {
            const int64_t u = here(x, K_USER, id_in(x, t, "user")), in = num_in(x, t, "joined_ms"), out = num_in(x, t, "left_ms");
            if (rc == 0 && u) rc = run(x, "INSERT INTO call_participants(call_id, user_id, joined_at_ms, left_at_ms) VALUES(?1,?2,?3,?4);", "iiii", id, u, in, out ? out : in);
        }
        EACH(x, 0, "events", t) {
            const int64_t u = here(x, K_USER, id_in(x, t, "user"));
            char *kind = str_in(x, t, "kind"), *what = str_in(x, t, "detail");
            if (rc == 0 && u && kind && one(x, "SELECT ?1 IN ('camera_on','camera_off','share_on','share_off','record_on','record_off','subject');", "t", kind))
                rc = run(x, "INSERT INTO call_events(call_id, at_ms, user_id, kind, detail) VALUES(?1,?2,?3,?4,?5);", "iiitt", id, num_in(x, t, "at_ms"), u, kind, what);
            free(kind); free(what);
        }
        EACH(x, 0, "recordings", t) {
            const int64_t u = here(x, K_USER, id_in(x, t, "by")), f = here(x, K_FILE, id_in(x, t, "attachment")), start = num_in(x, t, "started_ms"), stop = num_in(x, t, "stopped_ms");
            if (rc == 0 && u) rc = run(x, "INSERT INTO call_recordings(call_id, started_by, started_at_ms, stopped_at_ms, state, attachment_id, duration_ms) VALUES(?1,?2,?3,?4,?5,?6,?7);", "iiiitnn", id, u, start, stop ? stop : start, f ? "ready" : "failed", f, num_in(x, t, "duration_ms"));
        }
        const int tr = oct_json_get(&x->d, 0, "transcript");
        if (rc == 0 && tr >= 0 && x->d.t[tr].type == JSMN_OBJECT) {
            char *lang = str_in(x, tr, "language");
            rc = run(x, "INSERT INTO call_transcripts(call_id, created_at_ms, language) VALUES(?1,?2,?3);", "iit", id, began, lang);
            const int64_t tid = last(x);
            free(lang);
            EACH(x, tr, "lines", t) {
                char *said = str_in(x, t, "text");
                if (rc == 0 && said) rc = run(x, "INSERT INTO call_transcript_lines(transcript_id, speaker, start_ms, end_ms, text) VALUES(?1,?2,?3,?4,?5);", "iniit", tid, here(x, K_USER, id_in(x, t, "speaker")), num_in(x, t, "start_ms"), num_in(x, t, "end_ms"), said);
                free(said);
            }
        }
        if (rc) return -1;
    }
    return 0;
}

/* The accounts made are deactivated once all else is in: until then they are people, as a
 * mention of one has to find them. Nobody else sees this before it is done. */
static int shut(im *x) {
    for (size_t i = 0; i < x->came.cap; i++)
        if (x->came.k[i] && x->came.v[i] == 2 && run(x, "UPDATE users SET disabled=1 WHERE id=?1;", "i", here(x, K_USER, x->came.k[i])) != 0) return -1;
    return 0;
}

/* ==== All of it ======================================================================= */

static int take_all(im *x) {
    static const struct { const char *what; int (*take)(im *); } STEP[] = {
        { "people", take_fields }, { NULL, take_users }, { "groups", take_groups }, { "calls", take_calls }, { "channels", take_channels }, { NULL, find_files }, { "emoji", take_emoji },
        { "messages", take_messages }, { "reactions and pins", take_reactions }, { NULL, take_pins }, { "pictures and bookmarks", take_pictures }, { NULL, take_bookmarks }, { "call records", take_call_records }, { NULL, shut },
    };
    if (remember(x) != 0) return -1;
    for (size_t i = 0; i < sizeof STEP / sizeof STEP[0]; i++) {
        if (STEP[i].what) tell(x, "%s", STEP[i].what);
        if (STEP[i].take(x) != 0) return -1;
    }
    return 0;
}

static void report(im *x, int rc) {
    FILE *f = x->o->log;
    const ocd_wsimport_counts *n = x->n;
    if (!f) return;
#define U(v) ((unsigned long long)(v))
    fprintf(f, "\n================================ REPORT ================================\n\n");
    if (rc != 0) {
        fprintf(f, "Result        FAILED, and nothing was changed\nWhy           %s\n\nIt had got this far, all of it undone:\n\n", x->err);
    } else if (n->attention) fprintf(f, "Result        finished; %llu thing%s to look at, below\n", U(n->attention), n->attention == 1 ? "" : "s");
    else fprintf(f, "Result        finished\n");
    fprintf(f, "Workspace     %s\nSigned by     %s\n", x->is.workspace[0] ? x->is.workspace : "(no name)", x->is.fingerprint[0] ? x->is.fingerprint : "?");
    fprintf(f, "People        %llu matched by email, %llu made, deactivated\n", U(n->matched), U(n->made));
    fprintf(f, "Channels      %llu, %llu of them renamed\nDirect        %llu conversations\n", U(n->channels), U(n->renamed), U(n->dms));
    fprintf(f, "Messages      %llu of %llu\nAttachments   %llu, and %llu that were gone already\n", U(n->messages), U(x->is.messages), U(n->files), U(n->files_gone));
    fprintf(f, "Reactions     %llu\nPins          %llu\nPolls         %llu\nBookmarks     %llu\nGroups        %llu\nEmoji         %llu\nFields        %llu\nCalls         %llu\n", U(n->reactions), U(n->pins), U(n->polls), U(n->bookmarks), U(n->groups), U(n->emoji), U(n->fields), U(n->calls));
    if (n->already) fprintf(f, "Here already  %llu records an earlier import brought, left as they are\n", U(n->already));
    if (x->attn) fprintf(f, "\nNeeds attention\n%s", x->attn);
    if (x->made && rc == 0) fprintf(f, "\nMade, deactivated: invite those who should have access\n%s", x->made);
#undef U
    fflush(f);
}

int ocd_wsimport_read(sqlite3 *db, ocd_blobstore *bs, const char *path, const ocd_wsimport_opts *o,
                      ocd_wsimport_counts *n, char *err, size_t errcap) {
    im *x = calloc(1, sizeof *x);
    char why[300];
    memset(n, 0, sizeof *n);
    err[0] = '\0';
    if (!x) { snprintf(err, errcap, "out of memory"); return -1; }
    x->db = db; x->bs = bs; x->o = o; x->n = n; x->err = err; x->errcap = errcap; x->beside = path;
    int rc = 0, fd = open(path, O_RDONLY | O_CLOEXEC), began = 0;
    tell(x, "checking %s", path);
    if (fd < 0) rc = fail(x, "%s: %s", path, strerror(errno));
    else if (ocd_wsexport_check(path, o->fingerprint, &x->is, why, sizeof why) != 0) rc = fail(x, "%s", why);
    else tell(x, "whole, and unchanged since %s signed it", x->is.fingerprint);
    if (rc == 0 && sqlite3_exec(db, "PRAGMA foreign_keys=ON; BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) rc = fail(x, "the database: %s", sqlite3_errmsg(db));
    else began = rc == 0;
    if (rc == 0) { tell(x, "files"); if (remember(x) != 0 || lay_out(x, fd) != 0) rc = -1; }
    if (rc == 0) rc = take_all(x);
    for (int i = 0; i < x->n_st; i++) sqlite3_finalize(x->st[i].st);
    if (rc == 0 && sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) rc = fail(x, "the database: %s", sqlite3_errmsg(db));
    if (rc != 0) {
        if (!err[0]) fail(x, "it stopped without saying why");
        if (began) sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        for (size_t i = 0; i < x->ns; i++) ocd_blob_delete(bs, x->s[i].key);
        tell(x, "failed: %s", err);
    } else tell(x, "finished");
    report(x, rc);
    if (fd >= 0) close(fd);
    oct_json_free(&x->d);
    for (int i = 0; i < N_FILES; i++) if (x->f[i]) fclose(x->f[i]);
    for (int i = 0; i < N_KINDS; i++) map_free(&x->map[i]);
    map_free(&x->came); map_free(&x->ci); map_free(&x->blob); map_free(&x->at);
    free(x->s); free(x->c); free(x->late); free(x->em); free(x->attn); free(x->made); free(x->line);
    free(x);
    return rc;
}

/* ==== The command ===================================================================== */

int ocd_wsimport_cli(const char *path, const char *fingerprint) {
    char err[512];
    if (ocd_config_load(err, sizeof err) != 0) { fprintf(stderr, "openchimed: config error: %s\n", err); return 1; }
    const ocd_config *cfg = ocd_config_get();
    if (!fingerprint) {
        /* This workspace's own needs nobody's word; any other does. */
        const int own = ocd_wsexport_check_cli(path, NULL);
        if (own == 1) return 1;
        if (own != 0) {
            fprintf(stderr, "openchimed: import: say whose export it is, with the fingerprint the server that made it printed:\n    openchimed --import %s FINGERPRINT\n", path);
            return 3;
        }
    }
    if (access(cfg->db_path, F_OK) != 0) { fprintf(stderr, "openchimed: %s: no workspace here yet: start the daemon once, which makes it, and stop it\n", cfg->db_path); return 1; }
    sqlite3 *db = NULL;
    /* All to itself: a daemon that is running has the database open, and is found out here. */
    if (sqlite3_open_v2(cfg->db_path, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK ||
        sqlite3_exec(db, "PRAGMA locking_mode=EXCLUSIVE; BEGIN EXCLUSIVE; COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        fprintf(stderr, "openchimed: %s: %s\n", cfg->db_path, db && sqlite3_errcode(db) == SQLITE_BUSY ? "the daemon is running: stop it, import, and start it again" : db ? sqlite3_errmsg(db) : "out of memory");
        sqlite3_close(db);
        return 1;
    }
    ocd_migrate_functions(db);
    const int have = ocd_schema_version(db), newest = ocd_migrations[ocd_migrations_count - 1].version;
    if (have != newest) {
        fprintf(stderr, "openchimed: %s is at schema %d and this daemon's is %d: start it once, and stop it, before importing\n", cfg->db_path, have, newest);
        sqlite3_close(db);
        return 1;
    }
    char log[4200], when[32];
    const uint64_t now = ocs_clock_wall_ms();
    time_t t = (time_t)(now / 1000);
    struct tm tm;
    strftime(when, sizeof when, "%Y%m%d-%H%M%S", gmtime_r(&t, &tm));
    snprintf(log, sizeof log, "%s.import-%s.log", path, when);
    const int fd = open(log, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    ocd_blobstore *bs = f ? (cfg->s3.endpoint ? ocd_blobstore_open_stepped(cfg->blob_dir, &cfg->s3) : ocd_blobstore_open(cfg->blob_dir, NULL)) : NULL;
    int rc = -1;
    if (!f) fprintf(stderr, "openchimed: import: %s: %s: the log is written beside the export\n", log, strerror(errno));
    else if (!bs) fprintf(stderr, "openchimed: the file store could not be opened\n");
    else {
        ocd_wsimport_opts o = { .fingerprint = fingerprint, .now_ms = now, .log = f, .screen = stderr };
        ocd_wsimport_counts n;
        ocd_activity_begin(OCD_BUSY_IMPORTS);
        rc = ocd_wsimport_read(db, bs, path, &o, &n, err, sizeof err);
        ocd_activity_end(OCD_BUSY_IMPORTS);
        if (rc == 0) fprintf(stderr, "openchimed: import: %llu messages, %llu people matched and %llu made, %llu thing%s to look at\n", (unsigned long long)n.messages, (unsigned long long)n.matched, (unsigned long long)n.made, (unsigned long long)n.attention, n.attention == 1 ? "" : "s");
        else fprintf(stderr, "openchimed: import failed, and nothing was changed: %s\n", err);
        fprintf(stderr, "openchimed: import: the log, with a report at its end, is %s\n", log);
    }
    if (f) fclose(f); else if (fd >= 0) close(fd);
    ocd_blobstore_close(bs);
    sqlite3_close(db);
    return rc == 0 ? 0 : 1;
}
