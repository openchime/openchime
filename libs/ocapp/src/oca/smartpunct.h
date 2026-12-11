/* Smart punctuation (Preferences > Messages, the smart_punct setting): as a
 * character is typed in the composer, straight quotes become curly ones and a
 * few ASCII spellings their typographic forms. Outside code only, and only as
 * typed: what was sent is what is shown. */
#ifndef OCA_SMARTPUNCT_H
#define OCA_SMARTPUNCT_H

#include <stddef.h>

/* What typing `ch` at byte `caret` of `text` (`len` bytes, UTF-8) becomes, when
 * `on`: the replacement for bytes [*start, caret) followed by `ch`, written to
 * `out` (NUL terminated, `cap` bytes). Returns 1, or 0 when `ch` is typed as it
 * is: off, in code, or nothing to replace.
 *   "  '        an opening quote at the start, after whitespace or an opening
 *               bracket or quote; a closing one otherwise
 *   -- ...      an em dash, an ellipsis (the second '-', the third '.')
 *   ->  <-  =>  an arrow */
int oca_smart_punct_typed(int on, const char *text, size_t len, size_t caret, unsigned ch,
                          size_t *start, char *out, size_t cap);

/* Whether a person's smart_punct value (NULL where never set) turns it on:
 * off unless it says "on". */
int oca_smart_punct_setting_on(const char *value);

#endif
