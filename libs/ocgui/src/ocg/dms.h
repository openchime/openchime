/* Direct messages: the DM list and starting a DM or a group DM. */
#ifndef OCG_DMS_H
#define OCG_DMS_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"

uint64_t ocg_dms_dm_hover(void);
void     ocg_dms_dm_hover_set(uint64_t cid);
/* A DM we asked the server to open; selected as soon as it appears. Without
 * this, picking someone created the conversation and left you looking at the
 * list, with the new row somewhere in the sidebar. */
uint64_t ocg_dms_dm_pending(void);
void     ocg_dms_dm_pending_set(uint64_t uid);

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
/* The emoji picker's search box: Esc closes the picker, exactly as the
 * shortcuts sheet says it does. */
int ocg_dms_pick_key(ocg_field *f, int key, int ctrl, int shift);
void ocg_dms_pick_changed(ocg_field *f);

#endif /* OCG_DMS_H */
