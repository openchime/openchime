/* What the network thread's sources share: where a platform's connection
 * differs (net.<platform>.c). A browser's is the page's own -- made, secured
 * and judged by the browser -- and every other platform's is this client's. */
#ifndef OCA_NET_PRIV_H
#define OCA_NET_PRIV_H

#include <stddef.h>

#include "oca/signin.h"     /* oca_loopback */
#include "ocn/tls.h"

/* The URL of one of the daemon's pages at the client's own origin: 0 with it
 * in `out`, -1 when it cannot be made. 1 where the client has no origin of its
 * own (every platform but the web), and the caller makes the URL from the
 * connection it has. */
int oca_net_own_page_url(oca_loopback *lb, const char *path, char *out, size_t cap);

/* A connection's TLS over `fd`, the handshake not yet made: 0, or -1. In a
 * browser the socket is a WebSocket the page opened over HTTPS, so the wire is
 * secured by the browser and carries the protocol in the clear inside it. */
int oca_net_tls_open(ocn_tls_client *cli, ocn_tls_conn *tls, int fd);

/* Whether this client judges the daemon's certificate itself after the
 * handshake. In a browser there is no certificate here to pin: the browser
 * judged it. */
int oca_net_judges_peer(void);

#endif /* OCA_NET_PRIV_H */
