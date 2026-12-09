/*
 * OpenChime client -- the harness's map of names to this machine's
 * addresses (TESTING.md §2.2c). See dialmap.h.
 */

#include "oca/dialmap.h"

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char g_harness_map[2048];

void oca_dialmap_set_harness(const char *map) { snprintf(g_harness_map, sizeof g_harness_map, "%s", map ? map : ""); }

/* `domain`'s entry in the map: its host and port; 1 when there is one. */
int oca_dialmap_find_harness(const char *domain, char *host, size_t hostcap, int *port) {
    size_t dl = strlen(domain);
    for (const char *p = g_harness_map; *p; ) {
        size_t n = strcspn(p, ",");
        const char *eq = memchr(p, '=', n);
        if (eq && (size_t)(eq - p) == dl && !strncasecmp(p, domain, dl)) {
            const char *v = eq + 1, *end = p + n;
            /* `driver:IP:port`: the name stays the host -- its certificate is
             * judged as a server's out there is -- and is dialled at IP. */
            if ((size_t)(end - v) > 7 && !strncmp(v, "driver:", 7)) {
                const char *colon = NULL;
                for (const char *q = v + 7; q < end; q++) if (*q == ':') colon = q;
                if (!colon) return 0;
                snprintf(host, hostcap, "%s", domain);
                *port = atoi(colon + 1);
                return 1;
            }
            if ((size_t)(end - v) > 5 && !strncmp(v, "host:", 5)) return 0;   /* harness_host_entry's */
            /* `addrs:IP:port+IP:port`: the name is the host, its first port the SRV answer's. */
            if ((size_t)(end - v) > 6 && !strncmp(v, "addrs:", 6)) {
                const char *a = v + 6, *ae = memchr(a, '+', (size_t)(end - a));
                if (!ae) ae = end;
                const char *colon = NULL;
                for (const char *q = a; q < ae; q++) if (*q == ':') colon = q;
                if (!colon) return 0;
                snprintf(host, hostcap, "%s", domain);
                *port = atoi(colon + 1);
                return 1;
            }
            const char *colon = memchr(v, ':', (size_t)(end - v));
            if (!colon) return 0;
            snprintf(host, hostcap, "%.*s", (int)(colon - v), v);
            *port = atoi(colon + 1);
            return 1;
        }
        p += n + (p[n] == ',');
    }
    return 0;
}
/* `domain`'s `name=host:IP:port` entry: a name with an address and no SRV
 * record, its port 443 reached at IP:port. 1 when there is one. */
int oca_dialmap_host_harness(const char *domain, char *ip, size_t cap, int *port) {
    size_t dl = strlen(domain);
    for (const char *p = g_harness_map; *p; ) {
        size_t n = strcspn(p, ",");
        const char *eq = memchr(p, '=', n);
        if (eq && (size_t)(eq - p) == dl && !strncasecmp(p, domain, dl) && (size_t)(p + n - eq - 1) > 5 &&
            !strncmp(eq + 1, "host:", 5)) {
            const char *v = eq + 6, *end = p + n, *colon = NULL;
            for (const char *q = v; q < end; q++) if (*q == ':') colon = q;
            if (!colon) return 0;
            if (ip) snprintf(ip, cap, "%.*s", (int)(colon - v), v);
            if (port) *port = atoi(colon + 1);
            return 1;
        }
        p += n + (p[n] == ',');
    }
    return 0;
}
int oca_dialmap_dial_harness(const char *host, int *port, char *ip, size_t cap) {
    if (!host || !g_harness_map[0]) return 0;
    int at = 0;
    if (oca_dialmap_host_harness(host, ip, cap, &at)) {
        if (port && *port == 443) *port = at;
        return 1;
    }
    size_t dl = strlen(host);
    for (const char *p = g_harness_map; *p; ) {
        size_t n = strcspn(p, ",");
        const char *eq = memchr(p, '=', n);
        if (eq && (size_t)(eq - p) == dl && !strncasecmp(p, host, dl) && (size_t)(p + n - eq - 1) > 7 &&
            !strncmp(eq + 1, "driver:", 7)) {
            const char *v = eq + 8, *end = p + n, *colon = NULL;
            for (const char *q = v; q < end; q++) if (*q == ':') colon = q;
            if (!colon) return 0;
            snprintf(ip, cap, "%.*s", (int)(colon - v), v);
            return 1;
        }
        p += n + (p[n] == ',');
    }
    return 0;
}
/* `host`'s `addrs:` entry's text, IP:port+IP:port, into `out`; 1 when there is one. */
static int addrs_entry(const char *host, char *out, size_t cap) {
    size_t dl = strlen(host);
    for (const char *p = g_harness_map; *p; ) {
        size_t n = strcspn(p, ",");
        const char *eq = memchr(p, '=', n);
        if (eq && (size_t)(eq - p) == dl && !strncasecmp(p, host, dl) && (size_t)(p + n - eq - 1) > 6 &&
            !strncmp(eq + 1, "addrs:", 6)) {
            snprintf(out, cap, "%.*s", (int)(p + n - eq - 7), eq + 7);
            return 1;
        }
        p += n + (p[n] == ',');
    }
    return 0;
}
/* ocn_connect_ops.resolve: the entry's addresses, in its order, each with its own port. */
static int addrs_resolve(void *ctx, const char *host, const char *port, const struct addrinfo *hints,
                                 struct addrinfo **res) {
    (void)port; (void)hints;
    char list[512];
    if (!addrs_entry((const char *)ctx ? (const char *)ctx : host, list, sizeof list)) return -1;
    struct addrinfo *head = NULL, **tail = &head;
    for (char *save = NULL, *a = strtok_r(list, "+", &save); a; a = strtok_r(NULL, "+", &save)) {
        char *colon = strrchr(a, ':');
        if (!colon) continue;
        *colon = '\0';
        struct addrinfo h, *one = NULL;
        memset(&h, 0, sizeof h);
        h.ai_family = AF_UNSPEC; h.ai_socktype = SOCK_STREAM; h.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
        if (getaddrinfo(a, colon + 1, &h, &one) != 0 || !one) continue;
        *tail = one;
        while (*tail) tail = &(*tail)->ai_next;
    }
    *res = head;
    return head ? 0 : -1;
}
static void addrs_release(void *ctx, struct addrinfo *res) {
    (void)ctx;
    while (res) { struct addrinfo *nx = res->ai_next; res->ai_next = NULL; freeaddrinfo(res); res = nx; }
}
int oca_dialmap_addrs_harness(const char *host, ocn_connect_ops *ops) {
    static char hosts[8][256];
    static int at;
    char list[512];
    if (!host || !g_harness_map[0] || !addrs_entry(host, list, sizeof list)) return 0;
    char *h = hosts[at++ % 8];
    snprintf(h, 256, "%s", host);
    memset(ops, 0, sizeof *ops);
    ops->resolve = addrs_resolve;
    ops->release = addrs_release;
    ops->ctx = h;
    return 1;
}
#endif
