/*
 * OpenChime client core — composer completion and the emoji catalogue.
 *
 * Both live here rather than in a frontend because both frontends need exactly
 * the same answers (ARCH-74): a `:fire:` typed in the TUI and a `:fire:` typed
 * in the Win32 GUI must complete to the same character, and a mention must
 * match the same users. The TUI grew these inline first; this is that logic
 * lifted, not a second implementation.
 */

#ifndef OCA_COMPLETE_H
#define OCA_COMPLETE_H

#include "oca/model.h"

#include <stddef.h>

/* ---- emoji catalogue ------------------------------------------------------
 * A curated set with shortcodes and categories — not all of Unicode. A picker
 * over every emoji is mostly unusable, and the shortcodes are what actually get
 * typed; the catalogue covers the ones people reach for. */
typedef struct {
    const char *name;      /* shortcode, without the surrounding colons */
    const char *emoji;     /* the UTF-8 character(s) */
    const char *keywords;  /* extra space-separated search terms, may be "" */
    uint8_t     category;  /* OCA_EMOJI_CAT_* */
    /* Nonzero if a Fitzpatrick skin-tone modifier may be appended. Set only for
     * single-codepoint bases: appending after a ZWJ sequence is not the same
     * operation, so those are left alone rather than made subtly wrong. */
    uint8_t     tonable;
} oca_emoji;

enum {
    OCA_EMOJI_CAT_SMILEYS = 0,
    OCA_EMOJI_CAT_GESTURES,
    OCA_EMOJI_CAT_PEOPLE,
    OCA_EMOJI_CAT_NATURE,
    OCA_EMOJI_CAT_FOOD,
    OCA_EMOJI_CAT_ACTIVITY,
    OCA_EMOJI_CAT_OBJECTS,
    OCA_EMOJI_CAT_SYMBOLS,
    OCA_EMOJI_CAT_COUNT
};

/* ---- skin tones -----------------------------------------------------------
 * Unicode spells a skin tone as the base emoji followed by a Fitzpatrick
 * modifier (U+1F3FB..U+1F3FF). It applies only to emoji that depict a person or
 * a body part, which is what `oca_emoji.tonable` marks. */
enum {
    OCA_SKIN_DEFAULT = 0,   /* the yellow base, no modifier */
    OCA_SKIN_LIGHT,
    OCA_SKIN_MEDIUM_LIGHT,
    OCA_SKIN_MEDIUM,
    OCA_SKIN_MEDIUM_DARK,
    OCA_SKIN_DARK,
    OCA_SKIN_COUNT
};

/* Display name of a tone ("Medium-light"), or "" if out of range. */
const char *oca_emoji_skin_name(uint8_t tone);

/* Write `e` with `tone` applied into `out` (NUL-terminated), returning the
 * length written, or 0 if it would not fit. A tone of OCA_SKIN_DEFAULT, an
 * out-of-range tone, or an emoji that is not `tonable` all yield the base
 * character unchanged — so a caller may apply a user's chosen tone blindly to
 * anything in the catalogue and get the right answer. */
size_t oca_emoji_with_tone(const oca_emoji *e, uint8_t tone, char *out, size_t cap);

/* Upper bound on the catalogue's size, so a caller can size a hit buffer that
 * cannot silently truncate. complete.c static-asserts the table against it: the
 * build breaks if the catalogue outgrows this, rather than a picker quietly
 * showing the first N and dropping whole categories off the end. */
#define OCA_EMOJI_MAX 1024

/* A message of nothing but emoji (and white space): how many, catalogue emoji
 * with or without a skin tone, so it can be shown large; 0 for anything else,
 * and for more than OCA_EMOJI_ONLY_MAX. */
#define OCA_EMOJI_ONLY_MAX 23
size_t oca_emoji_only(const char *text, size_t len);

/* `text` with every catalogue emoji written as its name, `:tada:`, then
 * `:skin-tone-N:` (2..6) for a tone, and all else as it was, into `out`
 * (NUL-terminated, cut to fit). Returns the length written. */
size_t oca_emoji_text(const char *text, size_t len, char *out, size_t cap);

/* The whole catalogue, and the display name of a category. */
const oca_emoji *oca_emoji_all(size_t *count);
const char     *oca_emoji_category_name(uint8_t category);

/* The emoji for a shortcode ("fire", no colons), or NULL. Also resolves the
 * older spellings that shipped before the catalogue was expanded, so a message
 * already stored with `:sweat_smile:` keeps rendering. */
const char     *oca_emoji_by_name(const char *name);
/* What stands for a message's author (docs/details/APPS.md §7.3): 1 when the
 * emoji an app posted it under does, as a catalogue emoji in `*glyph` or a
 * workspace's own in `*custom` (its image's attachment id); 0 when the
 * author's own avatar does -- for no icon, an emoji nobody knows, and an
 * address, which a client never fetches (§7.1). */
int oca_msg_face(const oca_model *m, const oca_msg *msg, const char **glyph, uint64_t *custom);

/* Fill `out` with catalogue entries matching `query` (matched against the
 * shortcode and the keywords; an empty or NULL query matches everything, in
 * catalogue order). Returns how many were written. */
size_t oca_emoji_search(const char *query, const oca_emoji **out, size_t max);

/* ---- the emoji a person uses (REQ-265) -------------------------------------
 * What the picker's "Frequently used" section is drawn from: the emoji picked,
 * most recent first, each with how often. A key is a catalogue shortcode
 * ("fire") or a workspace emoji as ":name:". No allocation and no clock: the
 * order is the recency. */
#define OCA_EMOJI_USES_MAX       24   /* tracked */
#define OCA_EMOJI_FREQUENT_SHOW  10   /* shown: one row of the picker */
#define OCA_EMOJI_USE_COUNT_MAX  99   /* past this every count is halved */
#define OCA_EMOJI_USE_KEY        52   /* a key's buffer, its NUL included */
typedef struct { char key[OCA_EMOJI_USE_KEY]; uint8_t count; } oca_emoji_use;
typedef struct { oca_emoji_use v[OCA_EMOJI_USES_MAX]; uint8_t n; } oca_emoji_usage;

/* Note one use of `key`: to the front, its count up by one. New and the list
 * full, the entry with the lowest count goes, the oldest of those. A count that
 * would pass OCA_EMOJI_USE_COUNT_MAX halves every count first, rounding up, so a
 * newer favourite can overtake an old one. A key that is empty or too long is
 * not noted. */
void   oca_emoji_usage_note(oca_emoji_usage *u, const char *key);
/* What the picker shows, at most min(max, OCA_EMOJI_FREQUENT_SHOW): the emoji
 * used last, then the rest by count, most first, a tie to the more recently
 * used. Returns how many keys were written to `out` (pointers into `u`). */
size_t oca_emoji_usage_rank(const oca_emoji_usage *u, const char **out, size_t max);
/* As one settings value: "key=count" pairs, most recent first, comma-separated.
 * Always fits `cap` (OCW_SETTING_VALUE_MAX for a setting): the oldest entries
 * that would not fit are left out. Returns the length written. */
size_t oca_emoji_usage_encode(const oca_emoji_usage *u, char *out, size_t cap);
/* Back from that value. A malformed entry is skipped and the rest kept; NULL or
 * empty is an empty list. */
void   oca_emoji_usage_parse(oca_emoji_usage *u, const char *s);

/* ---- composer completion --------------------------------------------------
 * `repl` is the text that replaces the trailing token; `disp` is what to show
 * in the list. */
typedef struct { char repl[80]; char disp[96]; } oca_completion;

enum {
    OCA_AC_NONE = 0,
    OCA_AC_EMOJI,     /* :short   */
    OCA_AC_MENTION,   /* @user    */
    OCA_AC_CHANNEL,   /* #channel */
    OCA_AC_COMMAND    /* /command, an app's, at the very start (docs/details/APPS.md §6) */
};

/* Completions for the trailing token of `text` (the text up to the caret).
 *
 * A `/` that begins the text completes to the apps' commands the model holds
 * for the conversation it last asked about (oca_client_app_commands): one an
 * app alone has as "/name", one more than one app has as "/app/name", each
 * shown with its usage hint, what it does and its app.
 *
 * Returns the number written to `out`. `*repl_start` receives the byte offset in
 * `text` where the replacement begins, and `*kind` the OCA_AC_* that matched — a
 * frontend uses the kind to label or ornament the list. Both out-params are
 * optional.
 *
 * A token is only a trigger at a word boundary, so an email address does not
 * turn into a mention popup mid-word. */
size_t oca_complete(const oca_model *m, const char *text,
                   oca_completion *out, size_t max, int *repl_start, int *kind);

/* ---- addressing a message (REQ-229) ---------------------------------------
 * People AND channels, ranked together, for a query with NO sigil — which is
 * what a "To:" field takes. oca_complete above dispatches on the leading `@`,
 * `#` or `:`, so it structurally cannot answer this: it has to be told which
 * kind you meant before it will look. A picker is asked the opposite question.
 *
 * Ranking: prefix matches before substring matches, people before channels
 * within each band (you address a person more often than a channel), each band
 * alphabetical so the list does not reshuffle as you type.
 *
 * `out[i].repl` carries the id as text — "u123" for a user, "c45" for a channel
 * — because the caller needs to resolve a choice, not re-parse a display name
 * that may not be unique. `disp` is what to show. */
typedef struct { uint64_t id; int is_channel; char name[80]; char sub[80]; } oca_target;
size_t oca_complete_targets(const oca_model *m, const char *query,
                           oca_target *out, size_t max);

#endif /* OCA_COMPLETE_H */
