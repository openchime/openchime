/* The network thread's connection where it is this client's own (net.h,
 * net.priv.h): TLS over the socket it dialed, the daemon's certificate verified
 * as any HTTPS server's is and judged after the handshake. */
#include "oca/net.priv.h"

int oca_net_own_page_url(oca_loopback *lb, const char *path, char *out, size_t cap) {
    (void)lb; (void)path; (void)out; (void)cap;
    return 1;
}

int oca_net_tls_open(ocn_tls_client *cli, ocn_tls_conn *tls, int fd) {
    if (ocn_tls_client_init_verify(cli, NULL) != 0 || ocn_tls_conn_init(tls, &cli->conf, fd) != 0) return -1;
    ocn_tls_conn_defer_verify(tls);
    return 0;
}

int oca_net_judges_peer(void) { return 1; }
