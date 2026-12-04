/* What the TLS wrapper's sources share: the operating system's trusted roots
 * (tls.<platform>.c), which tls.c adds to the roots a client verifies against. */
#ifndef OCN_TLS_PRIV_H
#define OCN_TLS_PRIV_H

#include <mbedtls/x509_crt.h>

/* Adds the system's roots to `chain`, where an organisation installs its
 * internal CA. Non-zero when it added any. */
int ocn_tls_add_os_roots(mbedtls_x509_crt *chain);

#endif /* OCN_TLS_PRIV_H */
