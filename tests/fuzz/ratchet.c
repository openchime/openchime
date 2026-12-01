/* Harness: a private DM's Double Ratchet (shared/ratchet.c), receiving as Bob
 * from a state made from fixed keys, as the handshake would leave it. The input
 * is up to eight messages (oc_fuzz_split), each a header (its first
 * OC_RATCHET_HEADERLEN bytes) and the ciphertext after it, decrypted in turn on
 * the one state. The ratchet's fresh key on a change of speaker is drawn as in
 * production: it is made only after a message has authenticated, and nothing
 * checked here depends on its value.
 *
 * What must hold: a decryption writes within the buffer it is given; a failed
 * one leaves the whole state byte for byte as it was and the plaintext zeroed. */

#include "fuzz.h"
#include "e2e_hpke.h"
#include "e2e_keys.h"
#include "ratchet.h"

#include <stdlib.h>
#include <string.h>

#define H "ratchet"
#define MESSAGES 8

int oc_fuzz_ratchet(const uint8_t *data, size_t len) {
    static uint8_t bob_pk[OC_RATCHET_KEYLEN];
    static int ready;
    if (!ready) {
        if (oc_x25519_public(OC_FZ_BOB_SK, bob_pk) != 0) OC_FUZZ_BROKEN(H, "the fixed key made no public key");
        ready = 1;
    }
    static oc_ratchet r, before;
    if (oc_ratchet_init_bob(&r, OC_FZ_RK, OC_FZ_BOB_SK, bob_pk, OC_FZ_AD) != 0)
        OC_FUZZ_BROKEN(H, "Bob's state was not made from the fixed keys");
    char *buf = malloc(len + MESSAGES);
    if (!buf) return 0;
    const char *p[MESSAGES];
    size_t pl[MESSAGES];
    oc_fuzz_split(data, len, MESSAGES, buf, p, pl);

    for (int i = 0; i < MESSAGES; i++) {
        if (pl[i] < OC_RATCHET_HEADERLEN + OC_RATCHET_TAGLEN) continue;
        const uint8_t *hdr = (const uint8_t *)p[i];
        const uint8_t *ct = hdr + OC_RATCHET_HEADERLEN;
        size_t ct_len = pl[i] - OC_RATCHET_HEADERLEN;
        size_t n = ct_len - OC_RATCHET_TAGLEN;   /* exact, so a write past it is the sanitizer's to see */
        uint8_t *pt = malloc(n ? n : 1);
        if (!pt) break;
        memset(pt, 0xA5, n);
        memcpy(&before, &r, sizeof r);   /* padding included: compared as bytes */
        if (oc_ratchet_decrypt(&r, hdr, ct, ct_len, pt) != 0) {
            if (memcmp(&before, &r, sizeof r) != 0) OC_FUZZ_BROKEN(H, "a failed decryption changed the state");
            for (size_t k = 0; k < n; k++)
                if (pt[k]) OC_FUZZ_BROKEN(H, "a failed decryption left plaintext behind");
        }
        free(pt);
    }
    oc_ratchet_wipe(&r);
    oc_ratchet_wipe(&before);
    free(buf);
    return 0;
}
