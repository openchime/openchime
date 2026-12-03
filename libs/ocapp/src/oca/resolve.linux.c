/* The system's SRV query on Linux (resolve.h, resolve.priv.h): res_query, and
 * the raw answer read here. */
#include "oca/resolve.h"
#include "oca/resolve.priv.h"

#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <netdb.h>
#include <netinet/in.h>
#include <resolv.h>
#include <stdio.h>
#include <sys/socket.h>

int oca_srv_parse(const unsigned char *answer, int len, char *host, size_t hostcap, int *port) {
    if (!answer || len <= 0 || !host || hostcap == 0 || !port) return -1;
    ns_msg msg;
    if (ns_initparse(answer, len, &msg) < 0) return -1;
    int n = ns_msg_count(msg, ns_s_an);
    int found = 0, best_prio = 0;
    for (int i = 0; i < n; i++) {
        ns_rr rr;
        if (ns_parserr(&msg, ns_s_an, i, &rr) < 0) continue;
        if (ns_rr_type(rr) != ns_t_srv) continue;
        const unsigned char *rd = ns_rr_rdata(rr);
        if (ns_rr_rdlen(rr) < 7) continue;
        int prio = ns_get16(rd);
        int p    = ns_get16(rd + 4);
        char target[256];
        if (dn_expand(ns_msg_base(msg), ns_msg_end(msg), rd + 6, target, sizeof target) < 0)
            continue;
        if (target[0] == '\0') continue;         /* "." target = service explicitly absent */
        if (!found || prio < best_prio) {
            best_prio = prio; found = 1;
            snprintf(host, hostcap, "%s", target);
            *port = p;
        }
    }
    return found ? 0 : -1;
}

int oca_resolve_srv_query(const char *qname, char *host, size_t hostcap, int *port) {
    unsigned char ans[NS_PACKETSZ];
    int len = res_query(qname, ns_c_in, ns_t_srv, ans, sizeof ans);
    if (len <= 0) return -1;
    return oca_srv_parse(ans, len, host, hostcap, port);
}
