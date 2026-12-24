/* WebAssembly modules for the suites, put together byte by byte, so a test
 * build needs no compiler for WebAssembly. Each is an app's shape
 * (docs/details/APPS.md §10): a memory, oc_alloc, oc_dispatch and the
 * functions given, with the imports asked for.
 *
 * The function types, by number:
 *   0 (i32) -> i32              oc_alloc, and a helper of that shape
 *   1 (i32, i32) -> i64         oc_dispatch
 *   2 () -> ()                  oc_init
 *   3 (i32, i32, i32, i32) -> i32   openchime.call
 *   4 (i32, i32) -> i32         openchime.result
 *   5 (i32) -> ()               a WASI call
 * Imported functions come first in the index space: call, then result, then
 * the WASI one, each when asked for. */
#ifndef OC_TEST_WASM_MOD_H
#define OC_TEST_WASM_MOD_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { WM_CALL = 1, WM_RESULT = 2, WM_WASI = 4 };

typedef struct {
    const char    *name;     /* exported as, or NULL */
    uint8_t        type;
    const uint8_t *body;     /* its locals, code and end */
    size_t         len;
} wm_func;

typedef struct {
    int            imports;              /* WM_* */
    uint32_t       pages, max_pages;     /* its memory; max 0 for none */
    int            no_memory;            /* exports no memory */
    uint8_t        mem_flags;            /* the memory's limits flags as written, or 0 for the usual */
    int            global;               /* one mutable i32, 0 to start */
    wm_func        f[6];
    int            nf;
    uint32_t       data_at;              /* bytes placed in memory at the start */
    const char    *data;
} wm_spec;

typedef struct { uint8_t *b; size_t n, cap; int bad; } wm_out;

static void wm_byte(wm_out *o, uint8_t v) { if (o->n < o->cap) o->b[o->n++] = v; else o->bad = 1; }
static void wm_bytes(wm_out *o, const void *p, size_t n) { for (size_t i = 0; i < n; i++) wm_byte(o, ((const uint8_t *)p)[i]); }
static void wm_u32(wm_out *o, uint32_t v) {
    do { uint8_t b = v & 0x7f; v >>= 7; wm_byte(o, (uint8_t)(b | (v ? 0x80 : 0))); } while (v);
}
static void wm_name(wm_out *o, const char *s) { wm_u32(o, (uint32_t)strlen(s)); wm_bytes(o, s, strlen(s)); }
/* A section: its id, then its contents (in `tmp`) with their length. */
static void wm_section(wm_out *o, uint8_t id, const wm_out *tmp) {
    wm_byte(o, id);
    wm_u32(o, (uint32_t)tmp->n);
    wm_bytes(o, tmp->b, tmp->n);
}

/* The module `s` into `out`: its length, or 0 when it does not fit. */
static size_t wm_build(const wm_spec *s, uint8_t *out, size_t cap) {
    static uint8_t scratch[16384];
    wm_out o = { out, 0, cap, 0 }, t;
    wm_bytes(&o, "\0asm\1\0\0\0", 8);

    static const uint8_t TYPES[] = {
        6,
        0x60, 1, 0x7f, 1, 0x7f,
        0x60, 2, 0x7f, 0x7f, 1, 0x7e,
        0x60, 0, 0,
        0x60, 4, 0x7f, 0x7f, 0x7f, 0x7f, 1, 0x7f,
        0x60, 2, 0x7f, 0x7f, 1, 0x7f,
        0x60, 1, 0x7f, 0,
    };
    t = (wm_out){ scratch, 0, sizeof scratch, 0 };
    wm_bytes(&t, TYPES, sizeof TYPES);
    wm_section(&o, 1, &t);

    uint32_t nimp = 0;
    if (s->imports) {
        t = (wm_out){ scratch, 0, sizeof scratch, 0 };
        uint32_t n = !!(s->imports & WM_CALL) + !!(s->imports & WM_RESULT) + !!(s->imports & WM_WASI);
        wm_u32(&t, n);
        if (s->imports & WM_CALL) { wm_name(&t, "openchime"); wm_name(&t, "call"); wm_byte(&t, 0); wm_u32(&t, 3); }
        if (s->imports & WM_RESULT) { wm_name(&t, "openchime"); wm_name(&t, "result"); wm_byte(&t, 0); wm_u32(&t, 4); }
        if (s->imports & WM_WASI) { wm_name(&t, "wasi_snapshot_preview1"); wm_name(&t, "proc_exit"); wm_byte(&t, 0); wm_u32(&t, 5); }
        wm_section(&o, 2, &t);
        nimp = n;
    }

    t = (wm_out){ scratch, 0, sizeof scratch, 0 };
    wm_u32(&t, (uint32_t)s->nf);
    for (int i = 0; i < s->nf; i++) wm_u32(&t, s->f[i].type);
    wm_section(&o, 3, &t);

    t = (wm_out){ scratch, 0, sizeof scratch, 0 };
    wm_u32(&t, 1);
    wm_byte(&t, s->mem_flags ? s->mem_flags : s->max_pages ? 1 : 0);
    wm_u32(&t, s->pages);
    if (s->max_pages) wm_u32(&t, s->max_pages);
    wm_section(&o, 5, &t);

    if (s->global) {
        static const uint8_t G[] = { 1, 0x7f, 1, 0x41, 0, 0x0b };
        t = (wm_out){ scratch, 0, sizeof scratch, 0 };
        wm_bytes(&t, G, sizeof G);
        wm_section(&o, 6, &t);
    }

    t = (wm_out){ scratch, 0, sizeof scratch, 0 };
    uint32_t nexp = s->no_memory ? 0 : 1;
    for (int i = 0; i < s->nf; i++) if (s->f[i].name) nexp++;
    wm_u32(&t, nexp);
    if (!s->no_memory) { wm_name(&t, "memory"); wm_byte(&t, 2); wm_u32(&t, 0); }
    for (int i = 0; i < s->nf; i++)
        if (s->f[i].name) { wm_name(&t, s->f[i].name); wm_byte(&t, 0); wm_u32(&t, nimp + (uint32_t)i); }
    wm_section(&o, 7, &t);

    t = (wm_out){ scratch, 0, sizeof scratch, 0 };
    wm_u32(&t, (uint32_t)s->nf);
    for (int i = 0; i < s->nf; i++) { wm_u32(&t, (uint32_t)s->f[i].len); wm_bytes(&t, s->f[i].body, s->f[i].len); }
    wm_section(&o, 10, &t);

    if (s->data) {
        t = (wm_out){ scratch, 0, sizeof scratch, 0 };
        wm_u32(&t, 1);
        wm_byte(&t, 0);
        wm_byte(&t, 0x41);
        /* i32.const takes a signed LEB: below 64 one byte, else as unsigned with room for the sign */
        uint32_t v = s->data_at;
        for (;;) {
            uint8_t b = v & 0x7f;
            v >>= 7;
            if (!v && !(b & 0x40)) { wm_byte(&t, b); break; }
            wm_byte(&t, (uint8_t)(b | 0x80));
        }
        wm_byte(&t, 0x0b);
        wm_name(&t, s->data);
        wm_section(&o, 11, &t);
    }
    return o.bad || t.bad ? 0 : o.n;
}

/* ---- function bodies -------------------------------------------------------------------- */

/* oc_alloc: always 1024. */
static const uint8_t WM_ALLOC[] = { 0x00, 0x41, 0x80, 0x08, 0x0b };
/* oc_alloc: an address past any memory, 0xfffffff0. */
static const uint8_t WM_ALLOC_WILD[] = { 0x00, 0x41, 0x70, 0x0b };
/* oc_dispatch: the input back. */
static const uint8_t WM_ECHO[] = { 0x00, 0x20, 0x00, 0xad, 0x42, 0x20, 0x86, 0x20, 0x01, 0xad, 0x84, 0x0b };
/* oc_dispatch: an answer 64 bytes long at 0xfffffff0. */
static const uint8_t WM_WILD[] = { 0x00, 0x41, 0x70, 0xad, 0x42, 0x20, 0x86, 0x42, 0xc0, 0x00, 0x84, 0x0b };
/* oc_dispatch: given nothing, an empty answer; else a loop that never ends and calls nothing. */
static const uint8_t WM_SPIN[] = { 0x00, 0x20, 0x01, 0x45, 0x04, 0x40, 0x42, 0x00, 0x0f, 0x0b,
                                   0x03, 0x40, 0x0c, 0x00, 0x0b, 0x00, 0x0b };
/* oc_init: the same loop. */
static const uint8_t WM_INIT_SPIN[] = { 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b };
/* oc_dispatch: 400,000 turns of a counting loop, then an empty answer. */
static const uint8_t WM_COUNT[] = { 0x01, 0x01, 0x7f, 0x03, 0x40, 0x20, 0x02, 0x41, 0x01, 0x6a, 0x22, 0x02,
                                    0x41, 0x80, 0xb5, 0x18, 0x49, 0x0d, 0x00, 0x0b, 0x42, 0x00, 0x0b };
/* oc_dispatch: given nothing, an empty answer; else memory grown 16 pages at a
 * time until it cannot be, then a trap. */
static const uint8_t WM_GROW[] = { 0x00, 0x20, 0x01, 0x45, 0x04, 0x40, 0x42, 0x00, 0x0f, 0x0b,
                                   0x03, 0x40, 0x41, 0x10, 0x40, 0x00, 0x41, 0x7f, 0x47, 0x0d, 0x00, 0x0b, 0x00, 0x0b };
/* A function of type 0 that calls itself without end; it is function 2. */
static const uint8_t WM_DOWN[] = { 0x00, 0x20, 0x00, 0x41, 0x01, 0x6a, 0x10, 0x02, 0x0b };
/* oc_dispatch: given nothing, an empty answer; else function 2. */
static const uint8_t WM_DEEP[] = { 0x00, 0x20, 0x01, 0x45, 0x04, 0x40, 0x42, 0x00, 0x0f, 0x0b,
                                   0x41, 0x00, 0x10, 0x02, 0x1a, 0x42, 0x00, 0x0b };
/* oc_init: the global set to 5. */
static const uint8_t WM_INIT[] = { 0x00, 0x41, 0x05, 0x24, 0x00, 0x0b };
/* oc_dispatch: as many bytes from 2048 as the global says. */
static const uint8_t WM_READY[] = { 0x00, 0x41, 0x80, 0x10, 0xad, 0x42, 0x20, 0x86, 0x23, 0x00, 0xad, 0x84, 0x0b };
/* oc_dispatch, with call as function 0 and result as 1: the input as both the
 * method and its arguments, then whatever result gives, written at 8192. */
static const uint8_t WM_CALLER[] = { 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x00, 0x20, 0x01, 0x10, 0x00, 0x1a,
                                     0x41, 0x80, 0xc0, 0x00, 0xad, 0x42, 0x20, 0x86,
                                     0x41, 0x80, 0xc0, 0x00, 0x41, 0x80, 0x20, 0x10, 0x01, 0xad, 0x84, 0x0b };

/* oc_dispatch: memory grown by as many pages as the input is long, an empty
 * answer; a trap when it cannot be. */
static const uint8_t WM_GROW_BY[] = { 0x00, 0x20, 0x01, 0x40, 0x00, 0x41, 0x7f, 0x46, 0x04, 0x40, 0x00, 0x0b, 0x42, 0x00, 0x0b };
/* oc_dispatch bodies using what an app's runtime is built without, each then an empty answer:
 * a SIMD v128.const; a reference type's ref.null; a tail call (return_call, of itself). */
static const uint8_t WM_SIMD[] = { 0x00, 0xfd, 0x0c, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0x1a, 0x42, 0x00, 0x0b };
static const uint8_t WM_REFTYPE[] = { 0x00, 0xd0, 0x70, 0x1a, 0x42, 0x00, 0x0b };
static const uint8_t WM_TAILCALL[] = { 0x00, 0x20, 0x00, 0x20, 0x01, 0x12, 0x01, 0x0b };

#define WM_F(n, t, b) { n, t, b, sizeof b }

#endif
