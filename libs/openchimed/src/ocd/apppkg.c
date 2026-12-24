/* App packages -- see apppkg.h. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* memfd_create */
#endif
#include "ocd/apppkg.h"
#include "pyk/pykit.h"
#include "wk/wasmkit.h"
#include "ocd/config.h"
#include "ocd/migrate.h"
#include "ocd/tgz.h"
#include "ocs/clock.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <mbedtls/base64.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

static int failf(char *err, size_t cap, const char *fmt, ...) {
    if (err && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

/* ---- Reading ----------------------------------------------------------- */

typedef struct {
    ocd_apppkg *p;
    int         cur;          /* the file being filled, or -1 */
    size_t      at;
    char       *err;
    size_t      errcap;
    uint8_t    *signer, *sig;
    size_t      signer_n, sig_n, signer_at, sig_at;
    int         where;        /* 0 a file, 1 the signer, 2 the signature */
    int         upload;       /* 1: being brought in, its manifest held to the whole schema */
} rd;

/* A name a package may hold: relative, no `..` or hidden part, no `\`, the
 * characters of a path anywhere; a leading `./` is dropped. 0, or -1. */
static int clean_name(const char *in, char out[100]) {
    while (strncmp(in, "./", 2) == 0) in += 2;
    size_t n = strlen(in);
    if (n == 0 || n >= 100 || in[0] == '/') return -1;
    for (const char *s = in; *s; ) {
        const char *e = strchr(s, '/');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l == 0 || s[0] == '.') return -1;
        for (size_t k = 0; k < l; k++)
            if (!strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-", s[k])) return -1;
        if (!e) break;
        s = e + 1;
    }
    memcpy(out, in, n + 1);
    return 0;
}

static int on_file(void *ctx, const char *name, uint64_t size) {
    rd *r = ctx;
    ocd_apppkg *p = r->p;
    char nm[100];
    if (clean_name(name, nm) != 0) return failf(r->err, r->errcap, "it holds a file whose name a package may not have");
    if (size > OCD_APPPKG_MAX_BYTES || p->bytes + size > OCD_APPPKG_MAX_BYTES)
        return failf(r->err, r->errcap, "it is larger than %u MiB unpacked", OCD_APPPKG_MAX_BYTES >> 20);
    p->bytes += size;
    r->cur = -1;
    if (strcmp(nm, OCD_APPPKG_SIGNER) == 0 || strcmp(nm, OCD_APPPKG_SIGNATURE) == 0) {
        int signer = strcmp(nm, OCD_APPPKG_SIGNER) == 0;
        if ((signer ? r->signer : r->sig) != NULL) return failf(r->err, r->errcap, "it holds `%s` twice", nm);
        if (size > (signer ? OCD_EXPORTKEY_PEM - 1 : OCD_EXPORTKEY_SIG))
            return failf(r->err, r->errcap, "its `%s` is not one", nm);
        uint8_t *b = calloc(1, (size_t)size + 1);
        if (!b) return failf(r->err, r->errcap, "out of memory");
        if (signer) { r->signer = b; r->signer_n = (size_t)size; r->signer_at = 0; r->where = 1; }
        else { r->sig = b; r->sig_n = (size_t)size; r->sig_at = 0; r->where = 2; }
        return 0;
    }
    for (int i = 0; i < p->n_files; i++)
        if (strcmp(p->files[i].name, nm) == 0) return failf(r->err, r->errcap, "it holds `%s` twice", nm);
    if (p->n_files >= OCD_APPPKG_MAX_FILES) return failf(r->err, r->errcap, "it holds more than %d files", OCD_APPPKG_MAX_FILES);
    if (p->n_files % 16 == 0) {
        ocd_apppkg_file *f = realloc(p->files, (size_t)(p->n_files + 16) * sizeof *f);
        if (!f) return failf(r->err, r->errcap, "out of memory");
        p->files = f;
    }
    ocd_apppkg_file *f = &p->files[p->n_files];
    memset(f, 0, sizeof *f);
    memcpy(f->name, nm, sizeof f->name);
    f->data = malloc((size_t)size + 1);
    if (!f->data) return failf(r->err, r->errcap, "out of memory");
    f->len = (size_t)size;
    f->data[f->len] = 0;
    r->cur = p->n_files++;
    r->at = 0;
    r->where = 0;
    return 0;
}

static int on_data(void *ctx, const uint8_t *b, size_t n) {
    rd *r = ctx;
    if (r->where == 1) { memcpy(r->signer + r->signer_at, b, n); r->signer_at += n; return 0; }
    if (r->where == 2) { memcpy(r->sig + r->sig_at, b, n); r->sig_at += n; return 0; }
    if (r->cur < 0) return -1;
    ocd_apppkg_file *f = &r->p->files[r->cur];
    if (r->at + n > f->len) return -1;
    memcpy(f->data + r->at, b, n);
    r->at += n;
    return 0;
}

static int on_whole(void *ctx) { (void)ctx; return 0; }

static int by_name(const void *a, const void *b) {
    return strcmp(((const ocd_apppkg_file *)a)->name, ((const ocd_apppkg_file *)b)->name);
}

/* The listing that is signed, into a new allocation, its length in *n. */
static char *listing(const ocd_apppkg *p, size_t *n) {
    size_t cap = sizeof OCD_APPPKG_LISTING_V1 + (size_t)p->n_files * (64 + 24 + 100 + 4);
    char *s = malloc(cap);
    if (!s) return NULL;
    size_t at = (size_t)snprintf(s, cap, "%s", OCD_APPPKG_LISTING_V1);
    for (int i = 0; i < p->n_files; i++) {
        for (int k = 0; k < 32; k++) at += (size_t)snprintf(s + at, cap - at, "%02x", p->files[i].sha256[k]);
        at += (size_t)snprintf(s + at, cap - at, " %zu %s\n", p->files[i].len, p->files[i].name);
    }
    *n = at;
    return s;
}

/* A PNG's width and height from its header chunk. 0, or -1 when it is no PNG. */
static int png_size(const uint8_t *b, size_t n, uint32_t *w, uint32_t *h) {
    static const uint8_t SIG[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    if (n < 24 || memcmp(b, SIG, 8) != 0 || memcmp(b + 12, "IHDR", 4) != 0) return -1;
    *w = (uint32_t)b[16] << 24 | (uint32_t)b[17] << 16 | (uint32_t)b[18] << 8 | b[19];
    *h = (uint32_t)b[20] << 24 | (uint32_t)b[21] << 16 | (uint32_t)b[22] << 8 | b[23];
    return 0;
}

/* After the archive is read: the manifest and what it names, and the signature. */
static int settle(rd *r) {
    ocd_apppkg *p = r->p;
    qsort(p->files, (size_t)p->n_files, sizeof *p->files, by_name);
    for (int i = 0; i < p->n_files; i++) mbedtls_sha256(p->files[i].data, p->files[i].len, p->files[i].sha256, 0);
    const ocd_apppkg_file *mf = ocd_apppkg_find(p, OCD_APPPKG_MANIFEST);
    if (!mf) return failf(r->err, r->errcap, "it holds no `%s`", OCD_APPPKG_MANIFEST);
    char why[OCW_MANIFEST_ERR_MAX];
    if ((r->upload ? ocw_manifest_check : ocw_manifest_parse)((const char *)mf->data, mf->len, &p->m, why, sizeof why) != 0)
        return failf(r->err, r->errcap, "its manifest is refused: %s", why);
    if (p->m.icon) {
        const ocd_apppkg_file *ic = ocd_apppkg_find(p, p->m.icon);
        uint32_t w, h;
        if (!ic) return failf(r->err, r->errcap, "it holds no `%s`, the icon its manifest names", p->m.icon);
        if (png_size(ic->data, ic->len, &w, &h) != 0) return failf(r->err, r->errcap, "its icon `%s` is not a PNG", p->m.icon);
        if (w != h || w == 0 || w > OCD_APPPKG_ICON_MAX_PX)
            return failf(r->err, r->errcap, "its icon must be square and at most %d pixels across; it is %ux%u",
                         OCD_APPPKG_ICON_MAX_PX, w, h);
    }
    if (p->m.type == OCW_APP_IN_WORKSPACE) {
        const ocd_apppkg_file *en = ocd_apppkg_find(p, p->m.entry);
        if (!en) return failf(r->err, r->errcap, "it holds no `%s`, the entry its manifest names", p->m.entry);
        size_t nl = strlen(p->m.entry);
        char why[300];
        if (nl > 5 && !strcmp(p->m.entry + nl - 5, ".wasm") && wk_check(en->data, en->len, why, sizeof why) != 0)
            return failf(r->err, r->errcap, "its module `%s` is refused: %s", p->m.entry, why);
        if (pyk_is(p->m.entry) && pyk_check(p->m.entry, (const char *)en->data, en->len, why, sizeof why) != 0)
            return failf(r->err, r->errcap, "its `%s` does not compile: %s", p->m.entry, why);
    } else {
        for (int i = 0; i < p->n_files; i++)
            if (strcmp(p->files[i].name, OCD_APPPKG_MANIFEST) != 0 && !(p->m.icon && strcmp(p->files[i].name, p->m.icon) == 0))
                return failf(r->err, r->errcap, "an external app's package holds only its manifest and icon, not `%s`",
                             p->files[i].name);
    }
    size_t ln = 0;
    char *l = listing(p, &ln);
    if (!l) return failf(r->err, r->errcap, "out of memory");
    mbedtls_sha256((const uint8_t *)l, ln, p->digest, 0);
    int rc = 0;
    if (!r->signer != !r->sig) rc = failf(r->err, r->errcap, "it holds `%s` without `%s`", r->signer ? OCD_APPPKG_SIGNER : OCD_APPPKG_SIGNATURE,
                                          r->signer ? OCD_APPPKG_SIGNATURE : OCD_APPPKG_SIGNER);
    else if (r->signer) {
        snprintf(p->signer, sizeof p->signer, "%s", (const char *)r->signer);
        if (strlen(p->signer) != r->signer_n || ocd_exportkey_fingerprint(p->signer, p->fingerprint) != 0)
            rc = failf(r->err, r->errcap, "its signer is not a P-256 public key");
        else if (!ocd_exportkey_verify(p->signer, l, ln, r->sig, r->sig_n))
            rc = failf(r->err, r->errcap, "its signature does not match its files: it was changed after it was signed");
        else p->is_signed = 1;
    }
    free(l);
    return rc;
}

static int read_common(int fd, int upload, ocd_apppkg *p, char *err, size_t errcap) {
    memset(p, 0, sizeof *p);
    rd r = { .p = p, .cur = -1, .err = err, .errcap = errcap, .upload = upload };
    if (err && errcap) err[0] = '\0';
    ocd_tgz_reader cb = { on_file, on_data, on_whole };
    char terr[200];
    int rc = ocd_tgz_read(fd, &cb, &r, terr, sizeof terr);
    if (rc != 0 && err && !err[0]) failf(err, errcap, "it is not a package: %s", terr);
    if (rc == 0) rc = settle(&r);
    free(r.signer);
    free(r.sig);
    if (rc != 0) ocd_apppkg_free(p);
    return rc;
}

int ocd_apppkg_read(int fd, ocd_apppkg *p, char *err, size_t errcap) { return read_common(fd, 0, p, err, errcap); }

static int read_bytes(const void *bytes, size_t len, int upload, ocd_apppkg *p, char *err, size_t errcap) {
    memset(p, 0, sizeof *p);
    int fd = memfd_create("app-package", MFD_CLOEXEC);
    if (fd < 0) return failf(err, errcap, "out of memory");
    const uint8_t *b = bytes;
    for (size_t at = 0; at < len; ) {
        ssize_t k = write(fd, b + at, len - at);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { close(fd); return failf(err, errcap, "out of memory"); }
        at += (size_t)k;
    }
    lseek(fd, 0, SEEK_SET);
    int rc = read_common(fd, upload, p, err, errcap);
    close(fd);
    return rc;
}

int ocd_apppkg_read_mem(const void *bytes, size_t len, ocd_apppkg *p, char *err, size_t errcap) {
    return read_bytes(bytes, len, 0, p, err, errcap);
}

int ocd_apppkg_read_upload(const void *bytes, size_t len, ocd_apppkg *p, char *err, size_t errcap) {
    return read_bytes(bytes, len, 1, p, err, errcap);
}

void ocd_apppkg_free(ocd_apppkg *p) {
    if (!p) return;
    for (int i = 0; i < p->n_files; i++) free(p->files[i].data);
    free(p->files);
    ocw_manifest_free(&p->m);
    memset(p, 0, sizeof *p);
}

const ocd_apppkg_file *ocd_apppkg_find(const ocd_apppkg *p, const char *name) {
    for (int i = 0; i < p->n_files; i++)
        if (strcmp(p->files[i].name, name) == 0) return &p->files[i];
    return NULL;
}

/* ---- Signing ----------------------------------------------------------- */

int ocd_apppkg_write_signed(int fd, const ocd_apppkg *p, const char *key_pem, char *err, size_t errcap) {
    char pub[OCD_EXPORTKEY_PEM];
    uint8_t sig[OCD_EXPORTKEY_SIG];
    size_t sn = 0, ln = 0;
    char *l = listing(p, &ln);
    if (!l) return failf(err, errcap, "out of memory");
    int ok = ocd_exportkey_public(key_pem, pub) == 0 && ocd_exportkey_sign(key_pem, l, ln, sig, &sn) == 0;
    free(l);
    if (!ok) return failf(err, errcap, "the key could not sign");
    ocd_tgz *t = ocd_tgz_create(fd, 0);
    if (!t) return failf(err, errcap, "out of memory");
    for (int i = 0; ok && i < p->n_files; i++)
        ok = ocd_tgz_file(t, p->files[i].name, p->files[i].len) == 0 && ocd_tgz_data(t, p->files[i].data, p->files[i].len) == 0;
    ok = ok && ocd_tgz_file(t, OCD_APPPKG_SIGNER, strlen(pub)) == 0 && ocd_tgz_data(t, pub, strlen(pub)) == 0 &&
         ocd_tgz_file(t, OCD_APPPKG_SIGNATURE, sn) == 0 && ocd_tgz_data(t, sig, sn) == 0;
    ok = ocd_tgz_finish(t) == 0 && ok;
    ocd_tgz_free(t);
    return ok ? 0 : failf(err, errcap, "the package could not be written");
}

/* ---- Keys and trust ---------------------------------------------------- */

#define APP_KEY_TABLES \
    "CREATE TABLE IF NOT EXISTS ident.app_key (" \
    "  id            INTEGER PRIMARY KEY CHECK (id = 1)," \
    "  key_pem       TEXT NOT NULL," \
    "  created_at_ms INTEGER NOT NULL" \
    ");" \
    "CREATE TABLE IF NOT EXISTS ident.app_delegate_key (" \
    "  fingerprint   TEXT PRIMARY KEY," \
    "  public_pem    TEXT NOT NULL," \
    "  added_by      INTEGER NOT NULL," \
    "  added_at_ms   INTEGER NOT NULL" \
    ");"

int ocd_apppkg_tables(sqlite3 *db) { return sqlite3_exec(db, APP_KEY_TABLES, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1; }

int ocd_appkey_load(sqlite3 *db, int make, uint64_t now_ms, char pem[OCD_EXPORTKEY_PEM]) {
    if (make && ocd_apppkg_tables(db) != 0) return -1;
    for (int go = 0; go < 2; go++) {
        sqlite3_stmt *st = NULL;
        pem[0] = '\0';
        if (sqlite3_prepare_v2(db, "SELECT key_pem FROM ident.app_key WHERE id=1;", -1, &st, NULL) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW)
            snprintf(pem, OCD_EXPORTKEY_PEM, "%s", (const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
        if (pem[0]) return 0;
        if (!make || go || ocd_exportkey_generate(pem) != 0) return -1;
        if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO ident.app_key(id, key_pem, created_at_ms) VALUES (1,?1,?2);", -1, &st,
                               NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, pem, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)now_ms);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        mbedtls_platform_zeroize(pem, OCD_EXPORTKEY_PEM);
    }
    return -1;
}

/* The trust set, as read at start: fingerprints, the first the workspace's own. */
#define TRUST_MAX 64
static char g_trust[TRUST_MAX][OCD_EXPORTKEY_FP];
static int  g_ntrust, g_own;     /* g_own: whether g_trust[0] is the own key */

int ocd_apppkg_trust_load(sqlite3 *db) {
    char pem[OCD_EXPORTKEY_PEM], pub[OCD_EXPORTKEY_PEM];
    g_ntrust = 0;
    g_own = 0;
    ocd_apppkg_tables(db);
    if (ocd_appkey_load(db, 0, 0, pem) == 0 && ocd_exportkey_public(pem, pub) == 0 &&
        ocd_exportkey_fingerprint(pub, g_trust[0]) == 0) { g_ntrust = 1; g_own = 1; }
    mbedtls_platform_zeroize(pem, sizeof pem);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT fingerprint FROM ident.app_delegate_key ORDER BY added_at_ms, fingerprint;", -1, &st, NULL) != SQLITE_OK)
        return -1;
    while (sqlite3_step(st) == SQLITE_ROW && g_ntrust < TRUST_MAX)
        snprintf(g_trust[g_ntrust++], OCD_EXPORTKEY_FP, "%s", (const char *)sqlite3_column_text(st, 0));
    sqlite3_finalize(st);
    return 0;
}

#ifdef OC_TEST_SEAMS
int ocd_apppkg_seam_trust(const char *key_pem) {
    char pub[OCD_EXPORTKEY_PEM];
    if (g_ntrust >= TRUST_MAX || ocd_exportkey_public(key_pem, pub) != 0 ||
        ocd_exportkey_fingerprint(pub, g_trust[g_ntrust]) != 0) return -1;
    g_ntrust++;
    return 0;
}
#endif

int ocd_apppkg_trusted(const ocd_apppkg *p) {
    if (!p || !p->is_signed) return OCD_APPPKG_UNTRUSTED;
    for (int i = 0; i < g_ntrust; i++)
        if (strcmp(g_trust[i], p->fingerprint) == 0) return i == 0 && g_own ? OCD_APPPKG_OWN : OCD_APPPKG_DELEGATE;
    return OCD_APPPKG_UNTRUSTED;
}

int ocd_apppkg_trusted_fp(const char *fp) {
    for (int i = g_own; i < g_ntrust; i++)
        if (strcmp(g_trust[i], fp) == 0) return 1;
    return 0;
}

int ocd_apppkg_key_pem(const char *key, char pem[OCD_EXPORTKEY_PEM]) {
    while (*key == ' ' || *key == '\n' || *key == '\r' || *key == '\t') key++;
    if (strncmp(key, "-----BEGIN PUBLIC KEY-----", 26) == 0) {
        if (strlen(key) >= OCD_EXPORTKEY_PEM) return -1;
        snprintf(pem, OCD_EXPORTKEY_PEM, "%s", key);
    } else {
        uint8_t der[256];
        size_t dn = 0, kl = strlen(key);
        while (kl && strchr(" \r\n\t", key[kl - 1])) kl--;
        if (kl == 0 || kl > OCD_APPKEY_B64_MAX || mbedtls_base64_decode(der, sizeof der, &dn, (const uint8_t *)key, kl) != 0)
            return -1;
        char b64[OCD_APPKEY_B64_MAX + 8];
        size_t bn = 0;
        if (mbedtls_base64_encode((uint8_t *)b64, sizeof b64, &bn, der, dn) != 0) return -1;
        size_t at = (size_t)snprintf(pem, OCD_EXPORTKEY_PEM, "-----BEGIN PUBLIC KEY-----\n");
        for (size_t i = 0; i < bn; i += 64)
            at += (size_t)snprintf(pem + at, OCD_EXPORTKEY_PEM - at, "%.*s\n", (int)(bn - i < 64 ? bn - i : 64), b64 + i);
        snprintf(pem + at, OCD_EXPORTKEY_PEM - at, "-----END PUBLIC KEY-----\n");
    }
    char fp[OCD_EXPORTKEY_FP];
    return ocd_exportkey_fingerprint(pem, fp) == 0 ? 0 : -1;
}

/* ---- The command line -------------------------------------------------- */

/* The whole of a file no larger than `max`: its bytes (NUL-terminated) and
 * length, or NULL. */
static char *read_file(const char *path, size_t max, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = malloc(max + 2);
    size_t n = buf ? fread(buf, 1, max + 1, f) : 0;
    int bad = !buf || ferror(f) || n > max;
    fclose(f);
    if (bad) { free(buf); return NULL; }
    buf[n] = '\0';
    *len = n;
    return buf;
}

static void describe(FILE *out, const char *path, const ocw_manifest *m) {
    fprintf(out, "openchimed: %s: %s %s (%s), %s app, %d command%s, %d event%s, scopes: %s\n", path, m->id, m->version, m->name,
            m->type == OCW_APP_EXTERNAL ? "an external" : "an in-workspace", m->n_commands, m->n_commands == 1 ? "" : "s",
            m->n_events, m->n_events == 1 ? "" : "s", m->scopes[0] ? m->scopes : "none");
}

int ocd_apppkg_check(const char *path, sqlite3 *db, FILE *out, FILE *err) {
    size_t len = 0;
    char *bytes = read_file(path, OCD_APPPKG_MAX_BYTES, &len);
    if (!bytes) {
        fprintf(err, "openchimed: %s: cannot be read, or is larger than %u MiB\n", path, OCD_APPPKG_MAX_BYTES >> 20);
        return 2;
    }
    char why[OCW_MANIFEST_ERR_MAX + 64];
    /* A package is gzip; anything else is taken for a manifest alone. */
    if (len < 2 || (uint8_t)bytes[0] != 0x1F || (uint8_t)bytes[1] != 0x8B) {
        ocw_manifest m;
        int rc = len > OCW_MANIFEST_MAX_BYTES ? (snprintf(why, sizeof why, "the manifest is larger than %u KiB", OCW_MANIFEST_MAX_BYTES / 1024), -1)
                                              : ocw_manifest_check(bytes, len, &m, why, sizeof why);
        free(bytes);
        if (rc != 0) { fprintf(err, "openchimed: %s: refused: %s\n", path, why); return 1; }
        describe(out, path, &m);
        ocw_manifest_free(&m);
        return 0;
    }
    ocd_apppkg p;
    int rc = ocd_apppkg_read_upload(bytes, len, &p, why, sizeof why);
    free(bytes);
    if (rc != 0) { fprintf(err, "openchimed: %s: refused: %s\n", path, why); return 1; }
    describe(out, path, &p.m);
    int status = 0;
    if (!p.is_signed) {
        fprintf(err, "openchimed: %s: refused: it is not signed; sign it with `openchimed --sign-app` on the workspace's host\n", path);
        status = 1;
    } else if (db) {
        int t = ocd_apppkg_trusted(&p);
        if (t == OCD_APPPKG_OWN) fprintf(out, "  signed by   %s, this workspace's own key\n", p.fingerprint);
        else if (t == OCD_APPPKG_DELEGATE) fprintf(out, "  signed by   %s, a delegate key this workspace trusts\n", p.fingerprint);
        else { fprintf(err, "openchimed: %s: signed by %s, a key this workspace does not trust\n", path, p.fingerprint); status = 3; }
    } else fprintf(out, "  signed by   %s\n", p.fingerprint);
    ocd_apppkg_free(&p);
    return status;
}

int ocd_apppkg_sign(const char *path, sqlite3 *db, uint64_t now_ms, FILE *out, FILE *err) {
    size_t len = 0;
    char *bytes = read_file(path, OCD_APPPKG_MAX_BYTES, &len);
    if (!bytes) { fprintf(err, "openchimed: %s: cannot be read, or is larger than %u MiB\n", path, OCD_APPPKG_MAX_BYTES >> 20); return 1; }
    ocd_apppkg p;
    char why[OCW_MANIFEST_ERR_MAX + 64], pem[OCD_EXPORTKEY_PEM], tmp[4200];
    int rc = ocd_apppkg_read_upload(bytes, len, &p, why, sizeof why);
    free(bytes);
    if (rc != 0) { fprintf(err, "openchimed: %s: refused: %s\n", path, why); return 1; }
    if (ocd_appkey_load(db, 1, now_ms, pem) != 0) {
        ocd_apppkg_free(&p);
        fprintf(err, "openchimed: this workspace's app-signing key could not be read or made\n");
        return 1;
    }
    snprintf(tmp, sizeof tmp, "%s.signing", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    rc = fd < 0 ? failf(why, sizeof why, "cannot write beside it") : ocd_apppkg_write_signed(fd, &p, pem, why, sizeof why);
    mbedtls_platform_zeroize(pem, sizeof pem);
    if (fd >= 0 && (fsync(fd) != 0 || close(fd) != 0)) rc = failf(why, sizeof why, "cannot write beside it");
    if (rc == 0 && rename(tmp, path) != 0) rc = failf(why, sizeof why, "cannot replace it");
    if (rc != 0) { unlink(tmp); fprintf(err, "openchimed: %s: not signed: %s\n", path, why); ocd_apppkg_free(&p); return 1; }
    char pub[OCD_EXPORTKEY_PEM], fp[OCD_EXPORTKEY_FP] = "?";
    if (ocd_appkey_load(db, 0, 0, pem) == 0 && ocd_exportkey_public(pem, pub) == 0) ocd_exportkey_fingerprint(pub, fp);
    mbedtls_platform_zeroize(pem, sizeof pem);
    fprintf(out, "openchimed: %s: %s %s signed by this workspace's app key, %s\n", path, p.m.id, p.m.version, fp);
    ocd_apppkg_free(&p);
    return 0;
}

/* The identity database of this configuration attached as `ident` to an
 * in-memory one, read-write when `rw`; NULL when it cannot be. */
static sqlite3 *open_identity(int rw) {
    char cerr[256], ident[1200];
    if (ocd_config_load(cerr, sizeof cerr) != 0) return NULL;
    snprintf(ident, sizeof ident, "%s/identity/identity.db", ocd_config_get()->data_dir);
    if (access(ident, F_OK) != 0) return NULL;
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_URI, NULL) == SQLITE_OK;
    if (ok) sqlite3_busy_timeout(db, 5000);
    ok = ok && sqlite3_prepare_v2(db, rw ? "ATTACH DATABASE ?1 AS ident;" : "ATTACH DATABASE 'file:' || ?1 || '?mode=ro' AS ident;",
                                  -1, &st, NULL) == SQLITE_OK;
    if (ok) { sqlite3_bind_text(st, 1, ident, -1, SQLITE_STATIC); ok = sqlite3_step(st) == SQLITE_DONE; }
    sqlite3_finalize(st);
    if (!ok) { sqlite3_close(db); return NULL; }
    return db;
}

int ocd_apppkg_check_cli(const char *path, FILE *out, FILE *err) {
    sqlite3 *db = open_identity(0);
    if (db) ocd_apppkg_trust_load(db);
    int rc = ocd_apppkg_check(path, db, out, err);
    sqlite3_close(db);
    return rc;
}

int ocd_apppkg_sign_cli(const char *path) {
    sqlite3 *db = open_identity(1);
    if (!db) {
        fprintf(stderr, "openchimed: this configuration's identity cannot be opened: run --sign-app on the workspace's host, "
                        "with its configuration, after the daemon has started once\n");
        return 1;
    }
    int rc = ocd_apppkg_sign(path, db, ocs_clock_wall_ms(), stdout, stderr);
    sqlite3_close(db);
    return rc;
}
