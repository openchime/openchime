/* Reactions: the quick-reaction slots, who reacted, and whether a reaction is
 * one's own. */
#ifndef OCG_REACTIONS_H
#define OCG_REACTIONS_H

#include "ocg/ui.h"
#include "ocg/draw.h"
#include "ocg/menu.h"

#define OCG_ROW_H       OCG_UIS(32.0f)     /* a sidebar channel row */

#define OCG_QUICK_DEFAULT "+1,heart,joy,tada,eyes,cry"

/* The six SLOTS of the set, positionally: slot i is the i-th comma-separated
 * entry of ocg_reactions_quick_names(), and an empty entry is an empty slot. Read straight from
 * the one string every path already writes — load, snapshot restore, Reset — so
 * the slots the Preferences row draws cannot drift from the set the menu offers. */
#define OCG_QUICK_SLOTS 6

/* Reaction-chip hit-boxes, rebuilt every frame like the thumbnail ones. */
typedef struct { ocg_rectf r; uint64_t mid; char emoji[40]; uint8_t mine; } ocg_chips;

/* The pane's own chips, for the accessibility tree; the CLICK is the transcript's
 * (chips), so a chip here and a chip on the message run one rule. */
typedef struct { ocg_rectf r; char emoji[40]; int count; uint8_t mine; } ocg_rxn_chip;

typedef struct { ocg_rectf r; uint64_t mid, uid; char emoji[40]; } ocg_rx_show_hits;

/* The quick reactions offered inline by the message menu. Shortcodes,
 * not literals, because they are stored as a preference and a shortcode is what
 * a user can reasonably be asked to type; oc_emoji_by_name() resolves them
 * through the same catalogue the picker uses, so an unknown name simply drops
 * out instead of writing a broken glyph. */
#define OCG_REACTIONS_QUICK_NAMES_CAP 160
char *ocg_reactions_quick_names(void);                  /* OCG_REACTIONS_QUICK_NAMES_CAP bytes */
const ocg_rxn_chip *ocg_reactions_rxn_chip(void);      /* ocg_reactions_n_rxn_chip() of them */
int ocg_reactions_n_rxn_chip(void);
const ocg_rx_show_hits *ocg_reactions_rx_show_hits(void);   /* ocg_reactions_n_rx_show_hits() of them */
int ocg_reactions_n_rx_show_hits(void);
/* 24, not 16: Appearance alone is 3 + 4 + 4 + 2 + 2 = 15 chips, and a table that
 * silently stops recording makes the last control on a pane simply not respond. */
#define OCG_REACTIONS_CHIPS_MAX 128
ocg_chips *ocg_reactions_chips(void);                  /* OCG_REACTIONS_CHIPS_MAX of them, ocg_reactions_n_chips() set */
int  ocg_reactions_n_chips(void);
void ocg_reactions_n_chips_set(int n);

void ocg_reactions_quick_rebuild(void);
void ocg_reactions_quick_slot_get(int slot, char *out, size_t cap);
int ocg_reactions_quick_slots_filled(void);
/* Put `name` ("" clears) in `slot`. A name already in another slot MOVES here and
 * that slot takes this one's old emoji — a swap, so the set never offers the same
 * reaction twice. */
void ocg_reactions_quick_slot_set(int slot, const char *name);
/* The catalogue shortcode for a glyph the picker returned, or NULL. The picker
 * draws with the user's skin tone applied, but a quick reaction is stored — and
 * always has been — as the base shortcode, so a toned pick resolves to its base. */
const char *ocg_reactions_quick_name_for(const char *glyph);
/* Is `emoji` one of our own reactions on this message? (drives react toggle) */
int ocg_reactions_reaction_is_mine(const oca_msg *msg, const char *emoji);
void ocg_reactions_rx_reveal(int hit);
/* Who reacted (REQ-071) — a list of PEOPLE, so it belongs in the context pane
 * beside the conversation rather than replacing it. Above them, one chip per
 * distinct emoji with its count: the same chip the message carries, so it can be
 * clicked to add yours or take it back without going back to the message. */
void ocg_reactions_draw_reactors_list(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);

#endif /* OCG_REACTIONS_H */
