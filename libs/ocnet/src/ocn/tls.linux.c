/* The operating system's trusted roots on Linux (tls.h, tls.priv.h): the
 * distribution's bundle (Debian/Ubuntu, then Fedora/RHEL), where an
 * organisation installs its internal CA; ocn_tls_set_os_roots overrides, for
 * tests. */
#include "ocn/tls.h"
#include "ocn/tls.priv.h"

#include <stdio.h>

static const char *g_os_roots;

void ocn_tls_set_os_roots(const char *path) { g_os_roots = path && *path ? path : NULL; }

int ocn_tls_add_os_roots(mbedtls_x509_crt *chain) {
    const char *env = g_os_roots;
    const char *files[] = { env ? env : "/etc/ssl/certs/ca-certificates.crt",
                            env ? NULL : "/etc/pki/tls/certs/ca-bundle.crt", NULL };
    for (int i = 0; files[i]; i++) {
        FILE *f = fopen(files[i], "rb");
        if (!f) continue;
        fclose(f);
        int rc = mbedtls_x509_crt_parse_file(chain, files[i]);   /* bad blocks skipped: rc > 0 */
        if (rc >= 0) return 1;
    }
    return 0;
}
