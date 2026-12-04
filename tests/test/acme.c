/* The CA-issued certificate (TLS.md, "Certificates"): ACME with TLS-ALPN-01
 * against a fake CA that does what a real one does -- checks every request's JWS
 * signature and nonce, validates a name by connecting to the daemon's TLS
 * listener with ALPN acme-tls/1 and reading the acmeIdentifier extension, and
 * signs the CSR with a test root -- and certificates through a fake central,
 * which checks the machine signature (AUTH.md §8.7). The TLS listener is the
 * daemon's own ocn_tls_server, so what is proven is the certificate choice the
 * daemon makes per handshake, the swap on renewal, and the refusals. */

#include "ocd/acme.h"
#include "ocd/certs.h"
#include "ocd/enroll.h"
#include "ocd/jwt.h"
#include "ocd/push.h"
#include "ocn/tls.h"
#include "ocd/https_client.h"
#include "check.h"
#include "ocs/clock.h"
#include "testenv.h"

#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/asn1.h>
#include <mbedtls/base64.h>
#include <mbedtls/pem.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/x509_csr.h>

#define JSMN_HEADER
#include "jsmn.h"


/* --- a test root --------------------------------------------------------- */

static struct {
    mbedtls_entropy_context  ent;
    mbedtls_ctr_drbg_context rng;
    mbedtls_pk_context       key;
    char                     pem[4096];
    char                     path[600];
} g_ca;

/* The suite's own directory, for the root and the listener's files. */
static char g_dir[512], g_cert_path[600], g_key_path[600];

static int ca_init(void) {
    mbedtls_entropy_init(&g_ca.ent); mbedtls_ctr_drbg_init(&g_ca.rng); mbedtls_pk_init(&g_ca.key);
    if (mbedtls_ctr_drbg_seed(&g_ca.rng, mbedtls_entropy_func, &g_ca.ent, NULL, 0) ||
        mbedtls_pk_setup(&g_ca.key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) ||
        mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(g_ca.key), mbedtls_ctr_drbg_random, &g_ca.rng)) return -1;
    mbedtls_x509write_cert w; mbedtls_x509write_crt_init(&w);
    unsigned char serial = 1;
    mbedtls_x509write_crt_set_subject_key(&w, &g_ca.key); mbedtls_x509write_crt_set_issuer_key(&w, &g_ca.key);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3); mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    int rc = mbedtls_x509write_crt_set_subject_name(&w, "CN=ACME Test Root") ||
             mbedtls_x509write_crt_set_issuer_name(&w, "CN=ACME Test Root") ||
             mbedtls_x509write_crt_set_serial_raw(&w, &serial, 1) ||
             mbedtls_x509write_crt_set_validity(&w, "20200101000000", "20500101000000") ||
             mbedtls_x509write_crt_set_basic_constraints(&w, 1, -1) ||
             mbedtls_x509write_crt_set_key_usage(&w, MBEDTLS_X509_KU_KEY_CERT_SIGN) ||
             mbedtls_x509write_crt_pem(&w, (unsigned char *)g_ca.pem, sizeof g_ca.pem, mbedtls_ctr_drbg_random, &g_ca.rng) ? -1 : 0;
    mbedtls_x509write_crt_free(&w);
    oc_test_path(g_ca.path, sizeof g_ca.path, g_dir, "ca.pem");
    FILE *f = fopen(g_ca.path, "w");
    if (!f) return -1;
    fputs(g_ca.pem, f); fclose(f);
    return rc;
}

/* How far back what the CA issues is dated: a minute, as a CA allows for clocks;
 * none where a test counts the worker's renewals, which fall at two thirds of a
 * certificate's whole validity -- so a minute's backdate on a life of seconds
 * would make every certificate due the moment it arrived. */
static int g_ca_backdate_s = 60;

/* The clock the CA issues by (below). */
static uint64_t clock_ms(void);

/* A leaf for `subject_key`, naming `names` (comma-separated), valid for
 * `life_s` from g_ca_backdate_s ago, signed by the test root. The chain (leaf
 * then root) into `out`. */
static int ca_issue(mbedtls_pk_context *subject_key, const char *names, int life_s, char *out, size_t cap) {
    mbedtls_x509write_cert w; mbedtls_x509write_crt_init(&w);
    char store[512]; snprintf(store, sizeof store, "%s", names);
    mbedtls_x509_san_list nodes[8]; int n = 0; char first[256] = "";
    for (char *t = strtok(store, ","); t && n < 8; t = strtok(NULL, ",")) {
        memset(&nodes[n], 0, sizeof nodes[n]);
        nodes[n].node.type = MBEDTLS_X509_SAN_DNS_NAME;
        nodes[n].node.san.unstructured_name.p = (unsigned char *)t;
        nodes[n].node.san.unstructured_name.len = strlen(t);
        if (n) nodes[n - 1].next = &nodes[n];
        if (!first[0]) snprintf(first, sizeof first, "%s", t);
        n++;
    }
    char subj[300]; snprintf(subj, sizeof subj, "CN=%s", first);
    static unsigned n_issued; n_issued++;          /* two bytes, 0x40.. first: positive, minimal, distinct across repeats */
    unsigned char serial[2] = { (unsigned char)(0x40 | ((n_issued >> 8) & 0x3f)), (unsigned char)n_issued };
    time_t now = (time_t)(clock_ms() / 1000), a = now - g_ca_backdate_s, b = now + life_s;
    struct tm ta, tb; gmtime_r(&a, &ta); gmtime_r(&b, &tb);
    char nb[16], na[16]; strftime(nb, sizeof nb, "%Y%m%d%H%M%S", &ta); strftime(na, sizeof na, "%Y%m%d%H%M%S", &tb);
    mbedtls_x509write_crt_set_subject_key(&w, subject_key); mbedtls_x509write_crt_set_issuer_key(&w, &g_ca.key);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3); mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    unsigned char leaf[4096];
    int rc = mbedtls_x509write_crt_set_subject_name(&w, subj) ||
             mbedtls_x509write_crt_set_issuer_name(&w, "CN=ACME Test Root") ||
             mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof serial) ||
             mbedtls_x509write_crt_set_validity(&w, nb, na) ||
             mbedtls_x509write_crt_set_subject_alternative_name(&w, &nodes[0]) ||
             mbedtls_x509write_crt_set_authority_key_identifier(&w) ||   /* for ARI's identifier */
             mbedtls_x509write_crt_pem(&w, leaf, sizeof leaf, mbedtls_ctr_drbg_random, &g_ca.rng) ? -1 : 0;
    mbedtls_x509write_crt_free(&w);
    if (!rc) snprintf(out, cap, "%s%s", (char *)leaf, g_ca.pem);
    return rc;
}

/* --- the daemon's TLS listener, over a socket pair on this thread ----------- */

static ocn_tls_server g_srv;

/* One connection to the listener: the client's end `cfd`, and the listener's,
 * served with g_srv a step at a time by pair_serve. Both ends never block. */
typedef struct {
    int          cfd, sfd;
    ocn_tls_conn s;
    int          up, dead;     /* the listener's handshake: done; failed or closed */
} srv_pair;

static int pair_open(srv_pair *p) {
    memset(p, 0, sizeof *p);
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -1;
    p->cfd = fds[0]; p->sfd = fds[1];
    fcntl(p->cfd, F_SETFL, fcntl(p->cfd, F_GETFL) | O_NONBLOCK);
    fcntl(p->sfd, F_SETFL, fcntl(p->sfd, F_GETFL) | O_NONBLOCK);
    if (ocn_tls_conn_init(&p->s, &g_srv.conf, p->sfd) != 0) { close(p->cfd); close(p->sfd); return -1; }
    return 0;
}

static void pair_close(srv_pair *p) {
    ocn_tls_conn_free(&p->s);
    close(p->cfd); close(p->sfd);
}

/* One step of the listener's end: its handshake, and after it, for anything
 * but an ACME validation, an echo of what came -- a connection that must
 * outlive a certificate's swap. A handshake it refuses closes its end. */
static void pair_serve(srv_pair *p) {
    if (p->dead) return;
    if (!p->up) {
        ocn_tls_status st = ocn_tls_handshake(&p->s);
        if (st == OCN_TLS_OK) p->up = 1;
        else if (st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) { p->dead = 1; shutdown(p->sfd, SHUT_RDWR); }
        return;
    }
    const char *alpn = ocn_tls_alpn_selected(&p->s);
    if (alpn && !strcmp(alpn, OCN_TLS_ALPN_ACME)) return;
    char b[64]; size_t n = 0, w = 0;
    if (ocn_tls_read(&p->s, b, sizeof b, &n) == OCN_TLS_OK && n) ocn_tls_write(&p->s, b, n, &w);
}

/* The steps a client's handshake and the listener's take in turn: enough for
 * any handshake, so one still going after them is a failure. */
#define PAIR_STEPS 64

/* A client handshake `c` (on p->cfd) with the listener, both ends stepped in
 * turn on this thread. 0 when it completed. */
static int pair_handshake(srv_pair *p, ocn_tls_conn *c) {
    for (int i = 0; i < PAIR_STEPS; i++) {
        ocn_tls_status st = ocn_tls_handshake(c);
        if (st == OCN_TLS_OK) return 0;
        if (st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) return -1;
        pair_serve(p);
    }
    return -1;
}

/* A handshake with the listener offering `alpn` and naming `sni`: its status,
 * and the certificate presented (DER) into `der` if asked. With `ca` the
 * client verifies against the test root (and the name). */
static int probe(const char *alpn, const char *sni, int ca, unsigned char *der, size_t *der_len) {
    srv_pair p;
    if (pair_open(&p) != 0) return -1;
    static const char *list[2];
    list[0] = alpn; list[1] = NULL;
    ocn_tls_client cli; ocn_tls_conn c;
    int rc = -1;
    if ((ca ? ocn_tls_client_init_ca(&cli) : ocn_tls_client_init_ex(&cli, NULL, alpn ? list : NULL)) != 0) { pair_close(&p); return -1; }
    if (ca && alpn) mbedtls_ssl_conf_alpn_protocols(&cli.conf, list);
    if (ocn_tls_conn_init(&c, &cli.conf, p.cfd) == 0 && (!sni || ocn_tls_conn_set_hostname(&c, sni) == 0) &&
        pair_handshake(&p, &c) == 0) {
        rc = 0;
        const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&c.ssl);
        if (der && peer) { memcpy(der, peer->raw.p, peer->raw.len); *der_len = peer->raw.len; }
    }
    ocn_tls_conn_free(&c); ocn_tls_client_free(&cli); pair_close(&p);
    return rc;
}
/* The acmeIdentifier extension, critical, holding SHA-256(keyauth), in `der`. */
static int has_acme_id(const unsigned char *der, size_t len, const char *keyauth) {
    unsigned char want[8 + 3 + 4 + 32];
    static const unsigned char head[] = { 0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x01, 0x1f, 0x01, 0x01, 0xff, 0x04, 0x22, 0x04, 0x20 };
    memcpy(want, head, sizeof head);
    mbedtls_sha256((const unsigned char *)keyauth, strlen(keyauth), want + sizeof head, 0);
    for (size_t i = 0; i + sizeof want <= len; i++)
        if (!memcmp(der + i, want, sizeof want)) return 1;
    return 0;
}

/* The first certificate in PEM `pem` as DER. */
static int der_of(const char *pem, unsigned char *out, size_t cap, size_t *len) {
    mbedtls_pem_context p; mbedtls_pem_init(&p);
    size_t used = 0, dl = 0;
    int rc = mbedtls_pem_read_buffer(&p, "-----BEGIN CERTIFICATE-----", "-----END CERTIFICATE-----",
                                     (const unsigned char *)pem, NULL, 0, &used);
    const unsigned char *d = rc == 0 ? mbedtls_pem_get_buffer(&p, &dl) : NULL;
    if (d && dl <= cap) { memcpy(out, d, dl); *len = dl; } else rc = -1;
    mbedtls_pem_free(&p);
    return rc;
}

/* A dNSName SAN [2] IA5String holding `name`, found in the DER: the challenge
 * certificate's critical extension is one mbedTLS will not parse, so it is
 * looked for, as the extension is. */
static int names_raw(const unsigned char *der, size_t len, const char *name) {
    size_t nl = strlen(name);
    for (size_t i = 0; i + 2 + nl <= len; i++)
        if (der[i] == 0x82 && der[i + 1] == nl && !memcmp(der + i + 2, name, nl)) return 1;
    return 0;
}

/* What the listener shows an ACME validation for `name`, as a CA sees it.
 * mbedTLS's client refuses the critical acmeIdentifier extension before
 * anything can look at the certificate -- as it should for any certificate but
 * this one -- so the validation is a TLS 1.2 handshake, offering acme-tls/1
 * alone and naming `name`, whose bytes from the listener are kept as they
 * arrive: in TLS 1.2 the ServerHello (with the ALPN chosen) and the
 * Certificate travel in the clear, and are read from those bytes once the
 * client has given up. In process, so no tool is needed and none can be
 * missing. */
enum { ACME_SHOWN = 0, ACME_REFUSED = 1, ACME_BROKEN = -1 };

typedef struct { int fd; unsigned char in[32768]; size_t n; } acme_tee;

static int tee_send(void *ctx, const unsigned char *b, size_t len) {
    ssize_t n = send(((acme_tee *)ctx)->fd, b, len, MSG_NOSIGNAL);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return MBEDTLS_ERR_SSL_WANT_WRITE;
    return n < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : (int)n;
}

static int tee_recv(void *ctx, unsigned char *b, size_t len) {
    acme_tee *t = ctx;
    ssize_t n = recv(t->fd, b, len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return MBEDTLS_ERR_SSL_WANT_READ;
    if (n < 0) return MBEDTLS_ERR_NET_RECV_FAILED;
    if (n == 0) return MBEDTLS_ERR_NET_CONN_RESET;
    size_t k = (size_t)n < sizeof t->in - t->n ? (size_t)n : sizeof t->in - t->n;
    memcpy(t->in + t->n, b, k); t->n += k;
    return (int)n;
}

static uint32_t be(const unsigned char *p, int n) { uint32_t v = 0; while (n--) v = v << 8 | *p++; return v; }

/* The listener's handshake messages, from its records up to the first that
 * is not a handshake (a ChangeCipherSpec, or an alert): ALPN chosen in the
 * ServerHello into `alpn`, and the first certificate's DER into `der`. */
static void read_flight(const acme_tee *t, char *alpn, size_t acap, unsigned char *der, size_t cap, size_t *len) {
    static unsigned char hs[32768]; size_t hn = 0;
    for (size_t o = 0; o + 5 <= t->n; ) {
        unsigned type = t->in[o]; size_t rl = be(t->in + o + 3, 2);
        if (o + 5 + rl > t->n) break;
        if (type != 22) break;
        if (hn + rl <= sizeof hs) { memcpy(hs + hn, t->in + o + 5, rl); hn += rl; }
        o += 5 + rl;
    }
    for (size_t o = 0; o + 4 <= hn; ) {
        unsigned mt = hs[o]; size_t ml = be(hs + o + 1, 3);
        const unsigned char *m = hs + o + 4;
        if (o + 4 + ml > hn) break;
        if (mt == 2 && ml >= 38) {                                   /* ServerHello */
            size_t p = 2 + 32; p += 1 + m[p]; p += 2 + 1;            /* version, random, session id, suite, compression */
            if (p + 2 <= ml) {
                size_t end = p + 2 + be(m + p, 2); p += 2;
                while (p + 4 <= end && end <= ml) {
                    unsigned et = be(m + p, 2); size_t el = be(m + p + 2, 2);
                    if (et == 16 && el >= 3 && m[p + 6] + 3u <= el)  /* ALPN: list length, one name */
                        snprintf(alpn, acap, "%.*s", (int)m[p + 6], (const char *)m + p + 7);
                    p += 4 + el;
                }
            }
        } else if (mt == 11 && ml >= 6) {                            /* Certificate: the first of the list */
            size_t cl = be(m + 3, 3);
            if (6 + cl <= ml && cl <= cap) { memcpy(der, m + 6, cl); *len = cl; }
        }
        o += 4 + ml;
    }
}

/* ACME_SHOWN with the certificate in `der` when the listener chose acme-tls/1
 * and presented one; ACME_REFUSED when it answered and did not (a refusal, an
 * alert, a close, another protocol); ACME_BROKEN when there was no listener
 * to ask -- which a check never reads as either. */
static int acme_view(const char *name, unsigned char *der, size_t cap, size_t *len) {
    static const char *alpn_list[] = { OCN_TLS_ALPN_ACME, NULL };
    acme_tee *t = calloc(1, sizeof *t);
    if (!t) return ACME_BROKEN;
    srv_pair p;
    if (pair_open(&p) != 0) { free(t); return ACME_BROKEN; }
    t->fd = p.cfd;
    mbedtls_entropy_context ent; mbedtls_ctr_drbg_context rng; mbedtls_ssl_config conf; mbedtls_ssl_context ssl;
    mbedtls_entropy_init(&ent); mbedtls_ctr_drbg_init(&rng); mbedtls_ssl_config_init(&conf); mbedtls_ssl_init(&ssl);
    int rc = ACME_BROKEN;
    if (mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &ent, NULL, 0) == 0 &&
        mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) == 0) {
        mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &rng);
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);   /* what is shown is judged below */
        mbedtls_ssl_conf_min_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
        mbedtls_ssl_conf_max_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
        if (mbedtls_ssl_conf_alpn_protocols(&conf, alpn_list) == 0 && mbedtls_ssl_setup(&ssl, &conf) == 0 &&
            mbedtls_ssl_set_hostname(&ssl, name) == 0) {
            mbedtls_ssl_set_bio(&ssl, t, tee_send, tee_recv, NULL);
            int h;
            for (int i = 0; i < PAIR_STEPS; i++) {
                h = mbedtls_ssl_handshake(&ssl);
                if (h != MBEDTLS_ERR_SSL_WANT_READ && h != MBEDTLS_ERR_SSL_WANT_WRITE) break;
                pair_serve(&p);
            }
            char alpn[32] = ""; size_t dl = 0;
            read_flight(t, alpn, sizeof alpn, der, cap, &dl);
            /* Connected, so the listener was there to answer: anything but the
             * challenge certificate under acme-tls/1 -- an alert, a close,
             * another protocol -- is its refusal. */
            if (!strcmp(alpn, OCN_TLS_ALPN_ACME) && dl) { *len = dl; rc = ACME_SHOWN; }
            else rc = ACME_REFUSED;
        }
    }
    mbedtls_ssl_free(&ssl); mbedtls_ssl_config_free(&conf); mbedtls_ctr_drbg_free(&rng); mbedtls_entropy_free(&ent);
    pair_close(&p); free(t);
    return rc;
}

/* An ACME validation for `name` is refused by the listener -- and the listener
 * did answer: a probe that could not connect is not a refusal. */
static int acme_refused(const char *name) {
    unsigned char der[4096]; size_t dl = 0;
    return acme_view(name, der, sizeof der, &dl) == ACME_REFUSED;
}

/* --- a fake CA and central, answering as the outgoing-request hook --------- */

/* Where the fake CA and central are: a name only the hook answers. */
#define CA_BASE "https://ca.test"

static struct {
    pthread_mutex_t mu;
    /* ACME */
    char     nonces[64][32]; int n_nonces;
    char     jwk[200];                      /* the account's */
    mbedtls_pk_context acct;                /* ...as a key, once known */
    int      have_acct, accounts_made;
    int      bad_nonce_once, bad_sigs, reused_nonces, wrong_urls;
    char     order_names[256];
    char     token[64];
    int      authz_state;                   /* 0 pending, 1 valid, 2 invalid */
    int      order_valid;
    char     chain[8192];
    int      life_s;                        /* of what it issues */
    int      validate_wrong;                /* validate as if the key authorization were different */
    int      validations;
    /* central */
    char     central_aud[128];
    char     central_pub[1024];             /* the enrollment key, to check signatures with */
    int      central_pending;               /* 202s still to answer */
    int      central_refuse;                /* answer 403 */
    int      central_names_status;          /* the names request's answer, when not 200 */
    const char *central_names;              /* the names it lists, when not the default */
    int      central_bad_sigs;
    /* ARI (RFC 9773): offered at all; a window already open, for the first ask
     * only (a replacement is not due at once); else a window of these absolute
     * times (ms); its Retry-After; and what was asked, and replaced. */
    int      ari, ari_open_once, ari_retry_s;
    uint64_t ari_start_ms, ari_end_ms;
    int      ari_asked;
    char     ari_last_id[200], order_replaces[200];
    /* Orders: fail every one; and when each came. */
    int      order_fail, n_orders;
    uint64_t order_ms[32];                  /* the worker's clock (clock_ms): the domain ARI's window is in */
} g_fake;

/* The wall clock: the one a certificate's validity and ARI's window are
 * written in, by the CA and read by the daemon alike. */
static uint64_t wall_ms(void) { return ocs_clock_wall_ms(); }

/* The clock the worker is stepped on, and the fake CA with it: the wall clock,
 * or, when a test sets it, a time the test moves (0: the wall clock). */
static uint64_t g_test_clock_ms;
static uint64_t clock_ms(void) {
    return g_test_clock_ms ? g_test_clock_ms : wall_ms();
}

/* A step of the worker at `t` on the test's clock, which the CA's answers are
 * as of too. When the next is due. */
static uint64_t step_at(ocd_certs *w, uint64_t t) {
    g_test_clock_ms = t;
    return ocd_certs_step(w, t);
}

static void rfc3339(uint64_t ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000); struct tm tm; gmtime_r(&t, &tm);
    char b[32]; strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%S", &tm);
    snprintf(out, cap, "%s.%03uZ", b, (unsigned)(ms % 1000));
}

static int jtok(const char *js, jsmntok_t *t, int n, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    for (int i = 1; i + 1 < n; i++)
        if (t[i].type == JSMN_STRING && (size_t)(t[i].end - t[i].start) == kl && !memcmp(js + t[i].start, key, kl)) {
            int l = t[i + 1].end - t[i + 1].start;
            if ((size_t)l >= cap) l = (int)cap - 1;
            memcpy(out, js + t[i + 1].start, (size_t)l); out[l] = '\0';
            return 0;
        }
    return -1;
}

static void reply(ocd_https_resp *r, int status, const char *extra, const char *ctype, const char *body) {
    char head[1024];
    snprintf(head, sizeof head, "%s%s%s%s", ctype ? "Content-Type: " : "", ctype ? ctype : "", ctype ? "\r\n" : "",
             extra ? extra : "");
    ocd_https_resp_set(r, status, head, body, body ? strlen(body) : 0);
}

static void new_nonce(char *out) {
    static unsigned k = 0;
    snprintf(out, 32, "n%08x%u", (unsigned)rand(), ++k);
    pthread_mutex_lock(&g_fake.mu);
    snprintf(g_fake.nonces[g_fake.n_nonces++ % 64], 32, "%s", out);
    pthread_mutex_unlock(&g_fake.mu);
}

static int take_nonce(const char *n) {
    pthread_mutex_lock(&g_fake.mu);
    int ok = 0;
    for (int i = 0; i < 64 && !ok; i++) if (g_fake.nonces[i][0] && !strcmp(g_fake.nonces[i], n)) { g_fake.nonces[i][0] = '\0'; ok = 1; }
    pthread_mutex_unlock(&g_fake.mu);
    return ok;
}

/* The key the JWK names. */
static int pk_of_jwk(const char *jwk, mbedtls_pk_context *pk) {
    jsmn_parser p; jsmntok_t t[16]; jsmn_init(&p);
    int n = jsmn_parse(&p, jwk, strlen(jwk), t, 16);
    char x[64], y[64];
    if (n <= 0 || jtok(jwk, t, n, "x", x, sizeof x) || jtok(jwk, t, n, "y", y, sizeof y)) return -1;
    unsigned char pt[65]; pt[0] = 4;
    if (ocd_base64url_decode(x, strlen(x), pt + 1, 32) != 32 || ocd_base64url_decode(y, strlen(y), pt + 33, 32) != 32) return -1;
    mbedtls_pk_init(pk);
    if (mbedtls_pk_setup(pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY))) return -1;
    mbedtls_ecp_keypair *ec = mbedtls_pk_ec(*pk);
    return mbedtls_ecp_group_load(&ec->MBEDTLS_PRIVATE(grp), MBEDTLS_ECP_DP_SECP256R1) ||
           mbedtls_ecp_point_read_binary(&ec->MBEDTLS_PRIVATE(grp), &ec->MBEDTLS_PRIVATE(Q), pt, sizeof pt) ? -1 : 0;
}

/* Check a JWS body posted to `url`: its signature (by the jwk it carries, or
 * the account's), its nonce (issued, unused), its url. The payload into `pay`.
 * 0 ok, 1 bad nonce, -1 otherwise. */
static int check_jws(const char *body, const char *url, char *pay, size_t paycap, char *jwk_out, size_t jcap) {
    jsmn_parser p; jsmntok_t t[16]; jsmn_init(&p);
    int n = jsmn_parse(&p, body, strlen(body), t, 16);
    static char prot64[2048], pay64[8192], sig64[256], prot[2048];
    if (n <= 0 || jtok(body, t, n, "protected", prot64, sizeof prot64) || jtok(body, t, n, "payload", pay64, sizeof pay64) ||
        jtok(body, t, n, "signature", sig64, sizeof sig64)) return -1;
    long pl = ocd_base64url_decode(prot64, strlen(prot64), (uint8_t *)prot, sizeof prot - 1);
    if (pl < 0) return -1;
    prot[pl] = '\0';
    long yl = ocd_base64url_decode(pay64, strlen(pay64), (uint8_t *)pay, paycap - 1);
    if (yl < 0) return -1;
    pay[yl] = '\0';
    jsmn_parser p2; jsmntok_t t2[32]; jsmn_init(&p2);
    int n2 = jsmn_parse(&p2, prot, (size_t)pl, t2, 32);
    char nonce[64] = "", u[512] = "", alg[16] = "";
    jtok(prot, t2, n2, "nonce", nonce, sizeof nonce);
    jtok(prot, t2, n2, "url", u, sizeof u);
    jtok(prot, t2, n2, "alg", alg, sizeof alg);
    if (strcmp(u, url)) { g_fake.wrong_urls++; return -1; }
    if (strcmp(alg, "ES256")) return -1;
    mbedtls_pk_context pk; int own = 0;
    const char *jk = strstr(prot, "\"jwk\":");
    if (jk) {
        const char *s = strchr(jk, '{'), *e = s ? strchr(s, '}') : NULL;
        if (!e) return -1;
        char jwk[200]; snprintf(jwk, sizeof jwk, "%.*s", (int)(e - s + 1), s);
        if (pk_of_jwk(jwk, &pk)) return -1;
        own = 1;
        if (jwk_out) snprintf(jwk_out, jcap, "%s", jwk);
    } else if (!g_fake.have_acct) return -1;
    /* The signature: raw r || s over the signing input. */
    unsigned char sig[64];
    if (ocd_base64url_decode(sig64, strlen(sig64), sig, sizeof sig) != 64) { if (own) mbedtls_pk_free(&pk); return -1; }
    char input[10240]; int il = snprintf(input, sizeof input, "%s.%s", prot64, pay64);
    unsigned char h[32]; mbedtls_sha256((const unsigned char *)input, (size_t)il, h, 0);
    mbedtls_mpi r, s; mbedtls_mpi_init(&r); mbedtls_mpi_init(&s);
    mbedtls_mpi_read_binary(&r, sig, 32); mbedtls_mpi_read_binary(&s, sig + 32, 32);
    mbedtls_ecp_keypair *ec = mbedtls_pk_ec(own ? pk : g_fake.acct);
    int vok = mbedtls_ecdsa_verify(&ec->MBEDTLS_PRIVATE(grp), h, 32, &ec->MBEDTLS_PRIVATE(Q), &r, &s) == 0;
    mbedtls_mpi_free(&r); mbedtls_mpi_free(&s);
    if (own) mbedtls_pk_free(&pk);
    if (!vok) { g_fake.bad_sigs++; return -1; }
    if (!take_nonce(nonce)) { g_fake.reused_nonces++; return 1; }
    return 0;
}

/* The TLS-ALPN-01 validation: connect as a CA does and look at what is shown. */
static int validate(const char *name) {
    unsigned char der[4096]; size_t dl = 0;
    if (acme_view(name, der, sizeof der, &dl) != ACME_SHOWN) return 0;
    char thumb[64];
    mbedtls_pk_context pk;
    if (pk_of_jwk(g_fake.jwk, &pk) != 0) return 0;
    ocd_jwk_thumbprint(&pk, thumb);
    mbedtls_pk_free(&pk);
    char keyauth[256];
    snprintf(keyauth, sizeof keyauth, "%s.%s", g_fake.token, g_fake.validate_wrong ? "not-the-thumbprint" : thumb);
    return names_raw(der, dl, name) && has_acme_id(der, dl, keyauth);
}

static void central_request(ocd_https_resp *r, const char *path, const char *head, const char *body) {
    /* The machine signature (AUTH.md §8.7). */
    char aud[128] = "", ts[32] = "", sig64[256] = "";
    const char *h;
    if ((h = strcasestr(head, "X-OpenChime-Audience: "))) sscanf(h + 22, "%127[^\r]", aud);   /* contract: AUTH.md §8.7 header */
    if ((h = strcasestr(head, "X-OpenChime-Timestamp: "))) sscanf(h + 23, "%31[^\r]", ts);   /* contract: AUTH.md §8.7 header */
    if ((h = strcasestr(head, "X-OpenChime-Signature: "))) sscanf(h + 23, "%255[^\r]", sig64);   /* contract: AUTH.md §8.7 header */
    char ver[8] = "";
    if ((h = strcasestr(head, "X-OpenChime-Signature-Version: "))) sscanf(h + 31, "%7[^\r]", ver);   /* contract: AUTH.md §8.7 header */
    uint8_t bh[32]; mbedtls_sha256((const unsigned char *)body, strlen(body), bh, 0);
    char hex[65]; for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", bh[i]);
    char canon[900]; int cn = snprintf(canon, sizeof canon, "openchime-machine-v2|POST|%s|%s|%s|%s", path, aud, ts, hex);
    uint8_t hh[32]; mbedtls_sha256((const unsigned char *)canon, (size_t)cn, hh, 0);
    uint8_t sig[160]; size_t sl = 0;
    mbedtls_pk_context kp; mbedtls_pk_init(&kp);
    int ok = !strcmp(ver, "2") && !strcmp(aud, g_fake.central_aud) &&
             mbedtls_base64_decode(sig, sizeof sig, &sl, (const unsigned char *)sig64, strlen(sig64)) == 0 &&
             mbedtls_pk_parse_key(&kp, (const unsigned char *)g_fake.central_pub, strlen(g_fake.central_pub) + 1, NULL, 0, NULL, NULL) == 0 &&
             mbedtls_pk_verify(&kp, MBEDTLS_MD_SHA256, hh, 32, sig, sl) == 0;
    mbedtls_pk_free(&kp);
    if (!ok) { g_fake.central_bad_sigs++; reply(r, 401, NULL, NULL, NULL); return; }
    if (!strcmp(path, "/v1/workspace/machine/tls/names")) {
        if (g_fake.central_names_status) { reply(r, g_fake.central_names_status, NULL, NULL, NULL); return; }
        char js[256];
        snprintf(js, sizeof js, "{\"names\":\"%s\"}", g_fake.central_names ? g_fake.central_names : "acme.workspace.test");
        reply(r, 200, NULL, "application/json", js);
        return;
    }
    if (g_fake.central_refuse) { reply(r, 403, NULL, NULL, NULL); return; }
    if (g_fake.central_pending > 0) { g_fake.central_pending--; reply(r, 202, "Retry-After: 0\r\n", NULL, NULL); return; }
    jsmn_parser p; jsmntok_t t[8]; jsmn_init(&p);
    int n = jsmn_parse(&p, body, strlen(body), t, 8);
    char csr64[4096] = ""; unsigned char der[3072];
    jtok(body, t, n, "csr", csr64, sizeof csr64);
    long dl = ocd_base64url_decode(csr64, strlen(csr64), der, sizeof der);
    mbedtls_x509_csr csr; mbedtls_x509_csr_init(&csr);
    static char chain[8192], resp[16384];
    if (dl <= 0 || mbedtls_x509_csr_parse_der(&csr, der, (size_t)dl) != 0 ||
        ca_issue(&csr.pk, "acme.workspace.test", 3600, chain, sizeof chain) != 0) {
        mbedtls_x509_csr_free(&csr); reply(r, 400, NULL, NULL, NULL); return;
    }
    mbedtls_x509_csr_free(&csr);
    /* JSON-escape the PEM's newlines. */
    size_t o = (size_t)snprintf(resp, sizeof resp, "{\"names\":\"acme.workspace.test\",\"chain_pem\":\"");
    for (const char *c = chain; *c && o + 4 < sizeof resp; c++) { if (*c == '\n') { resp[o++] = '\\'; resp[o++] = 'n'; } else resp[o++] = *c; }
    snprintf(resp + o, sizeof resp - o, "\"}");
    reply(r, 200, NULL, "application/json", resp);
}

static void acme_request(ocd_https_resp *r, const char *method, const char *path, const char *body) {
    const char *base = CA_BASE;
    char url[512]; snprintf(url, sizeof url, "%s%s", base, path);
    char nonce[32]; new_nonce(nonce);
    char nh[64]; snprintf(nh, sizeof nh, "Replay-Nonce: %s\r\n", nonce);
    if (!strcmp(path, "/dir")) {
        char js[640], ri[160] = "";
        if (g_fake.ari) snprintf(ri, sizeof ri, ",\"renewalInfo\":\"%s/renewal-info/\"", base);
        snprintf(js, sizeof js, "{\"newNonce\":\"%s/nonce\",\"newAccount\":\"%s/acct\",\"newOrder\":\"%s/order\"%s}", base, base, base, ri);
        reply(r, 200, NULL, "application/json", js); return;
    }
    if (!strncmp(path, "/renewal-info/", 14) && g_fake.ari) {
        pthread_mutex_lock(&g_fake.mu);
        snprintf(g_fake.ari_last_id, sizeof g_fake.ari_last_id, "%s", path + 14);
        uint64_t now = clock_ms(), st = g_fake.ari_start_ms, en = g_fake.ari_end_ms;
        if (g_fake.ari_open_once && g_fake.ari_asked == 0) { st = now - 60000; en = now + 60000; }
        /* The window set is the first certificate's: a replacement's is an hour on. */
        if (g_fake.n_orders >= 2) { st = now + 3600000; en = st + 3600000; }
        g_fake.ari_asked++;
        int ra = g_fake.ari_retry_s;
        pthread_mutex_unlock(&g_fake.mu);
        char js[256], a[40], b[40], ex[64] = "";
        rfc3339(st, a, sizeof a); rfc3339(en, b, sizeof b);
        snprintf(js, sizeof js, "{\"suggestedWindow\":{\"start\":\"%s\",\"end\":\"%s\"}}", a, b);
        if (ra) snprintf(ex, sizeof ex, "Retry-After: %d\r\n", ra);
        reply(r, 200, ex, "application/json", js); return;
    }
    if (!strcmp(path, "/nonce")) { reply(r, 200, nh, NULL, NULL); return; }
    if (strcmp(method, "POST")) { reply(r, 405, NULL, NULL, NULL); return; }
    static char pay[8192]; char jwk[200] = "";
    int v = check_jws(body, url, pay, sizeof pay, jwk, sizeof jwk);
    if (v == 1 || (!strcmp(path, "/acct") && g_fake.bad_nonce_once && g_fake.bad_nonce_once--)) {
        reply(r, 400, nh, "application/problem+json", "{\"type\":\"urn:ietf:params:acme:error:badNonce\",\"detail\":\"stale\"}"); return;
    }
    if (v != 0) { reply(r, 403, nh, "application/problem+json", "{\"type\":\"urn:ietf:params:acme:error:unauthorized\",\"detail\":\"bad JWS\"}"); return; }
    char loc[600], js[2048];
    if (!strcmp(path, "/acct")) {
        if (!g_fake.have_acct) {
            snprintf(g_fake.jwk, sizeof g_fake.jwk, "%s", jwk);
            pk_of_jwk(g_fake.jwk, &g_fake.acct);
            g_fake.have_acct = 1; g_fake.accounts_made++;
        }
        snprintf(loc, sizeof loc, "%sLocation: %s/acct/1\r\n", nh, base);
        reply(r, 201, loc, "application/json", "{\"status\":\"valid\"}"); return;
    }
    if (!strcmp(path, "/order")) {
        pthread_mutex_lock(&g_fake.mu);
        if (g_fake.n_orders < 32) {
            g_fake.order_ms[g_fake.n_orders] = clock_ms();
        }
        g_fake.n_orders++;
        /* What it replaces (RFC 9773 §5), if anything. */
        g_fake.order_replaces[0] = '\0';
        const char *rp = strstr(pay, "\"replaces\":\"");
        if (rp) { rp += 12; snprintf(g_fake.order_replaces, sizeof g_fake.order_replaces, "%.*s", (int)strcspn(rp, "\""), rp); }
        int failing = g_fake.order_fail;
        pthread_mutex_unlock(&g_fake.mu);
        if (failing) {
            reply(r, 500, nh, "application/problem+json", "{\"type\":\"urn:ietf:params:acme:error:serverInternal\",\"detail\":\"down\"}");
            return;
        }
        /* The names asked for, in order. */
        char *s = pay; g_fake.order_names[0] = '\0';
        while ((s = strstr(s, "\"value\":\""))) {
            s += 9; char *e = strchr(s, '"'); if (!e) break;
            if (g_fake.order_names[0]) strcat(g_fake.order_names, ",");
            strncat(g_fake.order_names, s, (size_t)(e - s)); s = e;
        }
        snprintf(g_fake.token, sizeof g_fake.token, "tok%08x", (unsigned)rand());
        g_fake.authz_state = 0; g_fake.order_valid = 0;
        snprintf(loc, sizeof loc, "%sLocation: %s/order/1\r\n", nh, base);
        snprintf(js, sizeof js, "{\"status\":\"pending\",\"authorizations\":[\"%s/authz/0\"],\"finalize\":\"%s/finalize\"}", base, base);
        reply(r, 201, loc, "application/json", js); return;
    }
    if (!strcmp(path, "/authz/0")) {
        char first[256]; snprintf(first, sizeof first, "%s", g_fake.order_names);
        char *c = strchr(first, ','); if (c) *c = '\0';
        const char *st = g_fake.authz_state == 1 ? "valid" : g_fake.authz_state == 2 ? "invalid" : "pending";
        snprintf(js, sizeof js, "{\"status\":\"%s\",\"identifier\":{\"type\":\"dns\",\"value\":\"%s\"},"
                                "\"challenges\":[{\"type\":\"http-01\",\"url\":\"%s/chal/http\",\"token\":\"x\"},"
                                "{\"type\":\"tls-alpn-01\",\"url\":\"%s/chal/0\",\"token\":\"%s\"%s}]}",
                 st, first, base, base, g_fake.token,
                 g_fake.authz_state == 2 ? ",\"error\":{\"detail\":\"the extension did not match\"}" : "");
        reply(r, 200, nh, "application/json", js); return;
    }
    if (!strcmp(path, "/chal/0")) {
        char first[256]; snprintf(first, sizeof first, "%s", g_fake.order_names);
        char *c = strchr(first, ','); if (c) *c = '\0';
        g_fake.validations++;
        g_fake.authz_state = validate(first) ? 1 : 2;
        reply(r, 200, nh, "application/json", "{\"status\":\"processing\"}"); return;
    }
    if (!strcmp(path, "/finalize")) {
        char csr64[4096] = "";
        jsmn_parser p; jsmntok_t t[8]; jsmn_init(&p);
        int n = jsmn_parse(&p, pay, strlen(pay), t, 8);
        jtok(pay, t, n, "csr", csr64, sizeof csr64);
        unsigned char der[3072];
        long dl = ocd_base64url_decode(csr64, strlen(csr64), der, sizeof der);
        mbedtls_x509_csr csr; mbedtls_x509_csr_init(&csr);
        if (g_fake.authz_state != 1 || dl <= 0 || mbedtls_x509_csr_parse_der(&csr, der, (size_t)dl) != 0 ||
            ca_issue(&csr.pk, g_fake.order_names, g_fake.life_s, g_fake.chain, sizeof g_fake.chain) != 0) {
            mbedtls_x509_csr_free(&csr);
            reply(r, 403, nh, "application/problem+json", "{\"type\":\"urn:ietf:params:acme:error:badCSR\"}"); return;
        }
        mbedtls_x509_csr_free(&csr);
        g_fake.order_valid = 1;
        snprintf(js, sizeof js, "{\"status\":\"processing\"}");
        reply(r, 200, nh, "application/json", js); return;
    }
    if (!strcmp(path, "/order/1")) {
        snprintf(js, sizeof js, "{\"status\":\"%s\",\"certificate\":\"%s/cert/1\"}", g_fake.order_valid ? "valid" : "pending", base);
        reply(r, 200, nh, "application/json", js); return;
    }
    if (!strcmp(path, "/cert/1")) { reply(r, 200, nh, "application/pem-certificate-chain", g_fake.chain); return; }
    reply(r, 404, nh, NULL, NULL);
}

/* The hook: a request to CA_BASE is the CA's, or central's under its machine
 * paths; anywhere else, nobody answers. */
static int ca_hook(void *ctx, const ocd_https_req *rq, ocd_https_resp *r, char *err, size_t errcap) {
    (void)ctx;
    size_t bl = strlen(CA_BASE);
    if (strncmp(rq->url, CA_BASE, bl) != 0 || (rq->url[bl] && rq->url[bl] != '/')) {
        snprintf(err, errcap, "nobody at %s", rq->url);
        return -1;
    }
    static char head[8192], body[65536];
    snprintf(head, sizeof head, "%s", rq->head);
    size_t n = rq->body ? rq->body_len : 0;
    if (n >= sizeof body) n = sizeof body - 1;
    if (n) memcpy(body, rq->body, n);
    body[n] = '\0';
    char method[8] = "", path[256] = "";
    sscanf(head, "%7s %255s", method, path);
    if (!strncmp(path, "/v1/workspace/machine/", 22)) central_request(r, path, head, body);
    else acme_request(r, method, path, body);
    return 0;
}

/* --- the tests ------------------------------------------------------------ */

static const char NAME[] = "chat.acme.test";

/* A serial's bytes: `ctx`'s byte first, the rest zero. */
static void serial_bytes(void *ctx, unsigned char *out, size_t n) {
    memset(out, 0, n);
    if (n) out[0] = *(const unsigned char *)ctx;
}

static void test_units(void) {
    /* The challenge certificate: the name, and the extension over this key
     * authorization -- not over another. */
    char *cp = NULL, *kp = NULL;
    CHECK(ocd_acme_challenge_cert(NAME, "tok.thumb", &cp, &kp) == 0 && cp && kp);
    unsigned char der0[4096]; size_t dl0 = 0;
    CHECK(cp && der_of(cp, der0, sizeof der0, &dl0) == 0);
    CHECK(names_raw(der0, dl0, NAME) && has_acme_id(der0, dl0, "tok.thumb"));
    CHECK(!has_acme_id(der0, dl0, "tok.other"));
    free(cp); free(kp);
    /* Its serial is a DER INTEGER a CA's parser accepts: positive and minimal --
     * no leading zero byte, which OpenSSL and Go refuse. The random serial's
     * top byte is built to be 0x40-0x7f, which guarantees both: checked on
     * serials drawn from the bytes that would break it -- a zero byte, a set
     * top bit, every bit set, and the bits just under them. */
    int serials_ok = 1;
    static const unsigned char FIRST[] = { 0x00, 0x80, 0xff, 0x3f };
    for (int i = 0; i < 4; i++) {
        unsigned char first = FIRST[i];
        ocd_acme_set_serial_source(serial_bytes, &first);
        cp = kp = NULL;
        if (ocd_acme_challenge_cert(NAME, "tok.thumb", &cp, &kp) != 0 || der_of(cp, der0, sizeof der0, &dl0) != 0) serials_ok = 0;
        unsigned char *q = der0, *e = der0 + dl0; size_t l = 0;
        if (serials_ok &&
            (mbedtls_asn1_get_tag(&q, e, &l, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) ||   /* certificate */
             mbedtls_asn1_get_tag(&q, e, &l, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) ||   /* tbsCertificate */
             mbedtls_asn1_get_tag(&q, e, &l, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED) ||
             (q += l, 0) ||                                                                          /* version */
             mbedtls_asn1_get_tag(&q, e, &l, MBEDTLS_ASN1_INTEGER) || l != 16 ||                     /* serial */
             (q[0] & 0x80) || (q[0] == 0 && !(q[1] & 0x80)) || (q[0] & 0xc0) != 0x40)) serials_ok = 0;
        free(cp); free(kp);
    }
    ocd_acme_set_serial_source(NULL, NULL);
    CHECK(serials_ok);
    /* The CSR names what it was asked to. */
    uint8_t *der = NULL; size_t dl = 0; char *key = NULL;
    CHECK(ocd_acme_csr("a.acme.test,b.acme.test", &der, &dl, &key) == 0 && der && key);
    mbedtls_x509_csr csr; mbedtls_x509_csr_init(&csr);
    CHECK(der && mbedtls_x509_csr_parse_der(&csr, der, dl) == 0);
    int a = 0, b = 0;
    for (const mbedtls_x509_sequence *s = &csr.subject_alt_names; s; s = s->next) {
        if (s->buf.len == 11 && !memcmp(s->buf.p, "a.acme.test", 11)) a = 1;
        if (s->buf.len == 11 && !memcmp(s->buf.p, "b.acme.test", 11)) b = 1;
    }
    CHECK(a && b);
    mbedtls_x509_csr_free(&csr); free(der); free(key);
    /* An EC key's canonical JWK (RFC 7638 §3.2): members in order, nothing else. */
    mbedtls_pk_context pk;
    CHECK(pk_of_jwk("{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"f83OJ3D2xF1Bg8vub9tLe1gHMzV76e8Tus9uPHvRVEU\","
                    "\"y\":\"x_FEzRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5a0\"}", &pk) == 0);
    char jwk[200];
    CHECK(ocd_jwk_p256(&pk, jwk, sizeof jwk) > 0 &&
          !strcmp(jwk, "{\"crv\":\"P-256\",\"kty\":\"EC\",\"x\":\"f83OJ3D2xF1Bg8vub9tLe1gHMzV76e8Tus9uPHvRVEU\","
                       "\"y\":\"x_FEzRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5a0\"}"));
    /* ...whose thumbprint is SHA-256 of exactly that canonical form (RFC 7638). */
    char th[64], want[64]; uint8_t h[32];
    mbedtls_sha256((const unsigned char *)jwk, strlen(jwk), h, 0);
    ocd_base64url_encode(h, 32, want);
    CHECK(ocd_jwk_thumbprint(&pk, th) == 0 && !strcmp(th, want));
    mbedtls_pk_free(&pk);
    /* Renewal comes at a random moment from 60% to two-thirds of the way through
     * a certificate's life, chosen per certificate; a CA's window likewise. */
    CHECK(ocd_certs_renew_pick(0, 90ull * 86400000ull, 0.0) == 54ull * 86400000ull);
    uint64_t hi = ocd_certs_renew_pick(0, 90ull * 86400000ull, 0.999999);
    CHECK(hi < 60ull * 86400000ull && hi > 59ull * 86400000ull);
    CHECK(ocd_certs_window_pick(1000, 2000, 0.0) == 1000 && ocd_certs_window_pick(1000, 2000, 0.5) == 1500);
    CHECK(ocd_certs_window_pick(1000, 1000, 0.7) == 1000);
    {
        int differ = 0;
        uint64_t first = ocd_certs_renew_pick(0, 7776000000ull, (double)rand() / ((double)RAND_MAX + 1));
        for (int i = 0; i < 100; i++)
            if (ocd_certs_renew_pick(0, 7776000000ull, (double)rand() / ((double)RAND_MAX + 1)) != first) differ = 1;
        CHECK(differ);
    }
    /* Retries: a minute, ten, a hundred, then a day (Let's Encrypt's guide). */
    /* A moved box re-issues when its kept certificate does not name the new address. */
    CHECK(ocd_certs_names_include("acme-new.workspace.openchime.io,acme.workspace.openchime.io", "ACME.workspace.openchime.io") == 1);
    CHECK(ocd_certs_names_include("acme.workspace.openchime.io", "acme-new.workspace.openchime.io") == 0);
    CHECK(ocd_certs_names_include("acme.workspace.openchime.io", "acme.workspace.openchime") == 0);
    CHECK(ocd_certs_names_include(NULL, "acme.workspace.openchime.io") == 0);
    CHECK(ocd_certs_names_include("acme.workspace.openchime.io", "") == 0);
    /* The name a self-hosted box takes from central's certificate: its first, lower-cased. */
    {
        char a[256];
        CHECK(ocd_certs_adopted_name("acme.example.net,old.example.net", a, sizeof a) == 0 && !strcmp(a, "acme.example.net"));
        CHECK(ocd_certs_adopted_name("Acme.Example.NET", a, sizeof a) == 0 && !strcmp(a, "acme.example.net"));
        CHECK(ocd_certs_adopted_name("", a, sizeof a) == -1);
        CHECK(ocd_certs_adopted_name(",old.example.net", a, sizeof a) == -1);
        CHECK(ocd_certs_adopted_name(NULL, a, sizeof a) == -1);
        CHECK(ocd_certs_adopted_name("acme.example.net", a, 4) == -1);
    }
    /* What central's names answer means for the adopted name. */
    CHECK(ocd_certs_name_listed(200, "acme.example.net,old.example.net", "acme.example.net") == OCD_NAME_KEEP);
    CHECK(ocd_certs_name_listed(200, "old.example.net,ACME.example.net", "acme.example.net") == OCD_NAME_KEEP);
    CHECK(ocd_certs_name_listed(200, "new.example.net", "acme.example.net") == OCD_NAME_DROP);
    CHECK(ocd_certs_name_listed(200, "", "acme.example.net") == OCD_NAME_DROP);
    CHECK(ocd_certs_name_listed(404, "", "acme.example.net") == OCD_NAME_DROP);
    CHECK(ocd_certs_name_listed(503, "", "acme.example.net") == OCD_NAME_UNKNOWN);
    CHECK(ocd_certs_name_listed(401, "", "acme.example.net") == OCD_NAME_UNKNOWN);
    CHECK(ocd_certs_name_listed(0, "", "acme.example.net") == OCD_NAME_UNKNOWN);   /* no answer */
    CHECK(ocd_certs_retry_ms(0, 60000, 86400000) == 60000 && ocd_certs_retry_ms(1, 60000, 86400000) == 600000 &&
          ocd_certs_retry_ms(2, 60000, 86400000) == 6000000 && ocd_certs_retry_ms(3, 60000, 86400000) == 86400000 &&
          ocd_certs_retry_ms(9, 60000, 86400000) == 86400000);
    /* ARI's certificate identifier: RFC 9773 §4.1's own example. */
    {
        static const uint8_t aki[] = { 0x69, 0x88, 0x5B, 0x6B, 0x87, 0x46, 0x40, 0x41, 0xE1, 0xB3,
                                       0x7B, 0x84, 0x7B, 0xA0, 0xAE, 0x2C, 0xDE, 0x01, 0xC8, 0xD4 };
        static const uint8_t ser[] = { 0x00, 0x87, 0x65, 0x43, 0x21 };
        char id[OCD_ACME_CERT_ID_MAX];
        CHECK(ocd_acme_cert_id_raw(aki, sizeof aki, ser, sizeof ser, id, sizeof id) == 0 &&
              !strcmp(id, "aYhba4dGQEHhs3uEe6CuLN4ByNQ.AIdlQyE"));
    }
    /* RFC 3339, as ARI writes its windows. */
    {
        uint64_t t = 0;
        CHECK(ocd_rfc3339_ms("2025-01-02T04:00:00Z", &t) == 0 && t == 1735790400000ull);
        CHECK(ocd_rfc3339_ms("2025-01-02T04:00:00.250Z", &t) == 0 && t == 1735790400250ull);
        CHECK(ocd_rfc3339_ms("2025-01-02T06:00:00+02:00", &t) == 0 && t == 1735790400000ull);
        CHECK(ocd_rfc3339_ms("2025-01-02 04:00:00", &t) == -1 && ocd_rfc3339_ms("2025-13-02T04:00:00Z", &t) == -1);
    }
}

/* No challenge pending: an ACME handshake is refused, and everyone else is
 * shown the ordinary certificate, never a challenge one. */
static void test_listener_choice(void) {
    CHECK(acme_refused(NAME));
    char *cp = NULL, *kp = NULL;
    CHECK(ocd_acme_challenge_cert(NAME, "t.k", &cp, &kp) == 0);
    CHECK(ocn_tls_server_set_challenge(&g_srv, NAME, cp, strlen(cp), kp, strlen(kp)) == 0);
    unsigned char der[4096]; size_t dl = 0;
    CHECK(acme_view(NAME, der, sizeof der, &dl) == ACME_SHOWN && names_raw(der, dl, NAME) && has_acme_id(der, dl, "t.k"));
    CHECK(acme_refused("other.acme.test"));                                  /* only the name asked */
    dl = 0;
    CHECK(probe(OCW_ALPN_PROTO, NAME, 0, der, &dl) == 0 && dl && !has_acme_id(der, dl, "t.k"));
    CHECK(ocn_tls_server_set_challenge(&g_srv, NAME, NULL, 0, NULL, 0) == 0);
    CHECK(acme_refused(NAME));                /* removed */
    free(cp); free(kp);
}

static char g_kept_key[2048], g_kept_url[512];
static int g_kept_accounts;
static void keep_account(void *ctx, const char *key_pem, const char *url) {
    (void)ctx; g_kept_accounts++;
    snprintf(g_kept_key, sizeof g_kept_key, "%s", key_pem); snprintf(g_kept_url, sizeof g_kept_url, "%s", url);
}

static void test_issue(void) {
    const char *dir = CA_BASE "/dir";
    ocd_acme_opts o; memset(&o, 0, sizeof o);
    o.directory = dir; o.names = NAME; o.tls = &g_srv; o.store_account = keep_account; o.poll_ms = 20;
    g_fake.life_s = 3600; g_fake.bad_nonce_once = 1;
    ocd_cert_issued got; char err[512] = "";
    ocd_acme_fail why = OCD_ACME_FAIL_OTHER;
    o.fail = &why;
    int rc = ocd_acme_issue(&o, &got, err, sizeof err);
    if (rc) printf("  acme: %s\n", err);
    CHECK(rc == 0 && why == OCD_ACME_FAIL_NONE);
    CHECK(g_kept_accounts == 1 && g_kept_url[0]);                  /* kept, once, through a badNonce */
    CHECK(g_fake.bad_sigs == 0 && g_fake.wrong_urls == 0 && g_fake.reused_nonces == 0);
    if (rc != 0) return;
    CHECK(got.not_after_ms > got.not_before_ms);
    /* Presented: a client that trusts only the test root verifies it by name. */
    CHECK(probe(NULL, NAME, 1, NULL, NULL) != 0);                  /* the self-signed one, before */
    CHECK(ocn_tls_server_use(&g_srv, got.chain_pem, strlen(got.chain_pem), got.key_pem, strlen(got.key_pem)) == 0);
    CHECK(probe(NULL, NAME, 1, NULL, NULL) == 0);
    CHECK(probe(NULL, "wrong.acme.test", 1, NULL, NULL) != 0);     /* ...for its name only */
    CHECK(acme_refused(NAME));      /* and the challenge is gone */
    ocd_cert_issued_free(&got);

    /* Again, with the kept account: no new one is made. */
    o.account_key_pem = g_kept_key; o.account_url = g_kept_url;
    int made = g_fake.accounts_made;
    CHECK(ocd_acme_issue(&o, &got, err, sizeof err) == 0);
    CHECK(g_fake.accounts_made == made && g_kept_accounts == 1);
    ocd_cert_issued_free(&got);

    /* A failed validation: an error saying so, nothing issued. */
    g_fake.validate_wrong = 1;
    err[0] = '\0';
    CHECK(ocd_acme_issue(&o, &got, err, sizeof err) != 0);
    CHECK(why == OCD_ACME_FAIL_VALIDATION && err[0]);              /* said, and said why */
    CHECK(acme_refused(NAME));      /* and the challenge was taken down */
    g_fake.validate_wrong = 0;
}

/* The worker: obtains a certificate, presents it, renews it when due, and a
 * connection made before a renewal keeps working through it. */
static int g_cert_stores;
static char g_stored_chain[8192];
static void keep_cert(void *ctx, const ocd_cert_issued *c) {
    (void)ctx; __atomic_add_fetch(&g_cert_stores, 1, __ATOMIC_ACQ_REL);
    snprintf(g_stored_chain, sizeof g_stored_chain, "%s", c->chain_pem);
}

static void test_worker(void) {
    const char *dir = CA_BASE "/dir";
    /* A life of fifty seconds after the minute's backdate: renewed from five to
     * thirteen seconds after it is issued, while every certificate is still
     * valid on the real clock a client verifies it by. */
    g_fake.life_s = 50;
    ocd_certs_opts o; memset(&o, 0, sizeof o);
    o.source = OCD_CERTS_ACME; o.tls = &g_srv; o.directory = dir; o.names = NAME;
    o.account_key_pem = g_kept_key; o.account_url = g_kept_url;
    o.store_cert = keep_cert; o.retry_ms = 200; o.poll_ms = 20;
    g_cert_stores = 0;
    ocd_certs *w = ocd_certs_new(&o);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t t = wall_ms();
    uint64_t due = step_at(w, t);
    int got = 0;
    ocd_certs_status(w, &got, NULL, NULL, 0);
    CHECK(got == 1 && g_cert_stores == 1);
    CHECK(due >= t + 5000 && due <= t + 14000);                  /* the renewal, drawn from its window */
    CHECK(step_at(w, due - 1) == due);                           /* and not before it */
    ocd_certs_status(w, &got, NULL, NULL, 0);
    CHECK(got == 1);
    /* A connection up before a renewal, and the certificate it was given. */
    srv_pair p;
    ocn_tls_client cli; ocn_tls_conn c;
    CHECK(pair_open(&p) == 0 && ocn_tls_client_init_ca(&cli) == 0);
    CHECK(ocn_tls_conn_init(&c, &cli.conf, p.cfd) == 0 && ocn_tls_conn_set_hostname(&c, NAME) == 0 &&
          pair_handshake(&p, &c) == 0);
    unsigned char before[32];
    CHECK(ocn_tls_peer_fingerprint(&c, before) == 0);
    /* Two renewals, each at the moment the worker named. */
    for (int i = 0; i < 2; i++) {
        t = due;
        due = step_at(w, t);
        CHECK(due > t);
    }
    ocd_certs_status(w, &got, NULL, NULL, 0);
    CHECK(got == 3 && g_cert_stores == 3);                         /* renewed since the connection */
    unsigned char after[32];
    CHECK(ocn_tls_server_fingerprint(&g_srv, after) == 0 && memcmp(before, after, 32) != 0);
    size_t n = 0; char echo[8] = "";
    CHECK(ocn_tls_write(&c, "ping", 4, &n) == OCN_TLS_OK && n == 4);
    for (int i = 0; i < PAIR_STEPS; i++) {
        pair_serve(&p);
        ocn_tls_status st = ocn_tls_read(&c, echo, sizeof echo, &n);
        if (st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) break;
        n = 0;
    }
    CHECK(n == 4 && !memcmp(echo, "ping", 4));                     /* the old connection still works */
    CHECK(probe(NULL, NAME, 1, NULL, NULL) == 0);                  /* and a new one gets the new certificate */
    ocn_tls_conn_free(&c); ocn_tls_client_free(&cli); pair_close(&p);
    ocd_certs_stop(w);
    g_test_clock_ms = 0;
}

/* What the worker raised and cleared (REQ-263), in order: the key, and the
 * message or "" for a clear. */
static struct { char key[32]; char msg[OCW_MAX_ALERT_MESSAGE + 1]; int raise; } g_alerts[256];
static int g_n_alerts;
static void record_alert(void *ctx, const char *key, const char *message) {
    (void)ctx;
    if (g_n_alerts < 256) {
        snprintf(g_alerts[g_n_alerts].key, sizeof g_alerts[0].key, "%s", key);
        snprintf(g_alerts[g_n_alerts].msg, sizeof g_alerts[0].msg, "%s", message ? message : "");
        g_alerts[g_n_alerts].raise = message != NULL;
        g_n_alerts++;
    }
}
static void alerts_reset(void) { g_n_alerts = 0; }
/* The index of the first raise (1) or clear (0) of `key` at or after `from`, or
 * -1. The key is the alert's kind; a raise always says something, in words for
 * a person, which are not read here. */
static int alert_at(const char *key, int raise, int from) {
    for (int i = from < 0 ? 0 : from; i < g_n_alerts; i++)
        if (!strcmp(g_alerts[i].key, key) && g_alerts[i].raise == raise && (!raise || g_alerts[i].msg[0]))
            return i;
    return -1;
}

/* The first chain kept, for what ARI and a replacement name. */
static char g_first_chain[8192];
static int g_first_kept;
static void keep_first(void *ctx, const ocd_cert_issued *c) {
    (void)ctx;
    if (!g_first_kept) {
        snprintf(g_first_chain, sizeof g_first_chain, "%s", c->chain_pem);
        g_first_kept = 1;
    }
}

static ocd_certs *worker_on(const char *dir, int life_s) {
    ocd_certs_opts o; memset(&o, 0, sizeof o);
    o.source = OCD_CERTS_ACME; o.tls = &g_srv; o.directory = dir; o.names = NAME;
    o.account_key_pem = g_kept_key; o.account_url = g_kept_url;
    o.store_cert = keep_first; o.retry_ms = 200; o.poll_ms = 20; o.check_ms = 100; o.ari_check_ms = 100;
    o.alert = record_alert;
    alerts_reset();
    g_fake.n_orders = 0;                                          /* this worker's orders, from the first */
    g_fake.life_s = life_s;
    g_first_kept = 0;
    return ocd_certs_new(&o);
}

static int obtained(ocd_certs *w) { int n = 0; ocd_certs_status(w, &n, NULL, NULL, 0); return n; }

/* ARI (RFC 9773): the CA's window rules. One already open means now -- a
 * certificate with an hour to run is replaced at once, the replacement naming
 * it -- and one set later holds a renewal the daemon's own window would have
 * made. */
static void test_worker_ari(void) {
    const char *dir = CA_BASE "/dir";
    g_ca_backdate_s = 0;
    /* Open now: renewed at once, though its own moment is forty minutes off. */
    uint64_t t = wall_ms();
    g_fake.ari = 1; g_fake.ari_open_once = 1; g_fake.ari_asked = 0; g_fake.ari_retry_s = 0;
    g_fake.ari_start_ms = t + 3600000; g_fake.ari_end_ms = t + 7200000;
    ocd_certs *w = worker_on(dir, 3600);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t due = step_at(w, t);
    CHECK(obtained(w) == 2);
    CHECK(due == t + 100);                                        /* the next look: ARI's, as asked */
    char id[OCD_ACME_CERT_ID_MAX];
    CHECK(g_first_kept && ocd_acme_cert_id(g_first_chain, id, sizeof id) == 0);
    CHECK(g_fake.ari_asked >= 1 && strcmp(g_fake.order_replaces, id) == 0);   /* the replacement names the replaced */
    {   /* ...and the identifier is the certificate's own: its authority key and serial. */
        mbedtls_x509_crt crt; mbedtls_x509_crt_init(&crt);
        CHECK(mbedtls_x509_crt_parse(&crt, (const unsigned char *)g_first_chain, strlen(g_first_chain) + 1) >= 0);
        char want[OCD_ACME_CERT_ID_MAX];
        CHECK(crt.authority_key_id.keyIdentifier.len == 20 &&
              ocd_acme_cert_id_raw(crt.authority_key_id.keyIdentifier.p, 20, crt.serial.p, crt.serial.len, want,
                                  sizeof want) == 0 && strcmp(want, id) == 0);
        mbedtls_x509_crt_free(&crt);
    }
    /* The replacement is not due: the worker asks the CA about it twice more,
     * each answer a window an hour off, and orders nothing. */
    int asks = g_fake.ari_asked;
    for (int i = 0; i < 2; i++) { t = due; due = step_at(w, t); }
    CHECK(g_fake.ari_asked == asks + 2);
    CHECK(obtained(w) == 2 && g_fake.n_orders == 2);
    ocd_certs_stop(w);
    /* An owner or admin was told the CA asked (REQ-263), and told again when
     * the replacement answered it. */
    int asked = alert_at(OCD_CERTS_ALERT_REPLACE, 1, 0);
    CHECK(asked >= 0 && alert_at(OCD_CERTS_ALERT_REPLACE, 0, asked) > asked);

    /* Later: a two-second life would renew within 1.3 s; the CA's window,
     * three seconds on, holds it -- the second order comes inside the window
     * the CA gave, which is the clock ARI's times are in. */
    uint64_t t0 = wall_ms();
    g_fake.ari_open_once = 0; g_fake.ari_asked = 0;
    g_fake.ari_start_ms = t0 + 3000; g_fake.ari_end_ms = g_fake.ari_start_ms + 400;
    uint64_t start = g_fake.ari_start_ms, end = g_fake.ari_end_ms;
    w = worker_on(dir, 2);
    CHECK(w != NULL);
    if (!w) { g_test_clock_ms = 0; return; }
    t = t0;
    due = step_at(w, t);
    CHECK(obtained(w) == 1);
    CHECK(g_fake.ari_asked >= 1);                                 /* the CA's window is the worker's */
    /* Past its own window (1.2 s on), a moment short of the CA's: held. */
    for (int k = 0; k < 64 && due < start - 1; k++) { t = due; due = step_at(w, t); }
    due = step_at(w, start - 1);
    CHECK(g_fake.n_orders == 1);
    /* Through the CA's window: renewed at the moment drawn from it. */
    for (int k = 0; k < 64 && obtained(w) < 2; k++) { t = due; due = step_at(w, t); }
    CHECK(obtained(w) == 2);
    ocd_certs_stop(w);
    g_test_clock_ms = 0;
    CHECK(g_fake.n_orders >= 2 && g_fake.order_ms[1] >= start);   /* held until the window opened */
    CHECK(g_fake.n_orders >= 2 && g_fake.order_ms[1] <= end);     /* and renewed in it */
    CHECK(g_fake.ari_asked >= 1);
    /* A certificate within a week of expiry, not renewed, is raised -- once for
     * its day, not at every look -- and its renewal clears it. */
    int near = alert_at(OCD_CERTS_ALERT_EXPIRING, 1, 0);
    int cleared = alert_at(OCD_CERTS_ALERT_EXPIRING, 0, near);
    CHECK(near >= 0 && cleared > near);
    int again = alert_at(OCD_CERTS_ALERT_EXPIRING, 1, near + 1);
    CHECK(again < 0 || again > cleared);
    g_fake.ari = 0;
    g_ca_backdate_s = 60;
}

/* A CA that fails every order is asked again after the base wait, ten times
 * it, a hundred times it, then at the ceiling -- not a doubling. */
static void test_worker_retries(void) {
    const char *dir = CA_BASE "/dir";
    g_fake.order_fail = 1; g_fake.n_orders = 0;
    ocd_certs_opts o; memset(&o, 0, sizeof o);
    o.source = OCD_CERTS_ACME; o.tls = &g_srv; o.directory = dir; o.names = NAME;
    o.account_key_pem = g_kept_key; o.account_url = g_kept_url;
    o.retry_ms = 20; o.retry_max_ms = 400; o.poll_ms = 20;
    o.alert = record_alert;
    alerts_reset();
    ocd_certs *w = ocd_certs_new(&o);
    CHECK(w != NULL);
    if (!w) return;
    uint64_t t = wall_ms(), due = step_at(w, t);
    for (int k = 0; k < 4; k++) { t = due; due = step_at(w, t); }
    ocd_certs_stop(w);
    g_test_clock_ms = 0;
    int n = g_fake.n_orders;
    uint64_t *at = g_fake.order_ms;
    g_fake.order_fail = 0;
    CHECK(n == 5);
    /* Each failure is raised, in words a person can act on, under one key --
     * one entry, however many times (REQ-263). Never obtained, never cleared. */
    int f1 = alert_at(OCD_CERTS_ALERT_OBTAIN, 1, 0);
    CHECK(f1 >= 0 && alert_at(OCD_CERTS_ALERT_OBTAIN, 1, f1 + 1) > f1);
    CHECK(alert_at(OCD_CERTS_ALERT_OBTAIN, 0, 0) < 0);
    if (n < 5) return;
    CHECK(at[1] - at[0] == 20);
    CHECK(at[2] - at[1] == 200);                                  /* ten times, not twice */
    CHECK(at[3] - at[2] == 400 && at[4] - at[3] == 400);          /* the ceiling (a hundred times is over it) */
}

static void test_central(void) {
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    snprintf(g_fake.central_aud, sizeof g_fake.central_aud, "%s", aud);
    snprintf(g_fake.central_pub, sizeof g_fake.central_pub, "%s", pk);
    const char *url = CA_BASE;
    ocd_cert_issued got; int retry = 0, final = 0; char err[256] = "";
    /* Still working on it: asked to come back. */
    g_fake.central_pending = 1;
    CHECK(ocd_central_issue(url, aud, pk, &got, &retry, &final, err, sizeof err) == 1 && retry > 0);
    /* Then the certificate, for the names central says. */
    CHECK(ocd_central_issue(url, aud, pk, &got, &retry, &final, err, sizeof err) == 0);
    CHECK(got.names && !strcmp(got.names, "acme.workspace.test") && got.chain_pem);
    CHECK(g_fake.central_bad_sigs == 0);
    ocd_cert_issued_free(&got);
    /* Refused for good: not retried. */
    g_fake.central_refuse = 1;
    CHECK(ocd_central_issue(url, aud, pk, &got, &retry, &final, err, sizeof err) == -1 && final);
    g_fake.central_refuse = 0;
    /* A request signed with another key is refused by central. */
    char pk2[1024], aud2[128];
    CHECK(ocd_enroll_generate(pk2, sizeof pk2, aud2, sizeof aud2) == 0);
    int bad = g_fake.central_bad_sigs;
    CHECK(ocd_central_issue(url, aud, pk2, &got, &retry, &final, err, sizeof err) == -1);
    CHECK(g_fake.central_bad_sigs > bad);
    /* The names alone, as the two-hourly check asks for them: listed, none, and a 404. */
    char names[256]; int status = 0;
    CHECK(ocd_central_names(url, aud, pk, names, sizeof names, &status, err, sizeof err) == 0 && status == 200 &&
          !strcmp(names, "acme.workspace.test"));
    g_fake.central_names = "new.workspace.test,acme.workspace.test";
    CHECK(ocd_central_names(url, aud, pk, names, sizeof names, &status, err, sizeof err) == 0 && status == 200 &&
          ocd_certs_name_listed(status, names, "acme.workspace.test") == OCD_NAME_KEEP);
    g_fake.central_names = NULL;
    g_fake.central_names_status = 404;
    CHECK(ocd_central_names(url, aud, pk, names, sizeof names, &status, err, sizeof err) == 0 && status == 404 &&
          !names[0] && ocd_certs_name_listed(status, names, "acme.workspace.test") == OCD_NAME_DROP);
    g_fake.central_names_status = 503;
    CHECK(ocd_central_names(url, aud, pk, names, sizeof names, &status, err, sizeof err) == 0 && status == 503 &&
          ocd_certs_name_listed(status, names, "acme.workspace.test") == OCD_NAME_UNKNOWN);
    g_fake.central_names_status = 0;
    /* No answer at all: nowhere to connect. */
    CHECK(ocd_central_names("https://nowhere.test", aud, pk, names, sizeof names, &status, err, sizeof err) == -1 &&
          status == 0);
}

int run_acme_tests(void) {
    printf("test_acme: ACME TLS-ALPN-01 against a fake CA, the listener's certificate choice, renewal and swap, certificates through central\n");
    srand(4561);
    memset(&g_fake, 0, sizeof g_fake);
    g_ca_backdate_s = 60; g_test_clock_ms = 0;
    g_kept_key[0] = g_kept_url[0] = '\0'; g_kept_accounts = 0;
    g_cert_stores = 0; g_stored_chain[0] = '\0';
    g_first_chain[0] = '\0'; g_first_kept = 0;
    CHECK(oc_test_mkdtemp("acme", g_dir, sizeof g_dir) == 0);
    CHECK(ca_init() == 0);
    CHECK(ocn_tls_set_extra_ca(g_ca.path) == 0);
    oc_test_path(g_cert_path, sizeof g_cert_path, g_dir, "cert.pem");
    oc_test_path(g_key_path, sizeof g_key_path, g_dir, "key.pem");
    CHECK(ocn_tls_server_init(&g_srv, g_cert_path, g_key_path) == 0);
    pthread_mutex_init(&g_fake.mu, NULL);
    ocd_https_seam_set_hook(ca_hook, NULL);

    test_units();
    test_listener_choice();
    test_issue();
    test_worker();
    test_worker_ari();
    test_worker_retries();
    test_central();

    ocd_https_seam_set_hook(NULL, NULL);
    ocn_tls_server_free(&g_srv);
    ocn_tls_set_extra_ca(NULL);
    if (g_fake.have_acct) mbedtls_pk_free(&g_fake.acct);
    pthread_mutex_destroy(&g_fake.mu);
    mbedtls_pk_free(&g_ca.key); mbedtls_ctr_drbg_free(&g_ca.rng); mbedtls_entropy_free(&g_ca.ent);
    oc_test_rmtree(g_dir);
    return failures;
}
