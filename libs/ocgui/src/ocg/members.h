/* Members: the member list, a person's profile card, and the directory. */
#ifndef OCG_MEMBERS_H
#define OCG_MEMBERS_H

#include "oca/templates.h"
#include "ocg/ui.h"
#include "ocg/activity.h"
#include "ocg/composer.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/reactions.h"
#include "ocg/summary.h"
#include "ocg/thread.h"
#include "ocg/feedback.h"

/* The card's links, from the workspace's own fields: where each was drawn. */
typedef struct { ocg_rectf r; uint64_t field_id; uint64_t uid; } ocg_prof_link;   /* uid: a person field's person (REQ-240), 0 a link */

/* The SELF card's action buttons — the commands the profile popover no longer
 * lists top-level. Each carries a ocg_dispatch_menu_dispatch cmd; the bodies are all
 * self-contained. */
typedef struct { ocg_rectf r; int cmd; } ocg_selfcard_btn;

typedef struct { ocg_rectf r; uint64_t uid; ocg_rectf rm; int via; } ocg_memrows;

/* Groups in the pane (REQ-309): their rows, each row's Remove, and the Add
 * group / Remove group buttons under the header. A member row's Remove shows
 * while the row is hovered, and is kept here while it is drawn. */
typedef struct { ocg_rectf r, rm; uint64_t gid; } ocg_memgrprows;

int  ocg_members_chrome_hover(void);
void ocg_members_chrome_hover_set(int which);
uint64_t ocg_members_mem_hover(void);
void     ocg_members_mem_hover_set(uint64_t uid);
ocg_rectf ocg_members_prof_dm_btn(void);
ocg_rectf ocg_members_prof_files_btn(void);     /* View files: empty when not offered */
ocg_rectf ocg_members_prof_say_btn(void);   /* Play how the name is said; empty when not shown */
ocg_rectf ocg_members_prof_mute_btn(void);
ocg_rectf ocg_members_prof_block_btn(void);
const ocg_prof_link *ocg_members_prof_link(void);        /* ocg_members_n_prof_link() of them */
int ocg_members_n_prof_link(void);
const ocg_selfcard_btn *ocg_members_selfcard_btn(void);  /* ocg_members_n_selfcard_btn() of them */
int ocg_members_n_selfcard_btn(void);
/* Your own card as others see it (Preview as others see it): its button, the
 * bar's Close, and turning it on or off. */
ocg_rectf ocg_members_prof_preview_btn(void);
ocg_rectf ocg_members_prof_preview_close(void);
void ocg_members_prof_preview_set(int on);
int  ocg_members_await_invite(void);
int  ocg_members_await_batch(void);          /* several invited, awaiting their answers */
void ocg_members_await_batch_set(int on);
void ocg_members_await_invite_set(int on);
ocg_rectf ocg_members_rp_back(void);
ocg_rectf ocg_members_rp_close(void);
/* Members-pane row hit-boxes. The full rect, not just top/bot: testing y alone
 * made every click at that height — right across the transcript — open a
 * profile, which is how the profile pane kept appearing unbidden.
 *
 * Members-pane row hit-boxes. The full rect, not just top/bot: testing y alone
 * made every click at that height — right across the transcript — open a
 * profile, which is how the profile pane kept appearing unbidden. */
/* `rm` is the row's Remove while one is shown (the hovered row's), and
 * `via` whether it is dimmed because a group keeps them in. */
const ocg_memrows *ocg_members_memrows(void);            /* ocg_members_n_memrows() of them */
int ocg_members_n_memrows(void);
const ocg_memgrprows *ocg_members_memgrprows(void);      /* ocg_members_n_memgrprows() of them */
int ocg_members_n_memgrprows(void);
/* The members pane scrolls (REQ-031): a channel roster runs to 500, the pane
 * holds about twenty, and the rest used to be unreachable -- the list simply
 * stopped drawing at the bottom edge. `ocg_members_mem_max()` is how far it can go, computed
 * in the paint that knows the pane's height. */
float ocg_members_mem_scroll(void);
void  ocg_members_mem_scroll_set(float y);
/* The members pane scrolls (REQ-031): a channel roster runs to 500, the pane
 * holds about twenty, and the rest used to be unreachable -- the list simply
 * stopped drawing at the bottom edge. `g_mem_max` is how far it can go, computed
 * in the paint that knows the pane's height. */
float ocg_members_mem_max(void);
int  ocg_members_await_reset(void);
void ocg_members_await_reset_set(int on);
/* The schedule section (REQ-136): mode chips, the base window's two time fields,
 * and — in custom mode — a checkbox and two time fields per weekday. */
/* The Threads pane (REQ-062): its unread-only toggle and the per-card
 * "turn off replies" targets. */
#define OCG_MEMBERS_DIR_FILTER_CAP 80
char *ocg_members_dir_filter(void);                        /* OCG_MEMBERS_DIR_FILTER_CAP bytes */
/* The members pane's heading-row buttons: Add person opens the people picker
 * in the pane (REQ-229), as the header's Add people does; Add group adds a group
 * to the channel (REQ-309). */
ocg_rectf ocg_members_mem_addppl(void);
ocg_rectf ocg_members_grp_plus(void);

void ocg_members_show_member_menu(ocg_window *hwnd, const oca_model *m, uint64_t uid, float cx, float cy);
void ocg_members_member_menu_run(ocg_window *hwnd, int cmd);
/* "Invite people": by address where the workspace signs people in through a
 * provider, by one-time token where it has password accounts, and either where
 * it has both -- a workspace refuses the kind it cannot redeem. */
void ocg_members_invite_people(ocg_window *hwnd, uint8_t role);
/* Open channel `cid`'s members pane (REQ-031), with the people picker when
 * `adding`: the header's Add people and the channel menu's Add someone and
 * Remove someone all come here, the last without the picker -- a person's
 * Remove is on their row. */
void ocg_members_open(ocg_window *hwnd, uint64_t cid, int adding);
/* Once a tick: an adding refused because those people have a conversation
 * already opens that one, saying so. */
void ocg_members_dm_exists_tick(const oca_model *m);
/* A channel asked to be made under `name`: once the daemon says it is made, it opens with Add
 * people showing, whose Cancel reads Skip (as Slack does), and what template
 * `tpl` (NULL for none) sets beyond its topic and description is set. */
void ocg_members_await_created(const char *name, const oca_channel_template *tpl);
void ocg_members_created_tick(ocg_window *hwnd);
/* Whether Add people's Cancel reads Skip: opened for a channel just made. */
int ocg_members_add_skips(void);
/* The people directory (REQ-289).
 *
 * Slack's shape: a full pane with a search ocg_field and a row per person — avatar,
 * display name, title, presence — and clicking one opens their profile. Ours
 * filters the roster the client already holds, because it holds all of it
 * (LIST_USERS returns the workspace) and a search op would be a round trip to
 * answer a question already in memory.
 *
 * It exists at all because the roster now carries title, timezone and status
 * (REQ-289): before that a client knew nothing about anyone but itself, and a
 * directory would have been a list of names. */
void ocg_members_draw_directory(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* The directory's tabs (CLIENT.md, "The directory"). */
enum { OCG_DIR_PEOPLE = 0, OCG_DIR_CHANNELS = 1, OCG_DIR_GROUPS = 2 };
void ocg_members_dir_tab_set(int tab);
int  ocg_members_dir_tab(void);
/* A press in the directory: a tab, a filter or sort, a channel's Join or
 * Open. 1 when it was one. */
int  ocg_members_dir_click(ocg_window *hwnd, float x, float y);
/* Close the profile, if one is open. "Which profile is showing" is two
 * variables, the pane's mode and the user id, and they change together or not
 * at all: clearing the id alone left the pane in profile mode drawing user 0 --
 * "user", Offline, a Message button -- in place of whoever had been there. */
void ocg_members_profile_close(void);
/* Open somebody's profile — the ONLY way the pane is opened, so an id we cannot
 * resolve can never reach it. It used to be set directly at two call sites, and an
 * id the roster does not know produced a card reading "user", "Offline", a blank
 * avatar and a Message button that would have opened a DM with nothing. An empty
 * profile is not a state to render nicely; it is one to refuse. */
int ocg_members_profile_open(uint64_t uid);
/* Every hit-box the members pane draws, forgotten together: a pane not drawn
 * this frame must not take a click where its buttons were. */
void ocg_members_mem_hits_clear(void);
void ocg_members_draw_members(ocg_gfx *rt, const oca_model *m, float W, float H);

#endif /* OCG_MEMBERS_H */
