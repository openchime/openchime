/*
 * tuikit — keymap + help (tk_key). Keybindings are data: each carries the key it
 * matches AND its own help label + description. The footer and the full-help
 * overlay are rendered from the same binding arrays that the input code matches
 * against, so the on-screen hints can never drift from what the keys actually do
 * — the standing bug of hand-written hint strings.
 *
 * A screen/widget declares a static tk_binding[] once and draws its hints with
 * tk_help_footer().
 */

#ifndef TK_KEY_H
#define TK_KEY_H

#include <stdint.h>
#include "tk/term.h"

typedef struct {
    int         key;        /* TK_KEY_* to match (0 = match on ch instead) */
    uint32_t    ch;         /* character to match (0 = match on key instead) */
    const char *help_key;   /* footer label, e.g. "j/k", "Enter", "Tab" */
    const char *help_desc;  /* what it does, e.g. "select", "open" */
    int         enabled;    /* 0 = not matched and hidden from help */
} tk_binding;

/* Draw a one-line hint footer of the enabled bindings — "key desc · key desc · …"
 * — on row `y` across columns [x0, x1). Returns the next free column. */
int tk_help_footer(int y, int x0, int x1, const tk_binding *b, int n,
                   tk_attr fg, tk_attr bg);

#endif /* TK_KEY_H */
