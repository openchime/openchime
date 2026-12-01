/* Integration test for the event loop (netloop.c) end to end: TLS handshake,
 * HELLO->WELCOME, version REJECT, and the message vertical — two clients
 * authenticate, one SENDs, and both receive the BROADCAST while the sender is
 * acked. Runs the non-blocking epoll server (with a real DB-writer thread) in a
 * thread and drives it with blocking TLS clients. */

#include "clock.h"
#include "callrec_render.h"   /* the stand-in codecs (CALLS.md §8) */
#include "netloop.h"
#include "enroll.h"        /* the address proof (AUTH.md §3.6) */
#include "webapp.h"
#include "webpages.h"     /* the pages' markers and error kinds */
#include "pwpolicy.h"     /* OC_PW_RULE_TEXT, said beside a new password */
#include "oc_port.h"      /* oc_mkdir */
#include "audio.h"
#include "config.h"
#include "dbwriter.h"
#include "ioloop.h"
#include "framebuf.h"
#include "protocol.h"
#include "tls.h"
#include "tts_render.h"
#include "stt_render.h"
#include "check.h"
#include "testenv.h"      /* the suite's own directory */
#include "testsignin.h"   /* a person's sign-in, on the daemon's page */
#include "sum_worker.h"
#include "sqlite3.h"
#include "signin.h"       /* a verifier and its challenge, as a client makes them */
#include "localissuer.h"   /* a token the daemon did not sign, to refuse */
#include "issuer.h"        /* central's demo invite, minted here (AUTH.md §8.12) */
#include "devicecodes.h"
#include "oidcrp.h"        /* a direct connection's worker */
#include "jwt.h"
#include "json.h"          /* a summary's document, parsed */
#include "export_render.h" /* the export's stub codecs (ARCH-135) */
#include "export_worker.h" /* where a copy is stored */
#include "release_notes.h" /* the clients' release notes (PROTOCOL.md §5.16r) */
#include "blobstore.h"
#include "oc_mp4.h"
#include <errno.h>
#include <poll.h>
#include <mbedtls/sha256.h>
#include <mbedtls/sha256.h>
#include "totp.h"          /* a second step's codes, as an authenticator makes them */
#include "jwt.h"           /* oc_base64url_encode */
#include "wa_fixture.h"    /* a passkey, as a browser's authenticator answers */
#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>

#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>

struct loop_arg {
    int                   port;    /* 0 until start_loop says which the kernel gave */
    oc_tls_server        *srv;
    oc_dbwriter          *dbw;
    volatile sig_atomic_t stop;
    oc_netloop_view       view;    /* the loop's own report of itself (netloop.h) */
};

/* The suite's shared loop, for a test that waits on what it counts. */
static struct loop_arg *g_main;

/* The suite's directory (oc_test_mkdtemp): its databases and blobs, nobody
 * else's, so no other suite, run or checkout shares a path with it. */
static char g_dir[512];
/* A file in it, into one of a few rotating buffers so two can be named in one
 * call. */
static const char *tpath(const char *name) {
    static char bufs[4][700];
    static int k;
    char *b = bufs[k++ & 3];
    return oc_test_path(b, sizeof bufs[0], g_dir, name);
}
/* A database's three files, gone. */
static void db_unlink(const char *name) {
    char p[720];
    unlink(tpath(name));
    snprintf(p, sizeof p, "%s-wal", tpath(name)); unlink(p);
    snprintf(p, sizeof p, "%s-shm", tpath(name)); unlink(p);
}

/* token + seq(u16 BE) + stream(u8) + payload -> the relay. */
static void udp_send_stream(int fd, const struct sockaddr_in *to, const uint8_t *tok, size_t tlen,
                            uint16_t seq, uint8_t stream, const char *payload) {
    uint8_t pkt[128]; size_t pl = payload ? strlen(payload) : 0;
    memcpy(pkt, tok, tlen);
    pkt[tlen] = (uint8_t)(seq >> 8); pkt[tlen + 1] = (uint8_t)seq;
    pkt[tlen + 2] = stream;
    if (pl) memcpy(pkt + tlen + 3, payload, pl);
    sendto(fd, pkt, tlen + 3 + pl, 0, (const struct sockaddr *)to, sizeof *to);
}
/* ...on the audio stream. */
static void udp_send_audio_n(int fd, const struct sockaddr_in *to, const uint8_t *tok, size_t tlen,
                             uint16_t seq, const char *payload) {
    udp_send_stream(fd, to, tok, tlen, seq, OC_CALL_STREAM_AUDIO, payload);
}
static void udp_send_audio(int fd, const struct sockaddr_in *to, const uint8_t *tok,
                           uint16_t seq, const char *payload) {
    udp_send_audio_n(fd, to, tok, OC_AUDIO_TOKEN_RAND, seq, payload);
}
/* The stream of the last datagram udp_recv_audio took. */
static uint8_t g_udp_stream;
/* Receive a forwarded datagram: sender(u64) seq(u16) stream(u8) payload. -1 on timeout. */
static int udp_recv_audio(int fd, uint64_t *sender, uint16_t *seq, char *out, size_t cap) {
    uint8_t pkt[256];
    ssize_t n = recv(fd, pkt, sizeof pkt, 0);
    if (n < (ssize_t)OC_AUDIO_S2C_HDR) return -1;
    uint64_t s = 0; for (int i = 0; i < 8; i++) s = (s << 8) | pkt[i];
    *sender = s; *seq = (uint16_t)((pkt[8] << 8) | pkt[9]);
    g_udp_stream = pkt[10];
    size_t pl = (size_t)n - OC_AUDIO_S2C_HDR; if (pl > cap) pl = cap;
    memcpy(out, pkt + OC_AUDIO_S2C_HDR, pl);
    return (int)pl;
}
/* The datagrams the kernel has dropped at the UDP socket bound to `port` on
 * loopback (its receive queue full), from /proc/net/udp's drops column; 0
 * where that is not there to read. */
static uint64_t udp_drops(uint16_t port) {
    FILE *f = fopen("/proc/net/udp", "r");
    if (!f) return 0;
    char line[512], want[16];
    snprintf(want, sizeof want, ":%04X ", port);
    uint64_t drops = 0;
    while (fgets(line, sizeof line, f)) {
        char *local = strchr(line, ':');
        if (!local || !(local = strchr(local + 1, ':')) || strncmp(local, want, strlen(want)) != 0) continue;
        char *last = strrchr(line, ' ');
        while (last && last > line && (last[1] == '\n' || last[1] == '\0')) { *last = '\0'; last = strrchr(line, ' '); }
        if (last) drops += strtoull(last + 1, NULL, 10);
    }
    fclose(f);
    return drops;
}


static int mk_udp_client(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    return fd;
}

/* The ready hook (netloop.h): when it runs, the listener must already take
 * connections -- a managed box claims its binding from it, so an activated
 * binding always names a box that is serving. `ctx` is the loop's loop_arg, whose
 * view names the port the kernel gave it. */
static int g_ready_calls, g_ready_connected;
static void on_ready(void *ctx) {
    struct loop_arg *a = ctx;
    int port = __atomic_load_n(&a->view.proto_port, __ATOMIC_ACQUIRE);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)port);
    /* The loop has not served a cycle yet, so this is the kernel's backlog
     * accepting it: which is what "the listener is bound" means. */
    g_ready_connected = port > 0 && fd >= 0 && connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0;
    if (fd >= 0) close(fd);
    oc_netloop_set_ready(NULL, NULL);   /* the other loops in this suite are not asked */
    __atomic_add_fetch(&g_ready_calls, 1, __ATOMIC_RELEASE);
}

static void *loop_thread(void *p) {
    struct loop_arg *a = (struct loop_arg *)p;
    /* The daemon loads config once in main() before serving; here the test is the
     * startup owner, so load it after the test's setenv() and before the loop. */
    char cfgerr[128];
    oc_config_load(cfgerr, sizeof cfgerr);
    oc_netloop_run_ex(0, a->srv, a->dbw, &a->stop, &a->view);
    return NULL;
}

/* Start a loop serving `srv` and `dbw` on a port the kernel picks, and wait
 * (on the loop's own report, not a sleep) until it listens -- and, with
 * `health`, until its health port does too (oc_netloop_set_health_port(0)
 * first). The protocol port, also in a->port; 0 if the loop did not come up. */
static int start_loop(struct loop_arg *a, pthread_t *th, oc_tls_server *srv, oc_dbwriter *dbw, int health) {
    memset(a, 0, sizeof *a);
    a->srv = srv; a->dbw = dbw;
    if (pthread_create(th, NULL, loop_thread, a) != 0) return 0;
    oc_netloop_view *v = &a->view;
    int up = WAIT_UNTIL(__atomic_load_n(&v->ended, __ATOMIC_ACQUIRE) ||
                        (__atomic_load_n(&v->proto_port, __ATOMIC_ACQUIRE) &&
                         (!health || __atomic_load_n(&v->health_port, __ATOMIC_ACQUIRE))));
    if (!up || __atomic_load_n(&v->ended, __ATOMIC_ACQUIRE)) return 0;
    a->port = __atomic_load_n(&v->proto_port, __ATOMIC_ACQUIRE);
    return a->port;
}

/* The loop's open connections, as it counts them for the per-address cap. */
static int loop_conns(struct loop_arg *a) { return __atomic_load_n(&a->view.open_conns, __ATOMIC_ACQUIRE); }

/* Stop a loop and wait for it. The loop looks at its flag between turns, and an
 * idle one takes a turn only every half second, so a connection to its port
 * wakes it now rather than whenever that comes round. */
static void stop_loop(struct loop_arg *a, pthread_t th) {
    __atomic_store_n(&a->stop, 1, __ATOMIC_RELEASE);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)a->port);
    if (fd >= 0) { (void)connect(fd, (struct sockaddr *)&sa, sizeof sa); close(fd); }
    pthread_join(th, NULL);
}

/* A connected + TLS-handshaked client. */
/* `port` and `pin`: the daemon it was opened to, for the sign-in page (do_auth). */
typedef struct { int fd; oc_tls_client cli; oc_tls_conn conn; oc_framebuf fb; int port; const uint8_t *pin; } client;

static oc_tls_status handshake_blocking(oc_tls_conn *c) {
    for (;;) {
        oc_tls_status st = oc_tls_handshake(c);
        if (st == OC_TLS_WANT_READ || st == OC_TLS_WANT_WRITE) continue;
        return st;
    }
}

/* One connect to `addr`: 1 with the socket in *fd, or 0. */
static int try_connect(int *fd, const struct sockaddr *addr, socklen_t alen) {
    int s = socket(addr->sa_family, SOCK_STREAM, 0);
    if (s < 0) return 0;
    if (connect(s, addr, alen) == 0) {
        int one = 1;   /* as a client's: a small write goes now, not after the last one's ACK */
        if (addr->sa_family == AF_INET || addr->sa_family == AF_INET6) setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        *fd = s; return 1;
    }
    close(s);
    return 0;
}

/* `prefix` (may be NULL) is written to the socket before TLS begins — what a TCP
 * forwarder's PROXY header is. */
static int g_client_v6;   /* clients connect to ::1 instead of 127.0.0.1 */

static int client_open_with(client *c, int port, const uint8_t *pin,
                            const uint8_t *prefix, size_t prefix_len) {
    struct sockaddr_storage addr;
    socklen_t alen;
    memset(&addr, 0, sizeof addr);
    if (g_client_v6) {
        struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&addr;
        a6->sin6_family = AF_INET6; a6->sin6_addr = in6addr_loopback; a6->sin6_port = htons((uint16_t)port);
        alen = sizeof *a6;
    } else {
        struct sockaddr_in *a4 = (struct sockaddr_in *)&addr;
        a4->sin_family = AF_INET; a4->sin_addr.s_addr = htonl(INADDR_LOOPBACK); a4->sin_port = htons((uint16_t)port);
        alen = sizeof *a4;
    }
    c->fd = -1;
    /* The loop listens before a test is given its port (start_loop), so a
     * refused connect is not "not up yet"; the short deadline only rides out
     * a full backlog. */
    WAIT_UNTIL(try_connect(&c->fd, (struct sockaddr *)&addr, alen));
    if (c->fd < 0) return -1;
    /* Reads block until their frame comes. A frame that never comes is a hang,
     * which the runner stops, naming the suite and the last check it passed
     * (tests/main.c), rather than a twenty-minute silence. */
    if (prefix && write(c->fd, prefix, prefix_len) != (ssize_t)prefix_len) return -1;
    /* Concurrent TLS setup across threads (test_concurrent_load opens 8 clients
     * at once) is safe: the vendored mbedTLS is built with MBEDTLS_THREADING. */
    if (oc_tls_client_init(&c->cli, pin) != 0) return -1;
    if (oc_tls_conn_init(&c->conn, &c->cli.conf, c->fd) != 0) return -1;
    if (handshake_blocking(&c->conn) != OC_TLS_OK) return -1;
    oc_framebuf_init(&c->fb);
    return 0;
}

static int client_open(client *c, int port, const uint8_t *pin) {
    c->port = port; c->pin = pin;
    return client_open_with(c, port, pin, NULL, 0);
}

/* The ALPN list an ordinary HTTPS client offers — curl's default, and what a
 * webhook sender such as GitHub presents. Deliberately not "no ALPN": offering
 * nothing is the one shape that never exercised the server's ALPN selection,
 * which is how a server list of oc/1 alone (refusing every real sender with
 * `no_application_protocol`) went unnoticed here. */
static const char *http_alpn[] = { "h2", OC_ALPN_HTTP11, NULL };

/* Open a TLS connection as such a client, so the daemon routes it to the HTTP
 * handler (ARCH-54) — used to drive the webhook endpoint. */
static int http_client_open(client *c, int port, const uint8_t *pin) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    c->fd = -1;
    WAIT_UNTIL(try_connect(&c->fd, (struct sockaddr *)&addr, sizeof addr));   /* as client_open_with */
    if (c->fd < 0) return -1;
    if (oc_tls_client_init_ex(&c->cli, pin, http_alpn) != 0) return -1;
    if (oc_tls_conn_init(&c->conn, &c->cli.conf, c->fd) != 0) return -1;
    if (handshake_blocking(&c->conn) != OC_TLS_OK) return -1;
    oc_framebuf_init(&c->fb);
    return 0;
}

/* Read the full HTTP response (until the server closes) into `buf` -- or what
 * came within twenty seconds, the suite's read deadline, so an answer that never
 * comes fails the check instead of hanging the suite. */
static size_t http_read_response(client *c, char *buf, size_t cap) {
    size_t total = 0;
    struct timeval t0, t; gettimeofday(&t0, NULL);
    while (total < cap - 1) {
        size_t n = 0;
        oc_tls_status st = oc_tls_read(&c->conn, (uint8_t *)buf + total, cap - 1 - total, &n);
        gettimeofday(&t, NULL);
        if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_usec - t0.tv_usec) / 1000 > 20000) break;
        if (st == OC_TLS_WANT_READ || st == OC_TLS_WANT_WRITE) continue;
        if (n == 0) break;                 /* closed */
        total += n;
        if (st != OC_TLS_OK) break;
    }
    buf[total] = '\0';
    return total;
}

static void client_close(client *c) {
    oc_framebuf_free(&c->fb);
    oc_tls_conn_free(&c->conn);
    oc_tls_client_free(&c->cli);
    close(c->fd);
}

static int write_all(oc_tls_conn *c, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        size_t n = 0;
        if (oc_tls_write(c, buf + sent, len - sent, &n) != OC_TLS_OK) return -1;
        sent += n;
    }
    return 0;
}

static int read_frame_raw(client *c, oc_header *hdr, oc_rbuf *payload) {
    for (;;) {
        const uint8_t *frame; size_t flen;
        int r = oc_framebuf_next(&c->fb, &frame, &flen);
        if (r == 1) return oc_parse_frame(frame, flen, hdr, payload) == OC_OK ? 0 : -1;
        if (r < 0) return -1;
        uint8_t buf[4096]; size_t n = 0;
        if (oc_tls_read(&c->conn, buf, sizeof buf, &n) != OC_TLS_OK) return -1;
        if (oc_framebuf_push(&c->fb, buf, n) != 0) return -1;
    }
}

/* Presence/typing are tenant-wide async notifications the server may inject into
 * any connection at any time (a peer coming online, a member typing). Verticals
 * that aren't testing presence use this wrapper so those frames don't desync
 * their expected read stream; the presence/typing test uses read_frame_raw. */
static int read_frame(client *c, oc_header *hdr, oc_rbuf *payload) {
    for (;;) {
        int r = read_frame_raw(c, hdr, payload);
        if (r != 0) return r;
        /* Also skip the post-AUTH_OK WORKSPACE_INFO and TTS_INFO pushes (like
         * presence/typing, they arrive unsolicited and would desync a fixed
         * expected-frame stream). */
        if (hdr->msg_type != OC_MSG_PRESENCE_UPDATE &&
            hdr->msg_type != OC_MSG_TYPING_UPDATE &&
            hdr->msg_type != OC_MSG_WORKSPACE_INFO &&
            hdr->msg_type != OC_MSG_WORKSPACE_SETTINGS &&
            hdr->msg_type != OC_MSG_READ_CURSOR &&     /* seen-by, beside reads (REQ-090) */
            hdr->msg_type != OC_MSG_SERVER_BUILD &&
            hdr->msg_type != OC_MSG_CAPABILITIES &&
            hdr->msg_type != OC_MSG_TTS_INFO &&
            hdr->msg_type != OC_MSG_STT_INFO &&
            hdr->msg_type != OC_MSG_CALL_STATE &&
            hdr->msg_type != OC_MSG_CHANNEL_GROUPS &&  /* beside every CHANNEL_INFO (REQ-309) */
            hdr->msg_type != OC_MSG_GROUP_INFO &&      /* the groups, unasked after a sign-in's */
            hdr->msg_type != OC_MSG_GROUPS_END &&      /*   user list (REQ-307) */
            hdr->msg_type != OC_MSG_ALERTS_SUMMARY &&  /* an owner's or admin's, at sign-in (REQ-263) */
            hdr->msg_type != OC_MSG_PROFILE_FIELDS &&  /* the workspace's own, at sign-in and on a change */
            /* Every live message frame is followed by its ACTION (REQ-058,
             * ARCH-115); the action verticals read them with read_frame_raw. */
            hdr->msg_type != OC_MSG_ACTION)
            return 0;
    }
}

static int send_hello(client *c, uint16_t mn, uint16_t mx) {
    uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_hello h = { mn, mx, oc_slice_str("itest") };
    if (oc_encode_hello(&w, &h) != OC_OK) return -1;
    return write_all(&c->conn, buf, w.len);
}

static int do_handshake(client *c) {
    /* Track the codec, not a literal: hardcoding 1 here meant a protocol bump
     * failed this test rather than the mismatch it is supposed to detect. */
    if (send_hello(c, OC_PROTOCOL_VERSION, OC_PROTOCOL_VERSION) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_WELCOME) return -1;
    oc_welcome wel;
    if (oc_decode_welcome(&p, &wel) != OC_OK) return -1;
    /* The daemon follows WELCOME with AUTH_CHALLENGE advertising its methods. */
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_AUTH_CHALLENGE) return -1;
    oc_auth_challenge ch;
    if (oc_decode_auth_challenge(&p, &ch) != OC_OK) return -1;
    for (uint8_t i = 0; i < ch.n_sources; i++)
        if (ch.sources[i].kind == OC_SOURCE_LOCAL) return 0;
    return -1;
}

/* What the last do_auth was told of voice input: the capability, and the cap. */
/* Atomic: the load test's clients sign in side by side and each records what
 * it was told; the single-client tests read it afterwards. */
static _Atomic int      g_auth_stt;
static _Atomic uint32_t g_auth_stt_max_ms;

static _Atomic int g_auth_summarize;   /* the last sign-in was told "summarize" (REQ-310) */
static _Atomic int g_auth_polls;       /* ... and "polls" (REQ-225) */
static _Atomic int g_auth_export;      /* ... and "h264-export" (ARCH-135) */
static _Atomic int g_auth_callrec;     /* ... and "call-recording" (CALLS.md §8) */
static oc_alerts_summary g_auth_alerts;   /* what the last owner's or admin's sign-in was told */
/* Sign `c` in as a person does (AUTH.md §8.10): the page, then the token on
 * AUTH; the post-auth pushes drained, so the stream is positional after. */
/* The last sign-in's WORKSPACE_SETTINGS: up to 8 key/value pairs. */
static char g_auth_settings[OC_WS_SETTINGS_MAX][2][128];
/* The WORKSPACE_ADDRESS the last do_auth was sent, or "" when none was. */
static char g_auth_address[256];
static int  g_auth_settings_n;

static int do_auth(client *c, const char *user, const char *pass, uint64_t *user_id) {
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP], why[256];
    if (oc_test_signin("127.0.0.1", c->port, c->pin, user, pass,
                       tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) return -1;
    uint8_t buf[8192]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_auth a = { OC_AUTH_OIDC, oc_slice_str("local"), oc_slice_str(tok), oc_slice_str(ver), { NULL, 0 } };
    if (oc_encode_auth(&w, OC_PROTOCOL_VERSION, &a) != 0) return -1;
    if (write_all(&c->conn, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_AUTH_OK) return -1;
    oc_auth_ok ok;
    if (oc_decode_auth_ok(&p, &ok) != OC_OK) return -1;
    *user_id = ok.user_id;
    /* The daemon pushes WORKSPACE_INFO immediately after AUTH_OK (before the
     * presence snapshot). Consume it here so both read_frame and the raw
     * presence/typing test start from a clean stream. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_WORKSPACE_INFO) return -1;
    {
        /* It tells the client the video cap its recorder stays within: the
         * default here, as nothing sets OPENCHIME_MAX_VIDEO_SIZE (REQ-164). */
        oc_workspace_info wi;
        if (oc_decode_workspace_info(&p, &wi) != OC_OK || wi.max_video_size != 160ull * 1024 * 1024) return -1;
    }
    /* Then the workspace's settings, read-only (CONFIG.md's client-visible
     * rows), kept for the test that checks them. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_WORKSPACE_SETTINGS) return -1;
    {
        oc_workspace_settings ws;
        if (oc_decode_workspace_settings(&p, &ws) != OC_OK) return -1;
        g_auth_settings_n = 0;
        for (uint8_t k = 0; k < ws.count && k < OC_WS_SETTINGS_MAX; k++) {
            snprintf(g_auth_settings[k][0], sizeof g_auth_settings[k][0], "%.*s", (int)ws.keys[k].len, (const char *)ws.keys[k].ptr);
            snprintf(g_auth_settings[k][1], sizeof g_auth_settings[k][1], "%.*s", (int)ws.values[k].len, (const char *)ws.values[k].ptr);
            g_auth_settings_n++;
        }
    }
    /* Then where the workspace is now, when it has an address: a managed
     * address, or a name adopted from central (TLS.md) -- kept for its test. */
    g_auth_address[0] = '\0';
    if (read_frame_raw(c, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OC_MSG_WORKSPACE_ADDRESS) {
        oc_workspace_address wa;
        if (oc_decode_workspace_address(&p, &wa) != OC_OK || wa.address.len >= sizeof g_auth_address) return -1;
        memcpy(g_auth_address, wa.address.ptr, wa.address.len);
        g_auth_address[wa.address.len] = '\0';
        if (read_frame_raw(c, &hdr, &p) != 0) return -1;
    }
    /* Then which build the daemon is (About in a client): always, and never empty. */
    if (hdr.msg_type != OC_MSG_SERVER_BUILD) return -1;
    {
        oc_server_build sb;
        if (oc_decode_server_build(&p, &sb) != OC_OK || sb.build.len == 0) return -1;
    }
    /* Then what this daemon offers (REQ-295), told to every client at auth. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_CAPABILITIES) return -1;
    {
        oc_capabilities cp;
        if (oc_decode_capabilities(&p, &cp) != OC_OK) return -1;
        g_auth_stt = 0;
        g_auth_summarize = 0;
        g_auth_polls = 0;
        g_auth_export = 0;
        g_auth_callrec = 0;
        for (uint8_t k = 0; k < cp.count; k++) {
            if (cp.names[k].len == strlen(OC_CAP_CALL_RECORDING) &&
                memcmp(cp.names[k].ptr, OC_CAP_CALL_RECORDING, cp.names[k].len) == 0) g_auth_callrec = 1;
            if (cp.names[k].len == strlen(OC_CAP_H264_EXPORT) &&
                memcmp(cp.names[k].ptr, OC_CAP_H264_EXPORT, cp.names[k].len) == 0) g_auth_export = 1;
            if (cp.names[k].len == strlen(OC_CAP_POLLS) &&
                memcmp(cp.names[k].ptr, OC_CAP_POLLS, cp.names[k].len) == 0) g_auth_polls = 1;
            if (cp.names[k].len == 3 && memcmp(cp.names[k].ptr, OC_CAP_STT, 3) == 0) g_auth_stt = 1;
            if (cp.names[k].len == strlen(OC_CAP_SUMMARIZE) &&
                memcmp(cp.names[k].ptr, OC_CAP_SUMMARIZE, cp.names[k].len) == 0) g_auth_summarize = 1;
        }
    }
    /* Then read-aloud's voices, sent whether or not it is offered. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_TTS_INFO) return -1;
    { oc_tts_info ti; if (oc_decode_tts_info(&p, &ti) != OC_OK) return -1; }
    /* Then voice input's recognizer, likewise sent whether or not it is offered. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_STT_INFO) return -1;
    { oc_stt_info si; if (oc_decode_stt_info(&p, &si) != OC_OK) return -1; g_auth_stt_max_ms = si.max_segment_ms; }
    /* Then the pause (REQ-278), which outlives the session that set it and so is
     * told at auth rather than only on request. Asserted, not skipped: a fresh
     * account is not paused, and reading it here keeps every later test's stream
     * positional. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_SNOOZE) return -1;
    { oc_snooze sn; if (oc_decode_snooze(&p, &sn) != OC_OK) return -1; }
    /* Then, for an owner or admin only, the daemon's critical failures (REQ-263). */
    if (ok.role == OC_ROLE_OWNER || ok.role == OC_ROLE_ADMIN) {
        if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_ALERTS_SUMMARY) return -1;
        oc_alerts_summary sm;
        if (oc_decode_alerts_summary(&p, &sm) != OC_OK) return -1;
        g_auth_alerts = sm;
    }
    /* Then the workspace's own profile fields, always, empty when it has none. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_PROFILE_FIELDS) return -1;
    {
        oc_profile_field pf[OC_MAX_PROFILE_FIELDS]; uint8_t npf = 0;
        if (oc_decode_profile_fields(&p, pf, &npf) != OC_OK) return -1;
    }
    return 0;
}

static void test_version_reject(int port, const uint8_t *pin) {
    client c;
    CHECK(client_open(&c, port, pin) == 0);
    CHECK(send_hello(&c, OC_PROTOCOL_VERSION + 1, OC_PROTOCOL_VERSION + 1) == 0);  /* too new */
    oc_header hdr; oc_rbuf p;
    CHECK(read_frame(&c, &hdr, &p) == 0);
    CHECK(hdr.msg_type == OC_MSG_REJECT);
    oc_reject rej;
    CHECK(oc_decode_reject(&p, &rej) == OC_OK);
    CHECK(rej.code == OC_ERR_VERSION_TOO_NEW);
    client_close(&c);

    /* And the previous version is refused as TOO_OLD. This is what a version
     * bump has to buy to be worth making: v8 reassigned TYPING/TYPING_UPDATE to
     * 0x007E/0x007F, so a v7 peer's TYPING frame would arrive as PROFILE_INFO —
     * the daemon advertises min == max == OC_PROTOCOL_VERSION precisely so that
     * pair never reaches a decoder. */
    client d;
    CHECK(client_open(&d, port, pin) == 0);
    CHECK(send_hello(&d, OC_PROTOCOL_VERSION - 1, OC_PROTOCOL_VERSION - 1) == 0);
    CHECK(read_frame(&d, &hdr, &p) == 0);
    CHECK(hdr.msg_type == OC_MSG_REJECT);
    CHECK(oc_decode_reject(&p, &rej) == OC_OK);
    CHECK(rej.code == OC_ERR_VERSION_TOO_OLD);
    client_close(&d);
}

/* Edit + delete over the wire (REQ-032/051/052): the author edits, the fan-out
 * reaches every member, an owner moderator-deletes another user's message, and a
 * follow-up edit on the tombstone is refused with a non-fatal ERROR. */
static void test_edit_delete_vertical(int port, const uint8_t *pin) {
    client a, b;   /* a = owner (moderator), b = author */
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);   /* owner */
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);        /* member */

    /* bob sends; learn the id from his SEND_ACK, and drain both members' BROADCAST. */
    uint8_t idem[OC_IDEM_SIZE]; memset(idem, 0x3D, sizeof idem);
    uint8_t buf[256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = 1; memcpy(s.idem, idem, OC_IDEM_SIZE);
    s.body = oc_slice_str("first draft");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(write_all(&b.conn, buf, w.len) == 0);

    uint64_t mid = 0;
    for (int i = 0; i < 2; i++) {
        oc_header hdr; oc_rbuf p; CHECK(read_frame(&b, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) {
            oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK);
            mid = ack.message_id;
        }
    }
    CHECK(mid != 0);
    { oc_header hdr; oc_rbuf p; CHECK(read_frame(&a, &hdr, &p) == 0);
      CHECK(hdr.msg_type == OC_MSG_BROADCAST); }

    /* bob edits his own message -> both members receive MSG_EDITED, new body. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_edit e = { 1, mid, oc_slice_str("second draft") };
    CHECK(oc_encode_edit(&w, OC_PROTOCOL_VERSION, &e) == OC_OK);
    CHECK(write_all(&b.conn, buf, w.len) == 0);
    for (int who = 0; who < 2; who++) {
        client *cc = who ? &a : &b;
        oc_header hdr; oc_rbuf p; CHECK(read_frame(cc, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OC_MSG_MSG_EDITED);
        oc_msg_edited m; CHECK(oc_decode_msg_edited(&p, &m) == OC_OK);
        CHECK(m.message_id == mid && m.author_id == ub);
        CHECK(m.body.len == 12 && memcmp(m.body.ptr, "second draft", 12) == 0);   /* contract: the test's own input, echoed */
    }

    /* alice (owner) moderator-deletes bob's message -> both get MSG_DELETED with
     * deleted_by == alice, author == bob (self vs moderator, REQ-032). */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_delete d = { 1, mid };
    CHECK(oc_encode_delete(&w, OC_PROTOCOL_VERSION, &d) == OC_OK);
    CHECK(write_all(&a.conn, buf, w.len) == 0);
    for (int who = 0; who < 2; who++) {
        client *cc = who ? &a : &b;
        oc_header hdr; oc_rbuf p; CHECK(read_frame(cc, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OC_MSG_MSG_DELETED);
        oc_msg_deleted m; CHECK(oc_decode_msg_deleted(&p, &m) == OC_OK);
        CHECK(m.message_id == mid && m.author_id == ub && m.deleted_by == ua);
    }

    /* A follow-up edit on the tombstone is refused with a non-fatal ERROR whose
     * context echoes the offending message id (8 bytes, big-endian). */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_edit e2 = { 1, mid, oc_slice_str("third") };
    CHECK(oc_encode_edit(&w, OC_PROTOCOL_VERSION, &e2) == OC_OK);
    CHECK(write_all(&b.conn, buf, w.len) == 0);
    { oc_header hdr; oc_rbuf p; CHECK(read_frame(&b, &hdr, &p) == 0);
      CHECK(hdr.msg_type == OC_MSG_ERROR);
      oc_error er; CHECK(oc_decode_error(&p, &er) == OC_OK);
      CHECK(er.code == OC_ERR_UNKNOWN_MESSAGE && er.fatal == 0);
      CHECK(er.context.len == 8);
      uint64_t ctx = 0; for (int i = 0; i < 8; i++) ctx = (ctx << 8) | er.context.ptr[i];
      CHECK(ctx == mid);
    }

    client_close(&a);
    client_close(&b);
}

static int send_frame(client *c, const uint8_t *buf, size_t len) {
    return write_all(&c->conn, buf, len);
}

/* Channel management over the wire (REQ-031/033/050): create a private channel,
 * a non-member is refused, an invite grants access + pushes CHANNEL_INFO to the
 * invitee, both members then exchange a BROADCAST, and a third user never sees
 * the private channel in LIST_CHANNELS. */
static int read_type(client *c, uint16_t type, oc_header *hdr, oc_rbuf *p);   /* below */

/* A channel's managers over the wire (REQ-036b): the creator is named in the
 * channel's state, and a grant reaches the channel's other members as a
 * CHANNEL_INFO naming the new manager. */
static void test_channel_managers_vertical(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[256]; oc_wbuf w; oc_header hdr; oc_rbuf p;

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_channel cch = { oc_slice_str("mgr-room"), 1 };
    CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cch) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    static oc_channel_info info;
    CHECK(oc_decode_channel_info(&p, &info) == OC_OK);
    CHECK(info.creator_id == ua && info.n_managers == 1 && info.managers[0] == ua);
    uint64_t cid = info.channel_id;

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_channel_ref jr = { cid };
    CHECK(oc_encode_join_channel(&w, OC_PROTOCOL_VERSION, &jr) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);

    /* alice names bob: her ack and his push both name him. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_channel_member_op mo = { cid, ub };
    CHECK(oc_encode_channel_add_manager(&w, OC_PROTOCOL_VERSION, &mo) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    CHECK(oc_decode_channel_info(&p, &info) == OC_OK && info.channel_id == cid && info.n_managers == 2);
    CHECK(read_type(&b, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    CHECK(oc_decode_channel_info(&p, &info) == OC_OK && info.channel_id == cid);
    int named = 0;
    for (uint16_t i = 0; i < info.n_managers; i++) if (info.managers[i] == ub) named = 1;
    CHECK(named);

    client_close(&a);
    client_close(&b);
}

static void test_channels_vertical(int port, const uint8_t *pin) {
    client a, b, cc;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(client_open(&cc, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    CHECK(do_handshake(&cc) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&cc, "carol", "pw", &uc) == 0);

    uint8_t buf[256]; oc_wbuf w;
    oc_header hdr; oc_rbuf p;

    /* alice creates a private channel and auto-joins. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_channel cch = { oc_slice_str("war-room"), 0 };
    CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cch) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
    oc_channel_info info; CHECK(oc_decode_channel_info(&p, &info) == OC_OK);
    CHECK(info.is_public == 0 && info.joined == 1);
    uint64_t cid = info.channel_id;

    /* bob is not a member: his SEND is refused with a non-fatal NOT_A_MEMBER. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s1 = {0}; s1.channel_id = cid; memset(s1.idem, 0x11, OC_IDEM_SIZE);
    s1.body = oc_slice_str("intruding");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s1) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ERROR);
    oc_error er; CHECK(oc_decode_error(&p, &er) == OC_OK);
    CHECK(er.code == OC_ERR_NOT_A_MEMBER && er.fatal == 0);

    /* alice invites bob: alice gets a CHANNEL_INFO ack, bob gets a pushed one. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_channel_member_op inv = { cid, ub };
    CHECK(oc_encode_invite_to_channel(&w, OC_PROTOCOL_VERSION, &inv) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
    oc_channel_info pushed; CHECK(oc_decode_channel_info(&p, &pushed) == OC_OK);
    CHECK(pushed.channel_id == cid && pushed.joined == 1);

    /* Now bob posts to the private channel; both members receive the BROADCAST.
     * His @channel reaches them under the workspace's default rule (REQ-221),
     * and the frame says so. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s2 = {0}; s2.channel_id = cid; memset(s2.idem, 0x22, OC_IDEM_SIZE);
    s2.body = oc_slice_str("@channel war plans");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s2) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    /* By type: bob was just told, in his DM with the workspace, that alice
     * added him, and everyone connected was told the workspace's sender
     * (USER_LIST) when that notice made it. */
    uint64_t bmid = 0;
    if (read_type(&b, OC_MSG_SEND_ACK, &hdr, &p) == 0) {
        oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK); bmid = ack.message_id;
    }
    CHECK(bmid != 0);
    CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0);
    oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    CHECK(bc.channel_id == cid && bc.author_id == ub && bc.message_id == bmid);
    CHECK(bc.broadcast_stored == 1);

    /* carol (a non-member) never sees the private channel in LIST_CHANNELS. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_channels(&w, OC_PROTOCOL_VERSION) == OC_OK);
    CHECK(send_frame(&cc, buf, w.len) == 0);
    CHECK(read_type(&cc, OC_MSG_CHANNEL_LIST, &hdr, &p) == 0);
    oc_channel_list_entry ents[64]; uint16_t n = 0;
    CHECK(oc_decode_channel_list(&p, ents, 64, &n) == OC_OK);
    int saw_private = 0, saw_general = 0;
    for (uint16_t i = 0; i < n && i < 64; i++) {
        if (ents[i].channel_id == cid) saw_private = 1;
        if (ents[i].channel_id == 1)   saw_general = 1;
    }
    CHECK(saw_general == 1 && saw_private == 0);

    client_close(&a);
    client_close(&b);
    client_close(&cc);
}

/* Threads over the wire (REQ-060): a reply is delivered as THREAD_REPLY (never a
 * BROADCAST in the main scroll), LIST_THREAD streams the replies + a THREAD
 * terminator, and a reconnect backfill carries a THREAD_META for the parent. */
static void test_threads_vertical(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    /* A third member who never touches the thread. THREAD_REPLY's `participant`
     * byte is per-recipient (REQ-061) and the fan-out encodes the frame twice to
     * carry it, so proving it needs someone the answer differs for. */
    client d;
    CHECK(client_open(&d, port, pin) == 0);
    CHECK(do_handshake(&d) == 0);
    uint64_t ud = 0;
    CHECK(do_auth(&d, "carol", "pw", &ud) == 0);

    uint8_t buf[256]; oc_wbuf w; oc_header hdr; oc_rbuf p;

    /* alice posts a top-level message; learn its id, drain both BROADCASTs. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = 1; memset(s.idem, 0x71, OC_IDEM_SIZE);
    s.body = oc_slice_str("thread root");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint64_t mid = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) { oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK); mid = ack.message_id; }
    }
    CHECK(mid != 0);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_BROADCAST);
    CHECK(read_frame(&d, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_BROADCAST);

    /* bob replies: he gets a SEND_ACK, and every member gets a THREAD_REPLY (not
     * a BROADCAST — the reply stays out of the main scroll). */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send_reply sr = {0}; sr.channel_id = 1; memset(sr.idem, 0x72, OC_IDEM_SIZE);
    sr.parent_id = mid; sr.body = oc_slice_str("first reply");
    CHECK(oc_encode_send_reply(&w, OC_PROTOCOL_VERSION, &sr) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    oc_thread_reply tr = {0};
    for (int i = 0; i < 2; i++) {          /* bob: SEND_ACK + THREAD_REPLY */
        CHECK(read_frame(&b, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OC_MSG_SEND_ACK || hdr.msg_type == OC_MSG_THREAD_REPLY);
        if (hdr.msg_type == OC_MSG_THREAD_REPLY) {
            CHECK(oc_decode_thread_reply(&p, &tr) == OC_OK);
            CHECK(tr.participant == 1);    /* he wrote the reply */
        }
    }
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_THREAD_REPLY);
    CHECK(oc_decode_thread_reply(&p, &tr) == OC_OK);
    CHECK(tr.parent_id == mid && tr.author_id == ub && tr.reply_count == 1);
    CHECK(tr.body.len == 11 && memcmp(tr.body.ptr, "first reply", 11) == 0);   /* contract: the test's own input, echoed */
    CHECK(tr.participant == 1);            /* alice wrote the root */
    /* The same reply, the same instant, the other answer: carol is in the
     * channel and not in the thread. One encoding could not have carried both,
     * which is the whole reason the fan-out encodes two. */
    CHECK(read_frame(&d, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_THREAD_REPLY);
    oc_thread_reply trc = {0};
    CHECK(oc_decode_thread_reply(&p, &trc) == OC_OK);
    CHECK(trc.message_id == tr.message_id);
    CHECK(trc.participant == 0);
    CHECK(trc.body.len == 11 && memcmp(trc.body.ptr, "first reply", 11) == 0);   /* contract: the test's own input, echoed */

    /* Then every member is sent the parent's THREAD_META (REQ-060): the new
     * count, the reply's time and who replied, so an open transcript keeps
     * them without a reload. Read past the reply's ACTION. */
    client *members[3] = { &a, &b, &d };
    for (int k = 0; k < 3; k++) {
        CHECK(read_type(members[k], OC_MSG_THREAD_META, &hdr, &p) == 0);
        oc_thread_meta tm; memset(&tm, 0, sizeof tm);
        CHECK(oc_decode_thread_meta(&p, &tm) == OC_OK);
        CHECK(tm.message_id == mid && tm.reply_count == 1 && tm.last_reply_at == tr.server_time);
        CHECK(tm.n_repliers == 1 && tm.repliers[0] == ub);
    }

    /* alice opens the thread: the reply is streamed, then a THREAD terminator. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_list_thread lt = { 1, mid };
    CHECK(oc_encode_list_thread(&w, OC_PROTOCOL_VERSION, &lt) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_THREAD_REPLY);
    CHECK(oc_decode_thread_reply(&p, &tr) == OC_OK && tr.parent_id == mid);
    /* A replay reports participation truthfully — it is the same question, and
     * the client suppresses its own toasts for history it asked for. */
    CHECK(tr.participant == 1);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_THREAD);
    oc_thread th; CHECK(oc_decode_thread(&p, &th) == OC_OK);
    CHECK(th.parent_id == mid && th.count == 1);

    /* A reconnecting member backfills the channel: the parent replays as a
     * BROADCAST followed by a THREAD_META carrying its reply count. */
    client c;
    CHECK(client_open(&c, port, pin) == 0);
    CHECK(do_handshake(&c) == 0);
    uint64_t uc = 0;
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_cursor cur = { 1, 0 };
    oc_backfill_request req = { 1, &cur };
    CHECK(oc_encode_backfill_request(&w, OC_PROTOCOL_VERSION, &req) == OC_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    int saw_meta = 0;
    for (int i = 0; i < 3000; i++) {
        CHECK(read_frame(&c, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_BROADCAST) { oc_broadcast bx; CHECK(oc_decode_broadcast(&p, &bx) == OC_OK); }
        else if (hdr.msg_type == OC_MSG_THREAD_META) {
            oc_thread_meta tm; CHECK(oc_decode_thread_meta(&p, &tm) == OC_OK);
            if (tm.message_id == mid) { saw_meta = 1; CHECK(tm.reply_count == 1 && tm.n_repliers == 1 && tm.repliers[0] == ub); }
        } else if (hdr.msg_type == OC_MSG_REACTION_UPDATED) {
            /* A backfill also carries the reaction state of what it replays, so
             * reactions survive a reload on a client that caches nothing. */
            oc_reaction_updated ru; CHECK(oc_decode_reaction_updated(&p, &ru) == OC_OK);
        } else if (hdr.msg_type == OC_MSG_BACKFILL_DONE) break;
        else CHECK(0 /* unexpected frame during backfill */);
    }
    CHECK(saw_meta == 1);

    client_close(&a);
    client_close(&b);
    client_close(&c);
    client_close(&d);
}

static int read_type(client *c, uint16_t type, oc_header *hdr, oc_rbuf *p);   /* below */

/* The next frame on the wire, raw, must be the ACTION for `mid`: the daemon
 * follows every live message frame with exactly one, and the client relies on
 * nothing coming between them (REQ-058, ARCH-115). */
static int next_is_action(client *c, uint64_t mid, uint32_t start, uint32_t len) {
    oc_header hdr; oc_rbuf p;
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_ACTION) return 0;
    oc_action ac;
    if (oc_decode_action(&p, &ac) != OC_OK) return 0;
    return ac.message_id == mid && ac.text_start == start && ac.text_len == len;
}

/* Read `c`'s frames up to the answer to a request that must fail (LIST_THREAD
 * for a message that does not exist): a fence, after which the connection has
 * been sent everything earlier work produced for it. Returns how many
 * THREAD_META frames came before the fence, or -1 when the fence never came. */
static int metas_before_fence(client *c) {
    uint8_t buf[64]; oc_wbuf w; oc_header hdr; oc_rbuf p;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_list_thread lt = { 1, 0x7FFFFFFFFFFFull };
    if (oc_encode_list_thread(&w, OC_PROTOCOL_VERSION, &lt) != OC_OK || send_frame(c, buf, w.len) != 0) return -1;
    int metas = 0;
    for (int i = 0; i < 256; i++) {
        if (read_frame_raw(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OC_MSG_THREAD_META) metas++;
        if (hdr.msg_type == OC_MSG_ERROR) return metas;
    }
    return -1;
}

/* The parent's THREAD_META, live (REQ-060): every member of the channel is
 * sent it after a reply is posted, after the reply's THREAD_REPLY and ACTION,
 * and after a reply is deleted, after the MSG_DELETED, with the repliers worked
 * out again. A member of another channel is sent neither, and a top-level
 * message's delete sends none. */
static void test_thread_meta_vertical(int port, const uint8_t *pin) {
    client a, b, cc, r;
    uint64_t ua = 0, ub = 0, uc = 0, ur = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(client_open(&cc, port, pin) == 0 && do_handshake(&cc) == 0 && do_auth(&cc, "carol", "pw", &uc) == 0);
    /* Someone in the workspace, not in the channel the thread is in. */
    CHECK(client_open(&r, port, pin) == 0 && do_handshake(&r) == 0 && do_auth(&r, "tm-outsider", "pw-tmo", &ur) == 0);
    uint8_t buf[256]; oc_wbuf w; oc_header hdr; oc_rbuf p;

    /* Alice's private channel, with Bob and Carol in it. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_channel cch = { oc_slice_str("repliers-room"), 0 };
    CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cch) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    oc_channel_info info; CHECK(oc_decode_channel_info(&p, &info) == OC_OK);
    uint64_t cid = info.channel_id;
    const uint64_t invitees[2] = { ub, uc };
    client *invited[2] = { &b, &cc };
    for (int k = 0; k < 2; k++) {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_channel_member_op inv = { cid, invitees[k] };
        CHECK(oc_encode_invite_to_channel(&w, OC_PROTOCOL_VERSION, &inv) == OC_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
        CHECK(read_type(invited[k], OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    }

    /* The parent. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = cid; memset(s.idem, 0x91, OC_IDEM_SIZE);
    s.body = oc_slice_str("the parent");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_SEND_ACK, &hdr, &p) == 0);
    oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK);
    uint64_t root = ack.message_id;
    CHECK(read_type(&b, OC_MSG_BROADCAST, &hdr, &p) == 0);
    CHECK(read_type(&cc, OC_MSG_BROADCAST, &hdr, &p) == 0);

    client *members[3] = { &a, &b, &cc };
    /* A reply from Bob, then one from Carol: each member gets the reply, its
     * ACTION, and next the parent's THREAD_META, newest replier first. */
    const uint8_t idem[2] = { 0x92, 0x93 };
    client *author[2] = { &b, &cc };
    uint64_t reply[2] = { 0, 0 };
    for (int n = 0; n < 2; n++) {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_send_reply sr = {0}; sr.channel_id = cid; memset(sr.idem, idem[n], OC_IDEM_SIZE);
        sr.parent_id = root; sr.body = oc_slice_str("a reply");
        CHECK(oc_encode_send_reply(&w, OC_PROTOCOL_VERSION, &sr) == OC_OK && send_frame(author[n], buf, w.len) == 0);
        for (int k = 0; k < 3; k++) {
            CHECK(read_type(members[k], OC_MSG_THREAD_REPLY, &hdr, &p) == 0);
            oc_thread_reply tr; memset(&tr, 0, sizeof tr);
            CHECK(oc_decode_thread_reply(&p, &tr) == OC_OK && tr.parent_id == root);
            reply[n] = tr.message_id;
            CHECK(next_is_action(members[k], tr.message_id, 0, 0));
            CHECK(read_frame_raw(members[k], &hdr, &p) == 0 && hdr.msg_type == OC_MSG_THREAD_META);
            oc_thread_meta tm; memset(&tm, 0, sizeof tm);
            CHECK(oc_decode_thread_meta(&p, &tm) == OC_OK);
            CHECK(tm.message_id == root && tm.reply_count == (uint32_t)(n + 1) && tm.last_reply_at == tr.server_time);
            if (n == 0) CHECK(tm.n_repliers == 1 && tm.repliers[0] == ub);
            else        CHECK(tm.n_repliers == 2 && tm.repliers[0] == uc && tm.repliers[1] == ub);
        }
    }

    /* Carol deletes hers, her only one: each member gets the MSG_DELETED and
     * next the parent's THREAD_META, with Carol gone from the repliers. The
     * count still counts the deleted reply, as it always has. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_delete del = { cid, reply[1] };
    CHECK(oc_encode_delete(&w, OC_PROTOCOL_VERSION, &del) == OC_OK && send_frame(&cc, buf, w.len) == 0);
    for (int k = 0; k < 3; k++) {
        CHECK(read_type(members[k], OC_MSG_MSG_DELETED, &hdr, &p) == 0);
        oc_msg_deleted md; CHECK(oc_decode_msg_deleted(&p, &md) == OC_OK && md.message_id == reply[1]);
        CHECK(read_frame_raw(members[k], &hdr, &p) == 0 && hdr.msg_type == OC_MSG_THREAD_META);
        oc_thread_meta tm; memset(&tm, 0, sizeof tm);
        CHECK(oc_decode_thread_meta(&p, &tm) == OC_OK);
        CHECK(tm.message_id == root && tm.reply_count == 2 && tm.n_repliers == 1 && tm.repliers[0] == ub);
    }

    /* A top-level message's delete is no thread's: no THREAD_META follows. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s2 = {0}; s2.channel_id = cid; memset(s2.idem, 0x94, OC_IDEM_SIZE);
    s2.body = oc_slice_str("on its own");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s2) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_SEND_ACK, &hdr, &p) == 0);
    CHECK(oc_decode_send_ack(&p, &ack) == OC_OK);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_delete del2 = { cid, ack.message_id };
    CHECK(oc_encode_delete(&w, OC_PROTOCOL_VERSION, &del2) == OC_OK && send_frame(&a, buf, w.len) == 0);
    for (int k = 0; k < 3; k++) {
        CHECK(read_type(members[k], OC_MSG_MSG_DELETED, &hdr, &p) == 0);
        CHECK(metas_before_fence(members[k]) == 0);
    }

    /* The member of another channel was sent none of it. */
    CHECK(metas_before_fence(&r) == 0);

    client_close(&a);
    client_close(&b);
    client_close(&cc);
    client_close(&r);
}

/* Actions over the wire (REQ-058, ARCH-115): a send, an edit that makes and
 * unmakes one, a reply, a thread's replay and a backfill, each with the ACTION
 * where the client expects it. */
static void test_action_vertical(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[256]; oc_wbuf w; oc_header hdr; oc_rbuf p;

    /* alice: "/me waves". bob gets the BROADCAST and, next, its ACTION. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = 1; memset(s.idem, 0x81, OC_IDEM_SIZE);
    s.body = oc_slice_str("/me waves");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_BROADCAST, &hdr, &p) == 0);
    oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    uint64_t act = bc.message_id;
    CHECK(next_is_action(&b, act, 4, 5));
    CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0);   /* the author too */
    CHECK(next_is_action(&a, act, 4, 5));

    /* An ordinary message is answered too: "not an action". */
    oc_wbuf_init(&w, buf, sizeof buf);
    memset(s.idem, 0x82, OC_IDEM_SIZE); s.body = oc_slice_str("hello");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_BROADCAST, &hdr, &p) == 0);
    CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    uint64_t plain = bc.message_id;
    CHECK(next_is_action(&b, plain, 0, 0));
    CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0 && next_is_action(&a, plain, 0, 0));

    /* An edit makes one, and another unmakes it. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_edit e = { 1, plain, oc_slice_str("/me hi") };
    CHECK(oc_encode_edit(&w, OC_PROTOCOL_VERSION, &e) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_MSG_EDITED, &hdr, &p) == 0 && next_is_action(&b, plain, 4, 2));
    CHECK(read_type(&a, OC_MSG_MSG_EDITED, &hdr, &p) == 0 && next_is_action(&a, plain, 4, 2));
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_edit e2 = { 1, plain, oc_slice_str("hi") };
    CHECK(oc_encode_edit(&w, OC_PROTOCOL_VERSION, &e2) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_MSG_EDITED, &hdr, &p) == 0 && next_is_action(&b, plain, 0, 0));
    CHECK(read_type(&a, OC_MSG_MSG_EDITED, &hdr, &p) == 0 && next_is_action(&a, plain, 0, 0));

    /* bob replies with one: the THREAD_REPLY, then its ACTION. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send_reply sr = {0}; sr.channel_id = 1; memset(sr.idem, 0x83, OC_IDEM_SIZE);
    sr.parent_id = act; sr.body = oc_slice_str("/me nods");
    CHECK(oc_encode_send_reply(&w, OC_PROTOCOL_VERSION, &sr) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_THREAD_REPLY, &hdr, &p) == 0);
    oc_thread_reply tr; CHECK(oc_decode_thread_reply(&p, &tr) == OC_OK);
    uint64_t rep = tr.message_id;
    CHECK(next_is_action(&a, rep, 4, 4));
    CHECK(read_type(&b, OC_MSG_THREAD_REPLY, &hdr, &p) == 0 && next_is_action(&b, rep, 4, 4));

    /* alice opens the thread: the reply, its action, then the terminator. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_list_thread lt = { 1, act };
    CHECK(oc_encode_list_thread(&w, OC_PROTOCOL_VERSION, &lt) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_THREAD_REPLY, &hdr, &p) == 0);
    CHECK(next_is_action(&a, rep, 4, 4));
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_THREAD);

    /* A reconnect's backfill replays the action -- and only real ones. */
    client c;
    CHECK(client_open(&c, port, pin) == 0);
    CHECK(do_handshake(&c) == 0);
    uint64_t uc = 0;
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_cursor cur = { 1, 0 };
    oc_backfill_request req = { 1, &cur };
    CHECK(oc_encode_backfill_request(&w, OC_PROTOCOL_VERSION, &req) == OC_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    int saw = 0, empty = 0;
    for (int i = 0; i < 3000; i++) {
        CHECK(read_frame_raw(&c, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_ACTION) {
            oc_action ac; CHECK(oc_decode_action(&p, &ac) == OC_OK);
            if (ac.message_id == act) saw = ac.text_start == 4 && ac.text_len == 5;
            if (ac.text_len == 0) empty++;
        } else if (hdr.msg_type == OC_MSG_BACKFILL_DONE) break;
    }
    CHECK(saw == 1);
    CHECK(empty == 0);

    client_close(&a);
    client_close(&b);
    client_close(&c);
}

/* The next frame on the wire, raw, must be the POLL for `mid` (REQ-225),
 * decoded into `out`. */
static int next_is_poll(client *c, uint64_t mid, oc_poll_msg *out) {
    oc_header hdr; oc_rbuf p;
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OC_MSG_POLL) return 0;
    if (oc_decode_poll(&p, out) != OC_OK) return 0;
    return out->message_id == mid;
}

/* Send a VOTE from `c`. */
static int send_vote(client *c, uint64_t mid, const uint8_t *picks, uint8_t n) {
    uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_vote v; memset(&v, 0, sizeof v);
    v.channel_id = 1; v.message_id = mid; v.count = n;
    memcpy(v.picks, picks, n);
    if (oc_encode_vote(&w, OC_PROTOCOL_VERSION, &v) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* Polls over the wire (REQ-225, ARCH-119): posted as a message whose
 * BROADCAST and ACTION are followed by its POLL; a vote's tally reaching the
 * conversation without anyone's choice and the voter with theirs; who voted,
 * refused for an anonymous poll by the daemon itself; a bad vote refused; and
 * a reconnect's backfill carrying each poll with the asker's selection. */
static void test_poll_vertical(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_polls == 1);   /* offered, so a client may offer "Create a poll" */
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[512]; oc_wbuf w; oc_header hdr; oc_rbuf p;

    /* alice posts "Lunch?": she is acked, and bob gets the BROADCAST, its
     * ACTION, then the POLL, every option at nothing. */
    oc_post_poll pp; memset(&pp, 0, sizeof pp);
    pp.channel_id = 1; memset(pp.idem, 0x91, OC_IDEM_SIZE);
    pp.question = oc_slice_str("Lunch?"); pp.n_options = 3;
    pp.options[0] = oc_slice_str("Tacos"); pp.options[1] = oc_slice_str("Soup"); pp.options[2] = oc_slice_str("Salad");
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_post_poll(&w, OC_PROTOCOL_VERSION, &pp) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_SEND_ACK, &hdr, &p) == 0);
    CHECK(read_type(&b, OC_MSG_BROADCAST, &hdr, &p) == 0);
    oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    uint64_t lunch = bc.message_id;
    CHECK(bc.body.len == 6 && memcmp(bc.body.ptr, "Lunch?", 6) == 0);
    CHECK(next_is_action(&b, lunch, 0, 0));
    oc_poll_msg pm;
    CHECK(next_is_poll(&b, lunch, &pm));
    CHECK(pm.n_options == 3 && pm.voters == 0 && !(pm.flags & OC_POLL_HAS_MINE));
    CHECK(pm.options[2].label.len == 5 && memcmp(pm.options[2].label.ptr, "Salad", 5) == 0);
    CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0 && next_is_action(&a, lunch, 0, 0));
    CHECK(next_is_poll(&a, lunch, &pm));

    /* bob votes Soup: alice sees the count and not his choice; bob gets one
     * POLL, with his choice in it. */
    uint8_t soup[1] = { 1 };
    CHECK(send_vote(&b, lunch, soup, 1) == 0);
    CHECK(read_type(&a, OC_MSG_POLL, &hdr, &p) == 0 && oc_decode_poll(&p, &pm) == OC_OK);
    CHECK(pm.message_id == lunch && pm.options[1].count == 1 && pm.voters == 1);
    CHECK(!(pm.flags & OC_POLL_HAS_MINE) && pm.mine == 0);
    CHECK(read_type(&b, OC_MSG_POLL, &hdr, &p) == 0 && oc_decode_poll(&p, &pm) == OC_OK);
    CHECK(pm.message_id == lunch && (pm.flags & OC_POLL_HAS_MINE) && pm.mine == 0x2);

    /* Two picks on a single-choice poll: refused, to bob alone. */
    uint8_t both[2] = { 0, 1 };
    CHECK(send_vote(&b, lunch, both, 2) == 0);
    CHECK(read_type(&b, OC_MSG_ERROR, &hdr, &p) == 0);
    oc_error er; CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_INVALID_POLL);

    /* Who voted: bob, for Soup. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_list_poll_voters lv = { 1, lunch };
    CHECK(oc_encode_list_poll_voters(&w, OC_PROTOCOL_VERSION, &lv) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_POLL_VOTERS, &hdr, &p) == 0);
    oc_poll_voter vs[4]; uint16_t nv = 0; uint64_t vmid = 0;
    CHECK(oc_decode_poll_voters(&p, vs, 4, &nv, &vmid) == OC_OK);
    CHECK(vmid == lunch && nv == 1 && vs[0].option == 1 && vs[0].user_id == ub);

    /* An anonymous poll: the daemon will not say who. */
    memset(pp.idem, 0x92, OC_IDEM_SIZE); pp.question = oc_slice_str("Honestly?");
    pp.flags = OC_POLL_ANONYMOUS;
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_post_poll(&w, OC_PROTOCOL_VERSION, &pp) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_SEND_ACK, &hdr, &p) == 0);
    oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK);
    uint64_t anon = ack.message_id;
    CHECK(read_type(&a, OC_MSG_POLL, &hdr, &p) == 0 && oc_decode_poll(&p, &pm) == OC_OK);
    CHECK(pm.message_id == anon && (pm.flags & OC_POLL_ANONYMOUS));
    CHECK(read_type(&b, OC_MSG_POLL, &hdr, &p) == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    lv.message_id = anon;
    CHECK(oc_encode_list_poll_voters(&w, OC_PROTOCOL_VERSION, &lv) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_ERROR, &hdr, &p) == 0);
    CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_FORBIDDEN);

    /* alice changes the anonymous poll, nobody having voted: bob is told; bob
     * cannot change it, not being its author. */
    oc_edit_poll epl; memset(&epl, 0, sizeof epl);
    epl.channel_id = 1; epl.message_id = anon; epl.flags = OC_POLL_ANONYMOUS; epl.n_options = 2;
    epl.options[0] = oc_slice_str("Yes"); epl.options[1] = oc_slice_str("No");
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_edit_poll(&w, OC_PROTOCOL_VERSION, &epl) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_POLL, &hdr, &p) == 0 && oc_decode_poll(&p, &pm) == OC_OK);
    CHECK(pm.message_id == anon && pm.n_options == 2 && pm.options[1].label.len == 2);
    CHECK(read_type(&a, OC_MSG_POLL, &hdr, &p) == 0);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_ERROR, &hdr, &p) == 0);
    CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_FORBIDDEN);

    /* bob again, on a second connection: the backfill carries the poll with
     * his own choice in it. */
    client b2;
    CHECK(client_open(&b2, port, pin) == 0);
    CHECK(do_handshake(&b2) == 0);
    uint64_t ub2 = 0;
    CHECK(do_auth(&b2, "bob", "pw-bob", &ub2) == 0 && ub2 == ub);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_cursor cur = { 1, 0 };
    oc_backfill_request req = { 1, &cur };
    CHECK(oc_encode_backfill_request(&w, OC_PROTOCOL_VERSION, &req) == OC_OK);
    CHECK(send_frame(&b2, buf, w.len) == 0);
    int saw = 0;
    for (int i = 0; i < 3000; i++) {
        CHECK(read_frame_raw(&b2, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_POLL) {
            CHECK(oc_decode_poll(&p, &pm) == OC_OK);
            if (pm.message_id == lunch)
                saw = (pm.flags & OC_POLL_HAS_MINE) && pm.mine == 0x2 && pm.options[1].count == 1;
        } else if (hdr.msg_type == OC_MSG_BACKFILL_DONE) break;
    }
    CHECK(saw == 1);

    client_close(&a);
    client_close(&b);
    client_close(&b2);
}

/* Whether wire string `s` is `t`. */
static int todo_is(oc_slice s, const char *t) {
    return s.len == strlen(t) && (s.len == 0 || memcmp(s.ptr, t, s.len) == 0);
}

/* A TODO frame from `c`, skipping others, decoded into *out (static: a frame
 * holds up to OC_TODO_CHUNK tasks). 0 when the next TODO is `mid`'s. */
static int read_todo(client *c, uint64_t mid, oc_todo_msg *out) {
    oc_header hdr; oc_rbuf p;
    if (read_type(c, OC_MSG_TODO, &hdr, &p) != 0 || oc_decode_todo(&p, out) != OC_OK) return -1;
    return out->message_id == mid ? 0 : -1;
}

/* Send a to-do change from `c`: TODO_ADD (name, desc), TODO_MARK (task, done)
 * or TODO_RENAME (name). */
static int send_todo(client *c, uint16_t type, uint64_t mid, const char *name, const char *desc,
                     uint16_t task, uint8_t done) {
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_result r;
    if (type == OC_MSG_TODO_ADD) {
        oc_todo_add m = { 1, mid, oc_slice_str(name), oc_slice_str(desc ? desc : "") };
        r = oc_encode_todo_add(&w, OC_PROTOCOL_VERSION, &m);
    } else if (type == OC_MSG_TODO_MARK) {
        oc_todo_mark m = { 1, mid, task, done };
        r = oc_encode_todo_mark(&w, OC_PROTOCOL_VERSION, &m);
    } else {
        oc_todo_rename m = { 1, mid, oc_slice_str(name) };
        r = oc_encode_todo_rename(&w, OC_PROTOCOL_VERSION, &m);
    }
    return r == OC_OK ? send_frame(c, buf, w.len) : -1;
}

/* To-do lists over the wire: a "/todo" message reaches every reader with its
 * list after its ACTION; each change reaches them all live; a refusal goes to
 * its sender alone; an edit is refused; and a backfill carries the list as it
 * stands. */
static void test_todo_vertical(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[512]; oc_wbuf w; oc_header hdr; oc_rbuf p;
    static oc_todo_msg tm;

    /* alice sends a "/todo" body: bob gets the BROADCAST as written, its
     * ACTION, then the TODO, nothing done. */
    const char *body = "/todo Launch\n- Write the notes: for the release\n- Tag it";
    oc_send s; memset(&s, 0, sizeof s);
    s.channel_id = 1; memset(s.idem, 0x9A, OC_IDEM_SIZE);
    s.body = oc_slice_str(body);
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_SEND_ACK, &hdr, &p) == 0);
    CHECK(read_type(&b, OC_MSG_BROADCAST, &hdr, &p) == 0);
    oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    uint64_t list = bc.message_id;
    CHECK(bc.body.len == strlen(body) && memcmp(bc.body.ptr, body, bc.body.len) == 0);
    CHECK(next_is_action(&b, list, 0, 0));
    CHECK(read_todo(&b, list, &tm) == 0);
    CHECK(tm.author_id == ua && tm.total == 2 && tm.first == 0 && tm.n == 2 && todo_is(tm.title, "Launch"));
    CHECK(todo_is(tm.tasks[0].name, "Write the notes") && todo_is(tm.tasks[0].description, "for the release"));
    CHECK(todo_is(tm.tasks[1].name, "Tag it") && !tm.tasks[1].done);
    CHECK(read_todo(&a, list, &tm) == 0);

    /* bob marks Tag it done: both get the list, saying bob did. */
    CHECK(send_todo(&b, OC_MSG_TODO_MARK, list, NULL, NULL, 1, 1) == 0);
    CHECK(read_todo(&a, list, &tm) == 0 && tm.tasks[1].done && tm.tasks[1].done_by == ub && tm.tasks[1].done_at_ms);
    CHECK(read_todo(&b, list, &tm) == 0 && tm.tasks[1].done_by == ub);

    /* alice marks it done too, as if at once: nothing changes, bob still
     * marked it, and both are told so. */
    CHECK(send_todo(&a, OC_MSG_TODO_MARK, list, NULL, NULL, 1, 1) == 0);
    CHECK(read_todo(&b, list, &tm) == 0 && tm.tasks[1].done && tm.tasks[1].done_by == ub);
    CHECK(read_todo(&a, list, &tm) == 0);

    /* bob adds a task: at the end, for both. A name the list has: refused,
     * to bob alone, the message id the context. */
    CHECK(send_todo(&b, OC_MSG_TODO_ADD, list, "Book the room", "the big one", 0, 0) == 0);
    CHECK(read_todo(&a, list, &tm) == 0 && tm.total == 3 && todo_is(tm.tasks[2].name, "Book the room"));
    CHECK(read_todo(&b, list, &tm) == 0 && tm.total == 3);
    CHECK(send_todo(&b, OC_MSG_TODO_ADD, list, "Tag it", "", 0, 0) == 0);
    CHECK(read_type(&b, OC_MSG_ERROR, &hdr, &p) == 0);
    oc_error er; CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_TODO_DUPLICATE);
    CHECK(er.context.len == 8);

    /* Only alice renames it. */
    CHECK(send_todo(&b, OC_MSG_TODO_RENAME, list, "Mine now", NULL, 0, 0) == 0);
    CHECK(read_type(&b, OC_MSG_ERROR, &hdr, &p) == 0);
    CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_FORBIDDEN);
    CHECK(send_todo(&a, OC_MSG_TODO_RENAME, list, "Launch day", NULL, 0, 0) == 0);
    CHECK(read_todo(&b, list, &tm) == 0 && todo_is(tm.title, "Launch day") && tm.total == 3);
    CHECK(read_todo(&a, list, &tm) == 0);

    /* Not edited. */
    oc_edit ed; memset(&ed, 0, sizeof ed);
    ed.channel_id = 1; ed.message_id = list; ed.body = oc_slice_str("/todo Something else");
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_edit(&w, OC_PROTOCOL_VERSION, &ed) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_ERROR, &hdr, &p) == 0);
    CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_TODO_NO_EDIT);

    /* bob again, on a second connection: the backfill carries the list as it
     * stands -- renamed, three tasks, Tag it done by bob. */
    client b2;
    CHECK(client_open(&b2, port, pin) == 0);
    CHECK(do_handshake(&b2) == 0);
    uint64_t ub2 = 0;
    CHECK(do_auth(&b2, "bob", "pw-bob", &ub2) == 0 && ub2 == ub);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_cursor cur = { 1, 0 };
    oc_backfill_request req = { 1, &cur };
    CHECK(oc_encode_backfill_request(&w, OC_PROTOCOL_VERSION, &req) == OC_OK);
    CHECK(send_frame(&b2, buf, w.len) == 0);
    int saw = 0;
    for (int i = 0; i < 3000; i++) {
        CHECK(read_frame_raw(&b2, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_TODO) {
            CHECK(oc_decode_todo(&p, &tm) == OC_OK);
            if (tm.message_id == list)
                saw = todo_is(tm.title, "Launch day") && tm.total == 3 && tm.n == 3
                      && tm.tasks[1].done && tm.tasks[1].done_by == ub && !tm.tasks[0].done;
        } else if (hdr.msg_type == OC_MSG_BACKFILL_DONE) break;
    }
    CHECK(saw == 1);

    client_close(&a);
    client_close(&b);
    client_close(&b2);
}

/* Presence + typing over the wire (REQ-120/121): a connecting user is announced
 * online (and gets a snapshot of who's online), an away change propagates, a
 * typing signal reaches other channel members, and a disconnect announces
 * offline. */
/* Drafts across two connections of the SAME user (REQ-223, ARCH-101). This is
 * the half no unit test can reach: the fan-out rule is "every connection of this
 * user EXCEPT the one that wrote it", and getting that backwards is invisible
 * until two devices are actually attached. */
static void test_drafts_vertical(int port, const uint8_t *pin) {
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    /* alice's SECOND device, not a second person. */
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&b) == 0);
    CHECK(do_auth(&b, "alice", "pw-alice", &ub) == 0);
    CHECK(ua == ub);

    oc_header hdr; oc_rbuf p; uint8_t buf[512]; oc_wbuf w;

    /* Device A writes a draft; device B is told, and A is NOT — echoing it back
     * to the writer is how a client overwrites the composer being typed in. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_draft sd = { 1, 0, oc_slice_str(""), oc_slice_str("half a thought") };
    CHECK(oc_encode_set_draft(&w, OC_PROTOCOL_VERSION, &sd) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);

    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_DRAFT);
    oc_draft d;
    CHECK(oc_decode_draft(&p, &d) == OC_OK);
    CHECK(d.channel_id == 1 && d.thread_root == 0 && d.updated_ms != 0);
    CHECK(d.body.len == 14 && memcmp(d.body.ptr, "half a thought", 14) == 0);   /* contract: the test's own input, echoed */

    /* B lists and sees it, which is also what a cold start does. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_drafts(&w, OC_PROTOCOL_VERSION) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_DRAFT);
    CHECK(oc_decode_draft(&p, &d) == OC_OK && d.channel_id == 1);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_DRAFTS);
    oc_drafts dl; CHECK(oc_decode_drafts(&p, &dl) == OC_OK && dl.count == 1);

    /* Deleting arrives as the same frame with an empty body. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_draft del = { 1, 0, oc_slice_str(""), oc_slice_str("") };
    CHECK(oc_encode_set_draft(&w, OC_PROTOCOL_VERSION, &del) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_DRAFT);
    CHECK(oc_decode_draft(&p, &d) == OC_OK && d.body.len == 0);

    /* And SENDING clears it server-side: write one, send a message, and the
     * list comes back empty without anyone asking it to. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_draft again = { 1, 0, oc_slice_str(""), oc_slice_str("about to send") };
    CHECK(oc_encode_set_draft(&w, OC_PROTOCOL_VERSION, &again) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_DRAFT);

    {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_send sm = {0};
        sm.channel_id = 1;
        memset(sm.idem, 0x5A, OC_IDEM_SIZE);   /* used by no other send here: a repeat is a replay, acknowledged and not sent */
        sm.body = oc_slice_str("about to send");
        CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &sm) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    /* And the WRITER is never told about its own drafts. Asserted here rather
     * than asserted in a comment: A has written two drafts and just sent a
     * message, so if the fan-out included the originator there would be a DRAFT
     * frame waiting in front of A's SEND_ACK. Drain until the ack and require
     * that nothing on the way is one. */
    for (int i = 0; i < 8; i++) {
        CHECK(read_frame_raw(&a, &hdr, &p) == 0);
        CHECK(hdr.msg_type != OC_MSG_DRAFT);
        if (hdr.msg_type == OC_MSG_SEND_ACK) break;
    }
    /* Drain until the list answers; the send also broadcasts to both devices. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_drafts(&w, OC_PROTOCOL_VERSION) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    for (int i = 0; i < 8; i++) {
        CHECK(read_frame_raw(&b, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_DRAFTS) {
            CHECK(oc_decode_drafts(&p, &dl) == OC_OK && dl.count == 0);
            break;
        }
        CHECK(hdr.msg_type != OC_MSG_DRAFT);   /* a cleared draft must not be listed */
    }

    client_close(&a);
    client_close(&b);
}

static void test_presence_typing(int port, const uint8_t *pin) {
    client a;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);   /* first user: no presence yet */

    client b;
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);

    oc_header hdr; oc_rbuf p; uint8_t buf[128]; oc_wbuf w;

    /* bob connecting -> alice sees bob online; bob gets a snapshot incl. alice. */
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_PRESENCE_UPDATE);
    oc_presence_update pu; CHECK(oc_decode_presence_update(&p, &pu) == OC_OK);
    CHECK(pu.user_id == ub && pu.status == OC_PRESENCE_ONLINE);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_PRESENCE_UPDATE);
    CHECK(oc_decode_presence_update(&p, &pu) == OC_OK && pu.user_id == ua && pu.status == OC_PRESENCE_ONLINE);

    /* alice goes away -> bob sees it. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_presence sp = { OC_PRESENCE_AWAY };
    CHECK(oc_encode_set_presence(&w, OC_PROTOCOL_VERSION, &sp) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_PRESENCE_UPDATE);
    CHECK(oc_decode_presence_update(&p, &pu) == OC_OK && pu.user_id == ua && pu.status == OC_PRESENCE_AWAY);

    /* bob types in the shared channel -> alice (a member) gets TYPING_UPDATE. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_typing ty = { 1, 0 };
    CHECK(oc_encode_typing(&w, OC_PROTOCOL_VERSION, &ty) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_TYPING_UPDATE);
    oc_typing_update tu; CHECK(oc_decode_typing_update(&p, &tu) == OC_OK);
    CHECK(tu.channel_id == 1 && tu.user_id == ub && tu.thread_root == 0);   /* the main scroll */

    /* ...and in a thread: the root comes through as sent (REQ-121). The rate
     * limit allows this second one well inside its window. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_typing tth = { 1, 777 };
    CHECK(oc_encode_typing(&w, OC_PROTOCOL_VERSION, &tth) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_TYPING_UPDATE);
    CHECK(oc_decode_typing_update(&p, &tu) == OC_OK);
    CHECK(tu.channel_id == 1 && tu.user_id == ub && tu.thread_root == 777);

    /* alice disconnects -> bob sees her offline. */
    client_close(&a);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_PRESENCE_UPDATE);
    CHECK(oc_decode_presence_update(&p, &pu) == OC_OK && pu.user_id == ua && pu.status == OC_PRESENCE_OFFLINE);

    client_close(&b);
}

/* Do-not-disturb is visible to OTHER PEOPLE, and both halves of it are
 * (REQ-122/136/278). The badge exists for the sender — someone deciding whether
 * to write — so a colleague inside their configured quiet hours reading as
 * ordinarily interruptible is the one case it was built for.
 *
 * Driven end to end through a real netloop because that is where the defect
 * lived: the rule itself (oc_notify_quiet) was always right and always unit
 * tested, and the presence path simply never asked it. */
static void wait_presence_dnd(client *c, uint64_t of_user, int want) {
    oc_header hdr; oc_rbuf p;
    /* The schedule half is announced by the maintenance TICK, not by the frame
     * that changed it, so this reads until the answer arrives; presence frames
     * for other users and other transitions can legitimately precede it. A
     * frame that never comes is a hang, which the runner names. */
    int got = 0;
    for (;;) {
        if (read_frame_raw(c, &hdr, &p) != 0) break;      /* closed */
        if (hdr.msg_type != OC_MSG_PRESENCE_UPDATE) continue;
        oc_presence_update pu;
        CHECK(oc_decode_presence_update(&p, &pu) == OC_OK);
        if (pu.user_id != of_user) continue;
        if (pu.dnd == (want ? 1 : 0)) { got = 1; break; }
    }
    CHECK(got);   /* no PRESENCE_UPDATE carrying the expected dnd bit */
}

static void set_schedule(client *c, uint8_t mode, int16_t tz,
                         uint16_t start, uint16_t end) {
    uint8_t buf[256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_schedule sc = { mode, tz, start, end, 0, NULL };
    CHECK(oc_encode_set_schedule(&w, OC_PROTOCOL_VERSION, &sc) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
}

static void set_tz(client *c, int16_t off) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_tz_offset tz = { off };
    CHECK(oc_encode_set_tz_offset(&w, OC_PROTOCOL_VERSION, &tz) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
}

/* An offset that puts this user's local clock at `want_local` right now, inside
 * the range SET_TZ_OFFSET accepts. Computed rather than hardcoded because the
 * assertions below are about a real wall clock: a fixed "quiet after 18:00"
 * window would pass or fail depending on the hour the suite happened to run. */
static int16_t offset_for_local(int want_local) {
    int utc_min = (int)(((long long)time(NULL) / 60) % 1440);
    int off = want_local - utc_min;
    if (off < -720) off += 1440;        /* UTC-12 is the westmost real offset */
    return (int16_t)off;
}

static void set_snooze(client *c, uint32_t minutes) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_snooze sn = { minutes };
    CHECK(oc_encode_set_snooze(&w, OC_PROTOCOL_VERSION, &sn) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
}

/* Read receipts (REQ-090): a member who stops sharing has their read
 * position kept from the others and still sees theirs; turning it back on
 * shows only what is read from then. The next READ_CURSOR about `of_user`
 * (1), or 0 if the connection ends first. */
static int await_cursor(client *c, uint64_t of_user, uint64_t *mid) {
    int got = 0;
    oc_header hdr; oc_rbuf p;
    while (!got) {
        if (read_frame_raw(c, &hdr, &p) != 0) break;
        if (hdr.msg_type != OC_MSG_READ_CURSOR) continue;
        oc_read_cursor rc;
        if (oc_decode_read_cursor(&p, &rc) == OC_OK && rc.user_id == of_user) { got = 1; if (mid) *mid = rc.message_id; }
    }
    return got;
}
static uint64_t rr_send(client *c, uint8_t tag, const char *body) {
    uint8_t buf[256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = 1; memset(s.idem, tag, OC_IDEM_SIZE);
    s.body = oc_slice_str(body);
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    oc_header hdr; oc_rbuf p;
    CHECK(read_type(c, OC_MSG_SEND_ACK, &hdr, &p) == 0);
    oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK);
    return ack.message_id;
}
static void rr_ack(client *c, uint64_t mid) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_client_ack ca = { 1, mid };
    CHECK(oc_encode_client_ack(&w, OC_PROTOCOL_VERSION, &ca) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
}
static void rr_share(client *c, uint8_t share) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_read_receipts rr = { share };
    CHECK(oc_encode_read_receipts(&w, OC_PROTOCOL_VERSION, &rr) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    oc_header hdr; oc_rbuf p;
    CHECK(read_type(c, OC_MSG_READ_RECEIPTS, &hdr, &p) == 0);
    CHECK(oc_decode_read_receipts(&p, &rr) == OC_OK && rr.share == (share == OC_RECEIPTS_ASK ? 1 : share));
}
static void test_read_receipts(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    rr_share(&b, OC_RECEIPTS_ASK);                         /* shared, by default */

    /* Shared: bob's read reaches alice. */
    uint64_t m1 = rr_send(&a, 0x71, "one");
    rr_ack(&b, m1);
    uint64_t seen = 0;
    CHECK(await_cursor(&a, ub, &seen) && seen == m1);

    /* bob stops sharing: his next read does not reach alice... */
    rr_share(&b, 0);
    uint64_t m2 = rr_send(&a, 0x72, "two");
    rr_ack(&b, m2);
    /* ...and he still sees hers. */
    rr_ack(&a, m2);
    CHECK(await_cursor(&b, ua, &seen) && seen == m2);

    /* bob shares again: alice's next read is not answered with his read from
     * before he did, and his next one reaches her. */
    rr_share(&b, 1);
    uint64_t m3 = rr_send(&a, 0x73, "three");
    rr_ack(&a, m3);
    {   /* a read counts once recorded after sharing began, to the millisecond */
        struct timespec t0, t1;
        clock_gettime(CLOCK_REALTIME, &t0);
        CHECK(WAIT_UNTIL((clock_gettime(CLOCK_REALTIME, &t1), t1.tv_sec * 1000 + t1.tv_nsec / 1000000 >
                                                         t0.tv_sec * 1000 + t0.tv_nsec / 1000000)));
    }
    rr_ack(&b, m3);
    /* The first of bob's reads alice is told of since m1 is m3: neither the one
     * he made unshared nor the old one answering hers came before it. */
    CHECK(await_cursor(&a, ub, &seen) && seen == m3);

    client_close(&a);
    client_close(&b);
}

static void test_presence_dnd(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);

    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    (void)ub;

    /* Quiet ALWAYS: the window is the hours notifications are ALLOWED, and an
     * empty one allows nothing. Independent of the wall clock, which is what
     * makes this the assertion the issue is actually about — before the fix the
     * schedule reached the presence path through nothing at all. */
    set_schedule(&a, OC_DND_EVERY_DAY, 0, 0, 0);
    wait_presence_dnd(&b, ua, 1);

    /* And it CLEARS. A latch would satisfy the line above and be useless. */
    set_schedule(&a, OC_DND_OFF, 0, 0, 0);
    wait_presence_dnd(&b, ua, 0);

    /* The offset is consulted, and SET_TZ_OFFSET reaches the net thread.
     *
     * Allowed 00:00-12:00, with the offset chosen so alice's local clock is at
     * 13:20 — quiet — and then moved so it reads 05:00, which is not. Nothing
     * about the schedule changes between the two: only where she is. Both
     * offsets are computed from the current time so each step is a real
     * transition whatever hour this runs at.
     *
     * The second half is the one that was unwired: SET_TZ_OFFSET returned no
     * result at all, so the net thread went on evaluating against whatever
     * offset AUTH_OK had seeded. */
    set_schedule(&a, OC_DND_EVERY_DAY, offset_for_local(800), 0, 720);
    wait_presence_dnd(&b, ua, 1);
    set_tz(&a, offset_for_local(300));
    wait_presence_dnd(&b, ua, 0);

    /* The pause still works, and works ALONGSIDE the schedule rather than
     * instead of it — the regression this change could most easily cause. */
    set_snooze(&a, 30);
    wait_presence_dnd(&b, ua, 1);
    set_snooze(&a, 0);
    wait_presence_dnd(&b, ua, 0);

    /* Leave the account as it was found: these tests share one daemon. The
     * schedule is already off in effect, so this asserts no further frame —
     * waiting for one would be waiting for a transition that does not happen. */
    set_schedule(&a, OC_DND_OFF, 0, 0, 0);

    client_close(&a);
    client_close(&b);
}

/* Disconnecting mid-upload (ARCH-69). The dangerous shape once blob I/O moved
 * off the net thread: a client vanishes while a chunk write is still with a
 * worker, so the completion arrives for a connection that has already been
 * freed. The handle travels with the job precisely so that path can release it
 * instead of touching freed memory. Under ASan this is what would catch a
 * use-after-free or a double free; without a sanitizer it mostly proves the
 * daemon survives and keeps serving.
 *
 * Repeated, and at several points in the transfer, because the race only opens
 * in the window where a job is actually in flight. */
static void test_upload_abandoned(int port, const uint8_t *pin) {
    uint8_t *fbuf = malloc(OC_MAX_FRAME_SIZE);
    CHECK(fbuf != NULL);
    if (!fbuf) return;

    for (int round = 0; round < 4; round++) {
        client a;
        if (client_open(&a, port, pin) != 0) { CHECK(0); break; }
        if (do_handshake(&a) != 0) { CHECK(0); client_close(&a); break; }
        uint64_t ua = 0;
        if (do_auth(&a, "alice", "pw-alice", &ua) != 0) { CHECK(0); client_close(&a); break; }

        oc_header hdr; oc_rbuf p; oc_wbuf w;
        const size_t total = 200000;              /* several chunks */
        uint8_t idem[OC_IDEM_SIZE];
        memset(idem, (uint8_t)(0xC0 + round), sizeof idem);

        oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
        oc_upload_begin ub = { OC_DEFAULT_CHANNEL, {0}, oc_slice_str("gone.bin"),
                               oc_slice_str("application/octet-stream"), total, 0 };
        memcpy(ub.idem, idem, OC_IDEM_SIZE);
        CHECK(oc_encode_upload_begin(&w, OC_PROTOCOL_VERSION, &ub) == OC_OK);
        CHECK(send_frame(&a, fbuf, w.len) == 0);
        CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_UPLOAD_READY);
        oc_upload_ready urd;
        CHECK(oc_decode_upload_ready(&p, &urd) == OC_OK);

        /* Push `round` chunks, then drop the connection WITHOUT reading the
         * acks — so a write is very likely still in flight server-side. */
        uint8_t *chunk = calloc(1, urd.chunk_size ? urd.chunk_size : 1);
        CHECK(chunk != NULL);
        if (chunk) {
            for (int i = 0; i < round; i++) {
                oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
                oc_upload_chunk uc = { urd.attachment_id, (uint32_t)i,
                                       { chunk, urd.chunk_size } };
                if (oc_encode_upload_chunk(&w, OC_PROTOCOL_VERSION, &uc) != OC_OK) break;
                if (send_frame(&a, fbuf, w.len) != 0) break;
            }
            free(chunk);
        }
        client_close(&a);                          /* vanish mid-transfer */
    }

    /* The daemon must still be healthy: a fresh client completes a normal
     * upload afterwards. This is the real assertion — the loop above only
     * creates the hazard. */
    client b;
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub_id = 0;
    CHECK(do_auth(&b, "alice", "pw-alice", &ub_id) == 0);

    oc_header hdr; oc_rbuf p; oc_wbuf w;
    const size_t small = 1024;
    uint8_t *payload = malloc(small);
    CHECK(payload != NULL);
    if (payload) {
        for (size_t i = 0; i < small; i++) payload[i] = (uint8_t)(i * 7u + 3u);
        uint8_t idem2[OC_IDEM_SIZE]; memset(idem2, 0xD9, sizeof idem2);
        oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
        oc_upload_begin ub2 = { OC_DEFAULT_CHANNEL, {0}, oc_slice_str("after.bin"),
                                oc_slice_str("application/octet-stream"), small, 0 };
        memcpy(ub2.idem, idem2, OC_IDEM_SIZE);
        CHECK(oc_encode_upload_begin(&w, OC_PROTOCOL_VERSION, &ub2) == OC_OK);
        CHECK(send_frame(&b, fbuf, w.len) == 0);
        CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_UPLOAD_READY);
        oc_upload_ready urd2;
        CHECK(oc_decode_upload_ready(&p, &urd2) == OC_OK);

        oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
        oc_upload_chunk uc = { urd2.attachment_id, 0, { payload, small } };
        CHECK(oc_encode_upload_chunk(&w, OC_PROTOCOL_VERSION, &uc) == OC_OK);
        CHECK(send_frame(&b, fbuf, w.len) == 0);
        CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_UPLOAD_ACK);

        oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
        oc_upload_end ue = { urd2.attachment_id };
        CHECK(oc_encode_upload_end(&w, OC_PROTOCOL_VERSION, &ue) == OC_OK);
        CHECK(send_frame(&b, fbuf, w.len) == 0);
        CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_UPLOAD_OK);
        free(payload);
    }
    client_close(&b);
    free(fbuf);
}

/* An upload cancelled and begun again before the first one's create is answered
 * (REQ-140, ARCH-69). The writer is held, so both creates are queued behind
 * BEGIN, CANCEL, BEGIN; released, the first answer comes back while the second
 * upload awaits its own. It must be taken for what it is -- the cancelled
 * upload's -- and the second upload streams, finishes and downloads under its
 * own attachment: its name, its size. Taken for the second's, the upload would
 * be streaming into the first's row, promised 1000 bytes, and 3000 are refused. */
/* A snippet's text (REQ-226) is held to its cap at UPLOAD_BEGIN, before a byte
 * of it is sent: one byte over is refused there, while the same size declared
 * as an ordinary file is taken (protocol 44's `media_kind`). */
static void test_snippet_upload_cap(int port, const uint8_t *pin) {
    client a;
    uint64_t ua = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint8_t buf[512]; oc_wbuf w; oc_header hdr; oc_rbuf p;
    oc_upload_begin big = { OC_DEFAULT_CHANNEL, {0}, oc_slice_str("big.txt"), oc_slice_str("text/plain"),
                            OC_SNIPPET_MAX_SIZE + 1, OC_MEDIA_SNIPPET };
    memset(big.idem, 0x5C, OC_IDEM_SIZE);
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_upload_begin(&w, OC_PROTOCOL_VERSION, &big) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ERROR);
    oc_error e;
    CHECK(oc_decode_error(&p, &e) == OC_OK && e.code == OC_ERR_ATTACHMENT_TOO_LARGE && e.fatal == 0);
    /* The same size as a file is an ordinary upload. */
    oc_upload_begin file = big;
    file.media_kind = 0;
    memset(file.idem, 0x5D, OC_IDEM_SIZE);
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_upload_begin(&w, OC_PROTOCOL_VERSION, &file) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_UPLOAD_READY);
    client_close(&a);
}

static void test_upload_restarted(int port, const uint8_t *pin, oc_dbwriter *dbw) {
    client a;
    uint64_t ua = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint8_t *fbuf = malloc(OC_MAX_FRAME_SIZE), *payload = malloc(3000);
    CHECK(fbuf && payload);
    if (!fbuf || !payload) { free(fbuf); free(payload); client_close(&a); return; }
    for (int i = 0; i < 3000; i++) payload[i] = (uint8_t)(i * 13u + 1u);
    oc_header hdr; oc_rbuf p; oc_wbuf w;

    oc_dbwriter_hold(dbw, OC_DBW_HOLD_ALL);
    oc_upload_begin first = { OC_DEFAULT_CHANNEL, {0}, oc_slice_str("first.bin"), oc_slice_str("application/octet-stream"), 1000, 0 };
    memset(first.idem, 0xA1, OC_IDEM_SIZE);
    oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
    CHECK(oc_encode_upload_begin(&w, OC_PROTOCOL_VERSION, &first) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
    oc_transfer_cancel tc = { 0 };
    oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
    CHECK(oc_encode_transfer_cancel(&w, OC_PROTOCOL_VERSION, &tc) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
    oc_upload_begin second = { OC_DEFAULT_CHANNEL, {0}, oc_slice_str("second.bin"), oc_slice_str("application/octet-stream"), 3000, 0 };
    memset(second.idem, 0xB2, OC_IDEM_SIZE);
    oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
    CHECK(oc_encode_upload_begin(&w, OC_PROTOCOL_VERSION, &second) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(WAIT_UNTIL(oc_dbwriter_jobs_waiting(dbw, OC_JOB_ATTACH_CREATE) >= 2));
    CHECK(oc_dbwriter_jobs_waiting(dbw, OC_JOB_ATTACH_CREATE) == 2);   /* both asked, neither answered */
    oc_dbwriter_hold(dbw, 0);

    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_UPLOAD_READY);
    oc_upload_ready rd = { 0 };
    CHECK(oc_decode_upload_ready(&p, &rd) == OC_OK && rd.attachment_id);
    oc_upload_chunk uc = { rd.attachment_id, 0, { payload, 3000 } };
    oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
    CHECK(oc_encode_upload_chunk(&w, OC_PROTOCOL_VERSION, &uc) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_UPLOAD_ACK);   /* all 3000 taken */
    oc_upload_end ue = { rd.attachment_id };
    oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
    CHECK(oc_encode_upload_end(&w, OC_PROTOCOL_VERSION, &ue) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_UPLOAD_OK);
    oc_upload_ok ok = { 0 };
    CHECK(oc_decode_upload_ok(&p, &ok) == OC_OK && ok.attachment_id == rd.attachment_id && ok.size == 3000);

    /* Stored as the second upload: its name and its size, not the first's. */
    oc_download_begin db = { rd.attachment_id };
    oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
    CHECK(oc_encode_download_begin(&w, OC_PROTOCOL_VERSION, &db) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_DOWNLOAD_INFO);
    oc_download_info di;
    memset(&di, 0, sizeof di);
    CHECK(oc_decode_download_info(&p, &di) == OC_OK && di.total_size == 3000 &&
          di.filename.len == 10 && !memcmp(di.filename.ptr, "second.bin", 10));
    client_close(&a);

    /* The same with a refusal: the cancelled upload's create fails (a channel
     * that does not exist), and its error is not the next upload's -- which is
     * made ready, not ended. */
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    oc_dbwriter_hold(dbw, OC_DBW_HOLD_ALL);
    first.channel_id = 987654321;
    memset(first.idem, 0xA3, OC_IDEM_SIZE);
    oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
    CHECK(oc_encode_upload_begin(&w, OC_PROTOCOL_VERSION, &first) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
    oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
    CHECK(oc_encode_transfer_cancel(&w, OC_PROTOCOL_VERSION, &tc) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
    memset(second.idem, 0xB4, OC_IDEM_SIZE);
    oc_wbuf_init(&w, fbuf, OC_MAX_FRAME_SIZE);
    CHECK(oc_encode_upload_begin(&w, OC_PROTOCOL_VERSION, &second) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(WAIT_UNTIL(oc_dbwriter_jobs_waiting(dbw, OC_JOB_ATTACH_CREATE) >= 2));
    CHECK(oc_dbwriter_jobs_waiting(dbw, OC_JOB_ATTACH_CREATE) == 2);
    oc_dbwriter_hold(dbw, 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_UPLOAD_READY);
    free(fbuf); free(payload);
    client_close(&a);
}

/* Read-aloud over the wire (REQ-291-295, ARCH-111), with a stub engine in place
 * of the voice model: a message is asked for, rendered, streamed and cached; the
 * second ask is served from the cache without rendering again; a message with
 * nothing to say and one in a channel the asker cannot read are refused. */
static int g_stub_says;                       /* renders the stub actually did */
static volatile int g_stub_hold;              /* set: a render waits, as a slow model's does */

static void *stub_open(void *ctx, char *err, size_t cap) { (void)ctx; (void)err; (void)cap; static int t; return &t; }
static void stub_close(void *e) { (void)e; }
static const char *stub_voice_id(int v) { return v % 2 == 0 ? "test-voice-m" : "test-voice-f"; }
static const char *stub_voice_label(int v) { return v % 2 == 0 ? "Test Low" : "Test High"; }

static int stub_say(void *e, const char *segment, int voice, float **pcm, size_t *n,
                    char *err, size_t cap) {
    (void)e; (void)voice; (void)err; (void)cap;
    WAIT_UNTIL(!__atomic_load_n(&g_stub_hold, __ATOMIC_ACQUIRE));   /* the test's gate */
    __sync_fetch_and_add(&g_stub_says, 1);
    size_t samples = strlen(segment) * 240;   /* 10 ms a character at 24 kHz */
    *pcm = malloc(samples * sizeof **pcm);
    if (!*pcm) return -1;
    for (size_t i = 0; i < samples; i++) (*pcm)[i] = (float)(0.25 * sin(2 * M_PI * 300.0 * (double)i / 24000.0));
    *n = samples;
    return 0;
}

static const oc_tts_engine STUB_TTS = {
    .version = "itest-stub-1", .lang = "en-US", .rate = 24000, .voices = 2, .ctx = NULL,
    .voice_id = stub_voice_id, .voice_label = stub_voice_label,
    .preview = "A test voice reads this.",
    .open = stub_open, .close = stub_close, .say = stub_say,
};

/* One rendering's download, after whatever request frame asked for it. A message's
 * speech and a voice's audition (message 0) answer identically. Returns the total
 * bytes, or 0 if the daemon refused (with the reason in *code). */
static uint64_t read_audio(client *c, uint64_t message_id, uint32_t *duration_ms, uint16_t *code);

/* Ask for a message's speech and consume the whole stream. */
static uint64_t fetch_audio(client *c, uint64_t message_id, uint32_t *duration_ms, uint16_t *code) {
    uint8_t buf[64];
    oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_audio_get ag = { message_id };
    CHECK(oc_encode_audio_get(&w, OC_PROTOCOL_VERSION, &ag) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    return read_audio(c, message_id, duration_ms, code);
}

/* Hear voice `voice_id` say the audition sentence (REQ-292). */
static uint64_t fetch_preview(client *c, const char *voice_id, uint32_t *duration_ms, uint16_t *code) {
    uint8_t buf[128];
    oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_voice_preview_get vp = { oc_slice_str(voice_id) };
    CHECK(oc_encode_voice_preview_get(&w, OC_PROTOCOL_VERSION, &vp) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    return read_audio(c, 0, duration_ms, code);
}

static uint64_t read_audio(client *c, uint64_t message_id, uint32_t *duration_ms, uint16_t *code) {

    oc_header hdr;
    oc_rbuf p;
    *code = 0;
    if (duration_ms) *duration_ms = 0;
    /* A listener is an ordinary connection: a message posted to a channel it is
     * in arrives while it waits for speech, and is not part of this answer. */
    do {
        if (read_frame(c, &hdr, &p) != 0) return 0;
    } while (hdr.msg_type == OC_MSG_BROADCAST);
    if (hdr.msg_type == OC_MSG_ERROR) {
        oc_error e;
        CHECK(oc_decode_error(&p, &e) == OC_OK);
        *code = e.code;
        return 0;
    }
    CHECK(hdr.msg_type == OC_MSG_AUDIO_INFO);
    oc_audio_info ai;
    CHECK(oc_decode_audio_info(&p, &ai) == OC_OK);
    CHECK(ai.message_id == message_id);
    if (duration_ms) *duration_ms = ai.duration_ms;
    uint64_t got = 0;
    uint32_t expect_seq = 0;
    for (;;) {
        CHECK(read_frame(c, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_AUDIO_END) {
            oc_audio_end ae;
            CHECK(oc_decode_audio_end(&p, &ae) == OC_OK && ae.message_id == message_id);
            break;
        }
        CHECK(hdr.msg_type == OC_MSG_AUDIO_CHUNK);
        oc_audio_chunk ac;
        CHECK(oc_decode_audio_chunk(&p, &ac) == OC_OK);
        CHECK(ac.message_id == message_id && ac.seq == expect_seq++);
        got += ac.data.len;
    }
    CHECK(got == ai.total_size);
    return got;
}

/* Send one message and return its id. */
static uint64_t say_something(client *c, uint64_t channel_id, const char *body, uint8_t tag) {
    uint8_t buf[512];
    oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0};
    s.channel_id = channel_id;
    memset(s.idem, tag, OC_IDEM_SIZE);
    s.body = oc_slice_str(body);
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    uint64_t id = 0;
    for (int i = 0; i < 2; i++) {
        oc_header hdr;
        oc_rbuf p;
        CHECK(read_frame(c, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) {
            oc_send_ack ack;
            CHECK(oc_decode_send_ack(&p, &ack) == OC_OK);
            id = ack.message_id;
        }
    }
    return id;
}

/* A rendering is served between its render and its row (ARCH-111): with the
 * writer held, every row waits, so each rendering lives only in the net thread's
 * keeping -- and is served from it, for as many renderings as are waiting, not
 * the last few. Seventeen are rendered, more than a sixteen-place ring keeps; the
 * first asked for again renders nothing. Released, the rows are written and it
 * is served from its row, still without rendering. */
static void test_read_aloud_store_window(int port, const uint8_t *pin, oc_dbwriter *dbw) {
    client a;
    uint64_t ua = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    enum { N = 17 };
    uint64_t mids[N];
    for (int i = 0; i < N; i++) {
        char text[64]; snprintf(text, sizeof text, "Status line %d is ready for review.", i);
        mids[i] = say_something(&a, OC_DEFAULT_CHANNEL, text, (uint8_t)(0xC0 + i));
        CHECK(mids[i] != 0);
    }
    oc_dbwriter_hold(dbw, OC_DBW_HOLD_WRITER);
    uint16_t code = 0;
    uint64_t first_bytes = 0;
    for (int i = 0; i < N; i++) {
        int before = g_stub_says;
        uint64_t bytes = fetch_audio(&a, mids[i], NULL, &code);
        CHECK(code == 0 && bytes > 0 && g_stub_says == before + 1);    /* each rendered once */
        if (i == 0) first_bytes = bytes;
    }
    CHECK(oc_dbwriter_jobs_waiting(dbw, OC_JOB_TTS_STORE) == N);      /* not one row written */
    int rendered = g_stub_says;
    CHECK(fetch_audio(&a, mids[0], NULL, &code) == first_bytes && code == 0);
    CHECK(g_stub_says == rendered);                                   /* kept, though the oldest */
    oc_dbwriter_hold(dbw, 0);
    CHECK(WAIT_UNTIL(oc_dbwriter_jobs_waiting(dbw, OC_JOB_TTS_STORE) == 0));
    CHECK(fetch_audio(&a, mids[0], NULL, &code) == first_bytes && code == 0);
    CHECK(fetch_audio(&a, mids[N - 1], NULL, &code) > 0 && code == 0);
    CHECK(g_stub_says == rendered);                                   /* and from its row after */
    client_close(&a);
}

/* A self-hosted daemon's name adopted from central (TLS.md, the `central`
 * source) is where the workspace is now: sent at sign-in right after the
 * settings, changed and dropped while serving, each seen by the next sign-in. */
static void test_adopted_address(int port, const uint8_t *pin) {
    static const char *const NAMES[] = { "acme.example.net", "acme-new.example.net", NULL };
    for (int i = 0; i < 3; i++) {
        oc_netloop_set_adopted_address(NAMES[i]);
        client a;
        CHECK(client_open(&a, port, pin) == 0);
        CHECK(do_handshake(&a) == 0);
        uint64_t ua = 0;
        CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
        CHECK(!strcmp(g_auth_address, NAMES[i] ? NAMES[i] : ""));
        client_close(&a);
    }
}

static void test_read_aloud_vertical(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    /* The workspace's settings came right after WORKSPACE_INFO (do_auth reads
     * them there), read-only, with the configured values: the name, and the
     * default channels, empty here. */
    {
        int name = 0, chans = 0;
        for (int k = 0; k < g_auth_settings_n; k++) {
            if (!strcmp(g_auth_settings[k][0], "workspace_name")) name = 1;
            if (!strcmp(g_auth_settings[k][0], "default_channels")) chans = g_auth_settings[k][1][0] == '\0';
        }
        CHECK(name && chans);
    }

    /* The capability is told at auth, with the stub's voices. */
    {
        client cap;
        CHECK(client_open(&cap, port, pin) == 0);
        CHECK(do_handshake(&cap) == 0);
        char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP], why[256];
        CHECK(oc_test_signin("127.0.0.1", port, pin, "bob", "pw-bob", tok, sizeof tok, ver, sizeof ver, why, sizeof why) == 0);
        uint8_t buf[8192];
        oc_wbuf w;
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_auth au = { OC_AUTH_OIDC, oc_slice_str("local"), oc_slice_str(tok), oc_slice_str(ver), { NULL, 0 } };
        CHECK(oc_encode_auth(&w, OC_PROTOCOL_VERSION, &au) == OC_OK);
        CHECK(write_all(&cap.conn, buf, w.len) == 0);
        oc_header hdr;
        oc_rbuf p;
        int saw = 0, saw_caps = 0;
        for (int i = 0; i < 8 && !saw; i++) {   /* AUTH_OK's followers, TTS_INFO among them */
            CHECK(read_frame_raw(&cap, &hdr, &p) == 0);
            if (hdr.msg_type == OC_MSG_CAPABILITIES) {
                /* Read-aloud and voice input are both running (stub engines),
                 * so both are offered. */
                oc_capabilities cp;
                CHECK(oc_decode_capabilities(&p, &cp) == OC_OK);
                int tts = 0, stt = 0;
                for (uint8_t k = 0; k < cp.count; k++) {
                    if (cp.names[k].len == 3 && memcmp(cp.names[k].ptr, "tts", 3) == 0) tts = 1;
                    if (cp.names[k].len == 3 && memcmp(cp.names[k].ptr, "stt", 3) == 0) stt = 1;
                }
                CHECK(tts == 1 && stt == 1);
                saw_caps = 1;
                continue;
            }
            if (hdr.msg_type != OC_MSG_TTS_INFO) continue;
            CHECK(saw_caps);                      /* the capability comes first */
            oc_tts_info ti;
            CHECK(oc_decode_tts_info(&p, &ti) == OC_OK);
            CHECK(ti.count == 2);
            CHECK(ti.model_version.len == strlen(STUB_TTS.version));
            CHECK(ti.voices[0].id.len == 12 && memcmp(ti.voices[0].id.ptr, "test-voice-m", 12) == 0);
            CHECK(ti.voices[1].label.len == 9 && memcmp(ti.voices[1].label.ptr, "Test High", 9) == 0);   /* contract: the test's own input, echoed */
            /* Every voice says what it speaks. Asserted because a stub engine
             * with no language compiles clean and sends empty strings, and
             * every other assertion here would still pass. */
            CHECK(ti.voices[0].lang.len == 5 && memcmp(ti.voices[0].lang.ptr, "en-US", 5) == 0);
            CHECK(ti.voices[1].lang.len == 5 && memcmp(ti.voices[1].lang.ptr, "en-US", 5) == 0);
            saw = 1;
        }
        CHECK(saw);
        client_close(&cap);
    }

    /* The daemon warms one audition per voice when its loop starts, in the
     * background, through this same stub. Everything below counts renders, so let
     * the warming finish first: on a slow runner it otherwise lands between a
     * "before" and an "after" and reads as a cache that does not cache. */
    CHECK(WAIT_UNTIL(g_stub_says >= STUB_TTS.voices));

    uint64_t mid = say_something(&a, OC_DEFAULT_CHANNEL, "Deploy finished. Logs are clean.", 0xB1);
    CHECK(mid != 0);

    /* First ask renders; the stream is a real audio-only MP4. */
    int before = g_stub_says;
    uint32_t dur = 0;
    uint16_t code = 0;
    uint64_t bytes = fetch_audio(&a, mid, &dur, &code);
    CHECK(code == 0 && bytes > 0 && dur > 0);
    CHECK(g_stub_says > before);

    /* Second ask is served from the cache: the same bytes, no new render. */
    int after_first = g_stub_says;
    uint32_t dur2 = 0;
    uint64_t bytes2 = fetch_audio(&a, mid, &dur2, &code);
    CHECK(code == 0 && bytes2 == bytes && dur2 == dur);
    CHECK(g_stub_says == after_first);

    /* Another listener gets the same rendering, again without rendering. */
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint64_t bytes3 = fetch_audio(&b, mid, NULL, &code);
    CHECK(code == 0 && bytes3 == bytes && g_stub_says == after_first);

    /* Nothing to say: emoji alone is not renderable (REQ-294). */
    uint64_t emoji_id = say_something(&a, OC_DEFAULT_CHANNEL, "\xF0\x9F\x9A\x80", 0xB2);
    CHECK(emoji_id != 0);
    CHECK(fetch_audio(&a, emoji_id, NULL, &code) == 0 && code == OC_ERR_NOT_RENDERABLE);

    /* Hearing a voice before choosing it (REQ-292): the audition sentence in that
     * voice, downloaded as message 0. It is ALREADY RENDERED -- the daemon warms
     * one audition per voice at startup, because all of them say the same
     * sentence and waiting two seconds to hear a voice you are choosing is the
     * whole cost of the feature. So the ask costs a cache read and no render. */
    int before_preview = g_stub_says;
    uint32_t pdur = 0;
    uint64_t pbytes = fetch_preview(&a, "test-voice-f", &pdur, &code);
    CHECK(code == 0 && pbytes > 0 && pdur > 0);
    CHECK(g_stub_says == before_preview);
    /* The warming rendered every voice, once: two voices, two renders, and they
     * happened before anybody asked. */
    CHECK(before_preview >= 2);
    /* Another listener gets the same bytes, still without rendering. */
    int after_preview = g_stub_says;
    uint64_t pbytes2 = fetch_preview(&b, "test-voice-f", NULL, &code);
    CHECK(code == 0 && pbytes2 == pbytes && g_stub_says == after_preview);
    /* A different voice is a different rendering -- also already warmed. */
    CHECK(fetch_preview(&a, "test-voice-m", NULL, &code) > 0 && code == 0);
    CHECK(g_stub_says == after_preview);
    /* A voice this daemon does not have is refused, not guessed at. */
    CHECK(fetch_preview(&a, "no-such-voice", NULL, &code) == 0 && code == OC_ERR_TTS_UNAVAILABLE);
    /* A preview asked for while a message's speech is on its way is refused, and
     * the speech still arrives whole: auditioning a voice must not abort a listen.
     * The speech is of a message not yet rendered, and its render is held, so it
     * is on its way -- whatever order the daemon reads the two requests in --
     * until the refusal has come back. */
    {
        uint64_t mid2 = say_something(&a, OC_DEFAULT_CHANNEL, "Rollback finished. All green.", 0xB4);
        CHECK(mid2 != 0);
        __atomic_store_n(&g_stub_hold, 1, __ATOMIC_RELEASE);
        uint8_t two[256];
        oc_wbuf w2;
        oc_wbuf_init(&w2, two, sizeof two);
        oc_audio_get ag = { mid2 };
        oc_voice_preview_get vp = { oc_slice_str("test-voice-f") };
        CHECK(oc_encode_audio_get(&w2, OC_PROTOCOL_VERSION, &ag) == OC_OK);
        CHECK(oc_encode_voice_preview_get(&w2, OC_PROTOCOL_VERSION, &vp) == OC_OK);
        CHECK(write_all(&b.conn, two, w2.len) == 0);
        CHECK(read_audio(&b, 0, NULL, &code) == 0 && code == OC_ERR_TRANSFER_PROTOCOL);
        __atomic_store_n(&g_stub_hold, 0, __ATOMIC_RELEASE);
        CHECK(read_audio(&b, mid2, NULL, &code) > 0 && code == 0);
    }

    /* An unknown message is unknown, not a render. */
    CHECK(fetch_audio(&a, mid + 100000, NULL, &code) == 0 && code == OC_ERR_UNKNOWN_MESSAGE);

    /* A private channel alice is in and bob is not: speech obeys the same gate
     * as reading, because it IS the message (REQ-291). */
    uint8_t buf[256];
    oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_channel cc = { oc_slice_str("whisper"), 0 };
    CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cc) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    oc_header hdr;
    oc_rbuf p;
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
    oc_channel_info ci;
    CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
    uint64_t priv_id = say_something(&a, ci.channel_id, "Only for the room.", 0xB3);
    CHECK(priv_id != 0);
    CHECK(fetch_audio(&b, priv_id, NULL, &code) == 0 && code == OC_ERR_FORBIDDEN);
    /* ...and alice, who is in it, is served. */
    CHECK(fetch_audio(&a, priv_id, NULL, &code) > 0 && code == 0);

    client_close(&a);
    client_close(&b);
}


/* Voice input over the wire (REQ-296-300, ARCH-112), with a stub recognizer in
 * place of the model. The stub reads a code from the first sample and a marker
 * from the second: 1 says "segment <marker> at bob", 2 hears nothing, 3 fails. */
static void *stt_stub_open(void *ctx, char *err, size_t cap) { (void)ctx; (void)err; (void)cap; static int t; return &t; }
static void stt_stub_close(void *e) { (void)e; }
/* Code 4's gate: the stub says it has begun (in) and hears nothing more until
 * the test lets it go (release), so "still being heard" is a fact, not a
 * sleep that is probably long enough. */
static int g_stt_slow_in, g_stt_slow_release;
static int stt_stub_hear(void *e, const int16_t *pcm, size_t n, char **text, char *err, size_t cap) {
    (void)e;
    int code = n > 0 ? pcm[0] : 0, marker = n > 1 ? pcm[1] : 0;
    if (code == 3) { snprintf(err, cap, "stub failure"); return -1; }
    char buf[64] = "";
    if (code == 1) snprintf(buf, sizeof buf, "segment %d at bob", marker);
    if (code == 4) {                          /* slow: still being heard when its speaker leaves */
        __atomic_store_n(&g_stt_slow_in, 1, __ATOMIC_RELEASE);
        WAIT_UNTIL(__atomic_load_n(&g_stt_slow_release, __ATOMIC_ACQUIRE));
        snprintf(buf, sizeof buf, "late words %d", marker);
    }
    *text = strdup(buf);
    return *text ? 0 : -1;
}
static const oc_stt_engine STUB_STT = {
    .version = "itest-stt-1", .lang = "en-US", .ctx = NULL,
    .open = stt_stub_open, .close = stt_stub_close, .hear = stt_stub_hear,
};

/* Send one whole segment: BEGIN, the samples in chunks, END. */
static void stt_send(client *c, uint32_t id, uint8_t mode, uint64_t channel, uint64_t root, uint8_t tag,
                     uint32_t samples, int16_t code, int16_t marker) {
    uint8_t *buf = malloc(OC_MAX_FRAME_SIZE);
    CHECK(buf != NULL);
    oc_wbuf w;
    oc_wbuf_init(&w, buf, OC_MAX_FRAME_SIZE);
    oc_stt_begin sb = { id, mode, channel, root, {0}, samples };
    memset(sb.idem, tag, OC_IDEM_SIZE);
    CHECK(oc_encode_stt_begin(&w, OC_PROTOCOL_VERSION, &sb) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    uint8_t *pcm = calloc((size_t)samples ? samples : 1, 2);
    CHECK(pcm != NULL);
    if (samples > 0) { pcm[0] = (uint8_t)code; pcm[1] = (uint8_t)(code >> 8); }
    if (samples > 1) { pcm[2] = (uint8_t)marker; pcm[3] = (uint8_t)(marker >> 8); }
    uint32_t seq = 0;
    for (size_t off = 0; off < (size_t)samples * 2; off += 60000) {
        size_t len = (size_t)samples * 2 - off < 60000 ? (size_t)samples * 2 - off : 60000;
        oc_wbuf_init(&w, buf, OC_MAX_FRAME_SIZE);
        oc_stt_chunk ch = { id, seq++, { pcm + off, len } };
        CHECK(oc_encode_stt_chunk(&w, OC_PROTOCOL_VERSION, &ch) == OC_OK);
        CHECK(send_frame(c, buf, w.len) == 0);
    }
    oc_wbuf_init(&w, buf, OC_MAX_FRAME_SIZE);
    oc_stt_end se = { id };
    CHECK(oc_encode_stt_end(&w, OC_PROTOCOL_VERSION, &se) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    free(pcm);
    free(buf);
}

/* Read until segment `id` is answered: its STT_TEXT (1, text and message id
 * out) or an ERROR naming it (0, the code out). BROADCAST bodies seen on the
 * way are appended to `bodies` (newline-separated) when it is given. */
static int stt_await(client *c, uint32_t id, char *text, size_t tcap, uint64_t *mid, uint16_t *code,
                     char *bodies, size_t bcap) {
    for (int i = 0; i < 40; i++) {
        oc_header hdr;
        oc_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OC_MSG_STT_TEXT) {
            oc_stt_text t;
            CHECK(oc_decode_stt_text(&p, &t) == OC_OK);
            if (t.segment_id != id) continue;
            if (text) snprintf(text, tcap, "%.*s", (int)t.text.len, (const char *)t.text.ptr);
            if (mid) *mid = t.message_id;
            return 1;
        }
        if (hdr.msg_type == OC_MSG_ERROR) {
            oc_error e;
            CHECK(oc_decode_error(&p, &e) == OC_OK);
            if (e.context.len == 4) {
                uint32_t sid = (uint32_t)e.context.ptr[0] << 24 | (uint32_t)e.context.ptr[1] << 16 |
                               (uint32_t)e.context.ptr[2] << 8 | e.context.ptr[3];
                if (sid == id) { if (code) *code = e.code; return 0; }
            }
            continue;
        }
        if (hdr.msg_type == OC_MSG_BROADCAST && bodies) {
            oc_broadcast b;
            if (oc_decode_broadcast(&p, &b) == OC_OK) {
                size_t n = strlen(bodies);
                snprintf(bodies + n, bcap - n, "%.*s\n", (int)b.body.len, (const char *)b.body.ptr);
            }
        }
    }
    return -1;
}

/* Read `c` until `want` BROADCAST bodies have arrived, appending them. */
static void read_broadcasts(client *c, int want, char *bodies, size_t cap) {
    for (int i = 0, got = 0; i < 40 && got < want; i++) {
        oc_header hdr;
        oc_rbuf p;
        CHECK(read_frame(c, &hdr, &p) == 0);
        if (hdr.msg_type != OC_MSG_BROADCAST) continue;
        oc_broadcast b;
        CHECK(oc_decode_broadcast(&p, &b) == OC_OK);
        size_t n = strlen(bodies);
        snprintf(bodies + n, cap - n, "%.*s\n", (int)b.body.len, (const char *)b.body.ptr);
        got++;
    }
}

static void test_voice_input_vertical(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);

    char text[256];
    uint64_t mid = 99;
    uint16_t code = 0;

    /* Offered at auth, with the cap a client cuts speech inside. */
    CHECK(g_auth_stt == 1 && g_auth_stt_max_ms == 30000);

    /* Push to talk: the words come back to the speaker only, with a spoken
     * "at bob" turned into a mention, and nothing is posted. */
    stt_send(&a, 1, OC_STT_MODE_PTT, OC_DEFAULT_CHANNEL, 0, 0x61, 16000, 1, 5);
    CHECK(stt_await(&a, 1, text, sizeof text, &mid, &code, NULL, 0) == 1);
    CHECK(strcmp(text, "segment 5 @bob") == 0 && mid == 0);   /* contract: the test's own input, echoed */

    /* Free talk: two segments sent back to back are posted by the daemon, as
     * alice, in order; everyone gets them as ordinary BROADCASTs and alice's
     * segments close with the message ids. No SEND came from the client. */
    char a_bodies[512] = "", b_bodies[512] = "";
    uint64_t m1 = 0, m2 = 0;
    stt_send(&a, 2, OC_STT_MODE_FREE, OC_DEFAULT_CHANNEL, 0, 0x62, 8000, 1, 7);
    stt_send(&a, 3, OC_STT_MODE_FREE, OC_DEFAULT_CHANNEL, 0, 0x63, 8000, 1, 8);
    CHECK(stt_await(&a, 2, text, sizeof text, &m1, &code, a_bodies, sizeof a_bodies) == 1);
    CHECK(strcmp(text, "segment 7 @bob") == 0 && m1 != 0);   /* contract: the test's own input, echoed */
    CHECK(stt_await(&a, 3, text, sizeof text, &m2, &code, a_bodies, sizeof a_bodies) == 1);
    CHECK(strcmp(text, "segment 8 @bob") == 0 && m2 > m1);   /* contract: the test's own input, echoed */
    read_broadcasts(&b, 2, b_bodies, sizeof b_bodies);
    CHECK(strcmp(b_bodies, "segment 7 @bob\nsegment 8 @bob\n") == 0);   /* contract: the test's own input, echoed */

    /* The same token again is the same message, not a second one: a retried
     * segment posts once, exactly as a retried SEND does. */
    uint64_t m3 = 0;
    stt_send(&a, 4, OC_STT_MODE_FREE, OC_DEFAULT_CHANNEL, 0, 0x62, 8000, 1, 7);
    CHECK(stt_await(&a, 4, text, sizeof text, &m3, &code, NULL, 0) == 1);
    CHECK(m3 == m1);

    /* Nothing heard: answered with no text and no message. */
    stt_send(&a, 5, OC_STT_MODE_FREE, OC_DEFAULT_CHANNEL, 0, 0x65, 4000, 2, 0);
    CHECK(stt_await(&a, 5, text, sizeof text, &mid, &code, NULL, 0) == 1);
    CHECK(text[0] == 0 && mid == 0);

    /* Recognition failing is a refusal of that segment, not of the connection. */
    stt_send(&a, 6, OC_STT_MODE_PTT, OC_DEFAULT_CHANNEL, 0, 0x66, 4000, 3, 0);
    CHECK(stt_await(&a, 6, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OC_ERR_STT_UNAVAILABLE);

    /* Over the cap: refused at BEGIN, before any audio. */
    {
        uint8_t buf[128];
        oc_wbuf w;
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_stt_begin sb = { 7, OC_STT_MODE_PTT, OC_DEFAULT_CHANNEL, 0, {0}, 31u * OC_STT_RATE };
        CHECK(oc_encode_stt_begin(&w, OC_PROTOCOL_VERSION, &sb) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        CHECK(stt_await(&a, 7, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OC_ERR_SEGMENT_TOO_LONG);
    }

    /* A chunk out of order voids the segment. */
    {
        uint8_t buf[128];
        oc_wbuf w;
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_stt_begin sb = { 8, OC_STT_MODE_PTT, OC_DEFAULT_CHANNEL, 0, {0}, 100 };
        CHECK(oc_encode_stt_begin(&w, OC_PROTOCOL_VERSION, &sb) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        uint8_t two[4] = {0};
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_stt_chunk ch = { 8, 1, { two, sizeof two } };
        CHECK(oc_encode_stt_chunk(&w, OC_PROTOCOL_VERSION, &ch) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        CHECK(stt_await(&a, 8, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OC_ERR_TRANSFER_PROTOCOL);
    }

    /* Free talk into a private channel bob is not in: refused before it is
     * recognized, as a SEND there would be. */
    {
        uint8_t buf[256];
        oc_wbuf w;
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_create_channel cc = { oc_slice_str("hushed"), 0 };
        CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cc) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        oc_header hdr;
        oc_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
        oc_channel_info ci;
        CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
        stt_send(&b, 9, OC_STT_MODE_FREE, ci.channel_id, 0, 0x69, 4000, 1, 1);
        CHECK(stt_await(&b, 9, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OC_ERR_NOT_A_MEMBER);
    }

    /* Free talk into an archived channel: refused as a SEND there is (REQ-035). */
    {
        uint8_t buf[256];
        oc_wbuf w;
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_create_channel cc = { oc_slice_str("stilled"), 1 };
        CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cc) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        oc_header hdr;
        oc_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
        oc_channel_info ci;
        CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
        uint64_t stilled = ci.channel_id;
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_update_channel uc = { stilled, OC_CHUP_ARCHIVE, oc_slice_str("") };
        CHECK(oc_encode_update_channel(&w, OC_PROTOCOL_VERSION, &uc) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        int archived = 0;                      /* committed before anything is spoken there */
        for (int i = 0; i < 20 && !archived; i++) {
            CHECK(read_frame(&a, &hdr, &p) == 0);
            if (hdr.msg_type != OC_MSG_CHANNEL_INFO) continue;
            CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
            archived = ci.channel_id == stilled && ci.archived;
        }
        CHECK(archived);
        stt_send(&a, 10, OC_STT_MODE_FREE, stilled, 0, 0x6A, 4000, 1, 1);
        CHECK(stt_await(&a, 10, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OC_ERR_CHANNEL_ARCHIVED);
    }

    /* A speaker who leaves takes what they said with them: a segment still being
     * heard when its connection closes is never posted. The worker hears in
     * order, so had it been posted it would reach bob before the next one. */
    {
        client c;
        CHECK(client_open(&c, port, pin) == 0);
        CHECK(do_handshake(&c) == 0);
        uint64_t uc = 0;
        CHECK(do_auth(&c, "alice", "pw-alice", &uc) == 0);
        __atomic_store_n(&g_stt_slow_in, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_stt_slow_release, 0, __ATOMIC_RELEASE);
        stt_send(&c, 11, OC_STT_MODE_FREE, OC_DEFAULT_CHANNEL, 0, 0x6B, 4000, 4, 1);
        CHECK(WAIT_UNTIL(__atomic_load_n(&g_stt_slow_in, __ATOMIC_ACQUIRE)));   /* being heard */
        int open_before = loop_conns(g_main);
        client_close(&c);
        CHECK(WAIT_UNTIL(loop_conns(g_main) < open_before));   /* the close is seen while it is heard */
        __atomic_store_n(&g_stt_slow_release, 1, __ATOMIC_RELEASE);
        char bodies[256] = "";
        stt_send(&a, 12, OC_STT_MODE_FREE, OC_DEFAULT_CHANNEL, 0, 0x6C, 4000, 1, 12);
        CHECK(stt_await(&a, 12, text, sizeof text, &mid, &code, NULL, 0) == 1 && mid != 0);
        read_broadcasts(&b, 1, bodies, sizeof bodies);
        CHECK(strcmp(bodies, "segment 12 @bob\n") == 0);   /* contract: the stub's words, its mention rendered */
    }

    client_close(&a);
    client_close(&b);
}

/* OC_STT_SEGS_PER_MIN: segments one connection may send a minute. The window
 * opens at a connection's first segment, so a fresh one sending one more than
 * the limit meets it within the minute whatever the clock says. */
static void test_voice_input_rate(int port, const uint8_t *pin) {
    client a;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "carol", "pw", &ua) == 0);
    uint16_t code = 0;
    char text[64];
    for (uint32_t i = 0; i < 60; i++) {
        stt_send(&a, 100 + i, OC_STT_MODE_PTT, OC_DEFAULT_CHANNEL, 0, 0x70, 1, 2, 0);
        CHECK(stt_await(&a, 100 + i, text, sizeof text, NULL, &code, NULL, 0) == 1);
    }
    stt_send(&a, 160, OC_STT_MODE_PTT, OC_DEFAULT_CHANNEL, 0, 0x70, 1, 2, 0);
    CHECK(stt_await(&a, 160, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OC_ERR_STT_UNAVAILABLE);
    client_close(&a);
}

/* --- the sign-in pages (AUTH.md §8.10) ---------------------------------------- */

/* One request to the pages over TLS, as a browser sends it; the status, and the
 * whole response in `resp`. `origin` NULL sends none. */
static int web_call(int port, const uint8_t *pin, const char *method, const char *path,
                    const char *origin, const char *ctype, const char *body, char *resp, size_t cap) {
    client h;
    resp[0] = '\0';
    if (http_client_open(&h, port, pin) != 0) return -1;
    char req[8192], ob[160] = "";
    if (origin) snprintf(ob, sizeof ob, "Origin: %s\r\n", origin);
    size_t bl = body ? strlen(body) : 0;
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: web.test\r\n%s%s%s%sContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s", method, path, ob, ctype ? "Content-Type: " : "",
                     ctype ? ctype : "", ctype ? "\r\n" : "", bl, body ? body : "");
    int rc = -1;
    if (n > 0 && (size_t)n < sizeof req && write_all(&h.conn, (const uint8_t *)req, (size_t)n) == 0) {
        http_read_response(&h, resp, cap);
        if (strncmp(resp, "HTTP/1.1 ", 9) == 0) rc = atoi(resp + 9);
    }
    client_close(&h);
    return rc;
}

#define FORM "application/x-www-form-urlencoded"
#define GOOD_ORIGIN "https://web.test"

/* The token a sign-in's 303 carries to the callback, into `tok`. 1 if there. */
static int token_of(const char *resp, char *tok, size_t cap) {
    const char *l = strstr(resp, "\r\nLocation: http://127.0.0.1:5/cb?token=");   /* contract: HTTP */
    if (!l) return 0;
    l += strlen("\r\nLocation: http://127.0.0.1:5/cb?token=");
    size_t n = strcspn(l, "\r\n");
    if (n == 0 || n >= cap) return 0;
    memcpy(tok, l, n); tok[n] = '\0';
    return 1;
}

/* That the daemon closes `c`: 1 once its stream ends, frames on the way
 * skipped. That a connection stays open is peer_open's. */
static int peer_closed(client *c) {
    int closed = -1;
    while (closed < 0) {
        const uint8_t *frame; size_t flen;
        int r = oc_framebuf_next(&c->fb, &frame, &flen);
        if (r == 1) continue;
        if (r < 0) { closed = 1; break; }
        uint8_t buf[4096]; size_t n = 0;
        oc_tls_status st = oc_tls_read(&c->conn, buf, sizeof buf, &n);
        if (st == OC_TLS_WANT_READ || st == OC_TLS_WANT_WRITE) continue;
        if (st != OC_TLS_OK || oc_framebuf_push(&c->fb, buf, n) != 0) closed = 1;
    }
    return closed;
}

/* A person deactivates their own account (REQ-033): every connection of
 * theirs is dropped, this one among them, as a removal drops them, and signing
 * in again is refused. On a loop of its own, so the suite's accounts stay. */
static void test_deactivate_self_wire(void) {
    oc_tls_server srv;
    uint8_t pin[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_init(&srv, NULL, NULL) == 0 && oc_tls_server_fingerprint(&srv, pin) == 0);
    db_unlink("itest_deactivate.db");
    oc_dbwriter *dbw = oc_dbwriter_start(tpath("itest_deactivate.db"));
    CHECK(dbw != NULL);
    if (!dbw) { oc_tls_server_free(&srv); return; }
    oc_dbwriter_set_pw_mem(dbw, 2048);   /* a cheap Argon2id for tests */
    CHECK(oc_dbwriter_register_local(dbw, "olive", "pw-olive", OC_ROLE_OWNER, 2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw, "dana", "pw-dana", OC_ROLE_MEMBER, 2048) != 0);
    struct loop_arg la; pthread_t th;
    int port = start_loop(&la, &th, &srv, dbw, 0);
    CHECK(port != 0);
    if (!port) { oc_dbwriter_stop(dbw); oc_tls_server_free(&srv); return; }
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "dana", "pw-dana", &ua) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0 && do_auth(&b, "dana", "pw-dana", &ub) == 0);
    uint8_t buf[16]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_deactivate_self(&w, OC_PROTOCOL_VERSION) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(peer_closed(&a) == 1);
    CHECK(peer_closed(&b) == 1);   /* her other device too */
    client_close(&a);
    client_close(&b);
    client c2;
    uint64_t uc = 0;
    CHECK(client_open(&c2, port, pin) == 0 && do_handshake(&c2) == 0);
    CHECK(do_auth(&c2, "dana", "pw-dana", &uc) != 0);   /* refused */
    client_close(&c2);
    stop_loop(&la, th);
    oc_dbwriter_stop(dbw);
    oc_tls_server_free(&srv);
    db_unlink("itest_deactivate.db");
}

/* How many sessions the signed-in `c` sees, or -1; `current` how many of them
 * it is told are its own. */
static int session_count_of(client *c, int *current) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    if (oc_encode_list_sessions(&w, OC_PROTOCOL_VERSION) != OC_OK || write_all(&c->conn, buf, w.len) != 0)
        return -1;
    oc_header hdr; oc_rbuf p;
    for (int i = 0; i < 16; i++) {
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OC_MSG_SESSION_LIST) continue;
        oc_session_entry e[OC_MAX_SESSIONS]; uint16_t n = 0;
        if (oc_decode_session_list(&p, e, OC_MAX_SESSIONS, &n) != OC_OK) return -1;
        if (current) { *current = 0; for (uint16_t k = 0; k < n; k++) *current += e[k].current; }
        return (int)n;
    }
    return -1;
}

/* Whether the daemon kept the signed-in `c`: it answers a request on it. The
 * daemon handles a connection's frames in order, after whatever closed or kept
 * it, so the answer is proof without waiting out a timeout. */
static int peer_open(client *c) { return session_count_of(c, NULL) >= 0; }

static int signed_in(client *c, int port, const uint8_t *pin, const char *user, const char *pw) {
    uint64_t uid = 0;
    return client_open(c, port, pin) == 0 && do_handshake(c) == 0 && do_auth(c, user, pw, &uid) == 0 ? 0 : -1;
}

static uint64_t g_ned;   /* a member for removing and bringing back */

/* An administrator's reset over the wire (AUTH.md §2): an owner gets the link's
 * token for a member's account; a member gets no link for anybody. */
static void test_reset_frame(int port, const uint8_t *pin) {
    client a, b;
    uint64_t alice = 0, carol = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &alice) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0 && do_auth(&b, "carol", "pw", &carol) == 0);
    for (int k = 0; k < 2; k++) {
        client *c = k ? &b : &a;
        uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_reset_credential rc = { k ? alice : carol, 0 };
        CHECK(oc_encode_reset_credential(&w, OC_PROTOCOL_VERSION, &rc) == OC_OK && write_all(&c->conn, buf, w.len) == 0);
        oc_header hdr; oc_rbuf p; int got = 0;
        for (int i = 0; i < 16 && !got; i++) {
            if (read_frame(c, &hdr, &p) != 0) break;
            if (!k && hdr.msg_type == OC_MSG_CREDENTIAL_RESET) {
                oc_credential_reset cr;
                CHECK(oc_decode_credential_reset(&p, &cr) == OC_OK && cr.user_id == carol && cr.token.len == 64);
                got = 1;
            } else if (k && hdr.msg_type == OC_MSG_ERROR) {
                oc_error e;
                CHECK(oc_decode_error(&p, &e) == OC_OK && e.code == OC_ERR_FORBIDDEN);
                got = 1;
            }
        }
        CHECK(got);
    }
    /* Removed, then brought back (REQ-033): the roster says so, and the owner
     * gets the link that gives them a password again. */
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_remove_user ru = { g_ned };
    CHECK(oc_encode_remove_user(&w, OC_PROTOCOL_VERSION, &ru) == OC_OK && write_all(&a.conn, buf, w.len) == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_enable_user eu = { g_ned };
    CHECK(oc_encode_enable_user(&w, OC_PROTOCOL_VERSION, &eu) == OC_OK && write_all(&a.conn, buf, w.len) == 0);
    int removed = 0, back = 0, link = 0;
    oc_header hdr; oc_rbuf p;
    for (int i = 0; i < 24 && !link; i++) {
        if (read_frame(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type == OC_MSG_USER_UPDATED) {
            oc_user_updated u;
            if (oc_decode_user_updated(&p, &u) == OC_OK && u.user_id == g_ned) { if (u.disabled) removed = 1; else back = 1; }
        } else if (hdr.msg_type == OC_MSG_CREDENTIAL_RESET) {
            oc_credential_reset cr;
            link = oc_decode_credential_reset(&p, &cr) == OC_OK && cr.user_id == g_ned && cr.token.len == 64;
        }
    }
    CHECK(removed && back && link);
    client_close(&a); client_close(&b);
}

/* The ids of the sessions the signed-in `c` sees, and which is its own. */
static int session_list_read(client *c, uint64_t *ids, int cap, int *mine) {
    oc_header hdr; oc_rbuf p;
    for (int i = 0; i < 16; i++) {
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OC_MSG_SESSION_LIST) continue;
        oc_session_entry e[OC_MAX_SESSIONS]; uint16_t n = 0;
        if (oc_decode_session_list(&p, e, OC_MAX_SESSIONS, &n) != OC_OK) return -1;
        for (uint16_t k = 0; k < n && k < cap; k++) { ids[k] = e[k].session_id; if (e[k].current) *mine = k; }
        return n;
    }
    return -1;
}

static int session_ids(client *c, uint64_t *ids, int cap, int *mine) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    if (oc_encode_list_sessions(&w, OC_PROTOCOL_VERSION) != OC_OK || write_all(&c->conn, buf, w.len) != 0) return -1;
    return session_list_read(c, ids, cap, mine);
}

/* How many of sid's sessions have a last_seen_ms written since it was set to 1. */
static int sid_sessions_seen(sqlite3 *db) {
    int n = 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM sessions WHERE last_seen_ms > 1 AND "
                           "user_id=(SELECT id FROM users WHERE subject='local:sid');", -1, &st, NULL);
    if (st && sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return n;
}

/* GET_PROFILE over the wire: my own, asked as 0, comes back whole, the phone
 * with it; someone else asking for mine gets it without the phone. Answered to
 * the asking connection only. */
static void test_get_profile(int port, const uint8_t *pin) {
    client a, s;
    uint64_t ua = 0, us = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 &&
          do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(client_open(&s, port, pin) == 0 && do_handshake(&s) == 0 &&
          do_auth(&s, "sid", "pw-sid", &us) == 0);
    uint8_t buf[512]; oc_wbuf w; oc_header h; oc_rbuf p;
    oc_set_profile sp;
    memset(&sp, 0, sizeof sp);
    sp.full_name = oc_slice_str("Alice Liddell");
    sp.phone = oc_slice_str("+1 555 0100");
    sp.timezone = oc_slice_str("Europe/London");
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_set_profile(&w, OC_PROTOCOL_VERSION, &sp) == OC_OK && write_all(&a.conn, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_PROFILE_INFO, &h, &p) == 0);          /* the save's own answer */

    oc_get_profile gp = { 0 };
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_get_profile(&w, OC_PROTOCOL_VERSION, &gp) == OC_OK && write_all(&a.conn, buf, w.len) == 0);
    oc_profile_info pi;
    CHECK(read_type(&a, OC_MSG_PROFILE_INFO, &h, &p) == 0 && oc_decode_profile_info(&p, &pi) == OC_OK);
    CHECK(pi.user_id == ua && pi.phone.len == 11 && memcmp(pi.phone.ptr, "+1 555 0100", 11) == 0);
    CHECK(pi.timezone.len == 13 && memcmp(pi.timezone.ptr, "Europe/London", 13) == 0);

    gp.user_id = ua;
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_get_profile(&w, OC_PROTOCOL_VERSION, &gp) == OC_OK && write_all(&s.conn, buf, w.len) == 0);
    CHECK(read_type(&s, OC_MSG_PROFILE_INFO, &h, &p) == 0 && oc_decode_profile_info(&p, &pi) == OC_OK);
    CHECK(pi.user_id == ua && pi.phone.len == 0);
    CHECK(pi.full_name.len == 13 && memcmp(pi.full_name.ptr, "Alice Liddell", 13) == 0);
    client_close(&s);
    client_close(&a);
}

/* A message folded away (SET_COLLAPSED) is told to every connection of the
 * person who folded it -- the one that asked and their other device -- and to
 * nobody else; opening it is told the same way. */
static void test_collapsed_sync(int port, const uint8_t *pin) {
    client a1, a2, other;
    uint64_t ua = 0, uo = 0;
    CHECK(client_open(&a1, port, pin) == 0 && do_handshake(&a1) == 0 && do_auth(&a1, "sid", "pw-sid", &ua) == 0);
    CHECK(client_open(&a2, port, pin) == 0 && do_handshake(&a2) == 0 && do_auth(&a2, "sid", "pw-sid", &ua) == 0);
    CHECK(client_open(&other, port, pin) == 0 && do_handshake(&other) == 0 &&
          do_auth(&other, "alice", "pw-alice", &uo) == 0);
    uint8_t idem[OC_IDEM_SIZE]; memset(idem, 0x6D, sizeof idem);
    uint8_t buf[256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_send sd = {0}; sd.channel_id = 1; memcpy(sd.idem, idem, OC_IDEM_SIZE);
    sd.body = oc_slice_str("a long log to fold");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &sd) == OC_OK && write_all(&a1.conn, buf, w.len) == 0);
    oc_header h; oc_rbuf p;
    CHECK(read_type(&a1, OC_MSG_SEND_ACK, &h, &p) == 0);
    oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK);

    for (int on = 1; on >= 0; on--) {
        oc_set_collapsed sc = { ack.message_id, (uint8_t)on }, got;
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_set_collapsed(&w, OC_PROTOCOL_VERSION, &sc) == OC_OK && write_all(&a1.conn, buf, w.len) == 0);
        CHECK(read_type(&a1, OC_MSG_COLLAPSED_UPDATED, &h, &p) == 0 && oc_decode_set_collapsed(&p, &got) == OC_OK);
        CHECK(got.message_id == ack.message_id && got.on == on);
        CHECK(read_type(&a2, OC_MSG_COLLAPSED_UPDATED, &h, &p) == 0 && oc_decode_set_collapsed(&p, &got) == OC_OK);
        CHECK(got.message_id == ack.message_id && got.on == on);
    }
    /* alice heard the message, and nothing of its folding: her next frame,
     * asked for now, is the answer to her own question. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_saved(&w, OC_PROTOCOL_VERSION) == OC_OK && write_all(&other.conn, buf, w.len) == 0);
    int heard = 0;
    for (;;) {
        if (read_frame(&other, &h, &p) != 0) break;
        if (h.msg_type == OC_MSG_COLLAPSED_UPDATED) heard = 1;
        if (h.msg_type == OC_MSG_SAVED) break;
    }
    CHECK(!heard);
    client_close(&other); client_close(&a2); client_close(&a1);
}

/* A message moved (REQ-053) is told to the readers of both channels, each of
 * them once: here Sid's message goes from the open channel to a private one of
 * Alice's, so Sid hears it leave and Alice, in both, hears it one time. (Not
 * Bob: the admin test has removed him by now.) */
static void test_move_message_live(int port, const uint8_t *pin) {
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0 && do_auth(&b, "sid", "pw-sid", &ub) == 0);
    uint8_t buf[256]; oc_wbuf w; oc_header h; oc_rbuf p;

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_channel cch = { oc_slice_str("move-room"), 0 };
    CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cch) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &h, &p) == 0);
    oc_channel_info info; CHECK(oc_decode_channel_info(&p, &info) == OC_OK);
    uint64_t room = info.channel_id;

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send sd = {0}; sd.channel_id = 1; memset(sd.idem, 0x7A, OC_IDEM_SIZE);
    sd.body = oc_slice_str("this belongs in move-room");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &sd) == OC_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_SEND_ACK, &h, &p) == 0);
    oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK);

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_move_message mm = { ack.message_id, room, 0, 1 };
    CHECK(oc_encode_move_message(&w, OC_PROTOCOL_VERSION, &mm) == OC_OK && send_frame(&a, buf, w.len) == 0);
    oc_message_moved got;
    CHECK(read_type(&a, OC_MSG_MESSAGE_MOVED, &h, &p) == 0 && oc_decode_message_moved(&p, &got) == OC_OK);
    CHECK(got.message_id == ack.message_id && got.from_channel == 1 && got.to_channel == room &&
          got.to_parent == 0 && got.count == 1);
    CHECK(read_type(&b, OC_MSG_MESSAGE_MOVED, &h, &p) == 0 && oc_decode_message_moved(&p, &got) == OC_OK);
    CHECK(got.message_id == ack.message_id && got.to_channel == room);
    /* Alice heard it once: her next frames, up to the answer to a question
     * asked now, hold no second one. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_saved(&w, OC_PROTOCOL_VERSION) == OC_OK && send_frame(&a, buf, w.len) == 0);
    int again = 0;
    for (;;) {
        if (read_frame(&a, &h, &p) != 0) break;
        if (h.msg_type == OC_MSG_MESSAGE_MOVED) again = 1;
        if (h.msg_type == OC_MSG_SAVED) break;
    }
    CHECK(!again);
    /* Sid may not move it back: it is in a channel he cannot post in. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_move_message back = { ack.message_id, 1, 0, 0 };
    CHECK(oc_encode_move_message(&w, OC_PROTOCOL_VERSION, &back) == OC_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_ERROR, &h, &p) == 0);
    oc_error er; CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_UNKNOWN_MESSAGE);
    client_close(&b); client_close(&a);
}

/* One device signed out on its own (REQ-182): its connection closes, the list
 * comes back without it, the asker's own goes on, and a session id that is not
 * the asker's does nothing. Sessions in use have last_seen_ms written in
 * batches; one not in use is left alone (REQ-181). */
static void test_revoke_one_session(int port, const uint8_t *pin) {
    client a, b;
    CHECK(signed_in(&a, port, pin, "sid", "pw-sid") == 0);
    CHECK(signed_in(&b, port, pin, "sid", "pw-sid") == 0);
    uint64_t ids[8]; int mine = -1;
    CHECK(session_ids(&a, ids, 8, &mine) == 2 && mine >= 0);
    uint64_t other = ids[mine == 0 ? 1 : 0];
    /* Another user's real session, named by its id: untouched. */
    client al;
    uint64_t alids[8]; int almine = -1;
    CHECK(signed_in(&al, port, pin, "alice", "pw-alice") == 0);
    CHECK(session_ids(&al, alids, 8, &almine) >= 1 && almine >= 0);
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_revoke_session rs = { alids[almine] };   /* alice's, not sid's */
    CHECK(oc_encode_revoke_session(&w, OC_PROTOCOL_VERSION, &rs) == OC_OK && write_all(&a.conn, buf, w.len) == 0);
    CHECK(session_list_read(&a, ids, 8, &mine) == 2);     /* the answer: the list, both still there */
    CHECK(peer_open(&b));
    CHECK(peer_open(&al));
    int almine2 = -1;
    CHECK(session_ids(&al, alids, 8, &almine2) >= 1 && almine2 >= 0);   /* her row is still there */
    client_close(&al);
    oc_wbuf_init(&w, buf, sizeof buf);
    rs.session_id = other;
    CHECK(oc_encode_revoke_session(&w, OC_PROTOCOL_VERSION, &rs) == OC_OK && write_all(&a.conn, buf, w.len) == 0);
    CHECK(peer_closed(&b) == 1);
    CHECK(session_list_read(&a, ids, 8, &mine) == 1 && mine == 0);
    client_close(&b);

    /* In use: last_seen_ms moves once the interval is up; idle: it stays. The
     * interval passes on the loop's clock, advanced past it. */
    oc_netloop_set_seen_ms(300);
    client idle;
    CHECK(signed_in(&idle, port, pin, "sid", "pw-sid") == 0);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(tpath("itest_netloop.db"), &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    CHECK(sqlite3_exec(db, "UPDATE sessions SET last_seen_ms=1 WHERE user_id=(SELECT id FROM users WHERE subject='local:sid');",
                       NULL, NULL, NULL) == SQLITE_OK);
    oc_netloop_advance_clock_ms(400);                  /* the 300 ms interval is up */
    CHECK(session_ids(&a, ids, 8, &mine) == 2);         /* a frame: a is in use */
    CHECK(WAIT_UNTIL(sid_sessions_seen(db) >= 1));
    CHECK(sid_sessions_seen(db) == 1);                   /* a's, and not the idle one's */
    sqlite3_close(db);
    oc_netloop_set_seen_ms(0);
    client_close(&a); client_close(&idle);
}

/* A device token is checked on the wire: one no device issues -- too long, with
 * a quote or a NUL -- is refused rather than cut short or stored (ARCH-85). */
static void test_device_token_wire(int port, const uint8_t *pin) {
    client a;
    CHECK(signed_in(&a, port, pin, "carol", "pw") == 0);
    static char big[OC_DEVICE_TOKEN_MAX + 64];
    memset(big, 'a', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    /* A NUL inside would otherwise store the token cut short at it. */
    oc_slice toks[4] = { oc_slice_str(big), oc_slice_str("tok\"carol"), { (const uint8_t *)"tok\0carol", 9 },
                         oc_slice_str("tok-carol") };
    for (int i = 0; i < 4; i++) {
        uint8_t buf[OC_DEVICE_TOKEN_MAX + 256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_register_device_token rd = { OC_PUSH_FCM, toks[i] };
        CHECK(oc_encode_register_device_token(&w, OC_PROTOCOL_VERSION, &rd) == OC_OK &&
              write_all(&a.conn, buf, w.len) == 0);
        oc_header hdr; oc_rbuf p; int got = -1;
        for (int k = 0; k < 16 && got < 0; k++) {
            if (read_frame(&a, &hdr, &p) != 0) break;
            if (hdr.msg_type != OC_MSG_DEVICE_TOKEN_ACK) continue;
            oc_device_token_ack ack;
            got = oc_decode_device_token_ack(&p, &ack) == OC_OK ? ack.ok : -1;
        }
        CHECK(got == (i == 3));
    }
    client_close(&a);
}

/* A connection that has not signed in is let go (REQ-191): a failed AUTH ends
 * it, and one that never signs in -- or never says HELLO -- is closed once its
 * time is up, while a signed-in one is kept. */
static void test_unauthed_closed(int port, const uint8_t *pin) {
    client a;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0);
    {   /* a token the daemon's page never issued */
        uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_auth au = { OC_AUTH_OIDC, oc_slice_str("local"), oc_slice_str("eyJ.not.issued"), oc_slice_str("v"), { NULL, 0 } };
        CHECK(oc_encode_auth(&w, OC_PROTOCOL_VERSION, &au) == OC_OK && write_all(&a.conn, buf, w.len) == 0);
    }
    CHECK(peer_closed(&a) == 1);
    client_close(&a);

    /* The close is long against the TLS, the sign-in page and the password
     * check that signing in races. A timer's test (the time running out), so
     * in the ordinary build only. */
    if (OC_UNDER_TSAN) return;
    const int unauthed_ms = 4000;
    oc_netloop_set_unauthed_ms(unauthed_ms);
    client idle, quiet, in;
    CHECK(client_open(&idle, port, pin) == 0 && do_handshake(&idle) == 0);
    CHECK(client_open(&quiet, port, pin) == 0);                 /* TLS, then nothing */
    int in_ok = signed_in(&in, port, pin, "carol", "pw") == 0;
    CHECK(in_ok);
    CHECK(peer_closed(&idle) == 1);
    CHECK(peer_closed(&quiet) == 1);
    CHECK(in_ok && peer_open(&in));
    oc_netloop_set_unauthed_ms(0);
    client_close(&idle); client_close(&quiet);
    if (in_ok) client_close(&in);
}

/* Revoking a user's sessions closes their other live connections, which are
 * authenticated in memory and would otherwise carry on (REQ-182): a password
 * change on the page signs every device out (the page is no session, so none
 * is the changer's), signing out everywhere keeps none, and signing out this
 * device leaves the others alone. */
static void test_revoke_other_devices(int port, const uint8_t *pin) {
    client a, b, c;
    CHECK(signed_in(&a, port, pin, "roy", "pw-roy") == 0);
    CHECK(signed_in(&b, port, pin, "roy", "pw-roy") == 0);
    CHECK(signed_in(&c, port, pin, "roy", "pw-roy") == 0);
    int cur = 0;
    CHECK(session_count_of(&a, &cur) == 3 && cur == 1);   /* a fresh sign-in knows its own */
    char why[256];
    CHECK(oc_test_change_password("127.0.0.1", port, pin, "roy", "pw-roy", "saffron-glacier-ember", why, sizeof why) == 0);
    CHECK(peer_closed(&a) == 1);
    CHECK(peer_closed(&b) == 1);
    CHECK(peer_closed(&c) == 1);
    client_close(&b); client_close(&c);
    /* The old password is spent, the new one works. */
    CHECK(oc_test_change_password("127.0.0.1", port, pin, "roy", "pw-roy", "pw-x", why, sizeof why) != 0);
    CHECK(signed_in(&a, port, pin, "roy", "saffron-glacier-ember") == 0);

    /* Signing out this device leaves the user's others signed in. */
    client d, e;
    uint8_t buf[256]; oc_wbuf w;
    CHECK(signed_in(&d, port, pin, "roy", "saffron-glacier-ember") == 0);
    CHECK(signed_in(&e, port, pin, "roy", "saffron-glacier-ember") == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    uint8_t none[OC_SESSION_TOKEN_LEN] = {0};
    oc_logout lo = { OC_LOGOUT_THIS, { none, sizeof none } };
    CHECK(oc_encode_logout(&w, OC_PROTOCOL_VERSION, &lo) == OC_OK && write_all(&e.conn, buf, w.len) == 0);
    CHECK(peer_closed(&e) == 1);
    CHECK(peer_open(&d) && peer_open(&a));
    client_close(&e);

    /* Signing out everywhere closes every connection the user has. */
    oc_wbuf_init(&w, buf, sizeof buf);
    lo.scope = OC_LOGOUT_ALL;
    CHECK(oc_encode_logout(&w, OC_PROTOCOL_VERSION, &lo) == OC_OK && write_all(&d.conn, buf, w.len) == 0);
    CHECK(peer_closed(&d) == 1);
    CHECK(peer_closed(&a) == 1);
    client_close(&a); client_close(&d);
}

/* Present a token on the AUTH path, as the client does after the browser: 0 and
 * the user on AUTH_OK, else the ERROR's code. */
static int token_auth(int port, const uint8_t *pin, const char *tok, const char *verifier, uint64_t *uid) {
    client a;
    if (client_open(&a, port, pin) != 0 || do_handshake(&a) != 0) return -1;
    uint8_t buf[4096]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_auth au = { OC_AUTH_OIDC, oc_slice_str("local"), oc_slice_str(tok), oc_slice_str(verifier), { NULL, 0 } };
    int rc = -1;
    oc_header hdr; oc_rbuf p;
    if (oc_encode_auth(&w, OC_PROTOCOL_VERSION, &au) == OC_OK && write_all(&a.conn, buf, w.len) == 0 &&
        read_frame_raw(&a, &hdr, &p) == 0) {
        if (hdr.msg_type == OC_MSG_AUTH_OK) {
            oc_auth_ok ok;
            if (oc_decode_auth_ok(&p, &ok) == OC_OK) { *uid = ok.user_id; rc = 0; }
        } else if (hdr.msg_type == OC_MSG_ERROR) {
            oc_error e;
            if (oc_decode_error(&p, &e) == OC_OK) rc = e.code;
        }
    }
    client_close(&a);
    return rc;
}

/* A sign-in on the pages, for `user`: the status, and the token if one came. */
static int web_signin(int port, const uint8_t *pin, const char *user, const char *pw, const char *challenge,
                      char *tok, size_t cap, char *resp, size_t rcap) {
    char body[512];
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&username=%s&password=%s",
             challenge, user, pw);
    int st = web_call(port, pin, "POST", "/signin", GOOD_ORIGIN, FORM, body, resp, rcap);
    if (tok) { tok[0] = '\0'; token_of(resp, tok, cap); }
    return st;
}

/* The text between `after` and the next `until` in `page`, or 0. */
/* The rule for a new password as a page carries it: its constant, escaped as
 * the page escapes it -- the words are checked through the constant, never
 * spelled out here. */
static const char *pw_rule_html(void) {
    static char out[512];
    size_t o = 0;
    if (!out[0]) oc_html_escape(out, sizeof out, &o, OC_PW_RULE_TEXT, strlen(OC_PW_RULE_TEXT));
    return out;
}

static int between(const char *page, const char *after, const char *until, char *out, size_t cap) {
    const char *k = strstr(page, after);
    if (!k) return 0;
    k += strlen(after);
    const char *e = strstr(k, until);
    if (!e || (size_t)(e - k) >= cap) return 0;
    memcpy(out, k, (size_t)(e - k)); out[e - k] = '\0';
    return 1;
}

/* `src`, as a page at `path` names it, resolved to the path a browser asks for:
 * absolute as it is, else beside the page, each "../" one level up. */
static int page_ref(const char *path, const char *src, char *out, size_t cap) {
    if (src[0] == '/') return snprintf(out, cap, "%s", src) < (int)cap ? 0 : -1;
    char dir[256];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash) return -1;
    slash[1] = '\0';
    while (strncmp(src, "../", 3) == 0) {
        src += 3;
        size_t n = strlen(dir);
        if (n > 1) { dir[n - 1] = '\0'; slash = strrchr(dir, '/'); slash[1] = '\0'; }
    }
    return snprintf(out, cap, "%s%s", dir, src) < (int)cap ? 0 : -1;
}

/* RFC 4648 base32 back to bytes, as an authenticator reads a typed key. */
static size_t base32_bytes(const char *in, uint8_t *out, size_t cap) {
    uint32_t buf = 0; int bits = 0; size_t n = 0;
    for (; *in; in++) {
        const char *A = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567", *p = strchr(A, *in);
        if (!p) return 0;
        buf = (buf << 5) | (uint32_t)(p - A); bits += 5;
        if (bits >= 8) { if (n == cap) return 0; out[n++] = (uint8_t)(buf >> (bits - 8)); bits -= 8; }
    }
    return n;
}

/* The ticket a step page carries, from its hidden field. */
static int ticket_of(const char *page, char *out, size_t cap) {
    const char *k = strstr(page, "name=\"ticket\" value=\"");   /* contract: the page's markup */
    if (!k) return 0;
    k += 21;
    const char *e = strchr(k, '"');
    if (!e || (size_t)(e - k) >= cap) return 0;
    memcpy(out, k, (size_t)(e - k)); out[e - k] = '\0';
    return 1;
}

/* The step's post: the status, and a sign-in's token if one came. */
static int web_verify(int port, const uint8_t *pin, const char *ticket, const char *code,
                      char *tok, size_t cap, char *resp, size_t rcap) {
    char body[256];
    snprintf(body, sizeof body, "ticket=%s&code=%s", ticket, code);
    int st = web_call(port, pin, "POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, rcap);
    if (tok) { tok[0] = '\0'; token_of(resp, tok, cap); }
    return st;
}

/* --- a fake OpenID provider, for direct connections (AUTH.md §8.5) -------- */

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/rsa.h>

typedef struct {
    int      lfd, port, stop, up;
    mbedtls_pk_context key;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context rng;
    char     jwks[1024];
    /* The one sign-in under way: what /authorize would have recorded. */
    char     code[32], nonce[64], challenge[64], sub[64], email[96], seen_verifier[96];
    int      tokens;   /* token requests received, good or not */
} fake_idp;

static void idp_b64u(const uint8_t *in, size_t n, char *out) { oc_base64url_encode(in, n, out); }

static void idp_reply(int fd, int status, const char *ctype, const char *body) {
    char h[256];
    int n = snprintf(h, sizeof h, "HTTP/1.1 %d X\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                     status, ctype, strlen(body));
    if (write(fd, h, (size_t)n) < 0 || write(fd, body, strlen(body)) < 0) return;
}

/* An RS256 ID token for the sign-in under way. */
static void idp_token(fake_idp *f, char *out, size_t cap) {
    char iss[64], hdr[] = "{\"alg\":\"RS256\",\"kid\":\"k1\"}", pl[600], hb[80], pb[900], in[1000], sb[400];
    snprintf(iss, sizeof iss, "http://127.0.0.1:%d", f->port);
    unsigned long long now = (unsigned long long)time(NULL);
    snprintf(pl, sizeof pl, "{\"iss\":\"%s\",\"aud\":\"oc-client\",\"sub\":\"%s\",\"nonce\":\"%s\",\"exp\":%llu,"
             "\"iat\":%llu,\"email\":\"%s\",\"email_verified\":true}", iss, f->sub, f->nonce, now + 300, now, f->email);
    idp_b64u((const uint8_t *)hdr, strlen(hdr), hb);
    idp_b64u((const uint8_t *)pl, strlen(pl), pb);
    snprintf(in, sizeof in, "%s.%s", hb, pb);
    uint8_t h[32], sig[256]; size_t sl = 0;
    mbedtls_sha256((const unsigned char *)in, strlen(in), h, 0);
    mbedtls_pk_sign(&f->key, MBEDTLS_MD_SHA256, h, 32, sig, sizeof sig, &sl, mbedtls_ctr_drbg_random, &f->rng);
    idp_b64u(sig, sl, sb);
    snprintf(out, cap, "%s.%s", in, sb);
}

static void *idp_thread(void *arg) {
    fake_idp *f = arg;
    while (!__atomic_load_n(&f->stop, __ATOMIC_ACQUIRE)) {
        struct pollfd pf = { f->lfd, POLLIN, 0 };
        if (poll(&pf, 1, 100) <= 0) continue;
        int fd = accept(f->lfd, NULL, NULL);
        if (fd < 0) continue;
        char req[8192]; size_t got = 0; ssize_t r;
        while (got < sizeof req - 1 && (r = read(fd, req + got, sizeof req - 1 - got)) > 0) {
            got += (size_t)r; req[got] = '\0';
            char *he = strstr(req, "\r\n\r\n");
            if (!he) continue;
            const char *cl = strstr(req, "Content-Length: ");   /* contract: HTTP */
            size_t want = cl ? (size_t)atoi(cl + 16) : 0;
            if (got >= (size_t)(he + 4 - req) + want) break;
        }
        if (!__atomic_load_n(&f->up, __ATOMIC_ACQUIRE)) { idp_reply(fd, 503, "text/plain", "down"); close(fd); continue; }
        char base[64];
        snprintf(base, sizeof base, "http://127.0.0.1:%d", f->port);
        if (!strncmp(req, "GET /.well-known/openid-configuration", 37)) {   /* contract: the fake provider's request line */
            char doc[600];
            snprintf(doc, sizeof doc, "{\"issuer\":\"%s\",\"authorization_endpoint\":\"%s/authorize\","
                     "\"token_endpoint\":\"%s/token\",\"jwks_uri\":\"%s/jwks\"}", base, base, base, base);
            idp_reply(fd, 200, "application/json", doc);
        } else if (!strncmp(req, "GET /jwks", 9)) {   /* contract: the fake provider's request line */
            idp_reply(fd, 200, "application/json", f->jwks);
        } else if (!strncmp(req, "POST /token", 11)) {   /* contract: the fake provider's request line */
            __atomic_add_fetch(&f->tokens, 1, __ATOMIC_RELEASE);
            const char *body = strstr(req, "\r\n\r\n") + 4;
            char code[64] = "", ver[80] = "";
            oc_query_get(body, "code", code, sizeof code);
            oc_query_get(body, "code_verifier", ver, sizeof ver);
            snprintf(f->seen_verifier, sizeof f->seen_verifier, "%s", ver);
            /* The code is good once, and only with the verifier its challenge hashed. */
            int ok = code[0] && !strcmp(code, f->code) && oc_jwt_nonce_matches(f->challenge, (const uint8_t *)ver, strlen(ver));
            f->code[0] = '\0';
            if (!ok) { idp_reply(fd, 400, "application/json", "{\"error\":\"invalid_grant\"}"); close(fd); continue; }
            char tok[1500], resp[1700];
            idp_token(f, tok, sizeof tok);
            snprintf(resp, sizeof resp, "{\"access_token\":\"x\",\"token_type\":\"Bearer\",\"id_token\":\"%s\"}", tok);
            idp_reply(fd, 200, "application/json", resp);
        } else idp_reply(fd, 404, "text/plain", "no");
        close(fd);
    }
    return NULL;
}

static int idp_start(fake_idp *f, pthread_t *th) {
    memset(f, 0, sizeof *f);
    mbedtls_pk_init(&f->key); mbedtls_entropy_init(&f->ent); mbedtls_ctr_drbg_init(&f->rng);
    if (mbedtls_ctr_drbg_seed(&f->rng, mbedtls_entropy_func, &f->ent, (const unsigned char *)"idp", 3) ||
        mbedtls_pk_setup(&f->key, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) ||
        mbedtls_rsa_gen_key(mbedtls_pk_rsa(f->key), mbedtls_ctr_drbg_random, &f->rng, 2048, 65537)) return -1;
    uint8_t n[256], e[3] = { 1, 0, 1 };
    mbedtls_rsa_export_raw(mbedtls_pk_rsa(f->key), n, sizeof n, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    char nb[400], eb[8];
    idp_b64u(n, sizeof n, nb); idp_b64u(e, 3, eb);
    snprintf(f->jwks, sizeof f->jwks, "{\"keys\":[{\"kty\":\"RSA\",\"kid\":\"k1\",\"use\":\"sig\",\"n\":\"%s\",\"e\":\"%s\"}]}", nb, eb);
    f->lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    int one = 1;
    setsockopt(f->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(f->lfd, (struct sockaddr *)&a, sizeof a) || listen(f->lfd, 16) ||
        getsockname(f->lfd, (struct sockaddr *)&a, &al)) return -1;
    f->port = ntohs(a.sin_port);
    f->up = 1;
    return pthread_create(th, NULL, idp_thread, f);
}

static void idp_stop(fake_idp *f, pthread_t th) {
    __atomic_store_n(&f->stop, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
    close(f->lfd);
    mbedtls_pk_free(&f->key); mbedtls_ctr_drbg_free(&f->rng); mbedtls_entropy_free(&f->ent);
}

/* AUTH_BEGIN for `source`: the authorize URL, or the ERROR's code. */
static int direct_begin(client *c, const char *source, const char *challenge, char *url, size_t cap) {
    uint8_t buf[600]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_auth_begin b = { oc_slice_str(source), oc_slice_str("http://127.0.0.1:5/cb"), oc_slice_str(challenge) };
    if (oc_encode_auth_begin(&w, OC_PROTOCOL_VERSION, &b) != OC_OK || write_all(&c->conn, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_frame_raw(c, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OC_MSG_ERROR) { oc_error e; return oc_decode_error(&p, &e) == OC_OK ? e.code : -1; }
    oc_auth_redirect ar;
    if (hdr.msg_type != OC_MSG_AUTH_REDIRECT || oc_decode_auth_redirect(&p, &ar) != OC_OK) return -1;
    snprintf(url, cap, "%.*s", (int)ar.authorize_url.len, (const char *)ar.authorize_url.ptr);
    return 0;
}

/* AUTH with a code: 0 and the user on AUTH_OK, else the ERROR's code. */
static int direct_auth(client *c, const char *source, const char *code, const char *verifier, const char *state,
                       uint64_t *uid) {
    uint8_t buf[2000]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_auth a = { OC_AUTH_OIDC, oc_slice_str(source), oc_slice_str(code), oc_slice_str(verifier), oc_slice_str(state) };
    if (oc_encode_auth(&w, OC_PROTOCOL_VERSION, &a) != OC_OK || write_all(&c->conn, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_frame_raw(c, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OC_MSG_AUTH_OK) { oc_auth_ok ok; if (oc_decode_auth_ok(&p, &ok) != OC_OK) return -1; *uid = ok.user_id; return 0; }
    if (hdr.msg_type == OC_MSG_ERROR) { oc_error e; return oc_decode_error(&p, &e) == OC_OK ? e.code : -1; }
    return -1;
}

/* A direct connection end to end (AUTH.md §8.5): the challenge offers it by its
 * label; AUTH_BEGIN builds the provider's authorize URL with the daemon's own
 * PKCE, state and nonce; the code comes back with the state and the client's
 * verifier, and the daemon exchanges it -- proving its verifier to the provider
 * -- checks the ID token, and the join rules admit the person. A wrong state,
 * a wrong verifier, a provider that is down: refused. */
static void test_direct_signin(void) {
    fake_idp f;
    pthread_t ith;
    CHECK(idp_start(&f, &ith) == 0);
    oc_tls_server srv;
    uint8_t pin[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_init(&srv, NULL, NULL) == 0 && oc_tls_server_fingerprint(&srv, pin) == 0);
    db_unlink("itest_direct.db");
    oc_dbwriter *dbw = oc_dbwriter_start(tpath("itest_direct.db"));
    if (dbw) oc_dbwriter_set_pw_mem(dbw, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw != NULL);
    char why[128];
    CHECK(oc_dbwriter_configure_join_rules(dbw, "domain:acme.example", why, sizeof why) == 0);
    oc_oidc_connect k;
    memset(&k, 0, sizeof k);
    snprintf(k.label, sizeof k.label, "Acme SSO");
    snprintf(k.issuer, sizeof k.issuer, "http://127.0.0.1:%d", f.port);
    snprintf(k.client_id, sizeof k.client_id, "oc-client");
    snprintf(k.secret, sizeof k.secret, "s3cret");
    const char *iss[1] = { k.issuer };
    oc_dbwriter_set_direct_issuers(dbw, iss, 1);
    oc_oidcrp *rp = oc_oidcrp_start(&k, 1, dbw);
    CHECK(rp != NULL);
    CHECK(WAIT_UNTIL(oc_oidcrp_ready(rp, 0, NULL, 0)));
    oc_netloop_set_direct(rp, &k, 1);
    struct loop_arg arg;
    pthread_t th;
    int port = start_loop(&arg, &th, &srv, dbw, 0);
    CHECK(port != 0);

    /* Offered, by its label. */
    client c;
    CHECK(client_open(&c, port, pin) == 0 && send_hello(&c, OC_PROTOCOL_VERSION, OC_PROTOCOL_VERSION) == 0);
    oc_header hdr; oc_rbuf p;
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_WELCOME);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_AUTH_CHALLENGE);
    oc_auth_challenge ach;
    int offered = 0;
    if (oc_decode_auth_challenge(&p, &ach) == OC_OK)
        for (uint8_t i = 0; i < ach.n_sources; i++)
            if (ach.sources[i].kind == OC_SOURCE_OIDC && ach.sources[i].id.len == 6 &&
                !memcmp(ach.sources[i].id.ptr, "oidc-1", 6) && ach.sources[i].label.len == 8 &&
                !memcmp(ach.sources[i].label.ptr, "Acme SSO", 8)) offered = 1;   /* contract: the test's own input, echoed */
    CHECK(offered);

    char ver[OC_SIGNIN_VERIFIER_LEN + 1], ch[OC_SIGNIN_CHALLENGE_LEN + 1], url[2600], state[64] = "", nonce[64] = "",
         cc[64] = "", ru[200] = "";
    CHECK(oc_signin_verifier(ver, ch) == 0);
    CHECK(direct_begin(&c, "oidc-1", ch, url, sizeof url) == 0);
    char authz[80];
    snprintf(authz, sizeof authz, "http://127.0.0.1:%d/authorize?", f.port);
    CHECK(strncmp(url, authz, strlen(authz)) == 0);
    const char *q = strchr(url, '?') + 1;
    CHECK(oc_query_get(q, "state", state, sizeof state) == 1 && oc_query_get(q, "nonce", nonce, sizeof nonce) == 1 &&
          oc_query_get(q, "code_challenge", cc, sizeof cc) == 1 && oc_query_get(q, "redirect_uri", ru, sizeof ru) == 1);
    CHECK(strstr(url, "client_id=oc-client") && strstr(url, "code_challenge_method=S256") && strcmp(cc, ch) != 0);
    /* The provider issues a code for that sign-in. */
    snprintf(f.code, sizeof f.code, "code-1"); snprintf(f.nonce, sizeof f.nonce, "%s", nonce);
    snprintf(f.challenge, sizeof f.challenge, "%s", cc);
    snprintf(f.sub, sizeof f.sub, "kim-1"); snprintf(f.email, sizeof f.email, "kim@acme.example");
    uint64_t uid = 0;
    CHECK(direct_auth(&c, "oidc-1", "code-1", ver, state, &uid) == 0 && uid != 0);
    client_close(&c);
    int before = __atomic_load_n(&f.tokens, __ATOMIC_ACQUIRE);
    CHECK(before == 1);

    /* The same sign-in again, with a code the provider would honour: a state is
     * good once, so it never reaches the provider. */
    {
        client d;
        CHECK(client_open(&d, port, pin) == 0 && do_handshake(&d) == 0);
        snprintf(f.code, sizeof f.code, "code-1b");
        CHECK(direct_auth(&d, "oidc-1", "code-1b", ver, state, &uid) == OC_ERR_AUTH_INVALID_TOKEN);
        client_close(&d);
    }

    /* A wrong state, or someone else's verifier: refused, and the code never
     * reaches the provider -- which is armed to honour it, so only the daemon's
     * own checks stand between. A second sign-in pending beside the real one
     * means a missing state check would find a sign-in to use. */
    for (int k2 = 0; k2 < 2; k2++) {
        client d;
        char other[OC_SIGNIN_VERIFIER_LEN + 1], och[OC_SIGNIN_CHALLENGE_LEN + 1], ourl[2600];
        CHECK(client_open(&d, port, pin) == 0 && do_handshake(&d) == 0);
        CHECK(oc_signin_verifier(other, och) == 0);
        CHECK(direct_begin(&d, "oidc-1", och, ourl, sizeof ourl) == 0);
        CHECK(oc_signin_verifier(ver, ch) == 0);
        CHECK(direct_begin(&d, "oidc-1", ch, url, sizeof url) == 0);
        q = strchr(url, '?') + 1;
        oc_query_get(q, "state", state, sizeof state); oc_query_get(q, "nonce", nonce, sizeof nonce);
        oc_query_get(q, "code_challenge", cc, sizeof cc);
        snprintf(f.code, sizeof f.code, "code-2"); snprintf(f.nonce, sizeof f.nonce, "%s", nonce);
        snprintf(f.challenge, sizeof f.challenge, "%s", cc);
        snprintf(f.sub, sizeof f.sub, "kim-1"); snprintf(f.email, sizeof f.email, "kim@acme.example");
        /* the unknown state comes with a verifier good for the other sign-in */
        CHECK(direct_auth(&d, "oidc-1", "code-2", other, k2 ? state : "not-the-state", &uid) ==
              OC_ERR_AUTH_INVALID_TOKEN);
        CHECK(peer_closed(&d) == 1);
        client_close(&d);
    }
    CHECK(__atomic_load_n(&f.tokens, __ATOMIC_ACQUIRE) == before);

    /* A person no rule admits is refused after the exchange. */
    {
        client d;
        CHECK(client_open(&d, port, pin) == 0 && do_handshake(&d) == 0);
        CHECK(oc_signin_verifier(ver, ch) == 0);
        CHECK(direct_begin(&d, "oidc-1", ch, url, sizeof url) == 0);
        q = strchr(url, '?') + 1;
        oc_query_get(q, "state", state, sizeof state); oc_query_get(q, "nonce", nonce, sizeof nonce);
        oc_query_get(q, "code_challenge", cc, sizeof cc);
        snprintf(f.code, sizeof f.code, "code-3"); snprintf(f.nonce, sizeof f.nonce, "%s", nonce);
        snprintf(f.challenge, sizeof f.challenge, "%s", cc);
        snprintf(f.sub, sizeof f.sub, "eve-1"); snprintf(f.email, sizeof f.email, "eve@elsewhere.example");
        CHECK(direct_auth(&d, "oidc-1", "code-3", ver, state, &uid) == OC_ERR_AUTH_NOT_ALLOWED);
        client_close(&d);
    }

    stop_loop(&arg, th);
    oc_oidcrp_stop(rp);
    /* A provider that is down: the source is unavailable at AUTH_BEGIN. */
    __atomic_store_n(&f.up, 0, __ATOMIC_RELEASE);
    rp = oc_oidcrp_start(&k, 1, dbw);
    oc_netloop_set_direct(rp, &k, 1);
    port = start_loop(&arg, &th, &srv, dbw, 0);
    CHECK(port != 0);
    {
        client d;
        CHECK(client_open(&d, port, pin) == 0 && do_handshake(&d) == 0);
        CHECK(oc_signin_verifier(ver, ch) == 0);
        CHECK(direct_begin(&d, "oidc-1", ch, url, sizeof url) == OC_ERR_AUTH_SOURCE_UNAVAILABLE);
        client_close(&d);
    }
    stop_loop(&arg, th);
    oc_oidcrp_stop(rp);
    oc_netloop_set_direct(NULL, NULL, 0);
    oc_dbwriter_stop(dbw);
    oc_tls_server_free(&srv);
    idp_stop(&f, ith);
    db_unlink("itest_direct.db");
}

/* The pages end to end, on a daemon of their own: a password is taken only by
 * a page, which ends with an ID token the client presents on AUTH. */
static void test_web_signin(void) {
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin) == 0);
    db_unlink("itest_web.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_web.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw2 != NULL);
    if (!dbw2) { oc_tls_server_free(&srv2); return; }
    CHECK(oc_dbwriter_local_browser(dbw2));
    uint8_t setup[OC_INVITE_TOKEN_LEN];
    CHECK(oc_dbwriter_setup_invite(dbw2, setup) == 1);
    /* The members, made before the loop runs: the helper takes the writer's
     * next result, which is the loop's once it does. */
    uint64_t mia = oc_dbwriter_register_local(dbw2, "mia", "pw-mia", OC_ROLE_MEMBER, 2048);
    CHECK(mia != 0);
    CHECK(oc_dbwriter_register_local(dbw2, "pat", "pw-old", OC_ROLE_MEMBER, 2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw2, "zed", "pw-zed", OC_ROLE_MEMBER, 2048) != 0);
    uint64_t sam = oc_dbwriter_register_local(dbw2, "sam", "pw-sam", OC_ROLE_MEMBER, 2048);
    CHECK(oc_dbwriter_register_local(dbw2, "kim", "pw-kim", OC_ROLE_MEMBER, 2048) != 0);
    uint64_t pia = oc_dbwriter_register_local(dbw2, "pia", "pw-pia", OC_ROLE_MEMBER, 2048);
    CHECK(pia != 0);
    CHECK(sam != 0);
    uint8_t fkey[OC_FACTOR_KEY_LEN];
    memset(fkey, 0x5a, sizeof fkey);
    oc_dbwriter_set_factor_key(dbw2, fkey);
    char setup_hex[2 * OC_INVITE_TOKEN_LEN + 1];
    for (size_t i = 0; i < sizeof setup; i++) snprintf(setup_hex + 2 * i, 3, "%02x", setup[i]);
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);

    char resp[16384], tok[2048], body[1024], ver[OC_SIGNIN_VERIFIER_LEN + 1], ch[OC_SIGNIN_CHALLENGE_LEN + 1];
    CHECK(oc_signin_verifier(ver, ch) == 0);
    char path[512];

    /* The form, with the headers every page carries: nothing framed, cached or
     * run, and forms posted only to itself and the client's callback. */
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s", ch);
    CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "signin") && !oc_test_page_any_error(resp));
    /* contract: the security headers, by their RFC names and values */
    CHECK(strstr(resp, "Content-Security-Policy: default-src 'none'") != NULL);
    CHECK(strstr(resp, "form-action 'self' http://127.0.0.1:5\r\n") != NULL);   /* contract: CSP */
    CHECK(strstr(resp, "X-Frame-Options: DENY") && strstr(resp, "Cache-Control: no-store") &&
          strstr(resp, "Referrer-Policy: same-origin\r\n"));   /* contract: HTTP */
    /* Not no-referrer: under it a browser posts the form with "Origin: null",
     * which the origin check below refuses. */
    CHECK(strstr(resp, "<meta name=\"referrer\" content=\"same-origin\">") != NULL);   /* contract: HTML */
    CHECK(strstr(resp, "autocomplete=\"current-password\"") != NULL);
    CHECK(strstr(resp, "action=\"signin\"") != NULL);                    /* relative: direct or tunnel */
    /* Not a sign-in's link: the redirect is not loopback, or there is no challenge. */
    CHECK(web_call(port, pin, "GET", "/signin?redirect_uri=https%3A%2F%2Fevil.example%2Fcb&nonce=x", NULL, NULL,
                   NULL, resp, sizeof resp) == 400);
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=short");
    CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400);
    /* What the page puts back is escaped. */
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s"
             "&username=%%22%%3E%%3Cscript%%3E", ch);
    CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "<script>") == NULL && strstr(resp, "&quot;&gt;&lt;script&gt;") != NULL);

    /* A sign-in link carrying an invitation opens sign-up; the first owner signs
     * up with the setup token and goes on signed in. */
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s",
             ch, setup_hex);
    CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "signup"));
    CHECK(strstr(resp, "name=\"confirm\"") != NULL && strstr(resp, setup_hex) != NULL);
    /* The link carries the invitation, so the form keeps it out of sight; the
     * rule for a password is said beside it, and the toggle's script is the
     * page's own. */
    CHECK(strstr(resp, "type=\"hidden\" name=\"invite\"") != NULL && strstr(resp, "id=\"invite\"") == NULL);   /* contract: the page's markup */
    CHECK(strstr(resp, pw_rule_html()) != NULL && strstr(resp, "src=\"showpw.js\"") != NULL);
    CHECK(strstr(resp, "\xE2\x80\x94") == NULL);
    CHECK(web_call(port, pin, "GET", "/showpw.js", NULL, NULL, NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "showpw") != NULL);
    /* A password that is short, common, or built on the name is refused, saying why. */
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&username=wes&password=pw-wes&confirm=pw-wes", ch, setup_hex);
    CHECK(web_call(port, pin, "POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "signup") && oc_test_page_error(resp, "pw-short"));
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&username=wes&password=1qaz2wsx3edc4rfv&confirm=1qaz2wsx3edc4rfv", ch, setup_hex);
    CHECK(web_call(port, pin, "POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_error(resp, "pw-common"));
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&username=wes&password=copper-lantern-meadow&confirm=pw-other", ch, setup_hex);
    CHECK(web_call(port, pin, "POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_error(resp, "pw-mismatch"));
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&username=wes&password=copper-lantern-meadow&confirm=copper-lantern-meadow", ch, setup_hex);
    CHECK(web_call(port, pin, "POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 303);
    CHECK(token_of(resp, tok, sizeof tok));
    uint64_t wes = 0;
    CHECK(token_auth(port, pin, tok, ver, &wes) == 0 && wes != 0);
    /* Once only: the token, and the invitation. */
    uint64_t again = 0;
    CHECK(token_auth(port, pin, tok, ver, &again) == OC_ERR_AUTH_INVALID_TOKEN);
    CHECK(web_call(port, pin, "POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_error(resp, "signup-refused"));

    /* A sign-in: the token names the account by id, and is good only with the
     * verifier whose hash it was bound to. */
    CHECK(web_signin(port, pin, "mia", "wrong", ch, tok, sizeof tok, resp, sizeof resp) == 200);
    CHECK(!tok[0] && oc_test_page_is(resp, "signin") && oc_test_page_error(resp, "bad-credentials"));
    CHECK(web_signin(port, pin, "mia", "pw-mia", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
    uint64_t got = 0;
    CHECK(token_auth(port, pin, tok, "not-the-verifier-of-this-challenge-at-all", &got) ==
          OC_ERR_AUTH_INVALID_TOKEN);
    CHECK(token_auth(port, pin, tok, ver, &got) == 0 && got == mia);    /* not spent by the refusal */

    /* A token this daemon did not sign, and one past its time, are refused. */
    {
        char *k = NULL, *iss = NULL;
        CHECK(oc_local_issuer_generate(&k, &iss) == 0);
        char real_iss[128] = "";
        const char *li = oc_dbwriter_local_issuer_name(dbw2);
        if (li) snprintf(real_iss, sizeof real_iss, "%s", li);
        CHECK(real_iss[0] != '\0');
        oc_local_issuer *other = oc_local_issuer_open(k, real_iss);
        CHECK(other != NULL);
        char *forged = other ? oc_local_issuer_mint(other, mia, ch, (uint64_t)time(NULL)) : NULL;
        CHECK(forged && token_auth(port, pin, forged, ver, &got) == OC_ERR_AUTH_INVALID_TOKEN);
        free(forged);
        oc_local_issuer_close(other);
        free(k); free(iss);
    }

    /* Only a post from the page itself: no Origin, another site's, or not a form. */
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&username=mia&password=pw-mia", ch);
    CHECK(web_call(port, pin, "POST", "/signin", NULL, FORM, body, resp, sizeof resp) == 403);
    CHECK(web_call(port, pin, "POST", "/signin", "https://evil.example", FORM, body, resp, sizeof resp) == 403);
    CHECK(web_call(port, pin, "POST", "/signin", "http://web.test", FORM, body, resp, sizeof resp) == 403);
    CHECK(web_call(port, pin, "POST", "/signin", GOOD_ORIGIN, "application/json", body, resp, sizeof resp) == 403);
    /* ...and only to a loopback callback. */
    snprintf(body, sizeof body, "redirect_uri=https%%3A%%2F%%2Fevil.example%%2Fcb&nonce=%s&username=mia&password=pw-mia", ch);
    CHECK(web_call(port, pin, "POST", "/signin", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 400);

    /* A password change on its page: the old one stops working, the new one works,
     * and a device signed in with the old one is signed out -- the page is no
     * session, so none is kept. */
    client held;
    CHECK(web_signin(port, pin, "pat", "pw-old", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
    CHECK(client_open(&held, port, pin) == 0 && do_handshake(&held) == 0);
    {
        uint8_t ab[4096]; oc_wbuf aw; oc_wbuf_init(&aw, ab, sizeof ab);
        oc_auth au = { OC_AUTH_OIDC, oc_slice_str("local"), oc_slice_str(tok), oc_slice_str(ver), { NULL, 0 } };
        oc_header hdr; oc_rbuf p;
        CHECK(oc_encode_auth(&aw, OC_PROTOCOL_VERSION, &au) == OC_OK && write_all(&held.conn, ab, aw.len) == 0);
        CHECK(read_frame_raw(&held, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_AUTH_OK);
    }
    CHECK(peer_open(&held));
    CHECK(web_call(port, pin, "GET", "/account/password", NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "password") && strstr(resp, "autocomplete=\"new-password\"") != NULL);
    CHECK(web_call(port, pin, "POST", "/account/password", GOOD_ORIGIN, FORM,
                   "username=pat&current=pw-bad&password=granite-harbor-violet&confirm=granite-harbor-violet", resp, sizeof resp) == 200);
    CHECK(oc_test_page_error(resp, "bad-current-password") && !oc_test_page_result(resp, "password-changed"));
    CHECK(web_call(port, pin, "POST", "/account/password", GOOD_ORIGIN, FORM,
                   "username=pat&current=pw-old&password=granite-harbor-violet&confirm=granite-harbor-violet", resp, sizeof resp) == 200);
    CHECK(oc_test_page_result(resp, "password-changed") && !oc_test_page_any_error(resp));
    CHECK(peer_closed(&held) == 1);
    client_close(&held);
    CHECK(web_signin(port, pin, "pat", "pw-old", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
    CHECK(web_signin(port, pin, "pat", "granite-harbor-violet", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);

    /* A removed member is refused, whatever they type. */
    {
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        char sql[96];
        snprintf(sql, sizeof sql, "UPDATE users SET disabled=1 WHERE id=%llu;", (unsigned long long)mia);
        CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
    }
    CHECK(web_signin(port, pin, "mia", "pw-mia", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);

    /* A password in a frame is refused, whatever the build: AUTH with the
     * local method ends the connection with AUTH_SOURCE_UNAVAILABLE, and the
     * retired opcodes (REDEEM_INVITE 0x0047, CHANGE_PASSWORD 0x0049) are
     * unknown before and after AUTH. */
    {
        client a;
        CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0);
        uint8_t cbuf[256]; oc_wbuf cw; oc_wbuf_init(&cw, cbuf, sizeof cbuf);
        CHECK(oc_encode_local_credential(&cw, oc_slice_str("pat"), oc_slice_str("granite-harbor-violet")) == OC_OK);
        uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_auth au = { OC_AUTH_LOCAL, oc_slice_str("local"), { cbuf, cw.len }, { NULL, 0 }, { NULL, 0 } };
        CHECK(oc_encode_auth(&w, OC_PROTOCOL_VERSION, &au) == OC_OK && write_all(&a.conn, buf, w.len) == 0);
        oc_header hdr; oc_rbuf p; oc_error er;
        CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ERROR &&
              oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_AUTH_SOURCE_UNAVAILABLE);
        CHECK(peer_closed(&a) == 1);
        client_close(&a);
        client b;
        CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0);
        /* The frame by hand (PROTOCOL.md §2): length, version, the retired type, no payload. */
        uint8_t raw[8] = { 0, 0, 0, 4, (uint8_t)(OC_PROTOCOL_VERSION >> 8), (uint8_t)OC_PROTOCOL_VERSION, 0x00, 0x47 };
        CHECK(write_all(&b.conn, raw, sizeof raw) == 0);
        CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ERROR);
        client_close(&b);
    }

    /* A second step (AUTH.md §8.6). Sam has TOTP: the right password is answered
     * with the step page, not a token; a wrong code shows it again; the right
     * one ends the sign-in -- and never twice. Each code is computed as an
     * authenticator would from the secret, sealed under the factor key. */
    {
        uint8_t secret[OC_TOTP_SECRET_LEN], sealed[OC_TOTP_SEALED_LEN];
        memset(secret, 0x33, sizeof secret);
        CHECK(oc_factor_seal(fkey, sam, secret, sealed) == 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO local_totp(user_id, secret, confirmed_at_ms) VALUES(?, ?, 1);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)sam);
        sqlite3_bind_blob(st, 2, sealed, sizeof sealed, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
        /* A recovery code: its salt and the SHA-256 of salt and code. */
        uint8_t row[16 + 32], buf[16 + 10];
        memset(row, 0x44, 16);
        memcpy(buf, row, 16); memcpy(buf + 16, "ABCDE12345", 10);
        mbedtls_sha256(buf, sizeof buf, row + 16, 0);
        for (int k = 0; k < 2; k++) {
            if (k) { memcpy(buf + 16, "FGHIJ67890", 10); mbedtls_sha256(buf, sizeof buf, row + 16, 0); }
            sqlite3_prepare_v2(db, "INSERT INTO local_recovery(user_id, code_hash) VALUES(?, ?);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)sam);
            sqlite3_bind_blob(st, 2, row, sizeof row, SQLITE_STATIC);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
        }
        sqlite3_close(db);

        uint64_t step = (uint64_t)time(NULL) / OC_TOTP_STEP_S;
        char code[8], ticket[64], ticket2[64];
        CHECK(web_signin(port, pin, "sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        CHECK(oc_test_page_is(resp, "step") && ticket_of(resp, ticket, sizeof ticket));
        CHECK(strstr(resp, "action=\"signin/verify\"") != NULL);
        CHECK(web_verify(port, pin, ticket, "000000", tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        CHECK(oc_test_page_is(resp, "step") && oc_test_page_error(resp, "code-wrong") && strstr(resp, ticket) != NULL);
        CHECK(strstr(resp, "action=\"verify\"") != NULL);
        snprintf(code, sizeof code, "%06u", oc_totp_code(secret, sizeof secret, step));
        CHECK(web_verify(port, pin, ticket, code, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        uint64_t got = 0;
        CHECK(token_auth(port, pin, tok, ver, &got) == 0 && got == sam);
        /* Spent: the ticket, and the code. */
        CHECK(web_verify(port, pin, ticket, code, tok, sizeof tok, resp, sizeof resp) == 400 && !tok[0]);
        CHECK(web_signin(port, pin, "sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_verify(port, pin, ticket, code, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        /* A recovery code, as typed, works once. */
        CHECK(web_verify(port, pin, ticket, "abcde-12345", tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        CHECK(web_signin(port, pin, "sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_verify(port, pin, ticket, "ABCDE12345", tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);

        /* Without the factor key no step is passed, whatever the code. */
        oc_dbwriter_set_factor_key(dbw2, NULL);
        CHECK(web_signin(port, pin, "sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              ticket_of(resp, ticket, sizeof ticket));
        snprintf(code, sizeof code, "%06u", oc_totp_code(secret, sizeof secret, step + 1));
        CHECK(web_verify(port, pin, ticket, code, tok, sizeof tok, resp, sizeof resp) == 500 && !tok[0]);
        oc_dbwriter_set_factor_key(dbw2, fkey);

        /* A sign-in waiting at its step when the password changes is no longer good. */
        char stale[64];
        CHECK(web_signin(port, pin, "sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              ticket_of(resp, stale, sizeof stale));

        /* The password page asks for the step too, and changes nothing until it
         * is passed: the next step's code finishes it. */
        CHECK(web_call(port, pin, "POST", "/account/password", GOOD_ORIGIN, FORM,
                       "username=sam&current=pw-sam&password=thunder-cobalt-orchard&confirm=thunder-cobalt-orchard", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "step") && ticket_of(resp, ticket2, sizeof ticket2));
        CHECK(strstr(resp, "action=\"../signin/verify\"") != NULL);
        CHECK(web_signin(port, pin, "sam", "thunder-cobalt-orchard", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              !ticket_of(resp, ticket, sizeof ticket));                   /* not changed yet */
        snprintf(code, sizeof code, "%06u", oc_totp_code(secret, sizeof secret, step + 1));
        CHECK(web_verify(port, pin, ticket2, code, NULL, 0, resp, sizeof resp) == 200);
        CHECK(oc_test_page_result(resp, "password-changed"));
        CHECK(web_verify(port, pin, stale, "FGHIJ67890", tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        CHECK(web_signin(port, pin, "sam", "thunder-cobalt-orchard", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              ticket_of(resp, ticket, sizeof ticket));

        /* Five wrong codes and the ticket is gone (the step that changed the
         * password cleared the account's count of wrong ones). */
        for (int i = 0; i < 4; i++)
            CHECK(web_verify(port, pin, ticket, "111111", tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(web_verify(port, pin, ticket, "111111", tok, sizeof tok, resp, sizeof resp) == 400);
        CHECK(web_verify(port, pin, ticket, "111111", tok, sizeof tok, resp, sizeof resp) == 400);
    }

    /* Setting the step up, and turning it off (AUTH.md §8.6): the password, then a
     * key and its QR code; the first code turns it on and hands out recovery
     * codes, once; from then on a sign-in asks for a code; a code turns it off. */
    {
        char ticket[64], key[64], code[8], codes[256], one[16];
        CHECK(web_call(port, pin, "GET", "/account/security", NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-signin") && strstr(resp, "name=\"password\"") != NULL);
        CHECK(strstr(resp, "Content-Security-Policy: ") && strstr(resp, "script-src") == NULL);   /* contract: CSP */
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM,
                       "username=kim&password=wrong", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-signin") && oc_test_page_error(resp, "bad-credentials") &&
              !ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM,
                       "username=kim&password=pw-kim", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-setup") && ticket_of(resp, ticket, sizeof ticket) &&
              between(resp, "<code>", "</code>", key, sizeof key));
        CHECK(strstr(resp, "<svg class=\"qr\"") != NULL && strstr(resp, "<path fill=\"black\" d=\"M") != NULL);   /* contract: the QR code's markup */
        uint8_t secret[OC_TOTP_SECRET_LEN];
        CHECK(base32_bytes(key, secret, sizeof secret) == sizeof secret);
        /* Not on until its first code: a sign-in is not asked for one yet. */
        CHECK(web_signin(port, pin, "kim", "pw-kim", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        char body[256];
        snprintf(body, sizeof body, "ticket=%s&action=confirm&code=000000", ticket);
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-confirm") && oc_test_page_error(resp, "code-wrong") &&
              strstr(resp, "value=\"confirm\"") != NULL);
        uint64_t step = (uint64_t)time(NULL) / OC_TOTP_STEP_S;
        snprintf(code, sizeof code, "%06u", oc_totp_code(secret, sizeof secret, step));
        snprintf(body, sizeof body, "ticket=%s&action=confirm&code=%s", ticket, code);
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_result(resp, "step-on"));
        CHECK(between(resp, "<pre id=\"codes\">", "</pre>", codes, sizeof codes));
        int lines = 0;
        for (const char *q = codes; *q; q++) lines += *q == '\n';
        CHECK(lines == 10 && strlen(codes) == 10 * 12);
        {   /* Saved as a file the page holds -- the same codes -- or copied by
             * the one script it runs, named by its hash. */
            char href[1024], want[512], sri[80];
            size_t o = 0;
            for (const char *q = codes; *q && o + 4 < sizeof want; q++)
                o += (size_t)snprintf(want + o, sizeof want - o, *q == '\n' ? "%%0A" : "%c", *q);
            CHECK(between(resp, "<a href=\"data:text/plain;charset=utf-8,", "\" download=\"openchime-recovery-codes.txt\">",
                          href, sizeof href));
            /* The file names whose codes they are, and ends with the codes. */
            CHECK(strstr(href, "kim") != NULL);
            CHECK(strlen(href) > strlen(want) && strcmp(href + strlen(href) - strlen(want), want) == 0);
            CHECK(strstr(resp, "id=\"copy\" hidden") != NULL);   /* shown by its script, where it can copy */   /* contract: the page's markup */
            CHECK(strstr(resp, "script-src 'self'") != NULL);   /* contract: CSP */
            CHECK(between(resp, "<script src=\"../codes.js\" integrity=\"", "\"", sri, sizeof sri));
            CHECK(web_call(port, pin, "GET", "/codes.js", NULL, NULL, NULL, resp, sizeof resp) == 200);
            const char *js = strstr(resp, "\r\n\r\n");
            CHECK(js != NULL && strstr(js, "navigator.clipboard") != NULL);
            if (js) {
                uint8_t h[32]; char got[80]; size_t ol = 0;
                js += 4;
                mbedtls_sha256((const unsigned char *)js, strlen(js), h, 0);
                memcpy(got, "sha256-", 7);
                mbedtls_base64_encode((unsigned char *)got + 7, sizeof got - 7, &ol, h, sizeof h);
                got[7 + ol] = '\0';
                CHECK(strcmp(got, sri) == 0);
            }
        }
        snprintf(one, sizeof one, "%.11s", codes);
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 400);
        /* Now a sign-in asks, and a recovery code it handed out works. */
        CHECK(web_signin(port, pin, "kim", "pw-kim", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_verify(port, pin, ticket, one, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        /* On: the page offers to turn it off, with a code -- the next step's. */
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM,
                       "username=kim&password=pw-kim", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-on") && strstr(resp, "value=\"remove\"") != NULL &&
              ticket_of(resp, ticket, sizeof ticket));
        snprintf(code, sizeof code, "%06u", oc_totp_code(secret, sizeof secret, step + 1));
        snprintf(body, sizeof body, "ticket=%s&action=remove&code=%s", ticket, code);
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_result(resp, "step-off"));
        {   /* nothing of it is left: no secret, no recovery codes */
            sqlite3 *db = NULL;
            CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 5000);
            sqlite3_stmt *st = NULL;
            sqlite3_prepare_v2(db, "SELECT (SELECT COUNT(*) FROM local_totp t JOIN users u ON u.id=t.user_id "
                                   "         WHERE u.subject='local:kim'),"
                                   "       (SELECT COUNT(*) FROM local_recovery r JOIN users u ON u.id=r.user_id "
                                   "         WHERE u.subject='local:kim');", -1, &st, NULL);
            CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0 && sqlite3_column_int(st, 1) == 0);
            sqlite3_finalize(st);
            sqlite3_close(db);
        }
        CHECK(web_signin(port, pin, "kim", "pw-kim", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);

        /* Required: an account with no step signs in only once it has one. Off:
         * no step is asked, and the page is closed. */
        oc_dbwriter_set_local_mfa(dbw2, OC_MFA_REQUIRED);
        CHECK(web_signin(port, pin, "kim", "pw-kim", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        CHECK(oc_test_page_error(resp, "step-required"));
        oc_dbwriter_set_local_mfa(dbw2, OC_MFA_OFF);
        CHECK(web_call(port, pin, "GET", "/account/security", NULL, NULL, NULL, resp, sizeof resp) == 404);
        CHECK(web_signin(port, pin, "sam", "thunder-cobalt-orchard", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        oc_dbwriter_set_local_mfa(dbw2, OC_MFA_OPTIONAL);
    }

    /* Passkeys (AUTH.md §8.6), on the workspace's trusted name only: added on the
     * security page once a code allows it, then answering a sign-in's step --
     * once per signature, and never off that name. */
    {
        oc_netloop_set_passkey_names("web.test");
        char ticket[64], challenge[64], body[16000], b64[2000], b64b[4000];
        {   /* Pia: TOTP on, with one recovery code */
            uint8_t secret[OC_TOTP_SECRET_LEN], sealed[OC_TOTP_SEALED_LEN], row[48], buf[26];
            memset(secret, 0x44, sizeof secret);
            CHECK(oc_factor_seal(fkey, pia, secret, sealed) == 0);
            memset(row, 0x45, 16);
            memcpy(buf, row, 16); memcpy(buf + 16, "KLMNP23456", 10);
            mbedtls_sha256(buf, sizeof buf, row + 16, 0);
            sqlite3 *db = NULL;
            CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 5000);
            sqlite3_stmt *st = NULL;
            sqlite3_prepare_v2(db, "INSERT INTO local_totp(user_id, secret, confirmed_at_ms) VALUES(?, ?, 1);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)pia);
            sqlite3_bind_blob(st, 2, sealed, sizeof sealed, SQLITE_STATIC);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
            sqlite3_prepare_v2(db, "INSERT INTO local_recovery(user_id, code_hash) VALUES(?, ?);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)pia);
            sqlite3_bind_blob(st, 2, row, sizeof row, SQLITE_STATIC);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
            sqlite3_close(db);
        }
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM,
                       "username=pia&password=pw-pia", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-on") && strstr(resp, "value=\"passkey\"") != NULL &&
              ticket_of(resp, ticket, sizeof ticket));
        /* A wrong code allows nothing; nor does a ticket no code allowed. */
        snprintf(body, sizeof body, "ticket=%s&action=passkey&code=000000", ticket);
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(!oc_test_page_is(resp, "security-passkey") && strstr(resp, "data-mode=\"create\"") == NULL &&
              oc_test_page_error(resp, "code-wrong"));
        snprintf(body, sizeof body, "ticket=%s&action=passkey_add&pk_cd=e30&pk_att=oA", ticket);
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 400);
        snprintf(body, sizeof body, "ticket=%s&action=passkey&code=KLMNP23456", ticket);
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && between(resp, "data-challenge=\"", "\"", challenge, sizeof challenge));
        CHECK(oc_test_page_is(resp, "security-passkey") && strstr(resp, "data-rp=\"web.test\"") &&
              strstr(resp, "data-mode=\"create\""));
        CHECK(strstr(resp, "script-src 'self'") != NULL);   /* contract: CSP */
        char sri[80];
        CHECK(between(resp, "integrity=\"", "\"", sri, sizeof sri));
        static char pkpage[32768];
        snprintf(pkpage, sizeof pkpage, "%s", resp);
        wa_key k;
        CHECK(wa_key_new(&k, 0x5a) == 0);
        uint8_t auth[512], att[800], sig[128];
        char cd[512];
        size_t al = wa_auth(&k, "web.test", 0x41, 1, auth);
        size_t atl = wa_attestation(auth, al, att);
        size_t cdl = wa_client(cd, sizeof cd, "webauthn.create", challenge, "https://web.test");
        oc_base64url_encode((const uint8_t *)cd, cdl, b64);
        oc_base64url_encode(att, atl, b64b);
        snprintf(body, sizeof body, "ticket=%s&action=passkey_add&pk_cd=%s&pk_att=%s", ticket, b64, b64b);
        CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_result(resp, "passkey-added"));

        /* The script the page named -- at the path it names, from where the page
         * is -- and the hash it named it by. */
        char src[128], url[192];
        CHECK(between(pkpage, "<script src=\"", "\"", src, sizeof src));
        CHECK(page_ref("/account/security", src, url, sizeof url) == 0);
        CHECK(web_call(port, pin, "GET", url, NULL, NULL, NULL, resp, sizeof resp) == 200);
        {
            const char *js = strstr(resp, "\r\n\r\n");
            uint8_t h[32]; char want[80]; size_t ol = 0;
            CHECK(js != NULL);
            if (js) {
                js += 4;
                mbedtls_sha256((const unsigned char *)js, strlen(js), h, 0);
                memcpy(want, "sha256-", 7);
                mbedtls_base64_encode((unsigned char *)want + 7, sizeof want - 7, &ol, h, sizeof h);
                CHECK(strcmp(want, sri) == 0);
            }
        }

        /* Sign in: the step offers the passkey -- its script found from /signin
         * and, after a wrong code, from /signin/verify -- and it answers. */
        CHECK(web_signin(port, pin, "pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(between(resp, "<script src=\"", "\"", src, sizeof src) && page_ref("/signin", src, url, sizeof url) == 0);
        CHECK(ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_verify(port, pin, ticket, "000000", tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(between(resp, "<script src=\"", "\"", src, sizeof src) && page_ref("/signin/verify", src, url, sizeof url) == 0);
        CHECK(web_call(port, pin, "GET", url, NULL, NULL, NULL, pkpage, sizeof pkpage) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && strstr(resp, "id=\"passkey\"") != NULL &&
              between(resp, "data-challenge=\"", "\"", challenge, sizeof challenge));
        k.count = 1;
        al = wa_auth(&k, "web.test", 0x05, 0, auth);
        cdl = wa_client(cd, sizeof cd, "webauthn.get", challenge, "https://web.test");
        size_t sl = wa_sign(&k, auth, al, cd, cdl, sig, sizeof sig);
        char cid[64], ecd[800], ead[200], esig[200];
        oc_base64url_encode(k.id, sizeof k.id, cid);
        oc_base64url_encode((const uint8_t *)cd, cdl, ecd);
        oc_base64url_encode(auth, al, ead);
        oc_base64url_encode(sig, sl, esig);
        snprintf(body, sizeof body, "ticket=%s&code=&pk_cred=%s&pk_cd=%s&pk_ad=%s&pk_sig=%s", ticket, cid, ecd, ead, esig);
        CHECK(web_call(port, pin, "POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 303);
        CHECK(token_of(resp, tok, sizeof tok) && tok[0]);
        /* The same answer again, against a new ceremony: refused (its challenge,
         * and its counter, are spent). */
        CHECK(web_signin(port, pin, "pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket));
        snprintf(body, sizeof body, "ticket=%s&code=&pk_cred=%s&pk_cd=%s&pk_ad=%s&pk_sig=%s", ticket, cid, ecd, ead, esig);
        CHECK(web_call(port, pin, "POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "step") && oc_test_page_error(resp, "code-wrong"));

        /* A passkey stored for another name does not answer here, even within a
         * ceremony this name's passkey opened. */
        {
            wa_key o;
            CHECK(wa_key_new(&o, 0x6c) == 0);
            uint8_t ocose[200];
            size_t ocl = wa_cose(&o, ocose);
            sqlite3 *db = NULL;
            CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 5000);
            sqlite3_stmt *st = NULL;
            sqlite3_prepare_v2(db, "INSERT INTO webauthn_credentials(user_id, cred_id, cose_key, rp_id, created_at_ms) "
                                   "VALUES(?, ?, ?, 'other.test', 1);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)pia);
            sqlite3_bind_blob(st, 2, o.id, sizeof o.id, SQLITE_STATIC);
            sqlite3_bind_blob(st, 3, ocose, (int)ocl, SQLITE_STATIC);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
            CHECK(web_signin(port, pin, "pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
            CHECK(ticket_of(resp, ticket, sizeof ticket) && between(resp, "data-challenge=\"", "\"", challenge, sizeof challenge));
            CHECK(strstr(resp, "data-creds=\"") != NULL);
            o.count = 3;
            al = wa_auth(&o, "web.test", 0x05, 0, auth);
            cdl = wa_client(cd, sizeof cd, "webauthn.get", challenge, "https://web.test");
            sl = wa_sign(&o, auth, al, cd, cdl, sig, sizeof sig);
            char ocid[64];
            oc_base64url_encode(o.id, sizeof o.id, ocid);
            oc_base64url_encode((const uint8_t *)cd, cdl, ecd);
            oc_base64url_encode(auth, al, ead);
            oc_base64url_encode(sig, sl, esig);
            snprintf(body, sizeof body, "ticket=%s&code=&pk_cred=%s&pk_cd=%s&pk_ad=%s&pk_sig=%s", ticket, ocid, ecd, ead, esig);
            CHECK(web_call(port, pin, "POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
            CHECK(sqlite3_exec(db, "DELETE FROM webauthn_credentials WHERE rp_id='other.test';", NULL, NULL, NULL) == SQLITE_OK);
            wa_key_free(&o);
            CHECK(sqlite3_exec(db, "UPDATE webauthn_credentials SET rp_id='other.test';", NULL, NULL, NULL) == SQLITE_OK);
            CHECK(web_signin(port, pin, "pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
            CHECK(ticket_of(resp, ticket, sizeof ticket) && strstr(resp, "id=\"passkey\"") == NULL);
            k.count = 9;
            al = wa_auth(&k, "web.test", 0x05, 0, auth);
            cdl = wa_client(cd, sizeof cd, "webauthn.get", challenge, "https://web.test");
            sl = wa_sign(&k, auth, al, cd, cdl, sig, sizeof sig);
            oc_base64url_encode((const uint8_t *)cd, cdl, ecd);
            oc_base64url_encode(auth, al, ead);
            oc_base64url_encode(sig, sl, esig);
            snprintf(body, sizeof body, "ticket=%s&code=&pk_cred=%s&pk_cd=%s&pk_ad=%s&pk_sig=%s", ticket, cid, ecd, ead, esig);
            CHECK(web_call(port, pin, "POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
            CHECK(sqlite3_exec(db, "UPDATE webauthn_credentials SET rp_id='web.test';", NULL, NULL, NULL) == SQLITE_OK);
            sqlite3_close(db);
        }
        /* Changed while serving, the names are read whole: with an adopted name
         * listed first, the one asked at still offers its passkey. */
        oc_netloop_set_passkey_names("acme.example.net,web.test");
        CHECK(web_signin(port, pin, "pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && strstr(resp, "id=\"passkey\"") != NULL);
        /* Another trusted name than the one asked at: none is offered. */
        oc_netloop_set_passkey_names("other.test");
        CHECK(web_signin(port, pin, "pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && strstr(resp, "id=\"passkey\"") == NULL);
        /* Off the trusted name -- the tunnel's, a self-signed daemon's -- none is offered. */
        oc_netloop_set_passkey_names("");
        CHECK(web_signin(port, pin, "pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && oc_test_page_is(resp, "step") &&
              strstr(resp, "id=\"passkey\"") == NULL);
        CHECK(strstr(resp, "Content-Security-Policy: ") && strstr(resp, "script-src") == NULL);   /* contract: CSP */
        /* Turning the step off takes the passkeys with it. */
        {
            uint8_t psecret[OC_TOTP_SECRET_LEN];
            memset(psecret, 0x44, sizeof psecret);
            char pcode[8];
            snprintf(pcode, sizeof pcode, "%06u", oc_totp_code(psecret, sizeof psecret, (uint64_t)time(NULL) / OC_TOTP_STEP_S));
            CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM,
                           "username=pia&password=pw-pia", resp, sizeof resp) == 200 && ticket_of(resp, ticket, sizeof ticket));
            snprintf(body, sizeof body, "ticket=%s&action=remove&code=%s", ticket, pcode);
            CHECK(web_call(port, pin, "POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
            CHECK(oc_test_page_result(resp, "step-off"));
            sqlite3 *db = NULL;
            CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 5000);
            sqlite3_stmt *st = NULL;
            sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM webauthn_credentials;", -1, &st, NULL);
            CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0);
            sqlite3_finalize(st);
            sqlite3_close(db);
        }
        wa_key_free(&k);
    }

    /* The reset page (AUTH.md §2): the link's form; the new password, set once. */
    {
        uint8_t raw[32], hash[32];
        char hex[65], body[256], path[128];
        for (int i = 0; i < 32; i++) raw[i] = (uint8_t)(0x90 + i);
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", raw[i]);
        mbedtls_sha256(raw, sizeof raw, hash, 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO credential_resets(token_hash, user_id, created_by, created_at_ms, "
                               "expires_at_ms) SELECT ?, id, id, 1, 9000000000000 FROM users WHERE subject='local:pat';",
                           -1, &st, NULL);
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1);
        sqlite3_finalize(st);
        sqlite3_close(db);
        snprintf(path, sizeof path, "/account/reset?t=%s", hex);
        CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset") && strstr(resp, hex) != NULL);
        CHECK(web_call(port, pin, "GET", "/account/reset?t=short", NULL, NULL, NULL, resp, sizeof resp) == 400);
        snprintf(body, sizeof body, "t=%s&password=ember-glacier-saffron&confirm=pw-other", hex);
        CHECK(web_call(port, pin, "POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset") && oc_test_page_error(resp, "pw-mismatch"));
        snprintf(body, sizeof body, "t=%s&password=ember-glacier-saffron&confirm=ember-glacier-saffron", hex);
        CHECK(web_call(port, pin, "POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset-done") && oc_test_page_result(resp, "password-set"));
        CHECK(web_signin(port, pin, "pat", "ember-glacier-saffron", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        CHECK(web_call(port, pin, "POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        /* Spent: said of the reset, which was a link here and is a code typed on
         * the sign-in card elsewhere -- so its sentence (the one place it is
         * checked, by its constant) must be true of both. */
        CHECK(oc_test_page_is(resp, "reset") && oc_test_page_error(resp, "reset-spent"));
        CHECK(strstr(oc_page_err_text(OC_PERR_RESET_SPENT), "link") == NULL);
    }

    /* A reset's new password may not be built on the account's username, as at
     * sign-up and on a change (AUTH.md §2). Only the writer knows whose reset it
     * is; refused, the token is not spent. A name of four or more characters,
     * since shorter ones are not checked. */
    {
        uint8_t raw[32], hash[32];
        char hex[65], body[256];
        for (int i = 0; i < 32; i++) raw[i] = (uint8_t)(0xD0 + i);
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", raw[i]);
        mbedtls_sha256(raw, sizeof raw, hash, 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        CHECK(sqlite3_exec(db, "INSERT INTO users(subject, display_name, created_at_ms) "
                               "VALUES('local:petra', 'petra', 1);", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO credential_resets(token_hash, user_id, created_by, created_at_ms, "
                               "expires_at_ms) SELECT ?, id, id, 1, 9000000000000 FROM users WHERE subject='local:petra';",
                           -1, &st, NULL);
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1);
        sqlite3_finalize(st);
        sqlite3_close(db);
        snprintf(body, sizeof body, "t=%s&password=petra-ember-glacier&confirm=petra-ember-glacier", hex);
        CHECK(web_call(port, pin, "POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset") && oc_test_page_error(resp, "pw-personal") && strstr(resp, hex) != NULL);
        /* Not spent: the same token takes a good password. */
        snprintf(body, sizeof body, "t=%s&password=quartz-meadow-lantern&confirm=quartz-meadow-lantern", hex);
        CHECK(web_call(port, pin, "POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset-done") && oc_test_page_result(resp, "password-set"));
    }

    /* Opened by the person's own client, the reset page carries its sign-in and,
     * the password set, goes on to it; a redirect not a sign-in's is no link. */
    {
        uint8_t raw[32], hash[32];
        char hex[65], body[512], path[400], loc[400];
        for (int i = 0; i < 32; i++) raw[i] = (uint8_t)(0xb0 + i);
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", raw[i]);
        mbedtls_sha256(raw, sizeof raw, hash, 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO credential_resets(token_hash, user_id, created_by, created_at_ms, "
                               "expires_at_ms) SELECT ?, id, id, 1, 9000000000000 FROM users WHERE subject='local:pat';",
                           -1, &st, NULL);
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1);
        sqlite3_finalize(st);
        sqlite3_close(db);
        snprintf(path, sizeof path, "/account/reset?t=%s&redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s",
                 hex, ch);
        CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset") && strstr(resp, "name=\"redirect_uri\" value=\"http://127.0.0.1:5/cb\"") != NULL &&   /* contract: the page's markup */
              strstr(resp, "name=\"nonce\"") != NULL);
        snprintf(path, sizeof path, "/account/reset?t=%s&redirect_uri=https%%3A%%2F%%2Fevil.example%%2Fcb&nonce=%s",
                 hex, ch);
        CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400);
        snprintf(path, sizeof path, "/account/reset?t=%s&redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb", hex);
        CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400);
        snprintf(body, sizeof body, "t=%s&redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s"
                 "&password=orbit-pebble-canyon&confirm=orbit-pebble-canyon", hex, ch);
        CHECK(web_call(port, pin, "POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 303);
        snprintf(loc, sizeof loc, "Location: ../signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&set=1\r\n",
                 ch);
        CHECK(strstr(resp, loc) != NULL);
        snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&set=1", ch);
        CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "signin") && oc_test_page_result(resp, "password-set"));
        CHECK(web_signin(port, pin, "pat", "orbit-pebble-canyon", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        /* The code again, as a client sends it: spent, and said so without
         * calling it a link. */
        CHECK(web_call(port, pin, "POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_error(resp, "reset-spent"));
    }

    /* The per-account limiter stands in front of the page as of the frame. */
    for (int i = 0; i < 5; i++)
        CHECK(web_signin(port, pin, "zed", "wrong", ch, tok, sizeof tok, resp, sizeof resp) == 200);
    CHECK(web_signin(port, pin, "zed", "pw-zed", ch, tok, sizeof tok, resp, sizeof resp) == 429 && !tok[0]);
    CHECK(oc_test_page_error(resp, "rate-limited"));

    stop_loop(&arg2, th2);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    db_unlink("itest_web.db");
}

/* --- device codes (AUTH.md §8.11) -------------------------------------------- */

/* AUTH_DEVICE_BEGIN on `a`: 0 with the codes, else the ERROR's code. */
static int device_begin(client *a, const char *challenge, char *dcode, size_t dcap, char *ucode, size_t ucap,
                        unsigned *interval, unsigned *expires, char *path, size_t pcap) {
    uint8_t buf[256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_auth_device_begin b = { oc_slice_str("local"), oc_slice_str(challenge) };
    if (oc_encode_auth_device_begin(&w, OC_PROTOCOL_VERSION, &b) != OC_OK || write_all(&a->conn, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_frame_raw(a, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OC_MSG_ERROR) { oc_error e; return oc_decode_error(&p, &e) == OC_OK ? e.code : -1; }
    oc_auth_device d;
    if (hdr.msg_type != OC_MSG_AUTH_DEVICE || oc_decode_auth_device(&p, &d) != OC_OK) return -1;
    snprintf(dcode, dcap, "%.*s", (int)d.device_code.len, (const char *)d.device_code.ptr);
    snprintf(ucode, ucap, "%.*s", (int)d.user_code.len, (const char *)d.user_code.ptr);
    snprintf(path, pcap, "%.*s", (int)d.verification_path.len, (const char *)d.verification_path.ptr);
    *interval = d.interval_s; *expires = d.expires_in_s;
    return 0;
}

/* AUTH_DEVICE_POLL: 0 with the token, else the ERROR's code (its message in `why`). */
static int device_poll(client *a, const char *dcode, char *tok, size_t cap, char *why, size_t wcap) {
    uint8_t buf[256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_auth_device_poll dp = { oc_slice_str(dcode) };
    if (oc_encode_auth_device_poll(&w, OC_PROTOCOL_VERSION, &dp) != OC_OK || write_all(&a->conn, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_frame_raw(a, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OC_MSG_ERROR) {
        oc_error e;
        if (oc_decode_error(&p, &e) != OC_OK) return -1;
        if (why) snprintf(why, wcap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
        return e.code;
    }
    oc_auth_device_token t;
    if (hdr.msg_type != OC_MSG_AUTH_DEVICE_TOKEN || oc_decode_auth_device_token(&p, &t) != OC_OK) return -1;
    snprintf(tok, cap, "%.*s", (int)t.token.len, (const char *)t.token.ptr);
    return 0;
}

/* The interval a SLOW_DOWN names, in seconds: the number in its message (the
 * code is the contract; the number is the one fact the message carries).
 * -1 if it names none. */
static int slow_interval(const char *why) {
    const char *d = why;
    while (*d && (*d < '0' || *d > '9')) d++;
    return *d ? atoi(d) : -1;
}

/* A poll before the terminal is let in: still waiting, or told to slow down
 * to `slower` seconds. */
static int poll_waiting(int rc, const char *why, int slower) {
    return rc == OC_ERR_AUTH_PENDING || (rc == OC_ERR_AUTH_SLOW_DOWN && slow_interval(why) == slower);
}

static int user_code_shape(const char *u) {
    if (strlen(u) != 9 || u[4] != '-') return 0;
    for (int i = 0; i < 9; i++) if (i != 4 && !strchr("BCDFGHJKLMNPQRSTVWXZ", u[i])) return 0;
    return 1;
}

/* A daemon of its own for device codes, knob off; `ttl` the codes' life (0 the
 * default). */
struct dev_daemon { oc_tls_server srv; uint8_t pin[OC_TLS_FINGERPRINT_LEN]; oc_dbwriter *dbw;
                    struct loop_arg arg; pthread_t th; uint64_t dee; };
static int dev_daemon_start(struct dev_daemon *d, uint64_t ttl) {
    memset(d, 0, sizeof *d);
    if (oc_tls_server_init(&d->srv, NULL, NULL) != 0 || oc_tls_server_fingerprint(&d->srv, d->pin) != 0) return -1;
    db_unlink("itest_dev.db");
    d->dbw = oc_dbwriter_start(tpath("itest_dev.db"));
    if (d->dbw) oc_dbwriter_set_pw_mem(d->dbw, 2048);   /* a cheap Argon2id for tests */
    if (!d->dbw) return -1;
    d->dee = oc_dbwriter_register_local(d->dbw, "dee", "pw-dee", OC_ROLE_MEMBER, 2048);
    oc_netloop_set_device_ttl_ms(ttl);
    return start_loop(&d->arg, &d->th, &d->srv, d->dbw, 0) && d->dee ? 0 : -1;
}
static void dev_daemon_stop(struct dev_daemon *d) {
    stop_loop(&d->arg, d->th);
    oc_netloop_set_device_ttl_ms(0);
    oc_netloop_advance_clock_ms(0);   /* the loop is stopped: its clock is put back */
    oc_dbwriter_stop(d->dbw);
    oc_tls_server_free(&d->srv);
    db_unlink("itest_dev.db");
}


/* A demo workspace's sign-up (AUTH.md §8.12): central's invite opens a page
 * that asks for a name and nothing else, says what the demo is and links its
 * terms; the name is checked; and the visitor goes on signed in, to an account
 * no password opens. */
static void test_demo_signup(void) {
    /* The run's own values, put back at the end: the suites after this one in
     * the same process run in development mode (tests/main.c). */
    static const char *const ENV[] = { "OPENCHIME_MODE", "OPENCHIME_AUTH", "OPENCHIME_ENROLL_URL" };
    char saved[3][256];
    int had[3];
    for (int i = 0; i < 3; i++) {
        const char *v = getenv(ENV[i]);
        had[i] = v != NULL;
        snprintf(saved[i], sizeof saved[i], "%s", v ? v : "");
    }
    setenv("OPENCHIME_MODE", "demo", 1);
    setenv("OPENCHIME_AUTH", "local,relay", 1);
    setenv("OPENCHIME_ENROLL_URL", "https://central.example", 1);
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin) == 0);
    db_unlink("itest_demo.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_demo.db"));
    CHECK(dbw2 != NULL);
    if (!dbw2) { oc_tls_server_free(&srv2); return; }
    oc_dbwriter_set_pw_mem(dbw2, 2048);
    oc_dbwriter_set_demo(dbw2, 1);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-itest-demo") == 0);
    const char *ISS = "https://central.example", *AUD = "ws_demo";
    CHECK(oc_dbwriter_configure_oidc(dbw2, ISS, AUD, is.pem, ISS) == 0);
    CHECK(oc_dbwriter_register_local(dbw2, "dana", "pw-dana", OC_ROLE_OWNER, 2048) != 0);
    char kid[OC_JWT_THUMBPRINT_LEN + 1], hdr[200], pay[512], inv[2048];
    CHECK(oc_jwt_key_thumbprint(is.pem, strlen(is.pem) + 1, kid) == 0);
    snprintf(hdr, sizeof hdr, "{\"alg\":\"ES256\",\"typ\":\"" OC_JWT_DEMO_INVITE_TYP "\",\"kid\":\"%s\"}", kid);
    unsigned long long now = (unsigned long long)time(NULL);
    snprintf(pay, sizeof pay, "{\"iss\":\"%s\",\"aud\":\"%s\",\"iat\":%llu,\"exp\":%llu,\"jti\":\"it-1\",\"role\":\"member\"}",
             ISS, AUD, now - 5, now + 895);
    CHECK(oc_issuer_mint(&is, hdr, pay, inv) > 0);
    oc_netloop_set_demo_terms("https://openchime.example/demo/terms");
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);

    char resp[16384], tok[2048], body[4096], path[2560];
    char ver[OC_SIGNIN_VERIFIER_LEN + 1], ch[OC_SIGNIN_CHALLENGE_LEN + 1];
    CHECK(oc_signin_verifier(ver, ch) == 0);
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s", ch, inv);
    CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "signup") && !oc_test_page_any_error(resp));
    /* contract: the page's markup -- one field, no password, the terms and the time left */
    CHECK(strstr(resp, "name=\"name\"") != NULL && strstr(resp, "type=\"password\"") == NULL);
    CHECK(strstr(resp, "name=\"username\"") == NULL);
    CHECK(strstr(resp, "href=\"https://openchime.example/demo/terms\"") != NULL);   /* OPENCHIME_DEMO_TERMS_URL, not central's origin */
    /* With no OPENCHIME_DEMO_TERMS_URL, the terms are named without a link. */
    oc_netloop_set_demo_terms(NULL);
    {
        static char r2[16384];
        CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, r2, sizeof r2) == 200);
        CHECK(strstr(r2, "data-oc-demo-terms") != NULL && strstr(r2, "/demo/terms") == NULL);
    }
    CHECK(strstr(resp, "data-oc-demo-terms") != NULL);
    CHECK(strstr(resp, "00:00 UTC (in ") != NULL);   /* contract: the time left, which the page computes */
    CHECK(strstr(resp, "rel=\"prefetch\" href=\"/app/openchime.wasm\"") != NULL);   /* contract: HTML */
    /* contract: CSP -- the prefetch from this origin, and still no script */
    CHECK(strstr(resp, "Content-Security-Policy: default-src 'self'") != NULL);   /* contract: CSP */
    CHECK(strstr(resp, "script-src 'none'") != NULL);   /* contract: CSP */
    CHECK(strstr(resp, "form-action 'self' http://127.0.0.1:5") != NULL);   /* contract: CSP */

    /* The name: given, not too long, printable, and not one of those who run it. */
    static const struct { const char *name, *err; } BAD[] = {
        { "%20%20", "name-empty" },
        { "Aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "name-long" },
        { "Ada%01", "name-chars" },
        { "openchime%20demo", "name-reserved" },
        { "%20DANA", "name-reserved" },
    };
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s&name=%s",
                 ch, inv, BAD[i].name);
        CHECK(web_call(port, pin, "POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "signup") && oc_test_page_error(resp, BAD[i].err));
    }
    /* Refused names spent nothing: the same invite goes on, signed in. */
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&name=Ada%%20Lovelace", ch, inv);
    CHECK(web_call(port, pin, "POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 303);
    CHECK(token_of(resp, tok, sizeof tok));
    uint64_t ada = 0;
    CHECK(token_auth(port, pin, tok, ver, &ada) == 0 && ada != 0);

    /* Named as given, with a username made from the name; no password opens it. */
    char user[128] = "";
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        CHECK(sqlite3_open(tpath("itest_demo.db"), &db) == SQLITE_OK);
        sqlite3_prepare_v2(db, "SELECT substr(subject, 7) FROM users WHERE display_name='Ada Lovelace';", -1, &st, NULL);
        if (sqlite3_step(st) == SQLITE_ROW) snprintf(user, sizeof user, "%s", (const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
        sqlite3_close(db);
    }
    CHECK(strncmp(user, "adalovelace-", 12) == 0 && strlen(user) == 16);
    CHECK(web_signin(port, pin, user, "", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
    CHECK(web_signin(port, pin, user, "Ada%20Lovelace", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);

    stop_loop(&arg2, th2);
    oc_issuer_free(&is);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    db_unlink("itest_demo.db");
    for (int i = 0; i < 3; i++) {
        if (had[i]) setenv(ENV[i], saved[i], 1);
        else unsetenv(ENV[i]);
    }
    char cfgerr[128];
    oc_config_load(cfgerr, sizeof cfgerr);
}

/* A terminal signs in with a code: asked for on the protocol, entered and
 * approved on the /device page, collected by a poll, presented on AUTH. */
static void test_device_signin(void) {
    struct dev_daemon d;
    CHECK(dev_daemon_start(&d, 0) == 0);
    int port = d.arg.port;
    const uint8_t *pin = d.pin;
    char ver[OC_SIGNIN_VERIFIER_LEN + 1], ch[OC_SIGNIN_CHALLENGE_LEN + 1];
    CHECK(oc_signin_verifier(ver, ch) == 0);
    char dcode[64], ucode[16], vpath[32], tok[2048], why[64], resp[16384], body[512], path[160];
    unsigned interval = 0, expires = 0;

    client a;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0);
    CHECK(device_begin(&a, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
    CHECK(strlen(dcode) == OC_DEVICE_CODE_LEN && user_code_shape(ucode) && strcmp(vpath, "/device") == 0);
    CHECK(interval == 5 && expires == 600);
    /* Not yet; and a poll sooner than the interval makes it longer. */
    CHECK(device_poll(&a, dcode, tok, sizeof tok, why, sizeof why) == OC_ERR_AUTH_PENDING);
    CHECK(device_poll(&a, dcode, tok, sizeof tok, why, sizeof why) == OC_ERR_AUTH_SLOW_DOWN);
    CHECK(slow_interval(why) == 10);
    /* The code a person sees does not collect the token. */
    CHECK(device_poll(&a, ucode, tok, sizeof tok, why, sizeof why) == OC_ERR_AUTH_EXPIRED);

    /* The page: a form for the code; then, for the code -- typed in lower case,
     * without its dash -- who is asking and from where. */
    CHECK(web_call(port, pin, "GET", "/device", NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-code") && strstr(resp, "name=\"code\""));
    CHECK(strstr(resp, "Content-Security-Policy: default-src 'none'"));   /* contract: CSP */
    char typed[16];
    snprintf(typed, sizeof typed, "%.4s%.4s", ucode, ucode + 5);
    for (char *t = typed; *t; t++) *t = (char)(*t - 'A' + 'a');
    snprintf(path, sizeof path, "/device?code=%s", typed);
    CHECK(web_call(port, pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-confirm") && strstr(resp, ucode) && strstr(resp, "127.0.0.1"));
    /* Approve: a wrong password shows the form again; the right one signs the
     * terminal in, and its next poll collects the token. */
    snprintf(body, sizeof body, "code=%s&username=dee&password=wrong&action=approve", ucode);
    CHECK(web_call(port, pin, "POST", "/device", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-confirm") && oc_test_page_error(resp, "bad-credentials") &&
          strstr(resp, "127.0.0.1"));
    CHECK(poll_waiting(device_poll(&a, dcode, tok, sizeof tok, why, sizeof why), why, 15));
    snprintf(body, sizeof body, "code=%s&username=dee&password=pw-dee&action=approve", ucode);
    CHECK(web_call(port, pin, "POST", "/device", NULL, FORM, body, resp, sizeof resp) == 403);   /* Origin */
    CHECK(web_call(port, pin, "POST", "/device", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-done") && oc_test_page_result(resp, "approved"));
    CHECK(device_poll(&a, dcode, tok, sizeof tok, why, sizeof why) == 0 && tok[0]);
    CHECK(device_poll(&a, dcode, tok + 1024, sizeof tok - 1024, why, sizeof why) == OC_ERR_AUTH_EXPIRED);   /* once */
    client_close(&a);
    uint64_t uid = 0;
    CHECK(token_auth(port, pin, tok, "not-the-verifier-of-this-challenge-at-all", &uid) == OC_ERR_AUTH_INVALID_TOKEN);
    CHECK(token_auth(port, pin, tok, ver, &uid) == 0 && uid == d.dee);

    /* With a second step, approving takes the code as well (AUTH.md §8.6): the
     * right password shows the step page, and the terminal is signed in only
     * once its code is in. */
    {
        uint8_t fkey[OC_FACTOR_KEY_LEN], secret[OC_TOTP_SECRET_LEN], sealed[OC_TOTP_SEALED_LEN];
        memset(fkey, 0x6b, sizeof fkey);
        memset(secret, 0x21, sizeof secret);
        oc_dbwriter_set_factor_key(d.dbw, fkey);
        CHECK(oc_factor_seal(fkey, d.dee, secret, sealed) == 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_dev.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO local_totp(user_id, secret, confirmed_at_ms) VALUES(?, ?, 1);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)d.dee);
        sqlite3_bind_blob(st, 2, sealed, sizeof sealed, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
        sqlite3_close(db);
        client s2;
        CHECK(client_open(&s2, port, pin) == 0 && do_handshake(&s2) == 0);
        CHECK(device_begin(&s2, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
        snprintf(body, sizeof body, "code=%s&username=dee&password=pw-dee&action=approve", ucode);
        CHECK(web_call(port, pin, "POST", "/device", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        char ticket[64], code[8];
        CHECK(oc_test_page_is(resp, "step") && ticket_of(resp, ticket, sizeof ticket));
        CHECK(strstr(resp, "action=\"signin/verify\"") != NULL);
        CHECK(poll_waiting(device_poll(&s2, dcode, tok, sizeof tok, why, sizeof why), why, 15));
        snprintf(code, sizeof code, "%06u", oc_totp_code(secret, sizeof secret, (uint64_t)time(NULL) / OC_TOTP_STEP_S));
        CHECK(web_verify(port, pin, ticket, code, NULL, 0, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "device-done") && oc_test_page_result(resp, "approved"));
        /* Approved: the next poll collects it, however soon (devicecodes.c). */
        CHECK(device_poll(&s2, dcode, tok, sizeof tok, why, sizeof why) == 0 && tok[0]);
        CHECK(token_auth(port, pin, tok, ver, &uid) == 0 && uid == d.dee);
        client_close(&s2);
        sqlite3_open(tpath("itest_dev.db"), &db);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_exec(db, "DELETE FROM local_totp;", NULL, NULL, NULL);
        sqlite3_close(db);
    }

    /* "That wasn't me": the terminal is told, once. */
    client b;
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0);
    CHECK(device_begin(&b, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
    snprintf(body, sizeof body, "code=%s&action=deny", ucode);
    CHECK(web_call(port, pin, "POST", "/device", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-done") && oc_test_page_result(resp, "denied"));
    CHECK(device_poll(&b, dcode, tok, sizeof tok, why, sizeof why) == OC_ERR_AUTH_DENIED);
    CHECK(device_poll(&b, dcode, tok, sizeof tok, why, sizeof why) == OC_ERR_AUTH_EXPIRED);
    /* One source keeps at most five waiting. */
    for (int i = 0; i < 5; i++)
        CHECK(device_begin(&b, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
    CHECK(device_begin(&b, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) ==
          OC_ERR_AUTH_RATE_LIMITED);
    client_close(&b);
    /* Codes cannot be walked: ten wrong lookups a minute, then refused. */
    for (int i = 0; i < 10; i++)
        CHECK(web_call(port, pin, "GET", "/device?code=BBBB-BBBB", NULL, NULL, NULL, resp, sizeof resp) == 200 &&
              oc_test_page_is(resp, "device-code") && oc_test_page_error(resp, "device-unknown"));
    CHECK(web_call(port, pin, "GET", "/device?code=BBBB-BBBB", NULL, NULL, NULL, resp, sizeof resp) == 429);
    CHECK(oc_test_page_error(resp, "device-limited"));
    dev_daemon_stop(&d);

    /* A code's life runs out: alive inside it, then the loop's clock is
     * advanced past it. */
    const uint64_t life = 3000;
    CHECK(dev_daemon_start(&d, life) == 0);
    port = d.arg.port;
    client e;
    CHECK(client_open(&e, port, d.pin) == 0 && do_handshake(&e) == 0);
    CHECK(device_begin(&e, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
    snprintf(path, sizeof path, "/device?code=%s", ucode);
    CHECK(web_call(port, d.pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200 &&
          oc_test_page_is(resp, "device-confirm"));                       /* alive, inside its life */
    oc_netloop_advance_clock_ms(life + 200);                             /* its life passes */
    CHECK(device_poll(&e, dcode, tok, sizeof tok, why, sizeof why) == OC_ERR_AUTH_EXPIRED);
    CHECK(web_call(port, d.pin, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200 &&
          oc_test_page_error(resp, "device-unknown"));
    client_close(&e);
    dev_daemon_stop(&d);
}

/* Voice input absent (REQ-300): turned off by the operator, or with no engine --
 * which is how a daemon whose recognizer data is missing or does not match runs
 * (main.c hands the loop none). Either way it is not offered, a segment is
 * refused, and the rest of the daemon serves on. Its own loop, run after the
 * shared one has stopped: the recognizer worker is the loop's. */
static void test_voice_input_absent(int by_env) {
    if (by_env) setenv("OPENCHIME_STT", "0", 1);
    else        oc_netloop_set_stt(NULL);
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_stt_off.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_stt_off.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw2 != NULL);
    CHECK(oc_dbwriter_register_local(dbw2, "alice", "pw-alice", OC_ROLE_OWNER, 2048) != 0);
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);

    client a;
    CHECK(client_open(&a, port, pin2) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_stt == 0 && g_auth_stt_max_ms == 0);
    uint16_t code = 0;
    stt_send(&a, 1, OC_STT_MODE_PTT, OC_DEFAULT_CHANNEL, 0, 0x71, 1600, 1, 1);
    CHECK(stt_await(&a, 1, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OC_ERR_STT_UNAVAILABLE);
    /* The chunks and end of the refused segment are not an error of their own:
     * the connection still sends and is answered. */
    uint8_t buf[128];
    oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0};
    s.channel_id = OC_DEFAULT_CHANNEL;
    memset(s.idem, 0x72, OC_IDEM_SIZE);
    s.body = oc_slice_str("typed instead");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int acked = 0;
    for (int i = 0; i < 20 && !acked; i++) {
        oc_header hdr;
        oc_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0);
        acked = hdr.msg_type == OC_MSG_SEND_ACK;
    }
    CHECK(acked);
    client_close(&a);

    stop_loop(&arg2, th2);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    if (by_env) unsetenv("OPENCHIME_STT");
    else        oc_netloop_set_stt(&STUB_STT);
    db_unlink("itest_stt_off.db");
}

/* Read-aloud not running (READ-ALOUD.md §6): with no engine set -- the way the
 * test build stands in for a daemon built without it, which refuses through the
 * same code -- a message's speech and a voice's preview are each refused
 * TTS_UNAVAILABLE, naming the message asked about (0 for the preview), and the
 * connection stays open: the next request on it is answered. */
static void test_read_aloud_absent(void) {
    oc_netloop_set_tts(NULL);
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_tts_off.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_tts_off.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw2 != NULL);
    CHECK(oc_dbwriter_register_local(dbw2, "alice", "pw-alice", OC_ROLE_OWNER, 2048) != 0);
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);

    client a;
    CHECK(client_open(&a, port, pin2) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t mid = say_something(&a, OC_DEFAULT_CHANNEL, "Nobody will hear this.", 0x73);
    CHECK(mid != 0);

    /* Each refusal names what was asked for. */
    for (int k = 0; k < 2; k++) {
        uint8_t buf[128];
        oc_wbuf w;
        oc_wbuf_init(&w, buf, sizeof buf);
        if (k == 0) {
            oc_audio_get ag = { mid };
            CHECK(oc_encode_audio_get(&w, OC_PROTOCOL_VERSION, &ag) == OC_OK);
        } else {
            oc_voice_preview_get vp = { oc_slice_str("test-voice-f") };
            CHECK(oc_encode_voice_preview_get(&w, OC_PROTOCOL_VERSION, &vp) == OC_OK);
        }
        CHECK(send_frame(&a, buf, w.len) == 0);
        oc_header hdr;
        oc_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OC_MSG_ERROR);
        oc_error e;
        CHECK(oc_decode_error(&p, &e) == OC_OK);
        CHECK(e.code == OC_ERR_TTS_UNAVAILABLE && !e.fatal && e.context.len == 8);
        uint64_t named = 0;
        for (size_t i = 0; e.context.len == 8 && i < 8; i++) named = named << 8 | e.context.ptr[i];
        CHECK(named == (k == 0 ? mid : 0));
    }
    /* And by the helpers a listener uses, asked again on the same connection. */
    uint16_t code = 0;
    CHECK(fetch_audio(&a, mid, NULL, &code) == 0 && code == OC_ERR_TTS_UNAVAILABLE);
    CHECK(fetch_preview(&a, "test-voice-f", NULL, &code) == 0 && code == OC_ERR_TTS_UNAVAILABLE);
    /* Still open: the next request is answered. */
    CHECK(say_something(&a, OC_DEFAULT_CHANNEL, "Typed instead.", 0x74) != 0);
    client_close(&a);

    stop_loop(&arg2, th2);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    oc_netloop_set_tts(&STUB_TTS);
    db_unlink("itest_tts_off.db");
}

/* The export of a video message over the wire (ARCH-135). Off -- the setting
 * off, or on in a daemon without the codecs, which is how the test build stands
 * in for one built without EXPORT=1 -- it is not offered and EXPORT_GET is
 * refused EXPORT_UNAVAILABLE, naming the attachment, with the connection kept.
 * On, with the stub codecs: EXPORT_INFO, EXPORT_CHUNKs and EXPORT_END carry
 * exactly the copy the worker stored, and asked again it is served from the
 * cache. Its own daemon and database each time. */
static uint64_t read_export(client *c, uint64_t aid, uint8_t **bytes, uint16_t *code) {
    oc_header hdr;
    oc_rbuf p;
    *code = 0;
    if (bytes) *bytes = NULL;
    do {
        if (read_frame(c, &hdr, &p) != 0) return 0;
    } while (hdr.msg_type == OC_MSG_BROADCAST);
    if (hdr.msg_type == OC_MSG_ERROR) {
        oc_error e;
        CHECK(oc_decode_error(&p, &e) == OC_OK);
        CHECK(!e.fatal && e.context.len == 8);
        uint64_t named = 0;
        for (size_t i = 0; e.context.len == 8 && i < 8; i++) named = named << 8 | e.context.ptr[i];
        CHECK(named == aid);
        *code = e.code;
        return 0;
    }
    CHECK(hdr.msg_type == OC_MSG_EXPORT_INFO);
    oc_export_info ei;
    CHECK(oc_decode_export_info(&p, &ei) == OC_OK && ei.attachment_id == aid);
    uint8_t *all = malloc(ei.total_size ? ei.total_size : 1);
    uint64_t got = 0;
    uint32_t seq = 0;
    for (;;) {
        CHECK(read_frame(c, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_EXPORT_END) {
            oc_export_end ee;
            CHECK(oc_decode_export_end(&p, &ee) == OC_OK && ee.attachment_id == aid);
            break;
        }
        CHECK(hdr.msg_type == OC_MSG_EXPORT_CHUNK);
        oc_export_chunk ec;
        CHECK(oc_decode_export_chunk(&p, &ec) == OC_OK && ec.attachment_id == aid && ec.seq == seq++);
        if (all && got + ec.data.len <= ei.total_size) memcpy(all + got, ec.data.ptr, ec.data.len);
        got += ec.data.len;
    }
    CHECK(got == ei.total_size);
    if (bytes) *bytes = all; else free(all);
    return got;
}

/* The copies the daemon has recorded. */
static int export_rows(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    int rows = -1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM exported_video;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) rows = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return rows;
}

static uint64_t fetch_export(client *c, uint64_t aid, uint8_t **bytes, uint16_t *code) {
    uint8_t buf[64];
    oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_export_get eg = { aid };
    CHECK(oc_encode_export_get(&w, OC_PROTOCOL_VERSION, &eg) == OC_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    return read_export(c, aid, bytes, code);
}

/* mode 0: setting off; 1: setting on, no codecs; 2: on, the stub codecs. */
static void test_export_wire(int mode) {
    setenv("OPENCHIME_H264_EXPORT", mode ? "on" : "off", 1);
    oc_netloop_set_export(mode == 2 ? &oc_export_stub_codecs : NULL);
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_export.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_export.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw2 != NULL);
    uint64_t alice_id = oc_dbwriter_register_local(dbw2, "alice", "pw-alice", OC_ROLE_OWNER, 2048);
    CHECK(alice_id != 0);
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);

    client a;
    CHECK(client_open(&a, port, pin2) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_export == (mode == 2));
    uint64_t mid = say_something(&a, OC_DEFAULT_CHANNEL, "A clip.", 0x75);
    CHECK(mid != 0);

    /* A video message: its row, its media row and its bytes, put in place. */
    const uint64_t aid = 0x5150;
    size_t len = 0;
    uint8_t *src = NULL;
    {
        oc_mp4_writer *mw = oc_mp4_writer_open(320, 240);
        uint8_t v[64], au[24];
        memset(v, 0x5A, sizeof v);
        memset(au, 0x6B, sizeof au);
        for (int i = 0; i < 12; i++) {
            oc_mp4_write_video(mw, v, sizeof v, (int64_t)i * 33333, i == 0);
            oc_mp4_write_audio(mw, au, sizeof au, 960);
        }
        uint32_t ms;
        CHECK(oc_mp4_writer_finish(mw, &src, &len, &ms) == 0);
    }
    char blobs[700];
    snprintf(blobs, sizeof blobs, "%s/blobs", tpath("data"));
    oc_blobstore *bs = oc_blobstore_open(blobs, NULL);
    CHECK(bs != NULL);
    if (bs && src) {
        oc_blob_writer *bw = oc_blob_put_begin(bs, "0000000000005150", len);
        CHECK(bw && oc_blob_put_chunk(bw, src, len) == 0 && oc_blob_put_commit(bw) == 0);
    }
    free(src);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(tpath("itest_export.db"), &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char sql[600];
    snprintf(sql, sizeof sql,
             "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, filename, mime, size,"
             " sha256, created_at_ms) VALUES(%llu, %d, %llu, %llu, '0000000000005150', 'v.mp4', 'video/mp4', %zu, x'00', 1);"
             "INSERT INTO attachment_media(attachment_id, kind, duration_ms, width, height, poster_id, created_at_ms)"
             " VALUES(%llu, 1, 400, 320, 240, NULL, 1);",
             (unsigned long long)aid, OC_DEFAULT_CHANNEL, (unsigned long long)mid, (unsigned long long)alice_id, len,
             (unsigned long long)aid);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);

    uint16_t code = 0;
    if (mode != 2) {
        /* Refused by name, and the connection kept: the next request is answered. */
        CHECK(fetch_export(&a, aid, NULL, &code) == 0 && code == OC_ERR_EXPORT_UNAVAILABLE);
        CHECK(say_something(&a, OC_DEFAULT_CHANNEL, "Still here.", 0x76) != 0);
    } else {
        uint8_t *got = NULL;
        uint64_t n = fetch_export(&a, aid, &got, &code);
        CHECK(n > 0 && code == 0);
        /* The bytes are the copy the worker stored, under its key. */
        char key[OC_EXPORT_KEY_MAX];
        oc_export_copy_key(&oc_export_stub_codecs, aid, key, sizeof key);
        uint64_t stored = 0;
        oc_blob_reader *rd = bs ? oc_blob_get_begin(bs, key, &stored) : NULL;
        CHECK(rd && stored == n);
        uint8_t *want = malloc(n ? n : 1);
        uint64_t at = 0;
        long k;
        while (rd && want && at < n && (k = oc_blob_get_chunk(rd, want + at, n - at)) > 0) at += (uint64_t)k;
        if (rd) oc_blob_get_close(rd);
        CHECK(got && want && at == n && memcmp(got, want, n) == 0);
        free(want);
        /* Asked again, the same copy, from the cache once its row is written. */
        CHECK(WAIT_UNTIL(export_rows(db) == 1));
        uint8_t *again = NULL;
        CHECK(fetch_export(&a, aid, &again, &code) == n && code == 0 && again && memcmp(again, got, n) == 0);
        free(again);
        free(got);
        /* A message that is not a video, and one that does not exist. */
        CHECK(fetch_export(&a, 0x9999, NULL, &code) == 0 && code == OC_ERR_UNKNOWN_ATTACHMENT);
    }
    sqlite3_close(db);
    if (bs) oc_blobstore_close(bs);
    client_close(&a);
    stop_loop(&arg2, th2);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    oc_netloop_set_export(NULL);
    unsetenv("OPENCHIME_H264_EXPORT");
    db_unlink("itest_export.db");
}

/* Summaries over the wire (REQ-310, ARCH-116): the "summarize" capability is
 * told only when the worker is wired; a SUMMARIZE is built by the worker (a stub
 * model here) and answered with SUMMARY; asked again it comes from the store
 * without the model; an edit purges it and the next request builds again; with
 * no worker the answer is UNAVAILABLE. Its own daemon and database, so the
 * shared one's channel history does not enter the summary. */
typedef struct { int calls; volatile int hold; } sum_stub;
/* The stub model's overview, as summary_doc_ok expects it back. */
#define STUB_OVERVIEW "The ship date was set."
static void *sstub_open(void *ctx, char *err, size_t cap) { (void)err; (void)cap; return ctx; }
static void sstub_close(void *h) { (void)h; }
static int sstub_run(void *h, const char *system, const char *user, const char *grammar, int max_out,
                     oc_sum_gate_fn gate, void *gctx, char **out, oc_sum_run_stats *st, char *err, size_t cap) {
    (void)system; (void)user; (void)max_out; (void)err; (void)cap;
    __atomic_add_fetch(&((sum_stub *)h)->calls, 1, __ATOMIC_RELAXED);
    /* Held: the model is busy, as a real one is for minutes. */
    while (__atomic_load_n(&((sum_stub *)h)->hold, __ATOMIC_ACQUIRE)) {   /* until the test lets go */
        if (gate && gate(gctx)) return -1;
        oc_test_nap();
    }
    if (st) memset(st, 0, sizeof *st);
    *out = strdup(grammar && strstr(grammar, "note ::=")   /* contract: the summary grammar's rule name */
                  ? "- [1] decision | Shipping | " STUB_OVERVIEW "\n"
                  : "Overview: [1] " STUB_OVERVIEW "\n## Shipping\n[1] " STUB_OVERVIEW "\n- [1] Ship on Friday\n");
    return 0;
}
static int sq_cpu(void *c, uint64_t *b, uint64_t *t) { (void)c; static uint64_t n; n += 100; *b = 0; *t = n; return 0; }
static int sq_mem(void *c, uint64_t *m) { (void)c; *m = 1u << 20; return 0; }
static int sq_net(void *c, uint64_t *n) { (void)c; *n = 0; return 0; }
static uint64_t sq_now(void *c) { (void)c; static uint64_t t; t += SUM_LOAD_SAMPLE_MS; return t; }
static oc_dbwriter *g_sum_dbw;
static int sq_store(void *ctx, const oc_sum_answer *a, oc_sum_new *nodes, int n) {
    (void)ctx;
    return oc_dbwriter_sum_store(g_sum_dbw, a, nodes, n);
}
static int sq_take(void *ctx, int64_t row) {
    (void)ctx;
    return oc_dbwriter_sum_take(g_sum_dbw, row);
}

/* Wait until no request in the summary queue is watched by a connection: the
 * writer has taken a DETACH, or a closed connection's drop. 1, or 0 on timeout. */
static int sum_watched(void) {
    sqlite3 *db = NULL;
    int watched = -1;
    if (sqlite3_open_v2(tpath("itest_sum.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM summary_requests WHERE conn_id<>0;", -1, &st, NULL) ==
                SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            watched = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return watched;
}
/* The queue's rows, the notices, and the notices not yet seen. */
static void sum_counts(int *left, int *notices, int *unseen) {
    sqlite3 *ndb = NULL;
    if (sqlite3_open_v2(tpath("itest_sum.db"), &ndb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *ns = NULL;
        if (sqlite3_prepare_v2(ndb, "SELECT (SELECT COUNT(*) FROM summary_requests), (SELECT COUNT(*) FROM "
                                    "summary_notices), (SELECT COUNT(*) FROM summary_notices WHERE seen_at_ms IS "
                                    "NULL);", -1, &ns, NULL) == SQLITE_OK && sqlite3_step(ns) == SQLITE_ROW) {
            *left = sqlite3_column_int(ns, 0);
            *notices = sqlite3_column_int(ns, 1);
            *unseen = sqlite3_column_int(ns, 2);
        }
        sqlite3_finalize(ns);
    }
    sqlite3_close(ndb);
}
static int sum_none_watched(void) { return WAIT_UNTIL(sum_watched() == 0); }

/* A SUMMARY's body for the one message the stub summarizes: summary.overview
 * the stub's own words, one poster with an id, a count of one, and a source. */
static int summary_doc_ok(const char *body) {
    oc_json d;
    if (oc_json_parse(&d, body, strlen(body)) != 0) return 0;
    char text[256] = "";
    uint64_t count = 0;
    int sum = oc_json_get(&d, 0, "summary");
    int ov = sum >= 0 ? oc_json_get(&d, sum, "overview") : -1;
    int po = oc_json_get(&d, 0, "posters"), ct = oc_json_get(&d, 0, "count"), so = oc_json_get(&d, 0, "sources");
    int ok = ov >= 0 && oc_json_get_str(&d, ov, "text", text, sizeof text) == 0 &&
             strcmp(text, STUB_OVERVIEW) == 0 &&
             po >= 0 && d.t[po].type == JSMN_ARRAY && d.t[po].size == 1 && oc_json_get(&d, po + 1, "id") >= 0 &&
             ct >= 0 && oc_json_u64(&d, ct, &count) == 0 && count == 1 &&
             so >= 0 && d.t[so].type == JSMN_OBJECT && d.t[so].size >= 1;
    oc_json_free(&d);
    return ok;
}

static int summarize_await(client *c, uint32_t req, uint8_t scope, oc_summary *out, char *body, size_t cap) {
    uint8_t buf[128];
    oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_summarize sm = { req, OC_DEFAULT_CHANNEL, scope, 0, 0 };
    if (oc_encode_summarize(&w, OC_PROTOCOL_VERSION, &sm) != OC_OK || send_frame(c, buf, w.len) != 0) return -1;
    for (int i = 0; i < 50; i++) {
        oc_header hdr;
        oc_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OC_MSG_SUMMARY) continue;
        if (oc_decode_summary(&p, out) != OC_OK || out->req_id != req) return -1;
        snprintf(body, cap, "%.*s", (int)out->body.len, (const char *)out->body.ptr);
        return 0;
    }
    return -1;
}

static void test_summaries(void) {
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_sum.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_sum.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw2 != NULL);
    CHECK(oc_dbwriter_register_local(dbw2, "alice", "pw-alice", OC_ROLE_OWNER, 2048) != 0);
    g_sum_dbw = dbw2;
    sum_stub stub = {0};
    static oc_sum_engine eng;
    eng.ctx = &stub; eng.version = "stub"; eng.open = sstub_open; eng.close = sstub_close; eng.run = sstub_run;
    static oc_sum_probe quiet = { sq_cpu, sq_mem, sq_net, sq_now, NULL };
    oc_sum_worker_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    static char sum_db[700];   /* the worker keeps the pointer: a buffer of its own */
    snprintf(sum_db, sizeof sum_db, "%s", tpath("itest_sum.db"));
    cfg.db_path = sum_db;
    cfg.engine = &eng;
    cfg.probe = &quiet;
    cfg.sink.store = sq_store;
    cfg.sink.take = sq_take;
    char err[256] = "";
    oc_sum_worker *wk = oc_sum_worker_start(&cfg, err, sizeof err);
    CHECK(wk != NULL);
    oc_netloop_set_summary(wk);
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);

    client a;
    CHECK(client_open(&a, port, pin2) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_summarize == 1);

    /* One message to summarize. */
    uint8_t buf[256];
    oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0};
    s.channel_id = OC_DEFAULT_CHANNEL;
    memset(s.idem, 0x5a, OC_IDEM_SIZE);
    s.body = oc_slice_str("We ship on Friday.");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint64_t mid = 0;
    for (int i = 0; i < 20 && !mid; i++) {
        oc_header hdr;
        oc_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) { oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK); mid = ack.message_id; }
    }
    CHECK(mid != 0);

    oc_summary sm;
    char body[4096];
    CHECK(summarize_await(&a, 7, OC_SUM_WEEK, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OC_SUM_OK && sm.summary_id != 0 && sm.end_ms > sm.start_ms);
    /* One five-word message: the summary is its overview, never longer than it;
     * one poster, one message counted, its source cited. Read as the document
     * it is (sum_worker.c), not as text. */
    CHECK(summary_doc_ok(body));
    int calls = __atomic_load_n(&stub.calls, __ATOMIC_RELAXED);
    CHECK(calls >= 1);
    uint64_t first = sm.summary_id;

    /* Again: from the store, the model not asked. */
    CHECK(summarize_await(&a, 8, OC_SUM_WEEK, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OC_SUM_OK && sm.summary_id == first);
    CHECK(__atomic_load_n(&stub.calls, __ATOMIC_RELAXED) == calls);

    /* An edit purges it; the next request builds again. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_edit e = { OC_DEFAULT_CHANNEL, mid, oc_slice_str("We ship on Monday.") };
    CHECK(oc_encode_edit(&w, OC_PROTOCOL_VERSION, &e) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int edited = 0;
    for (int i = 0; i < 20 && !edited; i++) {
        oc_header hdr;
        oc_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0);
        edited = hdr.msg_type == OC_MSG_MSG_EDITED;
    }
    CHECK(edited);
    CHECK(summarize_await(&a, 9, OC_SUM_WEEK, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OC_SUM_OK && sm.summary_id != first);
    CHECK(__atomic_load_n(&stub.calls, __ATOMIC_RELAXED) > calls);

    /* The queue (summary_requests): while the model is busy with one request,
     * a second is told it has one ahead of it; then it is made, and told so,
     * and answered. */
    {
        __atomic_store_n(&stub.hold, 1, __ATOMIC_RELEASE);
        int c0 = __atomic_load_n(&stub.calls, __ATOMIC_RELAXED);
        /* A new message, so the first request needs the model (held) and does
         * not come whole from the store; both spans take it in. */
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_send s2 = {0};
        s2.channel_id = OC_DEFAULT_CHANNEL;
        memset(s2.idem, 0x5b, OC_IDEM_SIZE);
        s2.body = oc_slice_str("And the notes go out on Thursday.");
        CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s2) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        uint64_t now_ms = (uint64_t)time(NULL) * 1000u;
        oc_summarize q1 = { 30, OC_DEFAULT_CHANNEL, OC_SUM_RANGE, now_ms - 2 * 86400000ull, now_ms + 86400000ull };
        oc_summarize q2 = { 31, OC_DEFAULT_CHANNEL, OC_SUM_RANGE, now_ms - 2 * 86400000ull + 1000, now_ms + 86400000ull };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_summarize(&w, OC_PROTOCOL_VERSION, &q1) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        int saw1 = 0, saw2 = 0, two_ahead1 = 0, made2 = 0, answered = 0;
        for (int i = 0; i < 60 && !saw1; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a, &hdr, &p) != 0) break;
            oc_summary_queued qq;
            if (hdr.msg_type == OC_MSG_SUMMARY_QUEUED && oc_decode_summary_queued(&p, &qq) == OC_OK && qq.req_id == 30)
                saw1 = 1;
        }
        CHECK(saw1);
        /* The first is being made (held): the second waits behind it. */
        CHECK(WAIT_UNTIL(__atomic_load_n(&stub.calls, __ATOMIC_RELAXED) != c0));
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_summarize(&w, OC_PROTOCOL_VERSION, &q2) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        for (int i = 0; i < 60 && !saw2; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a, &hdr, &p) != 0) break;
            oc_summary_queued qq;
            if (hdr.msg_type == OC_MSG_SUMMARY_QUEUED && oc_decode_summary_queued(&p, &qq) == OC_OK && qq.req_id == 31) {
                saw2 = 1;
                two_ahead1 = qq.position == 1;
            }
        }
        CHECK(saw2 && two_ahead1);
        sqlite3 *qdb = NULL;
        CHECK(sqlite3_open_v2(tpath("itest_sum.db"), &qdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        sqlite3_stmt *qs = NULL;
        int rows = -1;
        if (sqlite3_prepare_v2(qdb, "SELECT COUNT(*) FROM summary_requests;", -1, &qs, NULL) == SQLITE_OK &&
            sqlite3_step(qs) == SQLITE_ROW)
            rows = sqlite3_column_int(qs, 0);
        sqlite3_finalize(qs);
        CHECK(rows == 2);   /* the queue, as a table */
        __atomic_store_n(&stub.hold, 0, __ATOMIC_RELEASE);
        for (int i = 0; i < 200 && answered < 2; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a, &hdr, &p) != 0) break;
            oc_summary_queued qq;
            oc_summary sa;
            if (hdr.msg_type == OC_MSG_SUMMARY_QUEUED && oc_decode_summary_queued(&p, &qq) == OC_OK &&
                qq.req_id == 31 && qq.position == 0)
                made2 = 1;
            if (hdr.msg_type == OC_MSG_SUMMARY && oc_decode_summary(&p, &sa) == OC_OK &&
                (sa.req_id == 30 || sa.req_id == 31) && sa.status == OC_SUM_OK)
                answered++;
        }
        CHECK(made2 && answered == 2);
        rows = -1;
        if (sqlite3_prepare_v2(qdb, "SELECT COUNT(*) FROM summary_requests;", -1, &qs, NULL) == SQLITE_OK &&
            sqlite3_step(qs) == SQLITE_ROW)
            rows = sqlite3_column_int(qs, 0);
        sqlite3_finalize(qs);
        CHECK(rows == 0);   /* answered: out of the queue */
        sqlite3_close(qdb);
    }

    /* Today and since yesterday are the reader's days, up to now. */
    {
        /* "Today" is the daemon's, read from its answer: a midnight (UTC, the
         * reader's offset being 0) between the test's clock and the daemon's
         * moves both bounds, never the facts -- a day's start, at most a day
         * before the request and not after its answer. */
        uint64_t day = 86400000ull, t0 = (uint64_t)time(NULL) * 1000u;
        CHECK(summarize_await(&a, 40, OC_SUM_TODAY, &sm, body, sizeof body) == 0);
        uint64_t t1 = (uint64_t)time(NULL) * 1000u + 1000u;
        uint64_t today = sm.start_ms;
        CHECK(sm.status == OC_SUM_OK && today % day == 0 && today <= t1 && t0 < today + day + 1000u);
        CHECK(sm.end_ms + 60000 > t0 && sm.end_ms <= t1 + 60000);
        CHECK(summarize_await(&a, 41, OC_SUM_DAILY, &sm, body, sizeof body) == 0);
        uint64_t t2 = (uint64_t)time(NULL) * 1000u + 1000u;
        CHECK(sm.status == OC_SUM_OK && sm.start_ms % day == 0 &&
              (sm.start_ms == today - day || (sm.start_ms == today && today + day <= t2)));   /* or past midnight */
        CHECK(sm.end_ms + 60000 > t0);
    }

    /* A summary is its asker's (SUMMARIES.md §5). One they stop watching goes
     * on, and when made is told to every connection they have as a notice; it
     * opens as it was made, is in Activity, and is told again at sign-in until
     * seen. One cancelled -- waiting, or being made -- is answered CANCELLED,
     * and leaves nothing behind. */
    {
        client a2;
        CHECK(client_open(&a2, port, pin2) == 0);
        CHECK(do_handshake(&a2) == 0);
        CHECK(do_auth(&a2, "alice", "pw-alice", &ua) == 0);
        uint64_t now_ms = (uint64_t)time(NULL) * 1000u, day = 86400000ull;
        __atomic_store_n(&stub.hold, 1, __ATOMIC_RELEASE);
        int c0 = __atomic_load_n(&stub.calls, __ATOMIC_RELAXED);
        oc_summarize q = { 50, OC_DEFAULT_CHANNEL, OC_SUM_RANGE, now_ms - 3 * day, now_ms + day + 7 };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_summarize(&w, OC_PROTOCOL_VERSION, &q) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        CHECK(WAIT_UNTIL(__atomic_load_n(&stub.calls, __ATOMIC_RELAXED) > c0));   /* being made */
        oc_summary_req dr = { 50 };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_summary_req(&w, OC_PROTOCOL_VERSION, OC_MSG_SUMMARY_DETACH, &dr) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        /* The detach is the writer's before the model is let go. */
        CHECK(sum_none_watched());
        __atomic_store_n(&stub.hold, 0, __ATOMIC_RELEASE);
        uint64_t notice = 0;
        for (int i = 0; i < 200 && !notice; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a2, &hdr, &p) != 0) break;
            oc_summary_ready rd;
            if (hdr.msg_type == OC_MSG_SUMMARY_READY && oc_decode_summary_ready(&p, &rd) == OC_OK) {
                CHECK(rd.status == OC_SUM_OK && rd.channel_id == OC_DEFAULT_CHANNEL && rd.scope == OC_SUM_RANGE &&
                      rd.start_ms == q.start_ms && rd.end_ms == q.end_ms && rd.made_at_ms > 0);
                notice = rd.notice_id;
            }
        }
        CHECK(notice != 0);
        /* The asker's own connection is told too, and is not sent the summary. */
        int told = 0, answered = 0;
        for (int i = 0; i < 200 && !told; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a, &hdr, &p) != 0) break;
            oc_summary_ready rd;
            oc_summary sa;
            if (hdr.msg_type == OC_MSG_SUMMARY_READY && oc_decode_summary_ready(&p, &rd) == OC_OK)
                told = rd.notice_id == notice;
            if (hdr.msg_type == OC_MSG_SUMMARY && oc_decode_summary(&p, &sa) == OC_OK && sa.req_id == 50) answered = 1;
        }
        CHECK(told && !answered);
        /* Opened: the summary as it was made, and the notice seen. */
        oc_summary_open so = { 51, notice };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_summary_open(&w, OC_PROTOCOL_VERSION, &so) == OC_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        int opened = 0;
        for (int i = 0; i < 100 && !opened; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a2, &hdr, &p) != 0) break;
            if (hdr.msg_type == OC_MSG_SUMMARY && oc_decode_summary(&p, &sm) == OC_OK && sm.req_id == 51) {
                opened = sm.status == OC_SUM_OK && sm.start_ms == q.start_ms &&
                         memmem(sm.body.ptr, sm.body.len, "\"overview\"", 10) != NULL ? 1 : -1;
            }
        }
        CHECK(opened == 1);
        /* In Activity, as the notice. */
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_list_activity(&w, OC_PROTOCOL_VERSION, OC_ACTF_INVOLVED) == OC_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        int listed = 0, ended = 0;
        for (int i = 0; i < 300 && !ended; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a2, &hdr, &p) != 0) break;
            oc_activity_entry ae;
            if (hdr.msg_type == OC_MSG_ACTIVITY_ENTRY && oc_decode_activity_entry(&p, &ae) == OC_OK &&
                ae.kind == OC_ACT_SUMMARY && ae.message_id == notice && ae.channel_id == OC_DEFAULT_CHANNEL &&
                ae.action == OC_SUM_OK)
                listed = 1;
            ended = hdr.msg_type == OC_MSG_ACTIVITY;
        }
        CHECK(listed && ended);
        /* Another made unwatched, its connection then gone: told at the next
         * sign-in, until dismissed. */
        __atomic_store_n(&stub.hold, 1, __ATOMIC_RELEASE);
        c0 = __atomic_load_n(&stub.calls, __ATOMIC_RELAXED);
        oc_summarize q2 = { 52, OC_DEFAULT_CHANNEL, OC_SUM_RANGE, now_ms - 4 * day, now_ms + day + 7 };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_summarize(&w, OC_PROTOCOL_VERSION, &q2) == OC_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        CHECK(WAIT_UNTIL(__atomic_load_n(&stub.calls, __ATOMIC_RELAXED) != c0));
        client_close(&a2);
        CHECK(sum_none_watched());
        __atomic_store_n(&stub.hold, 0, __ATOMIC_RELEASE);
        uint64_t notice2 = 0;
        for (int i = 0; i < 200 && !notice2; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a, &hdr, &p) != 0) break;
            oc_summary_ready rd;
            if (hdr.msg_type == OC_MSG_SUMMARY_READY && oc_decode_summary_ready(&p, &rd) == OC_OK &&
                rd.start_ms == q2.start_ms)
                notice2 = rd.notice_id;
        }
        CHECK(notice2 != 0);
        CHECK(client_open(&a2, port, pin2) == 0);
        CHECK(do_handshake(&a2) == 0);
        CHECK(do_auth(&a2, "alice", "pw-alice", &ua) == 0);
        int again = 0, again_first = 0;
        for (int i = 0; i < 100 && !again; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a2, &hdr, &p) != 0) break;
            oc_summary_ready rd;
            if (hdr.msg_type == OC_MSG_SUMMARY_READY && oc_decode_summary_ready(&p, &rd) == OC_OK) {
                if (rd.notice_id == notice) again_first = 1;   /* opened: not told again */
                again = rd.notice_id == notice2;
            }
        }
        CHECK(again && !again_first);
        oc_summary_dismiss sd = { notice2 };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_summary_dismiss(&w, OC_PROTOCOL_VERSION, &sd) == OC_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        /* Cancelled while being made, and while waiting behind it. */
        __atomic_store_n(&stub.hold, 1, __ATOMIC_RELEASE);
        c0 = __atomic_load_n(&stub.calls, __ATOMIC_RELAXED);
        oc_summarize q3 = { 60, OC_DEFAULT_CHANNEL, OC_SUM_RANGE, now_ms - 5 * day, now_ms + day + 7 };
        oc_summarize q4 = { 61, OC_DEFAULT_CHANNEL, OC_SUM_RANGE, now_ms - 6 * day, now_ms + day + 7 };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_summarize(&w, OC_PROTOCOL_VERSION, &q3) == OC_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        CHECK(WAIT_UNTIL(__atomic_load_n(&stub.calls, __ATOMIC_RELAXED) != c0));
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_summarize(&w, OC_PROTOCOL_VERSION, &q4) == OC_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        int waiting = 0;
        for (int i = 0; i < 100 && !waiting; i++) {
            oc_header hdr;
            oc_rbuf p;
            if (read_frame(&a2, &hdr, &p) != 0) break;
            oc_summary_queued qq;
            if (hdr.msg_type == OC_MSG_SUMMARY_QUEUED && oc_decode_summary_queued(&p, &qq) == OC_OK && qq.req_id == 61)
                waiting = qq.position == 1;
        }
        CHECK(waiting);
        for (uint32_t k = 61; k >= 60; k--) {
            oc_summary_req cr = { k };
            oc_wbuf_init(&w, buf, sizeof buf);
            CHECK(oc_encode_summary_req(&w, OC_PROTOCOL_VERSION, OC_MSG_SUMMARY_CANCEL, &cr) == OC_OK);
            CHECK(send_frame(&a2, buf, w.len) == 0);
            int cancelled = 0;
            for (int i = 0; i < 100 && !cancelled; i++) {
                oc_header hdr;
                oc_rbuf p;
                if (read_frame(&a2, &hdr, &p) != 0) break;
                if (hdr.msg_type == OC_MSG_SUMMARY && oc_decode_summary(&p, &sm) == OC_OK && sm.req_id == k)
                    cancelled = sm.status == OC_SUM_CANCELLED ? 1 : -1;
            }
            CHECK(cancelled == 1);
        }
        /* The running one stops at its next pause, though the model still
         * holds; let go, the worker moves on, as a fresh request answered shows,
         * and what was cancelled left no notice (below). */
        __atomic_store_n(&stub.hold, 0, __ATOMIC_RELEASE);
        CHECK(summarize_await(&a2, 62, OC_SUM_TODAY, &sm, body, sizeof body) == 0 && sm.status == OC_SUM_OK);
        /* A summary given live is marked seen by a write of its own, after the
         * SUMMARY is sent: waited for, not raced. */
        int left = -1, notices = -1, unseen = -1;
        CHECK(WAIT_UNTIL((sum_counts(&left, &notices, &unseen), unseen == 0)));
        CHECK(left == 0);          /* cancelled: out of the queue */
        CHECK(unseen == 0);        /* opened, dismissed, or given to whoever watched */
        CHECK(notices >= 2);       /* and nothing for what was cancelled */
        client_close(&a2);
    }

    /* A channel the reader cannot read is refused. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_summarize no = { 10, 999999, OC_SUM_WEEK, 0, 0 };
    CHECK(oc_encode_summarize(&w, OC_PROTOCOL_VERSION, &no) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int refused = 0;
    for (int i = 0; i < 50 && !refused; i++) {
        oc_header hdr;
        oc_rbuf p;
        if (read_frame(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type == OC_MSG_SUMMARY && oc_decode_summary(&p, &sm) == OC_OK && sm.req_id == 10)
            refused = sm.status == OC_SUM_FORBIDDEN ? 1 : -1;
    }
    CHECK(refused == 1);

    /* Without the worker: no capability, and SUMMARIZE is unavailable. */
    oc_netloop_set_summary(NULL);
    CHECK(summarize_await(&a, 11, OC_SUM_WEEK, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OC_SUM_UNAVAILABLE);
    client_close(&a);
    CHECK(client_open(&a, port, pin2) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_summarize == 0);
    client_close(&a);

    /* While summaries come up: offered, and a request waits in the queue for
     * the worker, which makes it once they are on. */
    oc_netloop_summary_starting();
    CHECK(client_open(&a, port, pin2) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_summarize == 1);
    oc_netloop_set_summary(wk);
    CHECK(summarize_await(&a, 12, OC_SUM_DAILY, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OC_SUM_OK);
    /* If they fail to come up, what waited is told so, and they are no longer
     * offered. */
    oc_sum_worker_stop(wk);
    wk = NULL;
    oc_netloop_set_summary(NULL);
    oc_netloop_summary_starting();
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_summarize wait = { 13, OC_DEFAULT_CHANNEL, OC_SUM_UNREAD, 0, 0 };
    CHECK(oc_encode_summarize(&w, OC_PROTOCOL_VERSION, &wait) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int queued = 0;
    for (int i = 0; i < 50 && !queued; i++) {
        oc_header hdr;
        oc_rbuf p;
        oc_summary_queued qq;
        if (read_frame(&a, &hdr, &p) != 0) break;
        queued = hdr.msg_type == OC_MSG_SUMMARY_QUEUED && oc_decode_summary_queued(&p, &qq) == OC_OK && qq.req_id == 13;
    }
    CHECK(queued);
    oc_netloop_summary_failed();
    int told = 0;
    for (int i = 0; i < 50 && !told; i++) {
        oc_header hdr;
        oc_rbuf p;
        if (read_frame(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type == OC_MSG_SUMMARY && oc_decode_summary(&p, &sm) == OC_OK && sm.req_id == 13)
            told = sm.status == OC_SUM_UNAVAILABLE ? 1 : -1;
    }
    CHECK(told == 1);
    client_close(&a);
    CHECK(client_open(&a, port, pin2) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_summarize == 0);
    client_close(&a);

    stop_loop(&arg2, th2);
    if (wk) oc_sum_worker_stop(wk);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    db_unlink("itest_sum.db");
}

/* One POST of `body` to /enroll-proof over a non-oc/1 connection; the answer
 * whole into `resp`. */
static void proof_post(int port, const uint8_t *pin, const char *body, char *resp, size_t cap) {
    client h;
    resp[0] = '\0';
    CHECK(http_client_open(&h, port, pin) == 0);
    char req[512];
    int rn = snprintf(req, sizeof req,
        "POST /enroll-proof HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(body), body);
    CHECK(write_all(&h.conn, (const uint8_t *)req, (size_t)rn) == 0);
    http_read_response(&h, resp, cap);
    client_close(&h);
}

/* Central's check of the address a workspace reported (AUTH.md §3.6): refused
 * until the binding is active, then the nonce is signed with the enrollment key
 * under the address proof's prefix -- verified here as central verifies it -- and
 * a nonce of any other shape is refused. */
static void test_address_proof_route(int port, const uint8_t *pin) {
    const char *nonce = "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8";
    char body[128], resp[2048];
    snprintf(body, sizeof body, "{\"nonce\":\"%s\"}", nonce);

    oc_netloop_set_enrollment(NULL, NULL);
    proof_post(port, pin, body, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 404", 12) == 0);

    static char pk[1024], aud[128];
    CHECK(oc_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    oc_netloop_set_enrollment(aud, pk);

    proof_post(port, pin, body, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 200", 12) == 0);
    const char *json = strstr(resp, "\r\n\r\n");
    char sig_b64[256] = "";
    if (json) {
        oc_json d;
        if (oc_json_parse(&d, json + 4, strlen(json + 4)) == 0) {
            CHECK(oc_json_get_str(&d, 0, "signature", sig_b64, sizeof sig_b64) == 0);
            oc_json_free(&d);
        }
    }
    CHECK(sig_b64[0] != '\0');

    mbedtls_entropy_context ent; mbedtls_ctr_drbg_context rng; mbedtls_pk_context key;
    mbedtls_entropy_init(&ent); mbedtls_ctr_drbg_init(&rng); mbedtls_pk_init(&key);
    CHECK(mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &ent, (const unsigned char *)"proof", 5) == 0);
    CHECK(mbedtls_pk_parse_key(&key, (const unsigned char *)pk, strlen(pk) + 1, NULL, 0,
                               mbedtls_ctr_drbg_random, &rng) == 0);
    uint8_t sig[128]; size_t siglen = 0;
    CHECK(mbedtls_base64_decode(sig, sizeof sig, &siglen, (const unsigned char *)sig_b64, strlen(sig_b64)) == 0);
    char msg[256];
    int mn = snprintf(msg, sizeof msg, "openchime-address-proof-v1|%s|%s", aud, nonce);
    uint8_t hash[32];
    mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0);
    CHECK(mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, siglen) == 0);
    mbedtls_pk_free(&key); mbedtls_ctr_drbg_free(&rng); mbedtls_entropy_free(&ent);

    proof_post(port, pin, "{\"nonce\":\"short\"}", resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 400", 12) == 0);
    proof_post(port, pin, "not json", resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 400", 12) == 0);

    oc_netloop_set_enrollment(NULL, NULL);
}

/* Incoming webhooks over the wire (REQ-170, ARCH-32/54): a client mints a
 * per-channel token; a separate non-oc/1 (HTTP) TLS connection POSTs JSON to
 * /webhook/<token>; the channel member receives the message as a BROADCAST and
 * the sender gets 200. An unknown token gets 404. */
/* Agents over the wire (docs/details/MCP.md §3.1, §6): an owner makes one and
 * gets its token once; every roster learns it, marked; a member cannot make
 * one or put one in a channel; an owner puts it in a channel and the members'
 * list shows it there; tokens are minted, listed without themselves and
 * revoked; removing the agent takes it out of the channel. */
static int members_include(client *c, uint64_t channel, uint64_t user) {
    uint8_t buf[64]; oc_wbuf w; oc_header hdr; oc_rbuf p;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_list_members lm = { channel };
    if (oc_encode_list_members(&w, OC_PROTOCOL_VERSION, &lm) != OC_OK || send_frame(c, buf, w.len) != 0) return -1;
    int found = 0;
    for (;;) {
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OC_MSG_MEMBERS) return found;
        if (hdr.msg_type != OC_MSG_MEMBER_ENTRY) continue;
        oc_member_entry me;
        if (oc_decode_member_entry(&p, &me) == OC_OK && me.user_id == user) found = 1;
    }
}

static void test_agent_vertical(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    oc_header hdr; oc_rbuf p; uint8_t buf[512]; oc_wbuf w;

    /* A member is refused. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_agent ca = { oc_slice_str("Robo"), oc_slice_str("first"), oc_slice_str("chat:write") };
    CHECK(oc_encode_create_agent(&w, OC_PROTOCOL_VERSION, &ca) == OC_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_ERROR, &hdr, &p) == 0);
    oc_error er; CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_FORBIDDEN && !er.fatal);

    /* The owner makes it: the token to her alone, the roster row to both. */
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    oc_agent_token at; CHECK(oc_decode_agent_token(&p, &at) == OC_OK);
    uint64_t agent = at.agent_id;
    size_t pl = strlen(OC_PRINCIPAL_TOKEN_PREFIX);
    CHECK(agent && at.token.len == pl + 43 && memcmp(at.token.ptr, OC_PRINCIPAL_TOKEN_PREFIX, pl) == 0);
    for (int k = 0; k < 2; k++) {
        client *c = k ? &b : &a;
        CHECK(read_type(c, OC_MSG_USER_LIST, &hdr, &p) == 0);
        oc_user_list_entry ue[4]; uint16_t n = 0;
        CHECK(oc_decode_user_list(&p, ue, 4, &n) == OC_OK && n == 1 && ue[0].user_id == agent &&
              (ue[0].flags & OC_USER_AGENT));
    }

    /* Another token; the list shows two, without either token. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_mint_agent_token mt = { agent, oc_slice_str("laptop"), oc_slice_str("im:history") };
    CHECK(oc_encode_mint_agent_token(&w, OC_PROTOCOL_VERSION, &mt) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    oc_agent_token at2; CHECK(oc_decode_agent_token(&p, &at2) == OC_OK && at2.agent_id == agent);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_list_agent_tokens lt = { agent };
    CHECK(oc_encode_list_agent_tokens(&w, OC_PROTOCOL_VERSION, &lt) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_AGENT_TOKEN_LIST, &hdr, &p) == 0);
    {
        oc_agent_token_entry te[4]; uint16_t n = 0; uint64_t aid = 0;
        CHECK(oc_decode_agent_token_list(&p, &aid, te, 4, &n) == OC_OK && aid == agent && n == 2);
        CHECK(te[0].created_by == ua && te[1].token_id == at2.token_id);
    }
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_revoke_agent_token rt = { agent, at2.token_id };
    CHECK(oc_encode_revoke_agent_token(&w, OC_PROTOCOL_VERSION, &rt) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_AGENT_TOKEN_LIST, &hdr, &p) == 0);
    {
        oc_agent_token_entry te[4]; uint16_t n = 0; uint64_t aid = 0;
        CHECK(oc_decode_agent_token_list(&p, &aid, te, 4, &n) == OC_OK && n == 1);
    }

    /* Into the general channel: a member may not put it there; the owner may,
     * and the members' list then has it. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_channel_member_op inv = { OC_DEFAULT_CHANNEL, agent };
    CHECK(oc_encode_invite_to_channel(&w, OC_PROTOCOL_VERSION, &inv) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_ERROR, &hdr, &p) == 0);
    CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_FORBIDDEN);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    CHECK(members_include(&b, OC_DEFAULT_CHANNEL, agent) == 1);

    /* Removed: everyone hears it, and it is no longer in the channel. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_remove_agent ra = { agent };
    CHECK(oc_encode_remove_agent(&w, OC_PROTOCOL_VERSION, &ra) == OC_OK && send_frame(&a, buf, w.len) == 0);
    for (int k = 0; k < 2; k++) {
        client *c = k ? &b : &a;
        CHECK(read_type(c, OC_MSG_USER_UPDATED, &hdr, &p) == 0);
        oc_user_updated uu; CHECK(oc_decode_user_updated(&p, &uu) == OC_OK && uu.user_id == agent && uu.disabled);
    }
    CHECK(members_include(&b, OC_DEFAULT_CHANNEL, agent) == 0);
    client_close(&a);
    client_close(&b);
}

/* The MCP endpoint over the wire (docs/details/MCP.md): off, /mcp is not there;
 * on, discovery needs no token, everything else a valid agent token (401 with
 * a challenge otherwise); tools/list's channel enum is the agent's channels;
 * read_history pages back by cursor; search finds; a post reaches a member as a
 * BROADCAST from the agent, and the same key posts once; a channel the agent is
 * not in and a missing scope are tool errors; every tool call is one audit row. */
#define MCP_V "2026-07-28"

/* One request to /mcp: the status, with the answer's body in `out`. */
static int mcp_call(int port, const uint8_t *pin, const char *verb, const char *token, const char *method,
                    const char *name, const char *params, char *out, size_t cap) {
    client h;
    if (http_client_open(&h, port, pin) != 0) return -1;
    char body[2048], req[4096], auth[160] = "", mh[96] = "", nh[96] = "";
    int bn = snprintf(body, sizeof body,
                      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\",\"params\":{%s%s\"_meta\":"
                      "{\"io.modelcontextprotocol/protocolVersion\":\"" MCP_V "\"}}}",
                      method ? method : "", params ? params : "", params && params[0] ? "," : "");
    if (token) snprintf(auth, sizeof auth, "Authorization: Bearer %s\r\n", token);
    if (method) snprintf(mh, sizeof mh, "Mcp-Method: %s\r\n", method);
    if (name) snprintf(nh, sizeof nh, "Mcp-Name: %s\r\n", name);
    int rn = snprintf(req, sizeof req,
                      "%s /mcp HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nMCP-Protocol-Version: " MCP_V
                      "\r\n%s%s%sContent-Length: %d\r\nConnection: close\r\n\r\n%s",
                      verb, auth, mh, nh, strcmp(verb, "POST") ? 0 : bn, strcmp(verb, "POST") ? "" : body);
    int st = -1;
    if (write_all(&h.conn, (const uint8_t *)req, (size_t)rn) == 0) {
        http_read_response(&h, out, cap);
        if (strncmp(out, "HTTP/1.1 ", 9) == 0) st = atoi(out + 9);
    }
    client_close(&h);
    return st;
}

static void test_mcp_off(int port, const uint8_t *pin) {
    char resp[4096];
    CHECK(mcp_call(port, pin, "POST", NULL, "server/discover", NULL, "", resp, sizeof resp) == 404);
}

static int64_t mcp_scalar(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

/* alice sends `text` to channel 1 over her socket; the message's id. */
static uint64_t mcp_seed(client *a, const char *text, uint8_t tag) {
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = OC_DEFAULT_CHANNEL; memset(s.idem, tag, OC_IDEM_SIZE);
    s.body = oc_slice_str(text);
    if (oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) != OC_OK || send_frame(a, buf, w.len) != 0) return 0;
    oc_header hdr; oc_rbuf p;
    if (read_type(a, OC_MSG_SEND_ACK, &hdr, &p) != 0) return 0;
    oc_send_ack ack;
    if (oc_decode_send_ack(&p, &ack) != OC_OK) return 0;
    if (read_type(a, OC_MSG_BROADCAST, &hdr, &p) != 0) return 0;
    return ack.message_id;
}

static void test_mcp_wire(void) {
    setenv("OPENCHIME_MCP", "on", 1);
    /* A refill of one a minute: within this test the budget is spent by count
     * alone, never earned back by how long it takes. */
    setenv("OPENCHIME_MCP_CALLS_PER_MINUTE", "1", 1);
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_mcp.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_mcp.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);
    CHECK(dbw2 != NULL);
    if (!dbw2) { unsetenv("OPENCHIME_MCP"); unsetenv("OPENCHIME_MCP_CALLS_PER_MINUTE"); return; }
    CHECK(oc_dbwriter_register_local(dbw2, "alice", "pw-alice", OC_ROLE_OWNER, 2048) != 0);
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);
    char resp[65536];

    /* Discovery asks no token; a GET is not served; no token or a wrong one is
     * challenged. */
    CHECK(mcp_call(port, pin2, "POST", NULL, "server/discover", NULL, "", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"supportedVersions\":[\"" MCP_V "\"]") != NULL);
    CHECK(mcp_call(port, pin2, "GET", NULL, NULL, NULL, NULL, resp, sizeof resp) == 405);
    CHECK(mcp_call(port, pin2, "DELETE", NULL, NULL, NULL, NULL, resp, sizeof resp) == 405);
    /* The earlier era's handshake is refused with the revision this speaks. */
    CHECK(mcp_call(port, pin2, "POST", NULL, "initialize", NULL, "", resp, sizeof resp) == 400);
    CHECK(strstr(resp, "UnsupportedProtocolVersionError") && strstr(resp, "\"" MCP_V "\""));
    {   /* A body over the route's limit is refused before it is read. */
        client h;
        CHECK(http_client_open(&h, port, pin2) == 0);
        const char *big = "POST /mcp HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
                          "Content-Length: 10000000\r\nConnection: close\r\n\r\n";
        CHECK(write_all(&h.conn, (const uint8_t *)big, strlen(big)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 413", 12) == 0);
        client_close(&h);
    }
    CHECK(mcp_call(port, pin2, "POST", NULL, "tools/list", NULL, "", resp, sizeof resp) == 401);
    CHECK(strstr(resp, "WWW-Authenticate: Bearer") != NULL);   /* contract: the challenge RFC 6750 names */
    CHECK(mcp_call(port, pin2, "POST", "ocpt_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "tools/list", NULL, "",
                   resp, sizeof resp) == 401);

    /* An agent with two tokens: one reads and posts, one only posts; in the
     * general channel; and a private channel it is not in. */
    client a;
    CHECK(client_open(&a, port, pin2) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    oc_header hdr; oc_rbuf p; uint8_t buf[512]; oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_agent ca = { oc_slice_str("Robo"), oc_slice_str("ci"), oc_slice_str("chat:write channels:history groups:history") };
    CHECK(oc_encode_create_agent(&w, OC_PROTOCOL_VERSION, &ca) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    oc_agent_token at; CHECK(oc_decode_agent_token(&p, &at) == OC_OK);
    uint64_t agent = at.agent_id;
    char tok[96] = "", tok2[96] = "";
    if (at.token.len < sizeof tok) { memcpy(tok, at.token.ptr, at.token.len); tok[at.token.len] = '\0'; }
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_mint_agent_token mt = { agent, oc_slice_str("poster"), oc_slice_str("chat:write") };
    CHECK(oc_encode_mint_agent_token(&w, OC_PROTOCOL_VERSION, &mt) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    oc_agent_token at2; CHECK(oc_decode_agent_token(&p, &at2) == OC_OK);
    if (at2.token.len < sizeof tok2) { memcpy(tok2, at2.token.ptr, at2.token.len); tok2[at2.token.len] = '\0'; }
    char tok3[96] = "";
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_mint_agent_token mt3 = { agent, oc_slice_str("burst"), oc_slice_str("channels:history") };
    CHECK(oc_encode_mint_agent_token(&w, OC_PROTOCOL_VERSION, &mt3) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    oc_agent_token at3; CHECK(oc_decode_agent_token(&p, &at3) == OC_OK);
    if (at3.token.len < sizeof tok3) { memcpy(tok3, at3.token.ptr, at3.token.len); tok3[at3.token.len] = '\0'; }
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_channel_member_op inv = { OC_DEFAULT_CHANNEL, agent };
    CHECK(oc_encode_invite_to_channel(&w, OC_PROTOCOL_VERSION, &inv) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_channel cch = { oc_slice_str("mcp-secret"), 0 };
    CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cch) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    static oc_channel_info info;
    CHECK(oc_decode_channel_info(&p, &info) == OC_OK);
    uint64_t secret = info.channel_id;

    /* Three messages to page through and search. */
    uint64_t m1 = mcp_seed(&a, "alpha deploy started", 0x41);
    uint64_t m2 = mcp_seed(&a, "beta checks green", 0x42);
    uint64_t m3 = mcp_seed(&a, "gamma deploy finished", 0x43);
    CHECK(m1 && m2 && m3 && m1 < m2 && m2 < m3);

    /* tools/list: the three tools, the enum the agent's channels only. */
    CHECK(mcp_call(port, pin2, "POST", tok, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"read_history\"") && strstr(resp, "\"search\"") && strstr(resp, "\"post\""));
    CHECK(strstr(resp, "\"enum\":[\"#") != NULL && strstr(resp, "mcp-secret") == NULL);
    CHECK(strstr(resp, "\"cacheScope\":\"private\"") != NULL);

    /* read_history: the newest two, then the one before by the cursor. */
    char args[512], want[64];
    CHECK(mcp_call(port, pin2, "POST", tok, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":1,\"limit\":2}", resp, sizeof resp) == 200);
    snprintf(want, sizeof want, "\"older\":%llu", (unsigned long long)m2);
    CHECK(strstr(resp, "\"isError\":false") && strstr(resp, "gamma deploy finished") && strstr(resp, want) &&
          !strstr(resp, "alpha deploy started"));
    snprintf(args, sizeof args, "\"name\":\"read_history\",\"arguments\":{\"channel\":1,\"limit\":2,\"before\":%llu}",
             (unsigned long long)m2);
    CHECK(mcp_call(port, pin2, "POST", tok, "tools/call", "read_history", args, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "alpha deploy started") && !strstr(resp, "beta checks green") && !strstr(resp, "\"older\""));

    /* search: both deploys, by their excerpts. */
    CHECK(mcp_call(port, pin2, "POST", tok, "tools/call", "search",
                   "\"name\":\"search\",\"arguments\":{\"query\":\"deploy\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"excerpt\"") && strstr(resp, "alpha deploy started") && strstr(resp, "gamma deploy finished") &&
          !strstr(resp, "beta checks green"));

    /* post: alice receives it as a BROADCAST from the agent; the same key
     * again posts nothing new and answers the same id. */
    const char *pa = "\"name\":\"post\",\"arguments\":{\"channel\":1,\"text\":\"hello from robo\",\"key\":\"k-1\"}";
    CHECK(mcp_call(port, pin2, "POST", tok2, "tools/call", "post", pa, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"isError\":false") != NULL);
    char first_id[64] = "";
    const char *idp = strstr(resp, "\\\"id\\\":");
    if (idp) snprintf(first_id, sizeof first_id, "%.20s", idp);
    CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0);
    oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    CHECK(bc.author_id == agent && bc.channel_id == OC_DEFAULT_CHANNEL && bc.body.len == 15);
    CHECK(mcp_call(port, pin2, "POST", tok2, "tools/call", "post", pa, resp, sizeof resp) == 200);
    CHECK(first_id[0] && strstr(resp, first_id) != NULL);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open_v2(tpath("itest_mcp.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE author_id=%llu;", (unsigned long long)agent);
    CHECK(mcp_scalar(db, q) == 1);

    /* A reply in a thread: the thread's first message counts it, and `thread`
     * reads the replies alone. */
    snprintf(args, sizeof args, "\"name\":\"post\",\"arguments\":{\"channel\":1,\"thread\":%llu,\"text\":\"on it\"}",
             (unsigned long long)m1);
    CHECK(mcp_call(port, pin2, "POST", tok2, "tools/call", "post", args, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"isError\":false") != NULL);
    CHECK(mcp_call(port, pin2, "POST", tok, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":1}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"replies\":1") != NULL && strstr(resp, "on it") == NULL);
    snprintf(args, sizeof args, "\"name\":\"read_history\",\"arguments\":{\"channel\":1,\"thread\":%llu}",
             (unsigned long long)m1);
    CHECK(mcp_call(port, pin2, "POST", tok, "tools/call", "read_history", args, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "on it") != NULL && strstr(resp, "gamma deploy finished") == NULL);

    /* Refused as tool errors: a channel it is not in, said as if it did not
     * exist; and a token without the scope to read. */
    snprintf(args, sizeof args, "\"name\":\"read_history\",\"arguments\":{\"channel\":%llu}", (unsigned long long)secret);
    CHECK(mcp_call(port, pin2, "POST", tok, "tools/call", "read_history", args, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"isError\":true") && strstr(resp, "no such conversation"));   /* contract: the same words whether it exists or not */
    CHECK(mcp_call(port, pin2, "POST", tok, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":\"#nope\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "no such conversation") != NULL);   /* contract: the same words whether it exists or not */
    CHECK(mcp_call(port, pin2, "POST", tok2, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":1}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"isError\":true") && strstr(resp, "channels:history"));

    /* One audit row a tool call: four reads, a search, three posts, three
     * refusals; none of it text, a query or a token. */
    CHECK(WAIT_UNTIL(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5;") == 11));
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND (detail LIKE '%deploy%' OR detail LIKE '%hello%'"
                         " OR detail LIKE '%ocpt_%');") == 0);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action='mcp.post' AND detail LIKE 'token=poster %';") == 3);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=3 AND action='mcp.auth_failed';") == 1);

    /* The budget, by count: a burst of 20 holds six searches of three; the
     * seventh is 429 with Retry-After before anything is read, and is still a
     * row, refused, holding no query. */
    const char *sq = "\"name\":\"search\",\"arguments\":{\"query\":\"zebra\"}";
    for (int i = 0; i < 6; i++)
        CHECK(mcp_call(port, pin2, "POST", tok3, "tools/call", "search", sq, resp, sizeof resp) == 200);
    CHECK(mcp_call(port, pin2, "POST", tok3, "tools/call", "search", sq, resp, sizeof resp) == 429);
    CHECK(strstr(resp, "Retry-After: ") != NULL);   /* contract: the header RFC 9110 names */
    CHECK(WAIT_UNTIL(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action='mcp.search'"
                                    " AND outcome=0 AND detail='token=burst over the limit';") == 1));
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action='mcp.search' AND outcome=1"
                         " AND detail LIKE 'token=burst %';") == 6);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND detail LIKE '%zebra%';") == 0);

    /* Refused tokens count against the source (REQ-191): after twenty, the
     * next request is refused as rate-limited, a valid token or not, without a
     * lookup or a row of its own. */
    for (int i = 0; i < 20; i++)
        CHECK(mcp_call(port, pin2, "POST", "ocpt_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "tools/list", NULL, "",
                       resp, sizeof resp) == 401);
    CHECK(WAIT_UNTIL(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=3 AND action='mcp.auth_failed';") == 21));
    CHECK(mcp_call(port, pin2, "POST", tok, "tools/list", NULL, "", resp, sizeof resp) == 429);
    CHECK(mcp_call(port, pin2, "POST", "ocpt_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "tools/list", NULL, "",
                   resp, sizeof resp) == 429);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=3 AND action='mcp.auth_failed';") == 21);
    sqlite3_close(db);

    client_close(&a);
    stop_loop(&arg2, th2);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    unsetenv("OPENCHIME_MCP");
    unsetenv("OPENCHIME_MCP_CALLS_PER_MINUTE");
    db_unlink("itest_mcp.db");
}

/* A person's AI client over the wire (AUTH.md §8.13): the metadata documents
 * and /mcp's challenge; a registration and a metadata document served from a
 * loopback server; the authorize page, the approval in the app by its code,
 * the redirect, the code exchanged once; /mcp as the person -- their DM read,
 * an encrypted DM not listed, a post carrying "via" to another member; refresh
 * rotating; an expired token, a connection past its lifetime, a revoked one and
 * a removed person refused; the lists, one's own and an owner's; and the
 * setting off and on again. */
#define OA_CH  "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM"   /* RFC 7636 appendix B */
#define OA_VER "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"
#define OA_CB  "http%3A%2F%2F127.0.0.1%3A4000%2Fcb"
#define OA_RES "https%3A%2F%2Fx%2Fmcp"

/* One HTTP request to the daemon (Host: x): its status, the answer in `out`. */
static int oa_http(int port, const uint8_t *pin, const char *verb, const char *path, const char *ctype, const char *body,
                   char *out, size_t cap) {
    client h;
    if (http_client_open(&h, port, pin) != 0) return -1;
    char req[4096], ct[96] = "";
    if (ctype) snprintf(ct, sizeof ct, "Content-Type: %s\r\n", ctype);
    int rn = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: x\r\n%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      verb, path, ct, body ? strlen(body) : 0, body ? body : "");
    int st = -1;
    out[0] = '\0';
    if (rn > 0 && (size_t)rn < sizeof req && write_all(&h.conn, (const uint8_t *)req, (size_t)rn) == 0) {
        http_read_response(&h, out, cap);
        if (strncmp(out, "HTTP/1.1 ", 9) == 0) st = atoi(out + 9);
    }
    client_close(&h);
    return st;
}

/* The value after `key` in `s`, up to any of `stop`. */
static void oa_take(const char *s, const char *key, const char *stop, char *out, size_t cap) {
    out[0] = '\0';
    const char *p = s ? strstr(s, key) : NULL;
    if (!p) return;
    p += strlen(key);
    size_t n = strcspn(p, stop);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
}

static void oa_pct(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < cap; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~') out[o++] = (char)*p;
        else o += (size_t)snprintf(out + o, cap - o, "%%%02X", *p);
    }
    out[o] = '\0';
}

/* The authorize page for `client_id`: 200 with its handle and code, or the status. */
static int oa_authorize(int port, const uint8_t *pin, const char *client_id, char *request, char *code, char *page, size_t cap) {
    char id[600], path[1200];
    oa_pct(client_id, id, sizeof id);
    snprintf(path, sizeof path, "/oauth/authorize?response_type=code&client_id=%s&redirect_uri=%s"
             "&code_challenge=" OA_CH "&code_challenge_method=S256&state=st%%2042&resource=%s", id, OA_CB, OA_RES);
    int st = oa_http(port, pin, "GET", path, NULL, NULL, page, cap);
    oa_take(page, "request=", "&\"", request, 64);
    oa_take(page, ";code=", "&\"", code, 16);
    return st;
}

/* The person signed in on `pc` approves `code` for `days`. 0, or the ERROR's code. */
static int oa_approve(client *pc, const char *code, int approve, uint32_t days) {
    uint8_t buf[256]; oc_wbuf w; oc_header hdr; oc_rbuf p;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_connection_code cc = { oc_slice_str(code) };
    if (oc_encode_connection_code(&w, OC_PROTOCOL_VERSION, &cc) != OC_OK || send_frame(pc, buf, w.len) != 0) return -1;
    for (int i = 0; i < 64; i++) {
        if (read_frame_raw(pc, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OC_MSG_ERROR) { oc_error e; return oc_decode_error(&p, &e) == OC_OK ? e.code : -1; }
        if (hdr.msg_type == OC_MSG_CONNECTION_REQUEST) break;
    }
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_connection_decide cd = { oc_slice_str(code), (uint8_t)approve, days };
    if (oc_encode_connection_decide(&w, OC_PROTOCOL_VERSION, &cd) != OC_OK || send_frame(pc, buf, w.len) != 0) return -1;
    return read_type(pc, OC_MSG_CONNECTION_DECIDED, &hdr, &p);
}

/* Exchange an authorization code: the status, the tokens into `access`/`refresh`. */
static int oa_token(int port, const uint8_t *pin, const char *form, char *access, char *refresh) {
    char resp[4096];
    int st = oa_http(port, pin, "POST", "/oauth/token", "application/x-www-form-urlencoded", form, resp, sizeof resp);
    if (access) oa_take(resp, "\"access_token\":\"", "\"", access, 64);
    if (refresh) oa_take(resp, "\"refresh_token\":\"", "\"", refresh, 64);
    return st;
}

/* A whole connection, for the person on `pc`: 0 with its tokens. */
static int oa_connect(int port, const uint8_t *pin, client *pc, const char *client_id, uint32_t days, char *access, char *refresh) {
    char request[64], code[16], page[8192], path[300], resp[4096], loc[600], authcode[64], form[1200], id[600];
    if (oa_authorize(port, pin, client_id, request, code, page, sizeof page) != 200 || !code[0]) return -1;
    if (oa_approve(pc, code, 1, days) != 0) return -1;
    snprintf(path, sizeof path, "/oauth/authorize?request=%s&code=%s", request, code);
    if (oa_http(port, pin, "GET", path, NULL, NULL, resp, sizeof resp) != 302) return -1;
    oa_take(resp, "Location: ", "\r", loc, sizeof loc);
    oa_take(loc, "code=", "&", authcode, sizeof authcode);
    oa_pct(client_id, id, sizeof id);
    snprintf(form, sizeof form, "grant_type=authorization_code&code=%s&code_verifier=" OA_VER "&redirect_uri=%s"
             "&client_id=%s&resource=%s", authcode, OA_CB, id, OA_RES);
    return oa_token(port, pin, form, access, refresh) == 200 && access[0] && refresh[0] ? 0 : -1;
}

/* A loopback server for one client metadata document. */
typedef struct { int lfd, port, stop; char doc[600]; } oa_docsrv;

static void *oa_doc_thread(void *arg) {
    oa_docsrv *d = arg;
    while (!__atomic_load_n(&d->stop, __ATOMIC_ACQUIRE)) {
        struct pollfd pf = { d->lfd, POLLIN, 0 };
        if (poll(&pf, 1, 100) <= 0) continue;
        int fd = accept(d->lfd, NULL, NULL);
        if (fd < 0) continue;
        char req[2048] = "";
        (void)oc_test_read_request(fd, req, sizeof req);
        idp_reply(fd, 200, "application/json", d->doc);
        close(fd);
    }
    return NULL;
}

static void test_oauth_wire(void) {
    setenv("OPENCHIME_MCP", "on", 1);
    unsetenv("OPENCHIME_MCP_CONNECTIONS");
    char cfgerr[256];
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
    oc_netloop_set_oauth_test_documents(1);
    oc_tls_server srv;
    CHECK(oc_tls_server_init(&srv, NULL, NULL) == 0);
    uint8_t pin[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv, pin) == 0);
    db_unlink("itest_oauth.db");
    oc_dbwriter *dbw = oc_dbwriter_start(tpath("itest_oauth.db"));
    if (dbw) oc_dbwriter_set_pw_mem(dbw, 2048);
    CHECK(dbw != NULL);
    if (!dbw) { unsetenv("OPENCHIME_MCP"); return; }
    CHECK(oc_dbwriter_register_local(dbw, "alice", "pw-alice", OC_ROLE_OWNER, 2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw, "bob", "pw-bob", OC_ROLE_MEMBER, 2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw, "carol", "pw-carol", OC_ROLE_MEMBER, 2048) != 0);
    struct loop_arg arg;
    pthread_t th;
    int port = start_loop(&arg, &th, &srv, dbw, 0);
    CHECK(port != 0);
    static char resp[65536];
    char access[64] = "", refresh[64] = "";

    /* The documents, and the challenge that points to them. */
    CHECK(oa_http(port, pin, "GET", "/.well-known/oauth-protected-resource", NULL, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"resource\":\"https://x/mcp\"") && strstr(resp, "\"authorization_servers\":[\"https://x\"]"));   /* contract: RFC 9728 */
    CHECK(oa_http(port, pin, "GET", "/.well-known/oauth-protected-resource/mcp", NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oa_http(port, pin, "GET", "/.well-known/oauth-authorization-server", NULL, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"issuer\":\"https://x\"") && strstr(resp, "\"code_challenge_methods_supported\":[\"S256\"]") &&
          strstr(resp, "\"token_endpoint\":\"https://x/oauth/token\"") &&
          strstr(resp, "\"client_id_metadata_document_supported\":true"));   /* contract: RFC 8414 and the MCP revision */
    CHECK(mcp_call(port, pin, "POST", NULL, "tools/list", NULL, "", resp, sizeof resp) == 401);
    CHECK(strstr(resp, "WWW-Authenticate: Bearer resource_metadata=\"https://x/.well-known/oauth-protected-resource\"") != NULL);   /* contract: RFC 9728 §5.1 */

    /* A registration. */
    CHECK(oa_http(port, pin, "POST", "/oauth/register", "application/json",
                  "{\"client_name\":\"Desk AI\",\"redirect_uris\":[\"http://evil.example/cb\"]}", resp, sizeof resp) == 400);
    CHECK(oa_http(port, pin, "POST", "/oauth/register", "application/json",
                  "{\"client_name\":\"Desk AI\",\"redirect_uris\":[\"http://127.0.0.1:4000/cb\"],\"token_endpoint_auth_method\":\"none\"}",
                  resp, sizeof resp) == 201);
    char client_id[64] = "";
    oa_take(resp, "\"client_id\":\"", "\"", client_id, sizeof client_id);
    CHECK(strncmp(client_id, "occl_", 5) == 0);

    /* The page refuses what is wrong in place, never redirecting. */
    CHECK(oa_http(port, pin, "GET", "/oauth/authorize?response_type=code&client_id=occl_x&redirect_uri=" OA_CB
                  "&code_challenge=" OA_CH "&code_challenge_method=S256&state=s&resource=https%3A%2F%2Felsewhere%2Fmcp",
                  NULL, NULL, resp, sizeof resp) == 400);
    CHECK(strstr(resp, "Location:") == NULL && strstr(resp, "<script") == NULL);
    CHECK(oa_http(port, pin, "GET", "/oauth/authorize?response_type=code&client_id=occl_nobody&redirect_uri=" OA_CB
                  "&code_challenge=" OA_CH "&code_challenge_method=S256&state=s&resource=" OA_RES,
                  NULL, NULL, resp, sizeof resp) == 400);
    CHECK(strstr(resp, "Location:") == NULL);

    /* bob, alice and carol signed in; alice and bob share a DM; bob and carol an encrypted one. */
    client a, b, cc;
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(client_open(&cc, port, pin) == 0 && do_handshake(&cc) == 0 && do_auth(&cc, "carol", "pw-carol", &uc) == 0);
    uint8_t buf[512]; oc_wbuf w; oc_header hdr; oc_rbuf p;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_open_dm od = { ub };
    CHECK(oc_encode_open_dm(&w, OC_PROTOCOL_VERSION, &od) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    oc_channel_info ci; CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
    uint64_t dm = ci.channel_id;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = dm; memset(s.idem, 0x61, OC_IDEM_SIZE); s.body = oc_slice_str("hi bob, from alice");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open_v2(tpath("itest_oauth.db"), &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char q[400];
    snprintf(q, sizeof q, "INSERT INTO channels(id,kind,is_public,created_at_ms,dm_key,e2e) VALUES(9301,'dm',0,1,'e2e-test',1);"
             "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(9301,%llu,1),(9301,%llu,1);",
             (unsigned long long)ub, (unsigned long long)uc);
    CHECK(sqlite3_exec(db, q, NULL, NULL, NULL) == SQLITE_OK);

    /* The flow: the page names the client and a code; bob approves it in the
     * app; the page sends him back with a code and the state; it is exchanged once. */
    char request[64], code[16], page[8192];
    CHECK(oa_authorize(port, pin, client_id, request, code, page, sizeof page) == 200);
    CHECK(strstr(page, "Desk AI") && strlen(code) == 8 && strncmp(request, "ocrq_", 5) == 0);
    CHECK(strstr(page, "http-equiv=\"refresh\" content=\"3;") && !strstr(page, "<script") && !strstr(page, "<form"));   /* contract: HTML's refresh, no script, no form */
    snprintf(q, sizeof q, "/oauth/authorize?request=%s&code=%s", request, code);
    CHECK(oa_http(port, pin, "GET", q, NULL, NULL, resp, sizeof resp) == 200);   /* still waiting */
    CHECK(strstr(resp, "Desk AI") != NULL);
    CHECK(oa_approve(&b, "BBBB-BBBB", 1, 30) == OC_ERR_UNKNOWN_CODE);
    CHECK(oa_approve(&b, code, 1, 30) == 0);
    CHECK(oa_http(port, pin, "GET", q, NULL, NULL, resp, sizeof resp) == 302);
    char loc[600], authcode[64];
    oa_take(resp, "Location: ", "\r", loc, sizeof loc);
    oa_take(loc, "code=", "&", authcode, sizeof authcode);
    CHECK(strncmp(loc, "http://127.0.0.1:4000/cb?code=ocac_", 35) == 0 && strstr(loc, "&state=st%2042") &&
          strstr(loc, "&iss=https%3A%2F%2Fx"));   /* contract: RFC 6749 §4.1.2, RFC 9207 */
    char form[1200];
    snprintf(form, sizeof form, "grant_type=authorization_code&code=%s&code_verifier=" OA_VER "x&redirect_uri=%s"
             "&client_id=%s&resource=%s", authcode, OA_CB, client_id, OA_RES);
    CHECK(oa_token(port, pin, form, NULL, NULL) == 400);                          /* the wrong verifier spends it */
    snprintf(form, sizeof form, "grant_type=authorization_code&code=%s&code_verifier=" OA_VER "&redirect_uri=%s"
             "&client_id=%s&resource=%s", authcode, OA_CB, client_id, OA_RES);
    CHECK(oa_token(port, pin, form, NULL, NULL) == 400);
    CHECK(oa_connect(port, pin, &b, client_id, 30, access, refresh) == 0);
    CHECK(strncmp(access, "ocpa_", 5) == 0 && strncmp(refresh, "ocpr_", 5) == 0);   /* contract: the prefixes */

    /* As bob: his channels and his DM by the other's handle, never the encrypted DM. */
    CHECK(mcp_call(port, pin, "POST", access, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"#general\"") && strstr(resp, "\"@alice\"") && !strstr(resp, "\"@carol\""));
    CHECK(mcp_call(port, pin, "POST", access, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":\"@alice\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "hi bob, from alice") != NULL);   /* contract: the message alice sent */
    CHECK(mcp_call(port, pin, "POST", access, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":\"@carol\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "no such conversation") != NULL);   /* contract: the same words whether it exists or not */
    CHECK(mcp_call(port, pin, "POST", access, "tools/call", "post",
                   "\"name\":\"post\",\"arguments\":{\"channel\":\"@alice\",\"text\":\"drafted for bob\"}", resp, sizeof resp) == 200);
    CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0);
    oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    CHECK(bc.author_id == ub && bc.via.len == 7 && memcmp(bc.via.ptr, "Desk AI", 7) == 0);   /* contract: the approved name */
    CHECK(mcp_call(port, pin, "POST", access, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":\"@alice\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "drafted for bob") != NULL);
    CHECK(WAIT_UNTIL(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND detail LIKE 'client=Desk AI%'") >= 4));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND actor_id=%llu AND detail LIKE '%%ocp%%';", (unsigned long long)ub);
    CHECK(mcp_scalar(db, q) == 0);

    /* Refresh: a new pair; the old refresh token, once used, is refused. */
    char access2[64] = "", refresh2[64] = "";
    snprintf(form, sizeof form, "grant_type=refresh_token&refresh_token=%s&client_id=%s", refresh, client_id);
    CHECK(oa_token(port, pin, form, access2, refresh2) == 200 && access2[0] && strcmp(refresh2, refresh) != 0);
    CHECK(oa_token(port, pin, form, NULL, NULL) == 400);
    /* An access token past its hour. */
    CHECK(sqlite3_exec(db, "UPDATE mcp_access_tokens SET expires_at_ms=1;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(mcp_call(port, pin, "POST", access2, "tools/list", NULL, "", resp, sizeof resp) == 401);
    snprintf(form, sizeof form, "grant_type=refresh_token&refresh_token=%s&client_id=%s", refresh2, client_id);
    CHECK(oa_token(port, pin, form, access2, refresh2) == 200);
    CHECK(mcp_call(port, pin, "POST", access2, "tools/list", NULL, "", resp, sizeof resp) == 200);

    /* bob's list, and his revoke: the client's next request is refused. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_list_connections lc = { 0 };
    CHECK(oc_encode_list_connections(&w, OC_PROTOCOL_VERSION, &lc) == OC_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_CONNECTION_LIST, &hdr, &p) == 0);
    oc_connection_entry ents[8]; uint16_t n = 0; uint8_t all = 0;
    CHECK(oc_decode_connection_list(&p, &all, ents, 8, &n) == OC_OK && n == 1 && ents[0].user_id == ub &&
          ents[0].lifetime_days == 30 && ents[0].last_used_at_ms > 0);
    uint64_t bob_conn = n ? ents[0].connection_id : 0;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_revoke_connection rv = { bob_conn, 0 };
    CHECK(oc_encode_revoke_connection(&w, OC_PROTOCOL_VERSION, &rv) == OC_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_CONNECTION_LIST, &hdr, &p) == 0);
    CHECK(oc_decode_connection_list(&p, &all, ents, 8, &n) == OC_OK && n == 0);
    CHECK(mcp_call(port, pin, "POST", access2, "tools/list", NULL, "", resp, sizeof resp) == 401);

    /* A connection past its lifetime. */
    CHECK(oa_connect(port, pin, &b, client_id, 90, access, refresh) == 0);
    CHECK(mcp_call(port, pin, "POST", access, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(sqlite3_exec(db, "UPDATE mcp_connections SET expires_at_ms=2 WHERE lifetime_days=90;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(mcp_call(port, pin, "POST", access, "tools/list", NULL, "", resp, sizeof resp) == 401);

    /* The owner's view: everyone's; and carol, removed, is refused. A member asking for everyone's is not. */
    char caccess[64] = "", crefresh[64] = "";
    CHECK(oa_connect(port, pin, &cc, client_id, 0, caccess, crefresh) == 0);
    CHECK(mcp_call(port, pin, "POST", caccess, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(oa_connect(port, pin, &b, client_id, 365, access, refresh) == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    lc.all = 1;
    CHECK(oc_encode_list_connections(&w, OC_PROTOCOL_VERSION, &lc) == OC_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_ERROR, &hdr, &p) == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_connections(&w, OC_PROTOCOL_VERSION, &lc) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CONNECTION_LIST, &hdr, &p) == 0);
    CHECK(oc_decode_connection_list(&p, &all, ents, 8, &n) == OC_OK && all == 1 && n == 2);
    uint64_t bob365 = 0;
    for (uint16_t i = 0; i < n; i++) if (ents[i].user_id == ub) bob365 = ents[i].connection_id;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_revoke_connection rv2 = { bob365, 1 };
    CHECK(oc_encode_revoke_connection(&w, OC_PROTOCOL_VERSION, &rv2) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CONNECTION_LIST, &hdr, &p) == 0);
    CHECK(oc_decode_connection_list(&p, &all, ents, 8, &n) == OC_OK && n == 1);
    CHECK(mcp_call(port, pin, "POST", access, "tools/list", NULL, "", resp, sizeof resp) == 401);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_remove_user ru = { uc };
    CHECK(oc_encode_remove_user(&w, OC_PROTOCOL_VERSION, &ru) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(WAIT_UNTIL(mcp_call(port, pin, "POST", caccess, "tools/list", NULL, "", resp, sizeof resp) == 401));
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_revoke' AND family=1;") == 1);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_revoke' AND family=2;") == 1);

    /* A client known by its metadata document, served from a loopback server. */
    oa_docsrv ds;
    memset(&ds, 0, sizeof ds);
    ds.lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t sl = sizeof sa;
    CHECK(bind(ds.lfd, (struct sockaddr *)&sa, sizeof sa) == 0 && listen(ds.lfd, 8) == 0 &&
          getsockname(ds.lfd, (struct sockaddr *)&sa, &sl) == 0);
    ds.port = ntohs(sa.sin_port);
    char docid[96];
    snprintf(docid, sizeof docid, "http://127.0.0.1:%d/client.json", ds.port);
    snprintf(ds.doc, sizeof ds.doc, "{\"client_id\":\"%s\",\"client_name\":\"Notes Helper\",\"redirect_uris\":[\"http://127.0.0.1:4000/cb\"]}", docid);
    pthread_t dth;
    CHECK(pthread_create(&dth, NULL, oa_doc_thread, &ds) == 0);
    CHECK(oa_authorize(port, pin, docid, request, code, page, sizeof page) == 200);
    CHECK(strstr(page, "Notes Helper") != NULL && strlen(code) == 8);   /* contract: the document's own name */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM oauth_clients WHERE kind='document' AND client_id='%s';", docid);
    CHECK(mcp_scalar(db, q) == 1);
    __atomic_store_n(&ds.stop, 1, __ATOMIC_RELEASE);
    pthread_join(dth, NULL);
    close(ds.lfd);

    /* Off: the pages say so, the app is refused, and every connection is refused; on again, they work. */
    char baccess[64] = "", brefresh[64] = "";
    CHECK(oa_connect(port, pin, &b, client_id, 30, baccess, brefresh) == 0);
    setenv("OPENCHIME_MCP_CONNECTIONS", "off", 1);
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(oa_authorize(port, pin, client_id, request, code, page, sizeof page) == 403);
    CHECK(strstr(page, "AI clients are off") != NULL);   /* contract: the page's own heading */
    CHECK(oa_http(port, pin, "POST", "/oauth/register", "application/json",
                  "{\"redirect_uris\":[\"http://127.0.0.1:4000/cb\"]}", resp, sizeof resp) == 403);
    CHECK(mcp_call(port, pin, "POST", baccess, "tools/list", NULL, "", resp, sizeof resp) == 401);
    CHECK(oa_approve(&b, "BCDF-GHJK", 1, 30) == OC_ERR_CONNECTIONS_OFF);
    unsetenv("OPENCHIME_MCP_CONNECTIONS");
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(mcp_call(port, pin, "POST", baccess, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(oa_authorize(port, pin, client_id, request, code, page, sizeof page) == 200);

    sqlite3_close(db);
    client_close(&a);
    client_close(&b);
    client_close(&cc);
    stop_loop(&arg, th);
    oc_dbwriter_stop(dbw);
    oc_tls_server_free(&srv);
    oc_netloop_set_oauth_test_documents(0);
    unsetenv("OPENCHIME_MCP");
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
    db_unlink("itest_oauth.db");
}

static void test_webhook_vertical(int port, const uint8_t *pin) {
    client a;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0; CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);

    oc_header hdr; oc_rbuf p; uint8_t buf[256]; oc_wbuf w;

    /* Mint a webhook for the default channel. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_webhook cw = { OC_DEFAULT_CHANNEL, oc_slice_str("ci") };
    CHECK(oc_encode_create_webhook(&w, OC_PROTOCOL_VERSION, &cw) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_WEBHOOK_INFO);
    oc_webhook_info wi; CHECK(oc_decode_webhook_info(&p, &wi) == OC_OK);
    /* Hex, and usable in the URL as-is: /webhook/<hex-token> is what the HTTP
     * endpoint has always parsed, so handing a client raw bytes meant the value
     * it showed could never have worked. This test used to do the conversion
     * itself, which is precisely the step no real frontend performed. */
    CHECK(wi.channel_id == OC_DEFAULT_CHANNEL && wi.token.len == 64);
    char hex[65];
    memcpy(hex, wi.token.ptr, 64); hex[64] = '\0';

    /* POST to the webhook over a non-oc/1 (HTTP) connection. */
    client h;
    CHECK(http_client_open(&h, port, pin) == 0);
    const char *body = "{\"text\":\"from webhook\"}";
    char req[512];
    int rn = snprintf(req, sizeof req,
        "POST /webhook/%s HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", hex, strlen(body), body);
    CHECK(write_all(&h.conn, (const uint8_t *)req, (size_t)rn) == 0);

    /* alice (a member) receives the posted message as a BROADCAST authored by
     * the webhook's creator. */
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_BROADCAST);
    oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    CHECK(bc.channel_id == OC_DEFAULT_CHANNEL && bc.author_id == ua);
    CHECK(bc.body.len == 12 && memcmp(bc.body.ptr, "from webhook", 12) == 0);   /* contract: the test's own input, echoed */
    CHECK(bc.author_name.len == 2 && memcmp(bc.author_name.ptr, "ci", 2) == 0);  /* label override */
    CHECK(bc.broadcast_stored == 0);   /* no broadcast in it */

    /* The sender gets a 200. */
    char resp[512];
    http_read_response(&h, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 200", 12) == 0);
    client_close(&h);

    /* A webhook's post is stored without mentions, so its @channel notifies
     * nobody (REQ-221): the frame says no row was stored, live and replayed. */
    CHECK(http_client_open(&h, port, pin) == 0);
    body = "{\"text\":\"@channel deploy done\"}";
    rn = snprintf(req, sizeof req,
        "POST /webhook/%s HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", hex, strlen(body), body);
    CHECK(write_all(&h.conn, (const uint8_t *)req, (size_t)rn) == 0);
    CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0);
    CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    CHECK(bc.body.len == 20 && memcmp(bc.body.ptr, "@channel deploy done", 20) == 0);
    CHECK(bc.broadcast_stored == 0);
    uint64_t held_id = bc.message_id;
    http_read_response(&h, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 200", 12) == 0);
    client_close(&h);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_cursor cur = { OC_DEFAULT_CHANNEL, 0 };
    oc_backfill_request bq = { 1, &cur };
    CHECK(oc_encode_backfill_request(&w, OC_PROTOCOL_VERSION, &bq) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int replayed = -1;
    for (int i = 0; i < 3000; i++) {
        if (read_frame(&a, &hdr, &p) != 0) { CHECK(0 /* the connection ended */); break; }
        if (hdr.msg_type == OC_MSG_BACKFILL_DONE) break;
        if (hdr.msg_type != OC_MSG_BROADCAST) continue;
        oc_broadcast bx; CHECK(oc_decode_broadcast(&p, &bx) == OC_OK);
        if (bx.message_id == held_id) replayed = bx.broadcast_stored;
    }
    CHECK(replayed == 0);

    /* An unknown token gets a 404. */
    client h2;
    CHECK(http_client_open(&h2, port, pin) == 0);
    rn = snprintf(req, sizeof req,
        "POST /webhook/%064d HTTP/1.1\r\nHost: x\r\nContent-Type: text/plain\r\n"
        "Content-Length: 2\r\nConnection: close\r\n\r\nhi", 0);
    CHECK(write_all(&h2.conn, (const uint8_t *)req, (size_t)rn) == 0);
    http_read_response(&h2, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 404", 12) == 0);
    client_close(&h2);

    /* Management: the channel lists its webhook, then a delete removes it. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_list_webhooks lw = { OC_DEFAULT_CHANNEL };
    CHECK(oc_encode_list_webhooks(&w, OC_PROTOCOL_VERSION, &lw) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_WEBHOOK_LIST);
    oc_webhook_list_entry ents[8]; uint16_t nents = 0;
    CHECK(oc_decode_webhook_list(&p, ents, 8, &nents) == OC_OK && nents == 1);
    CHECK(ents[0].webhook_id == wi.webhook_id);
    CHECK(ents[0].label.len == 2 && memcmp(ents[0].label.ptr, "ci", 2) == 0);

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_delete_webhook dw = { wi.webhook_id };
    CHECK(oc_encode_delete_webhook(&w, OC_PROTOCOL_VERSION, &dw) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_WEBHOOK_DELETED);
    oc_webhook_deleted wdd; CHECK(oc_decode_webhook_deleted(&p, &wdd) == OC_OK);
    CHECK(wdd.webhook_id == wi.webhook_id);

    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_webhooks(&w, OC_PROTOCOL_VERSION, &lw) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_WEBHOOK_LIST);
    CHECK(oc_decode_webhook_list(&p, ents, 8, &nents) == OC_OK && nents == 0);

    client_close(&a);
}

/* Notification preferences sync across a user's devices (REQ-130/131): setting a
 * channel level or DND on one connection pushes a fresh NOTIFY_PREFS snapshot to
 * all of the same user's connections. */
/* One request answers with ALL of a user's notification state, in a fixed order:
 * NOTIFY_PREFS, then the pause, the schedule, the alert lists (REQ-135/136/278),
 * whom I have muted and whom I block.
 * A test that read only the first would pass while three frames piled up in the
 * stream and desynchronised everything after it — which is exactly what happened. */
static void read_notify_tail(client *c) {
    oc_header hdr; oc_rbuf p;
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_SNOOZE);
    { oc_snooze sn; CHECK(oc_decode_snooze(&p, &sn) == OC_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_SCHEDULE);
    { oc_schedule sc; oc_schedule_day days[OC_SCHEDULE_DAYS];
      CHECK(oc_decode_schedule(&p, &sc, days) == OC_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ALERT_PREFS);
    { oc_slice t[OC_MAX_KEYWORDS]; uint8_t nt = 0; uint64_t pe[OC_MAX_PRIORITY]; uint8_t np = 0;
      CHECK(oc_decode_alert_prefs(&p, t, OC_MAX_KEYWORDS, &nt, pe, OC_MAX_PRIORITY, &np) == OC_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_MUTED_USERS);
    { uint64_t ids[OC_MAX_MUTED_USERS]; uint16_t n = 0;
      CHECK(oc_decode_muted_users(&p, ids, &n) == OC_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_BLOCKS);
    { uint64_t ids[OC_MAX_BLOCKS]; uint16_t n = 0; uint8_t priv = 0;
      CHECK(oc_decode_blocks(&p, &priv, ids, &n) == OC_OK); }
}

static void test_notify_prefs_vertical(int port, const uint8_t *pin) {
    client a1, a2;                       /* same user, two devices */
    CHECK(client_open(&a1, port, pin) == 0); CHECK(do_handshake(&a1) == 0);
    CHECK(client_open(&a2, port, pin) == 0); CHECK(do_handshake(&a2) == 0);
    uint64_t ua = 0, ua2 = 0;
    CHECK(do_auth(&a1, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&a2, "alice", "pw-alice", &ua2) == 0);
    CHECK(ua == ua2);

    oc_header hdr; oc_rbuf p; uint8_t buf[128]; oc_wbuf w;
    oc_notify_pref_entry ents[16]; uint16_t n;

    /* Set a channel level on device 1 -> both devices get the snapshot. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_notify_pref sp = { OC_DEFAULT_CHANNEL, OC_NOTIFY_MENTIONS };
    CHECK(oc_encode_set_notify_pref(&w, OC_PROTOCOL_VERSION, &sp) == OC_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    client *devs[2] = { &a1, &a2 };
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OC_MSG_NOTIFY_PREFS);
        CHECK(oc_decode_notify_prefs(&p, ents, 16, &n, NULL) == OC_OK && n == 1);
        CHECK(ents[0].channel_id == OC_DEFAULT_CHANNEL && ents[0].level == OC_NOTIFY_MENTIONS);
        /* The rest of the notification state travels with it, each in its own
         * frame — asserted rather than skipped, because "the snapshot arrived"
         * and "the snapshot arrived complete" are different claims. */
        read_notify_tail(devs[d]);
    }

    /* Set the SCHEDULE on device 2 -> both devices get it, in its own frame
     * (REQ-136). The window states the hours notifications are ALLOWED, which is
     * the opposite sense from the window it replaced — the reason SET_DND was
     * retired rather than redefined. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_schedule_day cust[2] = { { 1, 1, 540, 1020 }, { 5, 0, 0, 0 } };  /* Mon 09:00-17:00, Fri off */
    oc_schedule sc_in = { OC_DND_CUSTOM, -300, 480, 1320, 2, cust };
    CHECK(oc_encode_set_schedule(&w, OC_PROTOCOL_VERSION, &sc_in) == OC_OK);
    CHECK(send_frame(&a2, buf, w.len) == 0);
    for (int d = 0; d < 2; d++) {
        oc_schedule sc; oc_schedule_day days[OC_SCHEDULE_DAYS];
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OC_MSG_SCHEDULE);
        CHECK(oc_decode_schedule(&p, &sc, days) == OC_OK);
        CHECK(sc.mode == OC_DND_CUSTOM && sc.tz_offset_min == -300);
        CHECK(sc.start_min == 480 && sc.end_min == 1320 && sc.count == 2);
        CHECK(days[0].weekday == 1 && days[0].enabled == 1 &&
              days[0].start_min == 540 && days[0].end_min == 1020);
        CHECK(days[1].weekday == 5 && days[1].enabled == 0);
    }

    /* The global default (REQ-134) rides the same snapshot and syncs the same way:
     * a client must never have to infer what "no per-channel row" means. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_notify_default nd = { OC_NOTIFY_NONE };
    CHECK(oc_encode_set_notify_default(&w, OC_PROTOCOL_VERSION, &nd) == OC_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    for (int d = 0; d < 2; d++) {
        uint8_t dflt = 0xFF;
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OC_MSG_NOTIFY_PREFS);
        CHECK(oc_decode_notify_prefs(&p, ents, 16, &n, &dflt) == OC_OK);
        CHECK(dflt == OC_NOTIFY_NONE);
        /* ... and the per-channel override is still there, untouched. */
        CHECK(n == 1 && ents[0].level == OC_NOTIFY_MENTIONS);
        read_notify_tail(devs[d]);
    }

    /* A mute for a set time (REQ-137): set on one device, its end reaches both,
     * the same instant; unmuted again, both hear that it has none. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_mute tm = { OC_DEFAULT_CHANNEL, 1, 30 };
    CHECK(oc_encode_set_mute(&w, OC_PROTOCOL_VERSION, &tm) == OC_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    uint64_t mute_until = 0;
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OC_MSG_NOTIFY_PREFS);
        CHECK(oc_decode_notify_prefs(&p, ents, 16, &n, NULL) == OC_OK && n == 1);
        CHECK(ents[0].muted == 1 && ents[0].muted_until_ms > 0);
        if (d == 0) mute_until = ents[0].muted_until_ms; else CHECK(ents[0].muted_until_ms == mute_until);
        read_notify_tail(devs[d]);
    }
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_mute um = { OC_DEFAULT_CHANNEL, 0, 0 };
    CHECK(oc_encode_set_mute(&w, OC_PROTOCOL_VERSION, &um) == OC_OK);
    CHECK(send_frame(&a2, buf, w.len) == 0);
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OC_MSG_NOTIFY_PREFS);
        CHECK(oc_decode_notify_prefs(&p, ents, 16, &n, NULL) == OC_OK && n == 1);
        CHECK(ents[0].muted == 0 && ents[0].muted_until_ms == 0);
        read_notify_tail(devs[d]);
    }

    /* --- pausing (REQ-278) ----------------------------------------
     * The pause is the OTHER mechanism, and the vertical is what proves they
     * are separate: setting one must not disturb the other, both of the user's
     * devices learn the instant, and the other user learns only the fact. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_snooze ss = { 30 };
    CHECK(oc_encode_set_snooze(&w, OC_PROTOCOL_VERSION, &ss) == OC_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    uint64_t until = 0;
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OC_MSG_SNOOZE);
        oc_snooze sn; CHECK(oc_decode_snooze(&p, &sn) == OC_OK);
        CHECK(sn.until_ms > 0);
        if (d == 0) until = sn.until_ms; else CHECK(sn.until_ms == until);
    }

    /* Ending it early is the same op with 0 minutes — and the schedule set
     * above is untouched by either act, which is the whole point of naming the
     * two mechanisms apart. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_snooze off = { 0 };
    CHECK(oc_encode_set_snooze(&w, OC_PROTOCOL_VERSION, &off) == OC_OK);
    CHECK(send_frame(&a2, buf, w.len) == 0);
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OC_MSG_SNOOZE);
        oc_snooze sn; CHECK(oc_decode_snooze(&p, &sn) == OC_OK && sn.until_ms == 0);
    }
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_notify_prefs(&w, OC_PROTOCOL_VERSION) == OC_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    CHECK(read_frame(&a1, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_NOTIFY_PREFS);
    CHECK(oc_decode_notify_prefs(&p, ents, 16, &n, NULL) == OC_OK);
    /* The snapshot carries the schedule beside it, still as it was set: a pause
     * and a schedule are two mechanisms, and neither act touched the other. */
    { oc_schedule sc; oc_schedule_day days[OC_SCHEDULE_DAYS];
      CHECK(read_frame(&a1, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_SNOOZE);
      { oc_snooze sn0; CHECK(oc_decode_snooze(&p, &sn0) == OC_OK && sn0.until_ms == 0); }
      CHECK(read_frame(&a1, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_SCHEDULE);
      CHECK(oc_decode_schedule(&p, &sc, days) == OC_OK);
      CHECK(sc.mode == OC_DND_CUSTOM && sc.count == 2 && sc.tz_offset_min == -300);
      CHECK(read_frame(&a1, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ALERT_PREFS); }

    client_close(&a1);
    client_close(&a2);
}

/* The next frame of `type`, passing over anything else the daemon sends meanwhile
 * (CALL_STATE fan-outs, presence, a missed-call BROADCAST). */
static int read_type(client *c, uint16_t type, oc_header *hdr, oc_rbuf *p) {
    for (int i = 0; i < 64; i++) {
        if (read_frame_raw(c, hdr, p) != 0) return -1;
        if (hdr->msg_type == type) return 0;
    }
    return -1;
}

/* Send a CALL_START (CALLS.md §1): `subject`, from conversation `from` (0 for
 * none), `key` filling the device key, `inv` whom it asks. */
static int call_start(client *c, uint64_t from, const char *subject, uint8_t key,
                      const uint64_t *inv, uint16_t ninv) {
    uint8_t buf[768]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_start cs = { from, oc_slice_str(subject), {0}, OC_CALL_CODEC_VP9, ninv, inv };
    memset(cs.device_key, key, OC_CALL_DEVICE_KEY_LEN);
    if (oc_encode_call_start(&w, OC_PROTOCOL_VERSION, &cs) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* Send a CALL_JOIN for `call_id`. */
static int call_join(client *c, uint64_t call_id, uint8_t key) {
    uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_join cj = { call_id, {0}, OC_CALL_CODEC_VP9 };
    memset(cj.device_key, key, OC_CALL_DEVICE_KEY_LEN);
    if (oc_encode_call_join(&w, OC_PROTOCOL_VERSION, &cj) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

static int call_subject(client *c, uint64_t call_id, const char *subject) {
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_subject su = { call_id, oc_slice_str(subject) };
    if (oc_encode_call_subject(&w, OC_PROTOCOL_VERSION, &su) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

static int call_simple(client *c, uint16_t type, uint64_t call_id) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_result rc = OC_E_MALFORMED;
    if (type == OC_MSG_CALL_LEAVE)   { oc_call_leave m = { call_id };   rc = oc_encode_call_leave(&w, OC_PROTOCOL_VERSION, &m); }
    if (type == OC_MSG_CALL_DECLINE) { oc_call_decline m = { call_id }; rc = oc_encode_call_decline(&w, OC_PROTOCOL_VERSION, &m); }
    if (type == OC_MSG_CALL_END)     { oc_call_end m = { call_id };     rc = oc_encode_call_end(&w, OC_PROTOCOL_VERSION, &m); }
    return rc == OC_OK ? send_frame(c, buf, w.len) : -1;
}

static int call_invite(client *c, uint64_t call_id, const uint64_t *users, uint16_t n) {
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_invite ci = { call_id, n, users };
    if (oc_encode_call_invite(&w, OC_PROTOCOL_VERSION, &ci) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* Start a call, as call_start, and take the CALL_JOINED that puts its starter
 * in it: the call's id, 0 when none came. */
static uint64_t start_call(client *c, uint64_t from, uint8_t key, const uint64_t *inv, uint16_t ninv,
                           oc_call_joined *jd, oc_call_part *parts) {
    oc_header hdr; oc_rbuf p;
    if (call_start(c, from, "standup", key, inv, ninv) != 0) return 0;
    if (read_type(c, OC_MSG_CALL_JOINED, &hdr, &p) != 0) return 0;
    return oc_decode_call_joined(&p, jd, parts, 32) == OC_OK ? jd->call_id : 0;
}

/* Join `call_id` and take the CALL_JOINED; 0 on success. */
static int join_call(client *c, uint64_t call_id, uint8_t key, oc_call_joined *jd, oc_call_part *parts) {
    oc_header hdr; oc_rbuf p;
    if (call_join(c, call_id, key) != 0 || read_type(c, OC_MSG_CALL_JOINED, &hdr, &p) != 0) return -1;
    return oc_decode_call_joined(&p, jd, parts, 32) == OC_OK && jd->call_id == call_id ? 0 : -1;
}

static int read_state(client *c, oc_call_state *st, uint64_t *parts, uint64_t *inv) {
    oc_header hdr; oc_rbuf p;
    if (read_type(c, OC_MSG_CALL_STATE, &hdr, &p) != 0) return -1;
    return oc_decode_call_state(&p, st, parts, 32, inv, 32) == OC_OK ? 0 : -1;
}

static int read_error(client *c, uint16_t *code) {
    oc_header hdr; oc_rbuf p; oc_error er;
    if (read_type(c, OC_MSG_ERROR, &hdr, &p) != 0 || oc_decode_error(&p, &er) != OC_OK) return -1;
    *code = er.code;
    return 0;
}

/* The daemon's critical failures on the wire (REQ-263): an owner signing in is
 * told the counts at once, and told again as they change; the entries are read
 * and acknowledged; a member is told nothing, and may ask for nothing. */
static int read_summary(client *c, oc_alerts_summary *sm) {
    oc_header hdr; oc_rbuf p;
    if (read_type(c, OC_MSG_ALERTS_SUMMARY, &hdr, &p) != 0) return -1;
    return oc_decode_alerts_summary(&p, sm) == OC_OK ? 0 : -1;
}
/* One integer a query of the suite's shared database answers; -1 if none. */
static int main_db_int(const char *sql) {
    sqlite3 *db = NULL;
    int v = -1;
    if (sqlite3_open_v2(tpath("itest_netloop.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            v = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return v;
}

/* A display name past its cap is refused, not cut (REQ-240, PROTOCOL.md):
 * 49 bytes, and 47 bytes and a two-byte character whose 48-byte cut would fall
 * inside it, are each FORBIDDEN, the connection open and the stored name
 * unchanged; 48 bytes is taken whole. carol's own name is put back after. */
static int set_name(client *c, const char *name) {
    uint8_t buf[256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_display_name sn = { oc_slice_str(name) };
    return oc_encode_set_display_name(&w, OC_PROTOCOL_VERSION, &sn) == OC_OK ? send_frame(c, buf, w.len) : -1;
}
static void test_display_name_limits(int port, const uint8_t *pin) {
    client c;
    uint64_t uc = 0;
    CHECK(client_open(&c, port, pin) == 0 && do_handshake(&c) == 0 && do_auth(&c, "carol", "pw", &uc) == 0);
    char same[128], whole[160];
    snprintf(same, sizeof same, "SELECT display_name = 'carol' FROM users WHERE id = %llu;", (unsigned long long)uc);
    snprintf(whole, sizeof whole, "SELECT length(display_name) = 48 AND display_name GLOB 'z*' FROM users WHERE id = %llu;",
             (unsigned long long)uc);
    CHECK(main_db_int(same) == 1);
    char n49[50], n47u[50], n48[49];
    memset(n49, 'x', 49); n49[49] = '\0';
    memset(n47u, 'y', 47); memcpy(n47u + 47, "\xC3\xA9", 2); n47u[49] = '\0';   /* ...e-acute, bytes 48 and 49 */
    memset(n48, 'z', 48); n48[48] = '\0';
    const char *const refused[] = { n49, n47u };
    for (int i = 0; i < 2; i++) {
        uint16_t code = 0;
        CHECK(set_name(&c, refused[i]) == 0);
        CHECK(read_error(&c, &code) == 0 && code == OC_ERR_FORBIDDEN);
        CHECK(main_db_int(same) == 1);
    }
    /* Still open, and 48 bytes is a name. */
    CHECK(set_name(&c, n48) == 0);
    oc_header hdr; oc_rbuf p; oc_profile_updated pu;
    CHECK(read_type(&c, OC_MSG_PROFILE_UPDATED, &hdr, &p) == 0 && oc_decode_profile_updated(&p, &pu) == OC_OK);
    CHECK(pu.user_id == uc && pu.display_name.len == 48 && memcmp(pu.display_name.ptr, n48, 48) == 0);
    CHECK(main_db_int(whole) == 1);
    CHECK(set_name(&c, "carol") == 0);
    CHECK(read_type(&c, OC_MSG_PROFILE_UPDATED, &hdr, &p) == 0);
    CHECK(main_db_int(same) == 1);
    client_close(&c);
}

static void test_alerts_wire(int port, const uint8_t *pin, oc_dbwriter *dbw) {
    oc_dbwriter_alert(dbw, "test.wire", "a thing the daemon cannot fix alone");
    /* stored, and told to nobody signed in */
    CHECK(WAIT_UNTIL(main_db_int("SELECT COUNT(*) FROM alerts WHERE key='test.wire' AND current=1;") == 1));
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    oc_alerts_summary sm = g_auth_alerts;
    CHECK(sm.unacked >= 1 && sm.current >= 1);                                      /* at sign-in */
    uint32_t before = sm.unacked;

    /* bob, a member: no summary at sign-in, and a refusal when he asks. */
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_alerts_list(&w, OC_PROTOCOL_VERSION) == OC_OK && send_frame(&b, buf, w.len) == 0);
    oc_header hdr; oc_rbuf p; int told = 0, refused = 0;
    for (int i = 0; i < 64 && !refused; i++) {
        if (read_frame_raw(&b, &hdr, &p) != 0) break;
        if (hdr.msg_type == OC_MSG_ALERTS_SUMMARY || hdr.msg_type == OC_MSG_ALERTS) told = 1;
        if (hdr.msg_type == OC_MSG_ERROR) { oc_error er; refused = oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_FORBIDDEN; }
    }
    CHECK(refused && !told);

    /* alice reads them, newest first, and acknowledges this one. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_alerts_list(&w, OC_PROTOCOL_VERSION) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_ALERTS, &hdr, &p) == 0);
    static oc_alert got[OC_MAX_ALERTS]; oc_alerts al = { 0, NULL };
    CHECK(oc_decode_alerts(&p, &al, got, OC_MAX_ALERTS) == OC_OK && al.count >= 1);
    uint64_t id = 0;
    for (uint16_t i = 0; i < al.count; i++)
        if (got[i].key.len == 9 && !memcmp(got[i].key.ptr, "test.wire", 9) && got[i].current && !got[i].acked) id = got[i].id;
    CHECK(id != 0);
    oc_alert_ack ack = { id };
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_alert_ack(&w, OC_PROTOCOL_VERSION, &ack) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_summary(&a, &sm) == 0 && sm.unacked == before - 1);

    /* A change reaches her unasked; it ends as it began. */
    oc_dbwriter_alert_clear(dbw, "test.wire");
    CHECK(read_summary(&a, &sm) == 0 && sm.current == 0);
    client_close(&b);
    client_close(&a);
}

/* A delete taken back, over the wire (REQ-052): carol deletes, alice sees the
 * tombstone; carol restores, alice is sent the message whole again; alice may
 * not restore what carol deleted, owner though she is. */
static void test_restore_wire(int port, const uint8_t *pin) {
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "carol", "pw", &ua) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0 && do_auth(&b, "alice", "pw-alice", &ub) == 0);
    oc_header hdr; oc_rbuf p;
    /* A room of their own, public, that alice joins: what earlier tests did to
     * #general's membership is not this test's business. */
    uint64_t room = 0;
    {
        uint8_t cb[128]; oc_wbuf cw; oc_wbuf_init(&cw, cb, sizeof cb);
        oc_create_channel cc = { oc_slice_str("undo-room"), 1 };
        CHECK(oc_encode_create_channel(&cw, OC_PROTOCOL_VERSION, &cc) == OC_OK && send_frame(&a, cb, cw.len) == 0);
        oc_channel_info ci;
        CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0 && oc_decode_channel_info(&p, &ci) == OC_OK);
        room = ci.channel_id;
        oc_channel_ref jr = { room };
        oc_wbuf_init(&cw, cb, sizeof cb);
        CHECK(oc_encode_join_channel(&cw, OC_PROTOCOL_VERSION, &jr) == OC_OK && send_frame(&b, cb, cw.len) == 0);
        CHECK(read_type(&b, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    }
    uint64_t mid = 0;
    {
        uint8_t sb[512]; oc_wbuf sw; oc_wbuf_init(&sw, sb, sizeof sb);
        oc_send sm = {0};
        sm.channel_id = room;
        memset(sm.idem, 0x5A, OC_IDEM_SIZE);   /* used by no other send here: a repeat is a replay, acknowledged and not sent */
        sm.body = oc_slice_str("taking this back");
        CHECK(oc_encode_send(&sw, OC_PROTOCOL_VERSION, &sm) == OC_OK && send_frame(&a, sb, sw.len) == 0);
        oc_send_ack ack;
        CHECK(read_type(&a, OC_MSG_SEND_ACK, &hdr, &p) == 0 && oc_decode_send_ack(&p, &ack) == OC_OK);
        mid = ack.message_id;
    }
    CHECK(mid != 0);
    CHECK(read_type(&b, OC_MSG_BROADCAST, &hdr, &p) == 0);
    uint8_t buf[64]; oc_wbuf w;
    oc_delete d = { room, mid };
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_delete(&w, OC_PROTOCOL_VERSION, &d) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_MSG_DELETED, &hdr, &p) == 0);
    /* bob cannot take back alice's delete. */
    oc_restore rs = { room, mid };
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_restore(&w, OC_PROTOCOL_VERSION, &rs) == OC_OK && send_frame(&b, buf, w.len) == 0);
    uint16_t code = 0;
    CHECK(read_error(&b, &code) == 0 && code == OC_ERR_FORBIDDEN);
    /* alice can; bob is sent it whole. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_restore(&w, OC_PROTOCOL_VERSION, &rs) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_MSG_RESTORED, &hdr, &p) == 0);
    oc_broadcast back;
    CHECK(oc_decode_broadcast(&p, &back) == OC_OK && back.message_id == mid && back.author_id == ua &&
          back.body.len == 16 && !memcmp(back.body.ptr, "taking this back", 16));   /* contract: the test's own input, echoed */
    client_close(&b);
    client_close(&a);
}

/* A start overtaken before its row is made (CALLS.md §1): the writer is held,
 * and alice sends a START, then a LEAVE. Released, the start's answer finds it
 * overtaken: nobody is put in that call, its row is ended at once as left, and
 * an invitation from alice is refused -- she is in no call. Her next start is
 * the one she is in: its CALL_JOINED carries that start's key. */
static void test_call_start_overtaken(int port, const uint8_t *pin, oc_dbwriter *dbw) {
    client a;
    uint64_t ua = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    oc_call_part parts[32]; oc_call_joined jd;

    oc_dbwriter_hold(dbw, OC_DBW_HOLD_WRITER);
    CHECK(call_start(&a, 0, "overtaken", 0xA1, NULL, 0) == 0);
    CHECK(call_simple(&a, OC_MSG_CALL_LEAVE, 0) == 0);
    /* An invitation is answered by the loop alone: its refusal says the leave
     * before it was read before the writer is let go. */
    uint64_t someone[1] = { ua + 1 };
    CHECK(call_invite(&a, 1, someone, 1) == 0);
    uint16_t code = 0;
    CHECK(read_error(&a, &code) == 0 && code == OC_ERR_NOT_IN_CALL);
    CHECK(oc_dbwriter_jobs_waiting(dbw, OC_JOB_CALL_START) == 1);
    oc_dbwriter_hold(dbw, 0);
    CHECK(WAIT_UNTIL(main_db_int("SELECT COUNT(*) FROM calls WHERE subject='overtaken' AND end_reason='left' "
                                 "AND NOT EXISTS(SELECT 1 FROM call_participants p WHERE p.call_id=calls.id);") == 1));
    CHECK(call_invite(&a, 1, someone, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OC_ERR_NOT_IN_CALL);   /* no call: the start was void */

    uint64_t id = start_call(&a, 0, 0xA2, NULL, 0, &jd, parts);
    CHECK(id != 0 && jd.count == 1 && parts[0].user_id == ua);
    CHECK(parts[0].device_key[0] == 0xA2);                             /* this start's */
    CHECK(call_simple(&a, OC_MSG_CALL_LEAVE, id) == 0);
    client_close(&a);
}

/* Calls over the wire (REQ-150-152, REQ-301-305): a start with invitations,
 * joining, the roster with slots, keys and epochs, sealed keys forwarded only
 * between participants for the current epoch, the cap, declining, ending, the
 * missed-call line, one call per connection, and a non-member refused. */
/* Private DMs (PRIVATE-DM.md) through the daemon: opened to a person, shown to
 * their devices, taken by the first that answers, carried byte for byte both
 * ways, closed to anyone else, queued while a side is away, and ended. The bytes
 * here stand in for the handshake and the ciphertext: the daemon cannot tell. */
static int count_frames(client *c, uint16_t type, uint16_t code, uint64_t from_user,
                        uint8_t *last_status, int fence, int max);
static int pdm_frame_send(client *c, uint16_t type, uint64_t id, uint8_t fill, size_t len) {
    uint8_t buf[OC_MAX_FRAME_SIZE]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    uint8_t bytes[OC_PDM_MAX_HS], hdr[OC_PDM_HEADER_LEN];
    memset(bytes, fill, sizeof bytes); memset(hdr, fill ^ 0x55, sizeof hdr);
    oc_result rc = OC_E_MALFORMED;
    if (type == OC_MSG_PDM_OPEN) { oc_pdm_open m = { id, { bytes, len } }; rc = oc_encode_pdm_open(&w, OC_PROTOCOL_VERSION, &m); }
    if (type == OC_MSG_PDM_HS)   { oc_pdm_hs m = { id, { bytes, len } };   rc = oc_encode_pdm_hs(&w, OC_PROTOCOL_VERSION, type, &m); }
    if (type == OC_MSG_PDM_SEND) { oc_pdm_msg m = { id, { hdr, sizeof hdr }, { bytes, len } };
                                   rc = oc_encode_pdm_msg(&w, OC_PROTOCOL_VERSION, type, &m); }
    if (type == OC_MSG_PDM_END)  { oc_pdm_end m = { id, (uint8_t)len }; rc = oc_encode_pdm_end(&w, OC_PROTOCOL_VERSION, &m); }
    return rc == OC_OK ? send_frame(c, buf, w.len) : -1;
}

static int bytes_are(oc_slice s, uint8_t fill, size_t len) {
    if (s.len != len) return 0;
    for (size_t i = 0; i < len; i++) if (s.ptr[i] != fill) return 0;
    return 1;
}

/* A SEND of `body` into `ch` from `c`. */
static int pdm_say(client *c, uint64_t ch, const char *body, uint8_t idem_fill) {
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0};
    s.channel_id = ch;
    memset(s.idem, idem_fill, sizeof s.idem);
    s.body = oc_slice_str(body);
    return oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK ? send_frame(c, buf, w.len) : -1;
}

/* The next BROADCAST `c` is sent, its body in `out`. */
static int pdm_heard(client *c, char *out, size_t cap) {
    oc_header hdr; oc_rbuf p; oc_broadcast b;
    if (read_type(c, OC_MSG_BROADCAST, &hdr, &p) != 0 || oc_decode_broadcast(&p, &b) != OC_OK) return -1;
    size_t n = b.body.len < cap - 1 ? b.body.len : cap - 1;
    memcpy(out, b.body.ptr, n); out[n] = '\0';
    return 0;
}

/* Encrypted DMs through the daemon (PRIVATE-DM.md): the handshake relayed
 * byte for byte; the conversation an ordinary DM channel marked e2e, whose
 * messages reach its two devices only and whose bodies the daemon keeps as
 * given and reads for nothing; no file in it; and closed when it ends. */
static void test_pdm_relay(int port, const uint8_t *pin) {
    client a, b1, b2, c;
    CHECK(client_open(&a, port, pin) == 0);  CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b1, port, pin) == 0); CHECK(do_handshake(&b1) == 0);
    CHECK(client_open(&b2, port, pin) == 0); CHECK(do_handshake(&b2) == 0);
    CHECK(client_open(&c, port, pin) == 0);  CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, ub2 = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b1, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&b2, "bob", "pw-bob", &ub2) == 0);   /* bob's second device */
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    oc_header hdr; oc_rbuf p;
    uint16_t code = 0;
    char said[256];

    /* Not to oneself: refused, with no DM made. */
    CHECK(pdm_frame_send(&a, OC_MSG_PDM_OPEN, ua, 0x11, 32) == 0);
    CHECK(read_type(&a, OC_MSG_PDM_END, &hdr, &p) == 0);
    { oc_pdm_end e; CHECK(oc_decode_pdm_end(&p, &e) == OC_OK && e.pdm_id == 0 && e.reason == OC_PDM_END_REFUSED); }

    /* alice opens one to bob: she learns its id, then is given its channel, a
     * DM with bob marked e2e; both of bob's devices are invited. */
    CHECK(pdm_frame_send(&a, OC_MSG_PDM_OPEN, ub, 0x11, 32) == 0);
    CHECK(read_type(&a, OC_MSG_PDM_OPENED, &hdr, &p) == 0);
    oc_pdm_opened op; CHECK(oc_decode_pdm_opened(&p, &op) == OC_OK && op.peer == ub && op.pdm_id != 0);
    uint64_t id = op.pdm_id;
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    { oc_channel_info ci; CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
      CHECK(ci.channel_id == id && ci.kind == OC_CHANNEL_KIND_DM && ci.e2e == 1 && ci.peer_id == ub && !ci.archived); }
    for (int i = 0; i < 2; i++) {
        client *b = i ? &b2 : &b1;
        CHECK(read_type(b, OC_MSG_PDM_INVITE, &hdr, &p) == 0);
        oc_pdm_invite inv; CHECK(oc_decode_pdm_invite(&p, &inv) == OC_OK);
        CHECK(inv.pdm_id == id && inv.from == ua && bytes_are(inv.hs, 0x11, 32));
    }

    /* bob's first device answers: it takes the DM and is given the channel,
     * the other is told it was taken, and alice gets the answer as sent. */
    CHECK(pdm_frame_send(&b1, OC_MSG_PDM_HS, id, 0x22, 96) == 0);
    CHECK(read_type(&b1, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    { oc_channel_info ci; CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
      CHECK(ci.channel_id == id && ci.e2e == 1 && ci.peer_id == ua); }
    CHECK(read_type(&b2, OC_MSG_PDM_END, &hdr, &p) == 0);
    { oc_pdm_end e; CHECK(oc_decode_pdm_end(&p, &e) == OC_OK && e.pdm_id == id && e.reason == OC_PDM_END_TAKEN); }
    CHECK(read_type(&a, OC_MSG_PDM_HS_FOR, &hdr, &p) == 0);
    { oc_pdm_hs h; CHECK(oc_decode_pdm_hs(&p, &h) == OC_OK && h.pdm_id == id && bytes_are(h.hs, 0x22, 96)); }
    CHECK(pdm_frame_send(&a, OC_MSG_PDM_HS, id, 0x33, 64) == 0);
    CHECK(read_type(&b1, OC_MSG_PDM_HS_FOR, &hdr, &p) == 0);
    { oc_pdm_hs h; CHECK(oc_decode_pdm_hs(&p, &h) == OC_OK && bytes_are(h.hs, 0x33, 64)); }
    /* The opener's first ratchet message goes the handshake's way. */
    CHECK(pdm_frame_send(&a, OC_MSG_PDM_SEND, id, 0x44, 16) == 0);
    CHECK(read_type(&b1, OC_MSG_PDM_MSG, &hdr, &p) == 0);
    { oc_pdm_msg m; CHECK(oc_decode_pdm_msg(&p, &m) == OC_OK && m.pdm_id == id && bytes_are(m.ct, 0x44, 16)); }

    /* Messages as in any DM, kept and sent on as given (here a stand-in for
     * ciphertext), to the two devices only. */
    CHECK(pdm_say(&a, id, "oc-e2e:1:c2VhbGVkIHplYnJhZmlzaCBodHRwOi8vZXhhbXBsZS5jb20=", 0x51) == 0);
    CHECK(pdm_heard(&b1, said, sizeof said) == 0);
    CHECK(strcmp(said, "oc-e2e:1:c2VhbGVkIHplYnJhZmlzaCBodHRwOi8vZXhhbXBsZS5jb20=") == 0);
    CHECK(pdm_heard(&a, said, sizeof said) == 0);
    CHECK(pdm_say(&b1, id, "oc-e2e:1:YW5zd2Vy", 0x52) == 0);
    CHECK(pdm_heard(&a, said, sizeof said) == 0 && strcmp(said, "oc-e2e:1:YW5zd2Vy") == 0);

    /* Nobody else gets in: bob's other device is refused and sent nothing,
     * carol is not a member. */
    CHECK(pdm_say(&b2, id, "plain text from elsewhere", 0x53) == 0);
    CHECK(read_error(&b2, &code) == 0 && code == OC_ERR_FORBIDDEN);
    /* Sent nothing: behind its fence (answered, so it is served) no message. */
    CHECK(count_frames(&b2, OC_MSG_BROADCAST, 0, 0, NULL, 1, 0) == 0);
    CHECK(pdm_say(&c, id, "carol", 0x54) == 0);
    CHECK(read_error(&c, &code) == 0 && code != 0);

    /* No file in it. */
    {
        uint8_t fbuf[256]; oc_wbuf w; oc_wbuf_init(&w, fbuf, sizeof fbuf);
        oc_upload_begin ub = { id, {0}, oc_slice_str("x.bin"), oc_slice_str("application/octet-stream"), 10, 0 };
        memset(ub.idem, 0x55, OC_IDEM_SIZE);
        CHECK(oc_encode_upload_begin(&w, OC_PROTOCOL_VERSION, &ub) == OC_OK && send_frame(&a, fbuf, w.len) == 0);
        CHECK(read_error(&a, &code) == 0 && code == OC_ERR_FORBIDDEN);
    }

    /* Its body is read for nothing: no preview in the list. */
    {
        uint8_t lbuf[64]; oc_wbuf w; oc_wbuf_init(&w, lbuf, sizeof lbuf);
        CHECK(oc_encode_list_channels(&w, OC_PROTOCOL_VERSION) == OC_OK && send_frame(&a, lbuf, w.len) == 0);
        CHECK(read_type(&a, OC_MSG_CHANNEL_LIST, &hdr, &p) == 0);
        static oc_channel_list_entry ents[OC_CHANNEL_LIST_PAGE]; uint16_t n = 0;
        CHECK(oc_decode_channel_list(&p, ents, OC_CHANNEL_LIST_PAGE, &n) == OC_OK);
        int found = 0;
        for (uint16_t i = 0; i < n && i < OC_CHANNEL_LIST_PAGE; i++)
            if (ents[i].channel_id == id) { found = 1; CHECK(ents[i].e2e == 1 && ents[i].preview.len == 0); }
        CHECK(found);
    }

    /* alice ends it: bob's device hears; the channel is closed, so nothing
     * more is taken in it. */
    CHECK(pdm_frame_send(&a, OC_MSG_PDM_END, id, 0, OC_PDM_END_CLOSED) == 0);
    CHECK(read_type(&b1, OC_MSG_PDM_END, &hdr, &p) == 0);
    { oc_pdm_end e; CHECK(oc_decode_pdm_end(&p, &e) == OC_OK && e.pdm_id == id && e.reason == OC_PDM_END_CLOSED); }
    /* No wait: the loop takes alice's frames in order, so her END is done
     * before her next SEND is looked at. */
    CHECK(pdm_say(&a, id, "oc-e2e:1:bGF0ZQ==", 0x56) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OC_ERR_CHANNEL_ARCHIVED);

    /* A declined invitation: alice hears it, bob's other device stops showing it. */
    CHECK(pdm_frame_send(&a, OC_MSG_PDM_OPEN, ub, 0x12, 32) == 0);
    CHECK(read_type(&a, OC_MSG_PDM_OPENED, &hdr, &p) == 0);
    CHECK(oc_decode_pdm_opened(&p, &op) == OC_OK);
    CHECK(op.pdm_id != id);                             /* a new conversation each time */
    CHECK(read_type(&b1, OC_MSG_PDM_INVITE, &hdr, &p) == 0);
    CHECK(read_type(&b2, OC_MSG_PDM_INVITE, &hdr, &p) == 0);
    CHECK(pdm_frame_send(&b2, OC_MSG_PDM_END, op.pdm_id, 0, OC_PDM_END_DECLINED) == 0);
    CHECK(read_type(&a, OC_MSG_PDM_END, &hdr, &p) == 0);
    { oc_pdm_end e; CHECK(oc_decode_pdm_end(&p, &e) == OC_OK && e.pdm_id == op.pdm_id && e.reason == OC_PDM_END_DECLINED); }
    CHECK(read_type(&b1, OC_MSG_PDM_END, &hdr, &p) == 0);
    { oc_pdm_end e; CHECK(oc_decode_pdm_end(&p, &e) == OC_OK && e.pdm_id == op.pdm_id); }

    /* A side away: what is said reaches neither its other sessions nor
     * anyone else. bob's device goes; alice speaks; a fresh sign-in by bob is
     * another session and is sent nothing of it. */
    CHECK(pdm_frame_send(&a, OC_MSG_PDM_OPEN, ub, 0x13, 32) == 0);
    CHECK(read_type(&a, OC_MSG_PDM_OPENED, &hdr, &p) == 0);
    CHECK(oc_decode_pdm_opened(&p, &op) == OC_OK);
    CHECK(read_type(&b1, OC_MSG_PDM_INVITE, &hdr, &p) == 0);
    CHECK(pdm_frame_send(&b1, OC_MSG_PDM_HS, op.pdm_id, 0x23, 96) == 0);
    CHECK(read_type(&a, OC_MSG_PDM_HS_FOR, &hdr, &p) == 0);
    int open_before = loop_conns(g_main);
    client_close(&b1);
    CHECK(WAIT_UNTIL(loop_conns(g_main) < open_before));   /* bob's side is away */
    CHECK(pdm_say(&a, op.pdm_id, "oc-e2e:1:YXdheQ==", 0x57) == 0);
    client b3;
    CHECK(client_open(&b3, port, pin) == 0); CHECK(do_handshake(&b3) == 0);
    uint64_t ub3 = 0; CHECK(do_auth(&b3, "bob", "pw-bob", &ub3) == 0);
    CHECK(count_frames(&b3, OC_MSG_BROADCAST, 0, 0, NULL, 1, 0) == 0);   /* fenced: served, and sent none of it */

    client_close(&a); client_close(&b2); client_close(&b3); client_close(&c);
}

/* The participant count of the next CALL_ROSTER `c` is sent; -1 if none. */
static int next_roster_count(client *c) {
    oc_header hdr; oc_rbuf p; oc_call_part parts[32]; oc_call_roster ro;
    if (read_type(c, OC_MSG_CALL_ROSTER, &hdr, &p) != 0 || oc_decode_call_roster(&p, &ro, parts, 32) != OC_OK) return -1;
    return ro.count;
}

/* A call started from a conversation (CALLS.md §1): one message there, of the
 * call kind, naming the call and readable as its subject; its members who were
 * not asked see that and nothing of the call, and may not join it; when the
 * call ends the message says so. A start from a conversation its starter
 * cannot read is refused. */
static void test_call_message(int port, const uint8_t *pin) {
    client a, b, c;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(client_open(&c, port, pin) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    oc_header hdr; oc_rbuf p; oc_call_part parts[32]; oc_call_joined jd;
    uint16_t code = 0;
    const uint64_t ch = OC_DEFAULT_CHANNEL;

    CHECK(call_start(&a, ch, "Q3 pricing review", 0xA1, &ub, 1) == 0);
    CHECK(read_type(&a, OC_MSG_CALL_JOINED, &hdr, &p) == 0 && oc_decode_call_joined(&p, &jd, parts, 32) == OC_OK);
    const uint64_t id = jd.call_id;
    /* carol, a member of #general who was not asked: the message, as any
     * message reaches her, and nothing of the call. */
    oc_broadcast bc;
    do { CHECK(read_type(&c, OC_MSG_BROADCAST, &hdr, &p) == 0 && oc_decode_broadcast(&p, &bc) == OC_OK); }
    while (bc.call_id != id);
    CHECK(bc.kind == OC_MSG_KIND_CALL && bc.channel_id == ch && bc.author_id == ua);
    CHECK(bc.body.len > 17 && memmem(bc.body.ptr, bc.body.len, "Q3 pricing review", 17) != NULL);   /* contract: the body names the subject */
    const uint64_t mid = bc.message_id;
    CHECK(call_join(&c, id, 0xC3) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OC_ERR_NOT_A_MEMBER);
    CHECK(count_frames(&c, OC_MSG_CALL_STATE, 0, 0, NULL, 1, 0) == 0);
    /* Kept with its call; one, whatever happens next. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE call_id=%llu AND kind=1 AND channel_id=%llu;",
             (unsigned long long)id, (unsigned long long)ch);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND from_channel=%llu;",
             (unsigned long long)id, (unsigned long long)ch);
    CHECK(main_db_int(q) == 1);

    /* Nobody but alice joined, and she ends it: the message says it ended,
     * and no other line is written. */
    CHECK(call_simple(&a, OC_MSG_CALL_END, id) == 0);
    oc_msg_edited ed;
    do { CHECK(read_type(&c, OC_MSG_MSG_EDITED, &hdr, &p) == 0 && oc_decode_msg_edited(&p, &ed) == OC_OK); }
    while (ed.message_id != mid);
    CHECK(ed.body.len > 0 && memmem(ed.body.ptr, ed.body.len, "(ended after", 12) != NULL);   /* contract: the body says it ended */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE call_id=%llu;", (unsigned long long)id);
    CHECK(main_db_int(q) == 1);

    /* A conversation alice cannot read is no place to start one from. */
    uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_channel cc = { oc_slice_str("carolsvault"), 0 };
    CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cc) == OC_OK && send_frame(&c, buf, w.len) == 0);
    oc_channel_info ci;
    CHECK(read_type(&c, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0 && oc_decode_channel_info(&p, &ci) == OC_OK);
    CHECK(call_start(&a, ci.channel_id, "in there", 0xA1, NULL, 0) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OC_ERR_NOT_A_MEMBER);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

/* A call's chat (CALLS.md §1): a conversation the call owns, named on its
 * CALL_STATE, whose members are the call's invitees. A message in it is
 * stored, fetched with its history and found by search -- by the call's
 * people, and by nobody else -- and it is in nobody's list of conversations. */
static int chat_search(client *c, const char *q, uint64_t chat, uint64_t mid) {
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_search sq; memset(&sq, 0, sizeof sq);
    sq.query = oc_slice_str(q);
    sq.limit = 50;
    if (oc_encode_search(&w, OC_PROTOCOL_VERSION, &sq) != OC_OK || send_frame(c, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_type(c, OC_MSG_SEARCH_RESULTS, &hdr, &p) != 0) return -1;
    static oc_search_result_entry ents[64]; uint16_t n = 0; uint8_t tr = 0;
    if (oc_decode_search_results(&p, ents, 64, &n, &tr) != OC_OK) return -1;
    for (uint16_t i = 0; i < n; i++) if (ents[i].channel_id == chat && ents[i].message_id == mid) return 1;
    return 0;
}

/* A search limited to one conversation by id, over the wire (REQ-080): alice
 * and bob share a DM and the general channel, the same word in each; bob's
 * search scoped to the DM finds only the DM's message, and carol, who is not
 * in it, finds nothing with the same scope. */
static int scoped_search(client *c, const char *q, uint64_t ch, oc_search_result_entry *ents, uint16_t *n) {
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_search sq; memset(&sq, 0, sizeof sq);
    sq.query = oc_slice_str(q);
    sq.limit = 50;
    sq.channel_id = ch;
    if (oc_encode_search(&w, OC_PROTOCOL_VERSION, &sq) != OC_OK || send_frame(c, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p; uint8_t tr = 0;
    if (read_type(c, OC_MSG_SEARCH_RESULTS, &hdr, &p) != 0) return -1;
    return oc_decode_search_results(&p, ents, 64, n, &tr) == OC_OK ? 0 : -1;
}

static void test_search_conversation_scope_vertical(int port, const uint8_t *pin) {
    client a, b, cc;
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(client_open(&cc, port, pin) == 0 && do_handshake(&cc) == 0 && do_auth(&cc, "carol", "pw", &uc) == 0);
    uint8_t buf[512]; oc_wbuf w; oc_header hdr; oc_rbuf p;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_open_dm od = { ub };
    CHECK(oc_encode_open_dm(&w, OC_PROTOCOL_VERSION, &od) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    oc_channel_info ci; CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
    uint64_t dm = ci.channel_id;
    const char *bodies[2] = { "quillwort in the dm", "quillwort in general" };
    uint64_t chans[2] = { dm, OC_DEFAULT_CHANNEL }, mids[2] = { 0, 0 };
    for (int i = 0; i < 2; i++) {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_send s = {0}; s.channel_id = chans[i]; memset(s.idem, 0xE5 + i, OC_IDEM_SIZE); s.body = oc_slice_str(bodies[i]);
        CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0);
        oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
        mids[i] = bc.message_id;
    }
    static oc_search_result_entry ents[64]; uint16_t n = 0;
    CHECK(scoped_search(&b, "quillwort", dm, ents, &n) == 0);
    CHECK(n == 1 && ents[0].channel_id == dm && ents[0].message_id == mids[0]);
    CHECK(scoped_search(&b, "quillwort", 0, ents, &n) == 0);
    CHECK(n == 2);
    CHECK(scoped_search(&cc, "quillwort", dm, ents, &n) == 0);
    CHECK(n == 0);
    (void)uc;
    client_close(&cc);
    client_close(&b);
    client_close(&a);
}

/* A test harness's barrier (protocol 54): with the test hooks off a SYNC is
 * no type this daemon knows; with them on, SYNC_DONE comes after every frame
 * the connection's earlier work produced, and a second connection's SYNC after
 * the fan-out of that work to it. */
static int send_sync(client *c, uint64_t token) {
    uint8_t buf[32]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_sync s = { token };
    if (oc_encode_sync(&w, OC_PROTOCOL_VERSION, &s) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}
/* The message id the last SEND_ACK read by saw_before_sync named. */
static uint64_t g_sync_acked;
/* Read up to SYNC_DONE `token`; whether a frame of `want` came before it. */
static int saw_before_sync(client *c, uint64_t token, uint16_t want) {
    int saw = 0;
    for (int i = 0; i < 400; i++) {
        oc_header hdr; oc_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == want) saw = 1;
        if (hdr.msg_type == OC_MSG_SEND_ACK) {
            oc_send_ack ack;
            if (oc_decode_send_ack(&p, &ack) == OC_OK) g_sync_acked = ack.message_id;
        }
        if (hdr.msg_type == OC_MSG_SYNC_DONE) {
            oc_sync d; if (oc_decode_sync(&p, &d) != OC_OK) return -1;
            if (d.token == token) return saw;
        }
    }
    return -1;
}

/* The test seam (netloop.h, oc_netloop_test_*): one connection driven in this
 * thread, with no socket, through the loop's real dispatch and a real writer --
 * what the session fuzzing harness stands on. A person's sign-in (the page's
 * job, then AUTH with its token) and one message, with the frames the loop wrote
 * read back from the seam; then a frame in the wrong version, which closes the
 * connection with its error, and nothing is written to it after. */
static int seam_frame(const oc_netloop_test *t, uint16_t type, oc_header *hdr, oc_rbuf *p) {
    size_t len = 0;
    const uint8_t *out = oc_netloop_test_output(t, &len);
    for (size_t pos = 0; pos + 4 <= len; ) {   /* a frame: its length, then that much */
        size_t whole = 4 + ((size_t)out[pos] << 24 | (size_t)out[pos + 1] << 16 |
                            (size_t)out[pos + 2] << 8 | out[pos + 3]);
        if (pos + whole > len || oc_parse_frame(out + pos, whole, hdr, p) != OC_OK) return -1;
        if (hdr->msg_type == type) return 0;
        pos += whole;
    }
    return -1;
}

static void test_netloop_seam(void) {
    char cfgerr[128];
    const char *was = getenv("OPENCHIME_MODE");
    char mode_was[32]; snprintf(mode_was, sizeof mode_was, "%s", was ? was : "");
    setenv("OPENCHIME_MODE", "development", 1);
    setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);

    db_unlink("seam.db");
    oc_dbwriter *dbw = oc_dbwriter_start(tpath("seam.db"));
    CHECK(dbw != NULL);
    if (!dbw) goto restore;
    oc_dbwriter_set_pw_mem(dbw, 2048);
    uint64_t alice = oc_dbwriter_register_local(dbw, "alice", "pw-seam-alice-1", OC_ROLE_OWNER, 2048);
    CHECK(alice != 0);

    /* The sign-in page's job, as the page submits it: a token bound to the
     * challenge, which AUTH then presents with its verifier. */
    char verifier[OC_TEST_VERIFIER_CAP], challenge[OC_TEST_VERIFIER_CAP];
    CHECK(oc_test_pkce(verifier, challenge) == 0);
    uint8_t cbuf[256]; oc_wbuf cw; oc_wbuf_init(&cw, cbuf, sizeof cbuf);
    CHECK(oc_encode_local_credential(&cw, oc_slice_str("alice"), oc_slice_str("pw-seam-alice-1")) == OC_OK);
    oc_job *j = oc_job_new(OC_JOB_AUTH, 1);
    CHECK(j != NULL);
    j->method = OC_AUTH_LOCAL;
    j->web = OC_WEB_SIGNIN;
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", challenge);
    CHECK(oc_job_set_token(j, cbuf, cw.len) == 0);
    oc_dbwriter_submit(dbw, j);
    struct pollfd pfd = { oc_dbwriter_eventfd(dbw), POLLIN, 0 };
    oc_dbres *r = NULL;
    while (!(r = oc_dbwriter_next_result(dbw))) CHECK(poll(&pfd, 1, -1) == 1);
    char tok[OC_TEST_TOKEN_CAP] = "";
    CHECK(r->type == OC_RES_WEB_OK && r->body && r->body_len < sizeof tok);
    if (r->type == OC_RES_WEB_OK && r->body && r->body_len < sizeof tok) {
        memcpy(tok, r->body, r->body_len); tok[r->body_len] = '\0';
    }
    oc_dbres_free(r);

    oc_netloop_test *t = oc_netloop_test_start(dbw);
    CHECK(t != NULL);
    if (!t) { oc_dbwriter_stop(dbw); goto restore; }
    CHECK(oc_netloop_test_open(t, "192.0.2.10") != 0);
    CHECK(oc_netloop_test_open(t, "192.0.2.11") == 0);   /* one connection */

    uint8_t buf[8192]; oc_wbuf w;
    oc_header hdr; oc_rbuf p;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_hello h = { OC_PROTOCOL_VERSION, OC_PROTOCOL_VERSION, oc_slice_str("seam") };
    CHECK(oc_encode_hello(&w, &h) == OC_OK);
    CHECK(oc_netloop_test_feed(t, buf, w.len) == 1);
    CHECK(seam_frame(t, OC_MSG_WELCOME, &hdr, &p) == 0);
    CHECK(seam_frame(t, OC_MSG_AUTH_CHALLENGE, &hdr, &p) == 0);
    oc_netloop_test_take(t);

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_auth a = { OC_AUTH_OIDC, oc_slice_str(OC_SOURCE_ID_LOCAL), oc_slice_str(tok), oc_slice_str(verifier), { NULL, 0 } };
    CHECK(oc_encode_auth(&w, OC_PROTOCOL_VERSION, &a) == OC_OK);
    CHECK(oc_netloop_test_feed(t, buf, w.len) == 1);
    CHECK(seam_frame(t, OC_MSG_AUTH_OK, &hdr, &p) == 0);
    oc_auth_ok ok;
    CHECK(oc_decode_auth_ok(&p, &ok) == OC_OK && ok.user_id == alice && ok.role == OC_ROLE_OWNER);
    CHECK(seam_frame(t, OC_MSG_WORKSPACE_INFO, &hdr, &p) == 0);
    oc_netloop_test_take(t);

    /* One message: its acknowledgement and its broadcast, both written before
     * the feed returns, since the writer's answer is waited for. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = OC_DEFAULT_CHANNEL; memset(s.idem, 0x5E, OC_IDEM_SIZE);
    s.body = oc_slice_str("through the seam");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(oc_netloop_test_feed(t, buf, w.len) == 1);
    CHECK(seam_frame(t, OC_MSG_SEND_ACK, &hdr, &p) == 0);
    oc_send_ack sa;
    CHECK(oc_decode_send_ack(&p, &sa) == OC_OK && sa.message_id != 0 && sa.idem[0] == 0x5E);
    CHECK(seam_frame(t, OC_MSG_BROADCAST, &hdr, &p) == 0);
    oc_broadcast b;
    CHECK(oc_decode_broadcast(&p, &b) == OC_OK && b.message_id == sa.message_id &&
          b.author_id == alice && b.body.len == strlen("through the seam") &&
          memcmp(b.body.ptr, "through the seam", b.body.len) == 0);
    oc_netloop_test_take(t);

    /* A frame in another version: refused with its error, the connection
     * closed, and anything fed after it goes nowhere. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION - 1, &s) == OC_OK);
    CHECK(oc_netloop_test_feed(t, buf, w.len) == 0);
    CHECK(seam_frame(t, OC_MSG_ERROR, &hdr, &p) == 0);
    oc_error er;
    CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_VERSION_MISMATCH);
    oc_netloop_test_take(t);
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(oc_netloop_test_feed(t, buf, w.len) == 0);
    size_t after = 1;
    (void)oc_netloop_test_output(t, &after);
    CHECK(after == 0 && !oc_netloop_test_wrote_after_close(t));

    oc_netloop_test_stop(t);
    oc_dbwriter_stop(dbw);
restore:
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
}

static void test_sync_barrier(int port, const uint8_t *pin, oc_dbwriter *dbw) {
    client a, b;
    uint64_t ua = 0, ub = 0;
    /* Off: refused, as a frame this daemon does not define. */
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(send_sync(&a, 1) == 0);
    {
        oc_header hdr; oc_rbuf p;
        CHECK(read_type(&a, OC_MSG_ERROR, &hdr, &p) == 0);
        oc_error er; CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_UNEXPECTED_MSG_TYPE);
    }
    client_close(&a);

    char cfgerr[128];
    /* The mode as it was, put back after: the tests around this one set it. */
    const char *was = getenv("OPENCHIME_MODE");
    char mode_was[32]; snprintf(mode_was, sizeof mode_was, "%s", was ? was : "");
    setenv("OPENCHIME_MODE", "development", 1);
    setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    /* Settled first: whatever signing in queued is behind each barrier. */
    CHECK(send_sync(&a, 10) == 0); CHECK(saw_before_sync(&a, 10, 0) >= 0);
    CHECK(send_sync(&b, 11) == 0); CHECK(saw_before_sync(&b, 11, 0) >= 0);

    /* A send and the barrier right behind it: the echo comes first. */
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = OC_DEFAULT_CHANNEL; memset(s.idem, 0xEB, OC_IDEM_SIZE);
    s.body = oc_slice_str("before the barrier");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK && send_frame(&a, buf, w.len) == 0);
    g_sync_acked = 0;
    CHECK(send_sync(&a, 12) == 0);
    CHECK(saw_before_sync(&a, 12, OC_MSG_BROADCAST) == 1);
    /* The fan-out reached bob before his own barrier's answer. */
    CHECK(send_sync(&b, 13) == 0);
    CHECK(saw_before_sync(&b, 13, OC_MSG_BROADCAST) == 1);

    /* An edit and the barrier right behind it: the edit reaches the editor, and
     * its fan-out reaches bob, before either barrier is answered. */
    const uint64_t mid = g_sync_acked;           /* the send's, read before barrier 12 */
    CHECK(mid != 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_edit e = { OC_DEFAULT_CHANNEL, mid, oc_slice_str("edited before the barrier") };
    CHECK(oc_encode_edit(&w, OC_PROTOCOL_VERSION, &e) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(send_sync(&a, 14) == 0);
    CHECK(saw_before_sync(&a, 14, OC_MSG_MSG_EDITED) == 1);
    CHECK(send_sync(&b, 15) == 0);
    CHECK(saw_before_sync(&b, 15, OC_MSG_MSG_EDITED) == 1);

    /* A barrier deferred behind a job that sends nothing back: bob typing,
     * which reaches everyone in the channel but him, with the database held so
     * the SYNC is read while it is still outstanding. Nothing else is sent to
     * bob, since any write to him would carry the staged answer out with it:
     * the loop's own counts say both frames were read and taken in. Let go,
     * the job's end is all there is to carry the answer, and it still comes. */
    oc_netloop_stats st;
    oc_netloop_stats_get(&st);
    const uint64_t read0 = st.bytes_read;
    oc_dbwriter_hold(dbw, OC_DBW_HOLD_ALL);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_typing ty = { OC_DEFAULT_CHANNEL, 0 };
    CHECK(oc_encode_typing(&w, OC_PROTOCOL_VERSION, &ty) == OC_OK && send_frame(&b, buf, w.len) == 0);
    size_t sent = w.len;
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_sync sy = { 16 };
    CHECK(oc_encode_sync(&w, OC_PROTOCOL_VERSION, &sy) == OC_OK && send_frame(&b, buf, w.len) == 0);
    sent += w.len;
    CHECK(WAIT_UNTIL((oc_netloop_stats_get(&st), st.bytes_read >= read0 + sent)));
    const uint64_t t0 = st.turns;
    CHECK(WAIT_UNTIL((oc_netloop_stats_get(&st), st.turns >= t0 + 2)));
    CHECK(oc_dbwriter_jobs_waiting(dbw, OC_JOB_TYPING) == 1);
    oc_dbwriter_hold(dbw, 0);
    CHECK(saw_before_sync(&b, 16, 0) >= 0);

    client_close(&b);
    client_close(&a);
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
}

static void test_call_chat(int port, const uint8_t *pin) {
    client a, b, c;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(client_open(&c, port, pin) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    oc_header hdr; oc_rbuf p; oc_call_part parts[32]; oc_call_joined jd;
    oc_call_state st; uint64_t sp[32], si[32];
    uint16_t code = 0;

    const uint64_t id = start_call(&a, OC_DEFAULT_CHANNEL, 0xA1, &ub, 1, &jd, parts);
    CHECK(id != 0);
    do { CHECK(read_state(&b, &st, sp, si) == 0); } while (st.call_id != id);
    const uint64_t chat = st.chat_channel;
    CHECK(chat != 0 && chat != OC_DEFAULT_CHANNEL);
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channels WHERE id=%llu AND call_id=%llu AND kind='dm' AND dm_key IS NULL;",
             (unsigned long long)chat, (unsigned long long)id);
    CHECK(main_db_int(q) == 1);

    /* bob, asked but not joined, says something in it: alice hears it, carol
     * does not, and it is kept. */
    CHECK(pdm_say(&b, chat, "the zanzibar numbers are in", 0x61) == 0);
    oc_broadcast bc;
    do { CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0 && oc_decode_broadcast(&p, &bc) == OC_OK); }
    while (bc.channel_id != chat);
    CHECK(bc.author_id == ub);
    const uint64_t mid = bc.message_id;
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE id=%llu AND channel_id=%llu;",
             (unsigned long long)mid, (unsigned long long)chat);
    CHECK(main_db_int(q) == 1);

    /* Its history, for one of the call's people; a refusal for carol. */
    {
        uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_history_request hr = { chat, 0, 50 };
        CHECK(oc_encode_history_request(&w, OC_PROTOCOL_VERSION, &hr) == OC_OK && send_frame(&a, buf, w.len) == 0);
        int found = 0;
        for (int i = 0; i < 64 && !found; i++) {
            if (read_type(&a, OC_MSG_BROADCAST, &hdr, &p) != 0) break;
            if (oc_decode_broadcast(&p, &bc) == OC_OK && bc.channel_id == chat && bc.message_id == mid) found = 1;
        }
        CHECK(found);
        /* carol asks for it and is given none of it. */
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_history_request(&w, OC_PROTOCOL_VERSION, &hr) == OC_OK && send_frame(&c, buf, w.len) == 0);
        int done = 0, leaked = 0;
        for (int i = 0; i < 64 && !done; i++) {
            if (read_frame_raw(&c, &hdr, &p) != 0) break;
            if (hdr.msg_type == OC_MSG_BACKFILL_DONE) done = 1;
            if (hdr.msg_type == OC_MSG_BROADCAST && oc_decode_broadcast(&p, &bc) == OC_OK && bc.channel_id == chat) leaked = 1;
        }
        CHECK(done && !leaked);
        CHECK(pdm_say(&c, chat, "let me in", 0x62) == 0);
        CHECK(read_error(&c, &code) == 0 && code != 0);
    }

    /* Found by search for the call's people, and not for carol. */
    CHECK(chat_search(&a, "zanzibar", chat, mid) == 1);
    CHECK(chat_search(&b, "zanzibar", chat, mid) == 1);
    CHECK(chat_search(&c, "zanzibar", chat, mid) == 0);

    /* In nobody's list of conversations. */
    {
        uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_list_channels(&w, OC_PROTOCOL_VERSION) == OC_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OC_MSG_CHANNEL_LIST, &hdr, &p) == 0);
        static oc_channel_list_entry ents[OC_CHANNEL_LIST_PAGE]; uint16_t n = 0;
        CHECK(oc_decode_channel_list(&p, ents, OC_CHANNEL_LIST_PAGE, &n) == OC_OK && n > 0);
        int listed = 0;
        for (uint16_t i = 0; i < n && i < OC_CHANNEL_LIST_PAGE; i++) if (ents[i].channel_id == chat) listed = 1;
        CHECK(!listed);
    }

    /* Someone asked later is a member of it too. */
    CHECK(call_invite(&a, id, &uc, 1) == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu;",
             (unsigned long long)chat, (unsigned long long)uc);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    CHECK(chat_search(&c, "zanzibar", chat, mid) == 1);

    CHECK(call_simple(&a, OC_MSG_CALL_END, id) == 0);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

/* `s` is `t`, byte for byte. */
static int slice_eq(oc_slice s, const char *t) {
    size_t n = strlen(t);
    return s.len == n && (n == 0 || memcmp(s.ptr, t, n) == 0);
}

/* A page of `c`'s call history: its entry for `call_id`, 1 if found, 0 not. */
static int history_entry(client *c, uint64_t call_id, oc_call_hist_entry *out) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_history ch = { 0, OC_CALL_HISTORY_PAGE };
    if (oc_encode_call_history(&w, OC_PROTOCOL_VERSION, &ch) != OC_OK || send_frame(c, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_type(c, OC_MSG_CALL_HISTORY_PAGE, &hdr, &p) != 0) return -1;
    static oc_call_hist_entry ents[OC_CALL_HISTORY_PAGE];
    oc_call_history_page pg;
    if (oc_decode_call_history_page(&p, &pg, ents, OC_CALL_HISTORY_PAGE) != OC_OK) return -1;
    for (uint16_t i = 0; i < pg.count; i++) if (ents[i].call_id == call_id) { *out = ents[i]; return 1; }
    return 0;
}

static oc_call_stay g_ps[OC_CALL_PAGE_STAYS];
static oc_call_invitee g_pi[OC_CALL_PAGE_INVITEES];
static oc_call_event g_pe[OC_CALL_PAGE_EVENTS];
static oc_call_recording g_pr[OC_CALL_PAGE_RECORDINGS];
static oc_call_tline g_pl[OC_CALL_PAGE_LINES];
/* `c`'s page of `call_id` into `pg` (arrays g_p*): 0, or the refusal's code. */
static int call_page(client *c, uint64_t call_id, oc_call_page *pg) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_detail cd = { call_id, 0 };
    if (oc_encode_call_detail(&w, OC_PROTOCOL_VERSION, &cd) != OC_OK || send_frame(c, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    for (int i = 0; i < 64; i++) {
        if (read_frame_raw(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OC_MSG_ERROR) { oc_error er; return oc_decode_error(&p, &er) == OC_OK ? er.code : -1; }
        if (hdr.msg_type == OC_MSG_CALL_PAGE)
            return oc_decode_call_page(&p, pg, g_ps, g_pi, g_pe, g_pr, g_pl) == OC_OK && pg->call_id == call_id ? 0 : -1;
    }
    return -1;
}

static int call_delete(client *c, uint64_t call_id, uint8_t what, uint64_t id) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_delete cd = { call_id, what, id };
    if (oc_encode_call_delete(&w, OC_PROTOCOL_VERSION, OC_MSG_CALL_DELETE, &cd) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* A transcript line's search hit for `c`: 1 if `call_id`'s line is found. */
static int transcript_hit(client *c, const char *q, uint64_t call_id) {
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_search sq; memset(&sq, 0, sizeof sq);
    sq.query = oc_slice_str(q);
    sq.limit = 50;
    if (oc_encode_search(&w, OC_PROTOCOL_VERSION, &sq) != OC_OK || send_frame(c, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_type(c, OC_MSG_SEARCH_RESULTS, &hdr, &p) != 0) return -1;
    static oc_search_result_entry ents[64]; uint16_t n = 0; uint8_t tr = 0;
    if (oc_decode_search_results(&p, ents, 64, &n, &tr) != OC_OK) return -1;
    for (uint16_t i = 0; i < n && i < 64; i++)
        if (ents[i].call_id == call_id && ents[i].line_id != 0 && ents[i].message_id == 0) return 1;
    return 0;
}

/* Calls home and a call's page (CALLS.md §1): each person's history says how
 * they saw a call -- took part, declined, missed, asked to one running -- and
 * a call's page, with its people, times and timeline, is for those asked to it
 * and nobody else. A transcript stored through the daemon's transcript
 * function is on the page and found by search for them alone; an admin
 * deletes it, which a member may not. */
static void test_call_history(int port, const uint8_t *pin, oc_dbwriter *dbw) {
    client a, b, c, d, r;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(client_open(&c, port, pin) == 0); CHECK(do_handshake(&c) == 0);
    CHECK(client_open(&d, port, pin) == 0); CHECK(do_handshake(&d) == 0);
    CHECK(client_open(&r, port, pin) == 0); CHECK(do_handshake(&r) == 0);
    uint64_t ua = 0, ub = 0, uc = 0, ud = 0, ur = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    CHECK(do_auth(&d, "bf-reader", "pw", &ud) == 0);
    CHECK(do_auth(&r, "bf-sender", "pw", &ur) == 0);   /* asked to nothing here */
    oc_call_part parts[32]; oc_call_joined jd; oc_call_state st; uint64_t sp[32], si[32];
    uint16_t code = 0;

    /* alice asks bob and carol (three is the cap here), and the reader once
     * carol has said no; bob comes and goes; the reader never answers; roy is
     * not asked. alice renames it and ends it. */
    uint64_t two[2] = { ub, uc };
    const uint64_t id = start_call(&a, 0, 0xA1, two, 2, &jd, parts);
    CHECK(id != 0);
    CHECK(join_call(&b, id, 0xB2, &jd, parts) == 0);
    CHECK(call_simple(&b, OC_MSG_CALL_LEAVE, id) == 0);
    CHECK(call_simple(&c, OC_MSG_CALL_DECLINE, id) == 0);
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.n_invited != 0);
    CHECK(call_invite(&a, id, &ud, 1) == 0);
    CHECK(call_subject(&a, id, "margins") == 0);
    do { CHECK(read_state(&d, &st, sp, si) == 0); } while (st.subject.len != 7);
    /* While it runs, the reader is asked and has not answered -- once the
     * record has the invitation (it is written as it happens, beside the call). */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu AND user_id=%llu;",
             (unsigned long long)id, (unsigned long long)ud);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    oc_call_hist_entry e;
    CHECK(history_entry(&d, id, &e) == 1 && (e.flags & OC_CALL_HIST_PENDING) && e.end_reason == OC_CALL_RUNNING);
    CHECK(call_simple(&a, OC_MSG_CALL_END, id) == 0);
    do { CHECK(read_state(&d, &st, sp, si) == 0); } while (!st.ended);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='ended' AND subject='margins';",
             (unsigned long long)id);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));

    CHECK(history_entry(&a, id, &e) == 1 && (e.flags & OC_CALL_HIST_JOINED) && slice_eq(e.subject, "margins"));
    CHECK(e.end_reason == OC_CALL_ENDED_ALL && e.ended_at >= e.started_at && e.n_people == 2 && e.chat_channel != 0);
    CHECK(history_entry(&b, id, &e) == 1 && e.flags == OC_CALL_HIST_JOINED);
    CHECK(history_entry(&c, id, &e) == 1 && e.flags == OC_CALL_HIST_DECLINED);
    CHECK(history_entry(&d, id, &e) == 1 && e.flags == OC_CALL_HIST_MISSED);
    CHECK(history_entry(&r, id, &e) == 0);

    /* The page: bob, who took part, and the reader, who did not, see it; roy
     * is refused. */
    oc_call_page pg;
    CHECK(call_page(&b, id, &pg) == 0);
    CHECK(slice_eq(pg.subject, "margins") && pg.starter == ua && pg.end_reason == OC_CALL_ENDED_ALL);
    CHECK(pg.n_stays == 2 && pg.n_invitees == 4 && pg.n_recordings == 0 && !pg.has_transcript);
    { int b_left = 0, c_declined = 0, renamed = 0;
      for (uint16_t i = 0; i < pg.n_stays; i++) if (g_ps[i].user_id == ub && g_ps[i].left_at >= g_ps[i].joined_at) b_left = 1;
      for (uint16_t i = 0; i < pg.n_invitees; i++) if (g_pi[i].user_id == uc && g_pi[i].declined_at) c_declined = 1;
      for (uint16_t i = 0; i < pg.n_events; i++)
          if (g_pe[i].kind == OC_CALL_EV_SUBJECT && g_pe[i].user_id == ua && slice_eq(g_pe[i].detail, "margins")) renamed = 1;
      CHECK(b_left && c_declined && renamed); }
    CHECK(call_page(&d, id, &pg) == 0);
    CHECK(call_page(&r, id, &pg) == OC_ERR_NOT_A_MEMBER);

    /* A transcript, stored through the daemon's transcript function. */
    oc_transcript_line tl[2] = {
        { ub, 1000, 2500, (char *)"the quillwort margin is thin" },
        { ua, 2600, 4000, (char *)"then we raise it" },
    };
    CHECK(oc_dbwriter_call_transcript(dbw, id, "en", tl, 2) == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_transcript_lines l JOIN call_transcripts t ON t.id=l.transcript_id "
             "WHERE t.call_id=%llu;", (unsigned long long)id);
    CHECK(WAIT_UNTIL(main_db_int(q) == 2));
    CHECK(call_page(&b, id, &pg) == 0 && pg.has_transcript && pg.n_lines_total == 2 && pg.n_lines == 2);
    CHECK(slice_eq(pg.transcript_lang, "en") && g_pl[0].speaker == ub && g_pl[0].start_ms == 1000 &&
          slice_eq(g_pl[0].text, "the quillwort margin is thin"));
    CHECK(history_entry(&b, id, &e) == 1 && (e.flags & OC_CALL_HIST_TRANSCRIPT));
    /* Found by those asked, the decliner too, and not by roy. */
    CHECK(transcript_hit(&b, "quillwort", id) == 1);
    CHECK(transcript_hit(&c, "quillwort", id) == 1);
    CHECK(transcript_hit(&r, "quillwort", id) == 0);

    /* bob may not delete it; alice, an admin, may, and those asked are told. */
    CHECK(call_delete(&b, id, OC_CALL_DEL_TRANSCRIPT, 0) == 0);
    CHECK(read_error(&b, &code) == 0 && code == OC_ERR_FORBIDDEN);
    CHECK(call_delete(&a, id, OC_CALL_DEL_TRANSCRIPT, 0) == 0);
    oc_header hdr; oc_rbuf p; oc_call_delete del;
    CHECK(read_type(&b, OC_MSG_CALL_DELETED, &hdr, &p) == 0 && oc_decode_call_delete(&p, &del) == OC_OK);
    CHECK(del.call_id == id && del.what == OC_CALL_DEL_TRANSCRIPT);
    CHECK(read_type(&a, OC_MSG_CALL_DELETED, &hdr, &p) == 0);
    CHECK(call_page(&b, id, &pg) == 0 && !pg.has_transcript && pg.n_lines == 0);
    CHECK(transcript_hit(&b, "quillwort", id) == 0);
    CHECK(main_db_int(q) == 0);

    client_close(&r);
    client_close(&d);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

static int call_record(client *c, uint64_t call_id, int on) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_record m = { call_id, (uint8_t)on };
    if (oc_encode_call_record(&w, OC_PROTOCOL_VERSION, &m) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* The next roster `c` is sent: its epoch, and the Recorder's part in it (1
 * there, 0 not); -1 if none came. */
static int roster_recorder(client *c, uint32_t *epoch, int *count) {
    oc_header hdr; oc_rbuf p; oc_call_part parts[32]; oc_call_roster ro;
    if (read_type(c, OC_MSG_CALL_ROSTER, &hdr, &p) != 0 || oc_decode_call_roster(&p, &ro, parts, 32) != OC_OK) return -1;
    if (epoch) *epoch = ro.epoch;
    if (count) *count = ro.count;
    for (uint16_t i = 0; i < ro.count; i++)
        if (parts[i].flags & OC_CALL_PART_RECORDER) return parts[i].user_id == OC_CALL_RECORDER_ID ? 1 : -1;
    return 0;
}

/* The engine, as a test has it (CALLS.md §8): the stand-in codecs. */
#define CALLREC_STAND_IN (&oc_callrec_stub_codecs)

/* Recording a call (CALLS.md §8). A daemon without the engine names no
 * call-recording and refuses a recording; so does one whose admin turned it
 * off. Where it is offered, anyone in the call starts it: the Recorder joins
 * at a new epoch, marked RECORDER, not counted toward the cap; the call says
 * it is recorded, its row and spool are made, and the timeline has it. Anyone
 * stops it: the Recorder leaves at a new epoch and the recording waits to be
 * processed. */
static void test_call_recording(int port, const uint8_t *pin) {
    client a, b, c;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    oc_netloop_set_callrec(NULL);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(!g_auth_callrec);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    oc_call_part parts[32]; oc_call_joined jd; oc_call_state st; uint64_t sp[32], si[32];
    uint16_t code = 0;
    const uint64_t id = start_call(&a, 0, 0xA1, &ub, 1, &jd, parts);
    CHECK(id != 0 && join_call(&b, id, 0xB2, &jd, parts) == 0);
    const uint32_t epoch0 = jd.epoch;

    /* Not built in: refused. */
    CHECK(call_record(&a, id, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OC_ERR_RECORDING_UNAVAILABLE);
    /* Built in, turned off by an admin: not offered, and refused. */
    oc_netloop_set_callrec(CALLREC_STAND_IN);
    char cfgerr[128];
    setenv("OPENCHIME_CALL_RECORDING", "off", 1);
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(client_open(&c, port, pin) == 0 && do_handshake(&c) == 0 && do_auth(&c, "carol", "pw", &uc) == 0);
    CHECK(!g_auth_callrec);
    client_close(&c);
    CHECK(call_record(&a, id, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OC_ERR_RECORDING_UNAVAILABLE);
    /* On: offered. */
    unsetenv("OPENCHIME_CALL_RECORDING");
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(client_open(&c, port, pin) == 0 && do_handshake(&c) == 0 && do_auth(&c, "carol", "pw", &uc) == 0);
    CHECK(g_auth_callrec);

    /* bob starts it: alice's roster has the Recorder at a new epoch, and the
     * call says it is recorded. */
    CHECK(call_record(&b, id, 1) == 0);
    uint32_t e1 = 0; int count = 0;
    int got = 0;
    for (int i = 0; i < 4 && got != 1; i++) got = roster_recorder(&a, &e1, &count);
    CHECK(got == 1 && e1 > epoch0 && count == 3);
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (!(st.flags & OC_CALL_STATE_RECORDING));
    CHECK(st.n_parts == 2);                                /* the people: the Recorder is not one */
    CHECK(st.rec_by == ub);                                /* and who is recording it */
    char q[300];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state='recording' "
             "AND started_by=%llu AND spool LIKE '%%/recordings/' || id;", (unsigned long long)id, (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='record_on' AND user_id=%llu;",
             (unsigned long long)id, (unsigned long long)ub);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    {   /* its spool, made */
        char path[700];
        snprintf(q, sizeof q, "SELECT id FROM call_recordings WHERE call_id=%llu;", (unsigned long long)id);
        snprintf(path, sizeof path, "%s/recordings/%d/meta", tpath("data"), main_db_int(q));
        struct stat sb;
        CHECK(stat(path, &sb) == 0 && sb.st_size == 30);
        /* ...and who is in it and asked, for its picture: both of them, by name
         * (oc_callrec_person: user, name length, name, key length, key). */
        snprintf(path, sizeof path, "%s/recordings/%d/people", tpath("data"), main_db_int(q));
        CHECK(WAIT_UNTIL(stat(path, &sb) == 0 && sb.st_size >= 2 * (9 + 1)));
    }
    /* Not counted toward the cap (three here): carol, asked, gets in beside
     * the two people and the Recorder. */
    CHECK(call_invite(&a, id, &uc, 1) == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (st.call_id != id);
    CHECK(st.flags & OC_CALL_STATE_RECORDING);              /* told on being asked */
    CHECK(join_call(&c, id, 0xC3, &jd, parts) == 0 && jd.count == 4);
    { int rec = 0; for (uint16_t i = 0; i < jd.count; i++) if (parts[i].flags & OC_CALL_PART_RECORDER) rec = 1; CHECK(rec); }

    /* alice stops it: a new epoch without it; the recording waits to be
     * processed (the worker held, so it is seen waiting). */
    oc_netloop_hold_callrec(1);
    CHECK(call_record(&a, id, 0) == 0);
    got = -1;
    for (int i = 0; i < 6 && got != 0; i++) got = roster_recorder(&b, &e1, &count);
    CHECK(got == 0 && count == 3);
    do { CHECK(read_state(&b, &st, sp, si) == 0); } while (st.flags & OC_CALL_STATE_RECORDING);
    CHECK(st.rec_by == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state='processing' "
             "AND stopped_at_ms >= started_at_ms;", (unsigned long long)id);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='record_off' AND user_id=%llu;",
             (unsigned long long)id, (unsigned long long)ua);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    oc_netloop_hold_callrec(0);
    /* Nobody here sent a sound or a picture: there is nothing to make, so it
     * is closed as failed, with why, and its spool is gone. (A recording made
     * is test_client_core's, where the clients send.) */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state='failed' "
             "AND spool IS NULL AND attachment_id IS NULL AND length(error) > 0;", (unsigned long long)id);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    {
        char path[700];
        snprintf(q, sizeof q, "SELECT id FROM call_recordings WHERE call_id=%llu;", (unsigned long long)id);
        snprintf(path, sizeof path, "%s/recordings/%d", tpath("data"), main_db_int(q));
        struct stat sb;
        CHECK(stat(path, &sb) != 0);
    }
    /* A stop with nothing recording is nothing; someone outside the call may not. */
    CHECK(call_record(&a, id, 0) == 0);
    CHECK(call_simple(&a, OC_MSG_CALL_END, id) == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (!st.ended);
    CHECK(call_record(&c, id, 1) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OC_ERR_NOT_IN_CALL);

    oc_netloop_set_callrec(NULL);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

/* A daemon started over a database with a call left open (CALLS.md §1): the
 * call ends by a stop, at the last thing it recorded, with every stay closed,
 * and the message it left says it ended. */
static void test_calls_closed_at_start(void) {
    db_unlink("itest_callstop.db");
    oc_dbwriter *dbw = oc_dbwriter_start(tpath("itest_callstop.db"));
    CHECK(dbw != NULL);
    if (!dbw) return;
    CHECK(oc_dbwriter_register_local(dbw, "alice", "pw-alice", OC_ROLE_OWNER, 2048) != 0);
    oc_dbwriter_stop(dbw);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(tpath("itest_callstop.db"), &db) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO calls(id, subject, starter, from_channel, started_at_ms) "
        "  SELECT 1, 'standup', id, 1, 1000 FROM users WHERE subject LIKE '%alice';"
        "INSERT INTO call_participants(call_id, user_id, joined_at_ms) SELECT 1, starter, 1000 FROM calls;"
        "INSERT INTO call_events(call_id, at_ms, user_id, kind) SELECT 1, 61000, starter, 'camera_on' FROM calls;"
        "INSERT INTO messages(channel_id, author_id, body, created_at_ms, kind, call_id) "
        "  SELECT 1, starter, 'alice started a call: standup', 1000, 1, 1 FROM calls;",
        NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    dbw = oc_dbwriter_start(tpath("itest_callstop.db"));
    CHECK(dbw != NULL);
    if (dbw) oc_dbwriter_stop(dbw);
    db = NULL;
    CHECK(sqlite3_open(tpath("itest_callstop.db"), &db) == SQLITE_OK);
    sqlite3_stmt *st = NULL;
    CHECK(sqlite3_prepare_v2(db,
        "SELECT (SELECT COUNT(*) FROM calls WHERE id=1 AND end_reason='stopped' AND ended_at_ms=61000),"
        "       (SELECT COUNT(*) FROM call_participants WHERE call_id=1 AND left_at_ms=61000),"
        "       (SELECT COUNT(*) FROM messages WHERE call_id=1 AND body LIKE '%(ended after 1 minute)');",
        -1, &st, NULL) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_int(st, 0) == 1 && sqlite3_column_int(st, 1) == 1 && sqlite3_column_int(st, 2) == 1);
    sqlite3_finalize(st);
    sqlite3_close(db);
    db_unlink("itest_callstop.db");
}

/* Calls over the wire (REQ-150-152, REQ-301-305, CALLS.md §1): a start with a
 * subject and invitations and no conversation; joining, only for invitees; the
 * roster with slots, keys and epochs; sealed keys forwarded only between
 * participants for the current epoch; the cap; declining; a rename; ending;
 * no missed-call line; one call per connection; two calls at once; and
 * CALL_STATE to a call's participants and invitees and nobody else. */
static void test_call_vertical(int port, const uint8_t *pin) {
    client a, b, c, d;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(client_open(&c, port, pin) == 0); CHECK(do_handshake(&c) == 0);
    CHECK(client_open(&d, port, pin) == 0); CHECK(do_handshake(&d) == 0);
    uint64_t ua = 0, ub = 0, uc = 0, ud = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    CHECK(do_auth(&d, "bf-reader", "pw", &ud) == 0);

    oc_header hdr; oc_rbuf p; oc_call_part parts[32]; uint64_t sp[32], si[32];
    oc_call_state st; uint16_t code = 0;

    /* No subject, no call. */
    uint64_t inv_b[1] = { ub };
    CHECK(call_start(&a, 0, "   ", 0xA1, inv_b, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OC_ERR_CALL_SUBJECT);

    /* alice starts "standup", asking bob: she is in it alone, at slot 0, epoch 1. */
    oc_call_joined jd;
    uint64_t call_id = start_call(&a, 0, 0xA1, inv_b, 1, &jd, parts);
    CHECK(call_id != 0 && jd.count == 1 && parts[0].user_id == ua && jd.slot == 0);
    CHECK(jd.epoch == 1 && jd.starter == ua && jd.started_at > 0);
    CHECK(parts[0].device_key[0] == 0xA1);
    /* Its row: the subject, the starter, no conversation, running; alice and
     * bob its invitees. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND subject='standup' AND starter=%llu "
             "AND from_channel IS NULL AND ended_at_ms IS NULL;", (unsigned long long)call_id, (unsigned long long)ua);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu;", (unsigned long long)call_id);
    CHECK(main_db_int(q) == 2);

    /* bob hears of it: a CALL_STATE naming its subject, alice in it, himself invited. */
    CHECK(read_state(&b, &st, sp, si) == 0);
    CHECK(st.call_id == call_id && st.starter == ua && !st.ended && st.from_channel == 0);
    CHECK(st.subject.len == 7 && memcmp(st.subject.ptr, "standup", 7) == 0);
    CHECK(st.n_parts == 1 && sp[0] == ua && st.n_invited == 1 && si[0] == ub);

    /* carol was not asked: she may not join, and has been told nothing. */
    CHECK(call_join(&c, call_id, 0xC3) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OC_ERR_NOT_A_MEMBER);
    CHECK(count_frames(&c, OC_MSG_CALL_STATE, 0, 0, NULL, 1, 0) == 0);

    /* bob joins: two participants, epoch 2, each with a key and a slot of its
     * own; alice's roster says the same, and the invitation is taken. */
    CHECK(join_call(&b, call_id, 0xB2, &jd, parts) == 0);
    CHECK(jd.count == 2 && jd.epoch == 2 && jd.slot == 1 && jd.starter == ua);
    CHECK(read_type(&a, OC_MSG_CALL_ROSTER, &hdr, &p) == 0);
    oc_call_roster ro; CHECK(oc_decode_call_roster(&p, &ro, parts, 32) == OC_OK);
    CHECK(ro.count == 2 && ro.epoch == 2 && ro.call_id == call_id);
    int seen_b = 0;
    for (int i = 0; i < ro.count; i++) if (parts[i].user_id == ub && parts[i].device_key[5] == 0xB2) seen_b = 1;
    CHECK(seen_b);
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.n_parts != 2);
    CHECK(st.n_invited == 0);

    /* Sealed keys: alice's copy for bob reaches bob; a copy for carol, who is
     * not in the call, reaches nobody; a copy for an old epoch is dropped. */
    {
        uint8_t s1[OC_CALL_SEALED_LEN], s2[OC_CALL_SEALED_LEN], s3[OC_CALL_SEALED_LEN];
        memset(s1, 0x11, sizeof s1); memset(s2, 0x22, sizeof s2); memset(s3, 0x33, sizeof s3);
        uint8_t buf[512]; oc_wbuf w;
        oc_call_key_entry stale_e[1] = { { ub, { s3, sizeof s3 } } };
        oc_call_key stale = { call_id, 1, 1, stale_e };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_call_key(&w, OC_PROTOCOL_VERSION, &stale) == OC_OK && send_frame(&a, buf, w.len) == 0);
        oc_call_key_entry e[2] = { { uc, { s2, sizeof s2 } }, { ub, { s1, sizeof s1 } } };
        oc_call_key ck = { call_id, 2, 2, e };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_call_key(&w, OC_PROTOCOL_VERSION, &ck) == OC_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&b, OC_MSG_CALL_KEY_FOR, &hdr, &p) == 0);
        oc_call_key_for kf; CHECK(oc_decode_call_key_for(&p, &kf) == OC_OK);
        CHECK(kf.sender == ua && kf.epoch == 2 && kf.call_id == call_id);
        CHECK(kf.sealed.len == OC_CALL_SEALED_LEN && kf.sealed.ptr[0] == 0x11);   /* not the stale 0x33 */
        /* carol is not in the call, so she may not send keys into it. */
        oc_call_key_entry ce[1] = { { ua, { s2, sizeof s2 } } };
        oc_call_key cck = { call_id, 2, 1, ce };
        oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_call_key(&w, OC_PROTOCOL_VERSION, &cck) == OC_OK && send_frame(&c, buf, w.len) == 0);
        CHECK(read_error(&c, &code) == 0 && code == OC_ERR_NOT_IN_CALL);
    }

    /* The cap is 3 here: two in the call and two invited would be four. */
    uint64_t two[2] = { uc, ud };
    CHECK(call_invite(&a, call_id, two, 2) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OC_ERR_CALL_FULL);
    CHECK(call_invite(&b, call_id, two, 1) == 0);               /* anyone in the call may invite */
    CHECK(read_state(&c, &st, sp, si) == 0 && st.n_invited == 1 && si[0] == uc && st.call_id == call_id);
    CHECK(call_simple(&c, OC_MSG_CALL_DECLINE, call_id) == 0);  /* carol declines */
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.n_invited != 0);
    CHECK(st.n_parts == 2);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu AND user_id=%llu "
             "AND invited_by=%llu AND declined_at_ms IS NOT NULL;",
             (unsigned long long)call_id, (unsigned long long)uc, (unsigned long long)ub);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    /* A full call refuses a join: d, asked, fills it; then carol -- asked once,
     * so she may -- cannot get in. */
    CHECK(call_invite(&a, call_id, &ud, 1) == 0);
    CHECK(read_state(&d, &st, sp, si) == 0 && st.call_id == call_id);
    CHECK(join_call(&d, call_id, 0xD4, &jd, parts) == 0);
    CHECK(call_join(&c, call_id, 0xC3) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OC_ERR_CALL_FULL);
    CHECK(call_simple(&d, OC_MSG_CALL_LEAVE, call_id) == 0);

    /* Anyone in it may rename it; everyone asked is told; the rename is on its
     * timeline. A blank one is refused. */
    CHECK(call_subject(&b, call_id, "") == 0);
    CHECK(read_error(&b, &code) == 0 && code == OC_ERR_CALL_SUBJECT);
    CHECK(call_subject(&b, call_id, "standup, moved") == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (st.subject.len != 14);
    CHECK(memcmp(st.subject.ptr, "standup, moved", 14) == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='subject' AND user_id=%llu "
             "AND detail='standup, moved';", (unsigned long long)call_id, (unsigned long long)ub);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND subject='standup, moved';", (unsigned long long)call_id);
    CHECK(main_db_int(q) == 1);

    /* Only the starter ends it; a leave naming another call is nothing. */
    CHECK(call_simple(&b, OC_MSG_CALL_END, call_id) == 0);
    CHECK(read_error(&b, &code) == 0 && code == OC_ERR_NOT_CALL_STARTER);
    CHECK(call_simple(&b, OC_MSG_CALL_LEAVE, call_id + 999) == 0);
    /* bob disconnects: his seat is held for the rejoin grace (a short one here,
     * set by the suite), then alice's roster drops to herself in a new epoch
     * (REQ-152). */
    client_close(&b);
    uint32_t last_epoch = 0;
    for (int i = 0; i < 4; i++) {
        CHECK(read_type(&a, OC_MSG_CALL_ROSTER, &hdr, &p) == 0);
        CHECK(oc_decode_call_roster(&p, &ro, parts, 32) == OC_OK);
        last_epoch = ro.epoch;
        if (ro.count == 1) break;
    }
    /* joins 1,2,3(d); leaves 4(d); bob's connection 5 (his seat held, away), his seat gone 6 */
    CHECK(ro.count == 1 && parts[0].user_id == ua && last_epoch == 6);

    /* alice ends it for everyone: carol, asked once, is told it is over, and
     * the record says how. */
    CHECK(call_simple(&a, OC_MSG_CALL_END, call_id) == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (!st.ended && st.call_id == call_id);
    CHECK(st.ended && st.call_id == call_id);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='ended' AND ended_at_ms>=started_at_ms;",
             (unsigned long long)call_id);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL;",
             (unsigned long long)call_id);
    CHECK(main_db_int(q) == 0);

    /* A start nobody takes: alice asks carol and leaves. The call ends as
     * left, and no missed-call line is written anywhere. */
    int lines = main_db_int("SELECT COUNT(*) FROM messages WHERE kind=1;");
    uint64_t missed = start_call(&a, 0, 0xA1, &uc, 1, &jd, parts);
    CHECK(missed != 0 && missed != call_id);
    CHECK(call_simple(&a, OC_MSG_CALL_LEAVE, missed) == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (st.call_id != missed || !st.ended);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='left';", (unsigned long long)missed);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE kind=1;") == lines);

    /* One call per connection: alice in one call, then starting another --
     * the first ends (she was alone in it). */
    uint64_t first = start_call(&a, 0, 0xA1, NULL, 0, &jd, parts);
    CHECK(first != 0);
    CHECK(call_start(&a, 0, "second", 0xA1, NULL, 0) == 0);
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.call_id != first || !st.ended);
    CHECK(read_type(&a, OC_MSG_CALL_JOINED, &hdr, &p) == 0);
    CHECK(oc_decode_call_joined(&p, &jd, parts, 32) == OC_OK && jd.call_id != first);
    uint64_t second = jd.call_id;

    /* Two calls at once, with different people: alice's, and carol's with d.
     * Neither hears of the other's. */
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.call_id != second);   /* hers, as it starts */
    uint64_t other = start_call(&c, 0, 0xC3, &ud, 1, &jd, parts);
    CHECK(other != 0 && other != second);
    CHECK(join_call(&d, other, 0xD4, &jd, parts) == 0 && jd.count == 2);
    CHECK(count_frames(&a, OC_MSG_CALL_STATE, 0, 0, NULL, 1, 0) == 0);   /* fenced: nothing about carol's */
    /* ...and joining a second call leaves the first: d moves to alice's. */
    CHECK(call_invite(&a, second, &ud, 1) == 0);
    CHECK(read_state(&d, &st, sp, si) == 0);
    while (st.call_id != second) CHECK(read_state(&d, &st, sp, si) == 0);
    CHECK(join_call(&d, second, 0xD5, &jd, parts) == 0 && jd.count == 2);
    { int rc = -1; for (int i = 0; i < 4 && rc != 1; i++) rc = next_roster_count(&c); CHECK(rc == 1); }   /* carol alone in hers */
    CHECK(call_simple(&c, OC_MSG_CALL_END, other) == 0);
    CHECK(call_simple(&a, OC_MSG_CALL_END, second) == 0);

    client_close(&d);
    client_close(&c);
    client_close(&a);
}

/* Who is told a call's state (CALLS.md §1): every connection of its
 * participants and invitees, each once -- alice's second device included,
 * though she is both the starter and a participant -- and nobody else. A call
 * started from a conversation carol belongs to, without her: she is sent the
 * message it leaves there, and nothing of the call itself. */
static void test_call_state_audience(int port, const uint8_t *pin) {
    client a1, a2, c;
    CHECK(client_open(&a1, port, pin) == 0); CHECK(do_handshake(&a1) == 0);
    CHECK(client_open(&a2, port, pin) == 0); CHECK(do_handshake(&a2) == 0);
    CHECK(client_open(&c, port, pin) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, uc = 0;
    CHECK(do_auth(&a1, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&a2, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    oc_header hdr; oc_rbuf p;
    oc_call_joined jd; oc_call_part parts[32];
    uint64_t id = start_call(&a1, OC_DEFAULT_CHANNEL, 0xA1, NULL, 0, &jd, parts);
    CHECK(id != 0);
    CHECK(call_simple(&a1, OC_MSG_CALL_END, id) == 0);

    /* Each of alice's connections: the start, then the end, and no copy of
     * either -- a second copy of the start would come before the end. */
    client *mine[2] = { &a1, &a2 };
    for (int k = 0; k < 2; k++) {
        oc_call_state st; uint64_t sp[32], si[32];
        do { CHECK(read_state(mine[k], &st, sp, si) == 0); } while (st.call_id != id);
        CHECK(!st.ended && st.n_parts == 1 && sp[0] == ua && st.from_channel == OC_DEFAULT_CHANNEL);
        CHECK(read_state(mine[k], &st, sp, si) == 0);
        CHECK(st.call_id == id && st.ended);
    }
    /* carol: the call's message in #general, and nothing about the call. Her
     * END for it is refused, and nothing about the call comes before that
     * answer. */
    CHECK(call_simple(&c, OC_MSG_CALL_END, id) == 0);
    int told = 0, answered = 0, message = 0;
    for (int i = 0; i < 64 && !answered; i++) {
        if (read_frame_raw(&c, &hdr, &p) != 0) break;
        if (hdr.msg_type == OC_MSG_ERROR) answered = 1;
        if (hdr.msg_type == OC_MSG_BROADCAST) {
            oc_broadcast b;
            if (oc_decode_broadcast(&p, &b) == OC_OK && b.call_id == id) message = 1;
        }
        if (hdr.msg_type == OC_MSG_CALL_STATE) {
            oc_call_state st; uint64_t sp[32], si[32];
            if (oc_decode_call_state(&p, &st, sp, 32, si, 32) == OC_OK && st.call_id == id) told = 1;
        }
    }
    CHECK(answered && message && !told);
    client_close(&c);
    client_close(&a2);
    client_close(&a1);
}

static int call_share(client *c, uint64_t call_id, int on) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_share m = { call_id, (uint8_t)on };
    if (oc_encode_call_share(&w, OC_PROTOCOL_VERSION, &m) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* The next CALL_STATE for `call_id` whose sharer is `sharer`, passing over the
 * earlier ones; -1 if it never comes. */
static int wait_sharer(client *c, uint64_t call_id, uint64_t sharer, oc_call_state *st) {
    uint64_t sp[32], si[32];
    for (int i = 0; i < 16; i++) {
        if (read_state(c, st, sp, si) != 0) return -1;
        if (st->call_id == call_id && st->sharer == sharer) return 0;
    }
    return -1;
}

static int call_camera(client *c, uint64_t call_id, int on) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_camera m = { call_id, (uint8_t)on };
    if (oc_encode_call_camera(&w, OC_PROTOCOL_VERSION, &m) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

static int call_video_sub(client *c, uint64_t call_id, int all, const uint64_t *users, uint16_t n) {
    uint8_t buf[512]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_video_sub m = { call_id, (uint8_t)all, n, users };
    if (oc_encode_call_video_sub(&w, OC_PROTOCOL_VERSION, &m) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* The next CALL_ROSTER: its epoch, and whether `user` is in it with the camera
 * flag (1), without (0), or not in it (-1). -2 if none comes. */
static int roster_camera(client *c, uint64_t user, uint32_t *epoch, int *away) {
    oc_header hdr; oc_rbuf p; oc_call_part parts[32]; oc_call_roster ro;
    if (read_type(c, OC_MSG_CALL_ROSTER, &hdr, &p) != 0 || oc_decode_call_roster(&p, &ro, parts, 32) != OC_OK) return -2;
    if (epoch) *epoch = ro.epoch;
    for (uint16_t i = 0; i < ro.count; i++)
        if (parts[i].user_id == user) {
            if (away) *away = (parts[i].flags & OC_CALL_PART_AWAY) != 0;
            return (parts[i].flags & OC_CALL_PART_CAMERA) != 0;
        }
    return -1;
}

/* Cameras' signalling and relaying (REQ-160): someone outside the call refused
 * both frames; a camera's packets relayed only while it is on; CALL_CAMERA
 * marking the roster for everyone in the same epoch; a subscription to nobody,
 * then to the sender, honoured by the relay while audio still flows; and a
 * rejoin and a disconnect turning the camera off. */
static void test_call_camera(int port, const uint8_t *pin, uint16_t audio_port) {
    client a, b, c;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(client_open(&c, port, pin) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    oc_call_part parts[32]; oc_call_joined jd;
    uint16_t code = 0;
    uint8_t atok[OC_AUDIO_TOKEN_RAND], btok[OC_AUDIO_TOKEN_RAND];

    const uint64_t ch = start_call(&a, 0, 0xA1, &ub, 1, &jd, parts);   /* the call, by its id */
    CHECK(ch != 0 && jd.token.len == OC_AUDIO_TOKEN_RAND);
    memcpy(atok, jd.token.ptr, OC_AUDIO_TOKEN_RAND);
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0 && jd.token.len == OC_AUDIO_TOKEN_RAND);
    memcpy(btok, jd.token.ptr, OC_AUDIO_TOKEN_RAND);
    uint32_t epoch = jd.epoch, e2 = 0;
    for (uint16_t i = 0; i < jd.count; i++) CHECK(!(parts[i].flags & OC_CALL_PART_CAMERA));
    CHECK(roster_camera(&a, ub, NULL, NULL) == 0);           /* alice hears bob joined */

    /* carol is not in the call: neither frame is hers to send. */
    CHECK(call_camera(&c, ch, 1) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OC_ERR_NOT_IN_CALL);
    CHECK(call_video_sub(&c, ch, 1, NULL, 0) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OC_ERR_NOT_IN_CALL);

    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sb = mk_udp_client();
    uint64_t sender; uint16_t seq; char body[64];
    udp_send_audio(sb, &relay, btok, 0, NULL);
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) >= 0);
    udp_send_audio(sa, &relay, atok, 0, NULL);
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) >= 0);

    /* Off: alice's camera packet goes nowhere; what bob has first is her voice. */
    udp_send_stream(sa, &relay, atok, OC_AUDIO_TOKEN_RAND, 1, OC_CALL_STREAM_CAMERA, "face0");
    udp_send_audio(sa, &relay, atok, 2, "voice");
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) == 5 && seq == 2 && g_udp_stream == OC_CALL_STREAM_AUDIO);

    /* On: both are told, in the same epoch, and bob has her camera. */
    CHECK(call_camera(&a, ch, 1) == 0);
    CHECK(roster_camera(&b, ua, &e2, NULL) == 1 && e2 == epoch);
    CHECK(roster_camera(&a, ua, &e2, NULL) == 1 && e2 == epoch);
    udp_send_stream(sa, &relay, atok, OC_AUDIO_TOKEN_RAND, 3, OC_CALL_STREAM_CAMERA, "face1");
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) == 5 && sender == ua && seq == 3 &&
          g_udp_stream == OC_CALL_STREAM_CAMERA && memcmp(body, "face1", 5) == 0);

    /* bob takes nobody's camera. His own camera going on after it is the sign
     * the daemon has his subscription: it handles his frames in order. Then
     * alice's camera does not reach him, and her voice does. */
    CHECK(call_video_sub(&b, ch, 0, NULL, 0) == 0);
    CHECK(call_camera(&b, ch, 1) == 0);
    CHECK(roster_camera(&b, ub, NULL, NULL) == 1);
    CHECK(roster_camera(&a, ub, NULL, NULL) == 1);
    udp_send_stream(sa, &relay, atok, OC_AUDIO_TOKEN_RAND, 4, OC_CALL_STREAM_CAMERA, "face2");
    udp_send_audio(sa, &relay, atok, 5, "words");
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) == 5 && seq == 5 && g_udp_stream == OC_CALL_STREAM_AUDIO);
    /* ...and alice, who takes every camera, has bob's. */
    udp_send_stream(sb, &relay, btok, OC_AUDIO_TOKEN_RAND, 6, OC_CALL_STREAM_CAMERA, "bobface");
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) == 7 && sender == ub && g_udp_stream == OC_CALL_STREAM_CAMERA);

    /* bob takes alice's again, by name. */
    CHECK(call_video_sub(&b, ch, 0, &ua, 1) == 0);
    CHECK(call_camera(&b, ch, 0) == 0);
    CHECK(roster_camera(&b, ub, NULL, NULL) == 0);
    CHECK(roster_camera(&a, ub, NULL, NULL) == 0);
    udp_send_stream(sa, &relay, atok, OC_AUDIO_TOKEN_RAND, 7, OC_CALL_STREAM_CAMERA, "face3");
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) == 5 && seq == 7 && g_udp_stream == OC_CALL_STREAM_CAMERA);

    /* alice rejoins: a new epoch, and her camera off. */
    CHECK(join_call(&a, ch, 0xA1, &jd, parts) == 0 && jd.epoch > epoch);
    for (uint16_t i = 0; i < jd.count; i++) CHECK(!(parts[i].flags & OC_CALL_PART_CAMERA));
    CHECK(roster_camera(&b, ua, &e2, NULL) == 0 && e2 == jd.epoch);

    /* bob turns his on and drops his connection: his seat is held, and his
     * camera is off. */
    CHECK(call_camera(&b, ch, 1) == 0);
    CHECK(roster_camera(&a, ub, NULL, NULL) == 1);
    client_close(&b);
    int away = 0;
    CHECK(roster_camera(&a, ub, NULL, &away) == 0 && away);

    /* Each camera on and off is on the call's timeline, with whose it was. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='camera_on' AND user_id=%llu;",
             (unsigned long long)ch, (unsigned long long)ua);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='camera_off' AND user_id=%llu;",
             (unsigned long long)ch, (unsigned long long)ub);
    CHECK(WAIT_UNTIL(main_db_int(q) == 2));   /* turned off, and gone with his connection */
    CHECK(call_simple(&a, OC_MSG_CALL_END, ch) == 0);
    close(sa); close(sb);
    client_close(&c);
    client_close(&a);
}

/* Screen sharing's signalling (REQ-161): each participant's codecs on the
 * roster; a share named on CALL_STATE; a start taking over from the sharer; a
 * stop from someone not sharing changing nothing; a sharer who leaves or
 * disconnects no longer sharing; and someone outside the call refused. */
static void test_call_share(int port, const uint8_t *pin) {
    client a, b, c;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(client_open(&c, port, pin) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    oc_call_part parts[32]; oc_call_joined jd; oc_call_state st;
    uint16_t code = 0;

    /* alice asks bob and carol; carol stays out of it, though she is told. */
    uint64_t both[2] = { ub, uc };
    const uint64_t ch = start_call(&a, 0, 0xA1, both, 2, &jd, parts);
    uint64_t call_id = ch;
    CHECK(ch != 0);
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0 && jd.count == 2);
    CHECK(parts[0].codecs == OC_CALL_CODEC_VP9 && parts[1].codecs == OC_CALL_CODEC_VP9);

    /* carol is not in the call: she cannot share into it. */
    CHECK(call_share(&c, ch, 1) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OC_ERR_NOT_IN_CALL);

    /* alice shares; everyone told, carol too (she is asked). */
    CHECK(call_share(&a, ch, 1) == 0);
    CHECK(wait_sharer(&b, call_id, ua, &st) == 0 && !st.ended);
    CHECK(wait_sharer(&c, call_id, ua, &st) == 0);
    /* bob takes over; alice learns she is no longer sharing. */
    CHECK(call_share(&b, ch, 1) == 0);
    CHECK(wait_sharer(&a, call_id, ub, &st) == 0);
    /* alice's stop is not bob's: nothing changes, so the next state anyone sees
     * is bob's own stop. */
    CHECK(call_share(&a, ch, 0) == 0);
    CHECK(call_share(&b, ch, 0) == 0);
    { uint64_t sp[32], si[32];
      CHECK(read_state(&c, &st, sp, si) == 0 && st.sharer == ub);      /* the take-over */
      CHECK(read_state(&c, &st, sp, si) == 0 && st.sharer == 0 && st.n_parts == 2); }

    /* A sharer who leaves stops sharing. */
    CHECK(call_share(&b, ch, 1) == 0);
    CHECK(wait_sharer(&a, call_id, ub, &st) == 0);
    CHECK(call_simple(&b, OC_MSG_CALL_LEAVE, ch) == 0);
    CHECK(wait_sharer(&a, call_id, 0, &st) == 0 && st.n_parts == 1);
    /* ...and so does one who disconnects. */
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0);
    CHECK(call_share(&b, ch, 1) == 0);
    CHECK(wait_sharer(&a, call_id, ub, &st) == 0);
    client_close(&b);
    /* At once, though bob's seat is held for his rejoin; the seat goes at the
     * grace. */
    CHECK(wait_sharer(&a, call_id, 0, &st) == 0 && st.n_parts == 2);
    { uint64_t sp[32], si[32];
      for (int i = 0; i < 8 && st.n_parts != 1; i++) CHECK(read_state(&a, &st, sp, si) == 0);
      CHECK(st.call_id == call_id && st.n_parts == 1); }

    /* Each share started and stopped is on the timeline. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='share_on' AND user_id=%llu;",
             (unsigned long long)ch, (unsigned long long)ub);
    CHECK(WAIT_UNTIL(main_db_int(q) == 3));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='share_off';",
             (unsigned long long)ch);
    CHECK(WAIT_UNTIL(main_db_int(q) == 4));   /* alice's taken over, bob's stopped, left, disconnected */
    CHECK(call_simple(&a, OC_MSG_CALL_END, ch) == 0);
    client_close(&c);
    client_close(&a);
}


/* The roster `c` is sent next, its count; -1 if none comes in the read timeout. */
static int next_roster(client *c, oc_call_roster *ro, oc_call_part *parts) {
    oc_header hdr; oc_rbuf p;
    if (read_type(c, OC_MSG_CALL_ROSTER, &hdr, &p) != 0) return -1;
    return oc_decode_call_roster(&p, ro, parts, 32) == OC_OK ? ro->count : -1;
}

/* Join call `call_id` as `user`, on a fresh connection; the CALL_JOINED is
 * decoded into `jd`. */
static int rejoin_as(client *c, int port, const uint8_t *pin, const char *user, const char *pw,
                     uint64_t call_id, uint8_t key, oc_call_joined *jd, oc_call_part *parts) {
    uint64_t uid = 0;
    if (client_open(c, port, pin) != 0 || do_handshake(c) != 0 || do_auth(c, user, pw, &uid) != 0) return -1;
    return join_call(c, call_id, key, jd, parts);
}

/* A lost connection's seat is held for its rejoin (REQ-152, PROTOCOL.md §5.17):
 * the rest see no change until the grace runs out; a rejoin from a new
 * connection inside it takes the seat back in the same call, a new epoch; past
 * it the seat goes as a leave would; and a call whose members all lose their
 * connection together survives if they come back, and ends at the grace if
 * they do not. */
static void test_call_rejoin_grace(int port, const uint8_t *pin) {
    client a, b, o;
    oc_header hdr; oc_rbuf p; oc_call_part parts[32]; oc_call_roster ro; oc_call_joined jd;
    uint64_t sp[32], si[32]; oc_call_state st;
    /* The clock held, so the grace runs out when the test says so: a long one
     * is never reached, a short one is passed by advancing the clock. */
    oc_clock_hold(oc_clock_mono_ms(), oc_clock_wall_ms());
    const int long_grace = 5000, short_grace = 300;
    oc_netloop_set_call_grace_ms(long_grace);
    uint64_t ub = 0;
    {
        client t; uint64_t ut = 0;
        CHECK(client_open(&t, port, pin) == 0 && do_handshake(&t) == 0 && do_auth(&t, "bob", "pw-bob", &ub) == 0);
        client_close(&t);
        (void)ut;
    }
    uint64_t ua = 0;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t call_id = start_call(&a, 0, 0xA1, &ub, 1, &jd, parts);
    CHECK(call_id != 0);
    CHECK(rejoin_as(&b, port, pin, "bob", "pw-bob", call_id, 0xB1, &jd, parts) == 0);
    CHECK(jd.call_id == call_id && jd.count == 2);
    uint32_t epoch = jd.epoch;
    CHECK(next_roster(&a, &ro, parts) == 2);

    /* bob's connection goes: his seat is held -- still in alice's roster, marked
     * away, in a new epoch -- and nothing more until the grace. */
    client_close(&b);
    CHECK(next_roster(&a, &ro, parts) == 2 && ro.epoch == epoch + 1);
    { int away_b = 0, away_a = 0;
      for (int i = 0; i < ro.count; i++) {
          if (parts[i].device_key[0] == 0xB1) away_b = (parts[i].flags & OC_CALL_PART_AWAY) != 0;
          if (parts[i].device_key[0] == 0xA1) away_a = (parts[i].flags & OC_CALL_PART_AWAY) != 0;
      }
      CHECK(away_b && !away_a); }
    CHECK(count_frames(&a, OC_MSG_CALL_ROSTER, 0, 0, NULL, 1, 0) == 0);   /* fenced: nothing more */

    /* bob is back on a new connection: what he is told at sign-in still has him
     * in the call, and his join takes the seat -- the same call, a new epoch,
     * his new key on alice's roster, and nobody away. */
    CHECK(rejoin_as(&b, port, pin, "bob", "pw-bob", call_id, 0xB2, &jd, parts) == 0);
    CHECK(jd.call_id == call_id && jd.count == 2 && jd.epoch == epoch + 2);
    /* Back within the held seat: the same stay, not a second one. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND user_id=%llu;",
             (unsigned long long)call_id, (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);
    CHECK(next_roster(&a, &ro, parts) == 2 && ro.epoch == epoch + 2);
    { int fresh = 0, away = 0;
      for (int i = 0; i < ro.count; i++) {
          if (parts[i].device_key[0] == 0xB2) fresh = 1;
          if (parts[i].flags & OC_CALL_PART_AWAY) away = 1;
      }
      CHECK(fresh && !away); }

    /* bob goes again and does not come back: away, then at the grace his seat goes. */
    oc_netloop_set_call_grace_ms(short_grace);
    client_close(&b);
    CHECK(next_roster(&a, &ro, parts) == 2);
    oc_clock_advance(short_grace + 500);   /* past the grace and the loop's 500 ms sweep */
    CHECK(next_roster(&a, &ro, parts) == 1 && parts[0].device_key[0] == 0xA1 && !parts[0].flags);
    /* ...which closes his stay. */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND user_id=%llu "
             "AND left_at_ms IS NOT NULL;", (unsigned long long)call_id, (unsigned long long)ub);
    CHECK(WAIT_UNTIL(main_db_int(q) == 1));

    /* Everyone's connection goes at once, and both come back inside the grace:
     * the call is still there. An observer outside the call watches it. */
    oc_netloop_set_call_grace_ms(long_grace);
    CHECK(rejoin_as(&b, port, pin, "bob", "pw-bob", call_id, 0xB3, &jd, parts) == 0 && jd.call_id == call_id);
    /* An observer outside the call, but asked to it, so told. */
    uint64_t uo = 0;
    CHECK(client_open(&o, port, pin) == 0 && do_handshake(&o) == 0);
    CHECK(do_auth(&o, "carol", "pw", &uo) == 0);
    CHECK(call_invite(&a, call_id, &uo, 1) == 0);
    { oc_call_state s0; uint64_t p0[32], i0[32]; CHECK(read_state(&o, &s0, p0, i0) == 0 && s0.call_id == call_id); }
    client_close(&a);
    client_close(&b);
    CHECK(rejoin_as(&a, port, pin, "alice", "pw-alice", call_id, 0xA2, &jd, parts) == 0 && jd.call_id == call_id);
    CHECK(rejoin_as(&b, port, pin, "bob", "pw-bob", call_id, 0xB4, &jd, parts) == 0 && jd.call_id == call_id);
    CHECK(jd.count == 2);

    /* ...and when neither comes back, it ends at the grace. */
    oc_netloop_set_call_grace_ms(short_grace);
    client_close(&a);
    client_close(&b);
    /* The clock moved on in steps, since the loop sees the two go in its own
     * time: once it has, the next steps pass the grace. */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='left';", (unsigned long long)call_id);
    CHECK(WAIT_UNTIL((oc_clock_advance(200), main_db_int(q) == 1)));
    { int ended = 0;
      for (int i = 0; i < 16 && !ended; i++) {
          if (read_state(&o, &st, sp, si) != 0) break;
          ended = st.call_id == call_id && st.ended;
      }
      CHECK(ended); }
    (void)hdr; (void)p;
    client_close(&o);
    oc_clock_release();
}

/* Full audio path (REQ-150/151): two participants join a call, each gets a UDP
 * endpoint + bearer token in CALL_JOINED, and one participant's audio is relayed
 * to the other by the relay, tagged with the sender's user id. */
static void test_call_udp_vertical(int port, const uint8_t *pin, uint16_t audio_port) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);

    oc_header hdr; oc_rbuf p; uint8_t buf[128]; oc_wbuf w; oc_call_part parts[32];
    uint8_t atok[OC_AUDIO_TOKEN_RAND], btok[OC_AUDIO_TOKEN_RAND];

    /* alice starts -> CALL_JOINED with the real UDP port + a 16-byte token. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_start cs = { 0, oc_slice_str("standup"), {0}, OC_CALL_CODEC_VP9, 1, &ub };
    CHECK(oc_encode_call_start(&w, OC_PROTOCOL_VERSION, &cs) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CALL_JOINED, &hdr, &p) == 0);
    oc_call_joined jd; CHECK(oc_decode_call_joined(&p, &jd, parts, 32) == OC_OK);
    const uint64_t call_id = jd.call_id;
    CHECK(jd.udp_port == audio_port && jd.token.len == OC_AUDIO_TOKEN_RAND);
    memcpy(atok, jd.token.ptr, OC_AUDIO_TOKEN_RAND);

    /* bob joins -> his own token; alice gets a roster update. */
    CHECK(join_call(&b, call_id, 0xB2, &jd, parts) == 0 && jd.token.len == OC_AUDIO_TOKEN_RAND);
    memcpy(btok, jd.token.ptr, OC_AUDIO_TOKEN_RAND);
    CHECK(read_type(&a, OC_MSG_CALL_ROSTER, &hdr, &p) == 0);

    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sb = mk_udp_client();

    /* Each side sends a hello so the relay learns its UDP address, and each
     * hears the keepalive echo of its own -- which says the relay has it. */
    uint64_t sender; uint16_t seq; char body[64];
    udp_send_audio(sb, &relay, btok, 0, NULL);
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) >= 0);
    udp_send_audio(sa, &relay, atok, 0, NULL);
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) >= 0);

    /* alice speaks -> bob receives it, tagged with alice's user id. */
    udp_send_audio(sa, &relay, atok, 7, "hey");
    int n = udp_recv_audio(sb, &sender, &seq, body, sizeof body);
    CHECK(n == 3 && sender == ua && seq == 7 && memcmp(body, "hey", 3) == 0);

    /* alice rejoins from the same connection: a fresh token, and the old one is
     * revoked, so nothing sent with it is relayed any more. */
    CHECK(join_call(&a, call_id, 0xA1, &jd, parts) == 0 && jd.token.len == OC_AUDIO_TOKEN_RAND);
    uint8_t atok2[OC_AUDIO_TOKEN_RAND];
    memcpy(atok2, jd.token.ptr, OC_AUDIO_TOKEN_RAND);
    CHECK(memcmp(atok2, atok, OC_AUDIO_TOKEN_RAND) != 0);
    /* The old token, then the new, from one socket: the relay handles them in
     * order, so if the old were relayed it would reach bob first. What bob
     * receives first is the new one -- no wait for "nothing" needed. */
    udp_send_audio(sa, &relay, atok, 8, "old");
    udp_send_audio(sa, &relay, atok2, 9, "new");
    n = udp_recv_audio(sb, &sender, &seq, body, sizeof body);
    CHECK(n == 3 && sender == ua && seq == 9 && memcmp(body, "new", 3) == 0);

    /* bob goes silent -- no keep-alive -- and the relay sweeps him: it reports
     * him GONE and the daemon takes him out of the call, so alice's roster says
     * who can actually be heard (CALLS.md §4). */
    /* The clock held: most of the silence passes, alice speaks (her keepalive's
     * echo says the relay has seen her at that time), and the rest passes --
     * bob has now been silent past it, alice not, and the loop's next sweep
     * (every 500 ms of its clock) takes bob out. alice's roster is read until
     * it holds her alone. */
    const int silence_ms = 1500;
    oc_netloop_set_relay_silence_ms(silence_ms);
    oc_clock_hold(oc_clock_mono_ms(), oc_clock_wall_ms());
    oc_clock_advance(silence_ms - 200);
    udp_send_audio(sa, &relay, atok2, 10, NULL);
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) >= 0);
    oc_clock_advance(700);
    oc_call_roster ro;
    int gone = 0;
    while (!gone && read_type(&a, OC_MSG_CALL_ROSTER, &hdr, &p) == 0)
        gone = oc_decode_call_roster(&p, &ro, parts, 32) == OC_OK && ro.count == 1 && parts[0].user_id == ua;
    oc_clock_release();
    CHECK(gone);
    oc_netloop_set_relay_silence_ms(0);
    /* ...and bob, whose connection is still open, is told: a roster without him,
     * his cue to rejoin (PROTOCOL.md §5.17). */
    { int told = 0;
      for (int i = 0; i < 8 && !told; i++)
          if (read_type(&b, OC_MSG_CALL_ROSTER, &hdr, &p) == 0 &&
              oc_decode_call_roster(&p, &ro, parts, 32) == OC_OK && ro.count == 1 && parts[0].user_id == ua)
              told = 1;
      CHECK(told); }

    close(sa); close(sb);
    client_close(&a);
    client_close(&b);
}

static int read_frame_or_quiet(client *c, oc_header *hdr, oc_rbuf *p);

/* CALL_MEDIA up: `payload` NULL for a keepalive. */
static int tcp_media_up(client *c, uint16_t seq, const char *payload) {
    uint8_t buf[256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_media_pkt m = { 0, seq, { (const uint8_t *)payload, payload ? strlen(payload) : 0 }, OC_CALL_STREAM_AUDIO };
    if (oc_encode_call_media_up(&w, OC_PROTOCOL_VERSION, &m) != OC_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* The next CALL_MEDIA down, its payload copied to `body`: the payload's length,
 * or -1. */
static int tcp_media_down(client *c, uint64_t *sender, uint16_t *seq, char *body, size_t cap) {
    oc_header hdr; oc_rbuf p; oc_call_media_pkt m;
    if (read_type(c, OC_MSG_CALL_MEDIA, &hdr, &p) != 0 || oc_decode_call_media_down(&p, &m) != OC_OK) return -1;
    *sender = m.sender; *seq = m.seq;
    size_t n = m.ct.len < cap ? m.ct.len : cap;
    memcpy(body, m.ct.ptr, n);
    return (int)n;
}

/* Media over each pair of transports (PROTOCOL.md §5.17, REQ-180): alice on UDP,
 * bob and carol on the connection. What one sends reaches the others by their
 * own transport, tagged with the sender; a keepalive is answered to its sender
 * alone, on either; the latest packet's transport is the one a participant is
 * reached by, so bob can move to UDP and back mid-call; and a participant on the
 * connection who stops reading is sent less media, not disconnected -- chat
 * still reaches them. */
static void test_call_transports(int port, const uint8_t *pin, uint16_t audio_port) {
    client a, b, c;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(client_open(&c, port, pin) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    oc_header hdr; oc_rbuf p; oc_call_part parts[32]; oc_call_joined jd;
    uint8_t atok[OC_AUDIO_TOKEN_RAND], btok[OC_AUDIO_TOKEN_RAND];
    uint64_t both[2] = { ub, uc };
    const uint64_t ch = start_call(&a, 0, 0xA1, both, 2, &jd, parts);   /* the call, by its id */
    CHECK(ch != 0);
    memcpy(atok, jd.token.ptr, OC_AUDIO_TOKEN_RAND);
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0);
    memcpy(btok, jd.token.ptr, OC_AUDIO_TOKEN_RAND);
    CHECK(join_call(&c, ch, 0xC3, &jd, parts) == 0);

    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sbu = mk_udp_client();
    uint64_t s; uint16_t q; char body[128]; int n;

    /* Keepalives: each hears its own echo, on its own transport. */
    udp_send_audio(sa, &relay, atok, 1, NULL);
    n = udp_recv_audio(sa, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == ua && q == 1);
    CHECK(tcp_media_up(&b, 2, NULL) == 0);
    n = tcp_media_down(&b, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == ub && q == 2);
    CHECK(tcp_media_up(&c, 3, NULL) == 0);
    n = tcp_media_down(&c, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == uc && q == 3);

    /* UDP -> the connection: alice to bob and carol. Neither heard anyone's
     * keepalive but their own: the next media each reads is this. */
    udp_send_audio(sa, &relay, atok, 10, "u2t");
    n = tcp_media_down(&b, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 10 && memcmp(body, "u2t", 3) == 0);
    n = tcp_media_down(&c, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 10 && memcmp(body, "u2t", 3) == 0);

    /* The connection -> UDP, and -> the connection: bob to alice and carol. */
    CHECK(tcp_media_up(&b, 11, "t2x") == 0);
    n = udp_recv_audio(sa, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ub && q == 11 && memcmp(body, "t2x", 3) == 0);
    n = tcp_media_down(&c, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ub && q == 11 && memcmp(body, "t2x", 3) == 0);

    /* bob moves to UDP: his next packet comes by datagram, and so does what is
     * sent to him. Then back: one packet on the connection, and he is reached
     * there again. */
    udp_send_audio(sbu, &relay, btok, 12, NULL);
    n = udp_recv_audio(sbu, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == ub && q == 12);
    udp_send_audio(sa, &relay, atok, 13, "now");
    n = udp_recv_audio(sbu, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 13 && memcmp(body, "now", 3) == 0);
    n = tcp_media_down(&c, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 13);
    CHECK(tcp_media_up(&b, 14, NULL) == 0);
    n = tcp_media_down(&b, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == ub && q == 14);
    udp_send_audio(sa, &relay, atok, 15, "tcp");
    n = tcp_media_down(&b, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 15 && memcmp(body, "tcp", 3) == 0);
    /* Not by datagram any more: a copy would have left before the one on the
     * connection just read, and loopback delivers at once, so a look without
     * waiting is a full one. */
    { char none[64]; CHECK(recv(sbu, none, sizeof none, MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)); }

    /* carol stops reading. ~20 MB of media is sent her way: more than any
     * kernel buffer between her and the daemon holds, so most of it waits on the
     * daemon, far past the 1 MiB at which anything else would close her. She is
     * not closed -- media is dropped instead -- and a chat message sent after it
     * all still reaches her. */
    enum { FLOOD = 20000 };
    if (!OC_UNDER_TSAN) {   /* a volume test, ~20 MB: the ordinary build only */
        uint8_t pkt[OC_AUDIO_TOKEN_RAND + 2 + 1000];
        memcpy(pkt, atok, OC_AUDIO_TOKEN_RAND);
        memset(pkt + OC_AUDIO_TOKEN_RAND + 2, 'm', 1000);
        uint64_t rx0 = __atomic_load_n(&g_main->view.relay_received, __ATOMIC_ACQUIRE);
        uint16_t rport = ntohs(relay.sin_port);
        uint64_t d0 = udp_drops(rport);
        /* Every datagram sent is either taken in by the relay or dropped by the
         * kernel at its socket, and both are counted: */
#define FLOOD_SETTLED(n) (__atomic_load_n(&g_main->view.relay_received, __ATOMIC_ACQUIRE) - rx0 + \
                          (udp_drops(rport) - d0) >= (uint64_t)(n))
        for (int i = 0; i < FLOOD; i++) {
            uint16_t sq = (uint16_t)(100 + i);
            pkt[OC_AUDIO_TOKEN_RAND] = (uint8_t)(sq >> 8); pkt[OC_AUDIO_TOKEN_RAND + 1] = (uint8_t)sq;
            sendto(sa, pkt, sizeof pkt, 0, (const struct sockaddr *)&relay, sizeof relay);
            /* Paced by the relay: at most one batch of a hundred is in flight,
             * the next sent once the one before is settled. The relay's socket
             * buffer is not under test. */
            if (i % 100 == 99) WAIT_UNTIL(FLOOD_SETTLED(i + 1 - 100));
        }
        /* The flood is the daemon's before the chat follows it. */
        WAIT_UNTIL(FLOOD_SETTLED(FLOOD));
#undef FLOOD_SETTLED
        CHECK(__atomic_load_n(&g_main->view.relay_received, __ATOMIC_ACQUIRE) > rx0 + FLOOD / 2);
        uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_send sm; memset(&sm, 0, sizeof sm);
        sm.channel_id = OC_DEFAULT_CHANNEL; memset(sm.idem, 0x7C, OC_IDEM_SIZE);
        sm.body = oc_slice_str("still here");
        CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &sm) == OC_OK && send_frame(&a, buf, w.len) == 0);
        int media = 0, chat = 0, closed = 0;
        for (int i = 0; i < 20000 && !chat; i++) {
            int rr = read_frame_or_quiet(&c, &hdr, &p);
            if (rr < 0) { closed = 1; break; }
            if (rr == 0) break;
            if (hdr.msg_type == OC_MSG_CALL_MEDIA) media++;
            if (hdr.msg_type == OC_MSG_BROADCAST) {
                oc_broadcast bc;
                if (oc_decode_broadcast(&p, &bc) == OC_OK && bc.body.len == 10 &&
                    memcmp(bc.body.ptr, "still here", 10) == 0) chat = 1;   /* contract: the test's own input, echoed */
            }
        }
        CHECK(!closed && chat);
        CHECK(media > 0 && media < FLOOD);   /* some came; the rest were dropped, not queued */
    }

    CHECK(call_simple(&a, OC_MSG_CALL_LEAVE, ch) == 0);
    close(sa); close(sbu);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

/* A daemon behind a front door (AUDIO.md §4): CALL_JOINED names the port the
 * door forwards from, not the one the relay bound, and every token leads with
 * the routing prefix -- and the relay, which is told each token whole, relays
 * and sweeps by them as by any other. Its own loop, since both are read from the
 * environment at startup. */
/* A public demo never records a call (CALLS.md §8): a loop in demo mode, with
 * a relay of its own and the engine there, names no call-recording and refuses
 * one. */
static void test_call_recording_demo(void) {
    int udp2 = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in u2; memset(&u2, 0, sizeof u2);
    u2.sin_family = AF_INET; u2.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(udp2, (struct sockaddr *)&u2, sizeof u2) == 0);
    socklen_t u2l = sizeof u2; getsockname(udp2, (struct sockaddr *)&u2, &u2l);
    oc_netloop_set_audio(udp2, ntohs(u2.sin_port));
    /* The run's own values, put back at the end, as test_demo_signup does: the
     * suites after this one run in development mode. The loop loads the
     * configuration as it starts. */
    static const char *const ENV[] = { "OPENCHIME_MODE", "OPENCHIME_AUTH", "OPENCHIME_ENROLL_URL" };
    char saved[3][256];
    int had[3];
    for (int i = 0; i < 3; i++) {
        const char *v = getenv(ENV[i]);
        had[i] = v != NULL;
        snprintf(saved[i], sizeof saved[i], "%s", v ? v : "");
    }
    setenv("OPENCHIME_MODE", "demo", 1);
    setenv("OPENCHIME_AUTH", "local,relay", 1);
    setenv("OPENCHIME_ENROLL_URL", "https://central.example", 1);
    oc_netloop_set_callrec(CALLREC_STAND_IN);
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_recdemo.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_recdemo.db"));
    CHECK(dbw2 != NULL);
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);
    CHECK(oc_dbwriter_register_local(dbw2, "alice", "pw-alice", OC_ROLE_OWNER, 2048) != 0);
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);
    client a;
    uint64_t ua = 0;
    CHECK(client_open(&a, port, pin2) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(!g_auth_callrec);
    oc_call_part parts[32]; oc_call_joined jd;
    const uint64_t id = start_call(&a, 0, 0xA1, NULL, 0, &jd, parts);
    CHECK(id != 0);
    uint16_t code = 0;
    CHECK(call_record(&a, id, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OC_ERR_RECORDING_UNAVAILABLE);
    CHECK(call_simple(&a, OC_MSG_CALL_END, id) == 0);
    client_close(&a);
    stop_loop(&arg2, th2);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    oc_netloop_set_callrec(NULL);
    for (int i = 0; i < 3; i++) {
        if (had[i]) setenv(ENV[i], saved[i], 1);
        else unsetenv(ENV[i]);
    }
    oc_netloop_set_audio(-1, 0);   /* its loop gave the socket back */
    close(udp2);
    char cfgerr[128];
    CHECK(oc_config_load(cfgerr, sizeof cfgerr) == 0);
    db_unlink("itest_recdemo.db");
}

static void test_call_routed(void) {
    /* This loop runs beside the suite's main one, which holds its own socket:
     * this one gets another. */
    int udp2 = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in u2; memset(&u2, 0, sizeof u2);
    u2.sin_family = AF_INET; u2.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(udp2, (struct sockaddr *)&u2, sizeof u2) == 0);
    socklen_t u2l = sizeof u2; getsockname(udp2, (struct sockaddr *)&u2, &u2l);
    uint16_t audio_port = ntohs(u2.sin_port);
    oc_netloop_set_audio(udp2, audio_port);
    setenv("OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX", "0a0b0c", 1);
    setenv("OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT", "40001", 1);
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_routed.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_routed.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw2 != NULL);
    CHECK(oc_dbwriter_register_local(dbw2, "alice", "pw-alice", OC_ROLE_OWNER,  2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw2, "bob",   "pw-bob",   OC_ROLE_MEMBER, 2048) != 0);
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);

    client a, b;
    CHECK(client_open(&a, port, pin2) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin2) == 0); CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);

    enum { TLEN = 3 + OC_AUDIO_TOKEN_RAND };
    static const uint8_t PREFIX[3] = { 0x0a, 0x0b, 0x0c };
    oc_call_part parts[32]; oc_call_joined jd;
    uint8_t atok[TLEN], btok[TLEN];
    const uint64_t call_id = start_call(&a, 0, 0xA1, &ub, 1, &jd, parts);
    CHECK(call_id != 0);
    CHECK(jd.udp_port == 40001 && jd.token.len == TLEN && memcmp(jd.token.ptr, PREFIX, 3) == 0);
    if (jd.token.len == TLEN) memcpy(atok, jd.token.ptr, TLEN);
    CHECK(join_call(&b, call_id, 0xB2, &jd, parts) == 0);
    CHECK(jd.udp_port == 40001 && jd.token.len == TLEN && memcmp(jd.token.ptr, PREFIX, 3) == 0);
    if (jd.token.len == TLEN) memcpy(btok, jd.token.ptr, TLEN);
    CHECK(memcmp(atok + 3, btok + 3, OC_AUDIO_TOKEN_RAND) != 0);

    /* The door is not in this test: packets go to the port the relay bound. */
    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sb = mk_udp_client();
    uint64_t sender; uint16_t seq; char body[64];
    int n = -1;
    for (int i = 0; i < 10 && n != 6; i++) {
        udp_send_audio_n(sb, &relay, btok, TLEN, 0, NULL);
        udp_send_audio_n(sa, &relay, atok, TLEN, 5, "routed");
        while ((n = udp_recv_audio(sb, &sender, &seq, body, sizeof body)) == 0) {}
    }
    CHECK(n == 6 && sender == ua && seq == 5 && memcmp(body, "routed", 6) == 0);

    /* alice rejoins: the revoke the daemon sends names her old token whole, so
     * nothing sent with it is relayed any more, and the new one is. (The relay's
     * GONE is read by the main loop, which holds none of these connections;
     * test_audio sees a prefixed token come back whole in one.) */
    CHECK(join_call(&a, call_id, 0xA1, &jd, parts) == 0 && jd.token.len == TLEN);
    uint8_t atok2[TLEN];
    if (jd.token.len == TLEN) memcpy(atok2, jd.token.ptr, TLEN);
    n = -1;
    for (int i = 0; i < 10 && n != 3; i++) {
        udp_send_audio_n(sa, &relay, atok2, TLEN, 7, "new");
        while ((n = udp_recv_audio(sb, &sender, &seq, body, sizeof body)) == 0) {}
    }
    CHECK(n == 3 && sender == ua && seq == 7 && memcmp(body, "new", 3) == 0);
    /* The new token is in use, so the rejoin is applied: the old one, then the
     * new, from one socket -- if the old were still relayed it would reach bob
     * first. */
    udp_send_audio_n(sa, &relay, atok, TLEN, 6, "old");
    udp_send_audio_n(sa, &relay, atok2, TLEN, 8, "new");
    while ((n = udp_recv_audio(sb, &sender, &seq, body, sizeof body)) == 0) {}
    CHECK(n == 3 && sender == ua && seq == 8 && memcmp(body, "new", 3) == 0);

    (void)ub;
    close(sa); close(sb);
    client_close(&a);
    client_close(&b);
    stop_loop(&arg2, th2);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    /* Put the shared configuration back: the main loop reads it too. */
    unsetenv("OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX");
    unsetenv("OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT");
    oc_netloop_set_audio(-1, 0);   /* its loop gave the socket back */
    close(udp2);
    char cfgerr[128];
    oc_config_load(cfgerr, sizeof cfgerr);
    db_unlink("itest_routed.db");
}

/* Direct messages over the wire (REQ-050): OPEN_DM creates a kind=DM channel,
 * pushes a CHANNEL_INFO to the peer, the two participants exchange messages
 * through it, and a third user cannot post to it. */
static void test_dm_vertical(int port, const uint8_t *pin) {
    client a, b, c;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(client_open(&c, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);

    uint8_t buf[256]; oc_wbuf w; oc_header hdr; oc_rbuf p;

    /* alice opens a DM with bob: alice gets CHANNEL_INFO(kind=DM), bob is pushed one. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_open_dm od = { ub };
    CHECK(oc_encode_open_dm(&w, OC_PROTOCOL_VERSION, &od) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
    oc_channel_info ci; CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
    CHECK(ci.kind == OC_CHANNEL_KIND_DM && ci.joined == 1);
    uint64_t dm = ci.channel_id;
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
    oc_channel_info ci2; CHECK(oc_decode_channel_info(&p, &ci2) == OC_OK);
    CHECK(ci2.channel_id == dm && ci2.kind == OC_CHANNEL_KIND_DM);

    /* alice messages the DM; both participants receive the BROADCAST. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = dm; memset(s.idem, 0x4D, OC_IDEM_SIZE);
    s.body = oc_slice_str("hi bob, dm here");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint64_t mid = 0;
    for (int i = 0; i < 2; i++) {          /* alice: SEND_ACK + own BROADCAST */
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) { oc_send_ack ack; CHECK(oc_decode_send_ack(&p, &ack) == OC_OK); mid = ack.message_id; }
    }
    CHECK(mid != 0);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_BROADCAST);
    oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK);
    CHECK(bc.channel_id == dm && bc.author_id == ua && bc.message_id == mid);

    /* carol (not a participant) cannot post to the DM. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s2 = {0}; s2.channel_id = dm; memset(s2.idem, 0x4E, OC_IDEM_SIZE);
    s2.body = oc_slice_str("intruding");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s2) == OC_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ERROR);
    oc_error e; CHECK(oc_decode_error(&p, &e) == OC_OK);
    CHECK(e.code == OC_ERR_NOT_A_MEMBER && e.fatal == 0);

    /* Self-DM (REQ-055): alice opens a DM with herself and messages it; the
     * BROADCAST echoes back to her (she is the only participant). */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_open_dm self = { ua };
    CHECK(oc_encode_open_dm(&w, OC_PROTOCOL_VERSION, &self) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
    oc_channel_info sci; CHECK(oc_decode_channel_info(&p, &sci) == OC_OK);
    CHECK(sci.kind == OC_CHANNEL_KIND_DM && sci.joined == 1);
    uint64_t selfdm = sci.channel_id;
    CHECK(selfdm != dm);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s3 = {0}; s3.channel_id = selfdm; memset(s3.idem, 0x4F, OC_IDEM_SIZE);
    s3.body = oc_slice_str("note to self");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s3) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int got_ack = 0, got_bc = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) got_ack = 1;
        else if (hdr.msg_type == OC_MSG_BROADCAST) {
            oc_broadcast sb; CHECK(oc_decode_broadcast(&p, &sb) == OC_OK);
            CHECK(sb.channel_id == selfdm && sb.author_id == ua);
            got_bc = 1;
        }
    }
    CHECK(got_ack && got_bc);

    client_close(&a);
    client_close(&b);
    client_close(&c);
}

/* A block over the wire: carol blocks bob, who shares a DM with her. His
 * OPEN_DM is refused with DM_REFUSED, and what he still writes into the DM is
 * acknowledged to him but never reaches her connection. */
static void test_block_vertical(int port, const uint8_t *pin) {
    client b, c;
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(client_open(&c, port, pin) == 0);
    CHECK(do_handshake(&b) == 0);
    CHECK(do_handshake(&c) == 0);
    uint64_t ub = 0, uc = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);

    uint8_t buf[256]; oc_wbuf w; oc_header hdr; oc_rbuf p;

    /* carol opens a DM with bob; bob is pushed it. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_open_dm od = { ub };
    CHECK(oc_encode_open_dm(&w, OC_PROTOCOL_VERSION, &od) == OC_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
    oc_channel_info ci; CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
    uint64_t dm = ci.channel_id;
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);

    /* carol blocks bob: BLOCKS comes back to her, naming him. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_block sb = { ub, 1 };
    CHECK(oc_encode_set_block(&w, OC_PROTOCOL_VERSION, &sb) == OC_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_BLOCKS);
    uint64_t ids[OC_MAX_BLOCKS]; uint8_t priv = 9; uint16_t n = 0;
    CHECK(oc_decode_blocks(&p, &priv, ids, &n) == OC_OK);
    CHECK(n == 1 && ids[0] == ub && priv == OC_DM_PRIVACY_ANYONE);

    /* bob cannot open the DM again. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_open_dm back = { uc };
    CHECK(oc_encode_open_dm(&w, OC_PROTOCOL_VERSION, &back) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ERROR);
    oc_error e; CHECK(oc_decode_error(&p, &e) == OC_OK);
    CHECK(e.code == OC_ERR_DM_REFUSED && e.fatal == 0);

    /* bob writes into the DM: his ACK and own BROADCAST arrive... */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = dm; memset(s.idem, 0x7B, OC_IDEM_SIZE);
    s.body = oc_slice_str("are you there");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    int got_ack = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(read_frame(&b, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) got_ack = 1;
    }
    CHECK(got_ack);
    /* ...and carol's next frame is the answer to her unblock, not his message. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_block un = { ub, 0 };
    CHECK(oc_encode_set_block(&w, OC_PROTOCOL_VERSION, &un) == OC_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_BLOCKS);
    CHECK(oc_decode_blocks(&p, &priv, ids, &n) == OC_OK && n == 0);

    client_close(&b);
    client_close(&c);
}

/* Tenant admin ops over the wire (REQ-033): an owner mints an invite, a fresh
 * client redeems it to create + authenticate an account, the owner promotes that
 * user (SET_ROLE pushes USER_UPDATED to them), lists users, and removes a member
 * (whose connection is then dropped). */
static void test_admin_vertical(int port, const uint8_t *pin) {
    client owner;
    CHECK(client_open(&owner, port, pin) == 0);
    CHECK(do_handshake(&owner) == 0);
    uint64_t uo = 0;
    CHECK(do_auth(&owner, "alice", "pw-alice", &uo) == 0);   /* alice is owner */

    uint8_t buf[512]; oc_wbuf w; oc_header hdr; oc_rbuf p;

    /* Owner mints a member invite and receives the token. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_invite_user iu = { OC_ROLE_MEMBER, { NULL, 0 }, 1 };
    CHECK(oc_encode_invite_user(&w, OC_PROTOCOL_VERSION, &iu) == OC_OK);
    CHECK(send_frame(&owner, buf, w.len) == 0);
    CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_INVITE_CREATED);
    oc_invite_created ic; CHECK(oc_decode_invite_created(&p, &ic) == OC_OK);
    /* The token reaches a client as HEX: it gets shared in a message, so it has
     * to be text. (It is still random bytes on the daemon's side.) */
    CHECK(ic.token.len == 2 * OC_INVITE_TOKEN_LEN && ic.role == OC_ROLE_MEMBER);
    char token[2 * OC_INVITE_TOKEN_LEN + 1];
    memcpy(token, ic.token.ptr, ic.token.len);
    token[ic.token.len] = '\0';
    for (size_t ti = 0; ti < ic.token.len; ti++)
        CHECK((token[ti] >= '0' && token[ti] <= '9') || (token[ti] >= 'a' && token[ti] <= 'f'));

    /* This workspace signs people in with passwords only, so an invite bound to
     * an address could never be spent: it is refused, the connection lives on,
     * and the reason says what to do instead. */
    {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_invite_user ie = { OC_ROLE_MEMBER, oc_slice_str("lee@partner.example"), 1 };
        CHECK(oc_encode_invite_user(&w, OC_PROTOCOL_VERSION, &ie) == OC_OK);
        CHECK(send_frame(&owner, buf, w.len) == 0);
        CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ERROR);
        oc_error er;
        CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_INVITE_UNREDEEMABLE &&
              !er.fatal && er.message.len > 0);
    }

    /* A newcomer redeems the invite on the sign-up page (AUTH.md §8.10): the
     * account is made and the token it ends with signs them in -> AUTH_OK. */
    client nh;
    CHECK(client_open(&nh, port, pin) == 0);
    CHECK(do_handshake(&nh) == 0);
    {
        char ntok[OC_TEST_TOKEN_CAP], nver[OC_TEST_VERIFIER_CAP], why[256];
        CHECK(oc_test_signup("127.0.0.1", port, pin, token, "newhire", "willow-quartz-ferry",
                             ntok, sizeof ntok, nver, sizeof nver, why, sizeof why) == 0);
        uint8_t abuf[8192]; oc_wbuf aw; oc_wbuf_init(&aw, abuf, sizeof abuf);   /* room for the token */
        oc_auth au = { OC_AUTH_OIDC, oc_slice_str("local"), oc_slice_str(ntok), oc_slice_str(nver), { NULL, 0 } };
        CHECK(oc_encode_auth(&aw, OC_PROTOCOL_VERSION, &au) == OC_OK);
        CHECK(send_frame(&nh, abuf, aw.len) == 0);
    }
    CHECK(read_frame(&nh, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_AUTH_OK);
    oc_auth_ok ok; CHECK(oc_decode_auth_ok(&p, &ok) == OC_OK);
    uint64_t unh = ok.user_id;
    CHECK(unh != 0 && ok.role == OC_ROLE_MEMBER);
    /* Signing in carries the pause too (REQ-278): a brand new account is not
     * paused, but the frame is unconditional: the client must never have to
     * infer "no pause" from silence. */
    CHECK(read_frame(&nh, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_SNOOZE);
    { oc_snooze sn0; CHECK(oc_decode_snooze(&p, &sn0) == OC_OK && sn0.until_ms == 0); }
    /* The owner, connected all along, is told of the new member unasked: a
     * USER_LIST of one, sent before the newcomer's AUTH_OK, so it is the next
     * frame here -- the roster gains them without a reconnect. */
    {
        CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_USER_LIST);
        oc_user_list_entry je[4]; uint16_t jn = 0;
        CHECK(oc_decode_user_list(&p, je, 4, &jn) == OC_OK && jn == 1);
        CHECK(je[0].user_id == unh && je[0].role == OC_ROLE_MEMBER && !je[0].disabled &&
              je[0].display_name.len == 7 && memcmp(je[0].display_name.ptr, "newhire", 7) == 0);
    }

    /* Owner promotes the new hire to admin: owner acks, the hire is pushed the
     * new role on their live connection. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_set_role sr = { unh, OC_ROLE_ADMIN };
    CHECK(oc_encode_set_role(&w, OC_PROTOCOL_VERSION, &sr) == OC_OK);
    CHECK(send_frame(&owner, buf, w.len) == 0);
    CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_USER_UPDATED);
    oc_user_updated uu; CHECK(oc_decode_user_updated(&p, &uu) == OC_OK);
    CHECK(uu.user_id == unh && uu.role == OC_ROLE_ADMIN);
    CHECK(read_frame(&nh, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_USER_UPDATED);
    CHECK(oc_decode_user_updated(&p, &uu) == OC_OK && uu.user_id == unh && uu.role == OC_ROLE_ADMIN);

    /* LIST_USERS returns the roster including the owner. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_users(&w, OC_PROTOCOL_VERSION) == OC_OK);
    CHECK(send_frame(&owner, buf, w.len) == 0);
    CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_USER_LIST);
    oc_user_list_entry ents[64]; uint16_t n = 0;
    CHECK(oc_decode_user_list(&p, ents, 64, &n) == OC_OK);
    int saw_owner = 0;
    for (uint16_t i = 0; i < n && i < 64; i++)
        if (ents[i].user_id == uo) { saw_owner = 1; CHECK(ents[i].role == OC_ROLE_OWNER); }
    CHECK(saw_owner == 1);

    /* An invite two may use (REQ-026, a shareable link): the owner mints it
     * and is told how many; two newcomers sign up on it, the third is refused
     * on the page as any spent invite is; and a shared admin invite is refused
     * outright. Neither newcomer connects, so the owner hears nothing. */
    {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_invite_user is = { OC_ROLE_MEMBER, { NULL, 0 }, 2 };
        CHECK(oc_encode_invite_user(&w, OC_PROTOCOL_VERSION, &is) == OC_OK);
        CHECK(send_frame(&owner, buf, w.len) == 0);
        CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_INVITE_CREATED);
        oc_invite_created sc; CHECK(oc_decode_invite_created(&p, &sc) == OC_OK && sc.uses == 2);
        char stok[2 * OC_INVITE_TOKEN_LEN + 1];
        memcpy(stok, sc.token.ptr, sc.token.len); stok[sc.token.len] = '\0';
        char t1[OC_TEST_TOKEN_CAP], v1[OC_TEST_VERIFIER_CAP], why[256];
        CHECK(oc_test_signup("127.0.0.1", port, pin, stok, "shared-one", "pebble-canyon-orbit",
                             t1, sizeof t1, v1, sizeof v1, why, sizeof why) == 0);
        CHECK(oc_test_signup("127.0.0.1", port, pin, stok, "shared-two", "marble-tundra-signal",
                             t1, sizeof t1, v1, sizeof v1, why, sizeof why) == 0);
        CHECK(oc_test_signup("127.0.0.1", port, pin, stok, "shared-three", "silver-meadow-tangent",
                             t1, sizeof t1, v1, sizeof v1, why, sizeof why) != 0);
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_invite_user ia = { OC_ROLE_ADMIN, { NULL, 0 }, 0 };
        CHECK(oc_encode_invite_user(&w, OC_PROTOCOL_VERSION, &ia) == OC_OK);
        CHECK(send_frame(&owner, buf, w.len) == 0);
        /* The owner, connected all along, is told of each newcomer as they are
         * made (a USER_LIST of one each); then the refusal. */
        int rosters = 0, refused = 0;
        for (int i = 0; i < 4 && !refused; i++) {
            CHECK(read_frame(&owner, &hdr, &p) == 0);
            if (hdr.msg_type == OC_MSG_USER_LIST) { rosters++; continue; }
            CHECK(hdr.msg_type == OC_MSG_ERROR);
            oc_error er; CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_FORBIDDEN && !er.fatal);
            refused = 1;
        }
        CHECK(rosters == 2 && refused);

        /* Accounts made from one address are limited to ten an hour (AUTH.md
         * §2): on an invite anyone may use, the sign-ups from here stop at the
         * tenth this hour, refused 429 with the page saying why. */
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_invite_user iu = { OC_ROLE_MEMBER, { NULL, 0 }, 0 };
        CHECK(oc_encode_invite_user(&w, OC_PROTOCOL_VERSION, &iu) == OC_OK);
        CHECK(send_frame(&owner, buf, w.len) == 0);
        CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_INVITE_CREATED);
        oc_invite_created uc; CHECK(oc_decode_invite_created(&p, &uc) == OC_OK);
        char utok[2 * OC_INVITE_TOKEN_LEN + 1];
        memcpy(utok, uc.token.ptr, uc.token.len); utok[uc.token.len] = '\0';
        int made = 0, stopped = 0;
        for (int i = 0; i < 12 && !stopped; i++) {
            char who[32]; snprintf(who, sizeof who, "many-%d", i);
            why[0] = '\0';
            if (oc_test_signup("127.0.0.1", port, pin, utok, who, "violet-harbor-granite",
                               t1, sizeof t1, v1, sizeof v1, why, sizeof why) == 0) { made++; continue; }
            stopped = strstr(why, "HTTP 429") != NULL;   /* the page's "Too many accounts…" */   /* contract: the HTTP status */
            if (!stopped) printf("    sign-up %d refused: %s\n", i, why);
        }
        CHECK(stopped && made >= 1 && made <= 10);
        for (int i = 0; i < 12; i++) {   /* the owner heard of each; nothing else waits */
            if (made-- <= 0) break;
            CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_USER_LIST);
        }
    }

    /* Owner removes a connected member (bob); bob's connection is dropped. */
    client bob;
    CHECK(client_open(&bob, port, pin) == 0);
    CHECK(do_handshake(&bob) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&bob, "bob", "pw-bob", &ub) == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_remove_user ru = { ub };
    CHECK(oc_encode_remove_user(&w, OC_PROTOCOL_VERSION, &ru) == OC_OK);
    CHECK(send_frame(&owner, buf, w.len) == 0);
    CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_USER_UPDATED);
    CHECK(oc_decode_user_updated(&p, &uu) == OC_OK && uu.user_id == ub && uu.disabled == 1);
    /* bob receives the notice and then the connection closes. */
    int bob_closed = 0;
    for (int i = 0; i < 4; i++) {
        if (read_frame(&bob, &hdr, &p) != 0) { bob_closed = 1; break; }
    }
    CHECK(bob_closed == 1);
    /* And everyone else is told, so every roster shows bob as deactivated: nh,
     * a member who did nothing, hears the same USER_UPDATED. */
    int nh_heard = 0;
    for (int i = 0; i < 40 && !nh_heard; i++) {
        if (read_frame(&nh, &hdr, &p) != 0) break;
        if (hdr.msg_type == OC_MSG_USER_UPDATED && oc_decode_user_updated(&p, &uu) == OC_OK &&
            uu.user_id == ub && uu.disabled == 1)
            nh_heard = 1;
    }
    CHECK(nh_heard == 1);

    client_close(&owner);
    client_close(&nh);
    client_close(&bob);
}

/* Per-connection send rate limit (REQ-190): a burst past the window cap is
 * throttled with non-fatal SEND_RATE_LIMITED errors while the in-budget sends
 * still succeed. */
static void test_send_rate_limit(int port, const uint8_t *pin) {
    client a;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);

    /* Fire OC_SEND_RATE_MAX + 5 sends back-to-back (one window). The first
     * OC_SEND_RATE_MAX are accepted (each -> SEND_ACK + BROADCAST to us), the
     * rest are rejected (each -> one ERROR). */
    const int max = (int)OC_SEND_RATE_MAX;   /* config.h */
    const int over = 5;
    for (int i = 0; i < max + over; i++) {
        uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_send s = {0}; s.channel_id = 1;
        memset(s.idem, 0, OC_IDEM_SIZE); s.idem[0] = (uint8_t)i; s.idem[1] = 0x5A;
        s.body = oc_slice_str("flood");
        CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }

    /* Exactly max*(ACK+BROADCAST) + over*ERROR frames come back. */
    int acks = 0, bcasts = 0, limited = 0;
    for (int i = 0; i < max * 2 + over; i++) {
        oc_header hdr; oc_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) acks++;
        else if (hdr.msg_type == OC_MSG_BROADCAST) bcasts++;
        else if (hdr.msg_type == OC_MSG_ERROR) {
            oc_error e; CHECK(oc_decode_error(&p, &e) == OC_OK);
            CHECK(e.code == OC_ERR_SEND_RATE_LIMITED && e.fatal == 0);
            limited++;
        } else CHECK(0 /* unexpected frame */);
    }
    CHECK(acks == max && bcasts == max && limited == over);

    client_close(&a);
}

/* Development mode's OPENCHIME_DEV_SEND_RATE=0 lifts the send cap (a fixture
 * that seeds many messages): a burst past OC_SEND_RATE_MAX is taken in full, on
 * a loop of its own, which reads the setting when it starts. */
static void test_send_rate_unlimited(void) {
    oc_tls_server srv;
    uint8_t pin[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_init(&srv, NULL, NULL) == 0 && oc_tls_server_fingerprint(&srv, pin) == 0);
    db_unlink("itest_sendrate.db");
    oc_dbwriter *dbw = oc_dbwriter_start(tpath("itest_sendrate.db"));
    CHECK(dbw != NULL);
    if (!dbw) { oc_tls_server_free(&srv); return; }
    oc_dbwriter_set_pw_mem(dbw, 2048);   /* a cheap Argon2id for tests */
    CHECK(oc_dbwriter_register_local(dbw, "alice", "pw-alice", OC_ROLE_OWNER, 2048) != 0);
    setenv("OPENCHIME_DEV_SEND_RATE", "0", 1);
    struct loop_arg la; pthread_t th;
    int port = start_loop(&la, &th, &srv, dbw, 0);
    unsetenv("OPENCHIME_DEV_SEND_RATE");
    CHECK(port != 0);
    if (!port) { oc_dbwriter_stop(dbw); oc_tls_server_free(&srv); return; }
    client a;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    const int n = (int)OC_SEND_RATE_MAX + 5;
    for (int i = 0; i < n; i++) {
        uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_send s = {0}; s.channel_id = 1;
        memset(s.idem, 0, OC_IDEM_SIZE); s.idem[0] = (uint8_t)i; s.idem[1] = 0x6B;
        s.body = oc_slice_str("seed");
        CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    int acks = 0, limited = 0;
    for (int i = 0; i < n * 2; i++) {
        oc_header hdr; oc_rbuf p;
        if (read_frame(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type == OC_MSG_SEND_ACK) acks++;
        else if (hdr.msg_type == OC_MSG_ERROR) {
            oc_error e;
            if (oc_decode_error(&p, &e) == OC_OK && e.code == OC_ERR_SEND_RATE_LIMITED) limited++;
        }
    }
    CHECK(acks == n && limited == 0);
    client_close(&a);
    stop_loop(&la, th);
    oc_dbwriter_stop(dbw);
    oc_tls_server_free(&srv);
    db_unlink("itest_sendrate.db");
}

/* Count the frames `c` receives of `type` (for an ERROR, only those with
 * `code`; for presence and typing, only those about `from_user`).
 *
 * With `fence`, first ask the daemon for the channel list and stop at its
 * answer: the loop answers a connection's requests in order, so every frame it
 * queued for `c` before that request is read before the answer -- an exact end
 * to the count, where waiting for a quiet second is only a guess that costs the
 * second. Without, stop once `max` have been counted. -1 if the end never came
 * (the read timed out). */
static int count_frames(client *c, uint16_t type, uint16_t code, uint64_t from_user,
                        uint8_t *last_status, int fence, int max) {
    if (fence) {
        uint8_t fb[64]; oc_wbuf w; oc_wbuf_init(&w, fb, sizeof fb);
        if (oc_encode_list_channels(&w, OC_PROTOCOL_VERSION) != OC_OK || send_frame(c, fb, w.len) != 0)
            return -1;
    }
    int n = 0;
    for (;;) {
        oc_header hdr; oc_rbuf p;
        const uint8_t *frame; size_t flen;
        int r = oc_framebuf_next(&c->fb, &frame, &flen);
        if (r < 0) return -1;
        if (r == 0) {
            uint8_t buf[4096]; size_t got = 0;
            if (oc_tls_read(&c->conn, buf, sizeof buf, &got) != OC_TLS_OK || !got) return -1;
            if (oc_framebuf_push(&c->fb, buf, got) != 0) return -1;
            continue;
        }
        if (oc_parse_frame(frame, flen, &hdr, &p) != OC_OK) continue;
        if (fence && hdr.msg_type == OC_MSG_CHANNEL_LIST) return n;
        if (hdr.msg_type != type) continue;
        if (type == OC_MSG_ERROR) {
            oc_error e;
            if (oc_decode_error(&p, &e) == OC_OK && e.code == code) n++;
        } else if (type == OC_MSG_PRESENCE_UPDATE) {
            oc_presence_update pu;
            if (oc_decode_presence_update(&p, &pu) == OC_OK && pu.user_id == from_user) {
                n++;
                if (last_status) *last_status = pu.status;
            }
        } else if (type == OC_MSG_TYPING_UPDATE) {
            oc_typing_update tu;
            if (oc_decode_typing_update(&p, &tu) == OC_OK && tu.user_id == from_user) n++;
        } else {
            n++;
        }
        if (!fence && max && n >= max) return n;
    }
}

/* Everything `c` has sent so far has been handled: its fence is answered. */
static int fenced(client *c) { return count_frames(c, 0, 0, 0, NULL, 1, 0) == 0; }

/* A SEND or SEND_REPLY frame by hand (PROTOCOL.md §2, §5.1, §5.10), for a body
 * past what oc_encode_send will write: `parent` != 0 makes it a SEND_REPLY.
 * Returns the frame's length. */
static size_t raw_send_frame(uint8_t *buf, uint64_t channel, const uint8_t idem[OC_IDEM_SIZE],
                             uint64_t parent, size_t body_len) {
    size_t n = 8;
    for (int i = 7; i >= 0; i--) buf[n++] = (uint8_t)(channel >> (i * 8));
    memcpy(buf + n, idem, OC_IDEM_SIZE); n += OC_IDEM_SIZE;
    if (parent) {
        for (int i = 7; i >= 0; i--) buf[n++] = (uint8_t)(parent >> (i * 8));
        buf[n++] = 0;                                      /* SEND_REPLY's also_channel */
    }
    buf[n++] = (uint8_t)(body_len >> 24); buf[n++] = (uint8_t)(body_len >> 16);
    buf[n++] = (uint8_t)(body_len >> 8);  buf[n++] = (uint8_t)body_len;
    memset(buf + n, 'x', body_len); n += body_len;
    if (!parent) { memset(buf + n, 0, 16); n += 16; }   /* SEND's forward source, 0/0 */
    uint32_t len = (uint32_t)(n - 4);
    uint16_t type = parent ? OC_MSG_SEND_REPLY : OC_MSG_SEND;
    buf[0] = (uint8_t)(len >> 24); buf[1] = (uint8_t)(len >> 16); buf[2] = (uint8_t)(len >> 8); buf[3] = (uint8_t)len;
    buf[4] = (uint8_t)(OC_PROTOCOL_VERSION >> 8); buf[5] = (uint8_t)OC_PROTOCOL_VERSION;
    buf[6] = (uint8_t)(type >> 8); buf[7] = (uint8_t)type;
    return n;
}

/* A body past OC_MAX_BODY_SIZE is refused with a non-fatal BODY_TOO_LARGE naming
 * its idempotency token, and nothing is stored or broadcast; one of exactly the
 * cap is taken; the connection goes on (PROTOCOL.md §5.1). */
static void test_send_body_limit(int port, const uint8_t *pin) {
    client a;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    static uint8_t big[OC_MAX_FRAME_SIZE];
    uint8_t idem[OC_IDEM_SIZE];

    /* One byte over, as SEND: one ERROR, nothing else. */
    memset(idem, 0, sizeof idem); idem[0] = 0xB1;
    CHECK(send_frame(&a, big, raw_send_frame(big, 1, idem, 0, OC_MAX_BODY_SIZE + 1)) == 0);
    oc_header hdr; oc_rbuf p; oc_error e;
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ERROR);
    CHECK(oc_decode_error(&p, &e) == OC_OK && e.code == OC_ERR_BODY_TOO_LARGE && e.fatal == 0 &&
          e.context.len == OC_IDEM_SIZE && memcmp(e.context.ptr, idem, OC_IDEM_SIZE) == 0);
    CHECK(fenced(&a));   /* no SEND_ACK, no BROADCAST */

    /* Exactly the cap is taken: acknowledged and broadcast. */
    memset(idem, 0, sizeof idem); idem[0] = 0xB2;
    CHECK(send_frame(&a, big, raw_send_frame(big, 1, idem, 0, OC_MAX_BODY_SIZE)) == 0);
    uint64_t parent = 0; int acked = 0, heard = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) {
            oc_send_ack ack;
            if (oc_decode_send_ack(&p, &ack) == OC_OK && memcmp(ack.idem, idem, OC_IDEM_SIZE) == 0) {
                acked = 1; parent = ack.message_id;
            }
        } else if (hdr.msg_type == OC_MSG_BROADCAST) heard = 1;
    }
    CHECK(acked && heard && parent != 0);

    /* One byte over, as SEND_REPLY to that message: the same refusal. */
    memset(idem, 0, sizeof idem); idem[0] = 0xB3;
    CHECK(send_frame(&a, big, raw_send_frame(big, 1, idem, parent, OC_MAX_BODY_SIZE + 1)) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_ERROR);
    CHECK(oc_decode_error(&p, &e) == OC_OK && e.code == OC_ERR_BODY_TOO_LARGE && e.fatal == 0 &&
          e.context.len == OC_IDEM_SIZE && memcmp(e.context.ptr, idem, OC_IDEM_SIZE) == 0);
    CHECK(fenced(&a));   /* no SEND_ACK, no THREAD_REPLY */

    /* The connection goes on: a short SEND is acknowledged. */
    memset(idem, 0, sizeof idem); idem[0] = 0xB4;
    uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_send s = {0}; s.channel_id = 1; memcpy(s.idem, idem, OC_IDEM_SIZE); s.body = oc_slice_str("after");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK && send_frame(&a, buf, w.len) == 0);
    acked = 0;
    for (int i = 0; i < 2 && !acked; i++) {
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OC_MSG_SEND_ACK) {
            oc_send_ack ack;
            acked = oc_decode_send_ack(&p, &ack) == OC_OK && memcmp(ack.idem, idem, OC_IDEM_SIZE) == 0;
        }
    }
    CHECK(acked);

    client_close(&a);
}


/* The frames that fan out are bounded per connection (ARCH-22): typing past its
 * limit is dropped; reactions and call signalling past theirs are refused with
 * SEND_RATE_LIMITED; presence past its limit is not lost but delayed, and what
 * finally goes out is the state as it stands. And one connection writing as
 * fast as it can is read at most a budget's worth per turn. */
static void test_fanout_limits(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0; CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0);
    uint64_t ub = 0; CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    /* Every count below ends at a fence. The clock is held, so the presence
     * window passes when the test advances it, and holds the burst however
     * slow the host. */
    oc_clock_hold(oc_clock_mono_ms(), oc_clock_wall_ms());
    const int presence_ms = 2000;
    oc_netloop_set_presence_rate_ms(presence_ms);
    CHECK(fenced(&a) && fenced(&b));               /* the sign-ins' presence, read past */

    uint8_t buf[128]; oc_wbuf w;

    /* Typing: ten in a burst, three reach the other member. */
    for (int i = 0; i < 10; i++) {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_typing ty = { 1, 0 };
        CHECK(oc_encode_typing(&w, OC_PROTOCOL_VERSION, &ty) == OC_OK);
        CHECK(send_frame(&b, buf, w.len) == 0);
    }
    CHECK(fenced(&b));                              /* bob's burst is handled... */
    CHECK(count_frames(&a, OC_MSG_TYPING_UPDATE, 0, ub, NULL, 1, 0) == 3);   /* ...and alice has what it made */

    /* Presence: eight changes, away first and online last. alice has set none
     * before, so the first opens her window and the burst falls inside it. Five
     * go out now; the last word follows once the window has passed, and it is
     * ONLINE. */
    for (int i = 0; i < 8; i++) {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_set_presence sp = { i % 2 ? OC_PRESENCE_ONLINE : OC_PRESENCE_AWAY };
        CHECK(oc_encode_set_presence(&w, OC_PROTOCOL_VERSION, &sp) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    uint8_t st = 0;
    CHECK(fenced(&a));
    CHECK(count_frames(&b, OC_MSG_PRESENCE_UPDATE, 0, ua, &st, 1, 0) == 5);
    CHECK(st == OC_PRESENCE_AWAY);
    oc_clock_advance(presence_ms + 500);           /* the window passes, and the loop's next turn sees it */
    CHECK(count_frames(&b, OC_MSG_PRESENCE_UPDATE, 0, ua, &st, 0, 1) == 1);
    CHECK(st == OC_PRESENCE_ONLINE);
    CHECK(count_frames(&b, OC_MSG_PRESENCE_UPDATE, 0, ua, &st, 1, 0) == 0);   /* and that was all */
    oc_netloop_set_presence_rate_ms(0);
    oc_clock_release();

    /* Reactions: thirty-five in a burst, the last five refused. */
    for (int i = 0; i < 35; i++) {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_react rc = { 1, 1, oc_slice_str(":+1:"), (uint8_t)(i % 2 ? OC_REACT_REMOVE : OC_REACT_ADD) };
        CHECK(oc_encode_react(&w, OC_PROTOCOL_VERSION, &rc) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    CHECK(count_frames(&a, OC_MSG_ERROR, OC_ERR_SEND_RATE_LIMITED, 0, NULL, 1, 0) == 5);

    /* Call signalling: sixty-five in a burst, the last five refused. */
    for (int i = 0; i < 65; i++) {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_call_share cs = { 1, 0 };
        CHECK(oc_encode_call_share(&w, OC_PROTOCOL_VERSION, &cs) == OC_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    CHECK(count_frames(&a, OC_MSG_ERROR, OC_ERR_SEND_RATE_LIMITED, 0, NULL, 1, 0) == 5);

    /* The read budget: two megabytes of frames written as one burst are read a
     * budget's worth per turn, however fast they arrive. Typing frames, because
     * past their limit they cost the daemon nothing but the read. */
    {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_typing ty = { 1, 0 };
        CHECK(oc_encode_typing(&w, OC_PROTOCOL_VERSION, &ty) == OC_OK);
        size_t one = w.len, total = 2u << 20, n = total / one;
        uint8_t *burst = malloc(n * one);
        CHECK(burst != NULL);
        for (size_t i = 0; burst && i < n; i++) memcpy(burst + i * one, buf, one);
        oc_netloop_stats_reset();
        if (burst) CHECK(write_all(&b.conn, burst, n * one) == 0);
        oc_netloop_stats st2;
        CHECK(WAIT_UNTIL((oc_netloop_stats_get(&st2), st2.bytes_read >= n * one)));
        CHECK(st2.turn_read_max <= 256u * 1024u + OC_READ_CHUNK);   /* OC_READ_BUDGET + a chunk */
        free(burst);
    }

    client_close(&a);
    client_close(&b);
}

/* Seed `n` messages of `len` bytes into #general through the writer, which
 * bypasses the wire send limit; `tag` keeps each batch's idempotency tokens
 * apart. Each is fanned out to whoever is connected, like any other send. */
static void seed_messages(oc_dbwriter *dbw, uint64_t author, int n, size_t len, uint8_t tag) {
    static uint8_t big[60000];
    memset(big, 'x', sizeof big);
    if (len > sizeof big) len = sizeof big;
    for (int i = 0; i < n; i++) {
        oc_job *j = oc_job_new(OC_JOB_SEND, 0);
        if (!j) { CHECK(0); return; }
        j->user_id = author; j->channel_id = 1;
        memset(j->idem, 0, OC_IDEM_LEN);
        j->idem[0] = (uint8_t)i; j->idem[1] = tag; j->idem[2] = (uint8_t)(i >> 8);
        oc_job_set_body(j, big, len);
        oc_dbwriter_submit(dbw, j);
    }
}

/* Wait until `author` has `n` messages stored: the writer takes seeded sends
 * asynchronously, and the loop owns its results, so the database is asked
 * directly, read-only. */
static int messages_stored(uint64_t author) {
    int got = -1;
    {
        sqlite3 *rdb = NULL;
        if (sqlite3_open_v2(tpath("itest_netloop.db"), &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
            sqlite3_stmt *st = NULL;
            if (sqlite3_prepare_v2(rdb, "SELECT count(*) FROM messages WHERE author_id=?;", -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, (sqlite3_int64)author);
                if (sqlite3_step(st) == SQLITE_ROW) got = sqlite3_column_int(st, 0);
            }
            sqlite3_finalize(st);
            sqlite3_close(rdb);
        }
    }
    return got;
}
static int wait_messages_stored(uint64_t author, int n) { return WAIT_UNTIL(messages_stored(author) >= n); }

/* read_frame, but telling apart the two ways of getting nothing: 1 a frame,
 * 0 nothing within the socket's read timeout, -1 the daemon closed or the
 * stream broke. A test about the daemon dropping a connection must not count
 * a quiet one as dropped. */
static int read_frame_or_quiet(client *c, oc_header *hdr, oc_rbuf *p) {
    for (;;) {
        const uint8_t *frame; size_t flen;
        int r = oc_framebuf_next(&c->fb, &frame, &flen);
        if (r < 0) return -1;
        if (r == 1) {
            if (oc_parse_frame(frame, flen, hdr, p) != OC_OK) return -1;
            if (hdr->msg_type == OC_MSG_PRESENCE_UPDATE || hdr->msg_type == OC_MSG_TYPING_UPDATE) continue;
            return 1;
        }
        uint8_t buf[4096]; size_t n = 0;
        oc_tls_status st = oc_tls_read(&c->conn, buf, sizeof buf, &n);
        if (st == OC_TLS_WANT_READ || st == OC_TLS_WANT_WRITE) return 0;
        if (st != OC_TLS_OK || n == 0) return -1;
        if (oc_framebuf_push(&c->fb, buf, n) != 0) return -1;
    }
}

static int send_backfill_after(client *c, uint64_t after) {
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_cursor cur = { 1, after };
    oc_backfill_request req = { 1, &cur };
    if (oc_encode_backfill_request(&w, OC_PROTOCOL_VERSION, &req) != OC_OK) return -1;
    return write_all(&c->conn, buf, w.len);
}

/* A reconnect backfill far larger than the output cap is REPLAYED, a slice at a
 * time, to a reader that stops reading and then resumes: all of it arrives, in
 * ascending order, and a message sent while it replays arrives after
 * BACKFILL_DONE rather than inside it. Before replay was paced, the same
 * backfill went out in one go and the connection was dropped at the cap.
 *
 * And the cap still holds: a reader that stops reading during a replay while
 * the channel keeps producing is dropped once what is waiting for it passes the
 * cap, rather than growing the daemon's memory without bound. */
static void test_out_buffer_cap(int port, const uint8_t *pin, oc_dbwriter *dbw, uint64_t flooder) {
    CHECK(flooder != 0);
    /* ~28 MB: far more than any kernel buffer, so the daemon's own pacing is what
     * is being exercised, not TCP's. Bounded by OC_BACKFILL_MAX (500) on replay. */
    seed_messages(dbw, flooder, 480, 60000, 0xC7);
    CHECK(wait_messages_stored(flooder, 480));

    client v;
    CHECK(client_open(&v, port, pin) == 0);
    CHECK(do_handshake(&v) == 0);
    uint64_t uv = 0;
    CHECK(do_auth(&v, "flooder", "pw", &uv) == 0);
    /* The receive buffer is left as the kernel sizes it. Shrinking it after
     * the connection is up leaves TCP to the sender's zero-window probes, which
     * back off for longer than the silence below: the connection looks stalled
     * whatever the daemon does. ~28 MB outgrows any buffer anyway. */
    /* Reads block: the first loop below ends on the live message, the second on
     * the close. */

    /* An EXPLICIT, non-zero cursor: "everything after message 1", which is all
     * 480 of them. A cursor of 0 would mean "I hold no history, send me the
     * tail" and yield only OC_BACKFILL_TAIL messages. */
    CHECK(send_backfill_after(&v, 1) == 0);
    /* The replay has begun once its first message is here; ~28 MB behind it
     * cannot drain while this reader is silent, so it is still replaying when
     * the live message below is sent. */
    int replayed = 0, done = 0, closed = 0, ascending = 1, live_after_done = 0, live_early = 0;
    uint64_t last = 0;
    for (int i = 0; i < 1000 && !replayed; i++) {
        oc_header hdr; oc_rbuf p;
        if (read_frame_or_quiet(&v, &hdr, &p) != 1) break;
        oc_broadcast bc;
        if (hdr.msg_type == OC_MSG_BROADCAST && oc_decode_broadcast(&p, &bc) == OC_OK) {
            last = bc.message_id;
            replayed = 1;
        }
    }
    CHECK(replayed == 1);

    /* Something new while the replay is part-sent. */
    client b;
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    {
        uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_send s; memset(&s, 0, sizeof s);
        s.channel_id = 1; memset(s.idem, 0x5E, OC_IDEM_SIZE);
        s.body = oc_slice_str("while you were replaying");
        CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) == OC_OK);
        CHECK(write_all(&b.conn, buf, w.len) == 0);
    }
    /* bob's own copy says the daemon has taken the send and fanned it out:
     * the live message is waiting behind the replay for the silent reader. */
    {
        oc_header hdr; oc_rbuf p; oc_broadcast bc; int mine = 0;
        for (int i = 0; i < 64 && !mine; i++)
            if (read_type(&b, OC_MSG_BROADCAST, &hdr, &p) == 0 && oc_decode_broadcast(&p, &bc) == OC_OK &&
                bc.body.len == 24 && memcmp(bc.body.ptr, "while you were replaying", 24) == 0) mine = 1;   /* contract: the test's own input, echoed */
        CHECK(mine);
    }

    for (int i = 0; i < 6000 && !live_after_done; i++) {
        oc_header hdr; oc_rbuf p;
        int rr = read_frame_or_quiet(&v, &hdr, &p);
        if (rr < 0) { closed = 1; break; }
        if (rr == 0) break;                          /* nothing more is coming */
        if (hdr.msg_type == OC_MSG_BACKFILL_DONE) {
            done = 1;
            if (live_early) break;                   /* the live one already came, too soon */
            continue;
        }
        if (hdr.msg_type != OC_MSG_BROADCAST) continue;
        oc_broadcast bc;
        if (oc_decode_broadcast(&p, &bc) != OC_OK) { CHECK(0); break; }
        /* Earlier suites posted to #general too, bob among them: the live
         * message is known by what it says. */
        int live = bc.body.len == 24 && memcmp(bc.body.ptr, "while you were replaying", 24) == 0;   /* contract: the test's own input, echoed */
        if (live) { if (done) live_after_done = 1; else live_early = 1; continue; }
        if (!done) {
            if (bc.message_id <= last) ascending = 0;
            last = bc.message_id;
            replayed++;
        }
    }
    if (closed || !done || replayed < 480 || live_early || !live_after_done)
        printf("  out_buffer_cap: closed=%d done=%d replayed=%d live_early=%d live_after_done=%d\n",
               closed, done, replayed, live_early, live_after_done);
    CHECK(closed == 0);
    CHECK(done == 1);
    CHECK(replayed >= 480 && replayed <= 500);   /* ours, plus earlier suites', up to OC_BACKFILL_MAX */
    CHECK(ascending);
    CHECK(live_early == 0 && live_after_done == 1);
    client_close(&b);

    /* The cap: replay again, stay silent, and let the channel produce ~1.5 MB
     * behind it. What waits for this reader passes 1 MiB and it is dropped.
     * Each step waits on something it can see rather than on time: the replay
     * has begun (its first message is here, and ~28 MB behind it cannot drain
     * into any kernel buffer while this reader is silent), and the channel's
     * new messages have been fanned out (bob, reading, has every one of them,
     * and the loop fans a message out to all its readers at once). */
    CHECK(send_backfill_after(&v, 1) == 0);
    int started = 0;
    for (int i = 0; i < 1000 && !started; i++) {
        oc_header hdr; oc_rbuf p;
        if (read_frame_or_quiet(&v, &hdr, &p) != 1) break;
        started = hdr.msg_type == OC_MSG_BROADCAST;
    }
    CHECK(started);
    client w;
    CHECK(client_open(&w, port, pin) == 0);
    CHECK(do_handshake(&w) == 0);
    CHECK(do_auth(&w, "bob", "pw-bob", &ub) == 0);
    seed_messages(dbw, flooder, 25, 60000, 0xC8);
    int seen = 0;
    for (int i = 0; i < 1000 && seen < 25; i++) {
        oc_header hdr; oc_rbuf p;
        if (read_frame_or_quiet(&w, &hdr, &p) != 1) break;
        if (hdr.msg_type == OC_MSG_BROADCAST) seen++;
    }
    CHECK(seen == 25);
    client_close(&w);
    int closed2 = 0, frames2 = 0, done2 = 0, after2 = 0;
    for (int i = 0; i < 20000; i++) {
        oc_header hdr; oc_rbuf p;
        int rr = read_frame_or_quiet(&v, &hdr, &p);
        if (rr < 0) { closed2 = 1; break; }
        if (rr == 0) break;                          /* quiet, and still connected */
        frames2++;
        if (hdr.msg_type == OC_MSG_BACKFILL_DONE) done2 = 1;
        else if (done2 && hdr.msg_type == OC_MSG_BROADCAST) after2++;
    }
    if (!closed2) printf("  out_buffer_cap: not closed; frames=%d done=%d broadcasts_after_done=%d\n",
                         frames2, done2, after2);
    CHECK(closed2 == 1);
    client_close(&v);
}

/* Wait until `c` is told `uid` has presence `status`, passing over what it was
 * told before (a sign-in's snapshot among it); 0, or -1 if it never is. */
static int wait_presence_of(client *c, uint64_t uid, uint8_t status) {
    for (int i = 0; i < 4096; i++) {
        oc_header hdr; oc_rbuf p;
        if (read_frame_raw(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OC_MSG_PRESENCE_UPDATE) continue;
        oc_presence_update pu;
        if (oc_decode_presence_update(&p, &pu) == OC_OK && pu.user_id == uid && pu.status == status) return 0;
    }
    return -1;
}

/* The loop's worst turn since the last reset, once the turn under way now has
 * been counted: a turn is recorded when the next begins (netloop.h). */
static uint64_t settled_turn_max(client *poke) {
    /* A turn's time is recorded when the next begins, and an idle loop begins
     * one only every half second: so `poke` asks for the channel list, twice,
     * and each answer is a turn -- cheap ones, far below what is measured. */
    oc_netloop_stats st;
    oc_netloop_stats_get(&st);
    uint64_t t0 = st.turns;
    for (int k = 1; k <= 2; k++) {
        uint8_t buf[32]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        if (oc_encode_list_channels(&w, OC_PROTOCOL_VERSION) == OC_OK) (void)send_frame(poke, buf, w.len);
        WAIT_UNTIL((oc_netloop_stats_get(&st), st.turns >= t0 + (uint64_t)k));
    }
    WAIT_UNTIL((oc_netloop_stats_get(&st), st.turns > t0 + 1));
    return st.turn_max_us;
}

/* A sign-in costs the loop about what telling everyone a presence change does
 * (ARCH-22). Both reach every one of a hundred people online; the sign-in also
 * sends the newcomer who each of them is, which with the indexes is a lookup per
 * person. Held by the connections the loop examines, not by time: a presence
 * change is one walk of everyone, a sign-in two (the newcomer's snapshot and the
 * announcement), and a walk per person -- how each person's presence and
 * do-not-disturb were found before the indexes -- is a hundred. The worst turn
 * of each is printed as a measurement; it is not a bound, since one preemption
 * of the loop inside the window moves it. */
static void test_login_bound(int port, const uint8_t *pin) {
    /* A hundred people, four rounds; ten and two under ThreadSanitizer, where
     * the bounds below hold as well and each sign-in costs far more. */
    enum { NMAX = 100 };
    const int N = TSAN_FEW(NMAX), R = TSAN_FEW(4);
    static client crowd[NMAX];
    uint64_t uids[NMAX];
    int open_ok = 1;
    for (int i = 0; i < N && open_ok; i++) {
        char un[16]; snprintf(un, sizeof un, "u%03d", i);
        open_ok = client_open(&crowd[i], port, pin) == 0 && do_handshake(&crowd[i]) == 0 &&
                  do_auth(&crowd[i], un, "pw", &uids[i]) == 0;
    }
    CHECK(open_ok);
    if (!open_ok) return;
    uint64_t presence_us = UINT64_MAX, login_us = UINT64_MAX, presence_v = UINT64_MAX, login_v = UINT64_MAX;
    for (int r = 0; r < R; r++) {
        uint8_t buf[32]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_set_presence sp = { (uint8_t)(r % 2 ? OC_PRESENCE_ONLINE : OC_PRESENCE_AWAY) };
        CHECK(oc_encode_set_presence(&w, OC_PROTOCOL_VERSION, &sp) == OC_OK);
        oc_netloop_stats_reset();
        CHECK(send_frame(&crowd[0], buf, w.len) == 0);
        CHECK(wait_presence_of(&crowd[N - 1], uids[0], sp.status) == 0);
        uint64_t m = settled_turn_max(&crowd[0]);
        if (m < presence_us) presence_us = m;
        oc_netloop_stats st; oc_netloop_stats_get(&st);
        if (st.live_visits < presence_v) presence_v = st.live_visits;
    }
    for (int r = 0; r < R; r++) {
        client b;
        uint64_t ub = 0;
        CHECK(client_open(&b, port, pin) == 0 && do_handshake(&b) == 0);
        oc_netloop_stats_reset();
        CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
        CHECK(wait_presence_of(&crowd[N - 1], ub, OC_PRESENCE_ONLINE) == 0);
        uint64_t m = settled_turn_max(&crowd[0]);
        if (m < login_us) login_us = m;
        oc_netloop_stats st; oc_netloop_stats_get(&st);
        if (st.live_visits < login_v) login_v = st.live_visits;
        client_close(&b);
        CHECK(wait_presence_of(&crowd[N - 1], ub, OC_PRESENCE_OFFLINE) == 0);   /* gone: the next is a first sign-in */
    }
    printf("  sign-in beside %d people: %llu connections examined, worst turn %llu us; "
           "a presence change to them: %llu, %llu us\n", N, (unsigned long long)login_v,
           (unsigned long long)login_us, (unsigned long long)presence_v, (unsigned long long)presence_us);
    CHECK(presence_v >= (uint64_t)N && presence_v < 2 * (uint64_t)(N + 8));            /* one walk of everyone */
    CHECK(login_v <= 3 * presence_v);                              /* a few walks, never one per person */
    for (int i = 0; i < N; i++) client_close(&crowd[i]);
}

static uint64_t g_crowd_ids[100];   /* u000..u099, registered at setup */

/* The next GROUP_INFO for `handle`, its id; 0 if none came. */
static uint64_t read_group_info(client *c, const char *handle, uint16_t *n_members) {
    for (int i = 0; i < 64; i++) {
        oc_header hdr; oc_rbuf p;
        if (read_type(c, OC_MSG_GROUP_INFO, &hdr, &p) != 0) return 0;
        uint64_t mem[OC_MAX_GROUP_MEMBERS]; oc_group_info gi;
        if (oc_decode_group_info(&p, &gi, mem, OC_MAX_GROUP_MEMBERS) != OC_OK) return 0;
        if (gi.handle.len == strlen(handle) && memcmp(gi.handle.ptr, handle, gi.handle.len) == 0) {
            if (n_members) *n_members = gi.count;
            return gi.group_id;
        }
    }
    return 0;
}

/* The next CHANNEL_INFO for `ch`: its joined flag, or -1. */
static int read_chinfo_joined(client *c, uint64_t ch) {
    for (int i = 0; i < 64; i++) {
        oc_header hdr; oc_rbuf p;
        if (read_type(c, OC_MSG_CHANNEL_INFO, &hdr, &p) != 0) return -1;
        oc_channel_info ci;
        if (oc_decode_channel_info(&p, &ci) == OC_OK && ci.channel_id == ch) return ci.joined;
    }
    return -1;
}

/* Beside every CHANNEL_INFO of a channel goes its CHANNEL_GROUPS, none
 * included (REQ-309); and the groups come to a client at sign-in after its user
 * list, unasked (REQ-307). */
static void test_groups_unasked(int port, const uint8_t *pin) {
    client a;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    oc_header hdr; oc_rbuf p;
    uint8_t buf[128]; oc_wbuf w;
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_users(&w, OC_PROTOCOL_VERSION) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_USER_LIST, &hdr, &p) == 0);
    CHECK(read_type(&a, OC_MSG_GROUPS_END, &hdr, &p) == 0);      /* never asked for */

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_channel cc = { oc_slice_str("nogroups"), 1 };
    CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cc) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_CHANNEL_INFO);
    oc_channel_info ci; CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
    int saw = 0;
    for (int i = 0; i < 16 && !saw; i++) {
        if (read_frame_raw(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type != OC_MSG_CHANNEL_GROUPS) continue;
        uint64_t gids[OC_MAX_CHANNEL_GROUPS]; oc_channel_groups cg;
        CHECK(oc_decode_channel_groups(&p, &cg, gids, OC_MAX_CHANNEL_GROUPS) == OC_OK);
        CHECK(cg.channel_id == ci.channel_id && cg.count == 0);
        saw = 1;
    }
    CHECK(saw);
    client_close(&a);
}

/* User groups over the wire (REQ-307-309): an admin creates one and everyone
 * hears of it; a member may not; a group given to a private channel brings its
 * member in -- told with the channel and its groups -- who can then post there,
 * cannot leave it, and is told the channel is gone when taken out of the group.
 * Carol plays the member here. */
static void test_groups_vertical(int port, const uint8_t *pin) {
    client a, b;
    CHECK(client_open(&a, port, pin) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(client_open(&b, port, pin) == 0); CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "carol", "pw", &ub) == 0);   /* bob was removed by test_admin_vertical */
    oc_header hdr; oc_rbuf p;
    uint8_t buf[512]; oc_wbuf w;

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_group cg = { oc_slice_str("wirecrew"), oc_slice_str("Wire crew"), oc_slice_str("") };
    CHECK(oc_encode_create_group(&w, OC_PROTOCOL_VERSION, &cg) == OC_OK && send_frame(&b, buf, w.len) == 0);
    uint16_t code = 0;
    CHECK(read_error(&b, &code) == 0 && code == OC_ERR_FORBIDDEN);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint64_t g = read_group_info(&a, "wirecrew", NULL);
    CHECK(g != 0 && read_group_info(&b, "wirecrew", NULL) == g);          /* everyone hears */

    static oc_group_members_op op;
    op.group_id = g; op.count = 1; op.user_ids[0] = ub;
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_group_members_op(&w, OC_PROTOCOL_VERSION, OC_MSG_GROUP_ADD_MEMBERS, &op) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint16_t nm = 0;
    CHECK(read_group_info(&b, "wirecrew", &nm) == g && nm == 1);

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_create_channel cc = { oc_slice_str("crewroom"), 0 };
    CHECK(oc_encode_create_channel(&w, OC_PROTOCOL_VERSION, &cc) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    oc_channel_info ci; CHECK(oc_decode_channel_info(&p, &ci) == OC_OK);
    uint64_t ch = ci.channel_id;

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_channel_group_op cgo = { ch, g };
    CHECK(oc_encode_channel_group_op(&w, OC_PROTOCOL_VERSION, OC_MSG_CHANNEL_ADD_GROUP, &cgo) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_chinfo_joined(&b, ch) == 1);                               /* bob is in, and told */
    CHECK(read_type(&b, OC_MSG_CHANNEL_GROUPS, &hdr, &p) == 0);
    uint64_t gids[OC_MAX_CHANNEL_GROUPS]; oc_channel_groups cgs;
    CHECK(oc_decode_channel_groups(&p, &cgs, gids, OC_MAX_CHANNEL_GROUPS) == OC_OK);
    CHECK(cgs.channel_id == ch && cgs.count == 1 && cgs.group_ids[0] == g);

    /* Alice's member list says carol is in only through the group. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_list_members lm = { ch };
    CHECK(oc_encode_list_members(&w, OC_PROTOCOL_VERSION, &lm) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_CHANNEL_VIA_GROUP, &hdr, &p) == 0);
    {
        uint64_t vids[OC_MAX_MEMBER_LIST]; oc_channel_via_group cv;
        CHECK(oc_decode_channel_via_group(&p, &cv, vids, OC_MAX_MEMBER_LIST) == OC_OK);
        CHECK(cv.channel_id == ch && cv.count == 1 && cv.user_ids[0] == ub);
    }

    /* He can post there, and alice hears it; an @group reaches him. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_send sm; memset(&sm, 0, sizeof sm);
    sm.channel_id = ch; memset(sm.idem, 0x47, OC_IDEM_SIZE);
    sm.body = oc_slice_str("in via @wirecrew");
    CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &sm) == OC_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&a, OC_MSG_BROADCAST, &hdr, &p) == 0);
    oc_broadcast bc; CHECK(oc_decode_broadcast(&p, &bc) == OC_OK && bc.channel_id == ch && bc.author_id == ub);

    /* A group larger than the notice's eight names, none of them in the
     * channel: the notice names eight, and the total follows it (REQ-308). */
    {
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_create_group cb = { oc_slice_str("wirecrowd"), oc_slice_str("Crowd"), oc_slice_str("") };
        CHECK(oc_encode_create_group(&w, OC_PROTOCOL_VERSION, &cb) == OC_OK && send_frame(&a, buf, w.len) == 0);
        uint64_t gb = read_group_info(&a, "wirecrowd", NULL);
        CHECK(gb != 0);
        static oc_group_members_op bop;
        bop.group_id = gb; bop.count = 10;
        for (int k = 0; k < 10; k++) bop.user_ids[k] = g_crowd_ids[k];
        uint8_t big[256]; oc_wbuf bw; oc_wbuf_init(&bw, big, sizeof big);
        CHECK(oc_encode_group_members_op(&bw, OC_PROTOCOL_VERSION, OC_MSG_GROUP_ADD_MEMBERS, &bop) == OC_OK);
        CHECK(send_frame(&a, big, bw.len) == 0);
        uint16_t nb = 0;
        CHECK(read_group_info(&a, "wirecrowd", &nb) == gb && nb == 10);
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_send sb; memset(&sb, 0, sizeof sb);
        sb.channel_id = ch; memset(sb.idem, 0x48, OC_IDEM_SIZE);
        sb.body = oc_slice_str("heads up @wirecrowd");
        CHECK(oc_encode_send(&w, OC_PROTOCOL_VERSION, &sb) == OC_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OC_MSG_MENTION_UNRESOLVED, &hdr, &p) == 0);
        oc_mention_unresolved mu; CHECK(oc_decode_mention_unresolved(&p, &mu) == OC_OK && mu.count == 8);
        CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_MENTION_UNRESOLVED_MORE);
        oc_mention_unresolved_more um;
        CHECK(oc_decode_mention_unresolved_more(&p, &um) == OC_OK && um.total == 10 &&
              um.message_id == mu.message_id);
    }

    /* He cannot leave: the group keeps him in. */
    oc_wbuf_init(&w, buf, sizeof buf);
    oc_channel_ref lc = { ch };
    CHECK(oc_encode_leave_channel(&w, OC_PROTOCOL_VERSION, &lc) == OC_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_error(&b, &code) == 0 && code == OC_ERR_MEMBER_VIA_GROUP);

    /* Out of the group: out of the channel, and told. */
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_group_members_op(&w, OC_PROTOCOL_VERSION, OC_MSG_GROUP_REMOVE_MEMBERS, &op) == OC_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_chinfo_joined(&b, ch) == 0);

    oc_wbuf_init(&w, buf, sizeof buf);
    oc_group_ref gr = { g };
    CHECK(oc_encode_delete_group(&w, OC_PROTOCOL_VERSION, &gr) == OC_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OC_MSG_GROUP_DELETED, &hdr, &p) == 0);
    oc_group_ref gd; CHECK(oc_decode_group_ref(&p, &gd) == OC_OK && gd.group_id == g);
    client_close(&b);
    client_close(&a);
}

/* The two states where the specification promises UNEXPECTED_MSG_TYPE and the
 * daemon used to say nothing: a first frame that is not HELLO (socket closed
 * with nothing written) and a post-auth type no branch claims (ignored
 * silently). Our own client can trigger neither; a third-party implementer gets
 * either a bare close or a frame that vanishes with the connection still up,
 * which is the least debuggable outcome available. */
static void test_unexpected_msg_type(int port, const uint8_t *pin) {
    /* --- first frame is not HELLO ------------------------------------------ */
    {
        client c;
        CHECK(client_open(&c, port, pin) == 0);
        uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_list_channels(&w, OC_PROTOCOL_VERSION) == OC_OK);
        CHECK(write_all(&c.conn, buf, w.len) == 0);

        oc_header hdr; oc_rbuf p;
        CHECK(read_frame(&c, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OC_MSG_REJECT);
        /* REJECT, not ERROR: no version has been negotiated, and REJECT is the
         * frame frozen at 1 that any peer of any era can read. */
        CHECK(hdr.version == 1);
        oc_reject rej;
        CHECK(oc_decode_reject(&p, &rej) == OC_OK);
        CHECK(rej.code == OC_ERR_UNEXPECTED_MSG_TYPE);
        CHECK(read_frame(&c, &hdr, &p) != 0);      /* and then closed */
        client_close(&c);
    }

    /* --- post-auth type that no branch handles ---------------------------- */
    {
        client c;
        CHECK(client_open(&c, port, pin) == 0);
        CHECK(do_handshake(&c) == 0);
        uint64_t uid = 0;
        CHECK(do_auth(&c, "alice", "pw-alice", &uid) == 0);

        /* A well-formed frame whose msg_type is not defined at this version.
         * Built by encoding a real frame and patching the type in place —
         * oc_frame_begin/end are internal to protocol.c, and the point is the
         * dispatcher, not the encoder. msg_type is the u16 at offset 6. */
        uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        CHECK(oc_encode_list_channels(&w, OC_PROTOCOL_VERSION) == OC_OK);
        buf[6] = 0xEE; buf[7] = 0xEE;
        CHECK(write_all(&c.conn, buf, w.len) == 0);

        oc_header hdr; oc_rbuf p;
        CHECK(read_frame(&c, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OC_MSG_ERROR);
        oc_error err;
        CHECK(oc_decode_error(&p, &err) == OC_OK);
        CHECK(err.code == OC_ERR_UNEXPECTED_MSG_TYPE);
        CHECK(err.fatal == 1);
        CHECK(read_frame(&c, &hdr, &p) != 0);      /* fatal means closed */
        client_close(&c);
    }
}

/* A post-handshake frame carrying a version other than the negotiated one is
 * refused with a fatal ERROR and the connection closed. Before this, hdr.version
 * was written by both sides and read by neither: the field cost two bytes a
 * frame and bought nothing, and a peer that disagreed about a layout misparsed
 * the payload instead of being told — surfacing as a decode failure somewhere
 * downstream, which is what "connection lost" usually turns out to be. */
static void test_frame_version_mismatch(int port, const uint8_t *pin) {
    client a;
    CHECK(client_open(&a, port, pin) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);

    /* A frame that is valid in every respect except its version stamp. */
    uint8_t buf[64]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_channels(&w, OC_PROTOCOL_VERSION + 1) == OC_OK);
    CHECK(write_all(&a.conn, buf, w.len) == 0);

    oc_header hdr; oc_rbuf p;
    CHECK(read_frame(&a, &hdr, &p) == 0);
    CHECK(hdr.msg_type == OC_MSG_ERROR);
    oc_error err;
    CHECK(oc_decode_error(&p, &err) == OC_OK);
    CHECK(err.code == OC_ERR_VERSION_MISMATCH);
    CHECK(err.fatal == 1);
    /* The ERROR itself carries the negotiated version, not the offending one —
     * it has to be readable by the peer we are about to hang up on. */
    CHECK(hdr.version == OC_PROTOCOL_VERSION);
    /* Fatal means fatal: nothing further, and the socket closes. */
    CHECK(read_frame(&a, &hdr, &p) != 0);
    client_close(&a);

    /* The same frame at the negotiated version is answered normally — proving
     * the check rejects the version and not the frame. */
    client b;
    CHECK(client_open(&b, port, pin) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "alice", "pw-alice", &ub) == 0);
    oc_wbuf_init(&w, buf, sizeof buf);
    CHECK(oc_encode_list_channels(&w, OC_PROTOCOL_VERSION) == OC_OK);
    CHECK(write_all(&b.conn, buf, w.len) == 0);
    CHECK(read_frame(&b, &hdr, &p) == 0);
    CHECK(hdr.msg_type == OC_MSG_CHANNEL_LIST);
    client_close(&b);
}

/* Concurrency load: many clients connect, authenticate,
 * and send at once, exercising the accept path + writer + fan-out under
 * contention. Each must get an ack for every message it sent — proving the
 * two-thread (now three-thread) model stays correct and deadlock-free under
 * concurrent load. */
struct load_arg { int port; const uint8_t *pin; int tid; int ok; };
static void *load_client(void *vp) {
    struct load_arg *a = (struct load_arg *)vp;
    client c;
    if (client_open(&c, a->port, a->pin) != 0) return NULL;
    if (do_handshake(&c) != 0) { client_close(&c); return NULL; }
    uint64_t uid = 0;
    if (do_auth(&c, "alice", "pw-alice", &uid) != 0) { client_close(&c); return NULL; }

    const int K = 5;   /* under the 30/3s send rate limit */
    for (int i = 0; i < K; i++) {
        uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_send s = {0}; s.channel_id = 1;
        memset(s.idem, 0, OC_IDEM_SIZE);
        s.idem[0] = (uint8_t)i; s.idem[1] = (uint8_t)a->tid; s.idem[2] = 0xEE; /* globally unique */
        s.body = oc_slice_str("load");
        if (oc_encode_send(&w, OC_PROTOCOL_VERSION, &s) != OC_OK) { client_close(&c); return NULL; }
        if (write_all(&c.conn, buf, w.len) != 0) { client_close(&c); return NULL; }
    }
    /* Read until our K acks arrive (draining the interleaved broadcasts). */
    int acks = 0;
    for (int i = 0; i < 4000 && acks < K; i++) {
        oc_header hdr; oc_rbuf p;
        if (read_frame(&c, &hdr, &p) != 0) break;
        if (hdr.msg_type == OC_MSG_SEND_ACK) acks++;
    }
    client_close(&c);
    a->ok = (acks == K);
    return NULL;
}

static void test_concurrent_load(int port, const uint8_t *pin) {
    enum { N = 8 };
    pthread_t th[N];
    struct load_arg args[N];
    for (int i = 0; i < N; i++) {
        args[i].port = port; args[i].pin = pin; args[i].tid = i; args[i].ok = 0;
        CHECK(pthread_create(&th[i], NULL, load_client, &args[i]) == 0);
    }
    for (int i = 0; i < N; i++) pthread_join(th[i], NULL);
    for (int i = 0; i < N; i++) CHECK(args[i].ok == 1);
}

/* The per-address cap (OPENCHIME_DEV_CONNS_PER_IP, 2 here) on the TLS port, run
 * in test_http_stack's loop: two in and the third refused at accept, a close
 * giving its place back, and IPv6 counted by its /64 apart from 127.0.0.1. */
static void throttle_checks(struct loop_arg *L, const uint8_t *pin2) {
    int port = L->port;
    /* Two connections from loopback are within the cap, once the health
     * connections' closes are counted out (the loop's own count). */
    client a, b;
    CHECK(WAIT_UNTIL(loop_conns(L) == 0));
    CHECK(client_open(&a, port, pin2) == 0);
    CHECK(client_open(&b, port, pin2) == 0);
    /* The third is refused at accept — its TLS handshake never completes. */
    client c;
    int rc = client_open(&c, port, pin2);
    CHECK(rc != 0);
    if (rc == 0) client_close(&c);

    /* A close gives its place back: once the daemon has seen one go, the next
     * connection from the same address is let in, and the one after it is not. */
    client_close(&a);
    CHECK(WAIT_UNTIL(loop_conns(L) == 1));   /* b alone: the refused one was never counted */
    int back = client_open(&c, port, pin2);
    CHECK(back == 0);
    client d;
    int over = client_open(&d, port, pin2);
    CHECK(over != 0);
    if (over == 0) client_close(&d);

    /* Over IPv6 the source is the /64, and ::1 is counted like any other
     * address: two are in, the third is not -- while the two IPv4 connections
     * still held count against 127.0.0.1, not against it. */
    int probe = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 p6; memset(&p6, 0, sizeof p6);
    p6.sin6_family = AF_INET6; p6.sin6_addr = in6addr_loopback;
    int have6 = probe >= 0 && bind(probe, (struct sockaddr *)&p6, sizeof p6) == 0;
    if (probe >= 0) close(probe);
    if (have6) {
        g_client_v6 = 1;
        client e, f, g;
        CHECK(client_open(&e, port, pin2) == 0);
        CHECK(client_open(&f, port, pin2) == 0);
        int third = client_open(&g, port, pin2);
        CHECK(third != 0);
        if (third == 0) client_close(&g);
        client_close(&e);
        client_close(&f);
        g_client_v6 = 0;
    } else {
        SKIP("no IPv6 loopback on this host: the IPv6 cap is not checked");
    }

    client_close(&b);
    if (back == 0) client_close(&c);

}


/* A plaintext connection to `port` (listening already: start_loop); -1 if none. */
static int plain_connect(int port) {
    struct sockaddr_in addr; memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    int fd = -1;
    WAIT_UNTIL(try_connect(&fd, (struct sockaddr *)&addr, sizeof addr));
    return fd;
}

static size_t plain_read_all(int fd, char *buf, size_t cap) {
    size_t got = 0;
    while (got + 1 < cap) {
        ssize_t r = recv(fd, buf + got, cap - 1 - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
    }
    buf[got] = 0;
    return got;
}

/* Send `req` on a fresh plaintext connection and read the answer to its close. */
static size_t plain_exchange(int port, const char *req, char *buf, size_t cap) {
    buf[0] = 0;
    int fd = plain_connect(port);
    if (fd < 0) return 0;
    size_t n = 0;
    if (send(fd, req, strlen(req), 0) == (ssize_t)strlen(req)) n = plain_read_all(fd, buf, cap);
    close(fd);
    return n;
}

/* The HTTP stack over the wire (ARCH-32, ARCH-25), on a loop of its own with a
 * health port and a cap of two connections per address:
 *   - /healthz answers OK and every other path the landing page, in plaintext,
 *     served by the loop's I/O threads;
 *   - on the TLS port an HTTP client gets 404 for a path nothing names and 405
 *     for the webhook under the wrong method (the post itself is
 *     test_webhook_vertical, unchanged);
 *   - a client that stalls is answered 408 on either port;
 *   - the health port counts against the same per-address cap as the TLS port;
 *   - and it is the loop's: once the loop stops, nothing answers it. */
static void test_http_stack(void) {
    setenv("OPENCHIME_DEV_CONNS_PER_IP", "2", 1);
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_http.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_http.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw2 != NULL);

    /* The web client the daemon serves (webapp.h): the page and the loader
     * are compiled in, the wasm beside the binary -- stood in for by a small
     * file -- is read once, and its routes join both sites; without one the
     * sites are as they were. */
    {
        char werr[256] = "";
        CHECK(!oc_webapp_load(tpath("no-such-dir"), werr, sizeof werr) && werr[0]);
        CHECK(!oc_webapp_is_redirect("http://x/app/", 13, "x"));
        oc_mkdir(tpath("itest_webapp"));
        oc_mkdir(tpath("itest_webapp/web"));
        FILE *f;
        f = fopen(tpath("itest_webapp/web/openchime.wasm"), "wb"); CHECK(f); if (f) { fwrite("\0asm", 1, 4, f); fclose(f); }
        /* Its gzip copy, as the web client's build writes it: sent to a browser that takes
         * gzip, when its trailer says it is of this wasm and no other. */
        static const unsigned char GZ[] = { 0x1f,0x8b,0x08,0x00,0x00,0x00,0x00,0x00,0x02,0x03,0x63,0x48,
                                            0x2c,0xce,0x05,0x00,0xdb,0x49,0x40,0x5f,0x04,0x00,0x00,0x00 };
        CHECK(oc_webapp_gzip_matches(GZ, sizeof GZ, "\0asm", 4));
        CHECK(!oc_webapp_gzip_matches(GZ, sizeof GZ, "\0asn", 4));     /* another wasm's copy */
        CHECK(!oc_webapp_gzip_matches(GZ, sizeof GZ, "\0asm!", 5));
        CHECK(!oc_webapp_gzip_matches(GZ + 1, sizeof GZ - 1, "\0asm", 4));   /* not gzip */
        CHECK(!oc_webapp_gzip_matches(GZ, 10, "\0asm", 4));
        f = fopen(tpath("itest_webapp/web/openchime.wasm.gz"), "wb"); CHECK(f); if (f) { fwrite(GZ, 1, sizeof GZ, f); fclose(f); }
        /* A daemon built without the client (WEB=0) refuses to serve it and
         * says why; one built with it loads. The route assertions below
         * follow the same split. */
        if (oc_webapp_built()) {
            CHECK(oc_webapp_load(tpath("itest_webapp"), werr, sizeof werr));
            CHECK(oc_webapp_loaded());
        } else {
            werr[0] = '\0';
            CHECK(!oc_webapp_load(tpath("itest_webapp"), werr, sizeof werr));
            CHECK(!oc_webapp_loaded() && werr[0]);   /* and says why */
        }
        /* The redirect a browser sign-in may name: the page's own origin at
         * /app/ exactly, for the Host its connection was upgraded with. */
        CHECK(oc_webapp_is_redirect("https://chat.example:8443/app/", 30, "chat.example:8443") == oc_webapp_built());
        CHECK(!oc_webapp_is_redirect("http://127.0.0.1:8080/app/", 26, "127.0.0.1:8080"));   /* https only */
        CHECK(!oc_webapp_is_redirect("https://chat.example:8443/app/x", 31, "chat.example:8443"));
        CHECK(!oc_webapp_is_redirect("https://chat.example:8443/app/", 30, "other.example"));
        CHECK(!oc_webapp_is_redirect("https://chat.example:8443/app/", 30, ""));
    }

    oc_netloop_set_health_port(0);   /* a port the kernel picks, read back from the loop */
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 1);
    int hport = __atomic_load_n(&arg2.view.health_port, __ATOMIC_ACQUIRE);
    oc_netloop_set_health_port(-1);   /* read at start: this loop has it, no later one */
    CHECK(port != 0 && hport != 0);

    static char resp[8192];
    CHECK(plain_exchange(hport, "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "\r\n\r\nOK") &&
          strstr(resp, "Content-Type: text/plain\r\n"));   /* contract: HTTP */
    CHECK(plain_exchange(hport, "GET /healthz?probe=1 HTTP/1.0\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "\r\n\r\nOK"));
    /* The web client is the TLS port's (below): in the clear the landing page
     * stands, app or no app. */
    CHECK(plain_exchange(hport, "GET / HTTP/1.1\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 &&
          strstr(resp, "text/html") && strstr(resp, "data-oc-page=\"landing\""));
    CHECK(plain_exchange(hport, "GET /app/ HTTP/1.1\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "data-oc-page=\"landing\""));
    /* With a web client beside the daemon, the page says where it is. */
    CHECK(strstr(resp, "&mdash;") == NULL && (!oc_webapp_loaded() || strstr(resp, "/app/") != NULL));
    /* At the name adopted from central, from the next request on, and not once it is dropped. */
    CHECK(strstr(resp, "https://acme.example.net") == NULL);
    oc_netloop_set_adopted_address("acme.example.net");
    CHECK(plain_exchange(hport, "GET / HTTP/1.1\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "data-oc-page=\"landing\""));
    CHECK(!oc_webapp_loaded() || strstr(resp, "https://acme.example.net") != NULL);
    oc_netloop_set_adopted_address(NULL);
    CHECK(plain_exchange(hport, "GET / HTTP/1.1\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strstr(resp, "data-oc-page=\"landing\"") && strstr(resp, "https://acme.example.net") == NULL);
    CHECK(plain_exchange(hport, "POST /anything/else HTTP/1.1\r\nContent-Length: 2\r\n\r\nhi",
                         resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "data-oc-page=\"landing\""));
    CHECK(plain_exchange(hport, "NOT HTTP\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 400 ", 13) == 0);

    /* The TLS port's HTTP side: what it does not serve, it refuses there. */
    client h;
    CHECK(http_client_open(&h, port, pin2) == 0);
    /* ...but with the web client served (webapp.h) its front door is the
     * client: "/" sends a browser to /app/, which comes with the isolation
     * headers wasm threads need, the loader and the wasm under it. */
    const char *r0 = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    CHECK(write_all(&h.conn, (const uint8_t *)r0, strlen(r0)) == 0);
    http_read_response(&h, resp, sizeof resp);
    if (oc_webapp_built()) {
        CHECK(strncmp(resp, "HTTP/1.1 302 ", 13) == 0 && strstr(resp, "Location: /app/\r\n"));   /* contract: HTTP */
        client_close(&h);
        CHECK(http_client_open(&h, port, pin2) == 0);
        const char *ra = "GET /app/ HTTP/1.1\r\nHost: x\r\n\r\n";
        CHECK(write_all(&h.conn, (const uint8_t *)ra, strlen(ra)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "text/html") &&
              strstr(resp, "Cross-Origin-Opener-Policy: same-origin\r\n") &&   /* contract: HTTP */
              strstr(resp, "Cross-Origin-Embedder-Policy: require-corp\r\n") &&   /* contract: HTTP */
              strstr(resp, "<canvas id=\"canvas\""));   /* contract: the page's markup */
        client_close(&h);
        CHECK(http_client_open(&h, port, pin2) == 0);
        const char *rw = "GET /app/openchime.wasm HTTP/1.1\r\nHost: x\r\n\r\n";
        CHECK(write_all(&h.conn, (const uint8_t *)rw, strlen(rw)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "Content-Type: application/wasm\r\n") &&   /* contract: HTTP */
              strstr(resp, "X-OC-Size: 4\r\n") && strstr(resp, "Content-Length: 4\r\n") &&   /* contract: HTTP */
              !strstr(resp, "Content-Encoding"));
        /* A browser that takes gzip gets the copy, its size beside it, and an
         * ETag; asking again with that ETag downloads nothing. */
        client_close(&h);
        CHECK(http_client_open(&h, port, pin2) == 0);
        const char *rg = "GET /app/openchime.wasm HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip, br\r\n\r\n";
        CHECK(write_all(&h.conn, (const uint8_t *)rg, strlen(rg)) == 0);
        http_read_response(&h, resp, sizeof resp);
        char etag[64] = "";
        const char *et = strstr(resp, "ETag: ");   /* contract: HTTP */
        if (et) sscanf(et + 6, "%63[^\r]", etag);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "Content-Encoding: gzip\r\n") &&   /* contract: HTTP */
              strstr(resp, "Content-Length: 24\r\n") && strstr(resp, "X-OC-Size: 4\r\n") &&   /* contract: HTTP */
              strstr(resp, "Vary: Accept-Encoding\r\n") && strstr(etag, "-gz\""));   /* contract: HTTP */
        client_close(&h);
        CHECK(http_client_open(&h, port, pin2) == 0);
        char rn[256];
        snprintf(rn, sizeof rn, "GET /app/openchime.wasm HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\n"
                                "If-None-Match: %s\r\n\r\n", etag);
        CHECK(write_all(&h.conn, (const uint8_t *)rn, strlen(rn)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 304 Not Modified\r\n", 27) == 0 && strstr(resp, etag) &&   /* contract: HTTP */
              !strstr(resp, "Content-Length"));
        /* The loader, compiled in gzipped as well. */
        client_close(&h);
        CHECK(http_client_open(&h, port, pin2) == 0);
        const char *rj = "GET /app/openchime.js HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\n\r\n";
        CHECK(write_all(&h.conn, (const uint8_t *)rj, strlen(rj)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "Content-Encoding: gzip\r\n") &&   /* contract: HTTP */
              strstr(resp, "ETag: \""));   /* contract: HTTP */
    } else {
        /* No client in this daemon: the TLS port has no front door, and
         * refuses "/" as it does anything else it does not serve. */
        CHECK(strncmp(resp, "HTTP/1.1 404 ", 13) == 0);
    }
    client_close(&h);
    CHECK(http_client_open(&h, port, pin2) == 0);
    const char *r1 = "GET /nothing-here HTTP/1.1\r\nHost: x\r\n\r\n";
    CHECK(write_all(&h.conn, (const uint8_t *)r1, strlen(r1)) == 0);
    http_read_response(&h, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 404 ", 13) == 0);
    client_close(&h);
    CHECK(http_client_open(&h, port, pin2) == 0);
    const char *r2 = "GET /webhook/00 HTTP/1.1\r\nHost: x\r\n\r\n";
    CHECK(write_all(&h.conn, (const uint8_t *)r2, strlen(r2)) == 0);
    http_read_response(&h, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 405 ", 13) == 0);
    client_close(&h);

    /* A stalled request's 408 is test_ioloop's, on both kinds of socket. */

    /* One cap for both ports: two idle health connections from loopback fill
     * it, so a third on either port is closed unanswered. */
    CHECK(WAIT_UNTIL(loop_conns(&arg2) == 0));     /* the closes above are counted out */
    int a = plain_connect(hport), b = plain_connect(hport);
    CHECK(a >= 0 && b >= 0);
    CHECK(WAIT_UNTIL(loop_conns(&arg2) == 2));     /* both in, and counted */
    int c3 = plain_connect(hport);
    CHECK(c3 >= 0);
    if (c3 >= 0) {
        (void)send(c3, "GET /healthz HTTP/1.1\r\n\r\n", 26, 0);
        CHECK(plain_read_all(c3, resp, sizeof resp) == 0);   /* closed at accept, nothing said */
        close(c3);
    }
    client t;
    int over = client_open(&t, port, pin2);
    CHECK(over != 0);
    if (over == 0) client_close(&t);
    if (a >= 0) close(a);
    if (b >= 0) close(b);
    throttle_checks(&arg2, pin2);

    /* The WebSocket transport (ioloop.c, the browser client's): the upgrade on
     * /ws is answered 101 with the key's accept value and the offered
     * subprotocol echoed; a masked binary frame carrying HELLO is answered with
     * WELCOME and AUTH_CHALLENGE, each in a frame of its own; a ping is
     * answered with a pong; a frame that is not masked ends the connection. */
    {
        CHECK(WAIT_UNTIL(loop_conns(&arg2) == 0));   /* the closes above are counted out of the cap */
        int ws = plain_connect(hport);
        CHECK(ws >= 0);
        if (ws >= 0) {
            const char *up = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                             "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                             "Sec-WebSocket-Protocol: binary, base64\r\n\r\n";
            CHECK(send(ws, up, strlen(up), 0) == (ssize_t)strlen(up));
            static uint8_t rb[65536]; size_t got = 0; const uint8_t *body = NULL;
            /* Blocking reads, until the answer's head is in. */
            while (!body) {
                ssize_t r = recv(ws, rb + got, sizeof rb - got - 1, 0);
                if (r <= 0) break;
                got += (size_t)r; rb[got] = 0; body = (const uint8_t *)strstr((char *)rb, "\r\n\r\n"); if (body) body += 4;
            }
            CHECK(body != NULL);
            CHECK(strncmp((char *)rb, "HTTP/1.1 101 ", 13) == 0);
            CHECK(strstr((char *)rb, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n") != NULL);   /* contract: HTTP */
            CHECK(strstr((char *)rb, "Sec-WebSocket-Protocol: binary\r\n") != NULL);   /* contract: HTTP */
            /* HELLO, masked, as a client must send it. */
            uint8_t hb[128]; oc_wbuf hw; oc_wbuf_init(&hw, hb, sizeof hb);
            oc_hello h = { OC_PROTOCOL_VERSION, OC_PROTOCOL_VERSION, oc_slice_str("itest-ws") };
            CHECK(oc_encode_hello(&hw, &h) == OC_OK);
            uint8_t fr[160]; size_t fl = 0;
            fr[fl++] = 0x82; fr[fl++] = (uint8_t)(0x80 | hw.len);
            uint8_t mask[4] = { 0x12, 0x34, 0x56, 0x78 };
            memcpy(fr + fl, mask, 4); fl += 4;
            for (size_t i = 0; i < hw.len; i++) fr[fl++] = hb[i] ^ mask[i & 3];
            CHECK(send(ws, fr, fl, 0) == (ssize_t)fl);
            /* WELCOME then AUTH_CHALLENGE come back in unmasked binary frames; a
             * WebSocket frame carries whatever one send held, so the protocol
             * frames are read out of the payloads as one stream, as a client's
             * frame buffer reads them. */
            size_t have = got - (size_t)(body - rb);
            memmove(rb, body, have); got = have;
            static uint8_t stream[65536]; size_t slen = 0, at = 0;
            int seen = 0; uint16_t types[2] = { 0, 0 };
            while (seen < 2) {
                while (got - at >= 2) {
                    uint8_t b0 = rb[at], b1 = rb[at + 1];
                    size_t hl = 2, plen = b1 & 0x7f;
                    CHECK((b1 & 0x80) == 0);                    /* server frames are unmasked */
                    if (plen == 126) { if (got - at < 4) break; plen = ((size_t)rb[at + 2] << 8) | rb[at + 3]; hl = 4; }
                    if (got - at < hl + plen) break;
                    CHECK((b0 & 0x0f) == 0x2);
                    if (slen + plen <= sizeof stream) { memcpy(stream + slen, rb + at + hl, plen); slen += plen; }
                    at += hl + plen;
                }
                size_t sat = 0; seen = 0;
                while (slen - sat >= OC_HEADER_SIZE) {
                    size_t flen = ((size_t)stream[sat] << 24) | ((size_t)stream[sat + 1] << 16) |
                                  ((size_t)stream[sat + 2] << 8) | stream[sat + 3];
                    if (slen - sat < 4 + flen) break;          /* length counts version, type and payload */
                    if (seen < 2) types[seen] = (uint16_t)((stream[sat + 6] << 8) | stream[sat + 7]);
                    seen++;
                    sat += 4 + flen;
                }
                if (seen >= 2) break;
                ssize_t r = recv(ws, rb + got, sizeof rb - got, 0);
                if (r <= 0) break;
                got += (size_t)r;
            }
            CHECK(seen >= 2);
            CHECK(types[0] == OC_MSG_WELCOME);
            CHECK(types[1] == OC_MSG_AUTH_CHALLENGE);
            /* A ping with a payload comes back as a pong with the same payload. */
            uint8_t ping[16] = { 0x89, 0x84, 1, 2, 3, 4 };
            const uint8_t pp[4] = { 'p', 'i', 'n', 'g' };
            for (int i = 0; i < 4; i++) ping[6 + i] = pp[i] ^ ping[2 + (i & 3)];
            CHECK(send(ws, ping, 10, 0) == 10);
            uint8_t pong[8]; size_t pg = 0;
            while (pg < 6) {
                ssize_t r = recv(ws, pong + pg, 6 - pg, 0);
                if (r <= 0) break;
                pg += (size_t)r;
            }
            CHECK(pg == 6 && pong[0] == 0x8A && pong[1] == 4 && memcmp(pong + 2, "ping", 4) == 0);
            /* An unmasked frame is not a browser's: the connection ends. */
            uint8_t bad[4] = { 0x82, 0x02, 0, 0 };
            CHECK(send(ws, bad, 4, 0) == 4);
            int closed = 0;
            while (!closed) {
                ssize_t r = recv(ws, rb, sizeof rb, 0);   /* anything still queued is read past */
                if (r == 0) closed = 1;
                else if (r < 0) break;
            }
            CHECK(closed);
            close(ws);
        }
        CHECK(WAIT_UNTIL(loop_conns(&arg2) == 0));   /* the close is counted out */
    }

    stop_loop(&arg2, th2);
    /* The health port was the loop's: with the loop gone, nobody answers it. */
    {
        int g = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = htons((uint16_t)hport);
        CHECK(connect(g, (struct sockaddr *)&sa, sizeof sa) != 0);
        close(g);
    }
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    unsetenv("OPENCHIME_DEV_CONNS_PER_IP");
    db_unlink("itest_http.db");
}

/* Send AUTH_BEGIN; on AUTH_REDIRECT copy the URL out and return 0, on ERROR
 * return its code, else -1. */
static int auth_begin(client *c, const char *source, const char *redirect, const char *challenge,
                      char *url, size_t cap) {
    uint8_t buf[1024]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_auth_begin b = { oc_slice_str(source), oc_slice_str(redirect), oc_slice_str(challenge) };
    if (oc_encode_auth_begin(&w, OC_PROTOCOL_VERSION, &b) != OC_OK) return -1;
    if (write_all(&c->conn, buf, w.len) != 0) return -1;
    oc_header hdr; oc_rbuf p;
    if (read_frame(c, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OC_MSG_ERROR) {
        oc_error e;
        return oc_decode_error(&p, &e) == OC_OK ? (int)e.code : -1;
    }
    if (hdr.msg_type != OC_MSG_AUTH_REDIRECT) return -1;
    oc_auth_redirect ar;
    if (oc_decode_auth_redirect(&p, &ar) != OC_OK || ar.authorize_url.len >= cap) return -1;
    memcpy(url, ar.authorize_url.ptr, ar.authorize_url.len);
    url[ar.authorize_url.len] = '\0';
    return 0;
}

/* A browser sign-in starts with the daemon building the relay's authorize URL
 * (AUTH.md §8.1). Its own loop, because it needs the relay source switched on. */
static void test_auth_begin(void) {
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_begin.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_begin.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw2 != NULL);
    /* Any P-256 public key will do: nothing here presents a token. */
    static const char PEM[] =
        "-----BEGIN PUBLIC KEY-----\n"
        "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEDqHKx+q7OAQmDqj5y9NaFRRyMFoH\n"
        "tdCjHSfxAGUIA9+4UU024HTVfwxlAyEJ/AZuJbyJG5DrtbEcEXSVdX1U1A==\n"
        "-----END PUBLIC KEY-----\n";
    CHECK(oc_dbwriter_configure_oidc(dbw2, "https://central.example", "ws_7f3a 9c/21", PEM,
                                     "https://central.example") == 0);
    CHECK(oc_dbwriter_register_local(dbw2, "alice", "pw-alice", OC_ROLE_OWNER, 2048) != 0);

    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);

    static const char CH[] = "JBbiqONGWPaAmwXk_8bT6UnlPfrn65D32eZlJS-zGG0";
    client c;
    CHECK(client_open(&c, port, pin2) == 0);
    /* Both sources are offered: enabling the relay did not switch passwords off. */
    {
        CHECK(send_hello(&c, OC_PROTOCOL_VERSION, OC_PROTOCOL_VERSION) == 0);
        oc_header hdr; oc_rbuf p;
        CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_WELCOME);
        CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OC_MSG_AUTH_CHALLENGE);
        oc_auth_challenge ch;
        CHECK(oc_decode_auth_challenge(&p, &ch) == OC_OK);
        CHECK(ch.n_sources == 2);
        CHECK(ch.sources[0].kind == OC_SOURCE_LOCAL && ch.sources[1].kind == OC_SOURCE_RELAY);
        CHECK(ch.sources[1].id.len == 5 && memcmp(ch.sources[1].id.ptr, "relay", 5) == 0);
    }
    char url[2048];
    /* The whole URL is the daemon's, with everything it was given escaped. */
    CHECK(auth_begin(&c, "relay", "http://127.0.0.1:53111/cb?x=1&y=2", CH, url, sizeof url) == 0);
    CHECK(strcmp(url, "https://central.example/v1/workspace/oidc/authorize?workspace=ws_7f3a%209c%2F21"
                      "&redirect_uri=http%3A%2F%2F127.0.0.1%3A53111%2Fcb%3Fx%3D1%26y%3D2"
                      "&nonce=JBbiqONGWPaAmwXk_8bT6UnlPfrn65D32eZlJS-zGG0") == 0);
    CHECK(auth_begin(&c, "relay", "http://localhost/cb", CH, url, sizeof url) == 0);
    CHECK(auth_begin(&c, "relay", "http://[::1]:9/", CH, url, sizeof url) == 0);
    /* Anything that is not loopback is refused, however much it looks like it. */
    static const char *const BAD[] = {
        "https://127.0.0.1/cb", "http://127.0.0.1.evil.example/cb", "http://127.0.0.1@evil.example/",
        "http://evil.example/127.0.0.1", "http://localhost.evil.example/", "http://127.0.0.1:99999999/",
        "http://127.0.0.1:/cb", "http://127.0.0.1/cb#frag", "http://127.0.0.1/c b", "app://callback", "",
    };
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++)
        CHECK(auth_begin(&c, "relay", BAD[i], CH, url, sizeof url) == OC_ERR_AUTH_INVALID_TOKEN);
    /* A challenge that cannot be a SHA-256, and a source nobody offered. */
    CHECK(auth_begin(&c, "relay", "http://127.0.0.1/cb", "short", url, sizeof url) == OC_ERR_AUTH_INVALID_TOKEN);
    CHECK(auth_begin(&c, "acme-sso", "http://127.0.0.1/cb", CH, url, sizeof url) == OC_ERR_AUTH_SOURCE_UNAVAILABLE);
    /* The local source signs in on the daemon's own pages (AUTH.md §8.10): the
     * answer is a path, and the client picks the origin. */
    CHECK(auth_begin(&c, "local", "http://127.0.0.1/cb", CH, url, sizeof url) == 0);
    CHECK(strcmp(url, "/signin?redirect_uri=http%3A%2F%2F127.0.0.1%2Fcb"
                      "&nonce=JBbiqONGWPaAmwXk_8bT6UnlPfrn65D32eZlJS-zGG0") == 0);
    CHECK(auth_begin(&c, "local", "https://evil.example/cb", CH, url, sizeof url) == OC_ERR_AUTH_INVALID_TOKEN);
    client_close(&c);

    /* A loop with no call relay -- the main loop holds the suite's audio socket,
     * so this one has none -- answers a call with CALL_UNAVAILABLE. */
    {
        client a;
        CHECK(client_open(&a, port, pin2) == 0); CHECK(do_handshake(&a) == 0);
        uint64_t ua = 0;
        CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
        oc_header hdr; oc_rbuf p; uint8_t buf[128]; oc_wbuf w;
        oc_wbuf_init(&w, buf, sizeof buf);
        oc_call_start cs = { 0, oc_slice_str("standup"), {0}, OC_CALL_CODEC_VP9, 0, NULL };
        CHECK(oc_encode_call_start(&w, OC_PROTOCOL_VERSION, &cs) == OC_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OC_MSG_ERROR, &hdr, &p) == 0);
        oc_error er; CHECK(oc_decode_error(&p, &er) == OC_OK && er.code == OC_ERR_CALL_UNAVAILABLE);
        client_close(&a);
    }

    stop_loop(&arg2, th2);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    db_unlink("itest_begin.db");
}

/* Behind a forwarder (proxyproto.h): the address the limits key on is the one the
 * forwarder's header names, believed only because the forwarder is trusted. Its
 * own loop, with loopback as the trusted forwarder and a per-address cap of two. */
static void test_proxy_header(void) {
    setenv("OPENCHIME_TRUSTED_PROXIES", "127.0.0.0/8", 1);
    setenv("OPENCHIME_DEV_CONNS_PER_IP", "2", 1);
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    db_unlink("itest_proxy.db");
    oc_dbwriter *dbw2 = oc_dbwriter_start(tpath("itest_proxy.db"));
    if (dbw2) oc_dbwriter_set_pw_mem(dbw2, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw2 != NULL);
    struct loop_arg arg2;
    pthread_t th2;
    int port = start_loop(&arg2, &th2, &srv2, dbw2, 0);
    CHECK(port != 0);

    static const uint8_t SIG[12] = { 0x0D,0x0A,0x0D,0x0A,0x00,0x0D,0x0A,0x51,0x55,0x49,0x54,0x0A };
    uint8_t from7[28], from8[28];
    memcpy(from7, SIG, 12); from7[12] = 0x21; from7[13] = 0x11; from7[14] = 0; from7[15] = 12;
    memset(from7 + 16, 0, 12);
    from7[16] = 203; from7[17] = 0; from7[18] = 113; from7[19] = 7;
    memcpy(from8, from7, sizeof from8); from8[19] = 8;

    /* TLS begins on the byte after the header, and the session is an ordinary one. */
    client a, b, c, d, e;
    CHECK(client_open_with(&a, port, pin2, from7, sizeof from7) == 0);
    CHECK(do_handshake(&a) == 0);
    /* The cap counts the CLIENT the header names: two from .7, and the third is
     * refused — while .8, through the same forwarder, is somebody else. With the
     * forwarder's own address counted, all of these would be one client. */
    CHECK(client_open_with(&b, port, pin2, from7, sizeof from7) == 0);
    int third = client_open_with(&c, port, pin2, from7, sizeof from7);
    CHECK(third != 0);
    CHECK(client_open_with(&d, port, pin2, from8, sizeof from8) == 0);
    /* A trusted forwarder that sends no header is misconfigured, and is closed
     * rather than guessed about. */
    int bare = client_open(&e, port, pin2);
    CHECK(bare != 0);

    client_close(&a); client_close(&b); client_close(&d);
    if (third == 0) client_close(&c);
    if (bare == 0) client_close(&e);
    stop_loop(&arg2, th2);
    oc_dbwriter_stop(dbw2);
    oc_tls_server_free(&srv2);
    unsetenv("OPENCHIME_TRUSTED_PROXIES");
    unsetenv("OPENCHIME_DEV_CONNS_PER_IP");
    db_unlink("itest_proxy.db");
}

/* The allowed networks (REQ-192): a client outside OPENCHIME_ALLOWED_NETWORKS is
 * closed before TLS, whether it reaches the port directly or through a trusted
 * forwarder, and counted; the health port answers everyone. Each case is a loop
 * of its own, started with the setting it is about. */
static int allowed_loop(struct loop_arg *a, pthread_t *th, oc_tls_server *srv, oc_dbwriter **dbw,
                        const char *nets, const char *trusted, int health) {
    if (nets) setenv("OPENCHIME_ALLOWED_NETWORKS", nets, 1); else unsetenv("OPENCHIME_ALLOWED_NETWORKS");
    if (trusted) setenv("OPENCHIME_TRUSTED_PROXIES", trusted, 1); else unsetenv("OPENCHIME_TRUSTED_PROXIES");
    db_unlink("itest_allowed.db");
    *dbw = oc_dbwriter_start(tpath("itest_allowed.db"));
    if (*dbw) oc_dbwriter_set_pw_mem(*dbw, 2048);
    if (health) oc_netloop_set_health_port(0);
    int port = *dbw ? start_loop(a, th, srv, *dbw, health) : 0;
    if (health) oc_netloop_set_health_port(-1);
    return port;
}

static void allowed_loop_end(struct loop_arg *a, pthread_t th, oc_dbwriter *dbw, int port) {
    if (port) stop_loop(a, th);
    if (dbw) oc_dbwriter_stop(dbw);
    db_unlink("itest_allowed.db");
    unsetenv("OPENCHIME_ALLOWED_NETWORKS");
    unsetenv("OPENCHIME_TRUSTED_PROXIES");
}

static void test_allowed_networks(void) {
    oc_tls_server srv2;
    CHECK(oc_tls_server_init(&srv2, NULL, NULL) == 0);
    uint8_t pin2[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv2, pin2) == 0);
    struct loop_arg arg2;
    pthread_t th2;
    oc_dbwriter *dbw2 = NULL;
    client a;

    /* Loopback outside the list: the TLS port closes it, counted; the health
     * port, which is never restricted, still answers it. */
    uint64_t before = oc_netloop_refused_networks();
    int port = allowed_loop(&arg2, &th2, &srv2, &dbw2, "203.0.113.0/24, 2001:db8::/32", NULL, 1);
    int hport = __atomic_load_n(&arg2.view.health_port, __ATOMIC_ACQUIRE);
    CHECK(port != 0 && hport != 0);
    int refused = client_open(&a, port, pin2);
    CHECK(refused != 0);
    if (refused == 0) client_close(&a);
    CHECK(oc_netloop_refused_networks() == before + 1);
    static char resp[4096];
    CHECK(hport && plain_exchange(hport, "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n", resp, sizeof resp) > 0 &&
          strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0);
    allowed_loop_end(&arg2, th2, dbw2, port);

    /* Loopback inside the list: served as ever. */
    port = allowed_loop(&arg2, &th2, &srv2, &dbw2, "127.0.0.0/8,::1", NULL, 0);
    CHECK(port != 0);
    CHECK(client_open(&a, port, pin2) == 0 && do_handshake(&a) == 0);
    client_close(&a);
    allowed_loop_end(&arg2, th2, dbw2, port);

    /* Through a trusted forwarder the client its header names is judged, still
     * before TLS: 203.0.113.7 is in, 198.51.100.7 is out, and a LOCAL header
     * (the forwarder's own probe) is judged by the forwarder, here outside. */
    static const uint8_t SIG[12] = { 0x0D,0x0A,0x0D,0x0A,0x00,0x0D,0x0A,0x51,0x55,0x49,0x54,0x0A };
    uint8_t in[28], out[28], local[16];
    memcpy(in, SIG, 12); in[12] = 0x21; in[13] = 0x11; in[14] = 0; in[15] = 12;
    memset(in + 16, 0, 12);
    in[16] = 203; in[17] = 0; in[18] = 113; in[19] = 7;
    memcpy(out, in, sizeof out); out[16] = 198; out[17] = 51; out[18] = 100;
    memcpy(local, SIG, 12); local[12] = 0x20; local[13] = 0x00; local[14] = 0; local[15] = 0;
    before = oc_netloop_refused_networks();
    port = allowed_loop(&arg2, &th2, &srv2, &dbw2, "203.0.113.0/24", "127.0.0.0/8", 0);
    CHECK(port != 0);
    CHECK(client_open_with(&a, port, pin2, in, sizeof in) == 0 && do_handshake(&a) == 0);
    client_close(&a);
    refused = client_open_with(&a, port, pin2, out, sizeof out);
    CHECK(refused != 0);
    if (refused == 0) client_close(&a);
    refused = client_open_with(&a, port, pin2, local, sizeof local);
    CHECK(refused != 0);
    if (refused == 0) client_close(&a);
    CHECK(oc_netloop_refused_networks() == before + 2);
    allowed_loop_end(&arg2, th2, dbw2, port);

    /* Unset: everyone, as every other test here already shows; once more, so the
     * case is named. */
    port = allowed_loop(&arg2, &th2, &srv2, &dbw2, NULL, NULL, 0);
    CHECK(port != 0);
    CHECK(client_open(&a, port, pin2) == 0 && do_handshake(&a) == 0);
    client_close(&a);
    allowed_loop_end(&arg2, th2, dbw2, port);
    oc_tls_server_free(&srv2);
}

/* A stand-in for central's release notes: answers one request with a 200 and
 * `body`. */
typedef struct { int lfd; const char *body; } rn_central_arg;

static void *rn_central(void *arg) {
    const rn_central_arg *ca = arg;
    int c = accept(ca->lfd, NULL, NULL);
    if (c < 0) return NULL;
    char buf[2048] = "";
    (void)oc_test_read_request(c, buf, sizeof buf);
    char r[256];
    int n = snprintf(r, sizeof r, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     strlen(ca->body), ca->body);
    ssize_t wr = write(c, r, (size_t)n);
    (void)wr;
    close(c);
    return NULL;
}

/* A listening loopback socket for rn_central, and its URL. */
static int rn_listen(char *url, size_t cap) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t sl = sizeof sa;
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(lfd, 4) != 0 ||
        getsockname(lfd, (struct sockaddr *)&sa, &sl) != 0) {
        if (lfd >= 0) close(lfd);
        return -1;
    }
    snprintf(url, cap, "http://127.0.0.1:%d", ntohs(sa.sin_port));
    return lfd;
}

/* With no loop running, setting and taking away a release-notes worker
 * returns at once: there is no loop to wait for. */
static void test_release_notes_no_loop(void) {
    char pk[1024], aud[128];
    CHECK(oc_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    oc_release_notes_worker *rn = oc_release_notes_start("http://127.0.0.1:9", aud, pk, NULL, NULL);
    CHECK(rn != NULL);
    oc_netloop_set_release_notes(rn);
    CHECK(oc_netloop_release_notes_holders() == 0);
    oc_netloop_set_release_notes(NULL);
    CHECK(oc_netloop_release_notes_holders() == 0);
    oc_release_notes_stop(rn);
}

static int rn_get(client *c, const char *id) {
    uint8_t buf[128]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_release_notes_get g = { oc_slice_str(id) };
    if (oc_encode_release_notes_get(&w, OC_PROTOCOL_VERSION, &g) == OC_OK) return send_frame(c, buf, w.len);
    /* A malformed id: the frame written by hand, as a client that does not
     * check would -- length, version, type, then the string. */
    size_t n = strlen(id);
    uint32_t len = (uint32_t)(4 + 2 + n);
    uint8_t f[128] = { (uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len,
                       (uint8_t)(OC_PROTOCOL_VERSION >> 8), (uint8_t)OC_PROTOCOL_VERSION,
                       (uint8_t)(OC_MSG_RELEASE_NOTES_GET >> 8), (uint8_t)OC_MSG_RELEASE_NOTES_GET,
                       (uint8_t)(n >> 8), (uint8_t)n };
    if (n > sizeof f - 10) return -1;
    memcpy(f + 10, id, n);
    return send_frame(c, f, 10 + n);
}

/* Release notes over the wire (PROTOCOL.md §5.16r): refused before sign-in;
 * after it, RELEASE_NOTES_UNAVAILABLE on a box with no connection to central, a
 * malformed build id refused, and the notes central gives, through the worker. */
static void test_release_notes_wire(int port, const uint8_t *pin) {
    oc_header hdr; oc_rbuf p; oc_error e;
    {
        client a;
        CHECK(client_open(&a, port, pin) == 0 && do_handshake(&a) == 0);
        CHECK(rn_get(&a, "rel9") == 0);
        int rc = read_frame_raw(&a, &hdr, &p);
        CHECK(rc != 0 || hdr.msg_type != OC_MSG_RELEASE_NOTES);
        client_close(&a);
    }
    client a;
    CHECK(signed_in(&a, port, pin, "alice", "pw-alice") == 0);
    CHECK(rn_get(&a, "rel9") == 0 && read_type(&a, OC_MSG_ERROR, &hdr, &p) == 0 &&
          oc_decode_error(&p, &e) == OC_OK && e.code == OC_ERR_RELEASE_NOTES_UNAVAILABLE);
    CHECK(rn_get(&a, "../x") == 0 && read_type(&a, OC_MSG_ERROR, &hdr, &p) == 0 &&
          oc_decode_error(&p, &e) == OC_OK && e.code == OC_ERR_MALFORMED_FRAME);

    char url[64], pk[1024], aud[128];
    int lfd = rn_listen(url, sizeof url);
    CHECK(lfd >= 0);
    rn_central_arg ca = { lfd, "{\"release\":9}" };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, rn_central, &ca) == 0);
    CHECK(oc_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    oc_release_notes_worker *rn = oc_release_notes_start(url, aud, pk, NULL, NULL);
    CHECK(rn != NULL);
    oc_netloop_set_release_notes(rn);
    /* Asked once the worker is there: fetched from central and answered. */
    CHECK(rn_get(&a, "rel9") == 0);
    oc_release_notes m;
    CHECK(read_type(&a, OC_MSG_RELEASE_NOTES, &hdr, &p) == 0 && oc_decode_release_notes(&p, &m) == OC_OK &&
          m.status == 200 && m.body.len == 13 && !memcmp(m.body.ptr, "{\"release\":9}", 13));
    pthread_join(th, NULL);
    close(lfd);
    /* Handed over with the loop running: once the setter returns, no loop
     * holds the worker, so it is stopped at once; and the loop, still
     * serving, takes up the next one. */
    CHECK(oc_netloop_release_notes_holders() >= 1);
    oc_netloop_set_release_notes(NULL);
    CHECK(oc_netloop_release_notes_holders() == 0);   /* contract: none holds the worker it replaced */
    oc_release_notes_stop(rn);
    lfd = rn_listen(url, sizeof url);
    CHECK(lfd >= 0);
    rn_central_arg ca2 = { lfd, "{\"release\":10}" };
    CHECK(pthread_create(&th, NULL, rn_central, &ca2) == 0);
    oc_release_notes_worker *rn2 = oc_release_notes_start(url, aud, pk, NULL, NULL);
    CHECK(rn2 != NULL);
    oc_netloop_set_release_notes(rn2);
    CHECK(rn_get(&a, "rel10") == 0);
    CHECK(read_type(&a, OC_MSG_RELEASE_NOTES, &hdr, &p) == 0 && oc_decode_release_notes(&p, &m) == OC_OK &&
          m.status == 200 && m.body.len == 14 && !memcmp(m.body.ptr, "{\"release\":10}", 14));
    pthread_join(th, NULL);
    oc_netloop_set_release_notes(NULL);
    CHECK(oc_netloop_release_notes_holders() == 0);
    oc_release_notes_stop(rn2);
    close(lfd);
    client_close(&a);
}

int run_netloop_tests(void) {
    printf("itest_netloop: handshake, version REJECT, two-client AUTH+SEND+BROADCAST, backfill, edit/delete, channels, reactions, threads, search, dm, drafts across two devices, load, rate-limit, out-cap, throttle, admin, logout\n");

    /* Everything the suite writes -- its databases, its blobs -- goes in a
     * directory of its own, so nothing another suite, run or checkout does can
     * meet it. Attachment blobs (REQ-140): the daemon defaults to /data, which
     * isn't writable in the test sandbox. */
    if (oc_test_mkdtemp("netloop", g_dir, sizeof g_dir) != 0) {
        printf("  FAIL itest_netloop: no directory of its own under $TMPDIR\n");
        return 1;
    }
    char data_dir[600];
    snprintf(data_dir, sizeof data_dir, "%s", tpath("data"));
    mkdir(data_dir, 0700);
    const char *old_data = getenv("OPENCHIME_DATA_DIR");
    char saved_data[600] = "";
    int had_data = old_data != NULL;
    if (old_data) snprintf(saved_data, sizeof saved_data, "%s", old_data);
    setenv("OPENCHIME_DATA_DIR", data_dir, 1);
    /* A small call cap, so the call test can fill one (REQ-305): the shared
     * loop's only, put back as it was once that loop stops. */
    const char *old_cap = getenv("OPENCHIME_DEV_CALL_MAX");
    char saved_cap[32] = "";
    int had_cap = old_cap != NULL;
    if (old_cap) snprintf(saved_cap, sizeof saved_cap, "%s", old_cap);
    setenv("OPENCHIME_DEV_CALL_MAX", "3", 1);

    oc_tls_server srv;
    CHECK(oc_tls_server_init(&srv, NULL, NULL) == 0);
    uint8_t pin[OC_TLS_FINGERPRINT_LEN];
    CHECK(oc_tls_server_fingerprint(&srv, pin) == 0);

    /* A UDP socket for the loop's relay, so CALL_JOINED carries a real port and
     * token and the call tests can relay. */
    int audio_udp = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ua; memset(&ua, 0, sizeof ua);
    ua.sin_family = AF_INET; ua.sin_addr.s_addr = htonl(INADDR_LOOPBACK); ua.sin_port = 0;
    CHECK(bind(audio_udp, (struct sockaddr *)&ua, sizeof ua) == 0);
    socklen_t ual = sizeof ua; getsockname(audio_udp, (struct sockaddr *)&ua, &ual);
    uint16_t audio_port = ntohs(ua.sin_port);
    oc_netloop_set_audio(audio_udp, audio_port);   /* the loop's relay runs on it */
    /* Read-aloud with a stub engine (ARCH-111): the wire, the cache and the gate
     * are the daemon's, and no voice model is needed to prove them. */
    oc_netloop_set_tts(&STUB_TTS);
    oc_netloop_set_stt(&STUB_STT);

    db_unlink("itest_netloop.db");
    oc_dbwriter *dbw = oc_dbwriter_start(tpath("itest_netloop.db"));
    if (dbw) oc_dbwriter_set_pw_mem(dbw, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw != NULL);

    /* Provision the accounts the clients log in as, before the loop serves
     * traffic (register runs on the writer thread; no live consumer yet). */
    CHECK(oc_dbwriter_register_local(dbw, "alice",     "pw-alice", OC_ROLE_OWNER,  2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw, "bob",       "pw-bob",   OC_ROLE_MEMBER, 2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw, "bf-sender", "pw",       OC_ROLE_MEMBER, 2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw, "bf-reader", "pw",       OC_ROLE_MEMBER, 2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw, "carol",     "pw",       OC_ROLE_MEMBER, 2048) != 0);
    CHECK(oc_dbwriter_register_local(dbw, "roy",       "pw-roy",   OC_ROLE_MEMBER, 2048) != 0);
    g_ned = oc_dbwriter_register_local(dbw, "ned",     "pw-ned",   OC_ROLE_MEMBER, 2048);
    CHECK(oc_dbwriter_register_local(dbw, "sid",       "pw-sid",   OC_ROLE_MEMBER, 2048) != 0);
    /* In the workspace and out of every channel test_thread_meta_vertical makes. */
    CHECK(oc_dbwriter_register_local(dbw, "tm-outsider", "pw-tmo", OC_ROLE_MEMBER, 2048) != 0);
    CHECK(g_ned != 0);
    uint64_t flooder = oc_dbwriter_register_local(dbw, "flooder", "pw", OC_ROLE_MEMBER, 2048);
    for (int i = 0; i < 100; i++) {   /* a crowd, for test_login_bound and the groups tests */
        char un[16]; snprintf(un, sizeof un, "u%03d", i);
        g_crowd_ids[i] = oc_dbwriter_register_local(dbw, un, "pw", OC_ROLE_MEMBER, 2048);
        CHECK(g_crowd_ids[i] != 0);
    }
    CHECK(flooder != 0);

    test_release_notes_no_loop();   /* before any loop starts */
    /* The shared loop, on a port the kernel picks (start_loop): no range to
     * share with any other suite, or with another run. */
    static struct loop_arg arg;
    __atomic_store_n(&g_ready_calls, 0, __ATOMIC_RELEASE);   /* per run: OC_TEST_REPEAT runs this again */
    g_ready_connected = 0;
    oc_netloop_set_ready(on_ready, &arg);
    pthread_t th;
    int up = start_loop(&arg, &th, &srv, dbw, 0) != 0;
    CHECK(up);
    g_main = &arg;
    CHECK(WAIT_UNTIL(__atomic_load_n(&g_ready_calls, __ATOMIC_ACQUIRE)));
    CHECK(__atomic_load_n(&g_ready_calls, __ATOMIC_ACQUIRE) == 1 && g_ready_connected);

    /* Only setup gates what follows: a failure in one test is that test's,
     * and the next still runs and says what it finds. */
    int setup_ok = failures == 0 && up;
    if (!setup_ok) printf("  FAIL itest_netloop: the shared loop did not come up; its tests are not run\n");
    if (setup_ok) {
        test_version_reject(arg.port, pin);
        test_frame_version_mismatch(arg.port, pin);
        test_unexpected_msg_type(arg.port, pin);
        test_edit_delete_vertical(arg.port, pin);
        test_channels_vertical(arg.port, pin);
        test_channel_managers_vertical(arg.port, pin);
        test_threads_vertical(arg.port, pin);
        test_thread_meta_vertical(arg.port, pin);
        test_action_vertical(arg.port, pin);
        test_poll_vertical(arg.port, pin);
        test_todo_vertical(arg.port, pin);
        test_dm_vertical(arg.port, pin);
        test_block_vertical(arg.port, pin);
        test_drafts_vertical(arg.port, pin);
        test_presence_typing(arg.port, pin);
        test_fanout_limits(arg.port, pin);
        test_presence_dnd(arg.port, pin);
        test_read_receipts(arg.port, pin);
        test_adopted_address(arg.port, pin);
        test_read_aloud_vertical(arg.port, pin);
        test_read_aloud_store_window(arg.port, pin, dbw);
        test_voice_input_vertical(arg.port, pin);
        test_voice_input_rate(arg.port, pin);
        test_upload_abandoned(arg.port, pin);
        test_upload_restarted(arg.port, pin, dbw);
        test_snippet_upload_cap(arg.port, pin);
        test_webhook_vertical(arg.port, pin);
        test_agent_vertical(arg.port, pin);
        test_mcp_off(arg.port, pin);
        test_release_notes_wire(arg.port, pin);
        test_mcp_wire();
        test_oauth_wire();
        test_address_proof_route(arg.port, pin);
        test_notify_prefs_vertical(arg.port, pin);
        /* The call group: a held seat goes quickly for every one of them, and
         * the knob is put back after the group, whatever it found. */
        oc_netloop_set_call_grace_ms(300);
        test_call_vertical(arg.port, pin);
        test_call_message(arg.port, pin);
        test_call_chat(arg.port, pin);
        test_search_conversation_scope_vertical(arg.port, pin);
        test_sync_barrier(arg.port, pin, dbw);
        test_netloop_seam();
        test_call_history(arg.port, pin, dbw);
        test_call_recording(arg.port, pin);
        test_calls_closed_at_start();
        test_pdm_relay(arg.port, pin);
        test_call_start_overtaken(arg.port, pin, dbw);
        test_alerts_wire(arg.port, pin, dbw);
        test_restore_wire(arg.port, pin);
        test_display_name_limits(arg.port, pin);
        test_call_state_audience(arg.port, pin);
        test_call_share(arg.port, pin);
        test_call_camera(arg.port, pin, audio_port);
        test_call_udp_vertical(arg.port, pin, audio_port);
        test_call_rejoin_grace(arg.port, pin);
        oc_netloop_set_call_grace_ms(300);   /* rejoin_grace sets its own */
        test_call_transports(arg.port, pin, audio_port);
        test_call_routed();
        oc_netloop_set_call_grace_ms(0);
        test_concurrent_load(arg.port, pin);
        test_login_bound(arg.port, pin);
        test_send_rate_limit(arg.port, pin);
        test_send_body_limit(arg.port, pin);
        test_send_rate_unlimited();
        test_deactivate_self_wire();
        test_out_buffer_cap(arg.port, pin, dbw, flooder);
        test_admin_vertical(arg.port, pin);
        test_revoke_other_devices(arg.port, pin);
        test_device_token_wire(arg.port, pin);
        test_unauthed_closed(arg.port, pin);
        test_reset_frame(arg.port, pin);
        test_revoke_one_session(arg.port, pin);
        test_get_profile(arg.port, pin);
        test_collapsed_sync(arg.port, pin);
        test_move_message_live(arg.port, pin);
        test_groups_vertical(arg.port, pin);
        test_groups_unasked(arg.port, pin);
        test_http_stack();
        test_auth_begin();
        test_proxy_header();
        test_allowed_networks();
    }

    if (up) stop_loop(&arg, th);
    oc_netloop_advance_clock_ms(0);   /* the loop is stopped: its clock is put back */
    g_main = NULL;
    oc_netloop_set_ready(NULL, NULL);
    if (had_cap) setenv("OPENCHIME_DEV_CALL_MAX", saved_cap, 1); else unsetenv("OPENCHIME_DEV_CALL_MAX");

    /* Each of these makes its own daemon and database: none waits on the
     * shared loop's tests, passed or not. */
    test_voice_input_absent(1);
    test_voice_input_absent(0);
    test_read_aloud_absent();
    test_summaries();
    test_web_signin();
    test_demo_signup();
    test_call_recording_demo();   /* where the run's development-only settings are put back */
    test_device_signin();
    test_direct_signin();

    oc_netloop_set_audio(-1, 0);
    close(audio_udp);

    oc_dbwriter_stop(dbw);
    oc_tls_server_free(&srv);
    db_unlink("itest_netloop.db");
    if (had_data) setenv("OPENCHIME_DATA_DIR", saved_data, 1); else unsetenv("OPENCHIME_DATA_DIR");
    oc_test_rmtree(g_dir);
    g_dir[0] = '\0';

    return failures;
}

/* The export of a video message over the wire (ARCH-135), in `make test`:
 * three daemons of its own, in a directory of its own. */
int run_export_wire_tests(void) {
    printf("itest_export_wire: export off, on without codecs, and on -- capability, refusal by name, the copy streamed byte for byte, the cache\n");
    int before = failures;
    if (oc_test_mkdtemp("export-wire", g_dir, sizeof g_dir) != 0) {
        printf("  FAIL itest_export_wire: no directory of its own under $TMPDIR\n");
        return 1;
    }
    char data_dir[600];
    snprintf(data_dir, sizeof data_dir, "%s", tpath("data"));
    mkdir(data_dir, 0700);
    const char *old_data = getenv("OPENCHIME_DATA_DIR");
    char saved_data[600] = "";
    int had_data = old_data != NULL;
    if (old_data) snprintf(saved_data, sizeof saved_data, "%s", old_data);
    setenv("OPENCHIME_DATA_DIR", data_dir, 1);
    test_export_wire(0);
    test_export_wire(1);
    test_export_wire(2);
    if (had_data) setenv("OPENCHIME_DATA_DIR", saved_data, 1); else unsetenv("OPENCHIME_DATA_DIR");
    oc_test_rmtree(g_dir);
    g_dir[0] = '\0';
    return failures - before;
}
