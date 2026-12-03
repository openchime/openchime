/* The network thread's connection in a browser (net.h, net.priv.h; CLIENT.md
 * §4): the page's own. The web client is served by the daemon whose pages
 * these are (WEB.md), so a page's URL is at the page's own origin, which the
 * browser judged; and the socket is a WebSocket the page opened over HTTPS. */
#include "oca/net.priv.h"

#include <stdio.h>
#include <string.h>

int oca_net_own_page_url(oca_loopback *lb, const char *path, char *out, size_t cap) {
    char base[300];
    if (!lb || oca_loopback_tunnel_base(lb, base, sizeof base) != 0) return -1;
    int wb = snprintf(out, cap, "%s%s", base, path);
    return wb < 0 || (size_t)wb >= cap ? -1 : 0;
}

int oca_net_tls_open(ocn_tls_client *cli, ocn_tls_conn *tls, int fd) {
    memset(cli, 0, sizeof *cli);
    return ocn_tls_conn_init_plain(tls, fd) != 0 ? -1 : 0;
}

int oca_net_judges_peer(void) { return 0; }
