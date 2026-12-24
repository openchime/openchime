/* Harness: an in-workspace app's WebAssembly module, as a package carries it,
 * loaded and run by wasmkit (libs/wasmkit/src/wk/wasmkit.c).
 * The input is the module after its first eight bytes, which the harness
 * writes, so the fuzzer spends itself on the sections. None crashes; one
 * loaded holds no more memory than its cap, runs to an answer or to a limit
 * with no answer, and gives back every byte when it goes; one refused says why. */

#include <stdio.h>
#include <stdlib.h>
#include "wk/wasmkit.h"

#include <stdatomic.h>
#include <string.h>

#define H "wasm"
/* A broken contract: said, and aborted, so the fuzzer reports it as a crash. */
#define OC_FUZZ_BROKEN(h, what) do { fprintf(stderr, "%s: %s\n", h, what); abort(); } while (0)

enum { HEAP = 1u << 20, STACK = 16u << 10, CPU_MS = 20 };

int oc_fuzz_wasm(const uint8_t *data, size_t len);
int oc_fuzz_wasm(const uint8_t *data, size_t len) {
    static uint8_t mod[1u << 16];
    if (len > sizeof mod - 8) return 0;
    memcpy(mod, "\0asm\1\0\0\0", 8);
    memcpy(mod + 8, data, len);
    static atomic_size_t total;
    atomic_store(&total, 0);
    wk_cfg cfg = { HEAP, STACK, 2 * HEAP, &total, CPU_MS, 1, NULL, NULL };
    char err[300];
    err[0] = '\0';
    int rc = 0;
    wk_app *w = wk_new(mod, len + 8, &cfg, &rc, err, sizeof err);
    if (!w) {
        if (!err[0]) OC_FUZZ_BROKEN(H, "a module refused without a reason");
        if (atomic_load(&total) != 0) OC_FUZZ_BROKEN(H, "a refused module left memory counted");
        return 0;
    }
    if (wk_heap(w) > HEAP) OC_FUZZ_BROKEN(H, "a module loaded past its memory cap");
    char *answer = NULL;
    uint64_t used = 0;
    rc = wk_run(w, "{\"type\":\"event_callback\"}", CPU_MS, &answer, &used);
    if ((rc == WK_OK) != (answer != NULL)) OC_FUZZ_BROKEN(H, "an answer without a finished run, or none with one");
    if (rc != WK_OK && rc != WK_ERROR && rc != WK_DEADLINE && rc != WK_HEAP && rc != WK_STACK)
        OC_FUZZ_BROKEN(H, "a run ended in no way a run ends");
    free(answer);
    if (wk_heap(w) > HEAP) OC_FUZZ_BROKEN(H, "a module ran past its memory cap");
    wk_free(w);
    if (atomic_load(&total) != 0) OC_FUZZ_BROKEN(H, "a module's memory not all given back");
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_wasm(data, size); }
