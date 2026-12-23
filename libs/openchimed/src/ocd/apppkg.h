/*
 * App packages (docs/details/APPS.md §8): what a developer hands the daemon to
 * install, the signature it carries, and the keys the daemon trusts.
 *
 * A package is a .tar.gz (tgz.h) holding `manifest.json` (ocw/manifest.h), the
 * icon it names, and for an in-workspace app its code: JavaScript, Python, which
 * must compile, or a WebAssembly module, which must load; and, once signed,
 * `signer.pem` (the signer's public key) and `signature`. What is signed is the
 * package's listing: a fixed first line, then for each other file, in byte
 * order of their names, its SHA-256 in hex, its size and its name. So a file
 * added, removed, renamed or changed breaks the signature, and the archive's
 * own bytes (its compression, its order) do not matter. The signature is ECDSA
 * on P-256 over SHA-256, as a workspace export's is (exportkey.h).
 *
 * The daemon trusts two kinds of key: the workspace's own app-signing key,
 * kept in its identity (`ident.app_key`, made at the writer's first start),
 * with which `openchimed --sign-app` signs on the host; and delegate keys an
 * owner or admin adds for a build system's packages (`ident.app_delegate_key`).
 * Adding one is audited, and it is trusted only from the next start: the
 * trust set is read once, at start (ocd_apppkg_trust_load).
 */
#ifndef OCD_APPPKG_H
#define OCD_APPPKG_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sqlite3.h>

#include "ocd/exportkey.h"
#include "ocw/manifest.h"

#define OCD_APPPKG_MAX_BYTES   (32u << 20)    /* all of a package's files, unpacked */
#define OCD_APPPKG_MAX_FILES   256
#define OCD_APPPKG_ICON_MAX_PX 512
#define OCD_APPPKG_MANIFEST    "manifest.json"
#define OCD_APPPKG_SIGNER      "signer.pem"
#define OCD_APPPKG_SIGNATURE   "signature"
#define OCD_APPPKG_LISTING_V1  "openchime-app-package 1\n"
#define OCD_APPKEY_B64_MAX     200             /* a P-256 public key's DER, in base64 */

typedef struct {
    char     name[100];
    uint8_t *data;
    size_t   len;
    uint8_t  sha256[32];
} ocd_apppkg_file;

typedef struct {
    ocw_manifest     m;
    ocd_apppkg_file *files;            /* every file but the signature's two, by name */
    int              n_files;
    int              is_signed;
    char             signer[OCD_EXPORTKEY_PEM];       /* the signer's public key, PEM */
    char             fingerprint[OCD_EXPORTKEY_FP];   /* the signer's */
    uint8_t          digest[32];       /* the SHA-256 of the listing: the package's identity */
    uint64_t         bytes;            /* all of its files, unpacked */
} ocd_apppkg;

/* What signs a package as trusted, at this start. */
enum { OCD_APPPKG_UNTRUSTED = 0, OCD_APPPKG_OWN = 1, OCD_APPPKG_DELEGATE = 2 };

/* Read and check the package in `fd` (from where it is): one whole archive;
 * no file twice, none over the limits; a valid manifest; the icon it names,
 * a square PNG no larger than 512 pixels; for an in-workspace app the entry;
 * for an external app nothing but the manifest and its icon; and, if it is
 * signed, a signature its own signer's key verifies. 0, or -1 with why in
 * `err` and `p` empty. Whether its signer is trusted is ocd_apppkg_trusted's. */
int  ocd_apppkg_read(int fd, ocd_apppkg *p, char *err, size_t errcap);
/* The same, of `len` bytes in memory: a package taken already (an upload that
 * is waiting), its manifest read as one stored (ocw_manifest_parse). */
int  ocd_apppkg_read_mem(const void *bytes, size_t len, ocd_apppkg *p, char *err, size_t errcap);
/* The same, of a package being brought in (an upload, --check-app,
 * --sign-app): its manifest is held to the whole schema (ocw_manifest_check). */
int  ocd_apppkg_read_upload(const void *bytes, size_t len, ocd_apppkg *p, char *err, size_t errcap);
void ocd_apppkg_free(ocd_apppkg *p);
const ocd_apppkg_file *ocd_apppkg_find(const ocd_apppkg *p, const char *name);

/* Write `p`'s files to `fd` as a package signed with `key_pem`, replacing any
 * signature it had. 0, or -1 with why in `err`. */
int  ocd_apppkg_write_signed(int fd, const ocd_apppkg *p, const char *key_pem, char *err, size_t errcap);

/* The trust set, read at start: the workspace's own app-signing key and the
 * delegate keys recorded then. Replaces what was there. 0, or -1 when the
 * identity cannot be read. */
int  ocd_apppkg_trust_load(sqlite3 *db);
/* OCD_APPPKG_OWN or _DELEGATE when a signed `p`'s signer is in the trust set
 * as it was read at start; OCD_APPPKG_UNTRUSTED otherwise. */
int  ocd_apppkg_trusted(const ocd_apppkg *p);

/* The workspace's app-signing key from the identity attached to `db` as
 * `ident`; with `make`, made and kept the first time. 0, or -1. The caller
 * wipes `pem`. */
int  ocd_appkey_load(sqlite3 *db, int make, uint64_t now_ms, char pem[OCD_EXPORTKEY_PEM]);

/* `key` -- a P-256 public key's DER in base64, or its PEM -- as PEM. 0, or -1. */
int  ocd_apppkg_key_pem(const char *key, char pem[OCD_EXPORTKEY_PEM]);
#ifdef OC_TEST_SEAMS
/* Tests: the key whose private half is `key_pem` trusted as a delegate's,
 * until the next ocd_apppkg_trust_load. 0, or -1. */
int  ocd_apppkg_seam_trust(const char *key_pem);
#endif
/* Whether a delegate key's fingerprint was in the trust set read at start. */
int  ocd_apppkg_trusted_fp(const char *fp);
/* A delegate key, as it is listed (dbwriter's app jobs). */
typedef struct ocd_apppkg_delegate { char fingerprint[OCD_EXPORTKEY_FP]; uint64_t added_ms; int trusted; } ocd_apppkg_delegate;
/* The identity's tables for app keys, made where they are not. */
int  ocd_apppkg_tables(sqlite3 *db);

/* `openchimed --check-app PATH`: the manifest, or the package, at PATH checked
 * as an install would check it, and whose signature it carries. What it is is
 * written to `out`, a refusal with its reason to `err`. 0 when it would be
 * accepted (a package: signed by this workspace's own key or a delegate it
 * trusts now; with no identity to ask, sound and signed), 1 when refused, 2
 * when it cannot be read, 3 for a sound package signed by a key this
 * workspace does not trust. `db` is the identity's, NULL when there is none. */
int  ocd_apppkg_check(const char *path, sqlite3 *db, FILE *out, FILE *err);
int  ocd_apppkg_check_cli(const char *path, FILE *out, FILE *err);

/* `openchimed --sign-app PATH`: the package at PATH signed with this
 * workspace's app-signing key, in place. 0, or 1 with why on `err`. `db` is
 * the identity's (attached as `ident`). */
int  ocd_apppkg_sign(const char *path, sqlite3 *db, uint64_t now_ms, FILE *out, FILE *err);
int  ocd_apppkg_sign_cli(const char *path);

#endif /* OCD_APPPKG_H */
