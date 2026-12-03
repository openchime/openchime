/* Harness: the JSON reader the sign-in paths use (libs/octext/src/oct/json.c). The input
 * tokenized, then every token read as each type is read at sign-in, and
 * unescaped whole. A string read is a string that fits; skipping a token
 * moves forward. */

#include "fuzz.h"
#include "oct/json.h"

#include <string.h>

#define H "json"

int oc_fuzz_json(const uint8_t *data, size_t len) {
    static char out[512];
    long un = oct_json_unescape((const char *)data, len, out, sizeof out);
    if (un < -1 || un > (long)sizeof out) OC_FUZZ_BROKEN(H, "oct_json_unescape answered outside its range");
    oct_json d;
    if (oct_json_parse(&d, (const char *)data, len) != 0) return 0;
    for (int i = 0; i < d.n; i++) {
        if (oct_json_str(&d, i, out, sizeof out) == 0 && memchr(out, '\0', sizeof out) == NULL)
            OC_FUZZ_BROKEN(H, "a string read that is not terminated");
        uint64_t v;
        (void)oct_json_u64(&d, i, &v);
        (void)oct_json_true(&d, i);
        int nx = oct_json_skip(&d, i);
        if (nx <= i || nx > d.n) OC_FUZZ_BROKEN(H, "oct_json_skip did not move forward within the document");
        (void)oct_json_get(&d, i, "sub");
        (void)oct_json_get_str(&d, i, "email", out, sizeof out);
    }
    oct_json_free(&d);
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_json(data, size); }
