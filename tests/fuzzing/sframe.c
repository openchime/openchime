/* Harness: a call's SFrame packets (libs/occrypt/src/ocx/sframe.c, RFC 9605), as another
 * device would send them. The input is four parts (oc_fuzz_split): bytes read as
 * a header; the metadata and the packet decrypted under one fixed key; and a run
 * of counters (eight bytes each, big-endian) put through the replay window.
 *
 * What must hold: a header that decodes re-encodes to the same bytes, and says
 * a length within its input; a decryption writes within the buffer it is given;
 * and a counter marked in the window is refused afterwards. */

#include "fuzz.h"
#include "e2e_keys.h"
#include "ocx/sframe.h"

#include <stdlib.h>
#include <string.h>

#define H "sframe"

int oc_fuzz_sframe(const uint8_t *data, size_t len) {
    char *buf = malloc(len + 4);
    if (!buf) return 0;
    const char *p[4];
    size_t pl[4];
    oc_fuzz_split(data, len, 4, buf, p, pl);

    uint64_t kid = 0, ctr = 0;
    size_t hl = 0;
    if (ocx_sframe_header_decode((const uint8_t *)p[0], pl[0], &kid, &ctr, &hl) == 0) {
        if (hl == 0 || hl > pl[0] || hl > OCX_SFRAME_HDR_MAX) OC_FUZZ_BROKEN(H, "a header's length outside its input");
        uint8_t again[OCX_SFRAME_HDR_MAX];
        if (ocx_sframe_header_encode(kid, ctr, again) != hl || memcmp(again, p[0], hl) != 0)
            OC_FUZZ_BROKEN(H, "a decoded header does not encode to the same bytes");
    }

    static ocx_sframe_key k;
    if (!k.ready && ocx_sframe_key_init(&k, OC_FZ_SFRAME_KID, OC_FZ_SFRAME_BASE, sizeof OC_FZ_SFRAME_BASE) != 0)
        OC_FUZZ_BROKEN(H, "the fixed key did not derive");
    size_t cap = pl[2];                     /* exact, so a write past it is the sanitizer's to see */
    uint8_t *pt = malloc(cap ? cap : 1);
    size_t pt_len = 0;
    if (pt && ocx_sframe_decrypt(&k, (const uint8_t *)p[1], pl[1], (const uint8_t *)p[2], pl[2],
                                pt, cap, &pt_len, &ctr) == 0 && pt_len > cap)
        OC_FUZZ_BROKEN(H, "a decryption longer than its buffer");
    free(pt);

    ocx_sframe_replay w;
    memset(&w, 0, sizeof w);
    const uint8_t *c = (const uint8_t *)p[3];
    for (size_t at = 0; at + 8 <= pl[3]; at += 8) {
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v = v << 8 | c[at + i];
        if (!ocx_sframe_replay_ok(&w, v)) continue;
        ocx_sframe_replay_mark(&w, v);
        if (ocx_sframe_replay_ok(&w, v)) OC_FUZZ_BROKEN(H, "a counter marked in the window is accepted again");
    }
    free(buf);
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_sframe(data, size); }
