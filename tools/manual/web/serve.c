/*
 * tools/manual/web/serve.c -- serve the web client's build directory for
 * development (docs/details/WEB.md).
 *
 *     make build/manual/web/serve && build/manual/web/serve [dir] [port]
 *
 * A static server on 127.0.0.1 (build/web and port 8765 unless given) that
 * sends the two headers a page needs to run WebAssembly threads (cross-origin
 * isolation, for SharedArrayBuffer). Development only; a deployment serves the
 * files from the daemon's origin. The page is served in development mode, as a
 * development daemon serves it (libs/openchimed/src/ocd/webapp.c), so the
 * development inputs work.
 *
 * One request a connection, each in a process of its own.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static const char MODE_MARK[] = "/*OC_MODE*/'normal'";
static const char MODE_MARK_DEV[] = "/*OC_MODE*/'development'";

static const char *type_of(const char *path) {
    static const struct { const char *ext, *type; } TYPES[] = {
        { ".html", "text/html; charset=utf-8" }, { ".js", "text/javascript" }, { ".wasm", "application/wasm" },
        { ".css", "text/css" }, { ".json", "application/json" }, { ".svg", "image/svg+xml" },
        { ".png", "image/png" }, { ".ico", "image/x-icon" }, { ".txt", "text/plain; charset=utf-8" },
    };
    size_t n = strlen(path);
    for (size_t i = 0; i < sizeof TYPES / sizeof TYPES[0]; i++) {
        size_t e = strlen(TYPES[i].ext);
        if (n >= e && !strcmp(path + n - e, TYPES[i].ext)) return TYPES[i].type;
    }
    return "application/octet-stream";
}

static void send_all(int fd, const char *data, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, data, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        data += w;
        n -= (size_t)w;
    }
}

/* An answer: its status line, the headers every answer has, and its body
 * (none for HEAD). */
static void answer(int fd, const char *status, const char *type, const char *body, size_t len, int head) {
    char h[512];
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cross-Origin-Opener-Policy: same-origin\r\n"
                     "Cross-Origin-Embedder-Policy: require-corp\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     status, type, len);
    if (n < 0 || n >= (int)sizeof h) return;
    send_all(fd, h, (size_t)n);
    if (!head) send_all(fd, body, len);
}

static void refuse(int fd, const char *status, int head) {
    answer(fd, status, "text/plain; charset=utf-8", status, strlen(status), head);
}

static int hex(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* The request's target as a path under the directory: its query dropped, its
 * escapes resolved. 0 when it is not a path, or leads out of the directory. */
static int path_of(const char *target, char *out, size_t cap) {
    size_t n = 0;
    if (target[0] != '/') return 0;
    for (const char *p = target; *p && *p != '?' && *p != '#'; p++) {
        int c = (unsigned char)*p;
        if (c == '%') {
            int a = hex((unsigned char)p[1]), b = a < 0 ? -1 : hex((unsigned char)p[2]);
            if (b < 0) return 0;
            c = a * 16 + b;
            p += 2;
        }
        if (c == 0 || c == '\\' || n + 1 >= cap) return 0;
        out[n++] = (char)c;
    }
    out[n] = 0;
    for (const char *p = out; (p = strstr(p, "..")) != NULL; p += 2)
        if ((p == out || p[-1] == '/') && (p[2] == '/' || p[2] == 0)) return 0;
    return 1;
}

static void serve(int fd) {
    char req[8192];
    size_t got = 0;
    while (got + 1 < sizeof req) {
        ssize_t r = read(fd, req + got, sizeof req - 1 - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return;
        got += (size_t)r;
        req[got] = 0;
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n")) break;
    }
    req[got] = 0;

    char method[8], target[4096];
    if (sscanf(req, "%7s %4095s", method, target) != 2) { refuse(fd, "400 Bad Request", 0); return; }
    int head = !strcmp(method, "HEAD");
    if (!head && strcmp(method, "GET")) { refuse(fd, "501 Not Implemented", 0); return; }

    char path[4200] = ".";
    if (!path_of(target, path + 1, sizeof path - 16)) { refuse(fd, "404 Not Found", head); return; }
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) strcat(path, path[strlen(path) - 1] == '/' ? "index.html" : "/index.html");
    FILE *f = fopen(path, "rb");
    if (!f || stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (f) fclose(f);
        refuse(fd, "404 Not Found", head);
        return;
    }
    size_t len = (size_t)st.st_size;
    char *body = malloc(len + sizeof MODE_MARK_DEV);
    if (!body || fread(body, 1, len, f) != len) {
        fclose(f);
        free(body);
        refuse(fd, "500 Internal Server Error", head);
        return;
    }
    fclose(f);

    const char *type = type_of(path);
    if (!strncmp(type, "text/html", 9)) {
        /* The page in development mode: the first mark, as the daemon rewrites it. */
        size_t m = sizeof MODE_MARK - 1, d = sizeof MODE_MARK_DEV - 1;
        for (size_t i = 0; i + m <= len; i++) {
            if (memcmp(body + i, MODE_MARK, m)) continue;
            memmove(body + i + d, body + i + m, len - i - m);
            memcpy(body + i, MODE_MARK_DEV, d);
            len += d - m;
            break;
        }
    }
    answer(fd, "200 OK", type, body, len, head);
    free(body);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "build/web";
    int port = argc > 2 ? atoi(argv[2]) : 8765;
    if (port <= 0 || port > 65535) { fprintf(stderr, "serve: %s is not a port\n", argv[2]); return 2; }
    if (chdir(dir) != 0) { fprintf(stderr, "serve: cannot enter %s: %s\n", dir, strerror(errno)); return 1; }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);            /* a finished request is not waited for */

    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s < 0 || setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
        bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 64) != 0) {
        fprintf(stderr, "serve: cannot listen on 127.0.0.1:%d: %s\n", port, strerror(errno));
        return 1;
    }
    printf("serving %s at http://127.0.0.1:%d/\n", dir, port);
    fflush(stdout);
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        pid_t pid = fork();
        if (pid == 0) {
            close(s);
            serve(c);
            close(c);
            _exit(0);
        }
        close(c);
    }
}
