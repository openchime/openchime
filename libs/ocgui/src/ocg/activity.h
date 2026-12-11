/* The activity list: mentions, replies and reactions across conversations. */
#ifndef OCG_ACTIVITY_H
#define OCG_ACTIVITY_H

#include "ocg/ui.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/summary.h"

/* A row's key: its message, or for a summary notice the notice marked by the
 * top bit, so the two kinds of id never meet in the selection or the hover. */
#define OCG_ACT_NOTICE_BIT (1ull << 63)
/* A row's key for a reminder on one of my to-dos (REQ-231): its id, marked. */
#define OCG_ACT_TODO_BIT   (1ull << 62)

typedef struct { ocg_rectf r; uint64_t cid; } ocg_browse_rows;

enum { OCG_OVL_AUDIT = 1, OCG_OVL_WEB, OCG_OVL_REACT, OCG_OVL_NOTIFY, OCG_OVL_KEYS, OCG_OVL_LATER, OCG_OVL_FILES, OCG_OVL_BROWSE, OCG_OVL_INVITES, OCG_OVL_SESSIONS, OCG_OVL_PREFS, OCG_OVL_WSMGR, OCG_OVL_GROUPS, OCG_OVL_ALERTS, OCG_OVL_EMOJI, OCG_OVL_SNIPPET, OCG_OVL_SOURCE, OCG_OVL_MEMBERS };

/* Rows of the two per-user views, so a click can jump to the message. */
/* `did`: on a Drafts row, a named draft's id (REQ-223), 0 the composer's. */
typedef struct { ocg_rectf row, act; uint64_t mid, cid, root, did; } ocg_listrows;

/* Activity lives in the SECOND column and the conversation stays in the main one
 * (ARCH-94): the list is navigation, and clicking an item should show you the
 * conversation from that point — not replace it with a page you then have to
 * leave. Same shape as the DM list, for the same reason.
 *
 * The filter is over `kind`, which is all the wire carries; Slack additionally
 * splits DMs out, which for us is a property of the channel rather than of the
 * activity, and is left until it earns its place. */
enum { OCG_AF_ALL = 0, OCG_AF_MENTIONS, OCG_AF_REACTIONS, OCG_AF_THREADS,
       OCG_AF_UNREADS, OCG_AF_DMS, OCG_AF_CHANNELS, OCG_AF_COUNT };

#define OCG_ACTIVITY_LISTROWS_MAX 128
ocg_listrows *ocg_activity_listrows(void);              /* OCG_ACTIVITY_LISTROWS_MAX of them, ocg_activity_n_listrows() set */
int  ocg_activity_n_listrows(void);
void ocg_activity_n_listrows_set(int n);
uint64_t ocg_activity_listrow_hover(void);
void     ocg_activity_listrow_hover_set(uint64_t id);
void ocg_activity_act_filter_set(int filter);
const ocg_rectf *ocg_activity_act_filters(void);       /* OCG_AF_COUNT of them */
/* "From": who caused an item, OCA_ACT_FROM_* (Anyone, People, Agents), filtered
 * here over what the server listed. A screen reader's press arrives as
 * OCG_AT_ACTFILTER with OCG_ACTIVITY_FROM_TOKEN + the choice. */
#define OCG_ACTIVITY_FROM_TOKEN 100
void ocg_activity_act_from_set(int from);
int  ocg_activity_act_from(void);
const ocg_rectf *ocg_activity_act_from_r(void);        /* OCA_ACT_FROM_COUNT of them */
void ocg_activity_act_selected_set(uint64_t id);
const ocg_browse_rows *ocg_activity_browse_rows(void);  /* ocg_activity_n_browse_rows() of them */
int ocg_activity_n_browse_rows(void);

/* Which question the server is being asked for the current tab. The first four
 * tabs are one server answer filtered here (they are all "what involved me");
 * the last three are different QUERIES, so changing to one re-asks. */
uint8_t ocg_activity_act_wire_filter(void);
void ocg_activity_draw_activity_list(ocg_gfx *rt, const oca_model *m, float h);
/* The channel directory (REQ-038). Unjoined channels first: what you can act on is
 * the reason you opened this, and the ones you are already in are in the sidebar. */
void ocg_activity_draw_browse(ocg_gfx *rt, const oca_model *m, ocg_rectf body);

#endif /* OCG_ACTIVITY_H */
