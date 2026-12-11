/* The TLS wrapper (libs/ocnet/src/ocn/tls.c), both ends on this thread: a
 * client and a server over a socket pair, each stepped in turn until neither
 * can go on, with committed keys and certificates (testpki.h). Checks a pinned
 * handshake and a byte round trip through it, session resumption and a
 * restarted server's new ticket key, a wrong pin refused, the name sent as SNI
 * without replacing the pin, the ALPN demux, the built-in CA roots, the extra
 * roots of OPENCHIME_EXTRA_CA, and an IP literal as the expected name. */

#include "ocn/tls.h"
#include "ocw/protocol.h"
#include "ocd/config.h"
#include "check.h"
#include "testenv.h"
#include "testpki.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <mbedtls/sha256.h>
#include <mbedtls/x509_crt.h>

/* The suite's files: the committed certificates and keys, written where the
 * code reads them. */
static char g_dir[256];
static char g_self_cert[300], g_self_key[300];          /* a daemon's own, self-signed */
static char g_root[300];                                 /* the private root */
static char g_lh_key[300], g_lh_cert[300], g_lh_ip_cert[300];   /* localhost, issued by it */

/* --- two ends on one thread ------------------------------------------------------ */

/* A connected pair of non-blocking sockets. 0 or -1. */
static int pair_open(int fds[2]) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -1;
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(fds[i], F_GETFL, 0);
        if (fl < 0 || fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) != 0) return -1;
    }
    return 0;
}

static int unread(int fd) {
    int n = 0;
    return ioctl(fd, FIONREAD, &n) == 0 ? n : 0;
}

static int wants(ocn_tls_status st) { return st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE; }

/* Whether a side still handshaking has something to go on with: bytes from
 * its peer waiting on its socket. */
static int can_go_on(ocn_tls_status st, int fd) { return wants(st) && unread(fd) > 0; }

/* Both handshakes, a step each in turn, until neither can go on: each has
 * finished or failed, or waits for bytes its peer will not send. The client's
 * result; the server's in *srv_st. */
static ocn_tls_status handshake_both(ocn_tls_conn *cli, ocn_tls_conn *srv, ocn_tls_status *srv_st) {
    ocn_tls_status cs = OCN_TLS_WANT_READ, ss = OCN_TLS_WANT_READ;
    for (int first = 1;; first = 0) {
        if (first || can_go_on(cs, cli->fd)) cs = ocn_tls_handshake(cli);
        if (can_go_on(ss, srv->fd)) ss = ocn_tls_handshake(srv);
        if (!can_go_on(cs, cli->fd) && !can_go_on(ss, srv->fd)) break;
    }
    if (srv_st) *srv_st = ss;
    return cs;
}

/* Read what has arrived: the bytes on the socket, and a ticket record before
 * them, which reading takes in. OCN_TLS_OK with *n set, or the read's status. */
static ocn_tls_status read_arrived(ocn_tls_conn *c, void *buf, size_t cap, size_t *n) {
    for (;;) {
        *n = 0;
        ocn_tls_status st = ocn_tls_read(c, buf, cap, n);
        if (st == OCN_TLS_WANT_READ && unread(c->fd) > 0) continue;
        return st;
    }
}

/* `msg` from the client to the server, and back: each end reads what the other
 * wrote. 0 when it came back whole. */
static int echo(ocn_tls_conn *cli, ocn_tls_conn *srv, const char *msg) {
    size_t len = strlen(msg), n = 0;
    char got[128];
    if (ocn_tls_write(cli, msg, len, &n) != OCN_TLS_OK || n != len) return -1;
    if (read_arrived(srv, got, sizeof got, &n) != OCN_TLS_OK || n != len) return -1;
    if (ocn_tls_write(srv, got, n, &n) != OCN_TLS_OK || n != len) return -1;
    if (read_arrived(cli, got, sizeof got, &n) != OCN_TLS_OK || n != len) return -1;
    return memcmp(got, msg, len) == 0 ? 0 : -1;
}

/* SHA-256 of a PEM certificate's DER: the fingerprint a pin is. 0 or -1. */
static int pem_fingerprint(const char *pem, uint8_t out[OCN_TLS_FINGERPRINT_LEN]) {
    mbedtls_x509_crt c;
    mbedtls_x509_crt_init(&c);
    int rc = mbedtls_x509_crt_parse(&c, (const unsigned char *)pem, strlen(pem) + 1) == 0 &&
             mbedtls_sha256(c.raw.p, c.raw.len, out, 0) == 0 ? 0 : -1;
    mbedtls_x509_crt_free(&c);
    return rc;
}

/* A server over the daemon's committed self-signed certificate. Its
 * fingerprint is the committed certificate's, so none was generated. */
static int self_server(ocn_tls_server *srv) {
    uint8_t want[OCN_TLS_FINGERPRINT_LEN], got[OCN_TLS_FINGERPRINT_LEN];
    if (ocn_tls_server_init(srv, g_self_cert, g_self_key) != 0) return -1;
    return pem_fingerprint(testpki_self_cert(), want) == 0 && ocn_tls_server_fingerprint(srv, got) == 0 &&
           memcmp(want, got, sizeof want) == 0 ? 0 : -1;
}

/* One connection: a client over `cconf`, a server over `sconf`, on a fresh
 * socket pair. Set up both ends; the caller handshakes. 0 or -1. */
typedef struct { int fds[2]; ocn_tls_conn cli, srv; } duo;

static int duo_open(duo *d, mbedtls_ssl_config *cconf, mbedtls_ssl_config *sconf) {
    if (pair_open(d->fds) != 0) return -1;
    if (ocn_tls_conn_init(&d->cli, cconf, d->fds[0]) != 0) { close(d->fds[0]); close(d->fds[1]); return -1; }
    if (ocn_tls_conn_init(&d->srv, sconf, d->fds[1]) != 0) {
        ocn_tls_conn_free(&d->cli); close(d->fds[0]); close(d->fds[1]); return -1;
    }
    return 0;
}

static void duo_close(duo *d) {
    ocn_tls_conn_free(&d->cli);
    ocn_tls_conn_free(&d->srv);
    close(d->fds[0]);
    close(d->fds[1]);
}

/* --- the tests --------------------------------------------------------------------- */

static void test_tls_handshake_and_echo(void) {
    ocn_tls_server srv;
    CHECK(self_server(&srv) == 0);
    uint8_t srv_fp[OCN_TLS_FINGERPRINT_LEN];
    CHECK(ocn_tls_server_fingerprint(&srv, srv_fp) == 0);

    /* The client pins the server's fingerprint. */
    ocn_tls_client cli;
    CHECK(ocn_tls_client_init(&cli, srv_fp) == 0);
    duo d;
    CHECK(duo_open(&d, &cli.conf, &srv.conf) == 0);
    ocn_tls_status sst;
    CHECK(handshake_both(&d.cli, &d.srv, &sst) == OCN_TLS_OK);
    CHECK(sst == OCN_TLS_OK);

    /* The pinned peer cert is exactly the server's cert. */
    uint8_t peer_fp[OCN_TLS_FINGERPRINT_LEN];
    CHECK(ocn_tls_peer_fingerprint(&d.cli, peer_fp) == 0);
    CHECK(memcmp(peer_fp, srv_fp, sizeof peer_fp) == 0);

    /* Both sides negotiated the binary-protocol ALPN (443 demux, PROTOCOL.md §1). */
    const char *alpn = ocn_tls_alpn_selected(&d.cli);
    CHECK(alpn != NULL && strcmp(alpn, OCW_ALPN_PROTO) == 0);

    /* Round-trip a message through the tunnel. */
    CHECK(echo(&d.cli, &d.srv, "ping openchime") == 0);

    duo_close(&d);
    ocn_tls_client_free(&cli);
    ocn_tls_server_free(&srv);
}

/* One pinned client connection: handshake, and a message round trip (which is
 * when a TLS 1.3 client hears its ticket). `sess` is offered and keeps what
 * the server gives. 0 when both went through. */
static int resume_round_trip(ocn_tls_server *srv, const uint8_t *pin, ocn_tls_session *sess) {
    ocn_tls_client cli;
    if (ocn_tls_client_init(&cli, pin) != 0) return -1;
    duo d;
    if (duo_open(&d, &cli.conf, &srv->conf) != 0) { ocn_tls_client_free(&cli); return -1; }
    ocn_tls_status sst;
    int ok = ocn_tls_conn_resume(&d.cli, sess) == 0 && handshake_both(&d.cli, &d.srv, &sst) == OCN_TLS_OK &&
             sst == OCN_TLS_OK && echo(&d.cli, &d.srv, "again") == 0;
    duo_close(&d);
    ocn_tls_client_free(&cli);
    return ok ? 0 : -1;
}

/* Session resumption (ARCH-22): the first connection is a full handshake and
 * leaves the client a ticket; the second offers it and the server resumes the
 * session; a server that has restarted -- a new ticket key -- cannot open the
 * ticket and does a full handshake instead, which still succeeds. */
static void test_tls_resumption(void) {
    ocn_tls_server srv;
    CHECK(self_server(&srv) == 0);
    uint8_t fp[OCN_TLS_FINGERPRINT_LEN];
    CHECK(ocn_tls_server_fingerprint(&srv, fp) == 0);
    ocn_tls_session sess;
    ocn_tls_session_init(&sess);

    for (int round = 0; round < 2; round++) {
        CHECK(resume_round_trip(&srv, fp, &sess) == 0);
        CHECK(sess.have);                                   /* a ticket, each time */
        CHECK(__atomic_load_n(&srv.resumed, __ATOMIC_RELAXED) == (unsigned long)round);
    }
    ocn_tls_server_free(&srv);

    /* Restarted: same certificate, new ticket key. */
    CHECK(self_server(&srv) == 0);
    {
        uint8_t fp2[OCN_TLS_FINGERPRINT_LEN];
        CHECK(ocn_tls_server_fingerprint(&srv, fp2) == 0);
        CHECK(memcmp(fp, fp2, sizeof fp) == 0);
        CHECK(resume_round_trip(&srv, fp2, &sess) == 0);
        CHECK(__atomic_load_n(&srv.resumed, __ATOMIC_RELAXED) == 0);
    }
    ocn_tls_session_free(&sess);
    ocn_tls_server_free(&srv);
}

/* A verifying client's judgement over a resumed session: the server's
 * certificate is self-signed, so no root vouches for it on the full handshake,
 * and the resumed one -- which checks no certificate -- says the same, rather
 * than the clear result a resumption leaves (a trust the person gave by hand
 * would otherwise be dropped as no longer needed). */
static void test_tls_resumed_not_ca_trusted(void) {
    ocn_tls_server srv;
    CHECK(self_server(&srv) == 0);
    ocn_tls_session sess;
    ocn_tls_session_init(&sess);
    unsigned long resumed0 = __atomic_load_n(&srv.resumed, __ATOMIC_RELAXED);
    for (int round = 0; round < 2; round++) {
        ocn_tls_client cli;
        CHECK(ocn_tls_client_init_verify(&cli, NULL) == 0);
        duo d;
        CHECK(duo_open(&d, &cli.conf, &srv.conf) == 0);
        ocn_tls_conn_defer_verify(&d.cli);
        ocn_tls_status sst;
        CHECK(ocn_tls_conn_resume(&d.cli, &sess) == 0 && handshake_both(&d.cli, &d.srv, &sst) == OCN_TLS_OK &&
              echo(&d.cli, &d.srv, "again") == 0);
        CHECK(ocn_tls_conn_ca_trusted(&d.cli) == 0);         /* contract: not trusted, full or resumed */
        duo_close(&d);
        ocn_tls_client_free(&cli);
    }
    CHECK(__atomic_load_n(&srv.resumed, __ATOMIC_RELAXED) == resumed0 + 1);   /* the second was resumed */
    ocn_tls_session_free(&sess);
    ocn_tls_server_free(&srv);
}

/* A wrong pin must make the handshake fail (no silent trust). */
static void test_tls_pin_mismatch(void) {
    ocn_tls_server srv;
    CHECK(self_server(&srv) == 0);
    uint8_t bogus[OCN_TLS_FINGERPRINT_LEN];
    memset(bogus, 0xEE, sizeof bogus);           /* not the server's fingerprint */
    ocn_tls_client cli;
    CHECK(ocn_tls_client_init(&cli, bogus) == 0);
    duo d;
    CHECK(duo_open(&d, &cli.conf, &srv.conf) == 0);
    CHECK(handshake_both(&d.cli, &d.srv, NULL) == OCN_TLS_ERROR); /* pin mismatch rejects */
    CHECK(ocn_tls_conn_cert_rejected(&d.cli));   /* a certificate refused, not a transport failure */
    duo_close(&d);
    ocn_tls_client_free(&cli);
    ocn_tls_server_free(&srv);
}

/* What the client named in its handshake, as the server saw it. */
static char g_seen_sni[256];
static int seen_sni_cb(void *ctx, mbedtls_ssl_context *ssl, const unsigned char *name, size_t len) {
    (void)ctx; (void)ssl;
    if (len >= sizeof g_seen_sni) len = sizeof g_seen_sni - 1;
    memcpy(g_seen_sni, name, len);
    g_seen_sni[len] = '\0';
    return 0;
}

/* One handshake against the self-signed server, the client naming `sni` (NULL =
 * none), pinning its fingerprint (wrong if `wrong_pin`), or nothing on first use.
 * Returns the client's result. */
static ocn_tls_status handshake_naming(const char *sni, int wrong_pin, int first_use) {
    ocn_tls_server srv;
    CHECK(self_server(&srv) == 0);
    g_seen_sni[0] = '\0';
    mbedtls_ssl_conf_sni(&srv.conf, seen_sni_cb, NULL);
    uint8_t fp[OCN_TLS_FINGERPRINT_LEN];
    CHECK(ocn_tls_server_fingerprint(&srv, fp) == 0);
    if (wrong_pin) fp[0] ^= 0xFF;

    ocn_tls_client cli;
    CHECK(ocn_tls_client_init(&cli, first_use ? NULL : fp) == 0);
    duo d;
    CHECK(duo_open(&d, &cli.conf, &srv.conf) == 0);
    if (sni) CHECK(ocn_tls_conn_set_hostname(&d.cli, sni) == 0);
    ocn_tls_status st = handshake_both(&d.cli, &d.srv, NULL);
    duo_close(&d);
    ocn_tls_client_free(&cli);
    ocn_tls_server_free(&srv);
    return st;
}

/* The client names the workspace in its handshake, and trust is STILL the pin, not
 * the name: the daemon's self-signed certificate carries no such name, and that
 * must not turn every pinned workspace into "certificate changed". */
static void test_tls_sni_does_not_replace_the_pin(void) {
    /* A name the certificate does not carry: pinned, it completes... */
    CHECK(handshake_naming("acme.workspace.openchime.test", 0, 0) == OCN_TLS_OK);
    CHECK(strcmp(g_seen_sni, "acme.workspace.openchime.test") == 0);
    /* ...on first use too, before there is a pin... */
    CHECK(handshake_naming("acme.workspace.openchime.test", 0, 1) == OCN_TLS_OK);
    /* ...and a WRONG pin still fails, name or no name. */
    CHECK(handshake_naming("acme.workspace.openchime.test", 1, 0) == OCN_TLS_ERROR);
    CHECK(handshake_naming(NULL, 1, 0) == OCN_TLS_ERROR);
    /* No name given, none sent. */
    CHECK(handshake_naming(NULL, 0, 0) == OCN_TLS_OK);
    CHECK(g_seen_sni[0] == '\0');
}

/* Handshake one client offering `alpn` against the server. Returns the client's
 * handshake status; on OK, the negotiated protocol is copied into `sel_buf`
 * (mbedTLS returns a pointer into the config, freed on return). */
static ocn_tls_status alpn_handshake(const char **alpn, char *sel_buf, size_t sel_cap) {
    ocn_tls_server srv;
    CHECK(self_server(&srv) == 0);
    ocn_tls_client cli;
    CHECK(ocn_tls_client_init_ex(&cli, NULL, alpn) == 0);
    duo d;
    CHECK(duo_open(&d, &cli.conf, &srv.conf) == 0);
    ocn_tls_status st = handshake_both(&d.cli, &d.srv, NULL);
    sel_buf[0] = '\0';
    if (st == OCN_TLS_OK) {
        const char *sel = ocn_tls_alpn_selected(&d.cli);
        if (sel) { strncpy(sel_buf, sel, sel_cap - 1); sel_buf[sel_cap - 1] = '\0'; }
    }
    duo_close(&d);
    ocn_tls_client_free(&cli);
    ocn_tls_server_free(&srv);
    return st;
}

/* The 443 ALPN demux (ARCH-54) as the two real callers exercise it: an app
 * client offering oc/1, and a webhook sender that is an ordinary HTTPS client.
 * The sender is the case that used to be refused at the handshake — the server
 * advertised oc/1 alone, so mbedTLS answered any other list with
 * `no_application_protocol` and the HTTP handler was unreachable (REQ-170). */
static void test_tls_alpn_demux(void) {
    char sel[32];

    /* An ordinary HTTPS client's list (curl's default) negotiates http/1.1. */
    static const char *https_alpn[] = { "h2", OCW_ALPN_HTTP11, NULL };
    CHECK(alpn_handshake(https_alpn, sel, sizeof sel) == OCN_TLS_OK);
    CHECK(strcmp(sel, OCW_ALPN_HTTP11) == 0);

    /* http/1.1 does not displace the binary protocol: the server's preference
     * order decides, so a peer offering both still gets oc/1. */
    static const char *both_alpn[] = { OCW_ALPN_HTTP11, OCW_ALPN_PROTO, NULL };
    CHECK(alpn_handshake(both_alpn, sel, sizeof sel) == OCN_TLS_OK);
    CHECK(strcmp(sel, OCW_ALPN_PROTO) == 0);

    /* A client offering no ALPN at all still connects, selecting nothing; the
     * demux reads that as HTTP. */
    CHECK(alpn_handshake(NULL, sel, sizeof sel) == OCN_TLS_OK);
    CHECK(sel[0] == '\0');

    /* A protocol the daemon does not speak is still refused, rather than being
     * silently handed HTTP bytes an h2-only peer cannot parse. */
    static const char *h2_only[] = { "h2", NULL };
    CHECK(alpn_handshake(h2_only, sel, sizeof sel) == OCN_TLS_ERROR);
}

/* --- CA verification: the built-in roots and OPENCHIME_EXTRA_CA ------------- */

/* Every root compiled in parses with the mbedTLS we ship. The loader tolerates a
 * root it cannot read, so without this a refresh could drop one silently. */
static void test_tls_builtin_roots_parse(void) {
    size_t blocks = 0;
    for (const char *p = (const char *)ocn_ca_roots_pem; (p = strstr(p, "-----BEGIN CERTIFICATE-----")); p++)
        blocks++;
    CHECK(blocks >= 100);

    mbedtls_x509_crt roots;
    mbedtls_x509_crt_init(&roots);
    CHECK(mbedtls_x509_crt_parse(&roots, ocn_ca_roots_pem,
                                 ocn_ca_roots_pem_len + 1) == 0);
    size_t parsed = 0;
    for (const mbedtls_x509_crt *c = &roots; c && c->raw.len; c = c->next) parsed++;
    CHECK(parsed == blocks);
    mbedtls_x509_crt_free(&roots);
}

static int write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    int ok = fputs(text, f) >= 0;
    return (fclose(f) == 0 && ok) ? 0 : -1;
}

/* Handshake a CA-verifying client, expecting `host`, against a server presenting
 * `cert` (the committed localhost key's). Returns the client's handshake status.
 * The SNI the server was sent, if any, is left in g_seen_sni. */
static ocn_tls_status ca_handshake(const char *cert, const char *host) {
    ocn_tls_server srv;
    CHECK(ocn_tls_server_init(&srv, cert, g_lh_key) == 0);
    g_seen_sni[0] = '\0';
    mbedtls_ssl_conf_sni(&srv.conf, seen_sni_cb, NULL);
    ocn_tls_client cli;
    ocn_tls_status st = OCN_TLS_ERROR;
    if (ocn_tls_client_init_ca(&cli) == 0) {
        duo d;
        CHECK(duo_open(&d, &cli.conf, &srv.conf) == 0);
        CHECK(ocn_tls_conn_set_hostname(&d.cli, host) == 0);
        st = handshake_both(&d.cli, &d.srv, NULL);
        duo_close(&d);
    }
    ocn_tls_client_free(&cli);
    ocn_tls_server_free(&srv);
    return st;
}

/* A session from a server nobody vouched for, offered to one a root does
 * vouch for (a workspace that moved to a CA's certificate): the server
 * declines it and shows its own certificate, and that full handshake is
 * judged on what it verified, not refused for what was offered. */
static void test_tls_declined_session_judged_afresh(void) {
    ocn_tls_server self;
    CHECK(self_server(&self) == 0);
    ocn_tls_session sess;
    ocn_tls_session_init(&sess);
    {
        ocn_tls_client cli;
        CHECK(ocn_tls_client_init_verify(&cli, NULL) == 0);
        duo d;
        CHECK(duo_open(&d, &cli.conf, &self.conf) == 0);
        ocn_tls_conn_defer_verify(&d.cli);
        CHECK(ocn_tls_conn_set_hostname(&d.cli, "localhost") == 0);   /* the same name both times */
        ocn_tls_status sst;
        CHECK(ocn_tls_conn_resume(&d.cli, &sess) == 0 && handshake_both(&d.cli, &d.srv, &sst) == OCN_TLS_OK &&
              echo(&d.cli, &d.srv, "first") == 0);
        CHECK(sess.have && !sess.ca_trusted);
        duo_close(&d);
        ocn_tls_client_free(&cli);
    }
    ocn_tls_server_free(&self);
    CHECK(ocn_tls_set_extra_ca(g_root) == 0);
    ocn_tls_server ca;
    CHECK(ocn_tls_server_init(&ca, g_lh_cert, g_lh_key) == 0);
    {
        ocn_tls_client cli;
        CHECK(ocn_tls_client_init_verify(&cli, NULL) == 0);
        duo d;
        CHECK(duo_open(&d, &cli.conf, &ca.conf) == 0);
        ocn_tls_conn_defer_verify(&d.cli);
        CHECK(ocn_tls_conn_set_hostname(&d.cli, "localhost") == 0);
        ocn_tls_status sst;
        CHECK(ocn_tls_conn_resume(&d.cli, &sess) == 0 && handshake_both(&d.cli, &d.srv, &sst) == OCN_TLS_OK);
        CHECK(ocn_tls_conn_ca_trusted(&d.cli) == 1);
        duo_close(&d);
        ocn_tls_client_free(&cli);
    }
    ocn_tls_server_free(&ca);
    CHECK(ocn_tls_set_extra_ca(NULL) == 0);
    ocn_tls_session_free(&sess);
}

/* An app's fetch trusts the host's store (an organisation's CA installed
 * there) as its connection does; the daemon's own fetches do not read it. */
static void test_tls_system_roots(void) {
    CHECK(ocn_tls_set_extra_ca(NULL) == 0);
    ocn_tls_set_os_roots(g_root);
    ocn_tls_set_extra_ca(NULL);                              /* the roots built again, with it */
    ocn_tls_server srv;
    CHECK(ocn_tls_server_init(&srv, g_lh_cert, g_lh_key) == 0);
    for (int system = 0; system < 2; system++) {
        ocn_tls_client cli;
        CHECK((system ? ocn_tls_client_init_system(&cli) : ocn_tls_client_init_ca(&cli)) == 0);
        duo d;
        CHECK(duo_open(&d, &cli.conf, &srv.conf) == 0);
        CHECK(ocn_tls_conn_set_hostname(&d.cli, "localhost") == 0);
        ocn_tls_status st = handshake_both(&d.cli, &d.srv, NULL);
        CHECK(system ? st == OCN_TLS_OK : st == OCN_TLS_ERROR);
        duo_close(&d);
        ocn_tls_client_free(&cli);
    }
    ocn_tls_server_free(&srv);
    ocn_tls_set_os_roots(NULL);
    ocn_tls_set_extra_ca(NULL);
}

/* A certificate for "localhost" issued by the test root, valid only in 2020:
 * expired. Its chain and key written to the suite's directory. */
static int expired_leaf(char *cert, size_t ccap, char *key, size_t kcap) {
    testpki p;
    if (testpki_init(&p) != 0) return -1;
    const char *kpem = testpki_leaf_key(3);
    mbedtls_pk_context k;
    int rc = testpki_parse_key(&p, &k, kpem);
    char leaf[4096], chain[8192];
    if (!rc) {
        mbedtls_x509write_cert w; mbedtls_x509write_crt_init(&w);
        mbedtls_x509_san_list san; memset(&san, 0, sizeof san);
        san.node.type = MBEDTLS_X509_SAN_DNS_NAME;
        san.node.san.unstructured_name.p = (unsigned char *)"localhost";
        san.node.san.unstructured_name.len = 9;
        unsigned char serial = 77;
        mbedtls_x509write_crt_set_subject_key(&w, &k); mbedtls_x509write_crt_set_issuer_key(&w, &p.key);
        mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3); mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
        rc = mbedtls_x509write_crt_set_subject_alternative_name(&w, &san) ||
             mbedtls_x509write_crt_set_subject_name(&w, "CN=localhost") || mbedtls_x509write_crt_set_issuer_name(&w, "CN=Test Root") ||
             mbedtls_x509write_crt_set_serial_raw(&w, &serial, 1) ||
             mbedtls_x509write_crt_set_validity(&w, "20200101000000", "20210101000000") ||
             mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1) ||
             mbedtls_x509write_crt_pem(&w, (unsigned char *)leaf, sizeof leaf, mbedtls_ctr_drbg_random, &p.rng);
        mbedtls_x509write_crt_free(&w);
    }
    mbedtls_pk_free(&k);
    if (!rc) {
        snprintf(chain, sizeof chain, "%s%s", leaf, p.pem);
        rc = testpki_save(g_dir, "old.crt", chain, cert, ccap) || testpki_save(g_dir, "old.key", kpem, key, kcap);
    }
    testpki_free(&p);
    return rc ? -1 : 0;
}

/* A client whose only roots are the PEM it was given (a DLP endpoint's
 * OPENCHIME_DLP_CA, ocn_tls_client_init_anchor) against a server over
 * `cert`: the handshake's result, as `host`. */
static ocn_tls_status anchor_handshake(const char *anchor, const char *cert, const char *key, const char *host) {
    ocn_tls_server srv;
    ocn_tls_client cli;
    if (ocn_tls_server_init(&srv, cert, key) != 0) return OCN_TLS_CLOSED;
    ocn_tls_status st = OCN_TLS_CLOSED;
    if (ocn_tls_client_init_anchor(&cli, anchor, strlen(anchor)) == 0) {
        duo d;
        if (duo_open(&d, &cli.conf, &srv.conf) == 0 && ocn_tls_conn_set_hostname(&d.cli, host) == 0)
            st = handshake_both(&d.cli, &d.srv, NULL);
        duo_close(&d);
    }
    ocn_tls_client_free(&cli);
    ocn_tls_server_free(&srv);
    return st;
}

/* The anchor alone is trusted: its own server verifies, under its own name;
 * a certificate it did not issue, an expired one, another host, or the same
 * server under an anchor that is not its root are refused -- the built-in
 * roots and OPENCHIME_EXTRA_CA stand in for nothing. */
static void test_tls_anchor(void) {
    const char *root = testpki_root_cert();
    CHECK(ocn_tls_set_extra_ca(g_root) == 0);                 /* even with the root among the extra ones */
    CHECK(anchor_handshake(root, g_lh_cert, g_lh_key, "localhost") == OCN_TLS_OK);
    CHECK(anchor_handshake(root, g_lh_cert, g_lh_key, "other.example") == OCN_TLS_ERROR);
    CHECK(anchor_handshake(root, g_self_cert, g_self_key, "localhost") == OCN_TLS_ERROR);
    CHECK(anchor_handshake(testpki_self_cert(), g_lh_cert, g_lh_key, "localhost") == OCN_TLS_ERROR);
    char old_cert[400], old_key[400];
    CHECK(expired_leaf(old_cert, sizeof old_cert, old_key, sizeof old_key) == 0);
    CHECK(anchor_handshake(root, old_cert, old_key, "localhost") == OCN_TLS_ERROR);
    /* No anchor at all is no client. */
    ocn_tls_client cli;
    CHECK(ocn_tls_client_init_anchor(&cli, "not a certificate", 17) != 0);
    ocn_tls_client_free(&cli);
    ocn_tls_set_extra_ca(NULL);
}

static void test_tls_extra_ca(void) {
    /* The built-in roots alone do not reach a private CA: verification is real. */
    CHECK(ocn_tls_set_extra_ca(NULL) == 0);
    CHECK(ca_handshake(g_lh_cert, "localhost") == OCN_TLS_ERROR);

    /* Added, the private root verifies its server... */
    CHECK(ocn_tls_set_extra_ca(g_root) == 0);
    CHECK(ca_handshake(g_lh_cert, "localhost") == OCN_TLS_OK);
    /* ...under its own name only: the hostname is still checked. */
    CHECK(ca_handshake(g_lh_cert, "wrong.example") == OCN_TLS_ERROR);

    /* A file that is missing, or is not certificates, is refused -- and a
     * refusal leaves no extra roots behind, rather than the previous ones. */
    char missing[300], junk[300], half[300];
    snprintf(missing, sizeof missing, "%s/absent.pem", g_dir);
    snprintf(junk, sizeof junk, "%s/junk.pem", g_dir);
    snprintf(half, sizeof half, "%s/half.pem", g_dir);
    CHECK(ocn_tls_set_extra_ca(missing) == -1);
    CHECK(ca_handshake(g_lh_cert, "localhost") == OCN_TLS_ERROR);
    CHECK(write_file(junk, "not a certificate\n") == 0);
    CHECK(ocn_tls_set_extra_ca(junk) == -1);
    CHECK(write_file(junk, "") == 0);
    CHECK(ocn_tls_set_extra_ca(junk) == -1);

    /* One good certificate beside one that does not parse is refused whole: the
     * operator would otherwise trust less than they wrote. */
    char both[8192];
    snprintf(both, sizeof both, "%s-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n",
             testpki_root_cert());
    CHECK(write_file(half, both) == 0);
    CHECK(ocn_tls_set_extra_ca(half) == -1);

    /* The daemon reads it at boot, and a file it cannot use stops the boot. */
    char cfgerr[256] = "";
    setenv("OPENCHIME_EXTRA_CA", missing, 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == -1);
    CHECK(strstr(cfgerr, "OPENCHIME_EXTRA_CA") != NULL);
    setenv("OPENCHIME_EXTRA_CA", g_root, 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(ca_handshake(g_lh_cert, "localhost") == OCN_TLS_OK);
    unsetenv("OPENCHIME_EXTRA_CA");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(ca_handshake(g_lh_cert, "localhost") == OCN_TLS_ERROR);
}

/* An IP address as the expected name: never sent as SNI (RFC 6066 §3),
 * and the certificate must name it as an iPAddress SAN -- mbedTLS would have
 * sent the address as SNI as given. */
static void test_tls_ip_literal(void) {
    CHECK(ocn_tls_set_extra_ca(g_root) == 0);
    CHECK(ca_handshake(g_lh_ip_cert, "127.0.0.1") == OCN_TLS_OK);     /* the SAN names it */
    CHECK(g_seen_sni[0] == '\0');                                   /* and no SNI was sent */
    CHECK(ca_handshake(g_lh_ip_cert, "::1") == OCN_TLS_ERROR);         /* an address it does not name */
    CHECK(ca_handshake(g_lh_ip_cert, "[::1]") == OCN_TLS_ERROR);

    CHECK(ca_handshake(g_lh_cert, "127.0.0.1") == OCN_TLS_ERROR);   /* no iPAddress SAN at all */
    CHECK(ca_handshake(g_lh_cert, "localhost") == OCN_TLS_OK);      /* a name still works, */
    CHECK(strcmp(g_seen_sni, "localhost") == 0);                    /* and is still sent as SNI */
    CHECK(ocn_tls_set_extra_ca(NULL) == 0);
}

/* The committed certificates and keys, written into the suite's directory. 0 or -1. */
static int write_pki(void) {
    return oc_test_mkdtemp("tls", g_dir, sizeof g_dir) == 0 &&
           testpki_save(g_dir, "self.pem", testpki_self_cert(), g_self_cert, sizeof g_self_cert) == 0 &&
           testpki_save(g_dir, "self.key", testpki_self_key(), g_self_key, sizeof g_self_key) == 0 &&
           testpki_save(g_dir, "root.pem", testpki_root_cert(), g_root, sizeof g_root) == 0 &&
           testpki_save(g_dir, "localhost.key", testpki_localhost_key(), g_lh_key, sizeof g_lh_key) == 0 &&
           testpki_save(g_dir, "localhost.pem", testpki_localhost_cert(), g_lh_cert, sizeof g_lh_cert) == 0 &&
           testpki_save(g_dir, "localhost-ip.pem", testpki_localhost_ip_cert(), g_lh_ip_cert,
                        sizeof g_lh_ip_cert) == 0 ? 0 : -1;
}

int run_tls_tests(void) {
    printf("test_tls: a pinned handshake and a round trip over a socket pair, resumption,\n");
    printf("          pin mismatch, SNI, ALPN demux, built-in CA roots, OPENCHIME_EXTRA_CA, IP names\n");
    if (write_pki() != 0) { printf("  FAIL tls: the committed certificates could not be written\n"); return ++failures; }
    test_tls_handshake_and_echo();
    test_tls_resumption();
    test_tls_resumed_not_ca_trusted();
    test_tls_pin_mismatch();
    test_tls_sni_does_not_replace_the_pin();
    test_tls_alpn_demux();
    test_tls_builtin_roots_parse();
    test_tls_extra_ca();
    test_tls_anchor();
    test_tls_declined_session_judged_afresh();
    test_tls_system_roots();
    test_tls_ip_literal();
    oc_test_rmtree(g_dir);
    return failures;
}
