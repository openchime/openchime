/* Search: the search panel, its filters and results. */
#ifndef OCG_SEARCH_H
#define OCG_SEARCH_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/members.h"
#include "ocg/modal.h"
#include "ocg/feedback.h"

/* Search-overlay result hit-boxes (row -> its channel AND message). */
typedef struct { float top, bot; uint64_t cid, mid; } ocg_searchrows;

/* The search results' filters panel (REQ-081): a view of the query text, never
 * a second filter state. Its controls in the order drawn and tabbed through;
 * ocg_search_sf_focus() is the one with the keyboard, -1 none. */
enum { OCG_SF_FROM = 0, OCG_SF_IN, OCG_SF_FILE, OCG_SF_LINK, OCG_SF_IMAGE, OCG_SF_VIDEO, OCG_SF_AFTER, OCG_SF_BEFORE, OCG_SF_ON, OCG_SF_N };

const ocg_searchrows *ocg_search_searchrows(void);  /* ocg_search_n_searchrows() of them */
int ocg_search_n_searchrows(void);
/* Search's tabs: Messages, Files, Channels, People (OCG_STAB_*), one query
 * filling all four. A click on a tab, or on a Files, Channels or People row:
 * 1 when it was one. */
enum { OCG_STAB_MESSAGES = 0, OCG_STAB_FILES, OCG_STAB_CHANNELS, OCG_STAB_PEOPLE, OCG_STAB_COUNT };
int  ocg_search_tab(void);
int  ocg_search_click(ocg_window *hwnd, float x, float y);
/* Webhook-overlay row hit-boxes (row -> webhook id, for delete). */
/* Per-row action buttons: enable/disable, rotate, delete. */
ocg_rectf ocg_search_srch_more_btn(void);
ocg_rectf ocg_search_excluded_btn(void);              /* "N conversations left out of search" */
void      ocg_search_excluded_open(ocg_window *hwnd);   /* the list, to put them back */
/* The order search results come in (OC_SEARCH_*), chosen in the search pane and
 * kept for the next search; the three choices' hit-boxes, as drawn. */
uint8_t ocg_search_sort(void);
void    ocg_search_sort_set(uint8_t sort);
const ocg_rectf *ocg_search_srch_sort_btn(void);    /* 3 of them */
/* What it searches now (oc_model_search_target): its kind, the conversation a
 * message search is limited to, and the words it shows while empty. */
ocg_rectf ocg_search_top_box(void);
void      ocg_search_top_box_set(ocg_rectf box);
uint8_t  ocg_search_top_kind(void);
void     ocg_search_top_kind_set(uint8_t kind);
void     ocg_search_top_scope_set(uint64_t scope);
ocg_rectf ocg_search_srch_widen(void);
/* "Save as channel" (0, public scope) and "Save for me" (1, personal). */
ocg_rectf ocg_search_srch_save(int k);
const ocg_rectf *ocg_search_sf_r(void);             /* OCG_SF_N of them */
int  ocg_search_sf_focus(void);
void ocg_search_sf_focus_set(int i);
float ocg_search_srch_scroll(void);
void  ocg_search_srch_scroll_set(float y);
float ocg_search_srch_max(void);

/* Show or hide the search-overlay query ocg_field ocg_search_draw_search() draws.
 * g_srch_box is only valid after a paint, so this runs from the paint path as
 * well as on resize. */
void ocg_search_layout_search(ocg_window *hwnd);
/* The control at `k` does what it is: a picker opens, a box turns over, a date
 * ocg_field takes the keyboard. */
void ocg_search_sf_activate(ocg_window *hwnd, int k);
/* The keys while a picker or a box of the panel has the keyboard (no field):
 * Space turns a box over, Enter opens a picker or turns a box over, Tab moves,
 * Escape closes the results. Every key is taken: none reaches the composer. */
int ocg_search_sf_key(ocg_window *hwnd, int key);
/* A date field's keys: Enter applies it, Tab moves on, Escape closes. */
int ocg_search_sf_date_key(ocg_field *f, int key, int ctrl, int shift);
/* Ctrl+F: the top bar's ocg_field takes the keyboard, its text selected, so what
 * is typed replaces it. Nothing opens until Enter. */
void ocg_search_open(ocg_window *hwnd);
/* Enter runs a message search (Files and People filter as typed); Escape
 * clears the ocg_field and closes the results. */
int ocg_search_srch_key(ocg_field *f, int key, int ctrl, int shift);
/* Files and People filter as the ocg_field changes, as their own boxes did. */
void ocg_search_srch_changed(ocg_field *f);
void ocg_search_draw_search(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);

#endif /* OCG_SEARCH_H */
