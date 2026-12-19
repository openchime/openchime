/*
 * OpenChime TUI — an app's blocks (docs/details/APPS.md §7) in a terminal: each
 * block as its text form (TUIKIT.md §Blocks), and what can be acted on as a
 * list of choices -- a button pressed, an option picked or checked, a value
 * typed at a prompt -- from the one parser (oct/blocks.h). Pure: main.c draws
 * the text and the menus, and sends what is chosen.
 */

#ifndef OCUI_BLOCKS_H
#define OCUI_BLOCKS_H

#include <stddef.h>
#include <stdint.h>

#include "oct/blocks.h"

/* The text form of a message's blocks (heap), or NULL when `json` holds none
 * to show: then the message's own text is what is shown. */
char *ocui_blocks_text(const char *json);

/* How a choice is taken. */
enum {
    OCUI_BK_PRESS = 1,   /* pressed at once: a button, an overflow's option */
    OCUI_BK_LINK,        /* a button with a link: the address opened, and the press sent */
    OCUI_BK_PICK,        /* a menu of the element's options (ocui_blocks_options) */
    OCUI_BK_TOGGLE,      /* a checkbox's option, checked or not */
    OCUI_BK_CHOOSE,      /* a radio button's option, chosen */
    OCUI_BK_PROMPT       /* a value typed (oct_blocks_prompt, oct_blocks_answer) */
};

/* One thing to act on: block `block`'s element `el` (-1 its accessory), its
 * option `opt` or -1, how it is taken, and its words in the menu. */
typedef struct {
    size_t  block;
    int     el, opt;
    uint8_t kind;
    char    label[200];
} ocui_bk_choice;

/* What the person has set an element to (values one a line), or NULL for its
 * initial value. */
typedef const char *(*ocui_bk_value_fn)(void *ctx, size_t block, int el);

/* The choices of `d`, in order, for user `me` (an icon button shown only to
 * some is no choice for anyone else); how many, at most `cap`. `value` may
 * be NULL. Inside a container, a carousel or a layout, `el` counts the
 * elements of the blocks inside in reading order (oct_blocks_el_at). Feedback
 * buttons are two presses, opt 0 the positive and 1 the negative. */
int ocui_blocks_choices(const oct_bk_doc *d, ocui_bk_value_fn value, void *ctx, uint64_t me, ocui_bk_choice *out, int cap);

/* Whether `d` holds an input block, inside others too: a form to submit. */
int ocui_blocks_has_input(const oct_bk_doc *d);

/* A select's options as menu rows, "(*) Web" or "[x] Web" for a multi-select,
 * chosen by `value` (else the initial ones); how many, at most `cap`. */
int ocui_blocks_options(const oct_bk_el *e, const char *value, char (*rows)[160], int cap);

/* What the person has set, until it is sent or its view goes: element
 * `el` of block `block` of `owner` (a message's id, or a view's id with its
 * top bit set). ocui_blocks_value fits ocui_bk_value_fn, `owner` a uint64_t's address. */
const char *ocui_blocks_value(void *owner, size_t block, int el);
void ocui_blocks_value_set(uint64_t owner, size_t block, int el, const char *value);
void ocui_blocks_values_drop(uint64_t owner);

/* A view as lines to read above its choices: its errors first ("! " and
 * oct_blocks_errors' words), then its blocks' text form, a line each; how
 * many, at most `cap`. */
int ocui_blocks_view_lines(const oct_bk_view *v, const char *errors, char (*lines)[160], int cap);

#endif
