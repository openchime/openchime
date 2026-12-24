/* What a test needs from its surroundings, so that it shares none of them
 * (docs/details/TESTING.md §2.3): a directory of its own, a port the kernel chose, and
 * the tree's files found from the test binary rather than the working
 * directory. Header-only; every function is static inline. */
#ifndef OC_TEST_ENV_H
#define OC_TEST_ENV_H

#include <arpa/inet.h>
#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* A fresh directory under $TMPDIR -- else /dev/shm, memory, where there is one
 * to write to, so a suite's databases are not synced to a disk for nothing;
 * else /tmp -- named for `who`, into `out`: nothing another suite, another
 * run or another checkout can collide with. 0, or -1. */
static inline int oc_test_mkdtemp(const char *who, char *out, size_t cap) {
    const char *base = getenv("TMPDIR");
    if (!base || !base[0]) base = access("/dev/shm", W_OK) == 0 ? "/dev/shm" : P_tmpdir;
    int n = snprintf(out, cap, "%s/oc-%s-XXXXXX", base, who);
    if (n < 0 || (size_t)n >= cap) return -1;
    return mkdtemp(out) ? 0 : -1;
}

static inline int oc_test_rm_one_(const char *p, const struct stat *st, int flag, struct FTW *f) {
    (void)st; (void)flag; (void)f;
    return remove(p);
}

/* `dir` and everything under it, gone. Quiet about what is already gone. */
static inline void oc_test_rmtree(const char *dir) {
    if (dir && dir[0]) nftw(dir, oc_test_rm_one_, 16, FTW_DEPTH | FTW_PHYS);
}

/* `dir`/`name` into `out`; `out`, or "" if it does not fit. */
static inline const char *oc_test_path(char *out, size_t cap, const char *dir, const char *name) {
    int n = snprintf(out, cap, "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= cap) out[0] = '\0';
    return out;
}

/* The ports a flow uses, the same on every run, since they are shown on screen:
 * given out in order from OC_TEST_PORT_FIRST, below those the system hands out
 * itself, and from the first again at each flow (check.h FLOW). */
enum { OC_TEST_PORT_FIRST = 21000 };
extern int oc_test_ports, oc_test_starts;   /* tests/nightly/main.c: given out, and programs started */

/* The next port. -1, saying so, when something else on this machine listens on
 * it: another would only show a different number. */
static inline int oc_test_free_port(void) {
    int port = OC_TEST_PORT_FIRST + oc_test_ports++, one = 1;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    int ok = bind(fd, (struct sockaddr *)&a, sizeof a) == 0;
    close(fd);
    if (!ok) fprintf(stderr, "port %d, this flow's, is taken: stop what listens on it\n", port);
    return ok ? port : -1;
}

/* The next port, for `fd` to be bound to: as an address holds it. */
static inline in_port_t oc_test_port_for(int fd) {
    int one = 1, port = oc_test_free_port();
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    return htons((uint16_t)(port > 0 ? port : 1));   /* 1: refused, never one the system picks */
}

/* The tree's `rel` (e.g. "tests/test/data/voice/manifest"), found from the test binary --
 * build/tests sits one directory below the tree's root -- so the test runs
 * from any working directory. Falls back to `rel` itself, relative to the
 * working directory, where /proc/self/exe cannot be read. */
static inline const char *oc_test_tree_path(const char *rel, char *out, size_t cap) {
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');                  /* .../build/tests -> .../build */
        if (slash) *slash = '\0';
        slash = strrchr(exe, '/');                        /* .../build -> ... */
        if (slash) *slash = '\0';
        int k = snprintf(out, cap, "%s/%s", exe, rel);
        if (k > 0 && (size_t)k < cap && access(out, F_OK) == 0) return out;
    }
    snprintf(out, cap, "%s", rel);
    return out;
}

/* A fake server's read of one HTTP request: until the blank line after the
 * headers, then as many body bytes as Content-Length says. A client writes a
 * request in as many pieces as it likes, so one read() may hold only the
 * first; a server that answered and closed then would leave the rest unread,
 * and the kernel resets the connection, the answer with it. The request, NUL
 * terminated, in buf; its length, or -1 if the peer closed first. */
static inline ssize_t oc_test_read_request(int fd, char *buf, size_t cap) {
    size_t got = 0;
    char *end = NULL;
    while (got + 1 < cap && !(end = strstr(buf, "\r\n\r\n"))) {
        ssize_t n = read(fd, buf + got, cap - 1 - got);
        if (n <= 0) return -1;
        got += (size_t)n;
        buf[got] = '\0';
    }
    if (!end) return (ssize_t)got;
    const char *cl = strstr(buf, "Content-Length:");
    size_t want = (size_t)(end + 4 - buf) + (cl && cl < end ? strtoul(cl + 15, NULL, 10) : 0);
    while (got < want && got + 1 < cap) {
        ssize_t n = read(fd, buf + got, cap - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
        buf[got] = '\0';
    }
    return (ssize_t)got;
}

#endif /* OC_TEST_ENV_H */
