/* Onboarding (CLIENT.md, "Getting started"): which of a new workspace's
 * setup steps are done, from what the client already holds. */
#ifndef OCA_ONBOARDING_H
#define OCA_ONBOARDING_H

#include "oca/model.h"

/* The steps, in the order a checklist lists them, a bit each (1 << step). */
enum { OCA_SETUP_CHANNEL = 0, OCA_SETUP_INVITE, OCA_SETUP_POST, OCA_SETUP_AVATAR, OCA_SETUP_NOTIFY, OCA_SETUP_STEPS };

/* The steps done: a channel this person made (not a DM, not a call's chat),
 * someone else here (a person, not an agent, not deactivated), a message of
 * theirs held, their own profile picture, and `notify_on`, notifications on
 * on this device -- with those `kept` already, which stay done. */
unsigned oca_setup_steps(const oca_model *m, int notify_on, unsigned kept);

#endif /* OCA_ONBOARDING_H */
