/* Tenant role policy — see roles.h. Pure functions over OCW_ROLE_* (protocol.h). */

#include "ocd/roles.h"
#include "ocw/protocol.h"

int ocd_role_can_set_role(uint8_t actor, uint8_t cur, uint8_t next) {
    if (next != OCW_ROLE_MEMBER && next != OCW_ROLE_ADMIN && next != OCW_ROLE_OWNER)
        return 0;                              /* not a valid role */
    if (actor == OCW_ROLE_OWNER)
        return 1;                              /* owner may set any role */
    if (actor == OCW_ROLE_ADMIN) {
        if (next == OCW_ROLE_OWNER) return 0;   /* only an owner grants owner */
        if (cur == OCW_ROLE_OWNER || cur == OCW_ROLE_ADMIN) return 0; /* not over peers/owners */
        return 1;                              /* may promote/keep a member */
    }
    return 0;                                  /* members cannot change roles */
}

int ocd_role_can_moderate(uint8_t actor) {
    return actor == OCW_ROLE_OWNER || actor == OCW_ROLE_ADMIN;
}

int ocd_role_can_manage_members(uint8_t actor) {
    return actor == OCW_ROLE_OWNER || actor == OCW_ROLE_ADMIN;
}
