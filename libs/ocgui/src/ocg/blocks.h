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

/* Lay `d` out at x,y in width w: drawn into `rt`, or only measured when `rt`
 * is NULL. Returns the height. `owner` names the blocks' place (a message's
 * id, or a view's) in the hits and the controls' ids. */
float ocg_blocks_layout(ocg_gfx *rt, const oct_bk_doc *d, uint64_t owner, float x, float y, float w);

/* What can be acted on, as drawn this frame: block `block`'s element `el` (-1
 * its accessory), and `opt` the option pressed (checkboxes, radio buttons) or
 * -1 for the whole element. */
typedef struct {
    ocg_rectf r;
    uint64_t  owner;
    uint16_t  block;
    int16_t   el, opt;
} ocg_bk_hit;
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

/* The element at block `block`, `el` (-1 the accessory) of `d`, or NULL. */
const oct_bk_el *ocg_blocks_el(const oct_bk_doc *d, size_t block, int el);
/* What an element shows: the person's value or its initial one, as words --
 * the chosen options' texts joined ", ", a date, a time; "" for none. */
void ocg_blocks_shown(const oct_bk_el *e, const char *value, char *out, size_t cap);

#endif
