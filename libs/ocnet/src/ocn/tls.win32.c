/* The operating system's trusted roots on Windows (tls.h, tls.priv.h): the
 * ROOT store, where group policy puts an organisation's internal CA. */
#include "ocn/sock.h"       /* first: winsock2 before windows.h */
#include "ocn/tls.h"
#include "ocn/tls.priv.h"

#include <wincrypt.h>

int ocn_tls_add_os_roots(mbedtls_x509_crt *chain) {
    HCERTSTORE st = CertOpenSystemStoreW(0, L"ROOT");
    if (!st) return 0;
    int n = 0;
    for (PCCERT_CONTEXT cc = NULL; (cc = CertEnumCertificatesInStore(st, cc)) != NULL; )
        if (mbedtls_x509_crt_parse_der(chain, cc->pbCertEncoded, cc->cbCertEncoded) == 0) n++;
    CertCloseStore(st, 0);
    return n;
}

void ocn_tls_set_os_roots(const char *path) { (void)path; }   /* the system store is the roots there */
