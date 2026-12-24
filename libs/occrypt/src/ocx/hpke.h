/*
 * HPKE (RFC 9180): Auth mode, for carrying a call's media keys from one device
 * to another (ARCH-113, CALLS.md §5), and Base mode, for the mail central
 * encrypts to a workspace (ARCH-140, EMAIL.md). One suite only:
 * DHKEM(X25519, HKDF-SHA256), HKDF-SHA256, AES-128-GCM — kem 0x0020, kdf 0x0001,
 * aead 0x0001 — and the single-shot form: one message per sealing, sequence 0.
 *
 * Auth mode authenticates the sender's static key as well as encrypting to the
 * receiver's, so opening succeeds only with the key of the device the roster says
 * sent it. That is what lets a call do without a signature scheme.
 *
 * Over mbedTLS, which both builds already vendor. Secrets are wiped before return.
 */

#ifndef OCX_HPKE_H
#define OCX_HPKE_H

#include <stddef.h>
#include <stdint.h>

#define OCX_X25519_LEN    32u   /* a private key, a public key, an `enc` */
#define OCX_HPKE_TAG_LEN  16u   /* AES-128-GCM's tag, appended to the ciphertext */

/* Fill `buf` from the operating system's entropy through mbedTLS's CTR-DRBG.
 * 0 on success. There is no fallback: a key made from anything weaker is worse
 * than no call. */
int ocx_e2e_random(void *buf, size_t n);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness and test builds: the seed's bytes when one is set (ocs/random.h). */
int ocx_e2e_random_harness(const char *who, void *buf, size_t n);
#define ocx_e2e_random(buf, n) ocx_e2e_random_harness(__func__, (buf), (n))
#endif

/* A fresh X25519 key pair; 0 on success. */
int ocx_x25519_keypair(uint8_t sk[OCX_X25519_LEN], uint8_t pk[OCX_X25519_LEN]);
/* The public key of `sk`; 0 on success. */
int ocx_x25519_public(const uint8_t sk[OCX_X25519_LEN], uint8_t pk[OCX_X25519_LEN]);
/* The shared secret X25519(sk, pk); 0 on success. A small-order `pk`, whose
 * secret would be all zeros, fails (the private DM's Noise handshake and ratchet,
 * PRIVATE-DM.md, as well as HPKE). */
int ocx_x25519(const uint8_t sk[OCX_X25519_LEN], const uint8_t pk[OCX_X25519_LEN], uint8_t out[OCX_X25519_LEN]);

/* Seal `pt` to the receiver `pk_r`, authenticated as the holder of `sk_s`.
 * Writes the 32-byte encapsulated key to `enc` and pt_len + OCX_HPKE_TAG_LEN bytes
 * to `ct`. 0 on success. */
int ocx_hpke_seal_auth(const uint8_t pk_r[OCX_X25519_LEN], const uint8_t sk_s[OCX_X25519_LEN],
                      const uint8_t *info, size_t info_len,
                      const uint8_t *aad, size_t aad_len,
                      const uint8_t *pt, size_t pt_len,
                      uint8_t enc[OCX_X25519_LEN], uint8_t *ct);

/* Open what ocx_hpke_seal_auth sealed: the receiver's `sk_r`, the sender's public
 * `pk_s`. Writes ct_len - OCX_HPKE_TAG_LEN bytes to `pt`. 0 on success; anything
 * else — a wrong key, another sender, altered bytes, a different info or aad —
 * fails, and `pt` is zeroed. */
int ocx_hpke_open_auth(const uint8_t enc[OCX_X25519_LEN], const uint8_t sk_r[OCX_X25519_LEN],
                      const uint8_t pk_s[OCX_X25519_LEN],
                      const uint8_t *info, size_t info_len,
                      const uint8_t *aad, size_t aad_len,
                      const uint8_t *ct, size_t ct_len, uint8_t *pt);

/* ocx_hpke_seal_auth with the ephemeral key given rather than made: the RFC's test
 * vectors fix it. Nothing but a test has a reason to call this. */
int ocx_hpke_seal_auth_with(const uint8_t sk_e[OCX_X25519_LEN],
                           const uint8_t pk_r[OCX_X25519_LEN], const uint8_t sk_s[OCX_X25519_LEN],
                           const uint8_t *info, size_t info_len,
                           const uint8_t *aad, size_t aad_len,
                           const uint8_t *pt, size_t pt_len,
                           uint8_t enc[OCX_X25519_LEN], uint8_t *ct);

/* Base mode: sealed to the receiver `pk_r` by anyone, so opening says nothing of
 * who sealed it. As the two above otherwise. */
int ocx_hpke_seal_base(const uint8_t pk_r[OCX_X25519_LEN], const uint8_t *info, size_t info_len, const uint8_t *aad, size_t aad_len,
                       const uint8_t *pt, size_t pt_len, uint8_t enc[OCX_X25519_LEN], uint8_t *ct);
int ocx_hpke_open_base(const uint8_t enc[OCX_X25519_LEN], const uint8_t sk_r[OCX_X25519_LEN], const uint8_t *info, size_t info_len,
                       const uint8_t *aad, size_t aad_len, const uint8_t *ct, size_t ct_len, uint8_t *pt);
/* With the ephemeral key given: for the RFC's vector. */
int ocx_hpke_seal_base_with(const uint8_t sk_e[OCX_X25519_LEN], const uint8_t pk_r[OCX_X25519_LEN], const uint8_t *info, size_t info_len,
                            const uint8_t *aad, size_t aad_len, const uint8_t *pt, size_t pt_len, uint8_t enc[OCX_X25519_LEN], uint8_t *ct);

/* Zero `n` bytes at `p` in a way the compiler may not remove. */
void ocx_e2e_wipe(void *p, size_t n);

#endif /* OCX_HPKE_H */
