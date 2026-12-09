/* The person's own devices, as the driver plays them (docs/details/TESTING.md
 * §2.2c): the passkey authenticator in their browser and the authenticator
 * app on their phone, for the daemon's sign-in pages (OPENCHIME_MFA).
 *
 *   - A passkey: a P-256 key the authenticator holds (wa_fixture.h). Asked to
 *     register, it answers the page's challenge with the form's pk_cd and
 *     pk_att (clientDataJSON and a "none" attestation, base64url); asked to
 *     sign in, with pk_cred, pk_cd, pk_ad and pk_sig. Each use counts up, as
 *     an authenticator's counter does; a clone's does not (stub_passkey_clone).
 *   - A two-step code: the six digits RFC 6238 gives for the setup key the
 *     page showed (base32) at the daemon's time, as the phone's app shows them.
 *
 * Header-only. */
#ifndef OC_NIGHTLY_STUBAUTH_H
#define OC_NIGHTLY_STUBAUTH_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "issuer.h"        /* oc_b64url_encode */
#include "wa_fixture.h"
#include "ocd/totp.h"

typedef struct { wa_key k; } stub_passkey;

/* A new authenticator key, told apart by `id_byte`. 0 or -1. */
static inline int stub_passkey_new(stub_passkey *p, uint8_t id_byte) { return wa_key_new(&p->k, id_byte); }
static inline void stub_passkey_free(stub_passkey *p) { wa_key_free(&p->k); }

/* Its counter back where it was `back` uses ago: what a cloned key presents. */
static inline void stub_passkey_clone(stub_passkey *p, uint32_t back) { p->k.count = p->k.count > back ? p->k.count - back : 0; }

/* The registration the page asked for with `challenge` (base64url) on
 * `origin` for `rp_id`: the form's fields as "pk_cd=...&pk_att=...". */
static inline int stub_passkey_register(stub_passkey *p, const char *challenge, const char *origin, const char *rp_id,
                                        char *form, size_t cap) {
    uint8_t auth[512], att[1024];
    char cd[1024], cd64[1400], att64[1400];
    size_t al = wa_auth(&p->k, rp_id, 0x45, 1, auth);          /* UP, UV, AT */
    size_t cl = wa_client(cd, sizeof cd, "webauthn.create", challenge, origin);
    size_t tl = wa_attestation(auth, al, att);
    oc_b64url_encode((const uint8_t *)cd, cl, cd64);
    oc_b64url_encode(att, tl, att64);
    int n = snprintf(form, cap, "pk_cd=%s&pk_att=%s", cd64, att64);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* A sign-in with it, the page's `challenge`: "pk_cred=...&pk_cd=...&pk_ad=...&pk_sig=...". */
static inline int stub_passkey_assert(stub_passkey *p, const char *challenge, const char *origin, const char *rp_id,
                                      char *form, size_t cap) {
    p->k.count++;
    uint8_t auth[64], sig[160];
    char cd[1024], cd64[1400], ad64[128], sig64[256], id64[64];
    size_t al = wa_auth(&p->k, rp_id, 0x05, 0, auth);          /* UP, UV */
    size_t cl = wa_client(cd, sizeof cd, "webauthn.get", challenge, origin);
    size_t sl = wa_sign(&p->k, auth, al, cd, cl, sig, sizeof sig);
    if (!sl) return -1;
    oc_b64url_encode((const uint8_t *)cd, cl, cd64);
    oc_b64url_encode(auth, al, ad64);
    oc_b64url_encode(sig, sl, sig64);
    oc_b64url_encode(p->k.id, sizeof p->k.id, id64);
    int n = snprintf(form, cap, "pk_cred=%s&pk_cd=%s&pk_ad=%s&pk_sig=%s", id64, cd64, ad64, sig64);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* RFC 4648 base32 (what a setup key is shown in) to bytes: their count, or -1. */
static inline int stub_base32_decode(const char *in, uint8_t *out, size_t cap) {
    uint32_t buf = 0;
    int bits = 0;
    size_t o = 0;
    for (const char *p = in; *p; p++) {
        int v;
        if (*p >= 'A' && *p <= 'Z') v = *p - 'A';
        else if (*p >= 'a' && *p <= 'z') v = *p - 'a';
        else if (*p >= '2' && *p <= '7') v = *p - '2' + 26;
        else if (*p == ' ' || *p == '=' || *p == '-') continue;
        else return -1;
        buf = buf << 5 | (uint32_t)v;
        bits += 5;
        if (bits >= 8) {
            if (o == cap) return -1;
            out[o++] = (uint8_t)(buf >> (bits - 8));
            bits -= 8;
        }
    }
    return (int)o;
}

/* The six digits the phone's app shows for `setup_key` at `wall_ms` (the
 * daemon's clock), into `out` (7 bytes). 0 or -1. */
static inline int stub_totp(const char *setup_key, uint64_t wall_ms, char out[7]) {
    uint8_t secret[64];
    int n = stub_base32_decode(setup_key, secret, sizeof secret);
    if (n <= 0) return -1;
    uint32_t code = ocd_totp_code(secret, (size_t)n, wall_ms / 1000u / OCD_TOTP_STEP_S);
    snprintf(out, 7, "%06u", (unsigned)code);
    return 0;
}

#endif /* OC_NIGHTLY_STUBAUTH_H */
