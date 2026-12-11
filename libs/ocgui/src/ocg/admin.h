/* The admin pages: members' invites, groups, custom emoji, profile fields,
 * agents and AI clients, webhooks, alerts, storage, usage, the audit log and
 * blocks. */
#ifndef OCG_ADMIN_H
#define OCG_ADMIN_H

#include "ocg/ui.h"
#include "ocg/activity.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/prefs.h"
#include "ocg/feedback.h"

/* The channel tab strip under the header. Slack's shape: the channel
 * name and its controls on one row, and the channel's own sub-views on the next.
 * It also fixes something structural — Pins and Files used to replace the
 * transcript with only "Esc to close" as the way back, so there was no standing
 * sense of where you were. */
#define OCG_TABBAR_H    OCG_UIS(34.0f)

typedef struct { ocg_rectf r; uint64_t sid; } ocg_sess_rows;

typedef struct { ocg_rectf r; uint64_t id; } ocg_invrows;

/* Admin > Alerts (REQ-263): each unacknowledged entry's Acknowledge, and the
 * one that acknowledges them all (id 0). */
typedef struct { ocg_rectf r; uint64_t id; char key[OCW_MAX_ALERT_KEY + 1]; } ocg_alertrows;

/* Admin > Custom emoji (REQ-072): each row's Delete, where it is offered, and
 * the row's name; and the picker's Manage link, which opens it. */
typedef struct { ocg_rectf r; char name[48]; } ocg_emojirows;

typedef struct { ocg_rectf r; char name[48]; } ocg_emojiren;

typedef struct { ocg_rectf r; uint64_t wid; int act; int disabled; } ocg_webacts;

typedef struct { float top, bot; uint64_t wid; } ocg_webrows;

/* The actor and action pickers: each row's actor and action narrow the log to
 * them when clicked, and their chip clears that filter again. */
typedef struct { ocg_rectf actor, action, row; uint64_t actor_id; char action_name[48]; int idx; } ocg_audit_rowhits;

typedef struct { ocg_rectf r; int kind; uint64_t id; char aid[OCG_ACC_AID_MAX]; char name[96]; } ocg_whbtns;

const ocg_rectf *ocg_admin_adm_tabs(void);              /* OCG_ADM_COUNT of them */
/* The Members tab: its headers, rows, select-all and bulk buttons. 1 when the
 * click was one of them. And its tick: the bulk action's next change. */
int  ocg_admin_members_click(float x, float y);
void ocg_admin_members_tick(void);
const ocg_whbtns *ocg_admin_whbtns(void);               /* ocg_admin_n_whbtns() of them */
int      ocg_admin_n_whbtns(void);
const ocg_sess_rows *ocg_admin_sess_rows(void);         /* ocg_admin_n_sess_rows() of them */
int      ocg_admin_n_sess_rows(void);
uint64_t ocg_admin_agt_sel(void);
void     ocg_admin_agt_sel_set(uint64_t agent);
uint64_t ocg_admin_confirm_cid(void);
const ocg_invrows *ocg_admin_invrows(void);             /* ocg_admin_n_invrows() of them */
const ocg_alertrows *ocg_admin_alertrows(void);         /* ocg_admin_n_alertrows() of them */
int ocg_admin_n_alertrows(void);
int ocg_admin_n_invrows(void);
const ocg_emojirows *ocg_admin_emojirows(void);         /* ocg_admin_n_emojirows() of them */
const ocg_emojiren *ocg_admin_emojiren(void);           /* ocg_admin_n_emojiren() of them */
int ocg_admin_n_emojiren(void);
int ocg_admin_n_emojirows(void);
const char *ocg_admin_confirm_emoji(void);
const ocg_webacts *ocg_admin_webacts(void);             /* ocg_admin_n_webacts() of them */
int ocg_admin_n_webacts(void);
const ocg_webrows *ocg_admin_webrows(void);             /* ocg_admin_n_webrows() of them */
int ocg_admin_n_webrows(void);
/* Audit family filter: 0 = all, else the OC audit family id. */
const ocg_rectf *ocg_admin_audit_filters(void);         /* ocg_admin_n_audit_filters() of them */
int ocg_admin_n_audit_filters(void);
const ocg_audit_rowhits *ocg_admin_audit_rowhits(void); /* ocg_admin_n_audit_rowhits() of them */
/* The audit row the keyboard is on (an index into the model's page), -1 for
 * none; and the entry an open row menu is about, copied, since a page can
 * arrive between opening the menu and choosing from it. */
int   ocg_admin_audit_focus(void);
void  ocg_admin_audit_focus_set(int idx);
int   ocg_admin_n_audit_rowhits(void);
ocg_rectf ocg_admin_audit_clear_actor(void);
ocg_rectf ocg_admin_audit_clear_action(void);
#define OCG_ADMIN_AUDIT_ACTOR_NAME_CAP 64
char *ocg_admin_audit_actor_name(void);                   /* OCG_ADMIN_AUDIT_ACTOR_NAME_CAP bytes */
/* TUI parity plus a refresh. The TUI's version groups the numbers into
 * Disk / Policy / Reclaimed and flags pressure and evictions in red; this was a
 * flat key/value dump with no way to ask again. */
ocg_rectf ocg_admin_storage_refresh(void);

/* Admin > Custom emoji's keys while no ocg_field has them, on the Workspaces
 * dialog's pattern: the arrows, Page Up/Down, Home and End move through the rows
 * and Delete asks about the one selected, where Delete is offered. Tab is the
 * way to the search box, and Esc takes the keyboard off the row. */
int ocg_admin_emoji_admin_key(ocg_window *hwnd, int vk);
/* The open channel's roster follows its groups (REQ-309): a group given or
 * taken, or someone added to or removed from one of them, changes who is in it,
 * and nothing else asks for the list again. So does every CHANNEL_INFO for the
 * channel (info_seq): an invite or a removal is answered with one, and a pane
 * that did not ask again kept listing the channel as it was. A signature of the
 * three, compared each tick. */
void ocg_admin_groups_roster_tick(const oca_model *m);
/* A token minted: taken from the model, which forgets it, to be shown once. */
void ocg_admin_agents_take_token(void);
void ocg_admin_agents_press(ocg_window *hwnd, int kind, uint64_t id);
/* A new webhook's secret: taken from the model, which forgets it, to be shown once. */
void ocg_admin_webhooks_take_secret(void);
void ocg_admin_webhooks_press(ocg_window *hwnd, int kind, uint64_t id);
void ocg_admin_select(int t);
/* The picker's Manage link: Admin > Custom emoji, which a member is shown too. */
void ocg_admin_emoji_manage_open(ocg_window *hwnd);
/* A custom emoji asked for by name: "Added :name:." once the list holds it, or the
 * refusal, said from the tick. */
void ocg_admin_emoji_add_wait(const char *name);
void ocg_admin_emoji_add_tick(const oca_model *m);
/* Which tab entering Admin opens: Alerts while any is unacknowledged -- the badge
 * that brought the person here is about them -- else the tab last shown. */
int ocg_admin_entry_tab(const oca_model *m);
/* A click in Admin > Groups. 1 if it was one. */
int ocg_admin_groups_click(ocg_window *hwnd, const oca_model *m, int x, int y);
int ocg_admin_pfields_click(ocg_window *hwnd, const oca_model *m, int x, int y);
/* Admin, Linkifiers (MARKDOWN.md §4). */
void ocg_admin_draw_linkifiers(ocg_gfx *rt, const oca_model *m, ocg_rectf body);
int  ocg_admin_linkifiers_click(ocg_window *hwnd, const oca_model *m, int x, int y);
/* Rename `name` (REQ-072): the old name keeps showing the image. */
void ocg_admin_emoji_rename_ask(ocg_window *hwnd, const char *name);
/* Ask before deleting `name`: the messages that used it keep the shortcode. */
void ocg_admin_emoji_delete_ask(ocg_window *hwnd, const char *name);
void ocg_admin_draw_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* The caller's live sessions (REQ-182). Read-only: revoking ONE session needs a
 * per-session op the wire does not have — "Sign out everywhere" already exists and
 * revokes all of them, so this shows what that would affect rather than offering a
 * per-row button that cannot work. */
void ocg_admin_draw_sessions(ocg_gfx *rt, const oca_model *m, ocg_rectf body);
/* Why someone cannot be taken out of a channel on their own (REQ-309): one
 * text, for the channel menu and the members pane alike. */
void ocg_admin_via_group_reason(char *buf, size_t cap, const char *name, const char *handle);
/* Taking a group off a channel can take many people with it, so it is asked
 * first -- from the pane's row and the menu alike. */
void ocg_admin_channel_group_remove_ask(ocg_window *hwnd, const oca_model *m, uint64_t cid, uint64_t gid);
/* Add a group to a channel, or take one off: a choice of those it does not
 * have, or of those it does. The channel menu and the members pane both come
 * here. */
void ocg_admin_channel_group_pick(ocg_window *hwnd, const oca_model *m, uint64_t cid, int add);
/* `embedded` = drawn inside another surface that already has a header (the Admin
 * view). Two stacked titles, the inner one offering "Esc to close" for something
 * Esc does not close, is worse than no title. */
void ocg_admin_draw_storage(ocg_gfx *rt, const oca_model *m, ocg_rectf reg, int embedded);
/* A click on a period chip: ask again for that period. */
int ocg_admin_usage_click(float x, float y);
void ocg_admin_draw_audit(ocg_gfx *rt, const oca_model *m, ocg_rectf reg, int embedded);
void ocg_admin_draw_weblist(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* The menu for entry `idx` of the page, at (x, y). 0 when it offers nothing. */
int ocg_admin_audit_menu_open(ocg_window *hwnd, const oca_model *m, int idx, float x, float y);
void ocg_admin_audit_menu_run(ocg_window *hwnd, int cmd);
/* The audit pane's keys while the keyboard is in no field: Up, Down, Home and
 * End move a row focus the paint keeps in view; Shift+F10 or the Menu key then
 * opens that row's menu (kb_context_menu). Returns 1 when the key was the pane's. */
int ocg_admin_audit_key(ocg_window *hwnd, int vk);

#endif /* OCG_ADMIN_H */
