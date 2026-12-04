/* The test harness's line to its driver where there is a socket to dial
 * (harness.h): TCP to the driver, on this machine unless told otherwise. */
#ifdef OC_HARNESS   /* the harness build only (harness.h) */
#include "ocn/sock.h"       /* first: winsock2 before windows.h */
#include "ocg/harness.h"

#include <stdio.h>
#include <string.h>

static int    g_hs = -1;
static char   g_rbuf[65536];
static size_t g_rlen;

static int hs_send_all(const void *p, size_t n) {
    const char *b = p;
    while (n) {
        int w = (int)send(g_hs, b, (int)(n > 1u << 20 ? 1u << 20 : n), 0);
        if (w <= 0) return -1;
        b += w; n -= (size_t)w;
    }
    return 0;
}

int ocg_harness_dial(const char *host, int port, const char *token) {
    ocn_sock_startup();
    if (port <= 0 || port > 65535 || !token) return -1;
    g_hs = (int)socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_hs < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (host && host[0] && inet_pton(AF_INET, host, &a.sin_addr) != 1) { ocg_harness_close(); return -1; }
    if (connect(g_hs, (struct sockaddr *)&a, sizeof a) != 0) { ocg_harness_close(); return -1; }
    int one = 1;
    setsockopt(g_hs, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    char hello[320];
    snprintf(hello, sizeof hello, "hello %s\n", token);
    return hs_send_all(hello, strlen(hello));
}

int ocg_harness_read_line(char *buf, size_t cap) {
    for (;;) {
        char *nl = memchr(g_rbuf, '\n', g_rlen);
        if (nl) {
            size_t n = (size_t)(nl - g_rbuf);
            size_t k = n < cap - 1 ? n : cap - 1;
            memcpy(buf, g_rbuf, k);
            buf[k] = '\0';
            memmove(g_rbuf, nl + 1, g_rlen - n - 1);
            g_rlen -= n + 1;
            return (int)k;
        }
        if (g_rlen == sizeof g_rbuf) return -1;          /* a line too long to be a command */
        int r = (int)recv(g_hs, g_rbuf + g_rlen, (int)(sizeof g_rbuf - g_rlen), 0);
        if (r <= 0) return -1;
        g_rlen += (size_t)r;
    }
}

int ocg_harness_reply(const char *line, const void *bin, size_t bin_len) {
    if (g_hs < 0) return -1;
    if (hs_send_all(line, strlen(line)) != 0 || hs_send_all("\n", 1) != 0) return -1;
    return bin_len ? hs_send_all(bin, bin_len) : 0;
}

void ocg_harness_close(void) {
    if (g_hs >= 0) ocn_closesock(g_hs);
    g_hs = -1;
}
#endif /* OC_HARNESS */
