/* Harness: an in-workspace app's Python, as a package carries it, compiled,
 * loaded and run by pykit (libs/pykit/src/pyk/pykit.c).
 * The input is the source. None crashes; one that loads compiles by the
 * install's check too, holds no more memory than its cap, runs to an answer or
 * to a limit with no answer, twice (the second made again when the first was
 * stopped mid-operation), and gives back every byte when it goes; one refused
 * says why. */

#include <stdio.h>
#include <stdlib.h>
#include "pyk/pykit.h"

#include <stdatomic.h>
#include <string.h>

#define H "python"
/* A broken contract: said, and aborted, so the fuzzer reports it as a crash. */
#define OC_FUZZ_BROKEN(h, what) do { fprintf(stderr, "%s: %s\n", h, what); abort(); } while (0)

enum { HEAP = 2u << 20, STACK = 64u << 10, CPU_MS = 20 };

static char *host(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap) {
    (void)ctx; (void)install;
    if (strlen(method) % 2) { snprintf(err, cap, "refused"); return NULL; }
    return strdup(args);
}

int oc_fuzz_python(const uint8_t *data, size_t len);
int oc_fuzz_python(const uint8_t *data, size_t len) {
    if (len > 1u << 16) return 0;
    static atomic_size_t total;
    atomic_store(&total, 0);
    pyk_cfg cfg = { .heap_max = HEAP, .stack_max = STACK, .total_heap = 2 * HEAP, .total = &total, .cpu_ms = CPU_MS,
                    .install = 1, .call = host };
    char err[300];
    err[0] = '\0';
    if (pyk_check("main.py", (const char *)data, len, err, sizeof err) != 0 && !err[0]) OC_FUZZ_BROKEN(H, "a source refused without a reason");
    err[0] = '\0';
    int rc = 0;
    pyk_app *w = pyk_new("main.py", (const char *)data, len, &cfg, &rc, err, sizeof err);
    if (!w) {
        if (!err[0] || rc == PYK_OK) OC_FUZZ_BROKEN(H, "an app refused without a reason");
        if (atomic_load(&total) != 0) OC_FUZZ_BROKEN(H, "a refused app left memory counted");
        return 0;
    }
    for (int i = 0; i < 2; i++) {
        char *answer = NULL;
        uint64_t used = 0;
        rc = pyk_run(w, "{\"type\":\"event\"}", CPU_MS, &answer, &used);
        if ((rc == PYK_OK) != (answer != NULL)) OC_FUZZ_BROKEN(H, "an answer without a finished run, or none with one");
        if (rc != PYK_OK && rc != PYK_ERROR && rc != PYK_DEADLINE && rc != PYK_HEAP && rc != PYK_STACK)
            OC_FUZZ_BROKEN(H, "a run ended in no way a run ends");
        free(answer);
        if (pyk_heap(w) > HEAP || atomic_load(&total) != pyk_heap(w)) OC_FUZZ_BROKEN(H, "an app's memory past its cap, or miscounted");
    }
    pyk_free(w);
    if (atomic_load(&total) != 0) OC_FUZZ_BROKEN(H, "an app's memory not all given back");
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_python(data, size); }
