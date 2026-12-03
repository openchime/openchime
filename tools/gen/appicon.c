/*
 * tools/gen/appicon.c -- the application's icon, for Windows.
 *
 * Drawn rather than downloaded: the app already has a mark -- the accent
 * rounded square the rail and sign-in card use -- and a bell from the Lucide
 * set that is already vendored under ISC (external/lucide/LICENSE). "OpenChime"
 * is a chime, so the bell is the obvious glyph, and reusing the in-app icon set
 * keeps the taskbar consistent with the rail rather than introducing a second
 * visual language from a stock-icon site.
 *
 * Every size is drawn on its own, eight samples a pixel each way and averaged
 * down, which is what keeps the small sizes legible.
 *
 *     build/tools/appicon [out.ico]         the taskbar icon, nine sizes in one
 *                                           file (libs/ocgui/data/openchime.ico)
 *     build/tools/appicon --msix [outdir]   the MSIX tile assets
 *                                           (tools/packaging/windows/msix/assets)
 *
 * The Store package needs PNGs, not an .ico, at a fixed set of names. They are
 * drawn by the same code as the taskbar icon rather than exported by hand, so
 * the tile and the taskbar cannot drift apart. Each logo exists at five display
 * scales; makepri picks one at run time from the `.scale-N` suffix. The
 * targetsize variants are the small-icon case (taskbar, Alt-Tab), where
 * `altform-unplated` means Windows draws the image alone instead of stamping it
 * onto a solid accent-coloured plate -- correct here, because the icon already
 * IS a rounded accent square and would otherwise be plated twice.
 *
 * Run by hand, from the tree's root, when the mark changes:
 *
 *     make build/tools/appicon && build/tools/appicon && build/tools/appicon --msix
 *
 * Not part of what ships; only what it draws is.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The PNG writer, vendored (external/stb), in this file alone. */
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "stb_image_write.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#define SS 8                                        /* samples a pixel, each way */
static const int ACCENT[3] = { 61, 139, 255 };      /* the theme's accent */
static const int ACCENT_DEEP[3] = { 26, 92, 196 };  /* a slight vertical gradient, so it is not flat */
static const int SIZES[] = { 16, 20, 24, 32, 40, 48, 64, 128, 256 };
#define SIZE_COUNT ((int)(sizeof SIZES / sizeof SIZES[0]))

typedef struct { double x, y; } pt;
typedef struct { unsigned char *b; size_t n, cap; } bytes;

static _Noreturn void die(const char *what, const char *of) {
    fprintf(stderr, "appicon: %s%s%s\n", what, of ? " " : "", of ? of : "");
    exit(1);
}

static void *must(void *p) {
    if (!p) die("out of memory", NULL);
    return p;
}

static void put(bytes *o, const void *data, size_t n) {
    if (o->n + n > o->cap) {
        while (o->n + n > o->cap) o->cap = o->cap ? o->cap * 2 : 4096;
        o->b = must(realloc(o->b, o->cap));
    }
    memcpy(o->b + o->n, data, n);
    o->n += n;
}
static void put_le(bytes *o, uint32_t v, int n) {    /* a number, little-endian, in n bytes */
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)(v >> (8 * i));
        put(o, &c, 1);
    }
}
static void png_part(void *ctx, void *data, int size) { put(ctx, data, (size_t)size); }

/* Twenty-five points along a cubic, its ends included. */
static int cubic(pt *out, pt p0, pt p1, pt p2, pt p3) {
    for (int i = 0; i <= 24; i++) {
        double t = i / 24.0, u = 1 - t;
        out[i].x = u * u * u * p0.x + 3 * u * u * t * p1.x + 3 * u * t * t * p2.x + t * t * t * p3.x;
        out[i].y = u * u * u * p0.y + 3 * u * u * t * p1.y + 3 * u * t * t * p2.y + t * t * t * p3.y;
    }
    return 25;
}

/* Lucide's bell, from its 24x24 box into one `gs` wide set in by `inset`: the
 * body and the clapper, each a line through points. Its path is
 *   M3.262 15.326A1 1 0 0 0 4 17h16a1 1 0 0 0 .74-1.673C19.41 13.956 18 12.499 18 8A6 6 0 0 0 6 8
 *   c0 4.499-1.411 5.956-2.738 7.326
 * and, the clapper, M10.268 21a2 2 0 0 0 3.464 0. */
#define BELL_BODY 151
#define BELL_CLAP 25
static void bell(pt *body, pt *clap, double gs, double inset) {
#define P(X, Y) ((pt){ (X) * gs / 24.0 + inset, (Y) * gs / 24.0 + inset })
    int n = 0;
    n += cubic(body + n, P(3.262, 15.326), P(2.7, 15.9), P(3.1, 17.0), P(4, 17));          /* the left lip */
    body[n++] = P(20, 17);                                                                /* the rim */
    n += cubic(body + n, P(20, 17), P(20.9, 17.0), P(21.3, 15.9), P(20.74, 15.327));       /* the right lip */
    n += cubic(body + n, P(20.74, 15.327), P(19.41, 13.956), P(18, 12.499), P(18, 8));
    n += cubic(body + n, P(18, 8), P(18, 4.686), P(15.314, 2), P(12, 2));
    n += cubic(body + n, P(12, 2), P(8.686, 2), P(6, 4.686), P(6, 8));
    n += cubic(body + n, P(6, 8), P(6, 12.499), P(4.589, 13.956), P(3.262, 15.326));
    if (n != BELL_BODY) die("the bell's body is not the points it should be", NULL);
    cubic(clap, P(10.268, 21), P(10.62, 21.61), P(13.38, 21.61), P(13.732, 21));
#undef P
}

/* Marks every sample within `r` of the line through the points: a stroke with
 * round joins and round caps. */
static void stroke(unsigned char *mask, int s, const pt *p, int n, double r) {
    for (int i = 0; i + 1 < n; i++) {
        pt a = p[i], b = p[i + 1];
        double dx = b.x - a.x, dy = b.y - a.y, len2 = dx * dx + dy * dy;
        int x0 = (int)floor(fmin(a.x, b.x) - r), x1 = (int)ceil(fmax(a.x, b.x) + r);
        int y0 = (int)floor(fmin(a.y, b.y) - r), y1 = (int)ceil(fmax(a.y, b.y) + r);
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > s - 1) x1 = s - 1;
        if (y1 > s - 1) y1 = s - 1;
        for (int y = y0; y <= y1; y++) {
            for (int x = x0; x <= x1; x++) {
                double px = x + 0.5 - a.x, py = y + 0.5 - a.y;
                double t = len2 > 0 ? (px * dx + py * dy) / len2 : 0;
                if (t < 0) t = 0; else if (t > 1) t = 1;
                double ex = px - t * dx, ey = py - t * dy;
                if (ex * ex + ey * ey <= r * r) mask[(size_t)y * (size_t)s + (size_t)x] = 2;
            }
        }
    }
}

/* The icon at `size` pixels: RGBA, a row after a row, the caller's to free. */
static unsigned char *render(int size) {
    int s = size * SS;
    unsigned char *mask = must(calloc((size_t)s, (size_t)s));    /* 0 clear, 1 the square, 2 the bell */

    /* The rounded square, in the rail avatar's proportions (12/36 radius). */
    double r = floor(s * 12.0 / 36.0);
    for (int y = 0; y < s; y++) {
        for (int x = 0; x < s; x++) {
            double cx = x + 0.5, cy = y + 0.5;
            double dx = fmax(fmax(r - cx, cx - (s - r)), 0), dy = fmax(fmax(r - cy, cy - (s - r)), 0);
            if (dx * dx + dy * dy <= r * r) mask[(size_t)y * (size_t)s + (size_t)x] = 1;
        }
    }

    /* The bell, inset and stroked as Lucide is (2/24 wide, round caps and joins). */
    double inset = s * 0.22, gs = s - 2 * inset;
    double w = floor(gs * 2.0 / 24.0 + 0.5);
    if (w < 1) w = 1;
    pt body[BELL_BODY], clap[BELL_CLAP];
    bell(body, clap, gs, inset);
    stroke(mask, s, body, BELL_BODY, w / 2);
    stroke(mask, s, clap, BELL_CLAP, w / 2);

    /* Each pixel is the mean of its samples: white on the bell, the gradient's
     * row on the square, nothing elsewhere. */
    unsigned char *out = must(malloc((size_t)size * (size_t)size * 4));
    for (int oy = 0; oy < size; oy++) {
        for (int ox = 0; ox < size; ox++) {
            long sum[3] = { 0, 0, 0 }, covered = 0;
            for (int sy = 0; sy < SS; sy++) {
                int y = oy * SS + sy;
                double t = (double)y / (s > 1 ? s - 1 : 1);
                for (int sx = 0; sx < SS; sx++) {
                    unsigned char m = mask[(size_t)y * (size_t)s + (size_t)(ox * SS + sx)];
                    if (!m) continue;
                    covered++;
                    for (int k = 0; k < 3; k++)
                        sum[k] += m == 2 ? 255 : (int)(ACCENT[k] + (ACCENT_DEEP[k] - ACCENT[k]) * t);
                }
            }
            unsigned char *px = out + ((size_t)oy * (size_t)size + (size_t)ox) * 4;
            for (int k = 0; k < 3; k++) px[k] = covered ? (unsigned char)((sum[k] + covered / 2) / covered) : 0;
            px[3] = (unsigned char)((covered * 255 + SS * SS / 2) / (SS * SS));
        }
    }
    free(mask);
    return out;
}

/* The icon at `size` pixels, as a PNG file's bytes. */
static bytes png(int size) {
    bytes o = { 0 };
    unsigned char *px = render(size);
    if (!stbi_write_png_to_func(png_part, &o, size, size, 4, px, size * 4)) die("cannot encode a PNG", NULL);
    free(px);
    return o;
}

static void save(const char *path, const bytes *o) {
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(o->b, 1, o->n, f) != o->n || fclose(f) != 0) die("cannot write", path);
}

/* The taskbar icon: an ICO directory of the nine sizes, each a PNG. */
static void write_ico(const char *path) {
    bytes file = { 0 }, images[sizeof SIZES / sizeof SIZES[0]];
    uint32_t at = 6 + 16 * (uint32_t)SIZE_COUNT;
    put_le(&file, 0, 2);                                /* reserved */
    put_le(&file, 1, 2);                                /* an icon */
    put_le(&file, (uint32_t)SIZE_COUNT, 2);
    for (int i = 0; i < SIZE_COUNT; i++) {
        images[i] = png(SIZES[i]);
        put_le(&file, SIZES[i] < 256 ? (uint32_t)SIZES[i] : 0, 1);      /* 0 is 256 */
        put_le(&file, SIZES[i] < 256 ? (uint32_t)SIZES[i] : 0, 1);
        put_le(&file, 0, 1);                            /* no palette */
        put_le(&file, 0, 1);                            /* reserved */
        put_le(&file, 0, 2);                            /* planes */
        put_le(&file, 32, 2);                           /* bits a pixel */
        put_le(&file, (uint32_t)images[i].n, 4);
        put_le(&file, at, 4);
        at += (uint32_t)images[i].n;
    }
    for (int i = 0; i < SIZE_COUNT; i++) {
        put(&file, images[i].b, images[i].n);
        free(images[i].b);
    }
    save(path, &file);
    free(file.b);
    printf("wrote %s:", path);
    for (int i = 0; i < SIZE_COUNT; i++) printf(" %d", SIZES[i]);
    putchar('\n');
}

static void write_png(const char *dir, const char *name, int size) {
    char path[1024];
    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) die("the path is too long:", dir);
    bytes o = png(size);
    save(path, &o);
    free(o.b);
}

/* The MSIX tile assets, into a directory that is there. */
static void write_msix(const char *dir) {
    static const struct { const char *name; int base; } LOGOS[] = {
        { "StoreLogo", 50 }, { "Square150x150Logo", 150 }, { "Square44x44Logo", 44 },
    };
    static const int SCALES[] = { 100, 125, 150, 200, 400 }, TARGETS[] = { 16, 24, 32, 48, 256 };
    char name[128];
    int n = 0;
    for (size_t i = 0; i < sizeof LOGOS / sizeof LOGOS[0]; i++) {
        for (size_t j = 0; j < sizeof SCALES / sizeof SCALES[0]; j++) {
            int px = (LOGOS[i].base * SCALES[j] + 99) / 100;         /* rounded up, as MSIX expects */
            if (SCALES[j] == 100) snprintf(name, sizeof name, "%s.png", LOGOS[i].name);
            else snprintf(name, sizeof name, "%s.scale-%d.png", LOGOS[i].name, SCALES[j]);
            write_png(dir, name, px);
            n++;
        }
    }
    for (size_t j = 0; j < sizeof TARGETS / sizeof TARGETS[0]; j++) {
        snprintf(name, sizeof name, "Square44x44Logo.targetsize-%d_altform-unplated.png", TARGETS[j]);
        write_png(dir, name, TARGETS[j]);
        n++;
    }
    printf("wrote %d assets to %s\n", n, dir);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--msix")) write_msix(argc > 2 ? argv[2] : "tools/packaging/windows/msix/assets");
    else write_ico(argc > 1 ? argv[1] : "libs/ocgui/data/openchime.ico");
    return 0;
}
