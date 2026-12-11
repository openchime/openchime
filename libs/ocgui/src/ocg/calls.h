/* Calls: the call view and page, the strip and the sidebar's section, New Call
 * and pre-join, cameras and screen sharing, encrypted DMs, and the call
 * engine's devices (CALLS.md). */
#ifndef OCG_CALLS_H
#define OCG_CALLS_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/notify.h"
#include "ocg/prefs.h"
#include "ocg/reactions.h"
#include "ocg/feedback.h"
#include "ocg/toasts.h"

/* Encrypted DMs (PRIVATE-DM.md): an ordinary DM, shown as one, whose session's
 * controls (accept, decline, trust, the safety words, end, put away) are call
 * buttons (ocg_msgtext_call_btn_add) in a command range of their own, so they are clicked,
 * spoken and scripted as a call's are. Accept and decline name an invitation by
 * its index in m->pdms; the rest act on the conversation shown. One asked for
 * from New message is kept (`ocg_calls_pdm_ask_peer_set`) until it opens, when it is shown and
 * `ocg_calls_pdm_ask_text()` is sent into it. */
#define OCG_PD_FIRST   2550

#define OCG_PD_SAFETY  2553

#define OCG_PD_CLOSE   2554

#define OCG_PD_ACCEPT0 2560   /* + index into m->pdms */

#define OCG_PD_DECLINE0 (OCG_PD_ACCEPT0 + OCA_PDM_VIEW_MAX)

#define OCG_PD_LAST    (OCG_PD_DECLINE0 + OCA_PDM_VIEW_MAX - 1)

typedef struct { ocg_rectf r; uint64_t ch; } ocg_call_rows;

occ_call_engine *ocg_calls_call_engine(void);
uint64_t        ocg_calls_call_view_id(void);
float           ocg_calls_home_scroll(void);
void            ocg_calls_home_scroll_set(float y);
float           ocg_calls_cpage_scroll(void);
void            ocg_calls_cpage_scroll_set(float y);
int             ocg_calls_home_split(void);
void            ocg_calls_cpick_subject_set(ocg_field *f);
void            ocg_calls_cpick_q_set(ocg_field *f);
uint64_t ocg_calls_pj_id(void);
int             ocg_calls_n_sb_live(void);
void            ocg_calls_n_sb_live_set(int n);
int             ocg_calls_call_ptt(void);
void            ocg_calls_call_ptt_set(int on);
int             ocg_calls_cpick_invite(void);
ocg_rectf       ocg_calls_call_hdr_btn(void);
void            ocg_calls_call_hdr_btn_set(ocg_rectf r);
ocg_rectf       ocg_calls_cstrip(void);
ocg_rectf       ocg_calls_cstrip_mute(void);
ocg_rectf       ocg_calls_cstrip_leave(void);
const ocg_call_rows *ocg_calls_call_rows(void);   /* ocg_calls_n_call_rows() of them */
int             ocg_calls_n_call_rows(void);
void     ocg_calls_pdm_ask_peer_set(uint64_t uid);
char    *ocg_calls_pdm_ask_text(void);
void     ocg_calls_pdm_ask_text_set(char *text);
int      ocg_calls_share_on(void);
int      ocg_calls_share_full(void);
void     ocg_calls_share_full_set(int on);
int      ocg_calls_share_actual(void);
float    ocg_calls_share_sx(void);
void     ocg_calls_share_sx_set(float x);
float    ocg_calls_share_sy(void);
void     ocg_calls_share_sy_set(float y);
ocg_gfx_tex *ocg_calls_share_tex(void);
ocg_rectf       ocg_calls_share_stage(void);
/* Drawing on someone else's share with the pointer (CALLS.md §6.10): a press,
 * a move and a release over the picture; 1 when it was theirs. */
int             ocg_calls_draw_down(float x, float y);
int             ocg_calls_draw_move(float x, float y);
int             ocg_calls_draw_up(void);
void     ocg_calls_share_pick_pending_set(int on);
ocg_rectf       ocg_calls_home_list(void);
int ocg_calls_nc_btn_from(void);
int ocg_calls_nc_btn_to(void);

/* Nothing drawn this frame keeps a hit-box from the last. */
void ocg_calls_call_rects_reset(void);
void ocg_calls_call_conv_label(const oca_model *m, uint64_t ch, char *out, size_t cap);
/* The call conversation `ch`'s call button is about (CALLS.md §1): the one this
 * client is in, if it was started from there, else the running one started
 * from there that this user is asked to; 0 for none. */
uint64_t ocg_calls_call_id_from(const oca_model *m, uint64_t ch);
/* Height the section takes: a header and a row per call; nothing at all when
 * there is no call to list, rather than a heading over "No calls" -- a call is
 * started from the conversation's header, where its people are. */
float ocg_calls_section_h(const oca_model *m);
/* The sidebar's Calls row (CALLS.md §1): Calls home, with how many calls are
 * going on that this user is asked to, and New call beside it. */
float ocg_calls_draw_calls_section(ocg_gfx *rt, const oca_model *m, float sy, float sx0, float sx1);
float ocg_calls_call_strip_h(const oca_model *m);
void ocg_calls_draw_call_strip(ocg_gfx *rt, const oca_model *m, float h);
/* Under the header: each invitation to an encrypted conversation, wherever you
 * are; and, in an encrypted DM, where its session stands on this device. The
 * transcript starts under it. Returns its height. */
float ocg_calls_draw_e2e_strip(ocg_gfx *rt, const oca_model *m, float x0, float w, float top);
/* Under a conversation's header while it has a call: who is in it and for how
 * long, with Join (Open once you are in it), and Decline when you were asked.
 * The way into a call is where the conversation is, not only a numbered phone in
 * the header. Returns its height. */
float ocg_calls_draw_call_banner(ocg_gfx *rt, const oca_model *m, float x0, float w, float top);
/* The Calls panel (CALLS.md §2): Active pinned at the top, Past scrolling
 * under date headings, the filters, New call; and, on a wide window, the
 * selected call's page beside the list. */
void ocg_calls_draw_calls_home(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
void ocg_calls_draw_call_page(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
void ocg_calls_draw_call_view(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* A click in New Call: its own controls only, never what is under the card. */
int ocg_calls_newcall_click(ocg_window *hwnd, int x, int y);
void ocg_calls_newcall_close_open(void);
/* The dialog closed, however: its fields put away, the preview let go. */
void ocg_calls_newcall_closed(void);
/* How many more the call has room for: the cap less the starter, or less who
 * is in it and asked. */
int ocg_calls_newcall_room(const oca_model *m);
int ocg_calls_newcall_ticked(void);
void ocg_calls_draw_newcall(ocg_gfx *rt, const oca_model *m, ocg_rectf body);
void ocg_calls_prejoin_closed(void);
void ocg_calls_draw_prejoin(ocg_gfx *rt, const oca_model *m, ocg_rectf body);
/* The call view, for call `id` (0: the one starting). */
void ocg_calls_call_open_view(ocg_window *hwnd, uint64_t id);
void ocg_calls_call_join_here(ocg_window *hwnd, uint64_t ch);
/* Start a call in `ch` (REQ-301): everyone, up to the cap; the starter picks
 * when there are more. A channel's members are asked for first if this client
 * does not hold them. */
void ocg_calls_call_start_here(ocg_window *hwnd, uint64_t ch);
/* The start's confirmation said yes: the start it asked about goes on. */
void ocg_calls_call_start_confirmed(ocg_window *hwnd, uint64_t ch);
/* Once a tick: a start waiting on a member list goes when the list is in. */
void ocg_calls_call_tick(ocg_window *hwnd);
void ocg_calls_pdm_cmd(ocg_window *hwnd, int cmd);
/* What changed: an invitation said once (its words only); the one this device
 * asked for, or accepted, shown when it is open, with what was waiting to be
 * sent; a refusal or an end said. */
void ocg_calls_pdm_tick(ocg_window *hwnd);
void ocg_calls_call_cmd(ocg_window *hwnd, int cmd);
/* Start a call from a thread (REQ-304): the picker, with the thread's people. */
void ocg_calls_call_start_thread(ocg_window *hwnd, uint64_t ch, uint64_t root);
/* The preferred microphone (and speaker) checked, asking when one is missing
 * or not in use: before a call or voice input. */
void ocg_calls_device_check(ocg_window *hwnd, int speaker_too);
/* A notice the in-call poll found due, and its action. */
void ocg_calls_device_due_show(ocg_window *hwnd);
void ocg_calls_device_notice_act(ocg_window *hwnd, int capture);
/* A click in the call's parts of the window; 1 if it was one. */
int ocg_calls_call_click(ocg_window *hwnd, int x, int y);
/* Push to talk in a call: the chord that dictates outside one (CALLS.md §2). */
int ocg_app_call_ptt(ocg_window *hwnd, int down);
/* Stop, whether asked to here or because it cannot go on. */
void ocg_calls_share_end(int tell);
/* Full screen: the shared picture over the whole window, and a bar under it. */
void ocg_calls_draw_share_full(ocg_gfx *rt, const oca_model *m, float W, float H);
/* An invitation toast (REQ-302): Join and Decline, and the call sound. */
void ocg_calls_notify_call(const char *title, const char *body, const char *source,
                        uint64_t ws_slot, uint64_t channel_id);
void ocg_calls_call_tips_draw(ocg_gfx *rt, const oca_model *m, float W);

#endif /* OCG_CALLS_H */
