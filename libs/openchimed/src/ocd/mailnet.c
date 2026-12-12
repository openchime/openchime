/*
 * A connection to a mail server (mailnet.h), over TCP and the daemon's TLS.
 */

#include "ocd/mailnet.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "ocn/sock.h"
#include "ocn/tls.h"

#define IO_MS 30000        /* the longest wait for an answer */

typedef struct { int fd, tls, have_cli; ocn_tls_client cli; ocn_tls_conn conn; } tcp;

static int tcp_tls(void *c, const char *host, char *err, size_t cap) {
    tcp *t = c;
    t->have_cli = ocn_tls_client_init_ca(&t->cli) == 0;
    if (!t->have_cli || ocn_tls_conn_init(&t->conn, &t->cli.conf, t->fd) != 0) { snprintf(err, cap, "TLS setup failed"); return -1; }
    t->tls = 1;
    if (ocn_tls_conn_set_hostname(&t->conn, host) != 0) { snprintf(err, cap, "TLS setup failed"); return -1; }
    for (;;) {
        ocn_tls_status st = ocn_tls_handshake(&t->conn);
        if (st == OCN_TLS_OK) return 0;
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        snprintf(err, cap, "the TLS handshake failed%s", ocn_tls_conn_cert_rejected(&t->conn) ? ": the certificate is not trusted" : "");
        return -1;
    }
}

static void tcp_close(void *c) {
    tcp *t = c;
    if (t->tls) ocn_tls_conn_free(&t->conn);
    if (t->have_cli) ocn_tls_client_free(&t->cli);
    if (t->fd >= 0) close(t->fd);
    free(t);
}

static void *tcp_dial(void *ctx, const char *host, int port, int tls, char *err, size_t cap) {
    (void)ctx;
    tcp *t = calloc(1, sizeof *t);
    if (!t) { snprintf(err, cap, "out of memory"); return NULL; }
    t->fd = ocn_connect_any(host, port, OCN_CONNECT_PER_ADDR_MS);
    if (t->fd < 0) { snprintf(err, cap, "could not connect to the mail server"); free(t); return NULL; }
    struct timeval tv = { IO_MS / 1000, 0 };
    setsockopt(t->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(t->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (tls && tcp_tls(t, host, err, cap) != 0) { tcp_close(t); return NULL; }
    return t;
}

static long tcp_read(void *c, char *buf, size_t cap) {
    tcp *t = c;
    if (!t->tls) { ssize_t n = recv(t->fd, buf, cap, 0); return n < 0 ? -1 : (long)n; }
    for (;;) {
        size_t n = 0;
        ocn_tls_status st = ocn_tls_read(&t->conn, buf, cap, &n);
        if (st == OCN_TLS_OK) return (long)n;
        if (st == OCN_TLS_WANT_WRITE) continue;
        return st == OCN_TLS_CLOSED ? 0 : -1;       /* a wanted read past the socket's timeout is no answer */
    }
}

static int tcp_write(void *c, const char *buf, size_t len) {
    tcp *t = c;
    size_t at = 0;
    while (at < len) {
        size_t n = 0;
        if (t->tls) {
            ocn_tls_status st = ocn_tls_write(&t->conn, buf + at, len - at, &n);
            if (st != OCN_TLS_OK || !n) return -1;
        } else {
            ssize_t w = send(t->fd, buf + at, len - at, MSG_NOSIGNAL);
            if (w <= 0) return -1;
            n = (size_t)w;
        }
        at += n;
    }
    return 0;
}

static int tcp_wait(void *c, int ms) {
    tcp *t = c;
    if (t->tls && ocn_tls_pending(&t->conn)) return 1;       /* read already, off the wire */
    struct pollfd p = { t->fd, POLLIN, 0 };
    int n = poll(&p, 1, ms);
    return n < 0 && errno == EINTR ? 0 : n < 0 ? -1 : n > 0;
}

const ocd_mail_net ocd_mail_net_tcp = { tcp_dial, tcp_tls, tcp_read, tcp_write, tcp_wait, tcp_close, NULL };
