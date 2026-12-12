/*
 * The same pages by three renderers (docs/details/PDFKIT.md §8): pdfkit, MuPDF and PDFium.
 *
 *   pdf-compare --draw <refs> <mutool> <libpdfium.so>   the two references' pictures, into <refs>
 *   pdf-compare --refs <refs> [<report>]                each fixture by pdfkit, beside them
 *
 * <refs>/mupdf/<page>.ppm and <refs>/pdfium/<page>.ppm are the pictures. A page that the
 * references agree on and pdfkit draws otherwise is said to differ; one they draw
 * differently from each other is ambiguous, and says nothing of pdfkit. It is a report:
 * it ends 0 whatever it finds, and otherwise only when it could not run.
 */
#include "pk/pdfkit.h"

#include <dirent.h>
#include <dlfcn.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGES "libs/pdfkit/tests/test/data"
#define SCALE 1.5
#define NEAR  48        /* of 255: as far as one renderer's edge may be from another's */
#define PART  0.015     /* of a page's pixels that may be further than that */

extern char **environ;
typedef struct { int w, h; uint8_t *rgb; } picture;

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    *n = 0;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long l = ftell(f);
        rewind(f);
        if (l >= 0 && (b = malloc((size_t)l + 1))) *n = fread(b, 1, (size_t)l, f);
    }
    fclose(f);
    return b;
}
static int ppm_read(const char *path, picture *p) {
    size_t n;
    uint8_t *b = slurp(path, &n);
    int at = 0;
    *p = (picture){ 0 };
    if (b) b[n] = 0;
    if (!b || sscanf((char *)b, "P6 %d %d 255%n", &p->w, &p->h, &at) != 2 || !at || p->w < 1 || p->h < 1 || p->w > 20000 || p->h > 20000 || n - (size_t)at - 1 < (size_t)p->w * (size_t)p->h * 3) { free(b); return -1; }
    p->rgb = malloc((size_t)p->w * (size_t)p->h * 3);
    if (p->rgb) memcpy(p->rgb, b + at + 1, (size_t)p->w * (size_t)p->h * 3);
    free(b);
    return p->rgb ? 0 : -1;
}
static int ppm_write(const char *path, const picture *p) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", p->w, p->h);
    size_t n = (size_t)p->w * (size_t)p->h * 3;
    int ok = fwrite(p->rgb, 1, n, f) == n;
    return fclose(f) == 0 && ok ? 0 : -1;
}

/* How much of `a` is nowhere near `b` at that place or one beside it: 0 to 1. */
static double part(const picture *a, const picture *b) {
    size_t off = 0;
    if (abs(a->w - b->w) > 2 || abs(a->h - b->h) > 2) return 1;
    for (int y = 0; y < a->h; y++) for (int x = 0; x < a->w; x++) {
        const uint8_t *p = a->rgb + 3 * ((size_t)y * (size_t)a->w + (size_t)x);
        int near = 0;
        for (int dy = -1; dy <= 1 && !near; dy++) for (int dx = -1; dx <= 1 && !near; dx++) {
            int u = x + dx < 0 ? 0 : x + dx >= b->w ? b->w - 1 : x + dx, v = y + dy < 0 ? 0 : y + dy >= b->h ? b->h - 1 : y + dy;
            const uint8_t *q = b->rgb + 3 * ((size_t)v * (size_t)b->w + (size_t)u);
            near = abs(p[0] - q[0]) <= NEAR && abs(p[1] - q[1]) <= NEAR && abs(p[2] - q[2]) <= NEAR;
        }
        off += !near;
    }
    return (double)off / ((double)a->w * a->h);
}
static double apart(const picture *a, const picture *b) { double x = part(a, b), y = part(b, a); return x > y ? x : y; }

static int by_pdfkit(const char *path, const pk_bundle *data, picture *out) {
    size_t n;
    uint8_t *d = slurp(path, &n);
    pk_context *c = pk_new_context(NULL);
    pk_err e = PK_OK;
    *out = (picture){ 0 };
    pk_set_data(c, pk_bundled_data, (void *)data);
    pk_document *doc = d ? pk_open_document(c, d, n, NULL, &e) : NULL;
    pk_page *p = doc ? pk_load_page(doc, 0, &e) : NULL;
    if (p) {
        pk_rect r = pk_bound_page(p);
        pk_pixmap *m = pk_new_pixmap(c, (int)(r.x1 * SCALE + 0.999), (int)(r.y1 * SCALE + 0.999), &e);
        if (m) {
            pk_clear_pixmap(m, 255, 255, 255, 255);
            pk_device *v = pk_new_draw_device(c, m);
            e = pk_run_page(p, v, pk_scale(SCALE, SCALE));
            pk_drop_device(v);
            *out = (picture){ m->w, m->h, malloc((size_t)m->w * (size_t)m->h * 3) };
            for (size_t i = 0; out->rgb && i < (size_t)m->w * (size_t)m->h; i++) memcpy(out->rgb + 3 * i, m->samples + 4 * i, 3);
            pk_drop_pixmap(c, m);
        }
    }
    pk_drop_page(p);
    pk_drop_document(doc);
    pk_drop_context(c);
    free(d);
    return out->rgb ? 0 : -1;
}

static int by_mupdf(const char *mutool, const char *path, const char *to) {
    char res[32], out[1100];
    pid_t pid;
    int st;
    snprintf(res, sizeof res, "%g", 72 * SCALE);
    snprintf(out, sizeof out, "%s", to);
    char *const a[] = { (char *)mutool, "draw", "-q", "-F", "ppm", "-r", res, "-o", out, (char *)path, "1", NULL };
    return posix_spawn(&pid, mutool, NULL, NULL, a, environ) == 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

/* PDFium by its C interface, found by name: nothing here is built against it. */
static int by_pdfium(void *so, const char *path, const char *to) {
    void *(*load)(const char *, const char *) = (void *(*)(const char *, const char *))dlsym(so, "FPDF_LoadDocument");
    void *(*page)(void *, int) = (void *(*)(void *, int))dlsym(so, "FPDF_LoadPage");
    double (*width)(void *) = (double (*)(void *))dlsym(so, "FPDF_GetPageWidth"), (*height)(void *) = (double (*)(void *))dlsym(so, "FPDF_GetPageHeight");
    void *(*make)(int, int, int) = (void *(*)(int, int, int))dlsym(so, "FPDFBitmap_Create");
    int (*fill)(void *, int, int, int, int, unsigned long) = (int (*)(void *, int, int, int, int, unsigned long))dlsym(so, "FPDFBitmap_FillRect");
    void (*draw)(void *, void *, int, int, int, int, int, int) = (void (*)(void *, void *, int, int, int, int, int, int))dlsym(so, "FPDF_RenderPageBitmap");
    const uint8_t *(*bytes)(void *) = (const uint8_t *(*)(void *))dlsym(so, "FPDFBitmap_GetBuffer");
    int (*stride)(void *) = (int (*)(void *))dlsym(so, "FPDFBitmap_GetStride");
    void (*unmake)(void *) = (void (*)(void *))dlsym(so, "FPDFBitmap_Destroy"), (*unpage)(void *) = (void (*)(void *))dlsym(so, "FPDF_ClosePage"), (*unload)(void *) = (void (*)(void *))dlsym(so, "FPDF_CloseDocument");
    if (!load || !page || !width || !height || !make || !fill || !draw || !bytes || !stride || !unmake || !unpage || !unload) return -1;
    int rc = -1;
    void *d = load(path, NULL), *p = d ? page(d, 0) : NULL;
    if (p) {
        picture o = { (int)(width(p) * SCALE + 0.999), (int)(height(p) * SCALE + 0.999), NULL };
        void *b = make(o.w, o.h, 0);
        if (b && (o.rgb = malloc((size_t)o.w * (size_t)o.h * 3))) {
            fill(b, 0, 0, o.w, o.h, 0xFFFFFFFFul);
            draw(b, p, 0, 0, o.w, o.h, 0, 1);                          /* 1: annotations too */
            for (int y = 0; y < o.h; y++) for (int x = 0; x < o.w; x++) {
                const uint8_t *s = bytes(b) + (size_t)y * (size_t)stride(b) + 4 * (size_t)x;
                uint8_t *t = o.rgb + 3 * ((size_t)y * (size_t)o.w + (size_t)x);
                t[0] = s[2]; t[1] = s[1]; t[2] = s[0];
            }
            rc = ppm_write(to, &o);
        }
        free(o.rgb);
        if (b) unmake(b);
        unpage(p);
    }
    if (d) unload(d);
    return rc;
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int main(int argc, char **argv) {
    int draw = argc == 5 && strcmp(argv[1], "--draw") == 0;
    if (!draw && !((argc == 3 || argc == 4) && strcmp(argv[1], "--refs") == 0)) {
        fprintf(stderr, "usage: pdf-compare --draw <refs> <mutool> <libpdfium.so>\n       pdf-compare --refs <refs> [<report>]\n");
        return 2;
    }
    const char *refs = argv[2];
    char *name[256], path[700], a[1100], b[1100];
    int n = 0;
    DIR *dir = opendir(PAGES);
    for (struct dirent *e; dir && (e = readdir(dir)); ) {
        size_t l = strlen(e->d_name);
        if (n < 256 && l > 4 && strcmp(e->d_name + l - 4, ".pdf") == 0) name[n++] = strndup(e->d_name, l - 4);
    }
    if (dir) closedir(dir);
    if (!n) { fprintf(stderr, "pdf-compare: no pages in " PAGES ": run it from the tree's root\n"); return 2; }
    qsort(name, (size_t)n, sizeof *name, by_name);

    void *so = NULL;
    FILE *rep = stdout;
    pk_bundle data = { NULL, 0 };
    uint8_t *cjk = NULL;
    if (draw) {
        void (*init)(void) = NULL;
        mkdir(refs, 0755);
        snprintf(a, sizeof a, "%s/mupdf", refs); mkdir(a, 0755);
        snprintf(a, sizeof a, "%s/pdfium", refs); mkdir(a, 0755);
        if (!(so = dlopen(argv[4], RTLD_NOW)) || !(init = (void (*)(void))dlsym(so, "FPDF_InitLibrary"))) { fprintf(stderr, "pdf-compare: %s\n", dlerror()); return 1; }
        init();
    } else {
        data.cjk = cjk = slurp("libs/pdfkit/data/noto_sans_cjk_jp.otf", &data.cjk_len);
        if (argc == 4 && !(rep = fopen(argv[3], "w"))) { perror(argv[3]); return 1; }
    }
    int differ = 0, ambiguous = 0, same = 0, none = 0;
    for (int i = 0; i < n; i++) {
        snprintf(path, sizeof path, PAGES "/%s.pdf", name[i]);
        snprintf(a, sizeof a, "%s/mupdf/%s.ppm", refs, name[i]);
        snprintf(b, sizeof b, "%s/pdfium/%s.ppm", refs, name[i]);
        if (draw) {
            if (by_mupdf(argv[3], path, a) != 0) fprintf(stderr, "pdf-compare: MuPDF did not draw %s\n", name[i]);
            if (by_pdfium(so, path, b) != 0) fprintf(stderr, "pdf-compare: PDFium did not draw %s\n", name[i]);
            continue;
        }
        picture m, f, k;
        int hm = ppm_read(a, &m) == 0, hf = ppm_read(b, &f) == 0, hk = by_pdfkit(path, &data, &k) == 0;
        if (!hm || !hf) { if (!hk && !hm && !hf) { /* none of the three opens it: a locked file */ } else fprintf(rep, "no reference  %s\n", name[i]); none++; }
        else {
            double mf = apart(&m, &f), km = hk ? apart(&k, &m) : 1, kf = hk ? apart(&k, &f) : 1;
            const char *is = mf > PART ? "ambiguous" : km > PART && kf > PART ? "differs" : "agrees";
            if (is[0] == 'a' && is[1] == 'm') ambiguous++; else if (is[0] == 'd') differ++; else same++;
            if (is[0] != 'a' || is[1] == 'm') fprintf(rep, "%-9s  %-14s  from MuPDF %.1f%%, from PDFium %.1f%%, they from each other %.1f%%\n", is, name[i], km * 100, kf * 100, mf * 100);
        }
        free(m.rgb); free(f.rgb); free(k.rgb);
    }
    if (!draw) fprintf(rep, "%d agree, %d differ, %d ambiguous, %d with no reference\n", same, differ, ambiguous, none);
    if (rep != stdout && fclose(rep) != 0) return 1;
    for (int i = 0; i < n; i++) free(name[i]);
    free(cjk);
    return 0;
}
