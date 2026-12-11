/* A word diff: the longest common sequence of words, then the runs around it. */
#include "oca/wdiff.h"

#include <stdlib.h>
#include <string.h>

typedef struct { size_t start, len, word; } tok;   /* word: its length without the space after */

static size_t split(const char *s, tok *t, size_t cap) {
    size_t n = 0, i = 0, L = strlen(s);
    while (i < L) {
        size_t st = i;
        while (i < L && s[i] != ' ' && s[i] != '\n' && s[i] != '\t') i++;
        size_t w = i - st;
        while (i < L && (s[i] == ' ' || s[i] == '\n' || s[i] == '\t')) i++;
        if (n >= cap) return cap + 1;
        t[n++] = (tok){ st, i - st, w };
    }
    return n;
}

static void push(oca_wd_span *out, size_t cap, size_t *n, int op, size_t start, size_t len) {
    if (!len) return;
    if (*n && out && *n <= cap && out[*n - 1].op == op && out[*n - 1].start + out[*n - 1].len == start) {
        out[*n - 1].len += len;   /* one run, not a word each */
        return;
    }
    if (out && *n < cap) out[*n] = (oca_wd_span){ op, start, len };
    (*n)++;
}

size_t oca_word_diff(const char *a, const char *b, oca_wd_span *out, size_t cap) {
    size_t n = 0;
    if (!a) a = "";
    if (!b) b = "";
    tok *ta = malloc((OCA_WD_MAX_WORDS + 1) * sizeof *ta), *tb = malloc((OCA_WD_MAX_WORDS + 1) * sizeof *tb);
    size_t na = ta ? split(a, ta, OCA_WD_MAX_WORDS) : OCA_WD_MAX_WORDS + 1;
    size_t nb = tb ? split(b, tb, OCA_WD_MAX_WORDS) : OCA_WD_MAX_WORDS + 1;
    unsigned short *L = (na <= OCA_WD_MAX_WORDS && nb <= OCA_WD_MAX_WORDS)
                      ? calloc((na + 1) * (nb + 1), sizeof *L) : NULL;
    if (!L) {   /* too long, or no memory: the whole of each */
        push(out, cap, &n, OCA_WD_REMOVED, 0, strlen(a));
        push(out, cap, &n, OCA_WD_ADDED, 0, strlen(b));
        free(ta); free(tb);
        return n;
    }
    #define AT(i, j) L[(i) * (nb + 1) + (j)]
    for (size_t i = na; i-- > 0;)
        for (size_t j = nb; j-- > 0;) {
            int eq = ta[i].word == tb[j].word && !memcmp(a + ta[i].start, b + tb[j].start, ta[i].word);
            AT(i, j) = eq ? (unsigned short)(AT(i + 1, j + 1) + 1)
                          : (AT(i + 1, j) >= AT(i, j + 1) ? AT(i + 1, j) : AT(i, j + 1));
        }
    size_t i = 0, j = 0;
    while (i < na || j < nb) {
        int eq = i < na && j < nb && ta[i].word == tb[j].word && !memcmp(a + ta[i].start, b + tb[j].start, ta[i].word);
        if (eq) { push(out, cap, &n, OCA_WD_SAME, ta[i].start, ta[i].len); i++; j++; }
        else if (j < nb && (i == na || AT(i, j + 1) > AT(i + 1, j))) { push(out, cap, &n, OCA_WD_ADDED, tb[j].start, tb[j].len); j++; }
        else { push(out, cap, &n, OCA_WD_REMOVED, ta[i].start, ta[i].len); i++; }
    }
    #undef AT
    free(L); free(ta); free(tb);
    return n;
}
