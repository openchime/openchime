/* Drawing on a shared screen (occ/share.h, CALLS.md §6.10): the stroke packet's
 * round trip and refusals, and the strokes kept -- points joined by drawer and
 * number, faded and gone 3 seconds after their last, the oldest out when full,
 * cleared at once. */
#include "check.h"
#include "occ/share.h"

#include <string.h>

static void test_strokes(void) {
    /* The packet: what went in comes out, normalised points to the ends. */
    occ_stroke_pkt a, b;
    memset(&a, 0, sizeof a);
    a.sharer = 0x1122334455667788ull; a.stroke = 7; a.flags = OCC_STROKE_STATE | OCC_STROKE_ALLOW; a.colour = 5; a.n = 3;
    a.x[0] = 0; a.y[0] = 65535; a.x[1] = 32768; a.y[1] = 1; a.x[2] = 65535; a.y[2] = 0;
    uint8_t buf[OCC_STROKE_PKT_MAX];
    size_t n = occ_stroke_encode(&a, buf, sizeof buf);
    CHECK(n == 16 + 12 && buf[0] == OCC_CALLPKT_STROKE);
    CHECK(occ_stroke_decode(buf, n, &b) == 0);
    CHECK(b.sharer == a.sharer && b.stroke == 7 && b.flags == a.flags && b.colour == 5 && b.n == 3);
    CHECK(b.x[0] == 0 && b.y[0] == 65535 && b.x[1] == 32768 && b.y[1] == 1 && b.x[2] == 65535 && b.y[2] == 0);
    /* A full batch fits OCC_STROKE_PKT_MAX; one point more is not sent. */
    a.n = OCC_STROKE_MAX_PTS;
    CHECK(occ_stroke_encode(&a, buf, sizeof buf) == OCC_STROKE_PKT_MAX);
    a.n = OCC_STROKE_MAX_PTS + 1;
    CHECK(occ_stroke_encode(&a, buf, sizeof buf) == 0);
    /* Refused: cut short, a length that disagrees with its count, a colour off
     * the palette, too many points, another packet's type. */
    a.n = 3;
    n = occ_stroke_encode(&a, buf, sizeof buf);
    CHECK(occ_stroke_decode(buf, n - 1, &b) < 0);
    CHECK(occ_stroke_decode(buf, 10, &b) < 0);
    buf[14] = OCC_STROKE_COLOURS; CHECK(occ_stroke_decode(buf, n, &b) < 0); buf[14] = 5;
    buf[15] = OCC_STROKE_MAX_PTS + 1; CHECK(occ_stroke_decode(buf, n, &b) < 0); buf[15] = 3;
    buf[0] = OCC_CALLPKT_CONTROL; CHECK(occ_stroke_decode(buf, n, &b) < 0); buf[0] = OCC_CALLPKT_STROKE;
    CHECK(occ_stroke_decode(buf, n, &b) == 0);

    /* The strokes kept: a stroke's batches join, another drawer's is its own. */
    static occ_strokes m;
    memset(&m, 0, sizeof m);
    occ_stroke_pkt p;
    memset(&p, 0, sizeof p);
    p.stroke = 1; p.colour = 2; p.n = 2; p.x[0] = 10; p.x[1] = 20;
    occ_strokes_add(&m, 42, &p, 1000);
    p.x[0] = 30; p.x[1] = 40;
    occ_strokes_add(&m, 42, &p, 1500);
    occ_strokes_add(&m, 43, &p, 1600);                       /* the same number, another drawer */
    CHECK(m.n == 2 && m.s[0].n == 4 && m.s[0].x[3] == 40 && m.s[0].last_ms == 1500 && m.s[1].user == 43);
    /* Fading: whole at its last point, half way at 1.5 s, gone at 3 s. */
    CHECK(occ_stroke_alpha(&m.s[0], 1500) == 1.0f);
    float half = occ_stroke_alpha(&m.s[0], 1500 + OCC_STROKE_FADE_MS / 2);
    CHECK(half > 0.49f && half < 0.51f);
    CHECK(occ_stroke_alpha(&m.s[0], 1500 + OCC_STROKE_FADE_MS) == 0.0f);
    occ_strokes_expire(&m, 1500 + OCC_STROKE_FADE_MS - 1);
    CHECK(m.n == 2);
    occ_strokes_expire(&m, 1500 + OCC_STROKE_FADE_MS);       /* 42's goes; 43's, 100 ms younger, stays */
    CHECK(m.n == 1 && m.s[0].user == 43);
    occ_strokes_expire(&m, 1600 + OCC_STROKE_FADE_MS);
    CHECK(m.n == 0);
    /* Full: the one waiting longest goes for the new one. */
    for (uint32_t i = 0; i < OCC_STROKES_MAX; i++) { p.stroke = 100 + i; occ_strokes_add(&m, 42, &p, 2000 + i); }
    CHECK(m.n == OCC_STROKES_MAX);
    p.stroke = 999;
    occ_strokes_add(&m, 42, &p, 5000);
    int has_first = 0, has_new = 0;
    for (int i = 0; i < m.n; i++) { has_first |= m.s[i].id == 100; has_new |= m.s[i].id == 999; }
    CHECK(m.n == OCC_STROKES_MAX && !has_first && has_new);
    /* A batch with no points adds nothing; cleared, none. */
    p.stroke = 5000; p.n = 0;
    occ_strokes_add(&m, 44, &p, 5000);
    CHECK(m.n == OCC_STROKES_MAX);
    occ_strokes_clear(&m);
    CHECK(m.n == 0);
}

int run_strokes_tests(void) {
    printf("test_strokes: drawing on a shared screen -- the stroke packet's round trip and refusals, "
           "strokes joined by drawer and number, faded and gone after 3 s, the oldest out when full, cleared\n");
    test_strokes();
    return failures;
}
