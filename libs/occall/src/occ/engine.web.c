/* The call's UDP socket in a browser (engine.h, engine.priv.h): none. A
 * browser has no UDP: the call rides the connection from the start (WEB.md),
 * and no socket is opened that could only pretend. */
#include "occ/engine.h"
#include "occ/engine.priv.h"

int occ_engine_relay_socket(const char *host, uint16_t port, struct sockaddr_storage *relay, int *relay_len) {
    (void)host; (void)port; (void)relay; (void)relay_len;
    return -1;
}
