/* About OpenChime and what is new. */
#ifndef OCG_ABOUT_H
#define OCG_ABOUT_H

#include "ocg/ui.h"
#include "ocg/draw.h"

/* What's new (CLIENT.md): the About card showing this build's release notes
 * instead of its rows, asked of the workspace's daemon without holding the
 * window (oca_client_get_release_notes). The state is the card's. */
enum { OCG_WN_NONE = 0, OCG_WN_LOADING, OCG_WN_SHOWN, OCG_WN_NOTRELEASE, OCG_WN_FAILED };

enum { OCG_ABOUT_ROWS = 3 };   /* client, server, protocol: the card is sized to them */

typedef struct { ocg_rectf r; char url[OCA_RN_URL]; } ocg_wn_links;

const ocg_wn_links *ocg_about_wn_links(void);     /* ocg_about_n_wn_links() of them */
int ocg_about_n_wn_links(void);
int  ocg_about_whatsnew(void);
void ocg_about_whatsnew_set(int on);
/* A help article in the card (help.h): its index, or -1 for none. */
int  ocg_about_article(void);
void ocg_about_article_set(int i);
void ocg_about_wn_set(int state);
/* The About tab's scroll offset and the room it has to move (REQ-034/035/036):
 * its content is prose whose height follows the text scale, so at the larger
 * sizes it outgrows the pane. */
float ocg_about_scroll(void);
void  ocg_about_scroll_set(float y);
/* The About tab's scroll offset and the room it has to move (REQ-034/035/036):
 * its content is prose whose height follows the text scale, so at the larger
 * sizes it outgrows the pane. */
float ocg_about_max(void);
ocg_rectf ocg_about_topic(void);
ocg_rectf ocg_about_rename(void);
ocg_rectf ocg_about_archive(void);
ocg_rectf ocg_about_post_policy(void);   /* who may post: its button, for those who may change it */
ocg_rectf ocg_about_hooks(void);
ocg_rectf ocg_about_call_policy(void);   /* who may start calls: its button, for those who may change it */
ocg_rectf ocg_about_desc(void);
ocg_rectf ocg_about_visibility(void);
ocg_rectf ocg_about_props(void);     /* "Channel properties…": opens the dialog (chprops.h) */

/* The About tab's actions on `ac`, which Channel properties uses too: set the
 * topic, the description, rename, open its webhooks, change its visibility,
 * archive or unarchive it. Each asks what it must first (a form, a confirm). */
enum { OCG_ABOUT_ACT_TOPIC = 1, OCG_ABOUT_ACT_DESC, OCG_ABOUT_ACT_RENAME, OCG_ABOUT_ACT_HOOKS,
       OCG_ABOUT_ACT_VISIBILITY, OCG_ABOUT_ACT_ARCHIVE, OCG_ABOUT_ACT_POST_POLICY,
       OCG_ABOUT_ACT_CALL_POLICY, OCG_ABOUT_ACT_FEED_ADD };
void ocg_about_act(ocg_window *hwnd, const oca_channel *ac, int act);
/* The channel's feeds (REQ-403): "Add a feed", for those who may; and a
 * feed's "Remove" at (x, y) pressed -- 1 when one was. */
ocg_rectf ocg_about_feed_add(void);
int ocg_about_feed_remove_at(const oca_channel *ac, float x, float y);
/* The channel's email address (REQ-177), for its managers, admins and owners:
 * a press at (x, y) on Turn on, Copy, Make a new address, Turn off or who may
 * write -- 1 when it was one of them. */
int ocg_about_mail_at(ocg_window *hwnd, const oca_channel *ac, float x, float y);

/* The one line Copy puts on the clipboard. */
void ocg_about_text(const oca_model *m, char *out, size_t cap);
/* Once a tick: the fetch's answer, when it has come. */
void ocg_about_whatsnew_tick(void);
void ocg_about_draw_about_app(ocg_gfx *rt, ocg_rectf reg);
/* The About tab (REQ-034/035/036): what the channel *is*, and the three ways to
 * change it. Rename and archive are owner/admin (ARCH-93); the buttons are
 * hidden for a member rather than shown-and-refused, because an affordance you
 * are not allowed to use is worse than no affordance — but the daemon enforces
 * it regardless, so hiding is courtesy, not security. */
void ocg_about_draw_about(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);

#endif /* OCG_ABOUT_H */
