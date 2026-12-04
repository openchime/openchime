/* The system's SRV query on Windows (resolve.h, resolve.priv.h): DnsQuery,
 * which returns the SRV records already parsed. */
#include "ocn/sock.h"      /* first: winsock2 before windows.h */
#include "oca/resolve.h"
#include "oca/resolve.priv.h"

#include <windns.h>
#include <stdio.h>

/* There is no raw answer to read here: DnsQuery gives the records parsed. */
int oca_srv_parse(const unsigned char *answer, int len, char *host, size_t hostcap, int *port) {
    (void)answer; (void)len; (void)host; (void)hostcap; (void)port;
    return -1;
}

int oca_resolve_srv_query(const char *qname, char *host, size_t hostcap, int *port) {
    /* Explicit ANSI types (PDNS_RECORDA), not the generic DNS_RECORD: under a
     * UNICODE build (the GUI links -municode) the generic maps to the wide
     * variant, but DnsQuery_A fills ANSI records — the fields must be read as
     * ANSI regardless of the UNICODE macro. */
    PDNS_RECORDA recs = NULL;
    if (DnsQuery_A(qname, DNS_TYPE_SRV, DNS_QUERY_STANDARD, NULL,
                   (PDNS_RECORD *)&recs, NULL) != 0)
        return -1;
    int found = 0; unsigned best_prio = 0;
    for (PDNS_RECORDA r = recs; r; r = r->pNext) {
        if (r->wType != DNS_TYPE_SRV) continue;
        const char *tgt = r->Data.SRV.pNameTarget;
        if (!tgt || tgt[0] == '\0' || (tgt[0] == '.' && tgt[1] == '\0')) continue;
        if (!found || r->Data.SRV.wPriority < best_prio) {
            best_prio = r->Data.SRV.wPriority; found = 1;
            snprintf(host, hostcap, "%s", tgt);
            *port = r->Data.SRV.wPort;
        }
    }
    if (recs) DnsFree(recs, DnsFreeRecordList);
    return found ? 0 : -1;
}
