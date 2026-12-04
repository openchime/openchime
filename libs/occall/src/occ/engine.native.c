/* The call's UDP socket where there is UDP (engine.h, engine.priv.h): IPv4
 * first, and IPv6 when that is what the host is. */
#include "ocn/sock.h"       /* first: winsock2 before anything pulls windows.h */
#include "occ/engine.h"
#include "occ/engine.priv.h"

int occ_engine_relay_socket(const char *host, uint16_t port, struct sockaddr_storage *relay, int *relay_len) {
    if (occ_call_relay_addr(host, port, relay, relay_len) != 0) return -1;
    int s = (int)socket(relay->ss_family, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    ocn_sock_setnonblock(s);
    /* Room for a shared screen's keyframe, which comes as one burst. */
    int bufsz = 4 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&bufsz, sizeof bufsz);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&bufsz, sizeof bufsz);
    return s;
}
