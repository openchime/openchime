/*
 * Search query parsing (REQ-081).
 *
 * Deliberately in libs/octext/ and linked by BOTH the daemon and the client core, for the
 * same reason as libs/octext/src/oct/mention.c: "what does this query mean" is answered in two
 * places — the client shows the user what it understood, the daemon executes it — and
 * if those two ever disagree the product is broken in a way neither side can see.
 *
 * This is pure text parsing. It splits a query into FILTERS (`from:`, `in:`, `has:`,
 * `before:`, `after:`, `on:`) and the remaining free TEXT. It resolves nothing: a name is
 * left as text because only the caller knows the roster, and dates are left as the
 * user typed them because only the caller knows the timezone.
 *
 * The operators are filters, not search terms, which is why they cannot simply be
 * passed to FTS: `from:alice` is a predicate on the author column, and MATCHing the
 * literal string "from:alice" would find messages that mention it instead.
 */

#ifndef OCT_SEARCHQ_H
#define OCT_SEARCHQ_H

#include <stddef.h>
#include <stdint.h>

#define OCT_SQ_NAME_MAX 64
#define OCT_SQ_TEXT_MAX 512

/* `has:` values, as a mask so "has:link has:file" is expressible. */
#define OCT_SQ_HAS_FILE  0x01u
#define OCT_SQ_HAS_LINK  0x02u
#define OCT_SQ_HAS_IMAGE 0x04u
#define OCT_SQ_HAS_VIDEO 0x08u   /* any video attachment, a video message among them (REQ-165) */
/* Beyond attachments (REQ-081): `has:reaction`, `has:pin`, `is:thread` (a reply,
 * or a root with replies) and `is:saved` (saved by the searcher). */
#define OCT_SQ_HAS_REACTION 0x10u
#define OCT_SQ_HAS_PIN      0x20u
#define OCT_SQ_IS_THREAD    0x40u
#define OCT_SQ_IS_SAVED     0x80u

typedef struct {
    char     text[OCT_SQ_TEXT_MAX];      /* what is left for FTS; may be empty */
    char     from[OCT_SQ_NAME_MAX];      /* author name as typed ("" = any) */
    char     in[OCT_SQ_NAME_MAX];        /* channel name as typed ("" = any) */
    unsigned has;                       /* OCT_SQ_HAS_* mask; 0 = no constraint */
    char     before[16];                /* YYYY-MM-DD as typed ("" = none) */
    char     after[16];
    /* `during:` as typed (YYYY, YYYY-MM or YYYY-MM-DD), which set `after` and
     * `before` to its first and last day; "" = none. */
    char     during[16];
    uint8_t  n_filters;                 /* how many operators were recognised */
} oct_searchq;

/* Parse `q` into `out`. Always succeeds: anything unrecognised stays in `text`, so a
 * query is never rejected for containing a colon. */
void oct_searchq_parse(const char *q, oct_searchq *out);

/* Render the parsed form back to a human string ("from:alice in:general fix"), for a
 * client to show what it understood. Truncates safely. */
void oct_searchq_describe(const oct_searchq *sq, char *out, size_t cap);

/* Set, replace or remove one operator in the query `q`, keeping the free text
 * and the others, into `out`: what a filters panel writes, so the query text
 * stays the one model and the panel a view of it. `op` is "from", "in", "has",
 * "before", "after" or "on"; an empty `value` removes it. For "has" the value
 * is the whole set, comma-separated ("file,image"), every has: rewritten. "on"
 * replaces before: and after:, and either of those replaces on:. A value with
 * a space is written quoted. The operators are written first, in
 * oct_searchq_describe's order, then the text. Returns 0, or -1 when the op is
 * unknown, a value cannot be written (a '"' in it), or the result would not
 * fit `cap` -- and then `out` is left as it was. */
int oct_searchq_set(const char *q, const char *op, const char *value, char *out, size_t cap);

/* "YYYY-MM-DD" -> epoch ms at LOCAL midnight (start) or 23:59:59.999 (end); 0 when
 * unparseable. Local, not UTC, because "after:2026-01-01" means the user's day — and
 * that is why the client resolves dates rather than shipping the string to a daemon
 * that does not know the timezone. */
uint64_t oct_day_start_ms(const char *ymd);
uint64_t oct_day_end_ms(const char *ymd);

#endif /* OCT_SEARCHQ_H */
