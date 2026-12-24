/* A formula laid out for drawing (mathlayout.h, MARKDOWN.md §1f).
 *
 * Two passes. The parser turns the source into a small tree of nodes in a
 * fixed arena, refusing anything outside the subset. The layout walks the
 * tree, each node appending its pieces to the output at its own origin and
 * reporting its width, ascent and descent; its parent then moves those pieces
 * into place. Every distance is a proportion of the size it is set at. */

#include "oct/mathlayout.h"

#include <stdio.h>
#include <string.h>

enum { N_ROW = 1, N_SYM, N_FRAC, N_SQRT, N_SCRIPT, N_FENCE };
enum { NODES_MAX = 256, DEPTH_MAX = 12, NONE = -1 };

typedef struct {
    uint8_t kind;
    uint8_t italic;
    uint8_t op;        /* SYM: a binary operator or relation, spaced */
    uint8_t big;       /* SYM: a sum, product or integral */
    int     a, b, c;   /* ROW: first child; FRAC: a over b; SQRT: a, index b;
                        * SCRIPT: base a, superscript b, subscript c;
                        * FENCE: the body a */
    int     next;      /* the next node in a row */
    char    text[32];  /* SYM: what is shown; FENCE: left and right in text and text + 16 */
} node;

typedef struct {
    const char *s;
    size_t      i, n;
    node        nd[NODES_MAX];
    int         nn;
    int         bad;
} parser;

typedef struct { const char *name, *text; uint8_t op, big; } cmd;

static const cmd CMDS[] = {
    { "alpha", "\xCE\xB1", 0, 0 }, { "beta", "\xCE\xB2", 0, 0 }, { "gamma", "\xCE\xB3", 0, 0 },
    { "delta", "\xCE\xB4", 0, 0 }, { "epsilon", "\xCE\xB5", 0, 0 }, { "zeta", "\xCE\xB6", 0, 0 },
    { "eta", "\xCE\xB7", 0, 0 }, { "theta", "\xCE\xB8", 0, 0 }, { "iota", "\xCE\xB9", 0, 0 },
    { "kappa", "\xCE\xBA", 0, 0 }, { "lambda", "\xCE\xBB", 0, 0 }, { "mu", "\xCE\xBC", 0, 0 },
    { "nu", "\xCE\xBD", 0, 0 }, { "xi", "\xCE\xBE", 0, 0 }, { "omicron", "\xCE\xBF", 0, 0 },
    { "pi", "\xCF\x80", 0, 0 }, { "rho", "\xCF\x81", 0, 0 }, { "sigma", "\xCF\x83", 0, 0 },
    { "tau", "\xCF\x84", 0, 0 }, { "upsilon", "\xCF\x85", 0, 0 }, { "phi", "\xCF\x86", 0, 0 },
    { "chi", "\xCF\x87", 0, 0 }, { "psi", "\xCF\x88", 0, 0 }, { "omega", "\xCF\x89", 0, 0 },
    { "varepsilon", "\xCE\xB5", 0, 0 }, { "vartheta", "\xCF\x91", 0, 0 }, { "varphi", "\xCF\x95", 0, 0 },
    { "Gamma", "\xCE\x93", 0, 0 }, { "Delta", "\xCE\x94", 0, 0 }, { "Theta", "\xCE\x98", 0, 0 },
    { "Lambda", "\xCE\x9B", 0, 0 }, { "Xi", "\xCE\x9E", 0, 0 }, { "Pi", "\xCE\xA0", 0, 0 },
    { "Sigma", "\xCE\xA3", 0, 0 }, { "Upsilon", "\xCE\xA5", 0, 0 }, { "Phi", "\xCE\xA6", 0, 0 },
    { "Psi", "\xCE\xA8", 0, 0 }, { "Omega", "\xCE\xA9", 0, 0 },
    { "pm", "\xC2\xB1", 1, 0 }, { "times", "\xC3\x97", 1, 0 }, { "cdot", "\xE2\x8B\x85", 1, 0 },
    { "leq", "\xE2\x89\xA4", 1, 0 }, { "le", "\xE2\x89\xA4", 1, 0 },
    { "geq", "\xE2\x89\xA5", 1, 0 }, { "ge", "\xE2\x89\xA5", 1, 0 },
    { "neq", "\xE2\x89\xA0", 1, 0 }, { "ne", "\xE2\x89\xA0", 1, 0 },
    { "approx", "\xE2\x89\x88", 1, 0 }, { "infty", "\xE2\x88\x9E", 0, 0 },
    { "sum", "\xE2\x88\x91", 0, 1 }, { "prod", "\xE2\x88\x8F", 0, 1 }, { "int", "\xE2\x88\xAB", 0, 1 },
};

static int new_node(parser *p, int kind) {
    if (p->nn >= NODES_MAX) { p->bad = 1; return NONE; }
    node *n = &p->nd[p->nn];
    memset(n, 0, sizeof *n);
    n->kind = (uint8_t)kind;
    n->a = n->b = n->c = n->next = NONE;
    return p->nn++;
}

static void skip_space(parser *p) {
    while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r')) p->i++;
}

static int sym(parser *p, const char *text, size_t len, int italic, int op, int big) {
    int k = new_node(p, N_SYM);
    if (k == NONE) return NONE;
    if (len >= sizeof p->nd[k].text) { p->bad = 1; return NONE; }
    memcpy(p->nd[k].text, text, len);
    p->nd[k].text[len] = 0;
    p->nd[k].italic = (uint8_t)italic; p->nd[k].op = (uint8_t)op; p->nd[k].big = (uint8_t)big;
    return k;
}

static int parse_row(parser *p, char stop, int depth);
static int parse_atom(parser *p, int depth, int one_char);

/* A command's name at p->i, past its backslash: letters, or one other character. */
static size_t cmd_name(parser *p, const char **name) {
    size_t s = p->i, e = s;
    while (e < p->n && ((p->s[e] >= 'a' && p->s[e] <= 'z') || (p->s[e] >= 'A' && p->s[e] <= 'Z'))) e++;
    if (e == s && e < p->n) e++;
    *name = p->s + s;
    p->i = e;
    return e - s;
}

static int is_cmd(const char *name, size_t len, const char *want) {
    return strlen(want) == len && memcmp(name, want, len) == 0;
}

/* `{…}`, or one command or character: what `^`, `_`, `\frac` and `\sqrt` take. */
static int parse_arg(parser *p, int depth) {
    skip_space(p);
    if (p->i >= p->n) { p->bad = 1; return NONE; }
    if (p->s[p->i] == '{') {
        p->i++;
        int r = parse_row(p, '}', depth + 1);
        if (p->bad || p->i >= p->n || p->s[p->i] != '}') { p->bad = 1; return NONE; }
        p->i++;
        return r;
    }
    return parse_atom(p, depth + 1, 1);
}

/* The delimiter after `\left` or `\right`: its text (empty for `.`) into out. */
static int fence_delim(parser *p, char *out) {
    skip_space(p);
    if (p->i >= p->n) return 0;
    char ch = p->s[p->i++];
    if (ch == '.') { out[0] = 0; return 1; }
    if (ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == '|') { out[0] = ch; out[1] = 0; return 1; }
    return 0;
}

static int parse_command(parser *p, int depth) {
    const char *name;
    size_t len = cmd_name(p, &name);
    if (is_cmd(name, len, "frac")) {
        int k = new_node(p, N_FRAC);
        if (k == NONE) return NONE;
        int a = parse_arg(p, depth), b = p->bad ? NONE : parse_arg(p, depth);
        p->nd[k].a = a; p->nd[k].b = b;
        return k;
    }
    if (is_cmd(name, len, "sqrt")) {
        int k = new_node(p, N_SQRT);
        if (k == NONE) return NONE;
        skip_space(p);
        if (p->i < p->n && p->s[p->i] == '[') {
            p->i++;
            p->nd[k].b = parse_row(p, ']', depth + 1);
            if (p->bad || p->i >= p->n || p->s[p->i] != ']') { p->bad = 1; return NONE; }
            p->i++;
        }
        p->nd[k].a = parse_arg(p, depth);
        return k;
    }
    if (is_cmd(name, len, "left")) {
        int k = new_node(p, N_FENCE);
        if (k == NONE) return NONE;
        if (!fence_delim(p, p->nd[k].text)) { p->bad = 1; return NONE; }
        p->nd[k].a = parse_row(p, '\\', depth + 1);       /* up to its \right */
        if (p->bad || p->i >= p->n) { p->bad = 1; return NONE; }
        p->i++;
        if (cmd_name(p, &name) != 5 || memcmp(name, "right", 5) != 0 || !fence_delim(p, p->nd[k].text + 16)) {
            p->bad = 1; return NONE;
        }
        return k;
    }
    for (size_t q = 0; q < sizeof CMDS / sizeof CMDS[0]; q++)
        if (is_cmd(name, len, CMDS[q].name)) {
            /* Lower-case Greek is a variable, set in italic like a Latin letter. */
            int italic = CMDS[q].text[0] == '\xCE' || CMDS[q].text[0] == '\xCF';
            italic = italic && name[0] >= 'a' && name[0] <= 'z';
            return sym(p, CMDS[q].text, strlen(CMDS[q].text), italic, CMDS[q].op, CMDS[q].big);
        }
    p->bad = 1;                                            /* outside the subset */
    return NONE;
}

/* One atom. `one_char`: a single digit rather than a run (`x^23` is x², 3). */
static int parse_atom(parser *p, int depth, int one_char) {
    if (depth > DEPTH_MAX) { p->bad = 1; return NONE; }
    skip_space(p);
    if (p->i >= p->n) { p->bad = 1; return NONE; }
    unsigned char ch = (unsigned char)p->s[p->i];
    if (ch == '{') return parse_arg(p, depth);
    if (ch == '\\') { p->i++; return parse_command(p, depth); }
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) { p->i++; return sym(p, p->s + p->i - 1, 1, 1, 0, 0); }
    if (ch >= '0' && ch <= '9') {
        size_t s = p->i;
        p->i++;
        while (!one_char && p->i < p->n && p->i - s < 24 &&
               ((p->s[p->i] >= '0' && p->s[p->i] <= '9') || (p->s[p->i] == '.' && p->i + 1 < p->n &&
                                                             p->s[p->i + 1] >= '0' && p->s[p->i + 1] <= '9')))
            p->i++;
        return sym(p, p->s + s, p->i - s, 0, 0, 0);
    }
    p->i++;
    switch (ch) {
    case '-': return sym(p, "\xE2\x88\x92", 3, 0, 1, 0);   /* a minus sign, not a hyphen */
    case '+': case '=': case '<': case '>': case '*': return sym(p, (const char *)&p->s[p->i - 1], 1, 0, 1, 0);
    case '\'': return sym(p, "\xE2\x80\xB2", 3, 0, 0, 0);  /* a prime */
    case '(': case ')': case '[': case ']': case ',': case ';': case ':': case '!': case '/': case '|': case '.':
        return sym(p, (const char *)&p->s[p->i - 1], 1, 0, 0, 0);
    default: break;
    }
    if (ch >= 0xC0 && ch < 0xF8) {                          /* a character typed as itself: π, ∞ */
        size_t s = p->i - 1, k = ch >= 0xF0 ? 4 : ch >= 0xE0 ? 3 : 2;
        if (s + k > p->n) { p->bad = 1; return NONE; }
        for (size_t q = 1; q < k; q++) if (((unsigned char)p->s[s + q] & 0xC0) != 0x80) { p->bad = 1; return NONE; }
        p->i = s + k;
        return sym(p, p->s + s, k, 0, 0, 0);
    }
    p->bad = 1;                                            /* `&`, `#`, `%`, `~`, `$`, `}` and the like */
    return NONE;
}

/* Atoms up to `stop` (not consumed) or the end, each with any `^` and `_`. */
static int parse_row(parser *p, char stop, int depth) {
    int row = new_node(p, N_ROW), last = NONE;
    if (row == NONE || depth > DEPTH_MAX) { p->bad = 1; return NONE; }
    for (;;) {
        skip_space(p);
        if (p->bad || p->i >= p->n) break;
        char ch = p->s[p->i];
        if (stop && ch == stop) {
            if (stop != '\\' || (p->i + 6 <= p->n && memcmp(p->s + p->i, "\\right", 6) == 0)) break;
        }
        if (ch == '}') { p->bad = 1; break; }   /* a closing brace with nothing open */
        int at;
        if (ch == '^' || ch == '_') at = sym(p, "", 0, 0, 0, 0);   /* a script on nothing */
        else at = parse_atom(p, depth, 0);
        if (p->bad) break;
        for (;;) {
            skip_space(p);
            if (p->i >= p->n || (p->s[p->i] != '^' && p->s[p->i] != '_')) break;
            char which = p->s[p->i++];
            if (p->nd[at].kind != N_SCRIPT) {
                int sc = new_node(p, N_SCRIPT);
                if (sc == NONE) break;
                p->nd[sc].a = at;
                at = sc;
            }
            int *slot = which == '^' ? &p->nd[at].b : &p->nd[at].c;
            if (*slot != NONE) { p->bad = 1; break; }        /* a double script */
            int arg = parse_arg(p, depth);
            if (p->bad) break;
            *slot = arg;
        }
        if (p->bad) break;
        if (last == NONE) p->nd[row].a = at; else p->nd[last].next = at;
        last = at;
    }
    return row;
}

/* ---- layout -------------------------------------------------------------- */

typedef struct {
    oct_math_box     *out;
    oct_math_measure  measure;
    void             *user;
    float             base;      /* the formula's own size */
    int               display;
    int               bad;
} layer;

typedef struct { float w, asc, desc; } dims;

static float script_size(const layer *L, float size) {
    float s = size * 0.7f, floor = L->base * 0.5f;
    return s < floor ? floor : s;
}

static oct_math_item *push(layer *L, int kind) {
    if (L->out->n >= OCT_MATH_ITEMS_MAX) { L->bad = 1; return NULL; }
    oct_math_item *it = &L->out->item[L->out->n++];
    memset(it, 0, sizeof *it);
    it->kind = (uint8_t)kind;
    return it;
}

static void shift(layer *L, int from, float dx, float dy) {
    for (int k = from; k < L->out->n; k++) { L->out->item[k].x += dx; L->out->item[k].y += dy; }
}

static float thick(float size) { float t = size * 0.06f; return t < 1.0f ? 1.0f : t; }

static dims text_at(layer *L, const char *t, float size, int italic) {
    dims d = { 0, size * 0.72f, size * 0.22f };
    if (!t[0]) { d.asc = d.desc = 0; return d; }
    oct_math_item *it = push(L, OCT_MATH_TEXT);
    if (!it) return d;
    snprintf(it->text, sizeof it->text, "%s", t);
    it->size = size; it->italic = (uint8_t)italic;
    d.w = L->measure(L->user, t, size, italic);
    if (italic) d.w += size * 0.04f;                       /* room for the slant */
    return d;
}

static dims lay(layer *L, const parser *p, int k, float size);

static dims lay_row(layer *L, const parser *p, int k, float size) {
    dims d = { 0, size * 0.72f, size * 0.22f };
    int first = 1;
    for (int c = p->nd[k].a; c != NONE && !L->bad; c = p->nd[c].next) {
        const node *n = &p->nd[c];
        int spaced = n->kind == N_SYM && n->op && !first;    /* a leading minus is a sign */
        float gap = spaced ? size * 0.22f : 0;
        int from = L->out->n;
        dims e = lay(L, p, c, size);
        shift(L, from, d.w + gap, 0);
        d.w += gap + e.w + gap;
        if (e.asc > d.asc) d.asc = e.asc;
        if (e.desc > d.desc) d.desc = e.desc;
        first = 0;
    }
    return d;
}

static dims lay(layer *L, const parser *p, int k, float size) {
    dims d = { 0, size * 0.72f, size * 0.22f };
    if (k == NONE || L->bad) return d;
    const node *n = &p->nd[k];
    switch (n->kind) {
    case N_ROW: return lay_row(L, p, k, size);
    case N_SYM:
        if (n->big) {
            float bs = size * (L->display && size >= L->base ? 1.5f : 1.15f);
            int from = L->out->n;
            d = text_at(L, n->text, bs, 0);
            /* Centred on the maths axis rather than sitting on the baseline. */
            float dy = (bs - size) * 0.3f;
            shift(L, from, 0, dy);
            d.asc = bs * 0.72f - dy; d.desc = bs * 0.22f + dy;
            d.w += size * 0.1f;
            return d;
        }
        return text_at(L, n->text, size, n->italic);
    case N_SCRIPT: {
        dims b = lay(L, p, n->a, size), sup = { 0, 0, 0 }, sub = { 0, 0, 0 };
        float ss = script_size(L, size), x = b.w + size * 0.03f;
        float up = b.asc - ss * 0.35f, down = b.desc + ss * 0.1f;
        if (up < size * 0.38f) up = size * 0.38f;
        if (down < size * 0.18f) down = size * 0.18f;
        if (n->b != NONE && n->c != NONE && down < size * 0.3f) down = size * 0.3f;
        if (n->b != NONE) { int from = L->out->n; sup = lay(L, p, n->b, ss); shift(L, from, x, -up); }
        if (n->c != NONE) { int from = L->out->n; sub = lay(L, p, n->c, ss); shift(L, from, x, down); }
        d.w = x + (sup.w > sub.w ? sup.w : sub.w) + size * 0.04f;
        d.asc = b.asc; d.desc = b.desc;
        if (n->b != NONE && up + sup.asc > d.asc) d.asc = up + sup.asc;
        if (n->c != NONE && down + sub.desc > d.desc) d.desc = down + sub.desc;
        return d;
    }
    case N_FRAC: {
        float fs = L->display && size >= L->base ? size : script_size(L, size);
        float axis = size * 0.26f, t = thick(size), gap = size * 0.12f, pad = size * 0.1f;
        int f0 = L->out->n;
        dims a = lay(L, p, n->a, fs);
        int f1 = L->out->n;
        dims b = lay(L, p, n->b, fs);
        float w = (a.w > b.w ? a.w : b.w) + 2 * pad;
        float ya = -(axis + t / 2 + gap + a.desc), yb = -axis + t / 2 + gap + b.asc;
        for (int q = f0; q < f1; q++) { L->out->item[q].x += (w - a.w) / 2; L->out->item[q].y += ya; }
        shift(L, f1, (w - b.w) / 2, yb);
        oct_math_item *r = push(L, OCT_MATH_RULE);
        if (r) { r->x = pad * 0.5f; r->y = -axis - t / 2; r->w = w - pad; r->h = t; }
        d.w = w;
        d.asc = -ya + a.asc;
        d.desc = yb + b.desc;
        return d;
    }
    case N_SQRT: {
        float t = thick(size), gap = size * 0.1f, rw = size * 0.55f, x0 = 0;
        int i0 = L->out->n;
        dims ix = { 0, 0, 0 };
        if (n->b != NONE) ix = lay(L, p, n->b, script_size(L, script_size(L, size)));
        int b0 = L->out->n;
        dims b = lay(L, p, n->a, size);
        float top = -(b.asc + gap + t / 2), bot = b.desc, mid = bot - 0.42f * (bot - top);
        if (n->b != NONE && ix.w > rw * 0.6f) x0 = ix.w - rw * 0.6f;
        for (int q = i0; q < b0; q++) { L->out->item[q].x += 0; L->out->item[q].y += mid - size * 0.12f - ix.desc; }
        shift(L, b0, x0 + rw + size * 0.05f, 0);
        float pts[4][2] = { { x0, mid }, { x0 + rw * 0.35f, bot }, { x0 + rw, top },
                            { x0 + rw + size * 0.05f + b.w + size * 0.08f, top } };
        for (int q = 0; q < 3; q++) {
            oct_math_item *l = push(L, OCT_MATH_LINE);
            if (!l) break;
            l->x = pts[q][0]; l->y = pts[q][1]; l->w = pts[q + 1][0] - pts[q][0]; l->h = pts[q + 1][1] - pts[q][1];
            l->size = q == 0 ? t * 0.8f : t;
        }
        d.w = pts[3][0] + size * 0.04f;
        d.asc = -top + t;
        d.desc = bot + t / 2;
        if (n->b != NONE) {
            float ia = -(mid - size * 0.12f - ix.desc) + ix.asc;
            if (ia > d.asc) d.asc = ia;
        }
        return d;
    }
    case N_FENCE: {
        int b0 = L->out->n;
        dims b = lay(L, p, n->a, size);
        float ch = b.asc + b.desc, ds = ch / 0.95f;
        if (ds < size) ds = size;
        if (ds > size * 4) ds = size * 4;
        float c = (b.desc - b.asc) / 2, y = c + ds * 0.25f;
        /* The body was laid out first, to know how tall the delimiters must be;
         * it moves right past the left one. */
        int b1 = L->out->n;
        float x = 0;
        if (n->text[0]) {
            dims l = text_at(L, n->text, ds, 0);
            shift(L, b1, 0, y);
            x = l.w + size * 0.04f;
        }
        for (int q = b0; q < b1; q++) L->out->item[q].x += x;
        float w = x + b.w;
        if (n->text[16]) {
            int from = L->out->n;
            dims r = text_at(L, n->text + 16, ds, 0);
            shift(L, from, w + size * 0.04f, y);
            w += size * 0.04f + r.w;
        }
        d.w = w;
        d.asc = b.asc; d.desc = b.desc;
        if (n->text[0] || n->text[16]) {
            if (ds * 0.75f - y > d.asc) d.asc = ds * 0.75f - y;
            if (y + ds * 0.25f > d.desc) d.desc = y + ds * 0.25f;
        }
        return d;
    }
    default: L->bad = 1; return d;
    }
}

int oct_math_layout(const char *src, size_t len, float size, int display,
                    oct_math_measure measure, void *user, oct_math_box *out) {
    static parser p;   /* one formula at a time, from the frontend's one thread */
    if (!src || !out || !measure || size <= 0 || len == 0 || len > OCT_MATH_SRC_MAX) return 0;
    memset(out, 0, sizeof *out);
    p.s = src; p.n = len; p.i = 0; p.nn = 0; p.bad = 0;
    int root = parse_row(&p, 0, 0);
    if (p.bad || root == NONE || p.i != p.n || p.nd[root].a == NONE) return 0;
    layer L = { out, measure, user, size, display, 0 };
    float pad = size * 0.08f;
    dims d = lay(&L, &p, root, size);
    if (L.bad) { memset(out, 0, sizeof *out); return 0; }
    shift(&L, 0, pad, 0);
    out->w = d.w + 2 * pad;
    out->ascent = d.asc;
    out->descent = d.desc;
    return 1;
}
