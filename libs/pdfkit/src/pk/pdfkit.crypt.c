/*
 * Encrypted files (ISO 32000-2 §7.6): the standard security handler, revisions 2 to 6,
 * with RC4 and AES. A password is tried as the user's, then as the owner's, and an
 * empty one always.
 */
#include "pk/pdfkit.priv.h"

#include <mbedtls/aes.h>
#include <mbedtls/md5.h>
#include <mbedtls/sha256.h>
#include <mbedtls/sha512.h>

static const uint8_t PAD[33] = "\x28\xBF\x4E\x5E\x4E\x75\x8A\x41\x64\x00\x4E\x56\xFF\xFA\x01\x08\x2E\x2E\x00\xB6\xD0\x68\x3E\x80\x2F\x0C\xA9\xFE\x64\x53\x69\x7A";

static void rc4(const uint8_t *key, int kn, const uint8_t *in, uint8_t *out, size_t n) {
    uint8_t s[256], t;
    int i, j = 0;
    for (i = 0; i < 256; i++) s[i] = (uint8_t)i;
    for (i = 0; i < 256; i++) { j = (j + s[i] + key[i % kn]) & 255; t = s[i]; s[i] = s[j]; s[j] = t; }
    i = j = 0;
    for (size_t k = 0; k < n; k++) { i = (i + 1) & 255; j = (j + s[i]) & 255; t = s[i]; s[i] = s[j]; s[j] = t; out[k] = in[k] ^ s[(s[i] + s[j]) & 255]; }
}

/* AES-CBC, the vector first, the padding taken off: the length, or -1. */
static long aes_cbc(const uint8_t *key, int bits, const uint8_t *in, size_t n, uint8_t *out) {
    mbedtls_aes_context a;
    uint8_t iv[16];
    if (n < 16) return n ? -1 : 0;
    size_t m = (n - 16) / 16 * 16;
    if (!m) return 0;
    memcpy(iv, in, 16);
    mbedtls_aes_init(&a);
    int rc = mbedtls_aes_setkey_dec(&a, key, (unsigned)bits) || mbedtls_aes_crypt_cbc(&a, MBEDTLS_AES_DECRYPT, m, iv, in + 16, out);
    mbedtls_aes_free(&a);
    if (rc) return -1;
    int pad = out[m - 1];
    return (long)(pad >= 1 && pad <= 16 ? m - (size_t)pad : m);
}

long pk_decrypt(pk_document *d, int num, int gen, int aes, const uint8_t *in, size_t n, uint8_t **out) {
    uint8_t k[32 + 9], h[16];
    uint8_t *o = pk_aalloc(&d->a, n + 1);
    if (!o) return -1;
    *out = o;
    if (aes == 2) return aes_cbc(d->key, 256, in, n, o);
    memcpy(k, d->key, (size_t)d->key_len);
    int l = d->key_len;
    k[l++] = (uint8_t)num; k[l++] = (uint8_t)(num >> 8); k[l++] = (uint8_t)(num >> 16);
    k[l++] = (uint8_t)gen; k[l++] = (uint8_t)(gen >> 8);
    if (aes) { memcpy(k + l, "sAlT", 4); l += 4; }
    mbedtls_md5(k, (size_t)l, h);
    int kn = d->key_len + 5 < 16 ? d->key_len + 5 : 16;
    if (aes) return aes_cbc(h, 128, in, n, o);
    rc4(h, kn, in, o, n);
    return (long)n;
}

/* --- revisions 2 to 4 ------------------------------------------------------------------------ */

typedef struct { const uint8_t *o, *u, *oe, *ue, *id; size_t idn; int32_t p; int r, len, meta; } handler;

static void padded(const char *pw, uint8_t out[32]) {
    size_t n = strlen(pw);
    if (n > 32) n = 32;
    memcpy(out, pw, n);
    memcpy(out + n, PAD, 32 - n);
}

static int user_key(const handler *h, const uint8_t pad[32], uint8_t key[16]) {
    mbedtls_md5_context m;
    uint8_t d[16], p[4] = { (uint8_t)h->p, (uint8_t)(h->p >> 8), (uint8_t)(h->p >> 16), (uint8_t)((uint32_t)h->p >> 24) }, v[32];
    mbedtls_md5_init(&m);
    mbedtls_md5_starts(&m);
    mbedtls_md5_update(&m, pad, 32);
    mbedtls_md5_update(&m, h->o, 32);
    mbedtls_md5_update(&m, p, 4);
    mbedtls_md5_update(&m, h->id, h->idn);
    if (h->r >= 4 && !h->meta) mbedtls_md5_update(&m, (const uint8_t *)"\xFF\xFF\xFF\xFF", 4);
    mbedtls_md5_finish(&m, d);
    mbedtls_md5_free(&m);
    if (h->r >= 3) for (int i = 0; i < 50; i++) mbedtls_md5(d, (size_t)h->len, d);
    memcpy(key, d, 16);
    if (h->r == 2) { rc4(key, h->len, PAD, v, 32); return memcmp(v, h->u, 32) == 0; }
    mbedtls_md5_init(&m);
    mbedtls_md5_starts(&m);
    mbedtls_md5_update(&m, PAD, 32);
    mbedtls_md5_update(&m, h->id, h->idn);
    mbedtls_md5_finish(&m, v);
    mbedtls_md5_free(&m);
    for (int i = 0; i < 20; i++) {
        uint8_t k[16];
        for (int j = 0; j < h->len; j++) k[j] = (uint8_t)(key[j] ^ i);
        rc4(k, h->len, v, v, 16);
    }
    return memcmp(v, h->u, 16) == 0;
}

/* The user's password out of the owner's. */
static void from_owner(const handler *h, const char *pw, uint8_t pad[32]) {
    uint8_t d[16];
    padded(pw, pad);
    mbedtls_md5(pad, 32, d);
    if (h->r >= 3) for (int i = 0; i < 50; i++) mbedtls_md5(d, 16, d);
    memcpy(pad, h->o, 32);
    for (int i = h->r == 2 ? 0 : 19; i >= 0; i--) {
        uint8_t k[16];
        for (int j = 0; j < h->len; j++) k[j] = (uint8_t)(d[j] ^ i);
        rc4(k, h->len, pad, pad, 32);
    }
}

/* --- revisions 5 and 6 -------------------------------------------------------------------------- */

static void hash6(int r, const char *pw, size_t pn, const uint8_t salt[8], const uint8_t *u, uint8_t out[32]) {
    uint8_t in[127 + 8 + 48], k[64], block[64 * (127 + 64 + 48)], e[sizeof block];
    size_t n = 0;
    memcpy(in, pw, pn); n = pn;
    memcpy(in + n, salt, 8); n += 8;
    if (u) { memcpy(in + n, u, 48); n += 48; }
    mbedtls_sha256(in, n, k, 0);
    if (r < 6) { memcpy(out, k, 32); return; }
    size_t kn = 32;
    for (int i = 0; ; i++) {
        mbedtls_aes_context a;
        uint8_t iv[16];
        size_t one = pn + kn + (u ? 48 : 0);
        for (int j = 0; j < 64; j++) {
            uint8_t *b = block + (size_t)j * one;
            memcpy(b, pw, pn); memcpy(b + pn, k, kn);
            if (u) memcpy(b + pn + kn, u, 48);
        }
        memcpy(iv, k + 16, 16);
        mbedtls_aes_init(&a);
        mbedtls_aes_setkey_enc(&a, k, 128);
        mbedtls_aes_crypt_cbc(&a, MBEDTLS_AES_ENCRYPT, 64 * one, iv, block, e);
        mbedtls_aes_free(&a);
        int mod = 0;
        for (int j = 0; j < 16; j++) mod += e[j];
        mod %= 3;
        if (mod == 0) { mbedtls_sha256(e, 64 * one, k, 0); kn = 32; }
        else { mbedtls_sha512(e, 64 * one, k, mod == 1); kn = mod == 1 ? 48 : 64; }
        if (i >= 63 && e[64 * one - 1] <= i - 31) break;          /* round 64 on: the last byte says whether it is enough */
        if (i > 1000) break;
    }
    memcpy(out, k, 32);
}

static int key_256(const handler *h, const char *pw, uint8_t key[32]) {
    size_t pn = strlen(pw);
    uint8_t k[32], iv[16] = { 0 };
    const uint8_t *wrapped = NULL;
    if (pn > 127) pn = 127;
    hash6(h->r, pw, pn, h->u + 32, NULL, k);
    if (memcmp(k, h->u, 32) == 0) { hash6(h->r, pw, pn, h->u + 40, NULL, k); wrapped = h->ue; }
    else {
        hash6(h->r, pw, pn, h->o + 32, h->u, k);
        if (memcmp(k, h->o, 32) == 0) { hash6(h->r, pw, pn, h->o + 40, h->u, k); wrapped = h->oe; }
    }
    if (!wrapped) return 0;
    mbedtls_aes_context a;
    mbedtls_aes_init(&a);
    int rc = mbedtls_aes_setkey_dec(&a, k, 256) || mbedtls_aes_crypt_cbc(&a, MBEDTLS_AES_DECRYPT, 32, iv, wrapped, key);
    mbedtls_aes_free(&a);
    return rc == 0;
}

/* How a crypt filter reads: 0 RC4, 1 AES-128, 2 AES-256, -1 as it is, -2 not known. */
static int method(pk_document *d, pk_obj *enc, const char *which) {
    const char *nm = pk_name(pk_get(d, enc, which));
    if (!nm[0] || strcmp(nm, "Identity") == 0) return -1;
    pk_obj *cf = pk_get(d, pk_get(d, enc, "CF"), nm), *m = pk_get(d, cf, "CFM");
    return pk_name_is(m, "V2") ? 0 : pk_name_is(m, "AESV2") ? 1 : pk_name_is(m, "AESV3") ? 2 : pk_name_is(m, "None") ? -1 : -2;
}

pk_err pk_crypt_open(pk_document *d, const char *password) {
    pk_obj *e = pk_get(d, d->trailer, "Encrypt");
    if (!pk_isdict(e)) return PK_OK;
    if (d->encrypt) return PK_OK;
    if (!pk_name_is(pk_get(d, e, "Filter"), "Standard")) return PK_E_UNSUPPORTED;
    handler h = { .r = pk_toint(pk_get(d, e, "R"), 0), .meta = 1 };
    pk_obj *o = pk_get(d, e, "O"), *u = pk_get(d, e, "U"), *oe = pk_get(d, e, "OE"), *ue = pk_get(d, e, "UE"), *id = pk_at(d, pk_get(d, d->trailer, "ID"), 0), *em = pk_get(d, e, "EncryptMetadata");
    int v = pk_toint(pk_get(d, e, "V"), 0), bits = pk_toint(pk_get(d, e, "Length"), 40);
    if (bits < 40) bits *= 8;                                 /* some say it in bytes */
    h.len = v == 1 ? 5 : v == 4 ? 16 : v == 5 ? 32 : bits / 8;
    h.p = (int32_t)(uint32_t)(int64_t)pk_num(pk_get(d, e, "P"));
    if (em->type == PK_BOOL) h.meta = em->u.i != 0;
    if (id->type == PK_STRING) { h.id = (const uint8_t *)id->u.str.s; h.idn = id->u.str.n; } else h.id = (const uint8_t *)"";
    size_t want = h.r >= 5 ? 48 : 32;
    if (h.r < 2 || h.r > 6 || v < 1 || v > 5 || v == 3 || (v == 5) != (h.r >= 5) || h.len < 5 || (h.len > 16 && v != 5)) return PK_E_UNSUPPORTED;
    if (o->type != PK_STRING || u->type != PK_STRING || o->u.str.n < want || u->u.str.n < (h.r >= 5 ? 48u : h.r == 2 ? 32u : 16u)) return PK_E_SYNTAX;
    h.o = (const uint8_t *)o->u.str.s;
    h.u = (const uint8_t *)u->u.str.s;
    d->aes_stm = d->aes_str = 0;
    if (v >= 4) { d->aes_stm = method(d, e, "StmF"); d->aes_str = method(d, e, "StrF"); if (d->aes_stm == -2 || d->aes_str == -2) return PK_E_UNSUPPORTED; }
    if (h.r >= 5) {
        if (oe->type != PK_STRING || ue->type != PK_STRING || oe->u.str.n < 32 || ue->u.str.n < 32) return PK_E_SYNTAX;
        h.oe = (const uint8_t *)oe->u.str.s;
        h.ue = (const uint8_t *)ue->u.str.s;
    }
    int in = 0;
    for (int t = 0; t < 2 && !in; t++) {
        const char *pw = t ? password : "";
        uint8_t pad[32];
        if (!pw) break;
        if (h.r >= 5) { in = key_256(&h, pw, d->key); continue; }
        padded(pw, pad);
        in = user_key(&h, pad, d->key);
        if (!in) { from_owner(&h, pw, pad); in = user_key(&h, pad, d->key); }
    }
    if (!in) return PK_E_PASSWORD;
    d->encrypt = e;
    d->key_len = h.len;
    d->plain_meta = !h.meta;
    d->v = v;
    d->crypt = 1;
    /* What was read before the key was known was read encrypted. */
    for (int i = 0; i < d->n_xref; i++) if (d->xref[i].obj && d->xref[i].obj != e) d->xref[i].obj = NULL;
    if (d->repaired) { d->repaired = 0; if (pk_repair(d) != 0) return PK_E_SYNTAX; }
    return PK_OK;
}
