/* Harness: a mail server's answers (libs/openchimed/src/ocd/imap.c). Read one
 * after another off the input: each lies inside it, and moves on. */

#include "fuzz.h"
#include "ocd/imap.h"

#define H "imap"

int oc_fuzz_imap(const uint8_t *data, size_t len) {
    const char *b = (const char *)data;
    for (size_t at = 0; at < len; ) {
        ocd_imap_resp r;
        long n = ocd_imap_parse(b + at, len - at, &r);
        if (n <= 0) break;
        if ((size_t)n > len - at || r.line < b || r.line + r.line_len > b + len) OC_FUZZ_BROKEN(H, "an answer outside the input");
        if (r.lit && (r.lit < b || r.lit + r.lit_len > b + at + (size_t)n)) OC_FUZZ_BROKEN(H, "a literal outside its answer");
        at += (size_t)n;
    }
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_imap(data, size); }
