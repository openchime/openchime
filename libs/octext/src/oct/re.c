/* The linkifier engine (re.h): a recursive-descent parser to a small tree,
 * compiled to NFA instructions, run as a Pike VM with capture slots. */
#include "oct/re.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NCAP (2 * (OCT_RE_GROUPS_MAX + 1))
#define PROG_MAX 2000          /* instructions: repeats are expanded, so bounded */

enum { I_CHAR, I_ANY, I_CLASS, I_SPLIT, I_JMP, I_SAVE, I_MATCH };
typedef struct { uint8_t op; uint8_t c; uint16_t cls; int x, y; } inst;

enum { N_CHAR, N_ANY, N_CLASS, N_CAT, N_ALT, N_STAR, N_PLUS, N_QUEST, N_GROUP, N_REPEAT, N_EMPTY };
typedef struct node { int kind; uint8_t c; int cls, group, m, n; struct node *a, *b; } node;

struct oct_re {
    inst    *prog;
    int      n;
    uint8_t (*classes)[32];
    int      n_classes;
    int      groups;
};

typedef struct {
    const char *p;
    size_t      at, len;
    int         groups;
    char       *why;
    size_t      wcap;
    int         failed;
    uint8_t   (*classes)[32];
    int         n_classes, cap_classes;
    node       *pool;
    int         n_nodes, cap_nodes;
} parser;

static node *mk(parser *ps, int kind) {
    if (ps->n_nodes == ps->cap_nodes) {
        int nc = ps->cap_nodes ? ps->cap_nodes * 2 : 64;
        /* Nodes point at nodes: grown as a pool of fixed blocks would be, the
         * whole pool is sized once from the pattern's length instead. */
        (void)nc;
        return NULL;
    }
    node *x = &ps->pool[ps->n_nodes++];
    memset(x, 0, sizeof *x);
    x->kind = kind;
    return x;
}

static void fail(parser *ps, const char *why) {
    if (!ps->failed && ps->why && ps->wcap) snprintf(ps->why, ps->wcap, "%s", why);
    ps->failed = 1;
}

static int peek(parser *ps) { return ps->at < ps->len ? (unsigned char)ps->p[ps->at] : -1; }

static int new_class(parser *ps) {
    if (ps->n_classes == ps->cap_classes) {
        int nc = ps->cap_classes ? ps->cap_classes * 2 : 8;
        uint8_t (*g)[32] = realloc(ps->classes, (size_t)nc * sizeof *g);
        if (!g) { fail(ps, "out of memory"); return -1; }
        ps->classes = g;
        ps->cap_classes = nc;
    }
    memset(ps->classes[ps->n_classes], 0, 32);
    return ps->n_classes++;
}

static void set_bit(uint8_t *set, int c) { set[c >> 3] |= (uint8_t)(1u << (c & 7)); }

static int is_word(int c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int is_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

/* `\d \w \s` (and negations) into `set`: 1 if `e` was one of them. */
static int add_shorthand(uint8_t *set, int e) {
    int neg = e == 'D' || e == 'W' || e == 'S';
    int k = neg ? e + 32 : e;
    if (k != 'd' && k != 'w' && k != 's') return 0;
    for (int c = 0; c < 256; c++) {
        int in = k == 'd' ? (c >= '0' && c <= '9') : k == 'w' ? is_word(c) : is_space(c);
        if (in != neg) set_bit(set, c);
    }
    return 1;
}

static int is_punct(int c) { return c > 32 && c < 127 && !is_word(c); }

static node *parse_alt(parser *ps);

static node *parse_class(parser *ps) {
    int ci = new_class(ps);
    if (ci < 0) return NULL;
    uint8_t *set = ps->classes[ci];
    int neg = 0;
    if (peek(ps) == '^') { neg = 1; ps->at++; }
    int any = 0;
    while (peek(ps) != -1 && (peek(ps) != ']' || !any)) {
        int c = peek(ps);
        ps->at++;
        if (c == '\\') {
            int e = peek(ps);
            if (e == -1) { fail(ps, "the pattern ends inside a class"); return NULL; }
            ps->at++;
            if (add_shorthand(set, e)) { any = 1; continue; }
            if (!is_punct(e)) { fail(ps, "unknown escape in a class"); return NULL; }
            c = e;
        }
        if (peek(ps) == '-' && ps->at + 1 < ps->len && ps->p[ps->at + 1] != ']') {
            ps->at++;
            int hi = (unsigned char)ps->p[ps->at++];
            if (hi == '\\') {
                if (ps->at >= ps->len) { fail(ps, "the pattern ends inside a class"); return NULL; }
                hi = (unsigned char)ps->p[ps->at++];
            }
            if (hi < c) { fail(ps, "a range in a class runs backwards"); return NULL; }
            for (int k = c; k <= hi; k++) set_bit(set, k);
        } else set_bit(set, c);
        any = 1;
    }
    if (peek(ps) != ']') { fail(ps, "a class is not closed with ]"); return NULL; }
    ps->at++;
    if (neg) for (int k = 0; k < 32; k++) set[k] = (uint8_t)~set[k];
    node *x = mk(ps, N_CLASS);
    if (x) x->cls = ci;
    return x;
}

static node *parse_atom(parser *ps) {
    int c = peek(ps);
    if (c == '(') {
        ps->at++;
        if (peek(ps) == '?') { fail(ps, "groups of the (?...) kind are not supported"); return NULL; }
        if (ps->groups >= OCT_RE_GROUPS_MAX) { fail(ps, "more than nine groups"); return NULL; }
        int g = ++ps->groups;
        node *in = parse_alt(ps);
        if (ps->failed) return NULL;
        if (peek(ps) != ')') { fail(ps, "a group is not closed with )"); return NULL; }
        ps->at++;
        node *x = mk(ps, N_GROUP);
        if (x) { x->group = g; x->a = in; }
        return x;
    }
    ps->at++;
    if (c == '[') return parse_class(ps);
    if (c == '.') return mk(ps, N_ANY);
    if (c == '\\') {
        int e = peek(ps);
        if (e == -1) { fail(ps, "the pattern ends with a backslash"); return NULL; }
        ps->at++;
        int ci = -1;
        if (e == 'd' || e == 'w' || e == 's' || e == 'D' || e == 'W' || e == 'S') {
            if ((ci = new_class(ps)) < 0) return NULL;
            add_shorthand(ps->classes[ci], e);
            node *x = mk(ps, N_CLASS);
            if (x) x->cls = ci;
            return x;
        }
        if (!is_punct(e)) { fail(ps, "unknown escape"); return NULL; }
        c = e;
    } else if (c == '^' || c == '$') { fail(ps, "anchors ^ and $ are not supported"); return NULL; }
    else if (c == '*' || c == '+' || c == '?' || c == '{') { fail(ps, "a repeat with nothing before it"); return NULL; }
    node *x = mk(ps, N_CHAR);
    if (x) x->c = (uint8_t)c;
    return x;
}

static int read_int(parser *ps, int *out) {
    int v = 0, any = 0;
    while (peek(ps) >= '0' && peek(ps) <= '9') { v = v * 10 + (peek(ps) - '0'); ps->at++; any = 1; if (v > 1000) v = 1000; }
    *out = v;
    return any;
}

static node *parse_repeat(parser *ps) {
    node *a = parse_atom(ps);
    if (ps->failed || !a) return a;
    for (;;) {
        int c = peek(ps);
        node *x = NULL;
        if (c == '*' || c == '+' || c == '?') {
            ps->at++;
            x = mk(ps, c == '*' ? N_STAR : c == '+' ? N_PLUS : N_QUEST);
        } else if (c == '{') {
            ps->at++;
            int m = 0, n = 0;
            if (!read_int(ps, &m)) { fail(ps, "a {repeat} needs a number"); return NULL; }
            n = m;
            if (peek(ps) == ',') {
                ps->at++;
                if (!read_int(ps, &n)) { fail(ps, "a {m,n} repeat needs its upper bound"); return NULL; }
            }
            if (peek(ps) != '}') { fail(ps, "a {repeat} is not closed with }"); return NULL; }
            ps->at++;
            if (n > OCT_RE_REPEAT_MAX) { fail(ps, "a repeat may go up to 50"); return NULL; }
            if (n < m) { fail(ps, "a {m,n} repeat has n smaller than m"); return NULL; }
            x = mk(ps, N_REPEAT);
            if (x) { x->m = m; x->n = n; }
        } else return a;
        if (!x) { fail(ps, "the pattern is too complex"); return NULL; }
        x->a = a;
        a = x;
    }
}

static node *parse_cat(parser *ps) {
    node *left = NULL;
    while (peek(ps) != -1 && peek(ps) != '|' && peek(ps) != ')') {
        node *r = parse_repeat(ps);
        if (ps->failed) return NULL;
        if (!left) { left = r; continue; }
        node *x = mk(ps, N_CAT);
        if (!x) { fail(ps, "the pattern is too complex"); return NULL; }
        x->a = left; x->b = r;
        left = x;
    }
    return left ? left : mk(ps, N_EMPTY);
}

static node *parse_alt(parser *ps) {
    node *left = parse_cat(ps);
    while (!ps->failed && peek(ps) == '|') {
        ps->at++;
        node *r = parse_cat(ps);
        if (ps->failed) return NULL;
        node *x = mk(ps, N_ALT);
        if (!x) { fail(ps, "the pattern is too complex"); return NULL; }
        x->a = left; x->b = r;
        left = x;
    }
    return left;
}

typedef struct { inst *prog; int n; int over; } code;

static int emit(code *c, uint8_t op) {
    if (c->n >= PROG_MAX) { c->over = 1; return PROG_MAX - 1; }
    memset(&c->prog[c->n], 0, sizeof c->prog[c->n]);
    c->prog[c->n].op = op;
    return c->n++;
}

static void gen(code *c, const node *x) {
    if (!x || c->over) return;
    int l1, l2;
    switch (x->kind) {
    case N_EMPTY: break;
    case N_CHAR:  l1 = emit(c, I_CHAR); c->prog[l1].c = x->c; break;
    case N_ANY:   emit(c, I_ANY); break;
    case N_CLASS: l1 = emit(c, I_CLASS); c->prog[l1].cls = (uint16_t)x->cls; break;
    case N_CAT:   gen(c, x->a); gen(c, x->b); break;
    case N_ALT:
        l1 = emit(c, I_SPLIT); c->prog[l1].x = c->n;
        gen(c, x->a);
        l2 = emit(c, I_JMP);
        c->prog[l1].y = c->n;
        gen(c, x->b);
        c->prog[l2].x = c->n;
        break;
    case N_STAR:
        l1 = emit(c, I_SPLIT); c->prog[l1].x = c->n;
        gen(c, x->a);
        l2 = emit(c, I_JMP); c->prog[l2].x = l1;
        c->prog[l1].y = c->n;
        break;
    case N_PLUS:
        l1 = c->n;
        gen(c, x->a);
        l2 = emit(c, I_SPLIT); c->prog[l2].x = l1; c->prog[l2].y = c->n;
        break;
    case N_QUEST:
        l1 = emit(c, I_SPLIT); c->prog[l1].x = c->n;
        gen(c, x->a);
        c->prog[l1].y = c->n;
        break;
    case N_GROUP:
        l1 = emit(c, I_SAVE); c->prog[l1].x = 2 * x->group;
        gen(c, x->a);
        l2 = emit(c, I_SAVE); c->prog[l2].x = 2 * x->group + 1;
        break;
    case N_REPEAT:
        for (int k = 0; k < x->m; k++) gen(c, x->a);
        for (int k = x->m; k < x->n; k++) {   /* a?a?...: the optional ones, greedy */
            l1 = emit(c, I_SPLIT); c->prog[l1].x = c->n;
            gen(c, x->a);
            c->prog[l1].y = c->n;
        }
        break;
    }
}

oct_re *oct_re_compile(const char *pattern, char *why, size_t why_cap) {
    if (why && why_cap) why[0] = '\0';
    size_t len = pattern ? strlen(pattern) : 0;
    if (!len) { if (why && why_cap) snprintf(why, why_cap, "the pattern is empty"); return NULL; }
    if (len > OCT_RE_PATTERN_MAX) { if (why && why_cap) snprintf(why, why_cap, "the pattern is longer than 200 bytes"); return NULL; }
    parser ps;
    memset(&ps, 0, sizeof ps);
    ps.p = pattern; ps.len = len; ps.why = why; ps.wcap = why_cap;
    ps.cap_nodes = (int)len * 3 + 8;
    ps.pool = calloc((size_t)ps.cap_nodes, sizeof *ps.pool);
    if (!ps.pool) { if (why && why_cap) snprintf(why, why_cap, "out of memory"); return NULL; }
    node *root = parse_alt(&ps);
    if (!ps.failed && ps.at < ps.len) fail(&ps, "an unmatched )");
    oct_re *re = NULL;
    if (!ps.failed && root) {
        code c = { calloc(PROG_MAX, sizeof(inst)), 0, 0 };
        if (c.prog) {
            int s0 = emit(&c, I_SAVE); c.prog[s0].x = 0;
            gen(&c, root);
            int s1 = emit(&c, I_SAVE); c.prog[s1].x = 1;
            emit(&c, I_MATCH);
        }
        if (!c.prog || c.over) {
            fail(&ps, c.prog ? "the pattern is too large once its repeats are spelled out" : "out of memory");
            free(c.prog);
        } else if ((re = calloc(1, sizeof *re)) != NULL) {
            re->prog = c.prog; re->n = c.n; re->groups = ps.groups;
            re->classes = ps.classes; re->n_classes = ps.n_classes;
            ps.classes = NULL;
        } else free(c.prog);
    }
    free(ps.classes);
    free(ps.pool);
    return re;
}

void oct_re_free(oct_re *re) {
    if (!re) return;
    free(re->prog);
    free(re->classes);
    free(re);
}

int oct_re_groups(const oct_re *re) { return re ? re->groups : 0; }

/* The Pike VM. A thread is a pc and its capture slots; each list holds a pc
 * once a step, so each step is bounded by the program's size. */
typedef struct { int pc; size_t caps[NCAP]; } thread;
typedef struct { thread *t; int n; } tlist;

/* `pc` and every state it reaches without reading, onto `l`, in priority
 * order. `st` is a stack of the program's size, `mark` the states already on
 * this list (by `gen`). */
static void add(const oct_re *re, tlist *l, int *mark, int gen, thread *st, int pc, const size_t *caps, size_t sp) {
    int top = 0;
    st[top].pc = pc; memcpy(st[top].caps, caps, sizeof st[top].caps); top++;
    while (top) {
        thread f = st[--top];
        if (mark[f.pc] == gen) continue;
        mark[f.pc] = gen;
        const inst *in = &re->prog[f.pc];
        if (in->op == I_JMP) { st[top].pc = in->x; memcpy(st[top].caps, f.caps, sizeof f.caps); top++; continue; }
        if (in->op == I_SPLIT) {   /* x first: pushed last */
            st[top].pc = in->y; memcpy(st[top].caps, f.caps, sizeof f.caps); top++;
            st[top].pc = in->x; memcpy(st[top].caps, f.caps, sizeof f.caps); top++;
            continue;
        }
        if (in->op == I_SAVE) {
            f.caps[in->x] = sp;
            st[top].pc = f.pc + 1; memcpy(st[top].caps, f.caps, sizeof f.caps); top++;
            continue;
        }
        l->t[l->n++] = f;
    }
}

int oct_re_search(const oct_re *re, const char *s, size_t len, size_t from, size_t *caps) {
    if (!re || !s || from > len) return 0;
    size_t cap = (size_t)re->n;
    tlist cur = { calloc(cap, sizeof(thread)), 0 }, nxt = { calloc(cap, sizeof(thread)), 0 };
    thread *st = calloc(2 * cap + 2, sizeof(thread));
    int *mark = calloc(cap, sizeof *mark);
    int found = 0, gen = 0;
    size_t best[NCAP], blank[NCAP];
    for (int i = 0; i < NCAP; i++) blank[i] = (size_t)-1;
    if (!cur.t || !nxt.t || !st || !mark) { free(cur.t); free(nxt.t); free(st); free(mark); return 0; }
    /* `mark` holds, for each state, the generation of the list it is on:
     * `cur` was built at `gen`, and a new start joins it at the same one, after
     * every thread already there, so an older start keeps its priority. */
    gen++;
    for (size_t sp = from; ; sp++) {
        if (!found) add(re, &cur, mark, gen, st, 0, blank, sp);
        if (!cur.n) break;
        int c = sp < len ? (unsigned char)s[sp] : -1;
        gen++;
        nxt.n = 0;
        for (int i = 0; i < cur.n; i++) {
            const thread *t = &cur.t[i];
            const inst *in = &re->prog[t->pc];
            int ok = 0;
            if (in->op == I_MATCH) {
                if (t->caps[1] > t->caps[0]) {   /* an empty match is not one */
                    found = 1;
                    memcpy(best, t->caps, sizeof best);
                    break;                       /* the threads after it rank lower */
                }
                continue;
            }
            if (in->op == I_CHAR) ok = c == in->c;
            else if (in->op == I_ANY) ok = c != -1 && c != '\n';
            else if (in->op == I_CLASS) ok = c != -1 && ((re->classes[in->cls][c >> 3] >> (c & 7)) & 1);
            if (ok) add(re, &nxt, mark, gen, st, t->pc + 1, t->caps, sp + 1);
        }
        tlist tmp = cur; cur = nxt; nxt = tmp;
        if (sp >= len) break;
    }
    free(cur.t); free(nxt.t); free(st); free(mark);
    if (found && caps) memcpy(caps, best, sizeof best);
    return found;
}
