/*
 * sumkit's JSON reader, for the documents the summary model's converter is
 * handed whole (summary_pack.c): its configuration, its tokenizer and a tensor
 * file's header. jsmn tokenizes; this walks objects by key and turns strings
 * into C strings -- never truncated: a value that does not fit is refused.
 *
 * sumkit's own, because sumkit stands by itself (docs/STRUCTURE.md §3).
 */
#ifndef SK_JSON_H
#define SK_JSON_H

#include <stddef.h>
#include <stdint.h>

#define JSMN_HEADER
#include "jsmn.h"

/* A document tokenized: its text, which must outlive it, and its tokens. */
typedef struct {
    const char *js;
    jsmntok_t  *t;
    int         n;
} sk_json;

void sk_json_free(sk_json *d);
/* The index just past token `i`'s whole subtree. */
int  sk_json_skip(const sk_json *d, int i);
/* The value of `key` in the object at token `obj`, or -1. */
int  sk_json_get(const sk_json *d, int obj, const char *key);
/* The string at token `i`, unescaped into `out`: 0, or -1 if it is not a
 * string, carries a bad escape or a NUL, or does not fit `cap` whole. */
int  sk_json_str(const sk_json *d, int i, char *out, size_t cap);
/* 1 if token `i` is the literal `true`, or the string "true"; else 0. */
int  sk_json_true(const sk_json *d, int i);

/* JSON-unescape src[0..n) into dst: the byte count, or -1 (sk_json_str). */
long sk_json_unescape(const char *src, size_t n, char *dst, size_t cap);

#endif /* SK_JSON_H */
