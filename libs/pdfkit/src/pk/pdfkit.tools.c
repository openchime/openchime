/*
 * What the tools need of the library's insides (pdfkit.tools.h).
 */
#include "pk/pdfkit.tools.h"

#include <stdio.h>
#include <stdlib.h>

#include "pk/pdfkit.priv.h"

uint8_t *pk_cmap_packed(pk_context *c, const uint8_t *text, size_t n, char use[32], size_t *len) {
    pk_arena a = { c, NULL };
    pk_buf o = { 0 };
    const char *on[1] = { NULL };
    uint8_t *r = NULL;
    pk_cmap *m = pk_read_cmap(c, &a, NULL, text, n, on);
    *len = 0;
    use[0] = 0;
    if (m && pk_pack_cmap(c, m, on[0], &o) && pk_ok(c) && (r = malloc(o.n))) {
        memcpy(r, o.p, *len = o.n);
        if (on[0]) snprintf(use, 32, "%s", on[0]);
    }
    pk_buf_drop(c, &o);
    pk_arena_drop(&a);
    return r;
}

const uint8_t *pk_stream_bytes(pk_document *d, int num, size_t *len) {
    pk_obj ref = { .type = PK_REF };
    ref.u.ref.num = num;
    pk_obj *s = pk_resolve(d, &ref);
    *len = s->type == PK_STREAM ? s->u.dict.len : 0;
    return s->type == PK_STREAM ? s->u.dict.data : NULL;
}
