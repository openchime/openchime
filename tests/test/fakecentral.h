/* A stand-in for central's end of webhook forwarding (hookfwd.h), over ws://
 * on loopback: it takes the daemon's WebSocket, and sends and reads the
 * contract's messages as central would. One connection at a time; blocking,
 * each wait bounded. */
#ifndef TEST_FAKECENTRAL_H
#define TEST_FAKECENTRAL_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>

typedef struct { int lfd, cfd, port; } fakecentral;

static inline int fc_listen(fakecentral *f) {
    memset(f, 0, sizeof *f);
    f->cfd = -1;
    f->lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (f->lfd < 0) return -1;
    int one = 1;
    setsockopt(f->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    socklen_t al = sizeof a;
    if (bind(f->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(f->lfd, 4) != 0 ||
        getsockname(f->lfd, (struct sockaddr *)&a, &al) != 0) { close(f->lfd); f->lfd = -1; return -1; }
    f->port = ntohs(a.sin_port);
    return 0;
}

static inline void fc_drop(fakecentral *f) {
    if (f->cfd >= 0) close(f->cfd);
    f->cfd = -1;
}

static inline void fc_close(fakecentral *f) {
    fc_drop(f);
    if (f->lfd >= 0) close(f->lfd);
    f->lfd = -1;
}

/* Take the daemon's next connection within `ms` and complete its upgrade; the
 * path it asked for in `path`. 0, or -1 when none came. */
static inline int fc_accept(fakecentral *f, int ms, char *path, size_t pcap) {
    struct pollfd pf = { f->lfd, POLLIN, 0 };
    if (poll(&pf, 1, ms) <= 0) return -1;
    fc_drop(f);
    f->cfd = accept(f->lfd, NULL, NULL);
    if (f->cfd < 0) return -1;
    struct timeval tv = { 5, 0 };
    setsockopt(f->cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char req[2048];
    size_t n = 0;
    while (n + 1 < sizeof req) {
        ssize_t r = recv(f->cfd, req + n, 1, 0);
        if (r <= 0) return -1;
        n++;
        if (n >= 4 && !memcmp(req + n - 4, "\r\n\r\n", 4)) break;
    }
    req[n] = 0;
    if (path) { size_t pl = strcspn(req + 4, " "); snprintf(path, pcap, "%.*s", (int)pl, req + 4); }
    char *k = strcasestr(req, "\r\nSec-WebSocket-Key:");
    if (!k) return -1;
    k += 20;
    while (*k == ' ') k++;
    char key[64], cat[128], acc[64];
    size_t kl = strcspn(k, "\r\n"), al = 0;
    snprintf(key, sizeof key, "%.*s", (int)kl, k);
    int cn = snprintf(cat, sizeof cat, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    unsigned char sha[20];
    mbedtls_sha1((const unsigned char *)cat, (size_t)cn, sha);
    mbedtls_base64_encode((unsigned char *)acc, sizeof acc, &al, sha, sizeof sha);
    acc[al] = 0;
    char resp[256];
    int rn = snprintf(resp, sizeof resp, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                                         "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", acc);
    return send(f->cfd, resp, (size_t)rn, 0) == rn ? 0 : -1;
}

/* One frame, unmasked, as a server sends. */
static inline int fc_send(fakecentral *f, int op, const void *data, size_t len) {
    uint8_t h[10];
    size_t hl = 0;
    h[hl++] = (uint8_t)(0x80 | op);
    if (len < 126) h[hl++] = (uint8_t)len;
    else if (len < 65536) { h[hl++] = 126; h[hl++] = (uint8_t)(len >> 8); h[hl++] = (uint8_t)len; }
    else { h[hl++] = 127; for (int i = 7; i >= 0; i--) h[hl++] = (uint8_t)((uint64_t)len >> (8 * i)); }
    if (send(f->cfd, h, hl, MSG_NOSIGNAL) != (ssize_t)hl) return -1;
    return len && send(f->cfd, data, len, MSG_NOSIGNAL) != (ssize_t)len ? -1 : 0;
}

static inline int fc_text(fakecentral *f, const char *s) { return fc_send(f, 0x1, s, strlen(s)); }

static inline int fc_close_code(fakecentral *f, int code) {
    uint8_t b[2] = { (uint8_t)(code >> 8), (uint8_t)code };
    return fc_send(f, 0x8, b, 2);
}

static inline int fc_read_n(fakecentral *f, void *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = recv(f->cfd, (char *)buf + got, n - got, 0);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

/* The daemon's next frame within `ms`: its opcode, the payload unmasked and
 * NUL-terminated in buf (cut to cap - 1); -1 when none came, or the daemon's
 * frame was not masked, as a client's must be. */
static inline int fc_recv(fakecentral *f, char *buf, size_t cap, int ms) {
    struct pollfd pf = { f->cfd, POLLIN, 0 };
    if (f->cfd < 0 || poll(&pf, 1, ms) <= 0) return -1;
    uint8_t h[2];
    if (fc_read_n(f, h, 2) != 0) return -1;
    uint64_t len = h[1] & 0x7F;
    if (len == 126) { uint8_t e[2]; if (fc_read_n(f, e, 2)) return -1; len = ((uint64_t)e[0] << 8) | e[1]; }
    else if (len == 127) { uint8_t e[8]; if (fc_read_n(f, e, 8)) return -1; len = 0; for (int i = 0; i < 8; i++) len = (len << 8) | e[i]; }
    if (!(h[1] & 0x80)) return -1;
    uint8_t mask[4];
    if (fc_read_n(f, mask, 4) != 0) return -1;
    uint8_t *p = malloc(len + 1);
    if (!p || fc_read_n(f, p, (size_t)len) != 0) { free(p); return -1; }
    for (uint64_t i = 0; i < len; i++) p[i] ^= mask[i & 3];
    size_t take = len < cap - 1 ? (size_t)len : cap - 1;
    memcpy(buf, p, take);
    buf[take] = 0;
    free(p);
    return h[0] & 0x0F;
}

/* The next text message within `ms`, past any pong: 0, or -1. */
static inline int fc_recv_text(fakecentral *f, char *buf, size_t cap, int ms) {
    for (int i = 0; i < 8; i++) {
        int op = fc_recv(f, buf, cap, ms);
        if (op == 0x1) return 0;
        if (op != 0xA) return -1;
    }
    return -1;
}

/* A request as central hands one down: base64 of `body`, headers as pairs. */
static inline int fc_request(fakecentral *f, const char *id, const char *method, const char *path,
                             const char *ctype, const char *body) {
    char b64[4096], msg[8192];
    size_t bl = 0;
    mbedtls_base64_encode((unsigned char *)b64, sizeof b64, &bl, (const unsigned char *)body, strlen(body));
    b64[bl] = 0;
    snprintf(msg, sizeof msg, "{\"type\":\"request\",\"id\":\"%s\",\"method\":\"%s\",\"path\":\"%s\","
                              "\"headers\":[[\"Content-Type\",\"%s\"],[\"X-Signature\",\"a\"],[\"X-Signature\",\"b\"]],"
                              "\"body\":\"%s\"}", id, method, path, ctype, b64);
    return fc_text(f, msg);
}

/* The body of an answer, base64-decoded, into out: 0, or -1. */
static inline int fc_answer_body(const char *resp, char *out, size_t cap) {
    const char *b = strstr(resp, "\"body\":\"");
    if (!b) return -1;
    b += 8;
    size_t n = strcspn(b, "\""), ol = 0;
    if (mbedtls_base64_decode((unsigned char *)out, cap - 1, &ol, (const unsigned char *)b, n) != 0) return -1;
    out[ol] = 0;
    return 0;
}

#endif
