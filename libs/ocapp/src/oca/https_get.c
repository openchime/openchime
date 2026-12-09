/*
 * OpenChime client — one verified HTTPS GET. See https_get.h.
 */

#include "oca/dialmap.h"   /* the harness's addresses */
#include "oca/https_get.h"

#include "ocn/sock.h"      /* the POSIX/Winsock shim, and getaddrinfo with it */
#include "ocn/tls.h"
#include "ocs/clock.h"     /* the one clock */

#include <stdio.h>
#include <string.h>

static int hg_dial(const char *host, int port, int timeout_ms) {
    /* Each address bounded (sock.h), and never longer than the fetch itself. */
    int per = timeout_ms > 0 && timeout_ms < OCN_CONNECT_PER_ADDR_MS ? timeout_ms : OCN_CONNECT_PER_ADDR_MS;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    ocn_connect_ops ops;
    char ip[64];
    int fd = oca_dialmap_addrs_harness(host, &ops) ? ocn_connect_any_ops(host, port, per, &ops)
           : oca_dialmap_dial_harness(host, &port, ip, sizeof ip) ? ocn_connect_any(ip, port, per)
           : ocn_connect_any(host, port, per);
#else
    int fd = ocn_connect_any(host, port, per);
#endif
    if (fd >= 0) ocn_sock_setnonblock(fd);
    return fd;
}

/* The fetch's bound is on the real clock: it is a wait on a socket inside one
 * blocking call, which nothing could move a held clock past (clock.h). */
static uint64_t hg_now(void) { return ocs_clock_real_ns() / 1000000u; }

/* Drive one TLS step, waiting on the socket while it asks to. Returns 0 when
 * the step completed, -1 on error or past `deadline`, 1 to call again. */
static int hg_pump(int fd, ocn_tls_status st, uint64_t now, uint64_t deadline) {
    if (st == OCN_TLS_OK) return 0;
    if (st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) return -1;
    if (now >= deadline) return -1;
    int wait = (int)(deadline - now);
    if (wait > 250) wait = 250;
    ocn_poll(fd, st == OCN_TLS_WANT_WRITE, wait);
    return 1;
}

long oca_https_get(const char *host, const char *path, const char *accept, int deadline_ms,
                  char *out, size_t cap) {
    if (!host || !host[0] || !path || !out || cap < 2) return -1;
    out[0] = '\0';
    ocn_tls_client tls;
    /* No verifier, no fetch: never an unverified one in its place. */
    if (ocn_tls_client_init_system(&tls) != 0) return -1;   /* the roots the connection trusts */
    long rc = -1;
    int fd = hg_dial(host, 443, deadline_ms);
    if (fd < 0) { ocn_tls_client_free(&tls); return -1; }
    uint64_t deadline = hg_now() + (uint64_t)(deadline_ms > 0 ? deadline_ms : 0);
    ocn_tls_conn conn;
    if (ocn_tls_conn_init(&conn, &tls.conf, fd) != 0) goto done_fd;
    if (ocn_tls_conn_set_hostname(&conn, host) != 0) goto done_conn;
    for (;;) {
        int step = hg_pump(fd, ocn_tls_handshake(&conn), hg_now(), deadline);
        if (step == 0) break;
        if (step < 0) goto done_conn;
    }
    {
        char req[1024];
        /* Host is sent regardless: name-based virtual hosts need it, and every
         * server accepts it. */
        int rn = snprintf(req, sizeof req,
                          "GET %s HTTP/1.0\r\nHost: %s\r\n"
                          "User-Agent: openchime-client\r\nAccept: %s\r\n"
                          "Connection: close\r\n\r\n", path, host, accept ? accept : "*/*");
        if (rn <= 0 || (size_t)rn >= sizeof req) goto done_conn;
        size_t sent = 0;
        while (sent < (size_t)rn) {
            size_t w = 0;
            ocn_tls_status st = ocn_tls_write(&conn, req + sent, (size_t)rn - sent, &w);
            sent += w;
            if (st == OCN_TLS_OK) continue;
            if (hg_pump(fd, st, hg_now(), deadline) < 0) goto done_conn;
        }
    }
    {
        size_t len = 0;
        for (;;) {
            if (len >= cap - 1) break;          /* more than the caller takes */
            size_t got = 0;
            ocn_tls_status st = ocn_tls_read(&conn, out + len, cap - 1 - len, &got);
            len += got;
            if (st == OCN_TLS_OK) {
                if (got == 0) break;            /* peer closed */
                continue;
            }
            if (st == OCN_TLS_CLOSED) break;
            if (hg_pump(fd, st, hg_now(), deadline) < 0) break;
        }
        out[len] = '\0';
        rc = len ? (long)len : -1;
    }
done_conn:
    ocn_tls_conn_free(&conn);
done_fd:
    ocn_closesock(fd);
    ocn_tls_client_free(&tls);
    return rc;
}

int oca_http_response_status(const char *resp, size_t len, const char **body) {
    if (body) *body = NULL;
    if (!resp || len < 12 || strncmp(resp, "HTTP/1.", 7) != 0 || resp[8] != ' ') return 0;
    int st = 0;
    for (int i = 9; i < 12; i++) {
        if (resp[i] < '0' || resp[i] > '9') return 0;
        st = st * 10 + (resp[i] - '0');
    }
    if (body)
        for (size_t i = 0; i + 3 < len; i++)
            if (resp[i] == '\r' && resp[i + 1] == '\n' && resp[i + 2] == '\r' && resp[i + 3] == '\n') {
                *body = resp + i + 4;
                break;
            }
    return st;
}
