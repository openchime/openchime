/* Harness: a private DM's Noise handshake (libs/occrypt/src/ocx/noise.c), each side played
 * from fixed static keys and fixed ephemerals against messages the other side
 * would send. The input is five parts (oc_fuzz_split):
 *
 *   0  the first message, read by a responder;
 *   1  the third message, read by that responder after it wrote its reply;
 *   2  the second message, read by an initiator after it wrote the first;
 *   3  a transport message, decrypted by the responder once it has split;
 *   4  a transport message, decrypted by the initiator once it has split.
 *
 * Fixed on both sides, a real handshake's messages are the same every time, so
 * a seed made from one (tools/nightly/seeds.c) carries the fuzzer past the
 * authentication into the split and the transport.
 *
 * What must hold: every length a call reports stays within the buffer it was
 * given; a handshake both sides completed splits; and a failed transport
 * decryption leaves the counter where it was and the plaintext zeroed. */

#include "fuzz.h"
#include "e2e_keys.h"
#include "ocx/noise.h"

#include <stdlib.h>
#include <string.h>

#define H "noise"

/* A transport message on a split side's receiving cipher. */
static void transport(ocx_noise_cipher *recv, const uint8_t *ct, size_t ct_len) {
    if (ct_len < OCX_NOISE_TAGLEN) return;
    size_t n = ct_len - OCX_NOISE_TAGLEN;     /* exact, so a write past it is the sanitizer's to see */
    uint8_t *pt = malloc(n ? n : 1);
    if (!pt) return;
    memset(pt, 0xA5, n);
    uint64_t counter = recv->n;
    if (ocx_noise_decrypt(recv, NULL, 0, ct, ct_len, pt) != 0) {
        if (recv->n != counter) OC_FUZZ_BROKEN(H, "a failed decryption moved the counter");
        for (size_t i = 0; i < n; i++)
            if (pt[i]) OC_FUZZ_BROKEN(H, "a failed decryption left plaintext behind");
    }
    free(pt);
}

int oc_fuzz_noise(const uint8_t *data, size_t len) {
    char *buf = malloc(len + 5);
    if (!buf) return 0;
    const char *p[5];
    size_t pl[5];
    oc_fuzz_split(data, len, 5, buf, p, pl);
    static uint8_t msg[OCX_NOISE_MAXMSG], payload[OCX_NOISE_MAXMSG];
    size_t n = 0, pn = 0;
    static ocx_noise_hs hs;
    static ocx_noise_result res;

    /* The responder: the first message, its reply, the third. */
    if (ocx_noise_xx_init_with(&hs, 0, OC_FZ_PROLOGUE, sizeof OC_FZ_PROLOGUE, OC_FZ_RSP_S, OC_FZ_RSP_E) != 0)
        OC_FUZZ_BROKEN(H, "the responder did not start");
    if (ocx_noise_xx_read(&hs, (const uint8_t *)p[0], pl[0], payload, sizeof payload, &pn) == 0) {
        if (pn > sizeof payload) OC_FUZZ_BROKEN(H, "a payload longer than its buffer");
        /* Reading the first message only takes the peer's ephemeral; a
         * small-order one is refused when the reply mixes it (ee), so the
         * handshake can stop here as well as at a read. */
        int wrote = ocx_noise_xx_write(&hs, (const uint8_t *)"r", 1, msg, sizeof msg, &n) == 0;
        if (wrote && n > sizeof msg) OC_FUZZ_BROKEN(H, "a message longer than its buffer");
        if (wrote && ocx_noise_xx_read(&hs, (const uint8_t *)p[1], pl[1], payload, sizeof payload, &pn) == 0) {
            if (pn > sizeof payload) OC_FUZZ_BROKEN(H, "a payload longer than its buffer");
            if (ocx_noise_xx_split(&hs, &res) != 0) OC_FUZZ_BROKEN(H, "a finished handshake did not split");
            transport(&res.recv, (const uint8_t *)p[3], pl[3]);
        }
    }
    ocx_noise_xx_wipe(&hs);

    /* The initiator: the first message, the second, the third. */
    if (ocx_noise_xx_init_with(&hs, 1, OC_FZ_PROLOGUE, sizeof OC_FZ_PROLOGUE, OC_FZ_INI_S, OC_FZ_INI_E) != 0 ||
        ocx_noise_xx_write(&hs, (const uint8_t *)"i", 1, msg, sizeof msg, &n) != 0)
        OC_FUZZ_BROKEN(H, "the initiator did not start");
    if (ocx_noise_xx_read(&hs, (const uint8_t *)p[2], pl[2], payload, sizeof payload, &pn) == 0) {
        if (pn > sizeof payload) OC_FUZZ_BROKEN(H, "a payload longer than its buffer");
        if (ocx_noise_xx_write(&hs, (const uint8_t *)"i", 1, msg, sizeof msg, &n) == 0) {
            if (n > sizeof msg) OC_FUZZ_BROKEN(H, "a message longer than its buffer");
            if (ocx_noise_xx_split(&hs, &res) != 0) OC_FUZZ_BROKEN(H, "a finished handshake did not split");
            transport(&res.recv, (const uint8_t *)p[4], pl[4]);
        }
    }
    ocx_noise_xx_wipe(&hs);
    memset(&res, 0, sizeof res);
    free(buf);
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_noise(data, size); }
