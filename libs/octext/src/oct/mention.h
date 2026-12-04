/*
 * @mention scanning (REQ-221, ARCH-89).
 *
 * Deliberately in libs/octext/ and linked by BOTH the daemon and the client core.
 * "What counts as a mention" decides two different things in two different
 * processes — whether the server notifies you, and whether your client
 * highlights the text — and if those two ever disagree the product is broken in
 * a way nobody can see from either side alone. One implementation makes the
 * disagreement impossible rather than unlikely.
 *
 * This is pure text scanning: it finds candidate mentions and their byte spans.
 * Resolving a name to a user id is the caller's job, because only the caller
 * knows the roster — the daemon queries it, a client looks in its model.
 */

#ifndef OCT_MENTION_H
#define OCT_MENTION_H

#include <stddef.h>
#include <stdint.h>

enum {
    OCT_MENTION_USER = 0,    /* @someone, or <@U42> — resolve `name`, or take `user_id` */
    OCT_MENTION_HERE,        /* @here     — members currently online */
    OCT_MENTION_CHANNEL,     /* @channel  — every member */
    OCT_MENTION_EVERYONE,    /* @everyone — every member */
    /* A KEYWORD hit (REQ-135). Never produced by oct_mention_scan — there is no
     * '@' to find — but it shares the mentions table and the notify path,
     * because REQ-135 puts keywords inside the *mentions* level and surfaces a
     * hit in the activity feed as a mention. One kind, not a fourth mechanism. */
    OCT_MENTION_KEYWORD,
    /* A GROUP's handle (REQ-308). Never produced by oct_mention_scan either --
     * the scanner cannot tell a group from a person -- but written by the
     * daemon, one row per member it reached, so everything that counts a
     * personal mention counts it the same way. */
    OCT_MENTION_GROUP
};

#define OCT_MENTION_NAME_MAX 64
/* Per message. Generous for real use; a bound so a pathological body cannot
 * make the daemon do unbounded work per send. */
#define OCT_MENTION_MAX 32

typedef struct {
    size_t   start;                     /* byte offset of the '@', or the '<' of the id form */
    size_t   len;                       /* bytes of the whole mention, '@' (or '<' to '>') included */
    uint8_t  kind;                      /* OCT_MENTION_* */
    uint64_t user_id;                   /* the id form's id; 0 for a mention by name */
    char     name[OCT_MENTION_NAME_MAX]; /* text after '@', as written; the id form's label, or empty */
} oct_mention;

/* Scan `body` (`len` bytes, not necessarily NUL-terminated) and write up to
 * `max` mentions to `out`. Returns how many were found — which may exceed
 * `max`, so a caller that cares can tell it was truncated.
 *
 * The rules, stated once so both callers inherit them:
 *   - '@' counts only at a word boundary: start of input, or preceded by a byte
 *     that is not a name character. "e@mail" is an address, not a mention.
 *   - A name is [A-Za-z0-9._-], at least one byte, up to OCT_MENTION_NAME_MAX-1.
 *   - Trailing '.', '-' and '_' are excluded, so "@alice." mentions alice and
 *     ends the sentence.
 *   - @here / @channel / @everyone are reserved, matched case-insensitively,
 *     and never resolve to a user even if somebody is called that.
 *   - The id form, `<@U42>` or `<@U42|label>`, names a person by id: the
 *     convention apps written for other chat platforms post. The span is the
 *     whole token, the kind OCT_MENTION_USER, `user_id` the id and `name` the
 *     label (empty without one). The id is 1 to 20 digits and not 0; the label
 *     holds no newline and no '>', and is shorter than OCT_MENTION_NAME_MAX.
 *     Anything that begins `<@U` and a digit, '>' or '|' but breaks those rules
 *     is not a mention at all -- not even of someone called "U42".
 */
size_t oct_mention_scan(const char *body, size_t len, oct_mention *out, size_t max);

/* A #channel REFERENCE, which is the same text rule with a different sigil.
 *
 * It lives beside the @ scanner rather than in the frontend that draws it
 * because the two rules are one rule -- what a name may contain, where it may
 * start, what trailing punctuation belongs to the sentence -- and the way that
 * rule drifts is by being written down twice. The completer inserts `#name`
 * (libs/ocapp/src/oca/complete.c); this is what reads it back.
 *
 * Unlike a mention it resolves against the CHANNEL list, and only the caller
 * has one: a reference to a channel that does not exist, or that this user
 * cannot see, is ordinary text and is not the scanner's business to know. */
#define OCT_CHANREF_MAX 16

typedef struct {
    size_t start;                       /* byte offset of the '#' in the body */
    size_t len;                         /* bytes of the whole reference, '#' included */
    char   name[OCT_MENTION_NAME_MAX];   /* text after '#', as written */
} oct_chanref;

size_t oct_chanref_scan(const char *body, size_t len, oct_chanref *out, size_t max);

/* Does `body` mention `name` (case-insensitive), or the id `user_id` in the id
 * form, or carry any broadcast audience? A convenience for the common "is this
 * for me" question; `name` may be NULL and `user_id` 0 to ask only about
 * broadcasts. An id form's label is never matched as a name. */
int oct_mention_targets(const char *body, size_t len, const char *name, uint64_t user_id);

/* The name an id-form mention shows as, or NULL when the id is unknown. */
typedef const char *(*oct_mention_name_fn)(void *ctx, uint64_t user_id);

/* `body` as a reader sees it: each id-form mention replaced by '@' and the
 * name `resolve` gives for its id, so it reads, highlights and is scanned as
 * any @name is. An unknown id is left as written. The body itself keeps the id
 * form (ARCH-89); only what is shown changes. Returns a malloc'd string, or
 * NULL when nothing was replaced (show `body` as it is) or there is no memory. */
char *oct_mention_display(const char *body, size_t len, oct_mention_name_fn resolve, void *ctx);

/* Does `body` contain `term` as a keyword (REQ-135)? Case-insensitive and EXACT:
 * "deploy" does not match "deployment", because a highlight-word that fires on
 * every longer word containing it is a word you turn off. Phrases are allowed —
 * the term may contain spaces — and the boundary rule applies at both ends of
 * the whole term.
 *
 * Lives here, beside the @ scanner, for ARCH-89's reason: the daemon decides
 * whether to notify and the client decides what to highlight, and two
 * implementations of "does this match" would disagree in a way neither side
 * could see. `span_start`/`span_len` report the first hit when non-NULL.
 *
 * A boundary is anything that is not a letter, a digit or '_' — punctuation and
 * ends of input included, so "deploy!" and "(deploy)" both match. */
int oct_keyword_match(const char *body, size_t len, const char *term,
                     size_t *span_start, size_t *span_len);

#endif /* OCT_MENTION_H */
