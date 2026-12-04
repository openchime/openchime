/* Unit tests for the incremental frame reassembler (framebuf.c), the ARCH-9
 * two-phase read discipline over a boundary-less stream. Links the module's
 * object and exercises its public API (TESTING.md §2.1); pure, no sockets. */

#include "ocw/framebuf.h"
#include "ocw/protocol.h"
#include "check.h"

#include <string.h>

/* Encode a HELLO with the given range into `out`; return its byte length. */
static size_t make_hello(uint8_t *out, size_t cap, uint16_t mn, uint16_t mx) {
    ocw_wbuf w;
    ocw_wbuf_init(&w, out, cap);
    ocw_hello h = { mn, mx, ocw_slice_str("client/x") };
    ocw_encode_hello(&w, &h);
    return w.len;
}

/* A frame arriving one byte at a time yields nothing until the final byte. */
static void test_byte_at_a_time(void) {
    uint8_t frame[128];
    size_t flen = make_hello(frame, sizeof frame, 1, 2);

    ocw_framebuf fb;
    CHECK(ocw_framebuf_init(&fb) == 0);

    const uint8_t *out; size_t olen;
    for (size_t i = 0; i < flen; i++) {
        CHECK(ocw_framebuf_push(&fb, &frame[i], 1) == 0);
        int r = ocw_framebuf_next(&fb, &out, &olen);
        if (i + 1 < flen) CHECK(r == 0);          /* not complete yet */
        else              CHECK(r == 1);          /* last byte completes it */
    }
    CHECK(olen == flen);

    /* And it decodes back to the original. */
    ocw_header hdr; ocw_rbuf p;
    CHECK(ocw_parse_frame(out, olen, &hdr, &p) == OCW_OK);
    CHECK(hdr.msg_type == OCW_MSG_HELLO);
    ocw_hello h;
    CHECK(ocw_decode_hello(&p, &h) == OCW_OK);
    CHECK(h.min_version == 1 && h.max_version == 2);

    CHECK(ocw_framebuf_next(&fb, &out, &olen) == 0); /* nothing left */
    ocw_framebuf_free(&fb);
}

/* Two frames in a single push are yielded in order, then exhausted. */
static void test_two_at_once(void) {
    uint8_t a[128], b[128];
    size_t alen = make_hello(a, sizeof a, 1, 1);
    size_t blen = make_hello(b, sizeof b, 2, 3);
    uint8_t both[256];
    memcpy(both, a, alen);
    memcpy(both + alen, b, blen);

    ocw_framebuf fb;
    ocw_framebuf_init(&fb);
    CHECK(ocw_framebuf_push(&fb, both, alen + blen) == 0);

    const uint8_t *out; size_t olen;
    CHECK(ocw_framebuf_next(&fb, &out, &olen) == 1 && olen == alen);
    CHECK(ocw_framebuf_next(&fb, &out, &olen) == 1 && olen == blen);
    CHECK(ocw_framebuf_next(&fb, &out, &olen) == 0);
    ocw_framebuf_free(&fb);
}

/* A frame split across two pushes reassembles across the compaction boundary. */
static void test_split_push(void) {
    uint8_t frame[128];
    size_t flen = make_hello(frame, sizeof frame, 1, 1);

    ocw_framebuf fb;
    ocw_framebuf_init(&fb);
    const uint8_t *out; size_t olen;

    size_t cut = flen / 2;
    CHECK(ocw_framebuf_push(&fb, frame, cut) == 0);
    CHECK(ocw_framebuf_next(&fb, &out, &olen) == 0);
    CHECK(ocw_framebuf_push(&fb, frame + cut, flen - cut) == 0);
    CHECK(ocw_framebuf_next(&fb, &out, &olen) == 1 && olen == flen);
    ocw_framebuf_free(&fb);
}

/* Bad length fields are surfaced as errors, not silently buffered forever. */
static void test_bad_length(void) {
    ocw_framebuf fb;
    const uint8_t *out; size_t olen;

    /* length below the 4-byte minimum. */
    ocw_framebuf_init(&fb);
    uint8_t small[8] = {0,0,0,3, 0,1, 0,1};
    ocw_framebuf_push(&fb, small, sizeof small);
    CHECK(ocw_framebuf_next(&fb, &out, &olen) == OCW_E_MALFORMED);
    ocw_framebuf_free(&fb);

    /* length implying a frame past the max size. */
    ocw_framebuf_init(&fb);
    uint32_t huge = OCW_MAX_FRAME_SIZE;               /* 4 + huge > max */
    uint8_t big[8] = { (uint8_t)(huge>>24),(uint8_t)(huge>>16),
                       (uint8_t)(huge>>8),(uint8_t)huge, 0,1, 0,1 };
    ocw_framebuf_push(&fb, big, sizeof big);
    CHECK(ocw_framebuf_next(&fb, &out, &olen) == OCW_E_TOO_LARGE);
    ocw_framebuf_free(&fb);
}

int run_framebuf_tests(void) {
    printf("test_framebuf: byte-at-a-time, two-at-once, split push, bad length\n");
    test_byte_at_a_time();
    test_two_at_once();
    test_split_push();
    test_bad_length();
    return failures;
}
