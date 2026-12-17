/*
 * OpenChime client — workspace resolution. See resolve.h.
 */

#include "oca/resolve.h"
#include "oca/resolve.priv.h"

#include "oca/wellknown.h"

#include <stdatomic.h>
#include <stdlib.h>   /* getenv */
#include "ocn/sock.h"      /* ocn_sock_startup: getaddrinfo needs WSAStartup on Windows */

#include <stdio.h>
#include "ocs/env.h"
#include <string.h>

const char *oca_default_suffix(void) {
    const char *env = ocs_env_dev("OPENCHIME_DEV_SUFFIX");
    return env ? env : OCA_SERVICE_SUFFIX;
}

/* Discovery attempts, for the tests' proof that a literal makes none (resolve.h). */
static atomic_uint g_srv_attempts, g_dns_attempts, g_wk_attempts;   /* several lookups at once */

/* The lookups a test answers itself (oca_resolve_set_resolver), or NULL. */
static const oca_resolver *g_resolver;
void oca_resolve_set_resolver(const oca_resolver *r) { g_resolver = r; }

void oca_resolve_counts(unsigned *srv, unsigned *dns, unsigned *wellknown) {
    if (srv) *srv = g_srv_attempts;
    if (dns) *dns = g_dns_attempts;
    if (wellknown) *wellknown = g_wk_attempts;
}

/* Split what was typed into its host and port, after a scheme and before a
 * path: `host`, `host:port`, `[v6]`, `[v6]:port`, or a bare IPv6 address (two or
 * more colons, which cannot carry a port). The host comes back without brackets.
 * `*port` is the port typed, 0 for none, or -1 for one that is not a port.
 * `*bracketed` says brackets were used, which only an IPv6 address may wear.
 * 0, or -1 when there is no host, a bracket is unclosed or followed by junk, or
 * the host does not fit. */
static int ws_split(const char *workspace, char *host, size_t hcap, long *port, int *bracketed) {
    *port = 0; *bracketed = 0;
    if (!workspace || hcap == 0) return -1;
    const char *s = workspace;
    while (*s == ' ') s++;
    const char *scheme = strstr(s, "://");
    if (scheme) s = scheme + 3;
    const char *end = s + strcspn(s, "/");
    while (end > s && end[-1] == ' ') end--;             /* trailing spaces, as leading ones */
    const char *h = s, *he = end, *pp = NULL;
    if (*s == '[') {
        const char *rb = memchr(s, ']', (size_t)(end - s));
        if (!rb) return -1;
        h = s + 1; he = rb;
        *bracketed = 1;
        if (rb + 1 < end) {
            if (rb[1] != ':') return -1;
            pp = rb + 2;
        }
    } else {
        const char *c = memchr(s, ':', (size_t)(end - s));
        if (c && !memchr(c + 1, ':', (size_t)(end - c - 1))) { he = c; pp = c + 1; }
        /* two or more colons: a bare IPv6 address, the whole of it the host */
    }
    size_t hn = (size_t)(he - h);
    if (hn == 0 || hn >= hcap) return -1;
    memcpy(host, h, hn); host[hn] = '\0';
    if (pp) {
        long v = 0; const char *q = pp;
        for (; q < end && *q >= '0' && *q <= '9' && v <= 65535; q++) v = v * 10 + (*q - '0');
        *port = (q == end && q > pp && v >= 1 && v <= 65535) ? v : -1;
    }
    return 0;
}

/* Is `host` an address literal? Its canonical text (inet_ntop, the zone kept
 * after `%`) in `canon`, and whether it is IPv6. An address is one spelling, so
 * one address is one key for its session and pin. */
static int literal_of(const char *host, char *canon, size_t cap, int *v6) {
    unsigned char b[16];
    char a[128];
    const char *zone = strchr(host, '%');
    size_t an = zone ? (size_t)(zone - host) : strlen(host);
    if (an == 0 || an >= sizeof a) return 0;
    memcpy(a, host, an); a[an] = '\0';
    char txt[64];
    if (!zone && inet_pton(AF_INET, a, b) == 1) {
        if (!inet_ntop(AF_INET, b, txt, sizeof txt)) return 0;
        *v6 = 0;
    } else if (inet_pton(AF_INET6, a, b) == 1) {
        if (!inet_ntop(AF_INET6, b, txt, sizeof txt)) return 0;
        *v6 = 1;
    } else {
        return 0;
    }
    if (zone && (!zone[1] || strpbrk(zone + 1, "[]/:"))) return 0;
    int n = snprintf(canon, cap, "%s%s", txt, zone ? zone : "");
    return n > 0 && (size_t)n < cap;
}

int oca_resolve_domain(const char *workspace, const char *suffix, char *out, size_t cap) {
    if (!workspace || !out || cap == 0) return -1;
    char host[256];
    long port; int bracketed;
    if (ws_split(workspace, host, sizeof host, &port, &bracketed) != 0) return -1;

    /* An address is its own domain, never a name to suffix: IPv6 in brackets,
     * so a port after it cannot be mistaken for part of it. */
    char canon[128]; int v6 = 0;
    if (literal_of(host, canon, sizeof canon, &v6)) {
        if (bracketed && !v6) return -1;         /* brackets are IPv6's alone */
        int n = v6 ? snprintf(out, cap, "[%s]", canon) : snprintf(out, cap, "%s", canon);
        return (n < 0 || (size_t)n >= cap) ? -1 : 0;
    }
    if (bracketed || strchr(host, ':')) return -1;   /* not an address, and a name has no colon */
    /* A name is letters, digits, '-', '_' and dots (and an international
     * name's own bytes): "bad name!" is a typing slip to point out, not a
     * name to send to DNS and report as one that does not exist. */
    for (const unsigned char *q = (const unsigned char *)host; *q; q++)
        if (!(*q >= 0x80 || (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') ||
              *q == '-' || *q == '_' || *q == '.'))
            return -1;

    /* `localhost` is a host, not an org shorthand: appending the service suffix
     * to it produced "localhost.openchime.io", which resolves nowhere, so the one
     * address every developer reaches for was the one that could not be used.
     * A trailing dot is the same name, absolutely qualified. */
    size_t hlen = strlen(host);
    if (hlen && host[hlen - 1] == '.') host[--hlen] = '\0';
    int loopback = 1;
    static const char LH[] = "localhost";
    if (hlen != sizeof LH - 1) loopback = 0;
    else for (size_t i = 0; i < hlen && loopback; i++) {
        char c = host[i] >= 'A' && host[i] <= 'Z' ? (char)(host[i] - 'A' + 'a') : host[i];
        if (c != LH[i]) loopback = 0;
    }

    if (loopback) {
        /* One spelling, because this name becomes the key a session token and a
         * trusted fingerprint are stored under: "LocalHost" and "localhost" are the same
         * host, and keeping both would be two entries for one workspace. */
        if ((size_t)snprintf(out, cap, "localhost") >= cap) return -1;
    } else if (!strchr(host, '.') && suffix && *suffix) {   /* bare name -> append suffix */
        if ((size_t)snprintf(out, cap, "%s.%s", host, suffix) >= cap) return -1;
    } else {
        if ((size_t)snprintf(out, cap, "%s", host) >= cap) return -1;
    }
    return 0;
}

int oca_workspace_takes_suffix(const char *typed, const char *suffix) {
    if (!suffix || !*suffix) return 0;
    if (!typed || !*typed) return 1;
    /* Anything that names more than a label is taken as typed. */
    if (strpbrk(typed, ".:/[]")) return 0;
    /* And the rest is exactly what resolution would suffix: a bare name, but not
     * `localhost`. */
    char d[256], bare[256];
    if (oca_resolve_domain(typed, suffix, d, sizeof d) != 0 ||
        oca_resolve_domain(typed, NULL, bare, sizeof bare) != 0) return 0;
    return strcmp(d, bare) != 0;
}

int oca_hostport(const char *host, int port, char *out, size_t cap) {
    if (!host || !out || cap == 0) return -1;
    int n = strchr(host, ':') ? snprintf(out, cap, "[%s]:%d", host, port)
                              : snprintf(out, cap, "%s:%d", host, port);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

int oca_addr_is_loopback(const char *host) {
    if (!host) return 0;
    char a[128];
    size_t n = strlen(host);
    if (n >= 2 && host[0] == '[' && host[n - 1] == ']') { host++; n -= 2; }
    if (n == 0 || n >= sizeof a) return 0;
    memcpy(a, host, n); a[n] = '\0';
    static const char LH[] = "localhost";
    if (n == sizeof LH - 1) {
        size_t i = 0;
        for (; i < n; i++) {
            char c = a[i] >= 'A' && a[i] <= 'Z' ? (char)(a[i] - 'A' + 'a') : a[i];
            if (c != LH[i]) break;
        }
        if (i == n) return 1;
    }
    unsigned char b[16];
    if (inet_pton(AF_INET, a, b) == 1) return b[0] == 127;
    if (inet_pton(AF_INET6, a, b) == 1) {
        static const unsigned char one[16] = { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        static const unsigned char mapped[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
        if (memcmp(b, one, 16) == 0) return 1;
        if (memcmp(b, mapped, 12) == 0) return b[12] == 127;
    }
    return 0;
}

int oca_sni_name(const char *name, char *out, size_t cap) {
    if (!name || !out || cap == 0) return 0;
    out[0] = '\0';
    char host[256];
    size_t n = 0;
    const char *s = name;
    if (*s == '[') {                               /* [v6]:port */
        const char *e = strchr(s, ']');
        if (!e) return 0;
        n = (size_t)(e - s - 1);
        if (n >= sizeof host) return 0;
        memcpy(host, s + 1, n);
    } else {
        /* One colon is host:port; more than one is a bare IPv6 literal. */
        const char *colon = strchr(s, ':');
        n = (colon && !strchr(colon + 1, ':')) ? (size_t)(colon - s) : strlen(s);
        if (n >= sizeof host) return 0;
        memcpy(host, s, n);
    }
    host[n] = '\0';
    if (n == 0) return 0;
    unsigned char buf[16];
    if (inet_pton(AF_INET, host, buf) == 1 || inet_pton(AF_INET6, host, buf) == 1) return 0;
    if ((size_t)snprintf(out, cap, "%s", host) >= cap) { out[0] = '\0'; return 0; }
    return 1;
}

int oca_workspace_key(const char *workspace, const char *suffix, char *out, size_t cap) {
    char domain[256];
    if (oca_resolve_domain(workspace, suffix, domain, sizeof domain) != 0) return -1;
    for (char *p = domain; *p; p++)
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');

    /* A port counts only if it was typed, and only if it is one. */
    char host[256];
    long port; int bracketed;
    if (ws_split(workspace, host, sizeof host, &port, &bracketed) != 0) return -1;
    if (port < 0) port = 0;
    int n = port ? snprintf(out, cap, "%s:%ld", domain, port) : snprintf(out, cap, "%s", domain);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* Query SRV for `_openchime._tcp.<domain>`; 0 + host/port on success, -1 else.
 * The query itself is the platform's (resolve.<platform>.c), which gives the
 * lowest-priority (most-preferred) target. */
static int srv_lookup(const char *domain, char *host, size_t hostcap, int *port) {
    g_srv_attempts++;
    if (g_resolver) return g_resolver->srv ? g_resolver->srv(g_resolver->ctx, domain, host, hostcap, port) : -1;
    char qname[300];
    if ((size_t)snprintf(qname, sizeof qname, "_openchime._tcp.%s", domain) >= sizeof qname)
        return -1;
    return oca_resolve_srv_query(qname, host, hostcap, port);
}

/* Does `domain` resolve to any A/AAAA address? */
static int host_resolves(const char *domain) {
    g_dns_attempts++;
    if (g_resolver) return g_resolver->resolves ? g_resolver->resolves(g_resolver->ctx, domain) : 0;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(domain, "443", &hints, &res) != 0) return 0;
    freeaddrinfo(res);
    return 1;
}

oca_resolve_status oca_resolve(const char *workspace, const char *suffix, oca_endpoint *out) {
    return oca_resolve_ex(workspace, suffix, out, NULL);
}

oca_resolve_status oca_resolve_ex(const char *workspace, const char *suffix, oca_endpoint *out, oca_cancel *cancel) {
    if (!out) return OCA_RESOLVE_BAD_WORKSPACE;
    ocn_sock_startup();   /* idempotent; on Windows getaddrinfo fails until WSAStartup */
    char domain[256];
    if (oca_resolve_domain(workspace, suffix, domain, sizeof domain) != 0)
        return OCA_RESOLVE_BAD_WORKSPACE;
    snprintf(out->domain, sizeof out->domain, "%s", domain);

    char typed[256];
    long tport; int bracketed;
    if (ws_split(workspace, typed, sizeof typed, &tport, &bracketed) != 0) return OCA_RESOLVE_BAD_WORKSPACE;

    /* An address is used as given, FIRST: no SRV query, no DNS, no `.well-known`
     * request -- nothing at all but the connection that follows. An SRV record
     * or a web document cannot mean anything for an address, and on an
     * air-gapped network a typed address is how the daemon is found. */
    char canon[128]; int v6 = 0;
    if (literal_of(typed, canon, sizeof canon, &v6)) {
        if (tport < 0) return OCA_RESOLVE_BAD_WORKSPACE;
        snprintf(out->host, sizeof out->host, "%s", canon);
        out->port = tport > 0 ? (int)tport : 443;   /* OCW_DEFAULT_PORT */
        return OCA_RESOLVE_OK;
    }

    /* An explicit `:port` pins host:port directly, skipping SRV. */
    int xport = tport > 0 ? (int)tport : 0;
    if (xport > 0) {
        if (!host_resolves(domain)) return OCA_RESOLVE_NOT_FOUND;
        snprintf(out->host, sizeof out->host, "%s", domain);
        out->port = xport;
        return OCA_RESOLVE_OK;
    }

    /* Preferred: an SRV record names the daemon host + port. */
    if (srv_lookup(domain, out->host, sizeof out->host, &out->port) == 0)
        return OCA_RESOLVE_OK;
    if (oca_cancelled(cancel)) return OCA_RESOLVE_NOT_FOUND;

    /* Fallback: the domain itself, at the standard port -- and the optional
     * `.well-known` document, which is the other half of REQ-010 and the only
     * thing that can move the port off 443 once SRV has said nothing. Asked for
     * only here, because SRV outranks it (ARCH-54) and answering first makes the
     * question moot. */
    if (host_resolves(domain)) {
        snprintf(out->host, sizeof out->host, "%s", domain);
        out->port = 443;                     /* OCW_DEFAULT_PORT, as host_resolves uses */
        oca_wellknown wk;
        g_wk_attempts++;
        int wkr = oca_wellknown_fetch(domain, &wk, cancel);
        if (wkr == OCA_WK_MALFORMED) return OCA_RESOLVE_BAD_METADATA;
        if (wkr == OCA_WK_OK) {
            if (wk.port) out->port = wk.port;
            snprintf(out->fingerprint, sizeof out->fingerprint, "%s", wk.fingerprint);
        }
        return OCA_RESOLVE_OK;
    }
    return OCA_RESOLVE_NOT_FOUND;   /* the org name simply doesn't exist (REQ-011) */
}

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness's resolver (resolve.h). */
#include "oca/dialmap.h"

static int harness_srv(void *ctx, const char *domain, char *host, size_t hostcap, int *port) {
    (void)ctx;
    if (oca_dialmap_host_harness(domain, NULL, 0, NULL)) return -1;      /* an address, no SRV record */
    return oca_dialmap_find_harness(domain, host, hostcap, port) ? 0 : -1;
}

static int harness_resolves(void *ctx, const char *domain) {
    (void)ctx;
    char h[256]; int port;
    return oca_dialmap_host_harness(domain, NULL, 0, NULL) || oca_dialmap_find_harness(domain, h, sizeof h, &port);
}

void oca_resolve_harness(const char *map) {
    static const oca_resolver r = { harness_srv, harness_resolves, NULL };
    oca_dialmap_set_harness(map);
    oca_resolve_set_resolver(map ? &r : NULL);
}
#endif
