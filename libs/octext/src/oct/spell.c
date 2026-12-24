/* Spellcheck (spell.h).
 *
 * The list is the build's (tools/build/spell_words.sh): a line per word, its
 * commonness as one digit and then the word, sorted bytewise. Indexed once, on
 * first use, so a word is a binary search. Suggestions are asked for one word
 * at a time, when a person opens its menu, so they walk the list: every word
 * within two bytes of its length, by an edit distance that stops as soon as
 * it passes two. */

#include "oct/spell.h"
#include "oct/richtext.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern const unsigned char oct_spell_words[];
extern const size_t        oct_spell_words_len;

typedef struct { uint32_t off; uint8_t len, rank; } entry;

static entry *g_ent;
static size_t g_n;
static int    g_indexed;

static char   g_own[OCT_SPELL_PERSONAL_MAX][OCT_SPELL_WORD_MAX];
static int    g_n_own;
static size_t g_own_bytes;                   /* as saved: each word and its newline */

static void index_list(void) {
    if (g_indexed) return;
    g_indexed = 1;
    size_t lines = 0;
    for (size_t i = 0; i < oct_spell_words_len; i++) lines += oct_spell_words[i] == '\n';
    g_ent = malloc((lines ? lines : 1) * sizeof *g_ent);
    if (!g_ent) return;
    size_t i = 0;
    while (i < oct_spell_words_len) {
        size_t e = i;
        while (e < oct_spell_words_len && oct_spell_words[e] != '\n') e++;
        if (e - i >= 2 && e - i - 1 < OCT_SPELL_WORD_MAX) {
            g_ent[g_n].rank = (uint8_t)(oct_spell_words[i] - '0');
            g_ent[g_n].off = (uint32_t)(i + 1);
            g_ent[g_n].len = (uint8_t)(e - i - 1);
            g_n++;
        }
        i = e + 1;
    }
}

static const char *ent_word(const entry *e) { return (const char *)oct_spell_words + e->off; }

static int ent_cmp(const entry *e, const char *w, size_t n) {
    size_t m = e->len < n ? e->len : n;
    int c = memcmp(ent_word(e), w, m);
    return c ? c : (e->len < n ? -1 : e->len > n);
}

static int in_list(const char *w, size_t n) {
    index_list();
    size_t lo = 0, hi = g_n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = ent_cmp(&g_ent[mid], w, n);
        if (!c) return 1;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return 0;
}

/* ---- words ---------------------------------------------------------------- */

static int is_upper(unsigned char c) { return c >= 'A' && c <= 'Z'; }
static int is_lower(unsigned char c) { return c >= 'a' && c <= 'z'; }

/* How `word` is cased: 0 lower (or anything else), 1 title, 2 all capitals. */
static int case_of(const char *w, size_t n) {
    int up = 0, low = 0;
    for (size_t i = 0; i < n; i++) { up += is_upper((unsigned char)w[i]); low += is_lower((unsigned char)w[i]); }
    if (up >= 2 && low == 0) return 2;
    if (up == 1 && is_upper((unsigned char)w[0])) return 1;
    return 0;
}

/* `word` as the list holds it into out: lower case when it is title case or all
 * capitals, and ’ as '. Returns its length, or 0 when it does not fit. */
static size_t fold(const char *w, size_t n, char *out) {
    int k = case_of(w, n);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (o + 1 >= OCT_SPELL_WORD_MAX) return 0;
        unsigned char c = (unsigned char)w[i];
        if (c == 0xE2 && i + 2 < n && (unsigned char)w[i + 1] == 0x80 && (unsigned char)w[i + 2] == 0x99) {
            out[o++] = '\''; i += 2; continue;
        }
        out[o++] = (char)(k && is_upper(c) ? c + 32 : c);
    }
    out[o] = 0;
    return o;
}

static int own_has(const char *f, size_t n) {
    for (int i = 0; i < g_n_own; i++)
        if (strlen(g_own[i]) == n && !memcmp(g_own[i], f, n)) return 1;
    return 0;
}

int oct_spell_known(const char *word, size_t len) {
    char f[OCT_SPELL_WORD_MAX];
    if (!word || !len) return 1;
    size_t n = fold(word, len, f);
    if (!n) return 1;                       /* too long to be checked */
    if (in_list(f, n) || own_has(f, n)) return 1;
    /* Mixed case, as "McDonald" or "iPhone": the list's own form is lower case. */
    for (size_t i = 0; i < n; i++) if (is_upper((unsigned char)f[i])) f[i] = (char)(f[i] + 32);
    return in_list(f, n) || own_has(f, n);
}

/* ---- suggestions ---------------------------------------------------------- */

/* The edits between a and b, counting two neighbours swapped as one; past 2,
 * 3. */
static int distance(const char *a, size_t na, const char *b, size_t nb) {
    int d[OCT_SPELL_WORD_MAX + 1][OCT_SPELL_WORD_MAX + 1];
    if (na > OCT_SPELL_WORD_MAX || nb > OCT_SPELL_WORD_MAX) return 3;
    for (size_t i = 0; i <= na; i++) d[i][0] = (int)i;
    for (size_t j = 0; j <= nb; j++) d[0][j] = (int)j;
    for (size_t i = 1; i <= na; i++) {
        int row_min = 99;
        for (size_t j = 1; j <= nb; j++) {
            int cost = a[i - 1] != b[j - 1];
            int v = d[i - 1][j] + 1;
            if (d[i][j - 1] + 1 < v) v = d[i][j - 1] + 1;
            if (d[i - 1][j - 1] + cost < v) v = d[i - 1][j - 1] + cost;
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1] && d[i - 2][j - 2] + 1 < v)
                v = d[i - 2][j - 2] + 1;
            d[i][j] = v;
            if (v < row_min) row_min = v;
        }
        if (row_min > 2) return 3;
    }
    return d[na][nb] > 2 ? 3 : d[na][nb];
}

static int same_letters(const char *a, size_t na, const char *b, size_t nb) {
    if (na != nb) return 0;
    int c[256] = { 0 };
    for (size_t i = 0; i < na; i++) { c[(unsigned char)a[i]]++; c[(unsigned char)b[i]]--; }
    for (int i = 0; i < 256; i++) if (c[i]) return 0;
    return 1;
}

int oct_spell_suggest(const char *word, size_t len, char out[][OCT_SPELL_WORD_MAX], int max) {
    char f[OCT_SPELL_WORD_MAX];
    struct { size_t i; int key; } best[OCT_SPELL_SUGGEST_MAX];
    int nb = 0;
    if (!word || !out || max <= 0) return 0;
    if (max > OCT_SPELL_SUGGEST_MAX) max = OCT_SPELL_SUGGEST_MAX;
    size_t n = fold(word, len, f);
    if (!n) return 0;
    index_list();
    for (size_t i = 0; i < g_n; i++) {
        const entry *e = &g_ent[i];
        if ((size_t)e->len + 2 < n || (size_t)e->len > n + 2) continue;
        int dist = distance(f, n, ent_word(e), e->len);
        if (dist == 0 || dist > 2) continue;
        /* Nearer first; as near, the same letters (a swap), then the commoner. */
        int key = dist * 100 + (same_letters(f, n, ent_word(e), e->len) ? 0 : 10) + e->rank;
        int at = nb;
        while (at > 0 && best[at - 1].key > key) at--;
        if (at >= max) continue;
        if (nb < max) nb++;
        memmove(&best[at + 1], &best[at], (size_t)(nb - 1 - at) * sizeof best[0]);
        best[at].i = i; best[at].key = key;
    }
    int k = case_of(word, len);
    for (int s = 0; s < nb; s++) {
        const entry *e = &g_ent[best[s].i];
        memcpy(out[s], ent_word(e), e->len);
        out[s][e->len] = 0;
        for (size_t q = 0; q < e->len; q++)
            if ((k == 2 || (k == 1 && q == 0)) && is_lower((unsigned char)out[s][q])) out[s][q] = (char)(out[s][q] - 32);
    }
    return nb;
}

/* ---- scanning a text ------------------------------------------------------ */

/* At `i`, a letter: its length in bytes, and in *foreign whether it is of a
 * script other than Latin, whose words are never flagged. 0 for anything else. */
static size_t letter_at(const unsigned char *t, size_t n, size_t i, int *foreign) {
    unsigned char c = t[i];
    *foreign = 0;
    if (is_lower(c) || is_upper(c)) return 1;
    if (c >= 0xC3 && c <= 0xC9 && i + 1 < n) return 2;                     /* Latin with marks */
    if (c >= 0xCA && c <= 0xDF && i + 1 < n) { *foreign = 1; return 2; }   /* Greek, Cyrillic, … */
    if (c >= 0xE0 && c <= 0xEF && c != 0xE2 && i + 2 < n) { *foreign = 1; return 3; }
    return 0;
}

static size_t apostrophe_at(const unsigned char *t, size_t n, size_t i) {
    if (t[i] == '\'') return 1;
    if (t[i] == 0xE2 && i + 2 < n && t[i + 1] == 0x80 && t[i + 2] == 0x99) return 3;
    return 0;
}

size_t oct_spell_scan(const char *text, size_t len, oct_spell_miss *out, size_t max) {
    const unsigned char *t = (const unsigned char *)text;
    size_t found = 0;
    if (!text || !len) return 0;
    /* What is never checked: code, links, times, and every
     * construct's own marks. */
    unsigned char *skip = calloc(len, 1);
    if (!skip) return 0;
    oct_rt_span stack[OCT_RT_MAX], *sp = stack;
    size_t ns = oct_rt_scan(text, len, stack, OCT_RT_MAX);
    if (ns > OCT_RT_MAX) {
        oct_rt_span *all = malloc(ns * sizeof *all);
        if (all) { sp = all; ns = oct_rt_scan(text, len, all, ns); }
        else ns = OCT_RT_MAX;
    }
    for (size_t k = 0; k < ns; k++)
        if (sp[k].style & (OCT_RT_DELIM | OCT_RT_CODE | OCT_RT_CODEBLOCK |
                           OCT_RT_LINK | OCT_RT_TIME | OCT_RT_MATH | OCT_RT_MATHBLOCK))
            memset(skip + sp[k].start, 1, sp[k].start + sp[k].len <= len ? sp[k].len : len - sp[k].start);
    if (sp != stack) free(sp);

    size_t i = 0;
    while (i < len) {
        int foreign;
        size_t L = letter_at(t, len, i, &foreign);
        if (!L) { i++; continue; }
        size_t s = i;
        int odd = foreign, letters = 0;
        /* The word: letters, digits and underscores (which rule it out), and
         * apostrophes between letters. */
        while (i < len) {
            int f2;
            size_t l2 = letter_at(t, len, i, &f2);
            if (l2) { odd |= f2; letters++; i += l2; continue; }
            if ((t[i] >= '0' && t[i] <= '9') || t[i] == '_') { odd = 1; i++; continue; }
            size_t a = apostrophe_at(t, len, i);
            if (a && i + a < len && letter_at(t, len, i + a, &f2)) { i += a; continue; }
            break;
        }
        unsigned char before = s > 0 ? t[s - 1] : ' ';
        if (odd || letters < 2 || before == '@' || before == '#' || before == ':' || (i < len && t[i] == ':' && before == ':'))
            continue;
        if (i < len && (t[i] == '@' || (t[i] == '.' && i + 1 < len && letter_at(t, len, i + 1, &foreign) && before == '@')))
            continue;                                         /* the name before an address's @ */
        int skipped = 0;
        for (size_t q = s; q < i && !skipped; q++) skipped = skip[q];
        if (skipped || oct_spell_known(text + s, i - s)) continue;
        if (found < max && out) { out[found].start = s; out[found].len = i - s; }
        found++;
    }
    free(skip);
    return found;
}

/* ---- the person's own dictionary ------------------------------------------ */

int oct_spell_personal_add(const char *word, size_t len) {
    char f[OCT_SPELL_WORD_MAX];
    if (!word || !len) return 0;
    size_t n = fold(word, len, f);
    if (!n || memchr(f, '\n', n) || memchr(f, ' ', n)) return 0;
    if (own_has(f, n)) return 1;
    if (g_n_own >= OCT_SPELL_PERSONAL_MAX || g_own_bytes + n + 1 > OCT_SPELL_PERSONAL_BYTES) return 0;
    g_own_bytes += n + 1;
    memcpy(g_own[g_n_own], f, n + 1);
    g_n_own++;
    return 1;
}

void oct_spell_personal_load(const char *list) {
    g_n_own = 0;
    g_own_bytes = 0;
    for (const char *p = list; p && *p;) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && p[n - 1] == '\r') n--;
        if (n) oct_spell_personal_add(p, n);
        p = e ? e + 1 : p + strlen(p);
    }
}

size_t oct_spell_personal_save(char *out, size_t cap) {
    size_t o = 0;
    if (!out || !cap) return 0;
    out[0] = 0;
    for (int i = 0; i < g_n_own; i++) {
        size_t n = strlen(g_own[i]);
        if (o + n + 2 > cap) break;
        if (o) out[o++] = '\n';
        memcpy(out + o, g_own[i], n);
        o += n;
        out[o] = 0;
    }
    return o;
}
