/*
 * A small regular-expression engine for workspace linkifiers (MARKDOWN.md
 * §4): compiled to a Thompson NFA and run as a Pike VM,
 * so matching takes time linear in the text whatever the pattern -- a pattern
 * an admin types can never stall a client's rendering.
 *
 * The subset: literal characters; `.` (any byte but a newline); `\d \w \s`
 * and their negations `\D \W \S`; a backslash before any punctuation for that
 * character; classes `[abc]`, `[a-z]`, `[^...]`, which may hold `\d \w \s`;
 * `?`, `*`, `+` (greedy); `{m}` and `{m,n}` with n at most 50; groups `( )`
 * capturing 1 to 9; and alternation `|`. Anything else is refused with a
 * reason. Patterns are at most OCT_RE_PATTERN_MAX bytes.
 */
#ifndef OCT_RE_H
#define OCT_RE_H

#include <stddef.h>

#define OCT_RE_PATTERN_MAX 200
#define OCT_RE_GROUPS_MAX  9
#define OCT_RE_REPEAT_MAX  50

typedef struct oct_re oct_re;

/* The compiled pattern, or NULL with the reason in `why`. */
oct_re *oct_re_compile(const char *pattern, char *why, size_t why_cap);
void    oct_re_free(oct_re *re);
/* How many capturing groups it has (0-9). */
int     oct_re_groups(const oct_re *re);

/* The leftmost match in `s` (`len` bytes) at or after `from`: 1, with
 * `caps[2k]`, `caps[2k+1]` the start and end of group k (0 the whole match;
 * (size_t)-1 for a group that took no part), or 0 when there is none. `caps`
 * holds 2 * (OCT_RE_GROUPS_MAX + 1) entries. An empty match is not one. */
int oct_re_search(const oct_re *re, const char *s, size_t len, size_t from, size_t *caps);

#endif
