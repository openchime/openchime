/* The system's generator on Windows: bcrypt's (random.h). */
#include "ocs/random.h"

#include <windows.h>
#include <bcrypt.h>

int (ocs_random_bytes)(uint8_t *out, size_t n) {   /* in brackets: the harness names it in a macro */
    return BCryptGenRandom(NULL, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 0 : -1;
}
