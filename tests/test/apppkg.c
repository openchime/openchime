/* App packages (libs/openchimed/src/ocd/apppkg.c, docs/details/APPS.md §8): what a
 * package must hold, the signature over its listing, and the keys trusted to
 * sign one -- the workspace's own and its delegates, as they were at start;
 * and `openchimed --check-app` and `--sign-app` on files. */

#include "ocd/apppkg.h"
#include "ocd/migrate.h"
#include "ocd/tgz.h"
#include "check.h"
#include "testenv.h"
#include "testpki.h"
#include "wasm_mod.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char MANIFEST[] =
    "{\"schema\":1,\"id\":\"oncall\",\"name\":\"On call\",\"description\":\"Pages whoever is on call.\","
    "\"icon\":\"img/icon.png\",\"version\":\"0.3.1\",\"developer\":{\"name\":\"Ops\",\"email\":\"ops@example.org\"},"
    "\"type\":\"in-workspace\",\"scopes\":[\"chat:write\"],\"entry\":\"main.js\"}";
static const char EXTERNAL[] =
    "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\",\"version\":\"1.0.0\","
    "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\",\"delivery\":\"socket\",\"scopes\":[]}";
static const char MAIN_JS[] = "export default function (app) { app.message('hi', ({ say }) => say('hello')); }\n";

/* A PNG's signature and header chunk, `w` by `h`: all the reader looks at. */
static void png(uint8_t out[33], uint32_t w, uint32_t h) {
    static const uint8_t HEAD[16] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R' };
    memcpy(out, HEAD, 16);
    for (int i = 0; i < 4; i++) { out[16 + i] = (uint8_t)(w >> (24 - 8 * i)); out[20 + i] = (uint8_t)(h >> (24 - 8 * i)); }
    memset(out + 24, 0, 9);
}

typedef struct { const char *name; const void *data; size_t len; } file;

/* An archive of `files` in a memory file, rewound: the fd. */
static int archive(const file *files, int n) {
    int fd = memfd_create("pkg", MFD_CLOEXEC);
    ocd_tgz *t = ocd_tgz_create(fd, 0);
    for (int i = 0; i < n; i++) {
        ocd_tgz_file(t, files[i].name, files[i].len);
        ocd_tgz_data(t, files[i].data, files[i].len);
    }
    ocd_tgz_finish(t);
    ocd_tgz_free(t);
    lseek(fd, 0, SEEK_SET);
    return fd;
}

/* Read the package in `fd` (closed): 0 with `p` filled, or -1 with why in `err`. */
static int read_fd(int fd, ocd_apppkg *p, char *err, size_t cap) {
    int rc = ocd_apppkg_read(fd, p, err, cap);
    close(fd);
    return rc;
}

/* The in-workspace app's files, its icon `w`×`h`. */
static int base_files(file *f, uint8_t icon[33], uint32_t w, uint32_t h) {
    png(icon, w, h);
    f[0] = (file){ "./main.js", MAIN_JS, sizeof MAIN_JS - 1 };
    f[1] = (file){ "manifest.json", MANIFEST, sizeof MANIFEST - 1 };
    f[2] = (file){ "img/icon.png", icon, 33 };
    return 3;
}

/* Whether reading `files` is refused with `why`. */
static int refused(const file *files, int n, const char *why) {
    ocd_apppkg p;
    char err[300] = "";
    if (read_fd(archive(files, n), &p, err, sizeof err) == 0) { ocd_apppkg_free(&p); printf("    accepted, expected \"%s\"\n", why); return 0; }
    if (!strstr(err, why)) { printf("    refused \"%s\", expected \"%s\"\n", err, why); return 0; }
    return p.n_files == 0;
}

/* `p`, signed with `key`, written and read back into `out`. */
static int sign_round(const ocd_apppkg *p, const char *key, ocd_apppkg *out, char *err, size_t cap) {
    int fd = memfd_create("signed", MFD_CLOEXEC);
    if (ocd_apppkg_write_signed(fd, p, key, err, cap) != 0) { close(fd); return -1; }
    lseek(fd, 0, SEEK_SET);
    return read_fd(fd, out, err, cap);
}

/* What a package holds, and its listing's digest: the same for the same
 * files, whatever their order or the archive's own bytes. */
static void test_reads_package(void) {
    file f[4];
    uint8_t icon[33];
    int n = base_files(f, icon, 512, 512);
    ocd_apppkg p, q;
    char err[300];
    CHECK(read_fd(archive(f, n), &p, err, sizeof err) == 0);
    CHECK(p.n_files == 3 && !p.is_signed && strcmp(p.m.id, "oncall") == 0 && p.m.type == OCW_APP_IN_WORKSPACE);
    CHECK(strcmp(p.files[0].name, "img/icon.png") == 0 && strcmp(p.files[1].name, "main.js") == 0);   /* by name, `./` gone */
    CHECK(ocd_apppkg_find(&p, "main.js") && ocd_apppkg_find(&p, "main.js")->len == sizeof MAIN_JS - 1);
    CHECK(p.bytes == sizeof MANIFEST - 1 + sizeof MAIN_JS - 1 + 33);
    file r[3] = { f[2], f[1], f[0] };
    CHECK(read_fd(archive(r, 3), &q, err, sizeof err) == 0);
    CHECK(memcmp(p.digest, q.digest, 32) == 0);
    ocd_apppkg_free(&q);
    f[0].len--;   /* one byte less is another package */
    CHECK(read_fd(archive(f, n), &q, err, sizeof err) == 0 && memcmp(p.digest, q.digest, 32) != 0);
    ocd_apppkg_free(&q);
    ocd_apppkg_free(&p);
    CHECK(p.n_files == 0 && p.m.id == NULL);
}

/* What a package may not be. */
static void test_refuses(void) {
    file f[5];
    uint8_t icon[33];
    int n = base_files(f, icon, 512, 512);
    CHECK(refused(f, 2, "it holds no `img/icon.png`, the icon its manifest names"));
    file no_manifest[2] = { f[0], f[2] };
    CHECK(refused(no_manifest, 2, "it holds no `manifest.json`"));
    file no_entry[2] = { f[1], f[2] };
    CHECK(refused(no_entry, 2, "it holds no `main.js`, the entry its manifest names"));
    f[n] = (file){ "main.js", "x", 1 };
    CHECK(refused(f, n + 1, "it holds `main.js` twice"));
    f[n] = (file){ "../escape.js", "x", 1 };
    CHECK(refused(f, n + 1, "it holds a file whose name a package may not have"));
    f[n] = (file){ ".hidden", "x", 1 };
    CHECK(refused(f, n + 1, "a file whose name a package may not have"));
    base_files(f, icon, 600, 600);
    CHECK(refused(f, n, "its icon must be square and at most 512 pixels across; it is 600x600"));
    base_files(f, icon, 64, 32);
    CHECK(refused(f, n, "it is 64x32"));
    f[2] = (file){ "img/icon.png", "GIF89a......................", 28 };
    CHECK(refused(f, n, "its icon `img/icon.png` is not a PNG"));
    base_files(f, icon, 64, 64);
    f[1] = (file){ "manifest.json", "{\"schema\":1,\"x\":1}", 18 };
    CHECK(refused(f, n, "its manifest is refused: the schema does not know the field `x`"));
    /* An external app's package is its manifest and icon, nothing else. */
    file ext[2] = { { "manifest.json", EXTERNAL, sizeof EXTERNAL - 1 }, { "server.js", "x", 1 } };
    CHECK(refused(ext, 2, "an external app's package holds only its manifest and icon, not `server.js`"));
    /* Not an archive at all. */
    ocd_apppkg p;
    char err[300];
    CHECK(ocd_apppkg_read_mem("not a package", 13, &p, err, sizeof err) != 0 && strstr(err, "it is not a package"));
    /* A compressed stream whose table decodes without reading: refused, at once. */
    static const uint8_t SHORT[] = { 0x1f, 0x8b, 0x08, 0x00, 0xff, 0x09, 0x0a, 0x00, 0x00, 0x1f,
                                     0x05, 0x00, 0x00, 0x00, 0xff, 0xff, 0x06 };
    CHECK(ocd_apppkg_read_mem(SHORT, sizeof SHORT, &p, err, sizeof err) != 0 && strstr(err, "it is damaged"));
}

/* Signed: the signer is told, and any change after signing breaks it. */
static void test_signature(void) {
    file f[6];
    uint8_t icon[33];
    int n = base_files(f, icon, 128, 128);
    ocd_apppkg p, s, t;
    char err[300], pub0[OCD_EXPORTKEY_PEM], pub1[OCD_EXPORTKEY_PEM], fp0[OCD_EXPORTKEY_FP];
    CHECK(ocd_exportkey_public(testpki_leaf_key(0), pub0) == 0 && ocd_exportkey_fingerprint(pub0, fp0) == 0);
    CHECK(ocd_exportkey_public(testpki_leaf_key(1), pub1) == 0);
    CHECK(read_fd(archive(f, n), &p, err, sizeof err) == 0);
    CHECK(sign_round(&p, testpki_leaf_key(0), &s, err, sizeof err) == 0);
    CHECK(s.is_signed && strcmp(s.fingerprint, fp0) == 0 && strcmp(s.signer, pub0) == 0);
    CHECK(s.n_files == 3 && memcmp(s.digest, p.digest, 32) == 0);   /* the signature's files are not its own */
    /* Signed again with another key: that key's, the old signature gone. */
    CHECK(sign_round(&s, testpki_leaf_key(1), &t, err, sizeof err) == 0 && strcmp(t.signer, pub1) == 0);
    ocd_apppkg_free(&t);

    const ocd_apppkg_file *sigf = NULL;
    uint8_t sig[OCD_EXPORTKEY_SIG];
    size_t sn = 0, ln = 0;
    /* The listing as signed, to put a good signature beside changed files. */
    char listing[2048];
    ln = (size_t)snprintf(listing, sizeof listing, "%s", OCD_APPPKG_LISTING_V1);
    for (int i = 0; i < p.n_files; i++) {
        for (int k = 0; k < 32; k++) ln += (size_t)snprintf(listing + ln, sizeof listing - ln, "%02x", p.files[i].sha256[k]);
        ln += (size_t)snprintf(listing + ln, sizeof listing - ln, " %zu %s\n", p.files[i].len, p.files[i].name);
    }
    (void)sigf;
    CHECK(ocd_exportkey_sign(testpki_leaf_key(0), listing, ln, sig, &sn) == 0);
    f[n] = (file){ OCD_APPPKG_SIGNER, pub0, strlen(pub0) };
    f[n + 1] = (file){ OCD_APPPKG_SIGNATURE, sig, sn };
    CHECK(read_fd(archive(f, n + 2), &t, err, sizeof err) == 0 && t.is_signed);   /* that listing is what is signed */
    ocd_apppkg_free(&t);
    /* A file changed, added or taken away after signing. */
    file changed[5] = { f[0], f[1], f[2], f[n], f[n + 1] };
    changed[0].data = "export default 1;\n";
    changed[0].len = 18;
    CHECK(refused(changed, 5, "its signature does not match its files: it was changed after it was signed"));
    file added[6] = { f[0], f[1], f[2], { "extra.js", "x", 1 }, f[n], f[n + 1] };
    CHECK(refused(added, 6, "it was changed after it was signed"));
    /* The signature checked against another key: not that key's. */
    file other[5] = { f[0], f[1], f[2], { OCD_APPPKG_SIGNER, pub1, strlen(pub1) }, f[n + 1] };
    CHECK(refused(other, 5, "its signature does not match its files"));
    /* Half a signature. */
    file half[4] = { f[0], f[1], f[2], f[n + 1] };
    CHECK(refused(half, 4, "it holds `signature` without `signer.pem`"));
    file junk[5] = { f[0], f[1], f[2], { OCD_APPPKG_SIGNER, "-----BEGIN PUBLIC KEY-----\nAAAA\n-----END PUBLIC KEY-----\n", 55 }, f[n + 1] };
    CHECK(refused(junk, 5, "its signer is not a P-256 public key"));
    ocd_apppkg_free(&s);
    ocd_apppkg_free(&p);
}

/* The bytes of the archive in `fd` (closed): how many. */
static size_t bytes_of(int fd, uint8_t *out, size_t cap) {
    size_t n = 0;
    ssize_t k;
    while (n < cap && (k = read(fd, out + n, cap - n)) > 0) n += (size_t)k;
    close(fd);
    return n;
}

/* An identity in memory, attached as `ident` to an in-memory database, with
 * the app key's tables; its own app key `own` (a committed key) or none. */
static sqlite3 *identity(const char *own) {
    sqlite3 *db = NULL;
    char *e = NULL;
    sqlite3_open(":memory:", &db);
    ocd_migrate_attach_identity(db, NULL, &e);
    sqlite3_free(e);
    ocd_apppkg_tables(db);
    if (own) {
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO ident.app_key(id, key_pem, created_at_ms) VALUES (1,?1,1);", -1, &st, NULL);
        sqlite3_bind_text(st, 1, own, -1, SQLITE_STATIC);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    return db;
}

/* The trust set is what the identity held when it was read: the own key, and
 * the delegates then; a delegate recorded after counts only once it is read
 * again, at the next start. */
static void test_trust(void) {
    file f[3];
    uint8_t icon[33];
    int n = base_files(f, icon, 64, 64);
    ocd_apppkg p, by0, by1, by2;
    char err[300], pub1[OCD_EXPORTKEY_PEM], fp1[OCD_EXPORTKEY_FP];
    CHECK(read_fd(archive(f, n), &p, err, sizeof err) == 0);
    CHECK(sign_round(&p, testpki_leaf_key(0), &by0, err, sizeof err) == 0);
    CHECK(sign_round(&p, testpki_leaf_key(1), &by1, err, sizeof err) == 0);
    CHECK(sign_round(&p, testpki_leaf_key(2), &by2, err, sizeof err) == 0);
    CHECK(ocd_exportkey_public(testpki_leaf_key(1), pub1) == 0 && ocd_exportkey_fingerprint(pub1, fp1) == 0);

    sqlite3 *db = identity(testpki_leaf_key(0));
    CHECK(ocd_apppkg_trust_load(db) == 0);
    CHECK(ocd_apppkg_trusted(&by0) == OCD_APPPKG_OWN);
    CHECK(ocd_apppkg_trusted(&by1) == OCD_APPPKG_UNTRUSTED && ocd_apppkg_trusted(&p) == OCD_APPPKG_UNTRUSTED);
    /* A delegate recorded now: not trusted until the set is read again. */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "INSERT INTO ident.app_delegate_key VALUES (?1,?2,1,5);", -1, &st, NULL);
    sqlite3_bind_text(st, 1, fp1, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, pub1, -1, SQLITE_STATIC);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    CHECK(ocd_apppkg_trusted(&by1) == OCD_APPPKG_UNTRUSTED && !ocd_apppkg_trusted_fp(fp1));
    CHECK(ocd_apppkg_trust_load(db) == 0);   /* the next start */
    CHECK(ocd_apppkg_trusted(&by1) == OCD_APPPKG_DELEGATE && ocd_apppkg_trusted_fp(fp1));
    CHECK(ocd_apppkg_trusted(&by2) == OCD_APPPKG_UNTRUSTED && ocd_apppkg_trusted(&by0) == OCD_APPPKG_OWN);
    sqlite3_close(db);
    /* With no own key, nothing is trusted as the workspace's own. */
    db = identity(NULL);
    CHECK(ocd_apppkg_trust_load(db) == 0 && ocd_apppkg_trusted(&by0) == OCD_APPPKG_UNTRUSTED);
    sqlite3_close(db);
    ocd_apppkg_free(&by0); ocd_apppkg_free(&by1); ocd_apppkg_free(&by2); ocd_apppkg_free(&p);
}

/* A delegate key given as an owner or admin gives it: base64 DER, or PEM. */
static void test_key_forms(void) {
    char pub[OCD_EXPORTKEY_PEM], pem[OCD_EXPORTKEY_PEM], a[OCD_EXPORTKEY_FP], b[OCD_EXPORTKEY_FP], b64[200] = "";
    CHECK(ocd_exportkey_public(testpki_leaf_key(3), pub) == 0 && ocd_exportkey_fingerprint(pub, a) == 0);
    /* The PEM's body, unwrapped, is the base64 of the DER. */
    const char *s = strchr(pub, '\n') + 1, *e = strstr(pub, "-----END");
    for (size_t k = 0; s + k < e; k++) if (s[k] != '\n') strncat(b64, s + k, 1);
    CHECK(ocd_apppkg_key_pem(b64, pem) == 0 && ocd_exportkey_fingerprint(pem, b) == 0 && strcmp(a, b) == 0);
    CHECK(ocd_apppkg_key_pem(pub, pem) == 0 && strcmp(pem, pub) == 0);
    CHECK(ocd_apppkg_key_pem("bm90IGEga2V5", pem) != 0 && ocd_apppkg_key_pem("***", pem) != 0 && ocd_apppkg_key_pem("", pem) != 0);
}

/* The app-signing key is made once and kept: the same the next time. */
static void test_app_key(void) {
    sqlite3 *db = identity(NULL);
    char k1[OCD_EXPORTKEY_PEM], k2[OCD_EXPORTKEY_PEM], pub[OCD_EXPORTKEY_PEM];
    CHECK(ocd_appkey_load(db, 0, 0, k1) == -1);                       /* none, and not asked to make one */
    CHECK(ocd_appkey_load(db, 1, 7, k1) == 0 && ocd_exportkey_public(k1, pub) == 0);
    CHECK(ocd_appkey_load(db, 1, 8, k2) == 0 && strcmp(k1, k2) == 0);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT created_at_ms FROM ident.app_key;", -1, &st, NULL);
    CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int64(st, 0) == 7);
    sqlite3_finalize(st);
    /* Not the export key: a key of its own. */
    char ek[OCD_EXPORTKEY_PEM];
    CHECK(ocd_exportkey_load(db, 0, 0, ek) == -1);
    sqlite3_close(db);
}

/* --check-app on a package, and --sign-app signing one in place. */
static void test_cli(void) {
    char dir[256], path[300], outp[300], errp[300], got[1024];
    CHECK(oc_test_mkdtemp("apppkg", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "oncall.tgz");
    oc_test_path(outp, sizeof outp, dir, "out");
    oc_test_path(errp, sizeof errp, dir, "err");
    file f[3];
    uint8_t icon[33];
    int n = base_files(f, icon, 64, 64);
    int src = archive(f, n), dst = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    ssize_t k;
    char buf[4096];
    while ((k = read(src, buf, sizeof buf)) > 0) CHECK(write(dst, buf, (size_t)k) == k);
    close(src); close(dst);
    sqlite3 *db = identity(testpki_leaf_key(0));
    ocd_apppkg_trust_load(db);
    for (int step = 0; step < 3; step++) {
        FILE *out = fopen(outp, "w+"), *err = fopen(errp, "w+");
        int rc = step == 1 ? ocd_apppkg_sign(path, db, 9, out, err) : ocd_apppkg_check(path, step == 2 ? db : NULL, out, err);
        rewind(out); rewind(err);
        size_t a = fread(got, 1, 500, out);
        size_t b = fread(got + a, 1, sizeof got - 1 - a, err);
        got[a + b] = '\0';
        fclose(out); fclose(err);
        if (step == 0) CHECK(rc == 1 && strstr(got, "oncall 0.3.1 (On call), an in-workspace app") &&
                             strstr(got, "refused: it is not signed; sign it with `openchimed --sign-app`"));
        if (step == 1) CHECK(rc == 0 && strstr(got, "oncall 0.3.1 signed by this workspace's app key"));
        if (step == 2) CHECK(rc == 0 && strstr(got, "this workspace's own key"));
    }
    /* Signed by a key the workspace does not trust: sound, but told so. */
    sqlite3_close(db);
    db = identity(testpki_leaf_key(1));
    ocd_apppkg_trust_load(db);
    FILE *out = fopen(outp, "w+"), *err = fopen(errp, "w+");
    CHECK(ocd_apppkg_check(path, db, out, err) == 3);
    rewind(err);
    size_t b = fread(got, 1, sizeof got - 1, err);
    got[b] = '\0';
    CHECK(strstr(got, "a key this workspace does not trust") != NULL);
    fclose(out); fclose(err);
    sqlite3_close(db);
    oc_test_rmtree(dir);
}

/* A package whose manifest has what was taken once and is not brought in now
 * (an email ending at its dot, an address with no host name, a comma after a
 * list's last entry): refused as an upload, by --check-app and by --sign-app,
 * which leaves the file as it was; and read still, as one taken before. */
static void test_brought_in(void) {
#define BEFORE(developer, scopes) \
    "{\"schema\":1,\"id\":\"before\",\"name\":\"Before\",\"description\":\"d\",\"version\":\"1.0.0\"," \
    "\"developer\":{\"name\":\"Me\"," developer "},\"type\":\"external\",\"delivery\":\"socket\",\"scopes\":" scopes "}"
    static const struct { const char *mf, *why; } M[] = {
        { BEFORE("\"email\":\"me@example.\"", "[\"chat:write\"]"), "its manifest is refused: `developer.email` must be an email address" },
        { BEFORE("\"url\":\"https://:443/\"", "[\"chat:write\"]"), "its manifest is refused: `developer.url` must be an https address" },
        { BEFORE("\"email\":\"me@example.org\"", "[\"chat:write\",]"), "its manifest is refused: the manifest is not JSON" },
    };
#undef BEFORE
    char dir[256], path[300], errp[300], got[1024], err[300];
    static uint8_t b[4096], after[4096];
    CHECK(oc_test_mkdtemp("apppkg", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "before.tgz");
    oc_test_path(errp, sizeof errp, dir, "err");
    sqlite3 *db = identity(testpki_leaf_key(0));
    ocd_apppkg p;
    for (size_t i = 0; i < sizeof M / sizeof *M; i++) {
        file f = { "manifest.json", M[i].mf, strlen(M[i].mf) };
        size_t n = bytes_of(archive(&f, 1), b, sizeof b);
        CHECK(ocd_apppkg_read_upload(b, n, &p, err, sizeof err) == -1 && strcmp(err, M[i].why) == 0 && p.n_files == 0);
        CHECK(ocd_apppkg_read_mem(b, n, &p, err, sizeof err) == 0 && strcmp(p.m.id, "before") == 0);
        ocd_apppkg_free(&p);
        FILE *w = fopen(path, "wb");
        CHECK(fwrite(b, 1, n, w) == n);
        fclose(w);
        for (int sign = 0; sign < 2; sign++) {
            FILE *e = fopen(errp, "w+");
            CHECK((sign ? ocd_apppkg_sign(path, db, 9, e, e) : ocd_apppkg_check(path, db, e, e)) == 1);
            rewind(e);
            got[fread(got, 1, sizeof got - 1, e)] = '\0';
            fclose(e);
            CHECK(strstr(got, M[i].why) != NULL);
        }
        CHECK(bytes_of(open(path, O_RDONLY), after, sizeof after) == n && memcmp(after, b, n) == 0);
    }
    sqlite3_close(db);
    oc_test_rmtree(dir);
}

/* A WebAssembly entry: a module that would load is taken; one that imports
 * what no app is offered, or is no module, is refused at install, saying why. */
static void test_wasm_entry(void) {
    static const char MF[] =
        "{\"schema\":1,\"id\":\"pinger\",\"name\":\"Pinger\",\"description\":\"Answers.\",\"version\":\"1.0.0\","
        "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\",\"scopes\":[\"chat:write\"],"
        "\"entry\":\"main.wasm\"}";
    static uint8_t good[1024], wasi[1024];
    wm_spec gs = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    wm_spec ws = { .imports = WM_WASI, .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    size_t gn = wm_build(&gs, good, sizeof good), wn = wm_build(&ws, wasi, sizeof wasi);
    CHECK(gn && wn);
    file f[2] = { { "manifest.json", MF, sizeof MF - 1 }, { "main.wasm", good, gn } };
    ocd_apppkg p;
    char err[300] = "";
    CHECK(read_fd(archive(f, 2), &p, err, sizeof err) == 0);
    if (!err[0]) {
        CHECK(ocd_apppkg_find(&p, "main.wasm") && ocd_apppkg_find(&p, "main.wasm")->len == gn);
        ocd_apppkg_free(&p);
    } else printf("    %s\n", err);
    f[1] = (file){ "main.wasm", wasi, wn };
    CHECK(refused(f, 2, "its module `main.wasm` is refused: the module imports wasi_snapshot_preview1.proc_exit"));
    f[1] = (file){ "main.wasm", MAIN_JS, sizeof MAIN_JS - 1 };
    CHECK(refused(f, 2, "its module `main.wasm` is refused: it is not a WebAssembly module"));
}

/* A Python entry: a source that compiles is taken, without being run; one that
 * does not, or is Python's compiled form, is refused at install, its line named. */
static void test_python_entry(void) {
    static const char MF[] =
        "{\"schema\":1,\"id\":\"pinger\",\"name\":\"Pinger\",\"description\":\"Answers.\",\"version\":\"1.0.0\","
        "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\",\"scopes\":[\"chat:write\"],"
        "\"entry\":\"app/main.py\"}";
    static const char good[] = "@app.command('/ping')\ndef ping(ack):\n    ack('pong')\nwhile True:\n    pass\n";
    static const char bad[] = "@app.command('/ping')\ndef ping(ack)\n    ack('pong')\n";
    static const char compiled[] = "M\x06\x00\x1f\x02\x00\x07main.py";
    file f[2] = { { "manifest.json", MF, sizeof MF - 1 }, { "app/main.py", good, sizeof good - 1 } };
    ocd_apppkg p;
    char err[300] = "";
    CHECK(read_fd(archive(f, 2), &p, err, sizeof err) == 0);
    if (!err[0]) {
        CHECK(ocd_apppkg_find(&p, "app/main.py") && ocd_apppkg_find(&p, "app/main.py")->len == sizeof good - 1);
        ocd_apppkg_free(&p);
    } else printf("    %s\n", err);
    f[1] = (file){ "app/main.py", bad, sizeof bad - 1 };
    CHECK(refused(f, 2, "its `app/main.py` does not compile: SyntaxError: invalid syntax (app/main.py, line 2)"));
    f[1] = (file){ "app/main.py", compiled, sizeof compiled - 1 };
    CHECK(refused(f, 2, "its `app/main.py` does not compile: SyntaxError: invalid syntax (app/main.py, line 1)"));
}

int run_apppkg_tests(void) {
    test_reads_package();
    test_refuses();
    test_wasm_entry();
    test_python_entry();
    test_signature();
    test_trust();
    test_key_forms();
    test_app_key();
    test_cli();
    test_brought_in();
    return failures;
}
