/* Capacity benchmark load client (REQ-210/211). Opens N concurrent pinned-TLS
 * connections to a running daemon — each authenticates, then does a series of
 * timed SEND -> SEND_ACK round-trips in its own private channel (isolated from
 * broadcast fan-out so the number is per-connection latency) — and holds the
 * connections open. Reports connection success, round-trip latency percentiles,
 * and aggregate throughput. The daemon's resident memory is sampled externally
 * (tools/manual/bench.sh) while this runs, so the two together answer "how many
 * concurrent connections fit in the lean memory profile, at what latency".
 *
 * Not part of `make test` (it drives a live daemon). Links only the shared wire
 * modules.
 *
 * Usage: bench_load <host> <port> <n_conns> <hold_seconds> [<sends_per_conn>]
 */

#include "ocw/protocol.h"
#include "ocw/framebuf.h"
#include "ocn/tls.h"
#include "testsignin.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

typedef struct { int fd; ocn_tls_client cli; ocn_tls_conn conn; ocw_framebuf fb; } client;

static double now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static ocn_tls_status handshake_blocking(ocn_tls_conn *c) {
    for (;;) {
        ocn_tls_status st = ocn_tls_handshake(c);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        return st;
    }
}

/* dial: testsignin.h's, which waits until the daemon listens. */

static int client_open(client *c, const char *host, int port) {
    c->fd = dial(host, port);
    if (c->fd < 0) return -1;
    /* Bound every blocking read so a worker can never hang the run (auth does a
     * 19 MiB Argon2id on the daemon's auth pool, so AUTH_OK can lag
     * under a connection burst). recv() blocks up to this, so no busy-spin. */
    /* Generous, because AUTH is deliberately expensive: a 19 MiB Argon2id
     * on the two-thread auth pool, serialized across all connections. At ~2
     * logins/s a burst of N clients takes N/2 seconds to drain, and a 10s
     * timeout silently capped usable concurrency at ~20 — every connection past
     * that gave up mid-auth and was counted as a failure, which then skewed the
     * per-connection memory figure it was feeding. */
    if (ocn_tls_client_init(&c->cli, NULL) != 0) return -1;
    if (ocn_tls_conn_init(&c->conn, &c->cli.conf, c->fd) != 0) return -1;
    if (handshake_blocking(&c->conn) != OCN_TLS_OK) return -1;
    ocw_framebuf_init(&c->fb);
    return 0;
}

static void client_close(client *c) {
    ocn_tls_conn_free(&c->conn);
    ocn_tls_client_free(&c->cli);
    ocw_framebuf_free(&c->fb);
    if (c->fd >= 0) close(c->fd);
}

static int write_all(ocn_tls_conn *c, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        size_t n = 0;
        if (ocn_tls_write(c, buf + sent, len - sent, &n) != OCN_TLS_OK) return -1;
        sent += n;
    }
    return 0;
}

static int read_frame(client *c, ocw_header *hdr, ocw_rbuf *payload) {
    for (;;) {
        const uint8_t *frame; size_t flen;
        int r = ocw_framebuf_next(&c->fb, &frame, &flen);
        if (r == 1) {
            if (ocw_parse_frame(frame, flen, hdr, payload) != OCW_OK) return -1;
            /* Skip tenant-wide async notifications (presence/typing) so they
             * don't get mistaken for the reply we're waiting on. */
            if (hdr->msg_type == OCW_MSG_PRESENCE_UPDATE || hdr->msg_type == OCW_MSG_TYPING_UPDATE)
                continue;
            return 0;
        }
        if (r < 0) return -1;
        uint8_t buf[4096]; size_t n = 0;
        if (ocn_tls_read(&c->conn, buf, sizeof buf, &n) != OCN_TLS_OK) return -1;
        if (ocw_framebuf_push(&c->fb, buf, n) != 0) return -1;
    }
}

static int do_handshake(client *c) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    /* min = max = OCW_PROTOCOL_VERSION, like every real peer (libs/ocwire/src/ocw/protocol.h). A
     * literal here is the same bug that broke the e2e client on the last bump and CI
     * with it — the two other tools carried it too. */
    ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("bench") };
    if (ocw_encode_hello(&w, &h) != OCW_OK || write_all(&c->conn, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_WELCOME) return -1;
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_AUTH_CHALLENGE) return -1;
    return 0;
}

static int do_auth(client *c, const char *host, int port, const char *user, const char *pass) {
    /* As a person signs in (AUTH.md §8.10): the daemon's page, then its token. */
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP], why[256];
    if (oc_test_signin(host, port, NULL, user, pass, tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) {
        fprintf(stderr, "sign-in page: %s\n", why);
        return -1;
    }
    uint8_t buf[8192]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth a = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str(tok), ocw_slice_str(ver), { NULL, 0 } };
    if (ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &a) != OCW_OK || write_all(&c->conn, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_AUTH_OK) return -1;
    return 0;
}

/* --- Worker ------------------------------------------------------------- */

static volatile int g_connected = 0;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static double g_deadline_ms;

typedef struct {
    int idx; const char *host; int port; int sends; int nusers;
    int connected;
    double *lat; int nlat;   /* round-trip latencies, ms */
} worker;

static void *run_worker(void *arg) {
    worker *W = arg;
    client c;
    if (client_open(&c, W->host, W->port) != 0) return NULL;
    if (do_handshake(&c) != 0) { client_close(&c); return NULL; }
    char user[32]; snprintf(user, sizeof user, "bench%d", W->idx % W->nusers);
    if (do_auth(&c, W->host, W->port, user, "benchpw") != 0) { client_close(&c); return NULL; }

    W->connected = 1;
    pthread_mutex_lock(&g_mu); g_connected++; pthread_mutex_unlock(&g_mu);

    uint64_t cid = 0;
    uint8_t b[256]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    if (W->sends > 0) {
        /* A private channel only this connection's user belongs to -> a SEND
         * echoes only to itself (needs distinct users, one per conn), so the
         * round-trip is pure per-connection latency with no fan-out. */
        char cname[32]; snprintf(cname, sizeof cname, "bench-%d", W->idx);
        ocw_wbuf_init(&w, b, sizeof b);
        ocw_create_channel cc = { ocw_slice_str(cname), 0, {0}, {0} };
        if (ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) != OCW_OK ||
            write_all(&c.conn, b, w.len) != 0) {
            fprintf(stderr, "bench_load: sender %d: CREATE_CHANNEL not sent\n", W->idx);
        } else {
            /* Read to the CHANNEL_INFO, past what the daemon pushes after
             * sign-in: WORKSPACE_INFO, SNOOZE, TTS_INFO, CAPABILITIES, STT_INFO
             * and SERVER_BUILD arrive first. Taking the first frame as the
             * answer left the channel id 0, and the sender then skipped every
             * send in silence. */
            int done = 0;
            for (int k = 0; k < 64 && !done; k++) {
                if (read_frame(&c, &hdr, &p) != 0) break;
                if (hdr.msg_type == OCW_MSG_CHANNEL_INFO) {
                    ocw_channel_info ci;
                    if (ocw_decode_channel_info(&p, &ci) == OCW_OK) cid = ci.channel_id;
                    done = 1;
                } else if (hdr.msg_type == OCW_MSG_ERROR) {
                    ocw_error e;
                    if (ocw_decode_error(&p, &e) == OCW_OK)
                        fprintf(stderr, "bench_load: sender %d: CREATE_CHANNEL refused, error %u\n", W->idx, (unsigned)e.code);
                    else
                        fprintf(stderr, "bench_load: sender %d: CREATE_CHANNEL refused\n", W->idx);
                    done = 1;
                }
            }
            if (!cid && !done) fprintf(stderr, "bench_load: sender %d: no CHANNEL_INFO\n", W->idx);
        }
    }

    W->lat = calloc((size_t)(W->sends > 0 ? W->sends : 1), sizeof(double));
    if (!cid) W->sends = 0;   /* idle-only (memory measurement) */
    for (int i = 0; i < W->sends; i++) {
        uint8_t idem[OCW_IDEM_SIZE];
        memset(idem, 0, sizeof idem);
        idem[0] = (uint8_t)W->idx; idem[1] = (uint8_t)(W->idx >> 8); idem[2] = (uint8_t)i;
        ocw_wbuf_init(&w, b, sizeof b);
        ocw_send s = {0}; s.channel_id = cid; memcpy(s.idem, idem, OCW_IDEM_SIZE);
        s.body = ocw_slice_str("ping");
        double t0 = now_ms();
        if (ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) != OCW_OK || write_all(&c.conn, b, w.len) != 0) break;
        /* Read until this send's ACK, past its own broadcast and anything the
         * daemon pushes meanwhile, within a bound. */
        int got = 0;
        for (int k = 0; k < 64 && !got; k++) {
            if (read_frame(&c, &hdr, &p) != 0) { got = -1; break; }
            if (hdr.msg_type == OCW_MSG_SEND_ACK) {
                ocw_send_ack a; if (ocw_decode_send_ack(&p, &a) == OCW_OK && memcmp(a.idem, idem, OCW_IDEM_SIZE) == 0) got = 1;
            }
        }
        if (got != 1) break;
        W->lat[W->nlat++] = now_ms() - t0;
        usleep(150000);   /* slow-on-purpose: the load's pace, under the per-connection send-rate limit */
    }

    /* Hold the connection open (idle) until the run's deadline. */
    double left = g_deadline_ms - now_ms();
    if (left > 0) usleep((useconds_t)(left * 1000.0));   /* slow-on-purpose: the load holds idle connections */
    client_close(&c);
    return NULL;
}

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "usage: %s <host> <port> <n_conns> <hold_s> [sends_per_conn] [n_users]\n", argv[0]); return 2; }
    const char *host = argv[1]; int port = atoi(argv[2]);
    int n = atoi(argv[3]); int hold_s = atoi(argv[4]);
    int sends = argc > 5 ? atoi(argv[5]) : 10;
    int nusers = argc > 6 ? atoi(argv[6]) : n;
    if (n < 1 || n > 4096) { fprintf(stderr, "n_conns out of range\n"); return 2; }
    if (nusers < 1) nusers = 1;

    g_deadline_ms = now_ms() + (double)n * 2.0 + (double)hold_s * 1000.0;  /* +stagger */
    worker *ws = calloc((size_t)n, sizeof *ws);
    pthread_t *th = calloc((size_t)n, sizeof *th);
    for (int i = 0; i < n; i++) {
        ws[i].idx = i; ws[i].host = host; ws[i].port = port; ws[i].sends = sends; ws[i].nusers = nusers;
        pthread_create(&th[i], NULL, run_worker, &ws[i]);
        usleep(2000);   /* slow-on-purpose: stagger setup, as real clients don't all connect at once */
    }
    for (int i = 0; i < n; i++) pthread_join(th[i], NULL);

    int ok = 0, total_sends = 0; size_t total_lat = 0;
    for (int i = 0; i < n; i++) { if (ws[i].connected) ok++; total_sends += ws[i].nlat; total_lat += (size_t)ws[i].nlat; }
    double *all = calloc(total_lat ? total_lat : 1, sizeof(double));
    size_t k = 0;
    for (int i = 0; i < n; i++) for (int j = 0; j < ws[i].nlat; j++) all[k++] = ws[i].lat[j];
    qsort(all, k, sizeof(double), cmp_d);

    double p50 = k ? all[k * 50 / 100] : 0, p90 = k ? all[k * 90 / 100] : 0;
    double p99 = k ? all[(k * 99) / 100] : 0, mx = k ? all[k - 1] : 0;
    printf("connections_ok=%d/%d sends=%d rtt_ms p50=%.2f p90=%.2f p99=%.2f max=%.2f\n",
           ok, n, total_sends, p50, p90, p99, mx);
    for (int i = 0; i < n; i++) free(ws[i].lat);
    free(all); free(ws); free(th);
    /* Sends asked for and none measured is a broken run, not a fast one: its
     * percentiles above are all 0.00. */
    if (sends > 0 && k == 0) {
        fprintf(stderr, "bench_load: %d sends per connection asked for, none measured\n", sends);
        return 1;
    }
    return ok == n ? 0 : 1;
}
