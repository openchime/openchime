/* Threads: the thread pane, the threads, drafts and later views, pins and poll
 * voters. */
#ifndef OCG_THREAD_H
#define OCG_THREAD_H

#include "ocg/ui.h"
#include "ocg/activity.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/menu.h"
#include "ocg/msgtext.h"
#include "ocg/reactions.h"

/* The Later view's reminder buttons as drawn (REQ-283): each row's message,
 * conversation and reminder. */
typedef struct { ocg_rectf r; uint64_t mid, cid, at; } ocg_remhits;

/* The Drafts pane's own tabs (REQ-228), Slack's three. Numbered separately from
 * the channel tabs above: they share a drawing routine, not a meaning. */
enum { OCG_DTAB_DRAFTS = 0, OCG_DTAB_SCHEDULED, OCG_DTAB_SENT, OCG_DTAB_COUNT };

/* Rows of the open pins overlay: click jumps to the message, the trailing
 * button unpins it. */
typedef struct { ocg_rectf row, unpin; uint64_t mid; } ocg_pinrows;

/* Drafts, scheduled & sent (REQ-228) — Slack's three tabs, in the pane its
 * sidebar row opens. Reached from the Home sidebar, never from the rail. */
const ocg_rectf *ocg_thread_dtab_hit(void);        /* OCG_DTAB_COUNT of them */
ocg_rectf ocg_thread_dnew_btn(void);
/* The Later view's channel column. Same shape as the Files one above,
 * with one honest difference: LIST_SAVED takes NO arguments, unlike LIST_FILES
 * which takes a channel id — so picking a channel here filters the page we already
 * hold instead of re-asking the server. At the 200-item cap that is the whole list
 * for almost anyone; making it exact needs a channel argument on the wire. */
uint64_t ocg_thread_later_chan(void);
void     ocg_thread_later_chan_set(uint64_t cid);
/* The thread pane's "Jump to date" button, as drawn. */
ocg_rectf ocg_thread_thr_date_btn(void);
ocg_rectf ocg_thread_thr_call_btn(void);   /* start a call from this thread (REQ-304) */
ocg_rectf ocg_thread_thr_sum_btn(void);   /* Summarize thread, or empty */
const ocg_remhits *ocg_thread_remhits(void);       /* ocg_thread_n_remhits() of them */
/* The To-do view's rows (REQ-231): a checkbox, a to-do's Edit and Delete; for a
 * saved message (task 0) `id` is the message and `cid` its conversation. */
enum { OCG_TODO_HIT_CHECK = 1, OCG_TODO_HIT_EDIT, OCG_TODO_HIT_DELETE };
typedef struct { ocg_rectf r; int what, task; uint64_t id, cid; int done; } ocg_todo_hit;
const ocg_todo_hit *ocg_thread_todo_hits(void);    /* ocg_thread_n_todo_hits() of them */
int ocg_thread_n_todo_hits(void);
ocg_rectf ocg_thread_todo_new_btn(void);           /* "New to-do", or empty */
int ocg_thread_n_remhits(void);
int  ocg_thread_threads_unread(void);
void ocg_thread_threads_unread_set(int on);
ocg_rectf ocg_thread_threads_unread_btn(void);
const ocg_rectf *ocg_thread_follow_hit(void);      /* one a row drawn */
void ocg_thread_menu_root_set(uint64_t root);
int  ocg_thread_dtab(void);
void ocg_thread_dtab_set(int tab);
const ocg_pinrows *ocg_thread_pinrows(void);       /* ocg_thread_n_pinrows() of them */
int ocg_thread_n_pinrows(void);
uint64_t ocg_thread_hover_pinrow(void);
void     ocg_thread_hover_pinrow_set(uint64_t mid);

void ocg_thread_draw_threads(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
void ocg_thread_draw_drafts(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* Saved items — the Later view (REQ-231). */
void ocg_thread_draw_later(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* A full-pane placeholder for views whose backing feature isn't built yet. */
void ocg_thread_draw_stub_view(ocg_gfx *rt, ocg_rectf reg,
                           const char *title, const char *sub);
/* A thread card's overflow (REQ-062). Its own numbers, like every other context
 * menu: the dropdown space is crowded and "700" here cannot be mistaken for a
 * notification level there. */
void ocg_thread_menu_run(ocg_window *hwnd, int cmd);
/* Who voted on poll `mid`, in the context pane (REQ-225). */
void ocg_thread_poll_voters_open(uint64_t mid);
/* A channel's pinned messages (REQ-230). Each row is the message itself, so the
 * list is readable without jumping — and clicking still jumps, because a pin is
 * usually a pointer into a conversation rather than the whole of it. */
void ocg_thread_draw_pinlist(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* Who voted (REQ-225), in the context pane as who reacted is: each option with
 * how many picked it, and under it the people who did. The pane is a snapshot
 * the daemon sent; a vote from here asks for it again (ocg_transcript_poll_toggle). */
void ocg_thread_draw_voters_list(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
void ocg_thread_draw_thread(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);

#endif /* OCG_THREAD_H */
