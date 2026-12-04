/* The end-to-end suite: the built daemon, started as a deployment starts it
 * -- from its environment, its own process, its own data directory -- which
 * the in-process suites cannot show, since they link the daemon's code
 * without its main(). Then /healthz on its health port; two clients over TLS
 * that sign in on the daemon's page (testsignin.h) and present the token on
 * AUTH, one SENDs and both receive the BROADCAST; a push token registered after
 * sign-in; and a reply in a thread acknowledged as a send is. The suite waits
 * for the daemon's own word that it is serving (READY=1 on NOTIFY_SOCKET),
 * never trying to connect until something answers. Development mode,
 * because the suite makes its users, which only that mode reads (CONFIG.md
 * "Mode"). */

#include "ocw/protocol.h"
#include "ocw/framebuf.h"
#include "ocn/tls.h"
#include "check.h"
#include "testenv.h"
#include "testsignin.h"   /* the sign-in page: how a person, and so this client, signs in */

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <errno.h>
#include <poll.h>

#define FAIL(msg) do { printf("  FAIL e2e: %s\n", (msg)); return -1; } while (0)

typedef struct { int fd; ocn_tls_client cli; ocn_tls_conn conn; ocw_framebuf fb; } client;

static ocn_tls_status handshake_blocking(ocn_tls_conn *c) {
    for (;;) {
        ocn_tls_status st = ocn_tls_handshake(c);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        return st;
    }
}

/* Connect + TLS handshake, trusting any cert (certificate trust is verified in unit
 * tests; here we exercise the deployed stack). */
static const char *g_host = "127.0.0.1";
static int         g_port;

static int client_open(client *c, const char *host, int port) {
    g_host = host; g_port = port;
    c->fd = dial(host, port);
    if (c->fd < 0) return -1;
    if (ocn_tls_client_init(&c->cli, NULL) != 0) return -1;
    if (ocn_tls_conn_init(&c->conn, &c->cli.conf, c->fd) != 0) return -1;
    if (handshake_blocking(&c->conn) != OCN_TLS_OK) return -1;
    ocw_framebuf_init(&c->fb);
    return 0;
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
            /* Presence/typing are tenant-wide async notifications the server may
             * inject into any connection (a peer coming online, a member typing);
             * this black-box test doesn't exercise them, so skip them rather than
             * let a broadcast desync the expected stream. */
            if (hdr->msg_type == OCW_MSG_PRESENCE_UPDATE || hdr->msg_type == OCW_MSG_TYPING_UPDATE ||
                hdr->msg_type == OCW_MSG_WORKSPACE_INFO ||  /* post-AUTH_OK push; not exercised here */
                hdr->msg_type == OCW_MSG_WORKSPACE_SETTINGS ||  /* the same, right after it */
                hdr->msg_type == OCW_MSG_SERVER_BUILD ||    /* the same */
                /* Notification state also arrives unbidden after AUTH_OK (the
                 * pause, REQ-278) — same category as the two above: a push this
                 * black-box test does not exercise, and letting it through would
                 * desync every expectation after the login. */
                hdr->msg_type == OCW_MSG_SNOOZE || hdr->msg_type == OCW_MSG_SCHEDULE ||
                hdr->msg_type == OCW_MSG_ALERT_PREFS ||
                hdr->msg_type == OCW_MSG_PROFILE_FIELDS)   /* the workspace's own, at sign-in */
                continue;
            return 0;
        }
        if (r < 0) return -1;
        uint8_t buf[4096]; size_t n = 0;
        if (ocn_tls_read(&c->conn, buf, sizeof buf, &n) != OCN_TLS_OK) return -1;
        if (ocw_framebuf_push(&c->fb, buf, n) != 0) return -1;
    }
}

/* Read until `want` arrives, ignoring anything the daemon pushes of its own
 * accord along the way. A server may send an unsolicited frame at any moment --
 * read-aloud announces its voices with TTS_INFO the moment a session opens
 * (ARCH-111) -- and a client that treats "not the frame I asked for" as a
 * protocol error is not a client worth modelling here. Bounded, so a daemon
 * that never sends `want` still fails rather than reading for ever. */
static int read_until(client *c, uint16_t want, ocw_header *hdr, ocw_rbuf *p) {
    for (int i = 0; i < 16; i++) {
        if (read_frame(c, hdr, p) != 0) return -1;
        if (hdr->msg_type == want) return 0;
    }
    return -1;
}

static int do_handshake(client *c) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    /* min = max = OCW_PROTOCOL_VERSION, the same rule both real peers follow
     * (libs/ocwire/src/ocw/protocol.h). This was a literal `1, 1` and duly broke the moment
     * the version was bumped — a hard-coded version number in the one test that
     * proves the wire works is the exact drift the invariant exists to prevent,
     * and it is why CI went red for eleven pushes without anyone noticing. */
    ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("e2e") };
    if (ocw_encode_hello(&w, &h) != OCW_OK || write_all(&c->conn, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_until(c, OCW_MSG_WELCOME, &hdr, &p) != 0) return -1;
    ocw_welcome wel;
    if (ocw_decode_welcome(&p, &wel) != OCW_OK) return -1;
    /* The daemon follows WELCOME with AUTH_CHALLENGE (PROTOCOL.md §4.1). */
    if (read_until(c, OCW_MSG_AUTH_CHALLENGE, &hdr, &p) != 0) return -1;
    ocw_auth_challenge ch;
    return ocw_decode_auth_challenge(&p, &ch) == OCW_OK ? 0 : -1;
}

static int do_auth(client *c, const char *user, const char *pass, uint64_t *uid) {
    /* As a person signs in (AUTH.md §8.10): the daemon's page, then its token. */
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP], why[256];
    if (oc_test_signin(g_host, g_port, NULL, user, pass, tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) {
        fprintf(stderr, "sign-in page: %s\n", why);
        return -1;
    }
    uint8_t buf[8192]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth a = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str(tok), ocw_slice_str(ver), { NULL, 0 } };
    if (ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &a) != 0 || write_all(&c->conn, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_until(c, OCW_MSG_AUTH_OK, &hdr, &p) != 0) return -1;
    ocw_auth_ok ok;
    if (ocw_decode_auth_ok(&p, &ok) != OCW_OK) return -1;
    *uid = ok.user_id;
    return 0;
}

static int run(const char *host, int port) {
    client a, b;
    if (client_open(&a, host, port) != 0) FAIL("connect A");
    if (client_open(&b, host, port) != 0) FAIL("connect B");
    if (do_handshake(&a) != 0 || do_handshake(&b) != 0) FAIL("handshake");

    uint64_t ua = 0, ub = 0;
    if (do_auth(&a, "e2e-alice", "e2e-pw", &ua) != 0 ||
        do_auth(&b, "e2e-bob",   "e2e-pw", &ub) != 0) FAIL("auth");
    if (ua == 0 || ub == 0) FAIL("user ids");

    uint8_t idem[OCW_IDEM_SIZE];
    memset(idem, 0x42, sizeof idem);
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0};
    s.channel_id = 1;
    memcpy(s.idem, idem, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("end to end");
    if (ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) != OCW_OK || write_all(&a.conn, buf, w.len) != 0)
        FAIL("send");

    /* A gets SEND_ACK + BROADCAST (either order), with anything the daemon sends
     * of its own accord allowed in between -- see read_until. */
    uint64_t acked = 0, bcast_a = 0;
    for (int i = 0; i < 16 && !(acked && bcast_a); i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame(&a, &hdr, &p) != 0) FAIL("read A");
        if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            ocw_send_ack ack;
            if (ocw_decode_send_ack(&p, &ack) != OCW_OK) FAIL("decode ack");
            acked = ack.message_id;
        } else if (hdr.msg_type == OCW_MSG_BROADCAST) {
            ocw_broadcast bc;
            if (ocw_decode_broadcast(&p, &bc) != OCW_OK) FAIL("decode bcast A");
            bcast_a = bc.message_id;
        }
    }
    if (!acked || !bcast_a) FAIL("no ack/broadcast to A");
    if (acked == 0 || acked != bcast_a) FAIL("ack/broadcast mismatch");

    /* B gets the same BROADCAST. */
    ocw_header hdr; ocw_rbuf p;
    if (read_until(&b, OCW_MSG_BROADCAST, &hdr, &p) != 0) FAIL("read B broadcast");
    ocw_broadcast bcb;
    if (ocw_decode_broadcast(&p, &bcb) != OCW_OK) FAIL("decode bcast B");
    if (bcb.message_id != acked || bcb.author_id != ua) FAIL("B broadcast content");
    if (bcb.body.len != 10 || memcmp(bcb.body.ptr, "end to end", 10) != 0) FAIL("B broadcast body");

    return 0;
}

/* A push token registered after sign-in is acknowledged. */
static int push_token(client *c) {
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_register_device_token rd = { OCW_PUSH_FCM, ocw_slice_str("e2e-device-token") };
    if (ocw_encode_register_device_token(&w, OCW_PROTOCOL_VERSION, &rd) != OCW_OK ||
        write_all(&c->conn, buf, w.len) != 0) FAIL("send register token");
    ocw_header hdr; ocw_rbuf p;
    int seen = 0;
    do {
        if (read_frame(c, &hdr, &p) != 0) FAIL("no token ack");
    } while (hdr.msg_type != OCW_MSG_DEVICE_TOKEN_ACK && ++seen < 64);
    if (hdr.msg_type != OCW_MSG_DEVICE_TOKEN_ACK) FAIL("no token ack");
    ocw_device_token_ack ack;
    if (ocw_decode_device_token_ack(&p, &ack) != OCW_OK || !ack.ok) FAIL("token refused");
    return 0;
}

/* One message, then a reply to it in its thread: each acknowledged by a
 * SEND_ACK carrying its own token. */
static int send_and_reply(client *c) {
    uint8_t idem[OCW_IDEM_SIZE], buf[4096];
    ocw_wbuf w;
    memset(idem, 0x51, sizeof idem);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0};
    s.channel_id = 1;
    memcpy(s.idem, idem, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("a message to reply to");
    if (ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) != OCW_OK || write_all(&c->conn, buf, w.len) != 0) FAIL("send");
    uint64_t parent = 0;
    for (int i = 0; i < 64 && !parent; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) FAIL("read after send");
        if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            ocw_send_ack ack;
            if (ocw_decode_send_ack(&p, &ack) == OCW_OK && !memcmp(ack.idem, idem, OCW_IDEM_SIZE)) parent = ack.message_id;
        }
    }
    if (!parent) FAIL("no send ack");
    memset(idem, 0x52, sizeof idem);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send_reply r = {0};
    r.channel_id = 1;
    r.parent_id = parent;
    memcpy(r.idem, idem, OCW_IDEM_SIZE);
    r.body = ocw_slice_str("a reply");
    if (ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &r) != OCW_OK || write_all(&c->conn, buf, w.len) != 0) FAIL("reply");
    for (int i = 0; i < 64; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) FAIL("read after reply");
        if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            ocw_send_ack ack;
            if (ocw_decode_send_ack(&p, &ack) == OCW_OK && !memcmp(ack.idem, idem, OCW_IDEM_SIZE)) return 0;
        }
        if (hdr.msg_type == OCW_MSG_ERROR) FAIL("reply refused");
    }
    FAIL("no reply ack");
}

/* GET /healthz on the health port: 1 when it answers 200. */
static int healthy(int port) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) { close(fd); return 0; }
    const char *req = "GET /healthz HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
    char resp[256] = "";
    int ok = write(fd, req, strlen(req)) == (ssize_t)strlen(req) && read(fd, resp, sizeof resp - 1) > 12 &&
             strstr(resp, " 200 ") != NULL;
    close(fd);
    return ok;
}

/* A datagram socket at `path` for the daemon's readiness word (NOTIFY_SOCKET):
 * its descriptor, or -1. */
static int notify_socket(const char *path) {
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a.sun_path) return -1;
    memcpy(a.sun_path, path, strlen(path));
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    return fd;
}

/* Until the daemon `pid` says it is serving ("READY=1" on `nfd`): 1; or until
 * it ends without saying so: 0. Blocked on both at once, for as long as it
 * takes, with no look on a timer. */
static int wait_ready(int nfd, pid_t pid) {
    int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
    int ready = 0;
    for (;;) {
        struct pollfd p[2] = { { nfd, POLLIN, 0 }, { pfd, POLLIN, 0 } };
        if (poll(p, pfd >= 0 ? 2 : 1, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (p[0].revents & POLLIN) {
            char msg[256];
            ssize_t n = recv(nfd, msg, sizeof msg - 1, 0);
            if (n > 0) {
                msg[n] = '\0';
                if (strstr(msg, "READY=1")) { ready = 1; break; }   /* contract: sd_notify's word */
            }
            continue;
        }
        if (pfd >= 0 && p[1].revents) break;                           /* it ended */
    }
    if (pfd >= 0) close(pfd);
    return ready;
}

static void test_e2e(void) {
    char bin[1024], dir[256], data[400], port_s[16], hport_s[16];
    if (!oc_test_tree_path("build/openchimed", bin, sizeof bin) || access(bin, X_OK) != 0) {
        printf("  FAIL e2e: no build/openchimed (make build builds it)\n");
        { failures++; return; }
    }
    CHECK(oc_test_mkdtemp("e2e", dir, sizeof dir) == 0);
    snprintf(data, sizeof data, "%s/data", dir);
    mkdir(data, 0700);
    int port = oc_test_free_port(), hport = oc_test_free_port();
    snprintf(port_s, sizeof port_s, "%d", port);
    snprintf(hport_s, sizeof hport_s, "%d", hport);
    /* Where the daemon says it is serving (notify_ready in its main.c). */
    char notify[400];
    snprintf(notify, sizeof notify, "%s/notify", dir);
    int nfd = notify_socket(notify);
    CHECK(nfd >= 0);
    pid_t pid = fork();
    if (pid == 0) {
        setenv("NOTIFY_SOCKET", notify, 1);
        setenv("OPENCHIME_DATA_DIR", data, 1);
        setenv("OPENCHIME_PORT", port_s, 1);
        setenv("OPENCHIME_HEALTH_PORT", hport_s, 1);
        setenv("OPENCHIME_MODE", "development", 1);
        setenv("OPENCHIME_DEV_USERS", "e2e-alice:e2e-pw:owner,e2e-bob:e2e-pw:member", 1);
        char log[400];
        snprintf(log, sizeof log, "%s/daemon.log", dir);
        if (!freopen(log, "w", stdout) || !freopen(log, "a", stderr)) _exit(126);
        execl(bin, bin, (char *)NULL);
        _exit(127);
    }
    CHECK(pid > 0);
    int ready = pid > 0 && nfd >= 0 && wait_ready(nfd, pid);
    CHECK(ready);
    if (!ready && pid > 0 && waitpid(pid, NULL, WNOHANG) == pid) pid = -1;   /* it ended */
    if (nfd >= 0) close(nfd);
    /* Serving: the health port answers now, first time. */
    int up = ready && healthy(hport);
    CHECK(up);
    if (up) {
        g_port = port;
        CHECK(run("127.0.0.1", port) == 0);
        client c;
        uint64_t uid = 0;
        int ok = client_open(&c, "127.0.0.1", port) == 0 && do_handshake(&c) == 0 &&
                 do_auth(&c, "e2e-bob", "e2e-pw", &uid) == 0;
        CHECK(ok);
        if (ok) {
            CHECK(push_token(&c) == 0);
            CHECK(send_and_reply(&c) == 0);
        }
    }
    if (pid > 0) {
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
    }
    oc_test_rmtree(dir);
}

int run_e2e_tests(void) {
    printf("e2e: the built daemon from its environment: /healthz, AUTH + SEND + BROADCAST over TLS, a push token, a reply\n");
    test_e2e();
    return failures;
}
