/* The harness and test builds' repeatable bytes (random.h). In what ships there
 * is nothing here. */
#include "ocs/random.h"

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#include "ocs/thread.h"

#include <stdio.h>
#include <string.h>

enum { CALLERS_MAX = 256 };

static ocs_once  g_once = OCS_ONCE_INIT;
static ocs_mutex g_mu;
static char      g_seed[64];
static struct { uint64_t who; uint64_t asked; } g_callers[CALLERS_MAX];
static int       g_n_callers;

static void mu_make(void) { ocs_mutex_init(&g_mu); }

static uint64_t fold(uint64_t h, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) h = (h ^ *p) * 1099511628211ull;
    return (h ^ 0xffu) * 1099511628211ull;
}

/* splitmix64: one step of the state, and its output. */
static uint64_t mix(uint64_t *st) {
    uint64_t z = (*st += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

void ocs_random_seed_harness(const char *seed) {
    ocs_once_run(&g_once, mu_make);
    ocs_mutex_lock(&g_mu);
    snprintf(g_seed, sizeof g_seed, "%s", seed ? seed : "");
    memset(g_callers, 0, sizeof g_callers);
    g_n_callers = 0;
    ocs_mutex_unlock(&g_mu);
}

int ocs_random_seeded_harness(const char *who, uint8_t *out, size_t n) {
    ocs_once_run(&g_once, mu_make);
    ocs_mutex_lock(&g_mu);
    int on = g_seed[0] != 0;
    if (on) {
        uint64_t w = fold(1469598103934665603ull, who);
        int i = 0;
        while (i < g_n_callers && g_callers[i].who != w) i++;
        if (i == CALLERS_MAX) i = CALLERS_MAX - 1;   /* the last share a count */
        else if (i == g_n_callers) { g_callers[i].who = w; g_n_callers++; }
        uint64_t st = fold(w, g_seed), k = ++g_callers[i].asked;
        st ^= mix(&k);
        for (size_t at = 0; at < n; at += 8) {
            uint64_t v = mix(&st);
            memcpy(out + at, &v, n - at < 8 ? n - at : 8);
        }
    }
    ocs_mutex_unlock(&g_mu);
    return on;
}

int ocs_random_bytes_harness(const char *who, uint8_t *out, size_t n) {
    return ocs_random_seeded_harness(who, out, n) ? 0 : (ocs_random_bytes)(out, n);
}
#else
typedef int ocs_random_not_empty;   /* a file with nothing in it is no C file */
#endif
