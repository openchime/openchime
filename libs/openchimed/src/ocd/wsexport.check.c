/* Whether an export is whole and as it was signed (wsexport.h): the archive read through
 * once, every file hashed as it goes by, and compared at its end with what the signed
 * manifest says. The manifest names the .jsonl files' digests, and attachments.jsonl the
 * attachments', so one signature covers every byte. */

#include "ocd/wsexport.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mbedtls/sha256.h>

#include "ocd/tgz.h"
#include "oct/json.h"

#define SMALL   (64u << 10)      /* the manifest, its signature, the key: held whole, and no longer than this */
#define LINE    (1u << 20)       /* an attachment's record */
#define LISTED  64               /* .jsonl files, those this reader does not know among them */

static const char *const NEEDED[] = { "messages.jsonl", "users.jsonl", "profile_fields.jsonl", "groups.jsonl", "channels.jsonl", "bookmarks.jsonl",
                                     "reactions.jsonl", "pins.jsonl", "emoji.jsonl", "attachments.jsonl", "calls.jsonl" };
enum { MANIFEST, SIGNATURE, SIGNER, N_SMALL };
static const char *const SMALLS[N_SMALL] = { "manifest.json", "manifest.sig", "signer.pem" };

typedef struct { char name[100]; uint64_t lines; uint8_t sha[32]; int open_line, vouched; } listed;
typedef struct { uint64_t id, size; uint8_t sha[32]; } att;
typedef struct { att *v; size_t n, cap; } atts;

typedef struct {
    char    *err; size_t errcap;
    char    *small[N_SMALL]; size_t small_n[N_SMALL];
    listed   l[LISTED]; int nl;
    atts     files, records;                     /* what is there, and what attachments.jsonl says is */
    uint64_t all_records;
    char    *line; size_t line_n;
    /* The file going by. */
    int      small_at, listed_at, is_records;    /* -1, -1 and 0 for an attachment */
    att      a;
    mbedtls_sha256_context h;
} chk;

static int bad(chk *c, const char *fmt, const char *a) {
    if (c->errcap) snprintf(c->err, c->errcap, fmt, a ? a : "");
    return -1;
}
static int add(chk *c, atts *s, const att *a) {
    if (s->n == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 256;
        att *v = realloc(s->v, cap * sizeof *v);
        if (!v) return bad(c, "out of memory", NULL);
        s->v = v; s->cap = cap;
    }
    s->v[s->n++] = *a;
    return 0;
}

/* "attachments/<digits>" and nothing else: its id, or 0. */
static uint64_t att_id(const char *name) {
    if (strncmp(name, "attachments/", 12) != 0 || name[12] < '1' || name[12] > '9') return 0;
    uint64_t id = 0;
    for (const char *p = name + 12; *p; p++) {
        if (*p < '0' || *p > '9' || id > (UINT64_MAX - 9) / 10) return 0;
        id = id * 10 + (uint64_t)(*p - '0');
    }
    return id;
}

static int on_file(void *ctx, const char *full, uint64_t size) {
    chk *c = ctx;
    const size_t root = strlen(OCD_WSEXPORT_ROOT);
    const char *name = full + root;
    if (strncmp(full, OCD_WSEXPORT_ROOT, root) != 0 || !*name) return bad(c, "it is not an OpenChime export: it holds %.100s", full);
    c->small_at = c->listed_at = -1;
    c->is_records = 0;
    mbedtls_sha256_starts(&c->h, 0);
    for (int i = 0; i < N_SMALL; i++) if (strcmp(name, SMALLS[i]) == 0) {
        if (c->small[i]) return bad(c, "it holds %s twice", name);
        if (size > SMALL || !(c->small[i] = malloc((size_t)size + 1))) return bad(c, "%s is too large", name);
        c->small[i][0] = '\0';
        c->small_at = i;
        return 0;
    }
    if (strchr(name, '/')) {
        c->a = (att){ .id = att_id(name), .size = size };
        return c->a.id ? 0 : bad(c, "it holds %.100s, which is no part of an export", name);
    }
    for (int i = 0; i < c->nl; i++) if (strcmp(c->l[i].name, name) == 0) return bad(c, "it holds %s twice", name);
    if (c->nl == LISTED) return bad(c, "it holds too many files", NULL);
    c->listed_at = c->nl++;
    snprintf(c->l[c->listed_at].name, sizeof c->l[0].name, "%s", name);
    c->is_records = strcmp(name, "attachments.jsonl") == 0;
    return 0;
}

static int hex32(const char *s, uint8_t out[32]) {
    if (strlen(s) != 64) return -1;
    for (int i = 0; i < 64; i++) {
        int v = s[i] >= '0' && s[i] <= '9' ? s[i] - '0' : s[i] >= 'a' && s[i] <= 'f' ? s[i] - 'a' + 10 : -1;
        if (v < 0) return -1;
        out[i / 2] = (uint8_t)(i & 1 ? out[i / 2] | v : v << 4);
    }
    return 0;
}

/* One attachment's record: what its bytes must be, where they are here. */
static int record(chk *c) {
    oct_json d;
    char path[100], sha[80];
    att a = { 0 };
    c->all_records++;
    if (oct_json_parse(&d, c->line, c->line_n) != 0) return bad(c, "a record in attachments.jsonl cannot be read", NULL);
    int t = oct_json_get(&d, 0, "path"), rc = 0;
    if (t < 0) rc = -1;
    else if (d.t[t].type == JSMN_STRING)
        rc = oct_json_str(&d, t, path, sizeof path) == 0 && (a.id = att_id(path)) != 0 && oct_json_get_str(&d, 0, "sha256", sha, sizeof sha) == 0 &&
             hex32(sha, a.sha) == 0 && oct_json_u64(&d, oct_json_get(&d, 0, "size"), &a.size) == 0 ? add(c, &c->records, &a) : -1;
    oct_json_free(&d);
    return rc == 0 ? 0 : bad(c, "a record in attachments.jsonl cannot be read", NULL);
}

static int on_data(void *ctx, const uint8_t *p, size_t n) {
    chk *c = ctx;
    if (c->small_at >= 0) {
        memcpy(c->small[c->small_at] + c->small_n[c->small_at], p, n);
        c->small[c->small_at][c->small_n[c->small_at] += n] = '\0';
        return 0;
    }
    mbedtls_sha256_update(&c->h, p, n);
    if (c->listed_at < 0) return 0;
    listed *l = &c->l[c->listed_at];
    for (const uint8_t *q = p, *e = p + n; q < e; ) {
        const uint8_t *nl = memchr(q, '\n', (size_t)(e - q));
        const size_t k = (size_t)((nl ? nl : e) - q);
        if (c->is_records) {
            if (c->line_n + k > LINE || (!c->line && !(c->line = malloc(LINE)))) return bad(c, "a record in attachments.jsonl is too long", NULL);
            memcpy(c->line + c->line_n, q, k);
            c->line_n += k;
            if (nl) { if (record(c) != 0) return -1; c->line_n = 0; }
        }
        l->open_line = nl == NULL;
        if (nl) l->lines++;
        q += k + (nl != NULL);
    }
    return 0;
}

static int on_whole(void *ctx) {
    chk *c = ctx;
    if (c->small_at >= 0) return 0;
    if (c->listed_at >= 0) {
        if (c->l[c->listed_at].open_line) return bad(c, "%s is cut short", c->l[c->listed_at].name);
        mbedtls_sha256_finish(&c->h, c->l[c->listed_at].sha);
        return 0;
    }
    mbedtls_sha256_finish(&c->h, c->a.sha);
    return add(c, &c->files, &c->a);
}

static int by_id(const void *a, const void *b) {
    const uint64_t x = ((const att *)a)->id, y = ((const att *)b)->id;
    return x < y ? -1 : x > y;
}

/* The manifest, once its signature holds: each file it names there and as it says, and no other. */
static int against_manifest(chk *c, ocd_wsexport_report *r) {
    oct_json d;
    uint64_t v = 0;
    if (oct_json_parse(&d, c->small[MANIFEST], c->small_n[MANIFEST]) != 0) return bad(c, "its manifest cannot be read", NULL);
    int rc = 0, f = oct_json_get(&d, 0, "files");
    if (oct_json_u64(&d, oct_json_get(&d, 0, "version"), &v) != 0 || f < 0 || d.t[f].type != JSMN_OBJECT) rc = bad(c, "its manifest cannot be read", NULL);
    else if (v != OCD_WSEXPORT_VERSION) rc = bad(c, "it was written by a newer OpenChime, in a form this one does not read", NULL);
    if (oct_json_get_str(&d, 0, "workspace", r->workspace, sizeof r->workspace) != 0) r->workspace[0] = '\0';
    if (oct_json_u64(&d, oct_json_get(&d, 0, "exported_ms"), &r->exported_ms) != 0) r->exported_ms = 0;
    for (int i = f + 1, k = 0; rc == 0 && k < d.t[f].size; k++, i = oct_json_skip(&d, i + 1)) {
        char name[100] = "", sha[80];
        uint8_t is[32];
        uint64_t n = 0;
        listed *l = NULL;
        if (oct_json_str(&d, i, name, sizeof name) != 0 || d.t[i + 1].type != JSMN_OBJECT || oct_json_get_str(&d, i + 1, "sha256", sha, sizeof sha) != 0 ||
            hex32(sha, is) != 0 || oct_json_u64(&d, oct_json_get(&d, i + 1, "count"), &n) != 0) { rc = bad(c, "its manifest cannot be read", NULL); break; }
        for (int q = 0; q < c->nl; q++) if (strcmp(c->l[q].name, name) == 0) l = &c->l[q];
        if (!l) rc = bad(c, "%s is missing", name);
        else if (memcmp(l->sha, is, 32) != 0 || l->lines != n) rc = bad(c, "%s was changed after the export was signed", name);
        else l->vouched = 1;
    }
    oct_json_free(&d);
    for (int q = 0; rc == 0 && q < c->nl; q++) if (!c->l[q].vouched) rc = bad(c, "%s was added after the export was signed", c->l[q].name);
    for (size_t i = 0; rc == 0 && i < sizeof NEEDED / sizeof NEEDED[0]; i++) {
        int have = 0;
        for (int q = 0; q < c->nl; q++) if (strcmp(c->l[q].name, NEEDED[i]) == 0) { have = 1; if (i == 0) r->messages = c->l[q].lines; }
        if (!have) rc = bad(c, "%s is missing", NEEDED[i]);
    }
    return rc;
}

static int against_records(chk *c) {
    char which[40];
    if (c->files.n) qsort(c->files.v, c->files.n, sizeof *c->files.v, by_id);
    if (c->records.n) qsort(c->records.v, c->records.n, sizeof *c->records.v, by_id);
    for (size_t i = 0, k = 0; i < c->files.n || k < c->records.n; i++, k++) {
        const att *f = i < c->files.n ? &c->files.v[i] : NULL, *r = k < c->records.n ? &c->records.v[k] : NULL;
        snprintf(which, sizeof which, "%llu", (unsigned long long)(!f || (r && r->id < f->id) ? r->id : f->id));
        if (!f || (r && r->id < f->id)) return bad(c, "attachment %s is missing", which);
        if (!r || f->id < r->id) return bad(c, "attachment %s was added after the export was signed", which);
        if (f->size != r->size || memcmp(f->sha, r->sha, 32) != 0) return bad(c, "attachment %s was changed after the export was signed", which);
    }
    return 0;
}

int ocd_wsexport_check(const char *path, const char *fingerprint, ocd_wsexport_report *r, char *err, size_t errcap) {
    static const ocd_tgz_reader READ = { on_file, on_data, on_whole };
    chk *c = calloc(1, sizeof *c);
    int rc = -1, fd;
    memset(r, 0, sizeof *r);
    if (errcap) err[0] = '\0';
    if (!c) { if (errcap) snprintf(err, errcap, "out of memory"); return -1; }
    c->err = err; c->errcap = errcap;
    mbedtls_sha256_init(&c->h);
    if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) bad(c, "%s", strerror(errno));
    else if (ocd_tgz_read(fd, &READ, c, err, errcap) == 0) {
        for (rc = 0; rc < N_SMALL && c->small[rc]; rc++) { }
        if (rc < N_SMALL) rc = bad(c, "%s is missing", SMALLS[rc]);
        else if (ocd_exportkey_fingerprint(c->small[SIGNER], r->fingerprint) != 0) rc = bad(c, "the key it is signed with cannot be read", NULL);
        else if (!ocd_exportkey_verify(c->small[SIGNER], c->small[MANIFEST], c->small_n[MANIFEST], (const uint8_t *)c->small[SIGNATURE], c->small_n[SIGNATURE]))
            rc = bad(c, "its signature does not hold: the manifest was changed after it was signed", NULL);
        else if (fingerprint && !ocd_exportkey_same(fingerprint, r->fingerprint)) rc = bad(c, "it is signed by another key, %s", r->fingerprint);
        else rc = against_manifest(c, r) == 0 && against_records(c) == 0 ? 0 : -1;
        r->attachments = c->all_records;
    }
    if (fd >= 0) close(fd);
    mbedtls_sha256_free(&c->h);
    for (int i = 0; i < N_SMALL; i++) free(c->small[i]);
    free(c->files.v); free(c->records.v); free(c->line);
    free(c);
    return rc;
}
