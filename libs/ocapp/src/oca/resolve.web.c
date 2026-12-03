/* The system's SRV query in a browser (resolve.h, resolve.priv.h): none. A
 * browser has no resolver to ask for SRV: the workspace is reached at the
 * address the page was given (CLIENT.md §4). */
#include "oca/resolve.h"
#include "oca/resolve.priv.h"

int oca_srv_parse(const unsigned char *answer, int len, char *host, size_t hostcap, int *port) {
    (void)answer; (void)len; (void)host; (void)hostcap; (void)port;
    return -1;
}

int oca_resolve_srv_query(const char *qname, char *host, size_t hostcap, int *port) {
    (void)qname; (void)host; (void)hostcap; (void)port;
    return -1;
}
