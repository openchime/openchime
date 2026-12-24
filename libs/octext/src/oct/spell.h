#ifndef OCT_SPELL_H
#define OCT_SPELL_H

/* Spellcheck (CLIENT.md, "Spelling"): English, from SCOWL's lists to size 60,
 * American and British spellings both (external/scowl/, compiled in by the
 * build), and a person's own dictionary.
 *
 * A word is a run of letters, with apostrophes inside it. One in title case or
 * all capitals is checked as its lower case. Never checked: a word with a digit
 * or an underscore in it, one letter alone, an @mention, a #channel, an
 * :emoji: shortcode, and anything in code, a link or a time token.
 *
 * One process's state, from one thread: the client's. */

#include <stddef.h>

enum {
    OCT_SPELL_WORD_MAX     = 48,     /* longest word checked, in bytes; longer is never flagged */
    OCT_SPELL_SUGGEST_MAX  = 5,
    OCT_SPELL_PERSONAL_MAX = 1000,   /* words in a person's own dictionary */
    OCT_SPELL_PERSONAL_BYTES = 9000  /* and its bytes, saved one word to a line */
};

/* Whether `word` (`len` bytes) is known: in the list, or in the person's own
 * dictionary. */
int oct_spell_known(const char *word, size_t len);

/* Up to `max` (at most OCT_SPELL_SUGGEST_MAX) known words within two edits of
 * `word` (a letter added, removed, changed, or two beside each other swapped),
 * nearest first; among those as near, a word of the same letters first, then
 * the commoner. Each is written as `word` is cased: title case, all capitals,
 * or lower case. Returns how many. */
int oct_spell_suggest(const char *word, size_t len, char out[][OCT_SPELL_WORD_MAX], int max);

/* An unknown word in a text: its bytes. */
typedef struct { size_t start, len; } oct_spell_miss;

/* The unknown words of `text`, in order, up to `max`; returns how many there
 * are in all. */
size_t oct_spell_scan(const char *text, size_t len, oct_spell_miss *out, size_t max);

/* The person's own dictionary, as the client keeps it: words one to a line.
 * _load replaces it with `list` (NULL or "" for none), keeping the first
 * OCT_SPELL_PERSONAL_MAX words and BYTES; _add adds one (0 when it is full,
 * or not a word),
 * and _save writes it back, returning the length (at most cap - 1). */
void   oct_spell_personal_load(const char *list);
int    oct_spell_personal_add(const char *word, size_t len);
size_t oct_spell_personal_save(char *out, size_t cap);

#endif
