/*
 * OpenChime client -- the harness's map of names to this machine's addresses
 * (TESTING.md §2.2c), harness and test builds only: `name=host:port`,
 * `name=driver:IP:port`, `name=host:IP:port` and `name=addrs:IP:port+IP:port`
 * entries, comma-separated (oca_resolve_harness, resolve.h, says what each
 * means). The resolver reads its SRV answers here, and every dial -- the
 * connection, the .well-known fetch, the browser tunnel -- its addresses.
 * Depends on nothing else in oca.
 */
#ifndef OCA_DIALMAP_H
#define OCA_DIALMAP_H

#include <stddef.h>

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#include "ocn/sock.h"   /* ocn_connect_ops */

/* The map, copied; NULL or "" names none. */
void oca_dialmap_set_harness(const char *map);
/* `domain`'s SRV answer: its host and port. 1 when it has one. */
int oca_dialmap_find_harness(const char *domain, char *host, size_t hostcap, int *port);
/* `domain`'s `name=host:IP:port` entry: its IP and port. 1 when it has one. */
int oca_dialmap_host_harness(const char *domain, char *ip, size_t cap, int *port);
/* Where a connection to `host` on `*port` goes: the IP of its
 * `name=driver:IP:port` entry, the port the SRV answer's; or of its
 * `name=host:IP:port` entry, port 443 moved to its port (1). As named: 0. */
int oca_dialmap_dial_harness(const char *host, int *port, char *ip, size_t cap);
/* A `name=addrs:IP:port+IP:port` entry: the name's addresses, each on its own
 * port, tried in that order by ocn_connect_any_ops through `ops`. 1 when
 * `host` has one, `ops` set; else 0. */
int oca_dialmap_addrs_harness(const char *host, ocn_connect_ops *ops);
#endif

#endif /* OCA_DIALMAP_H */
