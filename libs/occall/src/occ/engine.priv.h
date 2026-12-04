/* What the call engine's sources share: the UDP socket to the relay, which a
 * platform has or has not (engine.<platform>.c). */
#ifndef OCC_ENGINE_PRIV_H
#define OCC_ENGINE_PRIV_H

#include "ocn/sock.h"
#include <stdint.h>

/* A UDP socket for the relay at `host`:`port`, non-blocking, with room for a
 * shared screen's keyframe, and the relay's address in `relay`. -1 when the
 * host has no address or the platform no UDP: the call then rides the
 * connection, when the client offers that. */
int occ_engine_relay_socket(const char *host, uint16_t port, struct sockaddr_storage *relay, int *relay_len);

#endif /* OCC_ENGINE_PRIV_H */
