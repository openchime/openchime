/* Random bytes from the operating system's generator. */
#ifndef OCS_RANDOM_H
#define OCS_RANDOM_H

#include <stddef.h>
#include <stdint.h>

/* Fills `out` with `n` random bytes. 0, or -1 when the system's generator
 * could not be read, with `out` then not to be used. */
int ocs_random_bytes(uint8_t *out, size_t n);

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness and test builds only (docs/details/TESTING.md §2.2c): bytes that
 * are the same on every run, so what is drawn from them is too. With a seed set,
 * the `k`th bytes asked for by a caller are a function of the seed, the caller's
 * name and `k` alone, whatever other callers ask meanwhile. NULL or "" sets none,
 * and the system's generator answers. Never a secret's source. */
void ocs_random_seed_harness(const char *seed);
/* 1 with `out` filled when a seed is set; 0, nothing done, when none is. */
int  ocs_random_seeded_harness(const char *who, uint8_t *out, size_t n);
int  ocs_random_bytes_harness(const char *who, uint8_t *out, size_t n);
#define ocs_random_bytes(out, n) ocs_random_bytes_harness(__func__, (out), (n))
#endif

#endif /* OCS_RANDOM_H */
