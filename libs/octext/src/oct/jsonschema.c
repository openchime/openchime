/* The API description's schema checker -- see jsonschema.h. */

#include "oct/jsonschema.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JS_DEPTH_MAX 96   /* a document nested deeper is refused, not followed */
#define JS_HOPS_MAX  32   /* `$ref`s followed in a row without a value consumed */

static int tok_is(const oct_json *d, int i, const char *s) {
    if (i < 0 || i >= d->n || d->t[i].type != JSMN_STRING) return 0;
    size_t l = strlen(s);
    return (size_t)(d->t[i].end - d->t[i].start) == l && !memcmp(d->js + d->t[i].start, s, l);
}

static size_t tok_len(const oct_json *d, int i) { return (size_t)(d->t[i].end - d->t[i].start); }

static void fail(oct_jsonschema_err *err, const char *path, const char *fmt, const char *a, const char *b) {
    if (!err) return;
    snprintf(err->path, sizeof err->path, "%s", path);
    snprintf(err->why, sizeof err->why, fmt, a ? a : "", b ? b : "");
}

/* What a value is, by JSON Schema's names: an integer is a number with no
 * fraction or exponent. */
static const char *type_of(const oct_json *d, int i) {
    const jsmntok_t *t = &d->t[i];
    switch (t->type) {
    case JSMN_OBJECT: return "object";
    case JSMN_ARRAY:  return "array";
    case JSMN_STRING: return "string";
    default: break;
    }
    char c = d->js[t->start];
    if (c == 't' || c == 'f') return "boolean";
    if (c == 'n') return "null";
    for (int p = t->start; p < t->end; p++)
        if (d->js[p] == '.' || d->js[p] == 'e' || d->js[p] == 'E') return "number";
    return "integer";
}

static int type_ok(const char *want, const char *have) {
    return !strcmp(want, have) || (!strcmp(want, "number") && !strcmp(have, "integer"));
}

static int known_type(const oct_json *d, int i) {
    static const char *const T[] = { "object", "array", "string", "integer", "number", "boolean", "null" };
    for (size_t k = 0; k < sizeof T / sizeof *T; k++)
        if (tok_is(d, i, T[k])) return 1;
    return 0;
}

/* Two values equal as JSON: the same kind and text, objects whatever their
 * keys' order. */
static int same(const oct_json *a, int i, const oct_json *b, int j) {
    const jsmntok_t *x = &a->t[i], *y = &b->t[j];
    if (x->type != y->type) return 0;
    if (x->type == JSMN_STRING || x->type == JSMN_PRIMITIVE)
        return tok_len(a, i) == tok_len(b, j) && !memcmp(a->js + x->start, b->js + y->start, tok_len(a, i));
    if (x->size != y->size) return 0;
    if (x->type == JSMN_ARRAY) {
        int p = i + 1, q = j + 1;
        for (int k = 0; k < x->size; k++) {
            if (!same(a, p, b, q)) return 0;
            p = oct_json_skip(a, p);
            q = oct_json_skip(b, q);
        }
        return 1;
    }
    int p = i + 1;
    for (int k = 0; k < x->size; k++) {
        char key[128];
        if (oct_json_str(a, p, key, sizeof key) != 0) return 0;
        int v = oct_json_get(b, j, key);
        if (v < 0 || !same(a, p + 1, b, v)) return 0;
        p = oct_json_skip(a, p + 1);
    }
    return 1;
}

int oct_jsonschema_ref(const oct_json *d, const char *ptr, size_t len) {
    if (!d->n || len < 1 || ptr[0] != '#') return -1;
    int at = 0;
    size_t i = 1;
    while (i < len) {
        if (ptr[i] != '/') return -1;
        char seg[128];
        size_t o = 0;
        for (i++; i < len && ptr[i] != '/'; i++) {
            char c = ptr[i];
            if (c == '~') {
                if (i + 1 >= len || (ptr[i + 1] != '0' && ptr[i + 1] != '1')) return -1;
                c = ptr[++i] == '0' ? '~' : '/';
            }
            if (o + 1 >= sizeof seg) return -1;
            seg[o++] = c;
        }
        seg[o] = '\0';
        if (d->t[at].type == JSMN_OBJECT) {
            at = oct_json_get(d, at, seg);
        } else if (d->t[at].type == JSMN_ARRAY) {
            char *end = NULL;
            long k = strtol(seg, &end, 10);
            if (!o || *end || k < 0 || k >= d->t[at].size) return -1;
            int p = at + 1;
            while (k-- > 0) p = oct_json_skip(d, p);
            at = p;
        } else {
            return -1;
        }
        if (at < 0) return -1;
    }
    return at;
}

/* The schema the `$ref` of the schema at `si` names: its token, -1 when it
 * has none, or -2 when it has one that names nothing. */
static int ref_of(const oct_json *s, int si) {
    if (s->t[si].type != JSMN_OBJECT) return -1;
    int r = oct_json_get(s, si, "$ref");
    if (r < 0) return -1;
    if (s->t[r].type != JSMN_STRING) return -2;
    int at = oct_jsonschema_ref(s, s->js + s->t[r].start, tok_len(s, r));
    return at < 0 ? -2 : at;
}

/* `path`/`seg` into `out`, cut short when it does not fit: a path only
 * names where a failure was. */
static void path_add(char *out, size_t cap, const char *path, const char *seg) {
    size_t n = strlen(path), m = strlen(seg);
    if (n >= cap) n = cap - 1;
    memcpy(out, path, n);
    if (n + 1 < cap) out[n++] = '/';
    if (m > cap - 1 - n) m = cap - 1 - n;
    memcpy(out + n, seg, m);
    out[n + m] = '\0';
}

static int check(const oct_json *s, int si, const oct_json *d, int vi, const char *path, int depth, int hops,
                 oct_jsonschema_err *err);

static int check_object(const oct_json *s, int si, const oct_json *d, int vi, const char *path, int depth,
                        oct_jsonschema_err *err) {
    int props = oct_json_get(s, si, "properties");
    int req = oct_json_get(s, si, "required");
    int addl = oct_json_get(s, si, "additionalProperties");
    if (req >= 0) {
        int p = req + 1;
        for (int k = 0; k < s->t[req].size; k++, p = oct_json_skip(s, p)) {
            char key[128];
            if (oct_json_str(s, p, key, sizeof key) != 0) { fail(err, path, "a required name is not a string", NULL, NULL); return -1; }
            if (oct_json_get(d, vi, key) < 0) { fail(err, path, "\"%s\" is missing", key, NULL); return -1; }
        }
    }
    int p = vi + 1;
    for (int k = 0; k < d->t[vi].size; k++) {
        char key[128], sub[256];
        if (oct_json_str(d, p, key, sizeof key) != 0) { fail(err, path, "a name is not a string", NULL, NULL); return -1; }
        path_add(sub, sizeof sub, path, key);
        int ps = props >= 0 ? oct_json_get(s, props, key) : -1;
        if (ps >= 0) {
            if (check(s, ps, d, p + 1, sub, depth + 1, 0, err) != 0) return -1;
        } else if (addl >= 0) {
            if (s->t[addl].type == JSMN_PRIMITIVE) {
                if (!oct_json_true(s, addl)) { fail(err, sub, "\"%s\" is not one of its fields", key, NULL); return -1; }
            } else if (check(s, addl, d, p + 1, sub, depth + 1, 0, err) != 0) {
                return -1;
            }
        }
        p = oct_json_skip(d, p + 1);
    }
    return 0;
}

static int check(const oct_json *s, int si, const oct_json *d, int vi, const char *path, int depth, int hops,
                 oct_jsonschema_err *err) {
    if (depth > JS_DEPTH_MAX) { fail(err, path, "nested too deeply", NULL, NULL); return -1; }
    if (s->t[si].type == JSMN_PRIMITIVE) {
        if (oct_json_true(s, si)) return 0;
        fail(err, path, "nothing is allowed here", NULL, NULL);
        return -1;
    }
    if (s->t[si].type != JSMN_OBJECT) { fail(err, path, "the schema is not an object", NULL, NULL); return -1; }
    int r = ref_of(s, si);
    if (r == -2) { fail(err, path, "a $ref that names nothing", NULL, NULL); return -1; }
    if (r >= 0) {
        if (hops >= JS_HOPS_MAX) { fail(err, path, "a $ref cycle", NULL, NULL); return -1; }
        if (check(s, r, d, vi, path, depth, hops + 1, err) != 0) return -1;
    }
    const char *have = type_of(d, vi);
    int t = oct_json_get(s, si, "type");
    if (t >= 0) {
        int ok = 0;
        if (s->t[t].type == JSMN_STRING) {
            char want[16];
            ok = oct_json_str(s, t, want, sizeof want) == 0 && type_ok(want, have);
        } else if (s->t[t].type == JSMN_ARRAY) {
            int p = t + 1;
            for (int k = 0; k < s->t[t].size && !ok; k++, p = oct_json_skip(s, p)) {
                char want[16];
                ok = oct_json_str(s, p, want, sizeof want) == 0 && type_ok(want, have);
            }
        }
        if (!ok) { fail(err, path, "is %s, not of the type asked", have, NULL); return -1; }
    }
    int e = oct_json_get(s, si, "enum");
    if (e >= 0) {
        int ok = 0, p = e + 1;
        for (int k = 0; k < s->t[e].size && !ok; k++, p = oct_json_skip(s, p)) ok = same(s, p, d, vi);
        if (!ok) { fail(err, path, "is not one of the values allowed", NULL, NULL); return -1; }
    }
    int c = oct_json_get(s, si, "const");
    if (c >= 0 && !same(s, c, d, vi)) { fail(err, path, "is not the value required", NULL, NULL); return -1; }
    if (d->t[vi].type == JSMN_OBJECT && check_object(s, si, d, vi, path, depth, err) != 0) return -1;
    int it = oct_json_get(s, si, "items");
    if (it >= 0 && d->t[vi].type == JSMN_ARRAY) {
        int p = vi + 1;
        for (int k = 0; k < d->t[vi].size; k++, p = oct_json_skip(d, p)) {
            char idx[16], sub[256];
            snprintf(idx, sizeof idx, "%d", k);
            path_add(sub, sizeof sub, path, idx);
            if (check(s, it, d, p, sub, depth + 1, 0, err) != 0) return -1;
        }
    }
    int o = oct_json_get(s, si, "oneOf");
    if (o >= 0) {
        int matched = 0, p = o + 1;
        oct_jsonschema_err first = { "", "" };
        for (int k = 0; k < s->t[o].size; k++, p = oct_json_skip(s, p)) {
            oct_jsonschema_err e1;
            if (check(s, p, d, vi, path, depth + 1, 0, &e1) == 0) matched++;
            else if (!first.why[0]) first = e1;
        }
        if (matched != 1) {
            if (!matched && err) *err = first;
            else fail(err, path, "matches more than one of oneOf", NULL, NULL);
            return -1;
        }
    }
    return 0;
}

int oct_jsonschema_check(const oct_json *sch, int si, const oct_json *doc, int vi, oct_jsonschema_err *err) {
    if (!sch || !doc || si < 0 || si >= sch->n || vi < 0 || vi >= doc->n) {
        fail(err, "", "nothing to check", NULL, NULL);
        return -1;
    }
    return check(sch, si, doc, vi, "", 0, 0, err);
}

/* --- what a schema may say --------------------------------------------------- */

static int annotation(const oct_json *s, int k) {
    static const char *const A[] = { "description", "title", "format", "default", "examples", "deprecated" };
    for (size_t i = 0; i < sizeof A / sizeof *A; i++)
        if (tok_is(s, k, A[i])) return 1;
    return tok_len(s, k) > 2 && !memcmp(s->js + s->t[k].start, "x-", 2);
}

static int supported(const oct_json *s, int si, const char *path, int depth, oct_jsonschema_err *err);

static int supported_list(const oct_json *s, int a, const char *path, int depth, oct_jsonschema_err *err) {
    int p = a + 1;
    for (int k = 0; k < s->t[a].size; k++, p = oct_json_skip(s, p)) {
        char idx[16], sub[256];
        snprintf(idx, sizeof idx, "%d", k);
        path_add(sub, sizeof sub, path, idx);
        if (supported(s, p, sub, depth + 1, err) != 0) return -1;
    }
    return 0;
}

static int supported(const oct_json *s, int si, const char *path, int depth, oct_jsonschema_err *err) {
    if (depth > JS_DEPTH_MAX) { fail(err, path, "nested too deeply", NULL, NULL); return -1; }
    if (s->t[si].type == JSMN_PRIMITIVE && !strcmp(type_of(s, si), "boolean")) return 0;   /* true or false */
    if (s->t[si].type != JSMN_OBJECT) { fail(err, path, "a schema is an object", NULL, NULL); return -1; }
    int p = si + 1;
    for (int k = 0; k < s->t[si].size; k++, p = oct_json_skip(s, p + 1)) {
        char key[64], sub[256];
        if (oct_json_str(s, p, key, sizeof key) != 0) { fail(err, path, "a keyword is not a string", NULL, NULL); return -1; }
        path_add(sub, sizeof sub, path, key);
        int v = p + 1;
        jsmntype_t vt = s->t[v].type;
        if (annotation(s, p)) continue;
        if (!strcmp(key, "type")) {
            int ok = vt == JSMN_STRING ? known_type(s, v) : vt == JSMN_ARRAY && s->t[v].size > 0;
            if (vt == JSMN_ARRAY) {
                int q = v + 1;
                for (int j = 0; j < s->t[v].size && ok; j++, q = oct_json_skip(s, q)) ok = known_type(s, q);
            }
            if (!ok) { fail(err, sub, "not a type JSON Schema names", NULL, NULL); return -1; }
        } else if (!strcmp(key, "properties")) {
            if (vt != JSMN_OBJECT) { fail(err, sub, "properties is an object", NULL, NULL); return -1; }
            int q = v + 1;
            for (int j = 0; j < s->t[v].size; j++, q = oct_json_skip(s, q + 1)) {
                char name[128], sub2[256];
                if (oct_json_str(s, q, name, sizeof name) != 0) { fail(err, sub, "a property's name", NULL, NULL); return -1; }
                path_add(sub2, sizeof sub2, sub, name);
                if (supported(s, q + 1, sub2, depth + 1, err) != 0) return -1;
            }
        } else if (!strcmp(key, "required")) {
            if (vt != JSMN_ARRAY) { fail(err, sub, "required is a list", NULL, NULL); return -1; }
            int q = v + 1;
            for (int j = 0; j < s->t[v].size; j++, q = oct_json_skip(s, q))
                if (s->t[q].type != JSMN_STRING) { fail(err, sub, "required lists names", NULL, NULL); return -1; }
        } else if (!strcmp(key, "items") || !strcmp(key, "additionalProperties")) {
            if (supported(s, v, sub, depth + 1, err) != 0) return -1;
        } else if (!strcmp(key, "enum")) {
            if (vt != JSMN_ARRAY || !s->t[v].size) { fail(err, sub, "enum is a list of values", NULL, NULL); return -1; }
        } else if (!strcmp(key, "const")) {
            continue;
        } else if (!strcmp(key, "oneOf")) {
            if (vt != JSMN_ARRAY || !s->t[v].size) { fail(err, sub, "oneOf is a list of schemas", NULL, NULL); return -1; }
            if (supported_list(s, v, sub, depth, err) != 0) return -1;
        } else if (!strcmp(key, "$ref")) {
            /* It resolves, and a chain of references reaches a schema that is
             * more than another reference. */
            int at = si;
            for (int hops = 0;; hops++) {
                int r = ref_of(s, at);
                if (r == -1) break;
                if (r < 0) { fail(err, sub, "a $ref that names nothing", NULL, NULL); return -1; }
                if (hops >= JS_HOPS_MAX || r == si) { fail(err, sub, "a $ref cycle", NULL, NULL); return -1; }
                at = r;
            }
        } else {
            fail(err, sub, "\"%s\" is a keyword this checker does not know", key, NULL);
            return -1;
        }
    }
    return 0;
}

int oct_jsonschema_supported(const oct_json *sch, int si, oct_jsonschema_err *err) {
    if (!sch || si < 0 || si >= sch->n) { fail(err, "", "no schema", NULL, NULL); return -1; }
    return supported(sch, si, "", 0, err);
}
