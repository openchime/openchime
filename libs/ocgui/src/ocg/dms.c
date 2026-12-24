/* Direct messages: the DM list and starting a DM or a group DM. */

#include "ocg/dms.h"
#include "ocg/bars.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/ui.h"

static uint64_t g_dm_hover;

static uint64_t g_dm_pending;

void ocg_dms_open_dm_go(uint64_t uid) {
    if (!ocg_ui_client() || !uid || oca_model_is_workspace_sender(ocg_ui_model(), uid)) return;
    ocg_ui_view_set(OCG_VIEW_HOME);
    g_dm_pending = uid;
    oca_client_open_dm(ocg_ui_client(), uid, 0);
}

const oca_channel *ocg_dms_dm_with(const oca_model *m, uint64_t uid) {
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].kind == OCW_CHANNEL_KIND_DM && m->channels[i].peer_id == uid)
            return &m->channels[i];
    return NULL;
}

const oca_channel *ocg_dms_group_dm_with(const oca_model *m, const uint64_t *ids, int n) {
    if (n <= 0) return NULL;
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind != OCW_CHANNEL_KIND_DM) continue;
        if (c->n_peers != (uint16_t)(n + 1)) continue;   /* +1: you are in it too */
        int all = 1;
        for (int k = 0; k < n && all; k++) {
            int found = 0;
            for (uint16_t p = 0; p < c->n_peers; p++)
                if (c->peers[p] == ids[k]) { found = 1; break; }
            all = found;
        }
        if (all) return c;
    }
    return NULL;
}

int ocg_dms_pick_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)f; (void)ctrl; (void)shift;
    if (key == OCG_KEY_ESCAPE) { ocg_ui_picker_close(ocg_bars_main()); return 1; }
    return 0;
}

void ocg_dms_pick_changed(ocg_field *f) { (void)f; ocg_emoji_pick_scroll_set(0); }

/* This component's state, as the other components reach it. */
uint64_t ocg_dms_dm_hover(void) { return g_dm_hover; }
void     ocg_dms_dm_hover_set(uint64_t cid) { g_dm_hover = cid; }
uint64_t ocg_dms_dm_pending(void) { return g_dm_pending; }
void     ocg_dms_dm_pending_set(uint64_t uid) { g_dm_pending = uid; }
