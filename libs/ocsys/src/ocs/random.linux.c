/* The system's generator, read as a file (random.h). */
#include "ocs/random.h"

#include <stdio.h>

int ocs_random_bytes(uint8_t *out, size_t n) {
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return -1;
    size_t got = fread(out, 1, n, f);
    fclose(f);
    return got == n ? 0 : -1;
}
