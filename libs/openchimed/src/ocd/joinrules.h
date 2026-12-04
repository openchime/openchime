/*
 * Who may join through an OIDC source (AUTH.md §8.4): OPENCHIME_JOIN, a
 * comma-separated list of rules, default deny, consulted only for an identity
 * the workspace has not seen.
 *
 *   owner:<email>                  that verified address, created as owner
 *   subject:<issuer>|<subject>     that exact identity, created as owner -- no
 *                                  address needed, for an owner whose provider
 *                                  does not verify one
 *   tenant:google:<hosted domain>  anyone the provider places in that
 *   tenant:microsoft:<tenant id>   organization, as member
 *   domain:<domain>                a verified address at that domain, as member
 *
 * Pure: no database, no clock, no allocation after parse. The caller decides
 * what a verdict does.
 */

#ifndef OCD_JOINRULES_H
#define OCD_JOINRULES_H

#include <stddef.h>

typedef enum {
    OCD_JOIN_DENY   = 0,
    OCD_JOIN_MEMBER = 1,
    OCD_JOIN_OWNER  = 2
} ocd_join_verdict;

typedef struct ocd_join_rules ocd_join_rules;

/* Parse `spec` (NULL or "" is the empty list: deny everyone). Returns NULL and
 * writes a reason to `err` on a rule it does not understand — a typo in who may
 * join must stop the boot, not quietly admit nobody or somebody else. */
ocd_join_rules *ocd_join_rules_parse(const char *spec, char *err, size_t errcap);
void ocd_join_rules_free(ocd_join_rules *r);

/* The best verdict any rule gives this identity. `sub` is the relay's
 * `<upstream issuer>|<subject>`, matched exactly. `email` counts only when
 * `email_verified` is set: an unverified address is whatever its holder typed.
 * Any string may be NULL or "". */
ocd_join_verdict ocd_join_rules_eval(const ocd_join_rules *r, const char *sub, const char *idp,
                                   const char *tenant, const char *email,
                                   int email_verified);

#endif /* OCD_JOINRULES_H */
