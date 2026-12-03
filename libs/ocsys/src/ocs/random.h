/* Random bytes from the operating system's generator. */
#ifndef OCS_RANDOM_H
#define OCS_RANDOM_H

#include <stddef.h>
#include <stdint.h>

/* Fills `out` with `n` random bytes. 0, or -1 when the system's generator
 * could not be read, with `out` then not to be used. */
int ocs_random_bytes(uint8_t *out, size_t n);

#endif /* OCS_RANDOM_H */
