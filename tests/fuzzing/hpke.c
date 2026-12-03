/* Harness: a call's sealed media key (libs/occrypt/src/ocx/hpke.c, RFC 9180 Auth mode),
 * opened as the receiving device opens one, with fixed receiver and sender keys.
 * The input is four parts (oc_fuzz_split): the encapsulated key (`enc`, used
 * only when it is 32 bytes), the info, the aad and the ciphertext.
 *
 * What must hold: an opening writes within the buffer it is given; a failed one
 * leaves that buffer zeroed; and nothing opens under a sender other than the
 * one the receiver names. */

#include "fuzz.h"
#include "ocx/hpke.h"
#include "e2e_keys.h"

#include <stdlib.h>
#include <string.h>

#define H "hpke"

int oc_fuzz_hpke(const uint8_t *data, size_t len) {
    static uint8_t pk_s[OCX_X25519_LEN], pk_other[OCX_X25519_LEN];
    static int ready;
    if (!ready) {
        if (ocx_x25519_public(OC_FZ_HPKE_S, pk_s) != 0 || ocx_x25519_public(OC_FZ_HPKE_E, pk_other) != 0)
            OC_FUZZ_BROKEN(H, "the fixed keys did not make public keys");
        ready = 1;
    }
    char *buf = malloc(len + 4);
    if (!buf) return 0;
    const char *p[4];
    size_t pl[4];
    oc_fuzz_split(data, len, 4, buf, p, pl);
    if (pl[0] != OCX_X25519_LEN || pl[3] < OCX_HPKE_TAG_LEN) { free(buf); return 0; }

    size_t n = pl[3] - OCX_HPKE_TAG_LEN;       /* exact, so a write past it is the sanitizer's to see */
    uint8_t *pt = malloc(n ? n : 1);
    if (!pt) { free(buf); return 0; }
    memset(pt, 0xA5, n);
    int rc = ocx_hpke_open_auth((const uint8_t *)p[0], OC_FZ_HPKE_R, pk_s, (const uint8_t *)p[1], pl[1],
                               (const uint8_t *)p[2], pl[2], (const uint8_t *)p[3], pl[3], pt);
    if (rc != 0)
        for (size_t i = 0; i < n; i++)
            if (pt[i]) OC_FUZZ_BROKEN(H, "a failed opening left plaintext behind");
    /* The same bytes, claimed by another sender: never opened. */
    if (rc == 0 && ocx_hpke_open_auth((const uint8_t *)p[0], OC_FZ_HPKE_R, pk_other, (const uint8_t *)p[1], pl[1],
                                     (const uint8_t *)p[2], pl[2], (const uint8_t *)p[3], pl[3], pt) == 0)
        OC_FUZZ_BROKEN(H, "a sealed key opened under another sender");
    free(pt);
    free(buf);
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_hpke(data, size); }
