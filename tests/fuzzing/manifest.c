/* Harness: an app's manifest, read as it is brought in by an upload,
 * --check-app or --sign-app (ocw_manifest_check), and as one stored already
 * (ocw_manifest_parse). By either, one accepted is whole: every event it names
 * is known, and a refusal says why. And what is brought in can be read once it
 * is stored. */

#include "fuzz.h"
#include "ocw/manifest.h"

#include <string.h>

#define H "manifest"

typedef int reader(const char *js, size_t len, ocw_manifest *m, char *err, size_t errcap);

/* Whether `read` accepts `data`, held to the rules for either answer. */
static int accepts(reader *read, const uint8_t *data, size_t len) {
    static ocw_manifest m;
    char err[256];
    err[0] = '\0';
    memset(&m, 0, sizeof m);
    int ok = read((const char *)data, len, &m, err, sizeof err) == 0;
    if (ok) {
        if (!m.id || !m.id[0] || !m.name || !m.name[0]) OC_FUZZ_BROKEN(H, "a manifest accepted without its id or name");
        for (int i = 0; i < m.n_events; i++)
            if (!ocw_app_event_known(m.events[i])) OC_FUZZ_BROKEN(H, "a manifest accepted with an unknown event");
    } else if (!err[0]) {
        OC_FUZZ_BROKEN(H, "a manifest refused without a reason");
    }
    ocw_manifest_free(&m);
    return ok;
}

int oc_fuzz_manifest(const uint8_t *data, size_t len) {
    int brought_in = accepts(ocw_manifest_check, data, len), stored = accepts(ocw_manifest_parse, data, len);
    if (brought_in && !stored) OC_FUZZ_BROKEN(H, "a manifest brought in that cannot be read once stored");
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_manifest(data, size); }
