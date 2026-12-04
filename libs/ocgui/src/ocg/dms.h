/* Direct messages: the DM list, starting a DM or a group DM, and picking
 * people for one. */
#ifndef OCG_DMS_H
#define OCG_DMS_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"

/* The "start a conversation" picker: every person, which is what the compose
 * button is FOR. Not the resting state of the DMs view — the reference lists
 * conversations, and a roster masquerading as an inbox was my mistake. */
typedef struct { ocg_rectf r; ocg_rectf chk; uint64_t uid; } ocg_pickrows;

uint64_t ocg_dms_dm_hover(void);
void     ocg_dms_dm_hover_set(uint64_t cid);
/* A DM we asked the server to open; selected as soon as it appears. Without
 * this, picking someone created the conversation and left you looking at the
 * list, with the new row somewhere in the sidebar. */
uint64_t ocg_dms_dm_pending(void);
void     ocg_dms_dm_pending_set(uint64_t uid);
const ocg_pickrows *ocg_dms_pickrows(void);     /* ocg_dms_n_pickrows() of them */
int ocg_dms_n_pickrows(void);
/* who is being gathered for a group message. The picker used to be a
 * single-line form asking for "two to eight usernames, comma separated" — which
 * is a command line in a dialog, and required knowing and spelling names the app
 * was already showing on screen. Selecting people from the list of people is the
 * affordance ARCH-82 asks for.
 *
 * Clicking a ROW still opens a 1:1 immediately: that is the common case and it
 * stays one click. Only the tick on the right gathers, so nothing about the
 * existing gesture changes. */
uint64_t *ocg_dms_pick_chosen(void);            /* OCW_MAX_GROUP_DM of them, ocg_dms_n_chosen() set */
int      ocg_dms_n_chosen(void);
ocg_rectf ocg_dms_pick_go(void);

/* The DM channel with `uid`, or NULL. */
/* Open a DM AND go to it. The channel does not exist yet at click time — the
 * daemon creates it — so the destination is armed and the tick selects it when
 * CHANNEL_INFO lands (the same shape the permalink jump uses).
 *
 * This machinery already existed and exactly ONE of the four "message this person"
 * paths used it: the compose picker. The other three — the profile pane's Message
 * button, the member menu, and the New-direct-message dialog — called open_dm and
 * left you looking at whatever channel you were already in, with a new row
 * somewhere in the sidebar. A button labelled "Message" that does not take you to
 * the message is not a button that half works; it is one that does not work. */
void ocg_dms_open_dm_go(uint64_t uid);
const oca_channel *ocg_dms_dm_with(const oca_model *m, uint64_t uid);
/* The group conversation for exactly this set of people, or NULL.
 *
 * A group has no `peer_id`, so `ocg_dms_dm_with` cannot find one — it answers for the
 * 1:1 case only. Matching on the SET is also the right test rather than a
 * convenience: the daemon keys a DM on its participants (`dm_key`, REQ-056), so
 * "the group with these people" is the identity, and asking that question the
 * same way the server answers it means a reopen cannot land on a different
 * conversation than the one that was created. */
const oca_channel *ocg_dms_group_dm_with(const oca_model *m, const uint64_t *ids, int n);
void ocg_dms_pick_toggle(uint64_t uid);
void ocg_dms_pick_clear(void);
void ocg_dms_draw_dm_compose(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* The emoji picker's search box: Esc closes the picker, exactly as the
 * shortcuts sheet says it does. */
int ocg_dms_pick_key(ocg_field *f, int key, int ctrl, int shift);
void ocg_dms_pick_changed(ocg_field *f);

#endif /* OCG_DMS_H */
