#ifndef OCD_EXPORTKEY_H
#define OCD_EXPORTKEY_H

/* The key a workspace's exports are signed with (EXPORT.md §3), and nothing else is:
 * ECDSA on P-256 over SHA-256. It is the box's, in its identity (ARCH-66b). */

#include <stddef.h>
#include <stdint.h>
#include <sqlite3.h>

#define OCD_EXPORTKEY_PEM 512
#define OCD_EXPORTKEY_SIG 80
#define OCD_EXPORTKEY_FP  40            /* "0A1B-..." eight groups, and the NUL */

/* The box's key, from the identity attached to `db` as `ident`: 0, or -1 when it has
 * none. With `make`, one is made and kept there the first time. The caller wipes `pem`. */
int ocd_exportkey_load(sqlite3 *db, int make, uint64_t now_ms, char pem[OCD_EXPORTKEY_PEM]);

/* A new P-256 private key, PEM. 0, or -1. The caller wipes `pem`. Also the
 * app-signing key's (apppkg.h), which is made the same way and kept apart. */
int ocd_exportkey_generate(char pem[OCD_EXPORTKEY_PEM]);
int ocd_exportkey_public(const char *pem, char pub[OCD_EXPORTKEY_PEM]);
/* The signature of `n` bytes at `p`, DER. 0, or -1. */
int ocd_exportkey_sign(const char *pem, const void *p, size_t n, uint8_t sig[OCD_EXPORTKEY_SIG], size_t *len);
/* 1 when `sig` is `pub`'s of those bytes. */
int ocd_exportkey_verify(const char *pub, const void *p, size_t n, const uint8_t *sig, size_t len);
/* What people compare: the first half of the SHA-256 of the public key's DER. 0, or -1
 * for what is no such key. */
int ocd_exportkey_fingerprint(const char *pub, char fp[OCD_EXPORTKEY_FP]);
/* 1 when `typed` is `fp`, however it was spaced or cased. */
int ocd_exportkey_same(const char *typed, const char *fp);

#endif /* OCD_EXPORTKEY_H */
