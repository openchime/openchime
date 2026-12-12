/*
 * Packs the CMaps a PDF may name without carrying them (ISO 32000-2 §9.7.5.2, Table 116)
 * into the one file pdfkit reads them from, pdfkit.cmap.c's "PKCM1".
 *
 *   pdfcmaps <cmap-resources> libs/pdfkit/data/cmaps.bin
 *
 * <cmap-resources> is a checkout of Adobe's, whose licence goes with the result.
 */
#include "pk/pdfkit.tools.h"
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HV(n) n "-H", n "-V"
static const char *const WANT[] = {
    HV("GB-EUC"), HV("GBpc-EUC"), HV("GBK-EUC"), HV("GBKp-EUC"), HV("GBK2K"), HV("UniGB-UCS2"), HV("UniGB-UTF16"),
    HV("B5pc"), HV("HKscs-B5"), HV("ETen-B5"), HV("ETenms-B5"), HV("CNS-EUC"), HV("UniCNS-UCS2"), HV("UniCNS-UTF16"),
    "83pv-RKSJ-H", HV("90ms-RKSJ"), HV("90msp-RKSJ"), "90pv-RKSJ-H", HV("Add-RKSJ"), HV("EUC"), HV("Ext-RKSJ"), "H", "V",
    HV("UniJIS-UCS2"), HV("UniJIS-UCS2-HW"), HV("UniJIS-UTF16"),
    HV("KSC-EUC"), HV("KSCms-UHC"), HV("KSCms-UHC-HW"), "KSCpc-EUC-H", HV("UniKS-UCS2"), HV("UniKS-UTF16"), "UniAKR-UTF16-H",
};
static const char *const DIRS[] = { "Adobe-GB1-6", "Adobe-CNS1-7", "Adobe-Japan1-7", "Adobe-Korea1-2", "Adobe-KR-9" };

typedef struct { char name[32]; unsigned char *z; mz_ulong n; } entry;
static entry g_e[256];
static int g_n;

static uint8_t *text(const char *root, const char *name, size_t *n) {
    for (size_t i = 0; i < sizeof DIRS / sizeof DIRS[0]; i++) {
        char p[1024];
        snprintf(p, sizeof p, "%s/%s/CMap/%s", root, DIRS[i], name);
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        uint8_t *b = malloc(4u << 20);
        *n = b ? fread(b, 1, 4u << 20, f) : 0;
        fclose(f);
        return b;
    }
    return NULL;
}

static int add(pk_context *c, const char *root, const char *name) {
    for (int i = 0; i < g_n; i++) if (strcmp(g_e[i].name, name) == 0) return 0;
    if (g_n == 256 || strlen(name) > 31) return -1;
    entry *e = &g_e[g_n++];
    snprintf(e->name, sizeof e->name, "%s", name);
    size_t n = 0;
    uint8_t *b = text(root, name, &n);
    if (!b) { fprintf(stderr, "pdfcmaps: no %s\n", name); return -1; }
    char use[32];
    size_t on = 0;
    uint8_t *o = pk_cmap_packed(c, b, n, use, &on);
    int rc = o ? 0 : -1;
    if (!rc) {
        e->n = mz_compressBound((mz_ulong)on);
        e->z = malloc(e->n);
        if (!e->z || mz_compress2(e->z, &e->n, o, (mz_ulong)on, 9) != MZ_OK) rc = -1;
    }
    free(o);
    if (!rc && use[0]) rc = add(c, root, use);
    free(b);
    return rc;
}

static int by_name(const void *a, const void *b) { return strcmp(((const entry *)a)->name, ((const entry *)b)->name); }
static void le32(FILE *f, uint32_t v) { for (int i = 0; i < 4; i++) fputc((int)(v >> (8 * i) & 255), f); }

int main(int argc, char **argv) {
    pk_context *c = pk_new_context(NULL);
    if (argc != 3 || !c) { fprintf(stderr, "usage: pdfcmaps <cmap-resources> <out>\n"); return 2; }
    for (size_t i = 0; i < sizeof WANT / sizeof WANT[0]; i++) if (add(c, argv[1], WANT[i]) != 0) { fprintf(stderr, "pdfcmaps: %s\n", WANT[i]); return 1; }
    qsort(g_e, (size_t)g_n, sizeof g_e[0], by_name);
    FILE *f = fopen(argv[2], "wb");
    if (!f) { perror(argv[2]); return 1; }
    uint32_t at = 9 + 40 * (uint32_t)g_n;
    fwrite("PKCM1", 1, 5, f);
    le32(f, (uint32_t)g_n);
    for (int i = 0; i < g_n; i++) { fwrite(g_e[i].name, 1, 32, f); le32(f, at); le32(f, (uint32_t)g_e[i].n); at += (uint32_t)g_e[i].n; }
    for (int i = 0; i < g_n; i++) fwrite(g_e[i].z, 1, g_e[i].n, f);
    int bad = ferror(f);
    if (fclose(f) != 0 || bad) return 1;
    printf("%d CMaps, %u bytes\n", g_n, at);
    for (int i = 0; i < g_n; i++) free(g_e[i].z);
    pk_drop_context(c);
    return 0;
}
