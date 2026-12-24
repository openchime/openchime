/*
 * Fax pictures (ITU-T T.4 and T.6): K < 0 Group 4, 0 Group 3 a line at a time, > 0 Group 3
 * with lines that follow the one above. Each comes out a bit a pixel, as the stream's
 * dictionary has it: 1 for white unless BlackIs1.
 */
#include "pk/pdfkit.priv.h"

typedef struct { const uint8_t *p; size_t n; size_t bit; } bits;
static uint32_t peek(const bits *b, int k) {
    uint32_t v = 0;
    for (int i = 0; i < k; i++) { size_t at = b->bit + (size_t)i; v = v << 1 | (at / 8 < b->n ? b->p[at / 8] >> (7 - at % 8) & 1 : 0); }
    return v;
}
static int over(const bits *b) { return b->bit >= b->n * 8; }

/* The run codes: their length, their bits, the run. */
typedef struct { uint8_t len; uint16_t code, run; } code;
static const code WHITE[] = {
    {4,0x7,2},{4,0x8,3},{4,0xB,4},{4,0xC,5},{4,0xE,6},{4,0xF,7},{5,0x12,128},{5,0x13,8},{5,0x14,9},{5,0x1B,64},{5,0x7,10},{5,0x8,11},{6,0x17,192},{6,0x18,1664},{6,0x2A,16},{6,0x2B,17},
    {6,0x3,13},{6,0x34,14},{6,0x35,15},{6,0x7,1},{6,0x8,12},{7,0x13,26},{7,0x17,21},{7,0x18,28},{7,0x24,27},{7,0x27,18},{7,0x28,24},{7,0x2B,25},{7,0x3,22},{7,0x37,256},{7,0x4,23},{7,0x8,20},{7,0xC,19},
    {8,0x12,33},{8,0x13,34},{8,0x14,35},{8,0x15,36},{8,0x16,37},{8,0x17,38},{8,0x1A,31},{8,0x1B,32},{8,0x2,29},{8,0x24,53},{8,0x25,54},{8,0x28,39},{8,0x29,40},{8,0x2A,41},{8,0x2B,42},{8,0x2C,43},{8,0x2D,44},
    {8,0x3,30},{8,0x32,61},{8,0x33,62},{8,0x34,63},{8,0x35,0},{8,0x36,320},{8,0x37,384},{8,0x4,45},{8,0x4A,59},{8,0x4B,60},{8,0x5,46},{8,0x52,49},{8,0x53,50},{8,0x54,51},{8,0x55,52},{8,0x58,55},{8,0x59,56},{8,0x5A,57},{8,0x5B,58},
    {8,0x64,448},{8,0x65,512},{8,0x67,640},{8,0x68,576},{8,0xA,47},{8,0xB,48},{9,0x98,1472},{9,0x99,1536},{9,0x9A,1600},{9,0x9B,1728},{9,0xCC,704},{9,0xCD,768},{9,0xD2,832},{9,0xD3,896},{9,0xD4,960},{9,0xD5,1024},{9,0xD6,1088},{9,0xD7,1152},{9,0xD8,1216},{9,0xD9,1280},{9,0xDA,1344},{9,0xDB,1408},
};
static const code BLACK[] = {
    {2,0x2,3},{2,0x3,2},{3,0x2,1},{3,0x3,4},{4,0x2,6},{4,0x3,5},{5,0x3,7},{6,0x4,9},{6,0x5,8},{7,0x4,10},{7,0x5,11},{7,0x7,12},{8,0x4,13},{8,0x7,14},{9,0x18,15},{10,0x17,16},{10,0x18,17},{10,0x37,0},{10,0x8,18},{10,0xF,64},
    {11,0x17,24},{11,0x18,25},{11,0x28,23},{11,0x37,22},{11,0x67,19},{11,0x68,20},{11,0x6C,21},{12,0x24,52},{12,0x27,55},{12,0x28,56},{12,0x2B,59},{12,0x2C,60},{12,0x33,320},{12,0x34,384},{12,0x35,448},{12,0x37,53},{12,0x38,54},{12,0x52,50},{12,0x53,51},{12,0x54,44},{12,0x55,45},{12,0x56,46},{12,0x57,47},{12,0x58,57},{12,0x59,58},{12,0x5A,61},{12,0x5B,256},
    {12,0x64,48},{12,0x65,49},{12,0x66,62},{12,0x67,63},{12,0x68,30},{12,0x69,31},{12,0x6A,32},{12,0x6B,33},{12,0x6C,40},{12,0x6D,41},{12,0xC8,128},{12,0xC9,192},{12,0xCA,26},{12,0xCB,27},{12,0xCC,28},{12,0xCD,29},{12,0xD2,34},{12,0xD3,35},{12,0xD4,36},{12,0xD5,37},{12,0xD6,38},{12,0xD7,39},{12,0xDA,42},{12,0xDB,43},
    {13,0x4A,640},{13,0x4B,704},{13,0x4C,768},{13,0x4D,832},{13,0x52,1280},{13,0x53,1344},{13,0x54,1408},{13,0x55,1472},{13,0x5A,1536},{13,0x5B,1600},{13,0x64,1664},{13,0x65,1728},{13,0x6C,512},{13,0x6D,576},{13,0x72,896},{13,0x73,960},{13,0x74,1024},{13,0x75,1088},{13,0x76,1152},{13,0x77,1216},
};
static const code LONG_[] = { {11,0x8,1792},{11,0xC,1856},{11,0xD,1920},{12,0x12,1984},{12,0x13,2048},{12,0x14,2112},{12,0x15,2176},{12,0x16,2240},{12,0x17,2304},{12,0x1C,2368},{12,0x1D,2432},{12,0x1E,2496},{12,0x1F,2560} };

static int lookup(bits *b, const code *t, size_t n) {
    uint32_t v = peek(b, 13);
    for (size_t i = 0; i < n; i++) if (v >> (13 - t[i].len) == t[i].code) { b->bit += t[i].len; return t[i].run; }
    for (size_t i = 0; i < sizeof LONG_ / sizeof LONG_[0]; i++) if (v >> (13 - LONG_[i].len) == LONG_[i].code) { b->bit += LONG_[i].len; return LONG_[i].run; }
    return -1;
}
/* One run of `black` or white: its length, or -1. */
static int run(bits *b, int black) {
    int n = 0;
    for (;;) {
        int r = black ? lookup(b, BLACK, sizeof BLACK / sizeof BLACK[0]) : lookup(b, WHITE, sizeof WHITE / sizeof WHITE[0]);
        if (r < 0) return -1;
        n += r;
        if (r < 64 || n > 1 << 26) return n;
    }
}

/* A line is the columns where its colour changes, white first; after the last, `w`. */
static int one_d(bits *b, int *cur, int w) {
    int n = 0, x = 0, black = 0;
    while (x < w && n <= w) {
        int r = run(b, black);
        if (r < 0) break;
        x += r;
        if (x > w) x = w;
        cur[n++] = x;
        black = !black;
    }
    int good = x >= w;
    for (int i = 0; i < 3; i++) cur[n + i] = w;
    return good ? n : -n - 1;
}

static int two_d(bits *b, const int *ref, int *cur, int w) {
    int n = 0, a0 = -1, black = 0, at = 0, good = 1;
    while (a0 < w) {
        if (n > w) { good = 0; break; }                       /* codes that go nowhere */
        /* b1: the first change above, right of a0, to the colour this is not. */
        while (at > 0 && ref[at - 1] > a0) at--;
        while (ref[at] < w && (ref[at] <= a0 || (at & 1) != black)) at++;
        int b1 = ref[at], b2 = b1 < w ? ref[at + 1] : w, d;
        uint32_t v = peek(b, 7);
        if (v >> 6) { b->bit += 1; d = 0; }
        else if (v >> 4 == 3) { b->bit += 3; d = 1; }
        else if (v >> 4 == 2) { b->bit += 3; d = -1; }
        else if (v >> 1 == 3) { b->bit += 6; d = 2; }
        else if (v >> 1 == 2) { b->bit += 6; d = -2; }
        else if (v == 3) { b->bit += 7; d = 3; }
        else if (v == 2) { b->bit += 7; d = -3; }
        else if (v >> 3 == 1) { b->bit += 4; a0 = b2; continue; }                 /* pass */
        else if (v >> 4 == 1) {                                                   /* horizontal */
            b->bit += 3;
            int r1 = run(b, black), r2 = r1 < 0 ? -1 : run(b, !black), s = a0 < 0 ? 0 : a0;
            if (r2 < 0) { good = 0; break; }
            s = s + r1 > w ? w : s + r1;
            cur[n++] = s;
            a0 = s + r2 > w ? w : s + r2;
            cur[n++] = a0;
            continue;
        } else { good = 0; break; }                                              /* the end, an extension, or broken */
        int a1 = b1 + d;
        if (a1 < 0 || a1 < a0) a1 = a0 < 0 ? 0 : a0;
        if (a1 > w) a1 = w;
        cur[n++] = a1;
        a0 = a1;
        black = !black;
        if (a1 >= w) break;
    }
    for (int i = 0; i < 3; i++) cur[n + i] = w;
    return good ? n : -n - 1;
}

/* Past an end-of-line code, if one is next: zeros, then a one. */
static int eol(bits *b) {
    size_t at = b->bit;
    int z = 0;
    while (at < b->n * 8 && !(b->p[at / 8] >> (7 - at % 8) & 1)) { at++; z++; }
    if (z < 11 || at >= b->n * 8) return 0;
    b->bit = at + 1;
    return 1;
}

int pk_ccitt(pk_context *c, const uint8_t *in, size_t n, const pk_ccitt_params *p, pk_buf *out) {
    bits b = { in, n, 0 };
    int w = p->cols;
    if (w < 1 || w > 1 << 26 || p->rows < 0) return -1;
    int *ref = pk_malloc(c, ((size_t)w + 8) * sizeof *ref), *cur = pk_malloc(c, ((size_t)w + 8) * sizeof *cur);
    size_t stride = ((size_t)w + 7) / 8;
    uint8_t *line = pk_malloc(c, stride);
    int bad = 0, y = 0;
    if (!ref || !cur || !line) { pk_free(c, ref); pk_free(c, cur); pk_free(c, line); return -1; }
    for (int i = 0; i < 4; i++) ref[i] = w;
    for (; (!p->rows || y < p->rows) && !over(&b) && pk_ok(c) && bad < 100; y++) {
        int k, flat = p->k == 0;
        if (p->k >= 0) {
            int ends = 0;
            while (eol(&b)) { if (p->k > 0) { flat = (int)peek(&b, 1); b.bit++; } if (++ends >= 2) break; }
            if (ends >= 2 && y) break;                                    /* six of them end it */
            if (p->align && !ends) b.bit = (b.bit + 7) & ~(size_t)7;
            if (over(&b)) break;
        } else {
            if (p->align) b.bit = (b.bit + 7) & ~(size_t)7;
            if (peek(&b, 24) == 0x001001) break;
            if (over(&b)) break;
        }
        k = flat ? one_d(&b, cur, w) : two_d(&b, ref, cur, w);
        if (k < 0) {
            /* Group 4 has no way back; Group 3 starts again at the next line's mark. */
            if (p->k < 0) break;
            bad++;
            while (!over(&b) && peek(&b, 12) != 1) b.bit++;
            memcpy(cur, ref, ((size_t)w + 8) * sizeof *cur);
        }
        memset(line, p->black_is1 ? 0 : 0xFF, stride);
        for (int i = 0; cur[i] < w; i += 2) for (int x = cur[i], e = cur[i + 1] < w ? cur[i + 1] : w; x < e; ) {
            if (!(x & 7) && e - x >= 8) { line[x / 8] = (uint8_t)(p->black_is1 ? 0xFF : 0); x += 8; continue; }
            if (p->black_is1) line[x / 8] |= (uint8_t)(0x80 >> (x & 7)); else line[x / 8] &= (uint8_t)~(0x80 >> (x & 7));
            x++;
        }
        if (pk_buf_add(c, out, line, stride) != 0) break;
        int *s = ref; ref = cur; cur = s;
    }
    if (p->used) {                                             /* what follows begins at a byte, past the mark that ends it */
        if (p->k < 0 && peek(&b, 24) == 0x001001) b.bit += 24;
        *p->used = (b.bit + 7) / 8 < n ? (b.bit + 7) / 8 : n;
    }
    /* Lines that never came are white. */
    memset(line, p->black_is1 ? 0 : 0xFF, stride);
    for (; p->rows && y < p->rows && pk_ok(c); y++) if (pk_buf_add(c, out, line, stride) != 0) break;
    pk_free(c, ref); pk_free(c, cur); pk_free(c, line);
    return 0;
}
