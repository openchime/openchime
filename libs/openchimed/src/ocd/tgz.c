/* A .tar.gz as a stream (tgz.h): ustar (POSIX.1-1988) in one gzip member (RFC 1952),
 * compressed as hard as miniz goes. */

#include "ocd/tgz.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"

#define BLOCK 512
#define LEVEL 10                /* miniz's hardest: an export is made once and kept */

/* --- writing ---------------------------------------------------------------------------- */

struct ocd_tgz {
    tdefl_compressor c;
    int      fd, bad, begun;
    uint64_t mtime, left, in;   /* of the file being given; and all that was compressed */
    unsigned pad;
    mz_ulong crc;
};

static int put(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t k = write(fd, c, n);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        c += k; n -= (size_t)k;
    }
    return 0;
}
static mz_bool out(const void *p, int n, void *ctx) {
    ocd_tgz *t = ctx;
    if (n > 0 && put(t->fd, p, (size_t)n) != 0) t->bad = 1;
    return !t->bad;
}
static int deflate_in(ocd_tgz *t, const void *p, size_t n) {
    if (t->bad) return -1;
    t->crc = mz_crc32(t->crc, p, n);
    t->in += n;
    if (tdefl_compress_buffer(&t->c, p, n, TDEFL_NO_FLUSH) != TDEFL_STATUS_OKAY) t->bad = 1;
    return t->bad ? -1 : 0;
}

ocd_tgz *ocd_tgz_create(int fd, uint64_t mtime_s) {
    static const uint8_t HEAD[10] = { 0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 2, 0xFF };     /* deflate, no name, no time, hardest */
    ocd_tgz *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fd = fd;
    t->mtime = mtime_s;
    t->crc = MZ_CRC32_INIT;
    tdefl_init(&t->c, out, t, (int)tdefl_create_comp_flags_from_zip_params(LEVEL, -MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY));
    if (put(fd, HEAD, sizeof HEAD) != 0) t->bad = 1;
    return t;
}

/* `v` in a field of `n` bytes: octal, or where that is too short, binary with the top bit set. */
static void number(uint8_t *f, size_t n, uint64_t v) {
    if (n > 8 && v >> (3 * (n - 1))) {
        for (size_t i = n; i-- > 1; v >>= 8) f[i] = (uint8_t)v;
        f[0] = 0x80;
        return;
    }
    f[n - 1] = '\0';
    for (size_t i = n - 1; i-- > 0; v >>= 3) f[i] = (uint8_t)('0' + (v & 7));
}
static unsigned checksum(const uint8_t *h) {
    unsigned s = 0;
    for (int i = 0; i < BLOCK; i++) s += i >= 148 && i < 156 ? ' ' : h[i];
    return s;
}

static int file_end(ocd_tgz *t) {
    static const uint8_t ZERO[BLOCK];
    if (t->left) t->bad = 1;                          /* fewer bytes than were promised */
    if (!t->bad && t->pad) deflate_in(t, ZERO, t->pad);
    t->pad = 0;
    return t->bad ? -1 : 0;
}

int ocd_tgz_file(ocd_tgz *t, const char *name, uint64_t size) {
    uint8_t h[BLOCK] = { 0 };
    if (strlen(name) > 99 || file_end(t) != 0) { t->bad = 1; return -1; }
    memcpy(h, name, strlen(name));
    number(h + 100, 8, 0600);
    number(h + 108, 8, 0);
    number(h + 116, 8, 0);
    number(h + 124, 12, size);
    number(h + 136, 12, t->mtime);
    h[156] = '0';
    memcpy(h + 257, "ustar\0" "00", 8);
    number(h + 148, 7, checksum(h));
    h[155] = ' ';
    t->left = size;
    t->pad = (unsigned)((BLOCK - size % BLOCK) % BLOCK);
    return deflate_in(t, h, BLOCK);
}

int ocd_tgz_data(ocd_tgz *t, const void *p, size_t n) {
    if (n > t->left) { t->bad = 1; return -1; }
    t->left -= n;
    return n ? deflate_in(t, p, n) : t->bad ? -1 : 0;
}

int ocd_tgz_finish(ocd_tgz *t) {
    static const uint8_t ZERO[2 * BLOCK];
    uint8_t tail[8];
    if (file_end(t) != 0 || deflate_in(t, ZERO, sizeof ZERO) != 0) return -1;
    if (tdefl_compress_buffer(&t->c, NULL, 0, TDEFL_FINISH) != TDEFL_STATUS_DONE || t->bad) return -1;
    for (int i = 0; i < 4; i++) { tail[i] = (uint8_t)(t->crc >> 8 * i); tail[4 + i] = (uint8_t)(t->in >> 8 * i); }
    return put(t->fd, tail, sizeof tail);
}
void ocd_tgz_free(ocd_tgz *t) { free(t); }

/* --- reading ------------------------------------------------------------------------------ */

typedef struct {
    const ocd_tgz_reader *r;
    void    *ctx;
    char    *err; size_t errcap;
    uint8_t  h[BLOCK];
    size_t   nh;                /* of the header being gathered */
    uint64_t left;              /* of the file's bytes */
    unsigned pad;
    int      in_file, given, zeros, ended, stopped;
} tar;

static int no(tar *t, const char *why) { if (t->errcap) snprintf(t->err, t->errcap, "%s", why); return -1; }
static int told(tar *t, int rc) { if (rc) t->stopped = 1; return rc ? -1 : 0; }

static int field(const uint8_t *f, size_t n, uint64_t *v) {
    *v = 0;
    if (f[0] & 0x80) {
        if (f[0] != 0x80) return -1;
        for (size_t i = 1; i < n; i++) { if (*v >> 56) return -1; *v = *v << 8 | f[i]; }
        return 0;
    }
    size_t i = 0;
    while (i < n && f[i] == ' ') i++;
    for (; i < n && f[i] >= '0' && f[i] <= '7'; i++) *v = *v << 3 | (uint64_t)(f[i] - '0');
    return i == n || f[i] == '\0' || f[i] == ' ' ? 0 : -1;
}

static int header(tar *t) {
    static const uint8_t ZERO[BLOCK];
    if (memcmp(t->h, ZERO, BLOCK) == 0) { if (++t->zeros == 2) t->ended = 1; return 0; }
    uint64_t sum, size;
    if (t->zeros) return no(t, "there is something after the archive's end");
    if (field(t->h + 148, 8, &sum) != 0 || sum != checksum(t->h) || field(t->h + 124, 12, &size) != 0) return no(t, "a file's header is damaged");
    const uint8_t kind = t->h[156];
    if (t->h[345]) return no(t, "a file's name is too long");
    if (kind == '5') return size ? no(t, "a file's header is damaged") : 0;
    if (kind != '0' && kind != '\0') return no(t, "it holds something that is not a plain file");
    char name[101];
    memcpy(name, t->h, 100);
    name[100] = '\0';
    t->left = size;
    t->pad = (unsigned)((BLOCK - size % BLOCK) % BLOCK);
    t->in_file = 1;
    return told(t, t->r->file(t->ctx, name, size));
}

/* `n` more bytes of the tar. */
static int take(tar *t, const uint8_t *p, size_t n) {
    while (n || (t->in_file && !t->left)) {
        size_t k;
        if (t->in_file && !t->left) {
            t->in_file = 0;
            if (told(t, t->r->whole(t->ctx)) != 0) return -1;
            continue;
        }
        if (t->in_file) {
            k = n < t->left ? n : (size_t)t->left;
            if (told(t, t->r->data(t->ctx, p, k)) != 0) return -1;
            t->left -= k;
        } else if (t->pad) {
            k = n < t->pad ? n : t->pad;
            t->pad -= (unsigned)k;
        } else if (t->ended) {                      /* tar programs fill their last record with zeros */
            for (k = 0; k < n; k++) if (p[k]) return no(t, "there is something after the archive's end");
        } else {
            k = n < BLOCK - t->nh ? n : BLOCK - t->nh;
            memcpy(t->h + t->nh, p, k);
            if ((t->nh += k) == BLOCK) { t->nh = 0; if (header(t) != 0) return -1; }
        }
        p += k; n -= k;
    }
    return 0;
}

typedef struct { int fd, end, failed; size_t at, n; uint8_t b[1 << 16]; } source;
static int fill(source *s) {
    while (!s->end && s->at == s->n) {
        ssize_t k = read(s->fd, s->b, sizeof s->b);
        if (k < 0) { if (errno == EINTR) continue; s->failed = 1; }
        if (k <= 0) { s->end = 1; break; }
        s->at = 0; s->n = (size_t)k;
    }
    return s->at < s->n;
}
static int byte(source *s) { return fill(s) ? s->b[s->at++] : -1; }

/* The gzip member's header, whatever it says of itself passed over. */
static int gz_head(source *s) {
    int h[10];
    for (int i = 0; i < 10; i++) if ((h[i] = byte(s)) < 0) return -1;
    if (h[0] != 0x1F || h[1] != 0x8B || h[2] != 8 || (h[3] & 0xE0)) return -1;
    if (h[3] & 4) { int a = byte(s), b = byte(s); if (b < 0) return -1; for (int i = a | b << 8; i > 0; i--) if (byte(s) < 0) return -1; }
    for (int f = 8; f <= 16; f <<= 1) if (h[3] & f) for (int c; (c = byte(s)) != 0; ) if (c < 0) return -1;
    if ((h[3] & 2) && (byte(s) < 0 || byte(s) < 0)) return -1;
    return 0;
}

int ocd_tgz_read(int fd, const ocd_tgz_reader *r, void *ctx, char *err, size_t errcap) {
    tar t = { .r = r, .ctx = ctx, .err = err, .errcap = errcap };
    source *s = calloc(1, sizeof *s);
    tinfl_decompressor *d = malloc(sizeof *d);
    uint8_t *dict = malloc(TINFL_LZ_DICT_SIZE);
    size_t at = 0;
    uint64_t total = 0, used = 0;
    mz_ulong crc = MZ_CRC32_INIT;
    int rc = -1;
    tinfl_status st = TINFL_STATUS_NEEDS_MORE_INPUT;
    if (!s || !d || !dict) { no(&t, "out of memory"); goto out; }
    s->fd = fd;
    if (gz_head(s) != 0) { no(&t, s->failed ? "it could not be read" : "it is not a .tar.gz"); goto out; }
    tinfl_init(d);
    while (st != TINFL_STATUS_DONE) {
        const int more = fill(s);
        size_t in = s->n - s->at, o = TINFL_LZ_DICT_SIZE - at;
        /* Always "more may follow": told the input is all there, tinfl reads
         * past its end as zeros. The end is the reader's to judge, below. */
        st = tinfl_decompress(d, s->b + s->at, &in, dict, dict + at, &o, TINFL_FLAG_HAS_MORE_INPUT);
        s->at += in;
        used += in;
        /* Deflate makes at most 1032 bytes of each it reads (RFC 1951's
         * longest match from its shortest code); more is a damaged table
         * decoding without reading, which would never end. */
        if (total + o > (used + 1) * 1032u + TINFL_LZ_DICT_SIZE) { no(&t, "it is damaged"); goto out; }
        if (st < TINFL_STATUS_DONE || (!more && st == TINFL_STATUS_NEEDS_MORE_INPUT)) {
            no(&t, s->failed ? "it could not be read" : st == TINFL_STATUS_FAILED_CANNOT_MAKE_PROGRESS || !more ? "it is cut short" : "it is damaged");
            goto out;
        }
        crc = mz_crc32(crc, dict + at, o);
        total += o;
        if (take(&t, dict + at, o) != 0) goto out;
        at = (at + o) & (TINFL_LZ_DICT_SIZE - 1);
    }
    /* The member's end: its own check, then nothing more. */
    uint64_t tail = 0;
    for (int i = 0; i < 8; i++) {
        int c = byte(s);
        if (c < 0) { no(&t, "it is cut short"); goto out; }
        tail |= (uint64_t)c << 8 * i;
    }
    if ((uint32_t)tail != (uint32_t)crc || (uint32_t)(tail >> 32) != (uint32_t)total) { no(&t, "it is damaged"); goto out; }
    if (byte(s) >= 0) { no(&t, "there is something after the archive's end"); goto out; }
    if (!t.ended) { no(&t, "it is cut short"); goto out; }
    rc = 0;
out:
    free(dict); free(d); free(s);
    return rc;
}
