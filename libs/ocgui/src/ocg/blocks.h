/* Block Kit in the graphical client (docs/details/APPS.md §7): a message's
 * blocks, a modal's and the App Home tab's, drawn with the client's own
 * controls -- a button as a button, a select as a field that opens a menu,
 * checkboxes as boxes -- from the one parser (oct/blocks.h).
 *
 * One routine measures and draws, so the height a list reserves is the height
 * that is drawn. What a person can act on is recorded as it is drawn, as a
 * hit, and published to the accessibility tree as a control; a click on one is
 * answered by ocg_blocks_hit_at's caller (the interaction is the app's). */
#ifndef OCG_BLOCKS_H
#define OCG_BLOCKS_H

#include <stdint.h>

#include "oct/blocks.h"
#include "ocg/draw.h"

/* How words in the message format are laid out (and drawn, when `rt` is
 * set) at x,y in width w, `key` their own place in the layout cache: the
 * transcript's renderer, which hands itself over (msgtext.c), so emphasis,
 * links, mentions, emoji and tables read as in a message. Returns the height. */
typedef float (*ocg_blocks_rich_fn)(ocg_gfx *rt, uint64_t key, const char *md, float x, float y, float w);
void ocg_blocks_set_rich(ocg_blocks_rich_fn fn);

/* The parsed blocks of `json` (a message's, keyed by its id), read leniently
 * and kept while the same text is asked for; NULL for none, or for JSON that
 * is no list of blocks. */
const oct_bk_doc *ocg_blocks_doc(uint64_t owner, const char *json);
/* Whether `json` has a block to draw: then the blocks are the message, and its
 * text is only what a notification or a client without them says. */
int ocg_blocks_drawable(uint64_t owner, const char *json);

/* What of the blocks can be seen (the list or the pane they are drawn in), or
 * NULL for all of it: a control outside it is no hit and no control. */
void ocg_blocks_set_clip(const ocg_rectf *r);

/* Lay `d` out at x,y in width w: drawn into `rt`, or only measured when `rt`
 * is NULL. Returns the height. `owner` names the blocks' place (a message's
 * id, or a view's) in the hits and the controls' ids. */
float ocg_blocks_layout(ocg_gfx *rt, const oct_bk_doc *d, uint64_t owner, float x, float y, float w);

/* What can be acted on, as drawn this frame: block `block`'s element `el` (-1
 * its accessory; inside a container, a carousel or a layout, counted as
 * oct_blocks_el_at counts them), and `opt` the option pressed (checkboxes,
 * radio buttons, feedback buttons) or -1 for the whole element. A video's
 * play is el -2. A block's own view of itself -- a container opened or
 * closed, a data table's page, sort and filter -- is el OCG_BK_STATE_EL
 * minus the block's place among those of its top-level block (0 itself, then
 * those inside in order), `opt` one of OCG_BK_DO_*: ocg_blocks_state_press. */
typedef struct {
    ocg_rectf r;
    uint64_t  owner;
    uint16_t  block;
    int16_t   el, opt;
} ocg_bk_hit;
enum { OCG_BK_STATE_EL = -16 };
enum { OCG_BK_DO_TOGGLE = 0, OCG_BK_DO_PREV, OCG_BK_DO_NEXT, OCG_BK_DO_FILTER, OCG_BK_DO_SORT = 100 /* + its column */ };
void ocg_blocks_hits_reset(void);
int  ocg_blocks_n_hits(void);
const ocg_bk_hit *ocg_blocks_hits(void);
/* The hit under x,y, or NULL. */
const ocg_bk_hit *ocg_blocks_hit_at(float x, float y);

/* An element's value as the person has set it here (a select's chosen values,
 * one a line; a picker's; an input's text), or NULL for its initial one. */
const char *ocg_blocks_value(uint64_t owner, size_t block, int el);
void ocg_blocks_value_set(uint64_t owner, size_t block, int el, const char *value);
/* Every value of `owner`'s forgotten: a view closed. */
void ocg_blocks_values_drop(uint64_t owner);

/* The element at block `block`, `el` (-1 the accessory) of `d`, or NULL; the
 * block holding it in *holder (may be NULL). */
const oct_bk_el *ocg_blocks_el(const oct_bk_doc *d, size_t block, int el, const oct_bk_block **holder);

/* A hit on a block's own view (el <= OCG_BK_STATE_EL): opened or closed,
 * paged, sorted. 1 when it was one, 0 when not. A filter asks for its words
 * first: OCG_BK_DO_FILTER is the caller's, which then gives them to
 * ocg_blocks_state_filter. */
int ocg_blocks_state_press(const ocg_bk_hit *h);
void ocg_blocks_state_filter(uint64_t owner, size_t block, int el, const char *words);
/* A data table's filter, as set: "" for none. */
const char *ocg_blocks_state_filter_of(uint64_t owner, size_t block, int el);
/* What an element shows: the person's value or its initial one, as words --
 * the chosen options' texts joined ", ", a date, a time; "" for none. */
void ocg_blocks_shown(const oct_bk_el *e, const char *value, char *out, size_t cap);

#endif
