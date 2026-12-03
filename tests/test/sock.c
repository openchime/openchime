/* The bounded connect (libs/ocnet/src/ocn/sock.h, ocn_connect_any): every address a name has,
 * in the order the resolver gives them, each given at most its bound -- so a
 * route that goes nowhere costs that bound, not the kernel's minutes, before
 * the next address (the next family) is tried. Checked with the resolver and
 * the connect put in by the test (ocn_connect_any_ops): a name with addresses
 * of both families, only some of them reachable; one with none reachable; and
 * one that does not resolve. And, on loopback, a real connect: one that is
 * refused, and one that is taken with Nagle's algorithm off. */

#include "ocn/sock.h"
#include "check.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* A loopback listener on IPv4; its port in *port. */
static int loopback_listener(int *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    socklen_t al = sizeof a;
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, al) != 0 || listen(fd, 4) != 0 ||
        getsockname(fd, (struct sockaddr *)&a, &al) != 0) { close(fd); return -1; }
    *port = ntohs(a.sin_port);
    return fd;
}

/* --- a resolver and a connect of the test's own ------------------------------------ */

enum { MAX_ADDRS = 4 };

/* What the resolver answers -- addresses in this order, each reachable or not --
 * and what the connect was asked. */
typedef struct {
    int    fail;                      /* the name does not resolve */
    int    n;
    int    family[MAX_ADDRS];
    int    reachable[MAX_ADDRS];
    struct addrinfo ai[MAX_ADDRS];
    struct sockaddr_storage sa[MAX_ADDRS];
    char   host[64], port[8];         /* what was resolved */
    int    tried;                     /* connects asked for, in order */
    int    tried_family[MAX_ADDRS];
    int    tried_ms[MAX_ADDRS];
    int    released;
} script;

static int fake_resolve(void *ctx, const char *host, const char *port, const struct addrinfo *hints,
                        struct addrinfo **res) {
    script *s = ctx;
    snprintf(s->host, sizeof s->host, "%s", host);
    snprintf(s->port, sizeof s->port, "%s", port);
    if (s->fail || hints->ai_socktype != SOCK_STREAM) return EAI_NONAME;
    for (int i = 0; i < s->n; i++) {
        memset(&s->ai[i], 0, sizeof s->ai[i]);
        memset(&s->sa[i], 0, sizeof s->sa[i]);
        s->sa[i].ss_family = (sa_family_t)s->family[i];
        s->ai[i].ai_family = s->family[i];
        s->ai[i].ai_socktype = SOCK_STREAM;
        s->ai[i].ai_addr = (struct sockaddr *)&s->sa[i];
        s->ai[i].ai_addrlen = s->family[i] == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
        s->ai[i].ai_next = i + 1 < s->n ? &s->ai[i + 1] : NULL;
    }
    *res = s->n ? &s->ai[0] : NULL;
    return 0;
}

static void fake_release(void *ctx, struct addrinfo *res) {
    script *s = ctx;
    if (res == &s->ai[0]) s->released++;
}

/* A reachable address answers with a descriptor standing for its connection:
 * 100 plus its place in the list. */
static int fake_connect(void *ctx, const struct addrinfo *a, int ms) {
    script *s = ctx;
    int i = (int)(a - s->ai);
    if (s->tried < MAX_ADDRS) { s->tried_family[s->tried] = a->ai_family; s->tried_ms[s->tried] = ms; }
    s->tried++;
    return i >= 0 && i < s->n && s->reachable[i] ? 100 + i : -1;
}

static int connect_with(script *s, const char *host, int port, int ms) {
    ocn_connect_ops ops = { fake_resolve, fake_release, fake_connect, s };
    return ocn_connect_any_ops(host, port, ms, &ops);
}

/* A name with an IPv6 address that goes nowhere, then IPv4 addresses: the
 * first is given its bound and passed over, the next that connects is the
 * answer, and the one after it is never tried -- whichever family comes first. */
static void test_moves_on(void) {
    script s; memset(&s, 0, sizeof s);
    s.n = 3;
    s.family[0] = AF_INET6; s.reachable[0] = 0;
    s.family[1] = AF_INET;  s.reachable[1] = 1;
    s.family[2] = AF_INET;  s.reachable[2] = 1;
    CHECK(connect_with(&s, "dual.example", 4443, 1000) == 101);
    CHECK(!strcmp(s.host, "dual.example") && !strcmp(s.port, "4443"));
    CHECK(s.tried == 2);
    CHECK(s.tried_family[0] == AF_INET6 && s.tried_family[1] == AF_INET);
    CHECK(s.tried_ms[0] == 1000 && s.tried_ms[1] == 1000);        /* each address, its own bound */
    CHECK(s.released == 1);

    /* The other way round: IPv4 first and unreachable, IPv6 after it. */
    memset(&s, 0, sizeof s);
    s.n = 2;
    s.family[0] = AF_INET;  s.reachable[0] = 0;
    s.family[1] = AF_INET6; s.reachable[1] = 1;
    CHECK(connect_with(&s, "dual.example", 443, 250) == 101);
    CHECK(s.tried == 2 && s.tried_family[1] == AF_INET6 && s.tried_ms[1] == 250);

    /* Nothing reachable anywhere: every address tried once, then -1. */
    memset(&s, 0, sizeof s);
    s.n = 3;
    s.family[0] = AF_INET6; s.family[1] = AF_INET; s.family[2] = AF_INET;
    CHECK(connect_with(&s, "nowhere.example", 443, 1000) < 0);
    CHECK(s.tried == 3 && s.released == 1);

    /* A name that does not resolve: -1, and nothing is tried. */
    memset(&s, 0, sizeof s);
    s.fail = 1;
    CHECK(connect_with(&s, "unknown.example", 443, 1000) < 0);
    CHECK(s.tried == 0);
    /* No name at all: not even resolved. */
    memset(&s, 0, sizeof s);
    CHECK(connect_with(&s, NULL, 443, 1000) < 0);
    CHECK(s.host[0] == '\0' && s.tried == 0);
}

/* The real resolver and connect, on loopback. A port held by a socket that does
 * not listen is refused at once: -1 (held for the whole check, so nothing else
 * can take it meanwhile). A listener is reached, and the connection sends each
 * write at once -- Nagle's algorithm off, as on the daemon's side, so a
 * request in two writes does not wait out the peer's delayed ACK. */
static void test_nodelay(void) {
    int port = 0;
    int held = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    socklen_t al = sizeof a;
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(held >= 0 && bind(held, (struct sockaddr *)&a, al) == 0 &&
          getsockname(held, (struct sockaddr *)&a, &al) == 0);
    if (held >= 0) {
        CHECK(ocn_connect_any("127.0.0.1", ntohs(a.sin_port), 1000) < 0);   /* bound, not listening */
        close(held);
    }
    int lfd = loopback_listener(&port);
    CHECK(lfd >= 0);
    if (lfd < 0) return;
    int fd = ocn_connect_any("127.0.0.1", port, 1000);
    CHECK(fd >= 0);
    if (fd >= 0) {
        int on = 0;
        socklen_t len = sizeof on;
        CHECK(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, &len) == 0 && on != 0);
        close(fd);
    }
    close(lfd);
}

int run_sock_tests(void) {
    printf("test_sock: a bounded connect per address, in order, moving on to the next; TCP_NODELAY on what it connects\n");
    test_moves_on();
    test_nodelay();
    return failures;
}
