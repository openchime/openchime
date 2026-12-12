/* Harness: a received email (libs/openchimed/src/ocd/mime.c) and HTML as text
 * (libs/octext/src/oct/html.c). Whatever arrives, what is read is bounded, its
 * strings end, and no file has an empty name or a path in it. */

#include "fuzz.h"
#include "ocd/mime.h"
#include "oct/html.h"

#include <stdlib.h>
#include <string.h>

#define H "mime"

int oc_fuzz_mime(const uint8_t *data, size_t len) {
    ocd_mail m;
    if (ocd_mime_parse((const char *)data, len, 20, &m) == 0) {
        if (m.n_files > 20) OC_FUZZ_BROKEN(H, "more files than asked for");
        for (int i = 0; i < m.n_files; i++)
            if (!m.files[i].name[0] || strchr(m.files[i].name, '/') || m.files[i].len > len) OC_FUZZ_BROKEN(H, "a file's name or length");
        size_t was = strlen(m.text);
        ocd_mail_unquote(m.text);
        if (strlen(m.text) > was) OC_FUZZ_BROKEN(H, "a reply longer without its quotes");
    }
    ocd_mail_free(&m);
    char *v = ocd_mime_header((const char *)data, len, "To", 0), a[255];
    for (int i = 0; v && i < 50 && ocd_mime_address(v, i, a, sizeof a); i++) {}
    free(v);
    free(oct_html_text((const char *)data, len));
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_mime(data, size); }
