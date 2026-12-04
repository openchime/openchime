/* The operating system's trusted roots in a browser (tls.h, tls.priv.h): none
 * to read. A page's connections are the browser's, which judges their
 * certificates itself (CLIENT.md §4). */
#include "ocn/tls.h"
#include "ocn/tls.priv.h"

int ocn_tls_add_os_roots(mbedtls_x509_crt *chain) { (void)chain; return 0; }

void ocn_tls_set_os_roots(const char *path) { (void)path; }
