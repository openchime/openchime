/* What the resolver's sources share: the platform's own SRV query
 * (resolve.<platform>.c), which resolve.c asks when no test answers for it. */
#ifndef OCA_RESOLVE_PRIV_H
#define OCA_RESOLVE_PRIV_H

#include <stddef.h>

/* Asks the system's resolver for the SRV records of `qname` and gives the
 * lowest-priority (most-preferred) target: 0 with `host` and `*port`, -1 when
 * there is none or the platform has no resolver to ask. */
int oca_resolve_srv_query(const char *qname, char *host, size_t hostcap, int *port);

#endif /* OCA_RESOLVE_PRIV_H */
