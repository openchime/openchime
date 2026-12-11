/* A word-by-word comparison of two texts (REQ-051's versions): what an earlier
 * version had that the next one dropped, what the next one added, and what
 * both kept, in reading order. */
#ifndef OCA_WDIFF_H
#define OCA_WDIFF_H

#include <stddef.h>

enum { OCA_WD_SAME = 0, OCA_WD_REMOVED = 1, OCA_WD_ADDED = 2 };
/* A run of text: `op`, and `len` bytes at `start` of the old text (SAME,
 * REMOVED) or of the new (ADDED). Whitespace after a word is part of it. */
typedef struct { int op; size_t start, len; } oca_wd_span;

/* The spans that turn `a` into `b`, at most `cap` into `out`; how many there
 * are. Texts longer than OCA_WD_MAX_WORDS words are compared as a whole:
 * all of `a` removed, all of `b` added. */
#define OCA_WD_MAX_WORDS 600
size_t oca_word_diff(const char *a, const char *b, oca_wd_span *out, size_t cap);

#endif
