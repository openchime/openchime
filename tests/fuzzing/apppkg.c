/* Harness: an app's package as uploaded (ocd_apppkg_read_mem): the tar.gz,
 * its listing, its manifest and icon, its signature. None crashes; one read is
 * within its limits and has its manifest among its files; one refused says
 * why. Nothing it reads is ever trusted: no key is. */

#include "fuzz.h"
#include "ocd/apppkg.h"

#include <string.h>

#define H "apppkg"

int oc_fuzz_apppkg(const uint8_t *data, size_t len) {
    static ocd_apppkg p;
    char err[256];
    err[0] = '\0';
    memset(&p, 0, sizeof p);
    if (ocd_apppkg_read_mem(data, len, &p, err, sizeof err) == 0) {
        if (p.n_files < 1 || p.n_files > OCD_APPPKG_MAX_FILES || p.bytes > OCD_APPPKG_MAX_BYTES)
            OC_FUZZ_BROKEN(H, "a package read past its limits");
        if (!ocd_apppkg_find(&p, OCD_APPPKG_MANIFEST)) OC_FUZZ_BROKEN(H, "a package read without its manifest");
        if (ocd_apppkg_trusted(&p) != OCD_APPPKG_UNTRUSTED) OC_FUZZ_BROKEN(H, "a package trusted with no key");
        ocd_apppkg_free(&p);
    } else if (!err[0]) {
        OC_FUZZ_BROKEN(H, "a package refused without a reason");
    }
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_apppkg(data, size); }
