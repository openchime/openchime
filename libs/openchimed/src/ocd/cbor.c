/* A minimal CBOR reader -- see cbor.h. */

#include "ocd/cbor.h"

#include <string.h>

int ocd_cbor_head(ocd_cbor *c, ocd_cbor_major *major, uint64_t *arg) {
    if (!c->p || c->p >= c->end) return -1;
    uint8_t b = *c->p++;
    *major = (ocd_cbor_major)(b >> 5);
    uint8_t ai = b & 31;
    if (ai < 24) { *arg = ai; return 0; }
    if (ai > 27) return -1;                      /* indefinite or reserved */
    size_t n = (size_t)1 << (ai - 24);
    if ((size_t)(c->end - c->p) < n) return -1;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) v = (v << 8) | *c->p++;
    *arg = v;
    return 0;
}

static int skip_depth(ocd_cbor *c, int depth) {
    if (depth > OCD_CBOR_MAX_DEPTH) return -1;
    ocd_cbor_major m; uint64_t a;
    if (ocd_cbor_head(c, &m, &a) != 0) return -1;
    switch (m) {
    case OCD_CBOR_UINT: case OCD_CBOR_NINT: case OCD_CBOR_SIMPLE: return 0;
    case OCD_CBOR_BYTES: case OCD_CBOR_TEXT:
        if ((uint64_t)(c->end - c->p) < a) return -1;
        c->p += a;
        return 0;
    case OCD_CBOR_ARRAY:
        for (uint64_t i = 0; i < a; i++) if (skip_depth(c, depth + 1) != 0) return -1;
        return 0;
    case OCD_CBOR_MAP:
        for (uint64_t i = 0; i < a; i++)
            if (skip_depth(c, depth + 1) != 0 || skip_depth(c, depth + 1) != 0) return -1;
        return 0;
    case OCD_CBOR_TAG:
        return skip_depth(c, depth + 1);
    }
    return -1;
}

int ocd_cbor_skip(ocd_cbor *c) { return skip_depth(c, 0); }

int ocd_cbor_string(ocd_cbor *c, ocd_cbor_major want, const uint8_t **ptr, size_t *len) {
    ocd_cbor_major m; uint64_t a;
    if (ocd_cbor_head(c, &m, &a) != 0 || m != want || (uint64_t)(c->end - c->p) < a) return -1;
    *ptr = c->p; *len = (size_t)a;
    c->p += a;
    return 0;
}

int ocd_cbor_int(ocd_cbor *c, int64_t *v) {
    ocd_cbor_major m; uint64_t a;
    if (ocd_cbor_head(c, &m, &a) != 0 || a > INT64_MAX) return -1;
    if (m == OCD_CBOR_UINT) { *v = (int64_t)a; return 0; }
    if (m == OCD_CBOR_NINT) { *v = -1 - (int64_t)a; return 0; }
    return -1;
}

int ocd_cbor_map_get(ocd_cbor c, const char *key, int64_t ikey, ocd_cbor *out) {
    ocd_cbor_major m; uint64_t n;
    if (ocd_cbor_head(&c, &m, &n) != 0 || m != OCD_CBOR_MAP) return -1;
    for (uint64_t i = 0; i < n; i++) {
        ocd_cbor k = c;
        int hit = 0;
        if (key) {
            const uint8_t *s; size_t l;
            ocd_cbor t = c;
            if (ocd_cbor_string(&t, OCD_CBOR_TEXT, &s, &l) == 0) hit = l == strlen(key) && memcmp(s, key, l) == 0;
        } else {
            int64_t v;
            ocd_cbor t = c;
            if (ocd_cbor_int(&t, &v) == 0) hit = v == ikey;
        }
        if (ocd_cbor_skip(&k) != 0) return -1;     /* past the key */
        if (hit) { *out = k; return 1; }
        if (ocd_cbor_skip(&k) != 0) return -1;     /* past its value */
        c = k;
    }
    return 0;
}
