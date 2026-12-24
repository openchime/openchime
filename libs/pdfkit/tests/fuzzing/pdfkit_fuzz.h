/* What pdfkit's harnesses share: a context small enough that no input takes a worker's
 * memory or goes on for long, and a run is the same every time. */
#ifndef PK_FUZZ_H
#define PK_FUZZ_H

#include <stdio.h>
#include <stdlib.h>

#include "pk/pdfkit.h"

static inline pk_context *pk_fuzz_context(uint64_t work) {
    pk_limits l = { .max_bytes = 16u << 20, .max_pixels = 1u << 20, .max_work = work };
    return pk_new_context(&l);
}
/* Dropped, and everything taken from it given back. */
static inline void pk_fuzz_done(pk_context *c, const char *who) {
    if (pk_bytes_held(c)) { fprintf(stderr, "%s: %zu bytes still held\n", who, pk_bytes_held(c)); abort(); }
    pk_drop_context(c);
}

#endif /* PK_FUZZ_H */
