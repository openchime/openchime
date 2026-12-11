/* Onboarding (onboarding.h). */

#include "oca/onboarding.h"

unsigned oca_setup_steps(const oca_model *m, int notify_on, unsigned kept) {
    unsigned s = kept;
    if (!m) return s;
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind == OCW_CHANNEL_KIND && !c->call_id && c->creator_id && c->creator_id == m->user_id) s |= 1u << OCA_SETUP_CHANNEL;
        for (size_t k = 0; k < c->n_msgs && !(s & (1u << OCA_SETUP_POST)); k++)
            if (c->msgs[k].author_id == m->user_id) s |= 1u << OCA_SETUP_POST;
    }
    for (size_t i = 0; i < m->n_users; i++) {
        const oca_member *u = &m->users[i];
        if (u->user_id != m->user_id && !u->agent && !u->disabled) s |= 1u << OCA_SETUP_INVITE;
        if (u->user_id == m->user_id && u->avatar_id) s |= 1u << OCA_SETUP_AVATAR;
    }
    if (notify_on) s |= 1u << OCA_SETUP_NOTIFY;
    return s;
}

