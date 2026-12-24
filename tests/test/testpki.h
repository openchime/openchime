/* A private PKI for tests, committed, so that no test makes a key: a root (its
 * key and certificate), four leaf keys, a daemon's own self-signed certificate
 * and its key, and two certificates the root issued for "localhost" over one
 * key -- one naming it by its common name alone, one naming 127.0.0.1 as an
 * iPAddress subject alternative name. Leaves for other names are signed here,
 * by the root or by themselves, over the committed leaf keys in turn.
 * Header-only, static. */
#ifndef OC_TESTPKI_H
#define OC_TESTPKI_H

#include <stdio.h>
#include <string.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>

/* --- the committed keys and certificates (P-256, valid 2020 to 2050) ---------- */

static inline const char *testpki_root_key(void) {
    return
    "-----BEGIN EC PRIVATE KEY-----\n"
    "MHcCAQEEIJ31TLKY0AYTGVEjCulR0FQ6zSDpoPLBdi+HqLVBRICPoAoGCCqGSM49\n"
    "AwEHoUQDQgAE3BJLMljrzibXgYhpT2WjB5dCvQoalqVZKrZXCVQc3mC4KcSsJpNj\n"
    "Dgzlqx11591FOdgJSfb63cRV4frGoAFqEA==\n"
    "-----END EC PRIVATE KEY-----\n";
}

/* "CN=Test Root", a CA, over testpki_root_key. */
static inline const char *testpki_root_cert(void) {
    return
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBOzCB4qADAgECAgEBMAoGCCqGSM49BAMCMBQxEjAQBgNVBAMMCVRlc3QgUm9v\n"
    "dDAgFw0yMDAxMDEwMDAwMDBaGA8yMDUwMDEwMTAwMDAwMFowFDESMBAGA1UEAwwJ\n"
    "VGVzdCBSb290MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE3BJLMljrzibXgYhp\n"
    "T2WjB5dCvQoalqVZKrZXCVQc3mC4KcSsJpNjDgzlqx11591FOdgJSfb63cRV4frG\n"
    "oAFqEKMjMCEwDwYDVR0TAQH/BAUwAwEB/zAOBgNVHQ8BAf8EBAMCAgQwCgYIKoZI\n"
    "zj0EAwIDSAAwRQIhAKHbttC+3mKvQjsESMZps+V6lFE8Pp6/TL0SCpx8fh+bAiBL\n"
    "hCNR2dPbn/+sOGokMCZzbnDoVqCafFmSplv83jl2zA==\n"
    "-----END CERTIFICATE-----\n";
}

#define TESTPKI_LEAF_KEYS 4
static inline const char *testpki_leaf_key(int i) {
    switch (i % TESTPKI_LEAF_KEYS) {
    case 0: return
        "-----BEGIN EC PRIVATE KEY-----\n"
        "MHcCAQEEIJzCbJIxVc8n3Z6cfIwoVFHk7tj7aWKT6rYld7OaLl1zoAoGCCqGSM49\n"
        "AwEHoUQDQgAEWlZLUpqMiEO9xo9pZ/iElD2bgZlsekT/P7jzhPyiKcxqFUtdhk0H\n"
        "bYiBqL0eAlJQsk9s1AIGcKMkHzf8X3wQtw==\n"
        "-----END EC PRIVATE KEY-----\n";
    case 1: return
        "-----BEGIN EC PRIVATE KEY-----\n"
        "MHcCAQEEIFwtmDDFrFfbZaANVjRmOTURkAiIogM5zKoWj3+/9glFoAoGCCqGSM49\n"
        "AwEHoUQDQgAEh4wBvMTxtoeoSSWcfx5Zk4Hs49Zd3J77Cz74YgHZuU0eLzGC1Ase\n"
        "a657ptwtig5VTv/XMs4X49VVCHYdS1Olyg==\n"
        "-----END EC PRIVATE KEY-----\n";
    case 2: return
        "-----BEGIN EC PRIVATE KEY-----\n"
        "MHcCAQEEIDur1ojh4lPLx6EX5cRvzkKq30rEtZsXr5oyWJcmApI1oAoGCCqGSM49\n"
        "AwEHoUQDQgAEA2J84oCFskvMu91V0zNVzMARsZeruKh9FiMmHo/FKTaig9zfzJdf\n"
        "U9Oda2obdcW+M/wTphIjO+nbdyaYmtrs+Q==\n"
        "-----END EC PRIVATE KEY-----\n";
    default: return
        "-----BEGIN EC PRIVATE KEY-----\n"
        "MHcCAQEEIFYvSHhzcy6x9b5vaBebDP7FCWY57X64KONEQ5v/1Ho3oAoGCCqGSM49\n"
        "AwEHoUQDQgAE9Cjd+mE5C1nMWX1RsT6OiHN7P0EaSrPSQBJF2RWzKJZTnRF4uKbQ\n"
        "QyLIupiZe+MFb8jzGPDYo8VHisYZdrGGEg==\n"
        "-----END EC PRIVATE KEY-----\n";
    }
}

/* A daemon's own certificate, as it makes one on first run: "CN=openchime",
 * self-signed, over testpki_self_key. */
static inline const char *testpki_self_key(void) {
    return
    "-----BEGIN EC PRIVATE KEY-----\n"
    "MHcCAQEEILdACLlvK8xykFAb3gXrjobS7DY3ZGJl/9l73M8COeRIoAoGCCqGSM49\n"
    "AwEHoUQDQgAEoXRha8gDyTFw2ooXV+8jrrAcM222gB7AnVZyTefxaeKCYautTc2q\n"
    "HXUQzYJRMw4atnFf84iL/KuPmevbvSBvvg==\n"
    "-----END EC PRIVATE KEY-----\n";
}

static inline const char *testpki_self_cert(void) {
    return
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBJDCBzKADAgECAgEBMAoGCCqGSM49BAMCMBQxEjAQBgNVBAMMCW9wZW5jaGlt\n"
    "ZTAgFw0yMDAxMDEwMDAwMDBaGA8yMDUwMDEwMTAwMDAwMFowFDESMBAGA1UEAwwJ\n"
    "b3BlbmNoaW1lMFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEoXRha8gDyTFw2ooX\n"
    "V+8jrrAcM222gB7AnVZyTefxaeKCYautTc2qHXUQzYJRMw4atnFf84iL/KuPmevb\n"
    "vSBvvqMNMAswCQYDVR0TBAIwADAKBggqhkjOPQQDAgNHADBEAiAWXi2+w5s0pLV7\n"
    "sBANqGN1tAg7uHFMev/fNj1kgaqghwIgKT7N/QOhEt59Cr45sqS5Ife/brt6g80F\n"
    "CBVtu5HDvKg=\n"
    "-----END CERTIFICATE-----\n";
}

/* "CN=localhost", issued by the root over testpki_localhost_key: with no
 * subject alternative name, and with 127.0.0.1 as an iPAddress one. */
static inline const char *testpki_localhost_key(void) {
    return
    "-----BEGIN EC PRIVATE KEY-----\n"
    "MHcCAQEEII6hg0jaSH4fComfHE5rQmuq/JOCvO7FEURCWybOtI3DoAoGCCqGSM49\n"
    "AwEHoUQDQgAErfj4uuAEsrs6MbnJ4NdUmgfHkW6MN4poh7j9dvzdrFnww4EfHYWd\n"
    "HCUxdAHlq+fglP3Vuw+34TBxbBeoaQvSBg==\n"
    "-----END EC PRIVATE KEY-----\n";
}

static inline const char *testpki_localhost_cert(void) {
    return
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBJjCBzKADAgECAgECMAoGCCqGSM49BAMCMBQxEjAQBgNVBAMMCVRlc3QgUm9v\n"
    "dDAgFw0yMDAxMDEwMDAwMDBaGA8yMDUwMDEwMTAwMDAwMFowFDESMBAGA1UEAwwJ\n"
    "bG9jYWxob3N0MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAErfj4uuAEsrs6MbnJ\n"
    "4NdUmgfHkW6MN4poh7j9dvzdrFnww4EfHYWdHCUxdAHlq+fglP3Vuw+34TBxbBeo\n"
    "aQvSBqMNMAswCQYDVR0TBAIwADAKBggqhkjOPQQDAgNJADBGAiEAorbcYXWKytYH\n"
    "l6XFrfgXPX7SwvbCjhM/0rl5BAXQu3ACIQDGliTxSUJaaXSP5rS8KYM5OGPBl/iV\n"
    "uNp6ctEiuTZHRg==\n"
    "-----END CERTIFICATE-----\n";
}

static inline const char *testpki_localhost_ip_cert(void) {
    return
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBNjCB3aADAgECAgEDMAoGCCqGSM49BAMCMBQxEjAQBgNVBAMMCVRlc3QgUm9v\n"
    "dDAgFw0yMDAxMDEwMDAwMDBaGA8yMDUwMDEwMTAwMDAwMFowFDESMBAGA1UEAwwJ\n"
    "bG9jYWxob3N0MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAErfj4uuAEsrs6MbnJ\n"
    "4NdUmgfHkW6MN4poh7j9dvzdrFnww4EfHYWdHCUxdAHlq+fglP3Vuw+34TBxbBeo\n"
    "aQvSBqMeMBwwDwYDVR0RBAgwBocEfwAAATAJBgNVHRMEAjAAMAoGCCqGSM49BAMC\n"
    "A0gAMEUCIQDdTg+XSFxjitK0o7e1SI1kUyE8mK5PpfPnvXIyal5fbAIga8p8JoON\n"
    "yK885m7AqdJhnITCklY22n754BSMd2iwyHM=\n"
    "-----END CERTIFICATE-----\n";
}

/* --- signing with them ------------------------------------------------------------ */

typedef struct {
    mbedtls_entropy_context  ent;
    mbedtls_ctr_drbg_context rng;      /* a signature's randomness, never a key's */
    mbedtls_pk_context       key;      /* the root's */
    char                     pem[4096]; /* the root's certificate */
    int                      next;     /* the leaf key the next leaf takes */
} testpki;

/* Parse a committed key into `k`. 0 or -1. */
static inline int testpki_parse_key(testpki *p, mbedtls_pk_context *k, const char *pem) {
    mbedtls_pk_init(k);
    return mbedtls_pk_parse_key(k, (const unsigned char *)pem, strlen(pem) + 1, NULL, 0,
                                mbedtls_ctr_drbg_random, &p->rng) ? -1 : 0;
}

/* Sign a certificate for `subj_key` naming `dns` (NULL: none), by `iss_key`
 * under `iss_name`; a CA if `ca`; valid from `from` to `to` (YYYYMMDDhhmmss).
 * PEM into `out`. */
static inline int testpki_mint_valid(testpki *p, mbedtls_pk_context *subj_key, const char *subj, const char *dns,
                                     mbedtls_pk_context *iss_key, const char *iss_name, int ca, const char *from, const char *to,
                                     char *out, size_t cap) {
    mbedtls_x509write_cert w; mbedtls_x509write_crt_init(&w);
    mbedtls_x509_san_list san; memset(&san, 0, sizeof san);
    static unsigned char serial = 1; serial++;
    mbedtls_x509write_crt_set_subject_key(&w, subj_key); mbedtls_x509write_crt_set_issuer_key(&w, iss_key);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3); mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    int rc = 0;
    if (dns) {
        san.node.type = MBEDTLS_X509_SAN_DNS_NAME;
        san.node.san.unstructured_name.p = (unsigned char *)dns;
        san.node.san.unstructured_name.len = strlen(dns);
        rc = mbedtls_x509write_crt_set_subject_alternative_name(&w, &san);
    }
    rc = rc || mbedtls_x509write_crt_set_subject_name(&w, subj) || mbedtls_x509write_crt_set_issuer_name(&w, iss_name) ||
         mbedtls_x509write_crt_set_serial_raw(&w, &serial, 1) ||
         mbedtls_x509write_crt_set_validity(&w, from, to) ||
         mbedtls_x509write_crt_set_basic_constraints(&w, ca, -1) ||
         (ca && mbedtls_x509write_crt_set_key_usage(&w, MBEDTLS_X509_KU_KEY_CERT_SIGN)) ||
         mbedtls_x509write_crt_pem(&w, (unsigned char *)out, cap, mbedtls_ctr_drbg_random, &p->rng);
    mbedtls_x509write_crt_free(&w);
    return rc ? -1 : 0;
}
/* The same, valid 2020 to 2050. */
static inline int testpki_mint(testpki *p, mbedtls_pk_context *subj_key, const char *subj, const char *dns,
                               mbedtls_pk_context *iss_key, const char *iss_name, int ca, char *out, size_t cap) {
    return testpki_mint_valid(p, subj_key, subj, dns, iss_key, iss_name, ca, "20200101000000", "20500101000000", out, cap);
}

/* The root, ready to sign leaves. 0 or -1. */
static inline int testpki_init(testpki *p) {
    mbedtls_entropy_init(&p->ent); mbedtls_ctr_drbg_init(&p->rng);
    mbedtls_pk_init(&p->key);
    p->next = 0;
    snprintf(p->pem, sizeof p->pem, "%s", testpki_root_cert());
    if (mbedtls_ctr_drbg_seed(&p->rng, mbedtls_entropy_func, &p->ent, NULL, 0)) return -1;
    mbedtls_pk_free(&p->key);
    return testpki_parse_key(p, &p->key, testpki_root_key());
}

/* A leaf for `dns`, over the next committed leaf key (each call a different
 * one, until they come round again): signed by the root, or by itself
 * (`self`). The chain (the leaf, then the root if signed by it) and the key,
 * PEM. */
static inline int testpki_leaf(testpki *p, const char *dns, int self, char *chain, size_t cap, char *key, size_t kcap) {
    const char *kpem = testpki_leaf_key(p->next++);
    mbedtls_pk_context k;
    if (testpki_parse_key(p, &k, kpem)) { mbedtls_pk_free(&k); return -1; }
    char subj[300]; snprintf(subj, sizeof subj, "CN=%s", dns);
    char leaf[4096];
    int rc = testpki_mint(p, &k, subj, dns, self ? &k : &p->key, self ? subj : "CN=Test Root", 0, leaf, sizeof leaf) ||
             strlen(kpem) >= kcap ? -1 : 0;
    if (!rc) { snprintf(chain, cap, "%s%s", leaf, self ? "" : p->pem); snprintf(key, kcap, "%s", kpem); }
    mbedtls_pk_free(&k);
    return rc;
}

/* A leaf for `dns` signed by the root and valid only in 2020: expired. The
 * chain and the key, PEM, as testpki_leaf gives them. */
static inline int testpki_expired_leaf(testpki *p, const char *dns, char *chain, size_t cap, char *key, size_t kcap) {
    const char *kpem = testpki_leaf_key(p->next++);
    mbedtls_pk_context k;
    if (testpki_parse_key(p, &k, kpem)) { mbedtls_pk_free(&k); return -1; }
    char subj[300]; snprintf(subj, sizeof subj, "CN=%s", dns);
    char leaf[4096];
    int rc = testpki_mint_valid(p, &k, subj, dns, &p->key, "CN=Test Root", 0, "20200101000000", "20210101000000", leaf, sizeof leaf) ||
             strlen(kpem) >= kcap ? -1 : 0;
    if (!rc) { snprintf(chain, cap, "%s%s", leaf, p->pem); snprintf(key, kcap, "%s", kpem); }
    mbedtls_pk_free(&k);
    return rc;
}

static inline void testpki_free(testpki *p) {
    mbedtls_pk_free(&p->key); mbedtls_ctr_drbg_free(&p->rng); mbedtls_entropy_free(&p->ent);
}

/* Write `pem` to `dir`/`name`, its path into `path`: for what reads a file, as
 * ocn_tls_server_init does. 0 or -1. */
static inline int testpki_save(const char *dir, const char *name, const char *pem, char *path, size_t cap) {
    int n = snprintf(path, cap, "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= cap) return -1;
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    int ok = fputs(pem, f) >= 0;
    return fclose(f) == 0 && ok ? 0 : -1;
}

#endif /* OC_TESTPKI_H */
