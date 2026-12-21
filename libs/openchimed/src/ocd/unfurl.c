/* Link-unfurl fetch worker — see unfurl.h and ARCH-105. One worker thread, a
 * bounded in-queue, and the push emitter's outbound-HTTP idiom (push.c): a
 * blocking socket with receive/send timeouts, TLS through libs/ocnet/src/ocn/tls.c's
 * CA-verifying client. What is new relative to push/enroll is the SSRF gate —
 * those dial one operator-configured endpoint; this dials whatever a user
 * pasted into a message. */

#include "ocs/clock.h"
#include "ocd/unfurl.h"
#include "ocd/harness.h"
#include "ocd/dbwriter.h"
#include "ocd/https_client.h"   /* the test hook a fetch asks first */

#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "ocn/tls.h"
#include "ocn/sock.h"   /* ocn_connect_addr: each address bounded */
#include "oct/url.h"    /* oct_url_authority, oct_url_hostheader */

/* Bounds. All compile-time: nothing here has needed tuning yet, and a knob
 * nobody turns is a liability (the REQ-190 reasoning). */
#define UF_MAX_URL       2048          /* longer is a probe, not a link        */
#define UF_MAX_BODY      (128 * 1024)  /* bytes of response we will look at    */
#define UF_MAX_REDIRECTS 3
#define UF_IO_TIMEOUT_S  5             /* per read/write                       */
#define UF_DEADLINE_MS   10000         /* whole fetch, redirects included      */
#define UF_QUEUE_MAX     64            /* pending fetches; beyond this, drop   */
#define UF_TITLE_CAP     256
#define UF_DESCR_CAP     512

/* --- The SSRF gate ------------------------------------------------------- */

/* v4 in host order. The list is the well-known non-routable set: unspecified,
 * RFC-1918 private, loopback, link-local, CGNAT, the documentation and
 * benchmark nets, multicast, and everything at or above 240/4. */
static int v4_public(uint32_t a) {
    unsigned o1 = (a >> 24) & 0xff, o2 = (a >> 16) & 0xff, o3 = (a >> 8) & 0xff;
    if (o1 == 0 || o1 == 10 || o1 == 127)            return 0; /* 0/8 10/8 127/8 */
    if (o1 == 100 && (o2 & 0xc0) == 64)              return 0; /* 100.64/10 CGNAT */
    if (o1 == 169 && o2 == 254)                      return 0; /* 169.254/16      */
    if (o1 == 172 && (o2 & 0xf0) == 16)              return 0; /* 172.16/12       */
    if (o1 == 192 && o2 == 168)                      return 0; /* 192.168/16      */
    if (o1 == 192 && o2 == 0 && (o3 == 0 || o3 == 2)) return 0; /* 192.0.0/24 + 192.0.2/24 */
    if (o1 == 198 && (o2 == 18 || o2 == 19))         return 0; /* 198.18/15 bench */
    if (o1 == 198 && o2 == 51 && o3 == 100)          return 0; /* 198.51.100/24   */
    if (o1 == 203 && o2 == 0 && o3 == 113)           return 0; /* 203.0.113/24    */
    if (o1 >= 224)                                   return 0; /* 224/4 + 240/4   */
    return 1;
}

int ocd_unfurl_addr_public(const struct sockaddr *sa) {
    if (!sa) return 0;
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)sa;
        return v4_public(ntohl(s4->sin_addr.s_addr));
    }
    if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)sa;
        const uint8_t *b = s6->sin6_addr.s6_addr;
        static const uint8_t zeros[15] = { 0 };
        #define V4_AT(i) (((uint32_t)b[i] << 24) | ((uint32_t)b[(i) + 1] << 16) | \
                          ((uint32_t)b[(i) + 2] << 8) | (uint32_t)b[(i) + 3])
        /* ::ffff:a.b.c.d (IPv4-mapped) -- judge the embedded v4. */
        if (memcmp(b, zeros, 10) == 0 && b[10] == 0xff && b[11] == 0xff) return v4_public(V4_AT(12));
        /* ::/96 (IPv4-compatible, deprecated; :: and ::1 among it) -- judge the
         * embedded v4, which for :: and ::1 is 0.0.0.x and so refused. */
        if (memcmp(b, zeros, 12) == 0) return v4_public(V4_AT(12));
        /* ::ffff:0:a.b.c.d (SIIT, IPv4-translated) -- an indirection layer. */
        if (memcmp(b, zeros, 8) == 0 && b[8] == 0xff && b[9] == 0xff && b[10] == 0 && b[11] == 0)
            return 0;
        /* 2002::/16 (6to4) -- judge the v4 it carries in its next 32 bits. */
        if (b[0] == 0x20 && b[1] == 0x02) return v4_public(V4_AT(2));
        #undef V4_AT
        /* 64:ff9b::/32 NAT64, local-use 64:ff9b:1::/48 included -- an
         * indirection layer; refuse rather than guess. */
        if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b) return 0;
        /* 100::/64 discard-only. */
        if (b[0] == 0x01 && b[1] == 0x00 && memcmp(b + 2, zeros, 6) == 0) return 0;
        /* 2001::/23, IANA's IETF protocol assignments: Teredo (2001::/32, a
         * tunnel), benchmarking (2001:2::/48), ORCHID (2001:10::/28,
         * 2001:20::/28) and the rest -- none of them a page to preview. */
        if (b[0] == 0x20 && b[1] == 0x01 && (b[2] & 0xfe) == 0x00) return 0;
        /* 3fff::/20 documentation (RFC 9637), beside 2001:db8::/32 below. */
        if (b[0] == 0x3f && (b[1] & 0xf0) == 0xf0) return 0;
        /* 5f00::/16 SRv6 SIDs. */
        if (b[0] == 0x5f && b[1] == 0x00) return 0;
        if ((b[0] & 0xfe) == 0xfc) return 0;                 /* fc00::/7 ULA    */
        if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return 0; /* fe80::/10 link  */
        if (b[0] == 0xfe && (b[1] & 0xc0) == 0xc0) return 0; /* fec0::/10 site  */
        if (b[0] == 0xff) return 0;                          /* ff00::/8 mcast  */
        if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == 0xb8)
            return 0;                                        /* 2001:db8::/32   */
        return 1;
    }
    return 0;   /* an address family we cannot judge is one we do not dial */
}

/* Whether every address `url`'s host has is a public one: the daemon fetches
 * nothing on a private network for a stranger. */
int ocd_unfurl_url_public(const char *url) {
    char host[256], port[8];
    if (ocd_unfurl_url_target(url, host, sizeof host, port, sizeof port) != 0) return 0;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    /* The harness's resolver, as the preview fetcher's. */
    char mapped[128], mport[16];
    int hr = ocd_harness_resolve(host, mapped, sizeof mapped, mport, sizeof mport);
    if (hr == 0) return 0;
    if (hr == 2) return 1;
    if (hr == 1) { snprintf(host, sizeof host, "%s", mapped); hints.ai_flags = AI_NUMERICHOST; }
#endif
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return 0;
    int ok = 1;
    for (struct addrinfo *a = res; a; a = a->ai_next) if (!ocd_unfurl_addr_public(a->ai_addr)) ok = 0;
    freeaddrinfo(res);
    return ok;
}

/* --- HTML scan ------------------------------------------------------------ */

static char uf_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

/* Case-insensitive substring search; returns offset or (size_t)-1. */
static size_t ci_find(const char *h, size_t n, size_t from, const char *needle) {
    size_t nl = strlen(needle);
    if (nl == 0 || from >= n || nl > n - from) return (size_t)-1;
    for (size_t i = from; i + nl <= n; i++) {
        size_t k = 0;
        while (k < nl && uf_lower(h[i + k]) == uf_lower(needle[k])) k++;
        if (k == nl) return i;
    }
    return (size_t)-1;
}

/* The value of attribute `attr` inside tag bytes [t, t+tn): a pointer into the
 * buffer plus its length, or NULL. Accepts single or double quotes. */
static const char *attr_value(const char *t, size_t tn, const char *attr, size_t *out_len) {
    size_t at = ci_find(t, tn, 0, attr);
    while (at != (size_t)-1) {
        size_t i = at + strlen(attr);
        /* Must be a whole attribute name: preceded by space/start-ish byte. */
        int ok = (at == 0) || t[at - 1] == ' ' || t[at - 1] == '\t' ||
                 t[at - 1] == '\n' || t[at - 1] == '\r' || t[at - 1] == '"' || t[at - 1] == '\'';
        while (ok && i < tn && (t[i] == ' ' || t[i] == '\t')) i++;
        if (ok && i < tn && t[i] == '=') {
            i++;
            while (i < tn && (t[i] == ' ' || t[i] == '\t')) i++;
            if (i < tn && (t[i] == '"' || t[i] == '\'')) {
                char q = t[i++];
                size_t s = i;
                while (i < tn && t[i] != q) i++;
                if (i <= tn) { *out_len = i - s; return t + s; }
            }
        }
        at = ci_find(t, tn, at + 1, attr);
    }
    return NULL;
}

/* Decode the basic entities and numeric ASCII references, collapse whitespace,
 * trim, and copy into `out` truncating on a UTF-8 boundary. */
static void clean_text(const char *s, size_t n, char *out, size_t cap) {
    size_t o = 0, i = 0;
    int pending_space = 0;
    if (!cap) return;
    while (i < n && o + 1 < cap) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            pending_space = (o > 0);
            i++;
            continue;
        }
        if (pending_space) {
            if (o + 2 >= cap) break;
            out[o++] = ' ';
            pending_space = 0;
        }
        if (c == '&') {
            struct { const char *name; char ch; } ents[] = {
                { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' },
                { "&quot;", '"' }, { "&apos;", '\'' }, { "&nbsp;", ' ' },
            };
            size_t e;
            for (e = 0; e < sizeof ents / sizeof ents[0]; e++) {
                size_t el = strlen(ents[e].name);
                if (i + el <= n && strncmp(s + i, ents[e].name, el) == 0) {
                    out[o++] = ents[e].ch; i += el; break;
                }
            }
            if (e < sizeof ents / sizeof ents[0]) continue;
            if (i + 2 < n && s[i + 1] == '#') {
                size_t j = i + 2; unsigned long v = 0; int hex = 0;
                if (j < n && (s[j] == 'x' || s[j] == 'X')) { hex = 1; j++; }
                size_t d0 = j;
                while (j < n && s[j] != ';' && j - d0 < 6) {
                    char dc = uf_lower(s[j]);
                    int dv = (dc >= '0' && dc <= '9') ? dc - '0'
                           : (hex && dc >= 'a' && dc <= 'f') ? dc - 'a' + 10 : -1;
                    if (dv < 0) break;
                    v = v * (hex ? 16 : 10) + (unsigned long)dv;
                    j++;
                }
                if (j < n && s[j] == ';' && j > d0 && v >= 0x20 && v < 0x7f) {
                    out[o++] = (char)v; i = j + 1; continue;
                }
            }
            out[o++] = '&'; i++;
            continue;
        }
        out[o++] = (char)c;
        i++;
    }
    /* Never cut a UTF-8 sequence: if the tail is an incomplete one — a lone
     * lead byte, or a lead short of its continuations — drop it whole. */
    if (o > 0) {
        size_t lead = o;
        while (lead > 0 && ((unsigned char)out[lead - 1] & 0xc0) == 0x80) lead--;
        if (lead > 0) {
            unsigned char lc = (unsigned char)out[lead - 1];
            size_t want = (lc & 0xf8) == 0xf0 ? 4 : (lc & 0xf0) == 0xe0 ? 3 :
                          (lc & 0xe0) == 0xc0 ? 2 : 1;
            if (lc >= 0x80 && o - (lead - 1) < want) o = lead - 1;
        }
    }
    out[o] = '\0';
}

/* Find the content= of the first <meta ...> whose property= or name= equals
 * `key` (case-insensitively), and clean it into out. Returns 1 on a hit. */
static int meta_content(const char *h, size_t n, const char *key, char *out, size_t cap) {
    size_t at = ci_find(h, n, 0, "<meta");
    while (at != (size_t)-1) {
        size_t end = at;
        while (end < n && h[end] != '>') end++;
        const char *t = h + at; size_t tn = end - at;
        size_t vl = 0;
        const char *v = attr_value(t, tn, "property", &vl);
        if (!v) v = attr_value(t, tn, "name", &vl);
        if (v && vl == strlen(key)) {
            size_t k = 0;
            while (k < vl && uf_lower(v[k]) == uf_lower(key[k])) k++;
            if (k == vl) {
                size_t cl = 0;
                const char *c = attr_value(t, tn, "content", &cl);
                if (c && cl) { clean_text(c, cl, out, cap); return out[0] != '\0'; }
            }
        }
        at = ci_find(h, n, end, "<meta");
    }
    return 0;
}

/* The refusal phrasings the big CDNs and bot walls serve with a 200. Matched
 * case-insensitively as substrings of the cleaned title or description. The
 * list is deliberately specific — "blocked" alone would refuse a legitimate
 * article about blocking — and errs toward specificity because a miss shows a
 * odd card once, while a false positive silently costs a real preview. */
static const char *UF_BLOCK_PHRASES[] = {
    "request has been blocked",
    "request blocked",
    "access denied",
    "access to this page has been denied",
    "attention required",
    "just a moment",
    "pardon our interruption",
    "verify you are human",
    "verifying you are human",
    "are you a robot",
    "unusual traffic",
    "enable javascript and cookies",
    "page not found",
    "service unavailable",
    "temporarily unavailable",
};

int ocd_unfurl_blocked(const char *title, const char *descr) {
    const char *fields[2] = { title, descr };
    for (int f = 0; f < 2; f++) {
        const char *t = fields[f];
        if (!t || !t[0]) continue;
        size_t tn = strlen(t);
        for (size_t i = 0; i < sizeof UF_BLOCK_PHRASES / sizeof UF_BLOCK_PHRASES[0]; i++)
            if (ci_find(t, tn, 0, UF_BLOCK_PHRASES[i]) != (size_t)-1) return 1;
    }
    return 0;
}

int ocd_unfurl_extract_html(const char *html, size_t len,
                           char *title, size_t title_cap,
                           char *descr, size_t descr_cap) {
    if (title_cap) title[0] = '\0';
    if (descr_cap) descr[0] = '\0';
    if (!html || !len) return -1;

    /* og: first — it is what the page's author wrote FOR this use — then the
     * document's own <title> / description meta. */
    if (!meta_content(html, len, "og:title", title, title_cap)) {
        size_t t = ci_find(html, len, 0, "<title");
        if (t != (size_t)-1) {
            size_t open = t;
            while (open < len && html[open] != '>') open++;
            size_t close = ci_find(html, len, open, "</title");
            if (open < len && close != (size_t)-1 && close > open + 1)
                clean_text(html + open + 1, close - open - 1, title, title_cap);
        }
    }
    if (!meta_content(html, len, "og:description", descr, descr_cap))
        meta_content(html, len, "description", descr, descr_cap);

    return (title_cap && title[0] != '\0') ? 0 : -1;
}

/* --- The fetch ------------------------------------------------------------ */

typedef struct {
    char host[256];
    char port[16];
    char path[UF_MAX_URL];
    int  use_tls;
} uf_url;

static int uf_parse_url(const char *url, size_t len, uf_url *u) {
    memset(u, 0, sizeof *u);
    if (len >= UF_MAX_URL) return -1;
    char buf[UF_MAX_URL];
    memcpy(buf, url, len); buf[len] = '\0';

    const char *p = buf;
    if (strncasecmp(p, "https://", 8) == 0) { p += 8; u->use_tls = 1; snprintf(u->port, sizeof u->port, "443"); }
    else if (strncasecmp(p, "http://", 7) == 0) { p += 7; u->use_tls = 0; snprintf(u->port, sizeof u->port, "80"); }
    else return -1;

    /* host, host:port, [v6] or [v6]:port (url.h). An IPv6 address is judged by
     * the same gate as any resolved address: it goes through getaddrinfo, and
     * every result is checked before anything is dialled. */
    size_t i = strcspn(p, "/?#");
    if (i == 0 || oct_url_authority(p, i, u->host, sizeof u->host, u->port, sizeof u->port) != 0)
        return -1;
    p += i;

    const char *frag = strchr(p, '#');            /* a fragment never goes on the wire */
    size_t plen = frag ? (size_t)(frag - p) : strlen(p);
    if (plen == 0 || p[0] != '/') snprintf(u->path, sizeof u->path, "/%.*s", (int)plen, p);
    else snprintf(u->path, sizeof u->path, "%.*s", (int)plen, p);
    return 0;
}

int ocd_unfurl_url_target(const char *url, char *host, size_t hcap, char *port, size_t pcap) {
    uf_url u;
    if (!url || uf_parse_url(url, strlen(url), &u) != 0) return -1;
    snprintf(host, hcap, "%s", u.host);
    snprintf(port, pcap, "%s", u.port);
    return 0;
}

/* Resolve and connect, gating EVERY resolved address first: if any one of them
 * is non-public the whole fetch is refused — connecting to "one of the good
 * ones" hands a rebinding resolver a coin to flip. Connects to the vetted
 * sockaddr itself, never by re-resolving the name. */
static int uf_connect(const uf_url *u) {
    struct addrinfo hints, *res = NULL, *rp;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    const char *name = u->host;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    /* The harness's resolver: a name it maps is that address, and every
     * other name is not found; the address still meets the gate below. */
    char mapped[128], mport[16];
    const char *port = u->port;
    int hr = ocd_harness_resolve(u->host, mapped, sizeof mapped, mport, sizeof mport);
    if (hr == 0) return -1;
    if (hr >= 1) { name = mapped; hints.ai_flags = AI_NUMERICHOST; }
    if (hr == 2) port = mport;
    int gate = hr != 2;             /* the driver's own server, on loopback */
#else
    const char *port = u->port;
    int gate = 1;
#endif
    if (getaddrinfo(name, port, &hints, &res) != 0) return -1;
    for (rp = res; gate && rp; rp = rp->ai_next)
        if (!ocd_unfurl_addr_public(rp->ai_addr)) { freeaddrinfo(res); return -1; }
    int fd = -1;
    for (rp = res; rp && fd < 0; rp = rp->ai_next) {
        fd = ocn_connect_addr(rp, OCN_CONNECT_PER_ADDR_MS);   /* each address bounded */
        if (fd < 0) continue;
        struct timeval tv = { UF_IO_TIMEOUT_S, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    freeaddrinfo(res);
    return fd;
}

typedef struct {
    int         fd;
    int         tls;
    ocn_tls_conn conn;
} uf_conn;

static uint64_t uf_now_ms(void) { return ocs_clock_mono_ms(); }

static void uf_close(uf_conn *c) {
    if (c->tls) ocn_tls_conn_free(&c->conn);
    if (c->fd >= 0) close(c->fd);
    c->fd = -1; c->tls = 0;
}

static int uf_write(uf_conn *c, const void *buf, size_t len, uint64_t deadline) {
    const char *p = buf; size_t sent = 0;
    while (sent < len) {
        if (uf_now_ms() > deadline) return -1;
        if (c->tls) {
            size_t n = 0;
            ocn_tls_status st = ocn_tls_write(&c->conn, p + sent, len - sent, &n);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st != OCN_TLS_OK || n == 0) return -1;
            sent += n;
        } else {
            ssize_t n = write(c->fd, p + sent, len - sent);
            if (n <= 0) return -1;
            sent += (size_t)n;
        }
    }
    return 0;
}

/* One read; 0 = orderly EOF, -1 = error or past the deadline. */
static long uf_read(uf_conn *c, void *buf, size_t cap, uint64_t deadline) {
    for (;;) {
        if (uf_now_ms() > deadline) return -1;
        if (c->tls) {
            size_t n = 0;
            ocn_tls_status st = ocn_tls_read(&c->conn, buf, cap, &n);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st == OCN_TLS_CLOSED) return 0;
            if (st != OCN_TLS_OK) return -1;
            return (long)n;
        }
        ssize_t n = read(c->fd, buf, cap);
        if (n < 0) return -1;
        return (long)n;
    }
}

/* Case-insensitive header lookup in [h, h+n): the value of `name` cleaned of
 * leading space, copied NUL-terminated into out. Returns 1 on a hit. */
static int uf_header(const char *h, size_t n, const char *name, char *out, size_t cap) {
    size_t i = 0;
    size_t nl = strlen(name);
    while (i < n) {
        size_t eol = i;
        while (eol < n && h[eol] != '\n') eol++;
        if (eol - i > nl && h[i + nl] == ':' ) {
            size_t k = 0;
            while (k < nl && uf_lower(h[i + k]) == uf_lower(name[k])) k++;
            if (k == nl) {
                size_t s = i + nl + 1, e = eol;
                while (s < e && (h[s] == ' ' || h[s] == '\t')) s++;
                while (e > s && (h[e - 1] == '\r' || h[e - 1] == ' ')) e--;
                if (e - s >= cap) e = s + cap - 1;
                memcpy(out, h + s, e - s);
                out[e - s] = '\0';
                return 1;
            }
        }
        i = eol + 1;
    }
    return 0;
}

/* The header already does `typedef struct ocd_unfurler ocd_unfurler;` so callers
 * can hold an opaque pointer; this only defines the struct. Repeating the
 * typedef here is a C11 feature and C99 does not allow it -- gcc accepts it
 * silently, clang does not, and the tree builds with either. */
struct ocd_unfurler {
    ocd_dbwriter    *dbw;
    ocn_tls_client   tls;
    int             tls_ok;

    pthread_t       th;
    int             started;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             stop;
    int             depth;
    struct uf_job { struct uf_job *next; uint64_t channel_id, message_id; char *url; } *head, *tail;
};

/* One request of one URL; a GET follows up to UF_MAX_REDIRECTS, each hop
 * re-gated (ocd_public_get, unfurl.h), and any other method none. `who` is the User-Agent it gives. */
static int pub_request(ocn_tls_client *tls, int tls_ok, const char *who, const char *method, const char *url, size_t url_len,
                       const char *accept, const char *extra, const char *ctype, const void *body, size_t blen,
                       size_t cap, uint64_t deadline, ocd_public_resp *r) {
    int is_get = strcmp(method, "GET") == 0;
    memset(r, 0, sizeof *r);
    char cur[UF_MAX_URL];
    if (url_len >= sizeof cur) return -1;
    memcpy(cur, url, url_len); cur[url_len] = '\0';
    /* The head has room of its own beyond the body's cap. */
    size_t bufcap = cap + 16384;

    for (int hop = 0; hop <= UF_MAX_REDIRECTS; hop++) {
        uf_url loc;
        if (uf_parse_url(cur, strlen(cur), &loc) != 0) return -1;
        if (loc.use_tls && !tls_ok) return -1;

        uf_conn c = { .fd = -1 };
        c.fd = uf_connect(&loc);
        if (c.fd < 0) return -1;
        if (loc.use_tls) {
            if (ocn_tls_conn_init(&c.conn, &tls->conf, c.fd) != 0) { close(c.fd); return -1; }
            if (ocn_tls_conn_set_hostname(&c.conn, loc.host) != 0) { ocn_tls_conn_free(&c.conn); close(c.fd); return -1; }
            for (;;) {
                ocn_tls_status st = ocn_tls_handshake(&c.conn);
                if (st == OCN_TLS_OK) break;
                if ((st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE)
                    && uf_now_ms() <= deadline) continue;
                ocn_tls_conn_free(&c.conn); close(c.fd);
                return -1;
            }
            c.tls = 1;
        }

        /* HTTP/1.0 on purpose: it forbids chunked transfer coding, so the body
         * arrives as plain bytes until close and needs no de-chunker for
         * whatever an arbitrary server would otherwise send. */
        char req[UF_MAX_URL + 1536];
        int is_default = (loc.use_tls && strcmp(loc.port, "443") == 0) ||
                         (!loc.use_tls && strcmp(loc.port, "80") == 0);
        char hosthdr[300];
        if (oct_url_hostheader(loc.host, is_default ? NULL : loc.port, hosthdr, sizeof hosthdr) != 0) {
            uf_close(&c); return -1;
        }
        char clen[96] = "";
        if (!is_get || blen)
            snprintf(clen, sizeof clen, "%s%s%sContent-Length: %zu\r\n", ctype ? "Content-Type: " : "", ctype ? ctype : "",
                     ctype ? "\r\n" : "", blen);
        int rn = snprintf(req, sizeof req,
                          "%s %s HTTP/1.0\r\n"
                          "Host: %s\r\n"
                          "User-Agent: %s\r\n"
                          "Accept: %s\r\n"
                          "%s%s"
                          "Connection: close\r\n\r\n",
                          method, loc.path, hosthdr, who, accept, clen, extra ? extra : "");
        if (rn <= 0 || (size_t)rn >= sizeof req ||
            uf_write(&c, req, (size_t)rn, deadline) != 0 ||
            (blen && uf_write(&c, body, blen, deadline) != 0)) { uf_close(&c); return -1; }

        char *buf = malloc(bufcap + 1);
        if (!buf) { uf_close(&c); return -1; }
        size_t got = 0;
        int full = 0;
        for (;;) {
            if (got >= bufcap) { full = 1; break; }
            long n = uf_read(&c, buf + got, bufcap - got, deadline);
            if (n <= 0) break;
            got += (size_t)n;
        }
        uf_close(&c);
        buf[got] = '\0';

        /* Head: status line + headers up to the blank line. */
        size_t hdr_end = ci_find(buf, got, 0, "\r\n\r\n");
        if (hdr_end == (size_t)-1 || strncmp(buf, "HTTP/1.", 7) != 0 || got < 12) {
            free(buf); return -1;
        }
        int status = atoi(buf + 9);
        if (is_get && (status == 301 || status == 302 || status == 303 ||
            status == 307 || status == 308)) {
            char where[UF_MAX_URL];
            int have = uf_header(buf, hdr_end, "location", where, sizeof where);
            free(buf);
            if (!have || hop == UF_MAX_REDIRECTS) return -1;
            if (where[0] == '/') {
                /* Path-relative: same scheme, host and port. */
                char abs[UF_MAX_URL], auth[300];
                if (oct_url_hostheader(loc.host, loc.port, auth, sizeof auth) != 0) return -1;
                int an = snprintf(abs, sizeof abs, "%s://%s%s",
                                  loc.use_tls ? "https" : "http", auth, where);
                if (an <= 0 || (size_t)an >= sizeof abs) return -1;
                memcpy(cur, abs, (size_t)an + 1);
            } else {
                if (strlen(where) >= sizeof cur) return -1;
                strcpy(cur, where);
            }
            continue;
        }
        r->status = status;
        uf_header(buf, hdr_end, "content-type", r->ctype, sizeof r->ctype);
        uf_header(buf, hdr_end, "etag", r->etag, sizeof r->etag);
        uf_header(buf, hdr_end, "last-modified", r->last_modified, sizeof r->last_modified);
        size_t body_at = hdr_end + 4;
        size_t bl = got - body_at;
        r->truncated = full || bl > cap;
        if (bl > cap) bl = cap;
        memmove(buf, buf + body_at, bl);
        buf[bl] = '\0';
        r->body = buf;
        r->len = bl;
        return 0;
    }
    return -1;
}

int ocd_public_get(void *tls, const char *url, const char *accept, const char *extra,
                   size_t max_body, int timeout_ms, ocd_public_resp *r) {
    if (!url || !accept || !r) return -1;
    return pub_request(tls, tls != NULL, "openchimed", "GET", url, strlen(url), accept, extra, NULL, NULL, 0, max_body,
                       uf_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : UF_DEADLINE_MS), r);
}

int ocd_public_request(void *tls, const char *method, const char *url, const char *ctype, const void *body, size_t blen,
                       const char *extra, size_t max_body, int timeout_ms, ocd_public_resp *r) {
    if (!method || !url || !r || (blen && !body)) return -1;
    return pub_request(tls, tls != NULL, "openchimed", method, url, strlen(url), "*/*", extra, ctype, body, blen, max_body,
                       uf_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : UF_DEADLINE_MS), r);
}

void ocd_public_resp_free(ocd_public_resp *r) {
    if (!r) return;
    free(r->body);
    r->body = NULL;
    r->len = 0;
}

/* A page for its preview: a 200, of type text/html; at most UF_MAX_BODY bytes
 * of it, the cap being the page. Its body in *out (heap). */
static int uf_get(ocd_unfurler *u, const char *url, size_t url_len,
                  char **out, size_t *out_len) {
#ifdef OC_TEST_SEAMS
    {   /* A test's hook answers it in place of the network, as every outgoing request's. */
        char cur[UF_MAX_URL], head[UF_MAX_URL + 64], err[128];
        if (url_len >= sizeof cur) return -1;
        memcpy(cur, url, url_len); cur[url_len] = '\0';
        snprintf(head, sizeof head, "GET %s HTTP/1.1\r\nAccept: text/html\r\n\r\n", cur);
        ocd_https_req rq = { "GET", cur, head, NULL, 0 };
        ocd_https_resp hr;
        memset(&hr, 0, sizeof hr);
        int a = ocd_https_seam_ask(&rq, &hr, err, sizeof err);
        if (a != 1) {
            int ok = a == 0 && hr.status == 200 && hr.head && hr.body && hr.body_len <= UF_MAX_BODY &&
                     ci_find(hr.head, strlen(hr.head), 0, "text/html") != (size_t)-1;
            if (ok) { *out = hr.body; *out_len = hr.body_len; hr.body = NULL; }
            ocd_https_resp_free(&hr);
            return ok ? 0 : -1;
        }
    }
#endif
    ocd_public_resp r;
    if (pub_request(&u->tls, u->tls_ok, "openchimed-unfurl", "GET", url, url_len, "text/html", NULL, NULL, NULL, 0, UF_MAX_BODY,
                    uf_now_ms() + UF_DEADLINE_MS, &r) != 0) return -1;
    if (r.status != 200 || ci_find(r.ctype, strlen(r.ctype), 0, "text/html") == (size_t)-1) {
        ocd_public_resp_free(&r);
        return -1;
    }
    *out = r.body;
    *out_len = r.len;
    return 0;
}

static void uf_do(ocd_unfurler *u, struct uf_job *job) {
    char *page = NULL; size_t page_len = 0;
    if (uf_get(u, job->url, strlen(job->url), &page, &page_len) != 0) return;

    char title[UF_TITLE_CAP], descr[UF_DESCR_CAP];
    int ok = ocd_unfurl_extract_html(page, page_len, title, sizeof title, descr, sizeof descr);
    free(page);
    if (ok != 0) return;
    /* A block page that arrived as a 200: the fetch "succeeded" and the site
     * still refused us. Produce nothing, exactly as any other failed fetch. */
    if (ocd_unfurl_blocked(title, descr)) return;

    /* Hand the store to the writer (conn_id 0: no connection owns this). The
     * writer re-validates the message — it may have been tombstoned or edited
     * while the fetch was in flight — and the net thread fans the result. */
    ocd_job *j = ocd_job_new(OCD_JOB_UNFURL_STORE, 0);
    if (!j) return;
    j->channel_id = job->channel_id;
    j->message_id = job->message_id;
    j->unf_url    = strdup(job->url);
    j->unf_title  = strdup(title);
    j->unf_descr  = strdup(descr);
    if (!j->unf_url || !j->unf_title || !j->unf_descr) {
        /* The writer's own free path is private; a job we never submit is
         * ours to unpick by hand. */
        free(j->unf_url); free(j->unf_title); free(j->unf_descr); free(j);
        return;
    }
    ocd_dbwriter_submit(u->dbw, j);
}

static void *uf_worker(void *arg) {
    ocd_unfurler *u = arg;
    for (;;) {
        pthread_mutex_lock(&u->mu);
        while (!u->stop && !u->head) pthread_cond_wait(&u->cv, &u->mu);
        if (u->stop && !u->head) { pthread_mutex_unlock(&u->mu); return NULL; }
        struct uf_job *job = u->head;
        u->head = job->next;
        if (!u->head) u->tail = NULL;
        u->depth--;
        pthread_mutex_unlock(&u->mu);

        if (!u->stop) uf_do(u, job);
        free(job->url);
        free(job);
        OCD_HARNESS_WORK_END();
    }
}

ocd_unfurler *ocd_unfurler_new(ocd_dbwriter *dbw) {
    if (!dbw) return NULL;
    ocd_unfurler *u = calloc(1, sizeof *u);
    if (!u) return NULL;
    u->dbw = dbw;

    u->tls_ok = (ocn_tls_client_init_ca(&u->tls) == 0);
    if (!u->tls_ok)
        fprintf(stderr, "unfurl: TLS client could not be set up; https targets disabled\n");
    pthread_mutex_init(&u->mu, NULL);
    pthread_cond_init(&u->cv, NULL);
    return u;
}

ocd_unfurler *ocd_unfurler_start(ocd_dbwriter *dbw) {
    ocd_unfurler *u = ocd_unfurler_new(dbw);
    if (!u) return NULL;
    if (pthread_create(&u->th, NULL, uf_worker, u) != 0) {
        ocd_unfurler_stop(u);
        return NULL;
    }
    u->started = 1;
    return u;
}

int ocd_unfurler_step(ocd_unfurler *u) {
    if (!u || u->started) return 0;
    int n = 0;
    for (;;) {
        pthread_mutex_lock(&u->mu);
        struct uf_job *job = u->head;
        if (job) {
            u->head = job->next;
            if (!u->head) u->tail = NULL;
            u->depth--;
        }
        pthread_mutex_unlock(&u->mu);
        if (!job) return n;
        uf_do(u, job);
        free(job->url);
        free(job);
        OCD_HARNESS_WORK_END();
        n++;
    }
}

void ocd_unfurler_fetch(ocd_unfurler *u, uint64_t channel_id, uint64_t message_id,
                       const char *url, size_t url_len) {
    if (!u || !url || url_len == 0 || url_len >= UF_MAX_URL) return;
    struct uf_job *j = calloc(1, sizeof *j);
    if (!j) return;
    j->channel_id = channel_id;
    j->message_id = message_id;
    j->url = malloc(url_len + 1);
    if (!j->url) { free(j); return; }
    memcpy(j->url, url, url_len);
    j->url[url_len] = '\0';

    pthread_mutex_lock(&u->mu);
    if (u->stop || u->depth >= UF_QUEUE_MAX) {   /* best-effort: drop, never block */
        pthread_mutex_unlock(&u->mu);
        free(j->url); free(j);
        return;
    }
    if (u->tail) u->tail->next = j; else u->head = j;
    u->tail = j;
    u->depth++;
    OCD_HARNESS_WORK_BEGIN();                /* until its store is with the writer (harness.h) */
    pthread_cond_signal(&u->cv);
    pthread_mutex_unlock(&u->mu);
}

void ocd_unfurler_stop(ocd_unfurler *u) {
    if (!u) return;
    pthread_mutex_lock(&u->mu);
    u->stop = 1;
    /* Drop what is still queued: these are best-effort fetches, and stop should
     * not wait behind a slow site. The one in flight finishes on its own. */
    struct uf_job *j = u->head;
    while (j) { struct uf_job *nx = j->next; free(j->url); free(j); j = nx; OCD_HARNESS_WORK_END(); }
    u->head = u->tail = NULL;
    u->depth = 0;
    pthread_cond_broadcast(&u->cv);
    pthread_mutex_unlock(&u->mu);
    if (u->started) pthread_join(u->th, NULL);
    if (u->tls_ok) ocn_tls_client_free(&u->tls);
    pthread_mutex_destroy(&u->mu);
    pthread_cond_destroy(&u->cv);
    free(u);
}
