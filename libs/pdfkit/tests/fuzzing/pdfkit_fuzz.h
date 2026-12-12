/* What pdfkit's harnesses share: a context small enough that no input takes a worker's
 * memory, and a clock that moves by work done, so a run is the same every time. */
#ifndef PK_FUZZ_H
#define PK_FUZZ_H

#include <stdio.h>
#include <stdlib.h>

#include "pk/pdfkit.h"

static uint64_t pk_fuzz_looks(void *n) { return ++*(uint64_t *)n; }
/* Looks are one in 64 of what the library counts as work. */
static inline pk_context *pk_fuzz_context(uint64_t *n, uint64_t looks) {
    pk_limits l = { .max_bytes = 16u << 20, .max_pixels = 1u << 20, .deadline_ms = looks, .now_ms = pk_fuzz_looks, .now_ctx = n };
    *n = 0;
    return pk_new_context(&l);
}
/* Dropped, and everything taken from it given back. */
static inline void pk_fuzz_done(pk_context *c, const char *who) {
    if (pk_bytes_held(c)) { fprintf(stderr, "%s: %zu bytes still held\n", who, pk_bytes_held(c)); abort(); }
    pk_drop_context(c);
}

#endif /* PK_FUZZ_H */
