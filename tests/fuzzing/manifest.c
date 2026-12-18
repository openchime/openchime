/* Harness: an app's manifest (ocw_manifest_parse), as an upload or
 * --check-app reads it. One accepted is whole: every event it names is known,
 * and a refusal says why. */

#include "fuzz.h"
#include "ocw/manifest.h"

#include <string.h>

#define H "manifest"

int oc_fuzz_manifest(const uint8_t *data, size_t len) {
    static ocw_manifest m;
    char err[256];
    err[0] = '\0';
    memset(&m, 0, sizeof m);
    if (ocw_manifest_parse((const char *)data, len, &m, err, sizeof err) == 0) {
        if (!m.id || !m.id[0] || !m.name || !m.name[0]) OC_FUZZ_BROKEN(H, "a manifest accepted without its id or name");
        for (int i = 0; i < m.n_events; i++)
            if (!ocw_app_event_known(m.events[i])) OC_FUZZ_BROKEN(H, "a manifest accepted with an unknown event");
    } else if (!err[0]) {
        OC_FUZZ_BROKEN(H, "a manifest refused without a reason");
    }
    ocw_manifest_free(&m);
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_manifest(data, size); }
