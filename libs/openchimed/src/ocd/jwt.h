/*
 * OpenChime ES256 JWT verification (AUTH.md §3.3, §8.3) — the daemon's OIDC
 * trust anchor. The daemon never speaks OIDC to providers; it verifies ONE JWT
 * minted by the maintainer's central service against a pinned SET of public
 * keys, pinning both the keys and the algorithm (alg=ES256) to close JWT's
 * classic footguns. The token's `kid` is the signing key's RFC 7638 thumbprint
 * and chooses among the pinned keys; nothing is ever fetched.
 *
 * This is a once-per-login path, so it may allocate a little and parse JSON
 * (via vendored jsmn) — unlike the JSON-free message path (ARCH-6).
 */

#ifndef OCD_JWT_H
#define OCD_JWT_H

#include <mbedtls/pk.h>

#include <stddef.h>
#include <stdint.h>

#define OCD_JWT_MAX_FIELD 256   /* per-claim bound; a longer claim is REFUSED */
#define OCD_JWT_MAX_SHORT 64    /* idp / nonce / jti */
#define OCD_JWT_THUMBPRINT_LEN 43   /* base64url(SHA-256), unpadded */
#define OCD_JWT_MAX_LIFETIME_SECS 300u   /* exp - iat ceiling (AUTH.md §8.3) */

/* Validated identity claims (AUTH.md §8.3). Strings are NUL-terminated and
 * JSON-unescaped; an absent optional claim is the empty string. */
typedef struct {
    char     sub[OCD_JWT_MAX_FIELD];    /* "<provider issuer>|<subject>" */
    char     email[OCD_JWT_MAX_FIELD];
    char     name[OCD_JWT_MAX_FIELD];
    char     iss[OCD_JWT_MAX_FIELD];    /* the central service */
    char     aud[OCD_JWT_MAX_FIELD];    /* this workspace's id */
    char     tenant[OCD_JWT_MAX_FIELD]; /* the provider's organization; "" if personal */
    char     idp[OCD_JWT_MAX_SHORT];    /* which provider vouched: google, microsoft */
    char     nonce[OCD_JWT_MAX_SHORT];  /* base64url(SHA-256(client verifier)) */
    char     jti[OCD_JWT_MAX_SHORT];    /* single-use id; the caller keeps the set */
    int      email_verified;           /* 1 only when the token says true */
    uint64_t exp;                      /* seconds since epoch */
    uint64_t iat;
    uint64_t nbf;                      /* 0 if absent */
} ocd_jwt_claims;

typedef enum {
    OCD_JWT_OK          = 0,
    OCD_JWT_E_FORMAT    = -1,  /* not three base64url segments / unparseable JSON */
    OCD_JWT_E_ALG       = -2,  /* header alg != ES256 */
    OCD_JWT_E_SIGNATURE = -3,  /* signature does not verify against the pinned key */
    OCD_JWT_E_CLAIMS    = -4,  /* iss/aud mismatch; a required claim missing,
                               * over-long or malformed; lifetime over the ceiling */
    OCD_JWT_E_EXPIRED   = -5,  /* exp in the past, or nbf/iat in the future */
    OCD_JWT_E_KEY       = -6,  /* no pinned EC P-256 key has the token's kid */
    OCD_JWT_E_INTERNAL  = -7
} ocd_jwt_result;

/*
 * Verify a compact JWS (`token`, length `tlen`) against the pinned ES256 public
 * keys. Pins alg=ES256, picks the key whose thumbprint is the header's `kid`
 * (an absent or unknown kid is refused), verifies the signature, then requires
 * iss==`want_iss` and aud==`want_aud` (each if non-NULL); sub, nonce, jti, iat
 * and exp present; exp in the future and iat/nbf not (small leeway); and
 * exp - iat within OCD_JWT_MAX_LIFETIME_SECS. On OCD_JWT_OK, `out` holds the
 * validated claims. Single use of `jti` and the nonce's verifier are the
 * caller's to check — this function holds no state.
 *
 * `pubkeys_pem` is one or more PEM SubjectPublicKeyInfo blocks, concatenated;
 * `pem_len` MUST include the trailing NUL byte.
 */
ocd_jwt_result ocd_jwt_verify(const char *token, size_t tlen,
                            const char *pubkeys_pem, size_t pem_len,
                            const char *want_iss, const char *want_aud,
                            uint64_t now_secs, ocd_jwt_claims *out);

/* A demo invitation (AUTH.md §8.12): central's signed word that one
 * visitor may make one member account on a demo workspace. Header typ
 * OCD_JWT_DEMO_INVITE_TYP, so it can never pass as a sign-in token (which has
 * sub and nonce, and lives five minutes) nor a sign-in token as one. */
#define OCD_JWT_DEMO_INVITE_TYP      "oc-demo-invite+jwt"
#define OCD_JWT_DEMO_INVITE_MAX_SECS 900u   /* exp - iat ceiling: fifteen minutes */

typedef struct {
    char     iss[OCD_JWT_MAX_FIELD];
    char     aud[OCD_JWT_MAX_FIELD];
    char     jti[OCD_JWT_MAX_SHORT];    /* single-use id; the caller keeps the set */
    char     role[16];                 /* "member": the only role one may give */
    uint64_t exp, iat;
} ocd_jwt_invite;

/* Verify a demo invitation as ocd_jwt_verify does a sign-in token -- ES256, the
 * pinned keys by `kid`, iss and aud -- but requiring the demo typ, iss, aud,
 * jti, role "member", iat and exp, exp in the future and a life of at most
 * OCD_JWT_DEMO_INVITE_MAX_SECS. */
ocd_jwt_result ocd_jwt_verify_demo_invite(const char *token, size_t tlen,
                                        const char *pubkeys_pem, size_t pem_len,
                                        const char *want_iss, const char *want_aud,
                                        uint64_t now_secs, ocd_jwt_invite *out);

/* RFC 7638 thumbprint of one PEM EC P-256 public key, as unpadded base64url
 * into `out` (OCD_JWT_THUMBPRINT_LEN + 1 bytes). `pem_len` includes the NUL.
 * Returns 0, or -1 if the key is not an EC P-256 public key. */
int ocd_jwt_key_thumbprint(const char *pubkey_pem, size_t pem_len,
                          char out[OCD_JWT_THUMBPRINT_LEN + 1]);

/* 1 if `nonce` is base64url(SHA-256(verifier)) — the proof that whoever
 * presents a token is the client that asked for it (AUTH.md §8.2). */
int ocd_jwt_nonce_matches(const char *nonce, const uint8_t *verifier, size_t verifier_len);

/* The canonical JWK of an EC P-256 key (RFC 7638 §3.2) into `out`; its length,
 * or -1 if the key is not P-256 or `cap` is too small. */
int ocd_jwk_p256(mbedtls_pk_context *pk, char *out, size_t cap);
/* RFC 7638 thumbprint of a parsed EC P-256 key, as ocd_jwt_key_thumbprint. */
int ocd_jwk_thumbprint(mbedtls_pk_context *pk, char out[OCD_JWT_THUMBPRINT_LEN + 1]);

/* The JWS ES256 signature (RFC 7518 §3.4) of `input`/`len` by the P-256 key
 * `pk`: SHA-256, ECDSA, and the DER signature as raw r || s, base64url into
 * `sig64` (OCD_JWS_SIG64_LEN + 1 bytes). `rng` is mbedTLS's shape. Returns 0. */
#define OCD_JWS_SIG64_LEN 86
int ocd_jws_es256_sign(mbedtls_pk_context *pk, int (*rng)(void *, unsigned char *, size_t), void *rng_ctx,
                      const char *input, size_t len, char sig64[OCD_JWS_SIG64_LEN + 1]);

/* base64url (RFC 4648 §5, no padding) of `n` bytes into `out`, which needs
 * room for 4 * ((n + 2) / 3) + 1; the length written. */
size_t ocd_base64url_encode(const uint8_t *in, size_t n, char *out);

/* base64url (RFC 4648 §5, no padding) decode. Returns the decoded byte count,
 * or -1 on an invalid character or insufficient `out_cap`. */
long ocd_base64url_decode(const char *in, size_t inlen, uint8_t *out, size_t out_cap);

#endif /* OCD_JWT_H */
