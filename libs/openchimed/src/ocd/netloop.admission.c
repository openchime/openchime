/* The event loop (netloop.h): who may connect -- the allowed networks, a
 * trusted forwarder's PROXY header and the per-address cap. */

#include "ocd/netloop.priv.h"

__thread ocd_srccount ocd_nl_by_src;

static uint64_t g_net_refused_said;     /* the count when it was last said */

static uint64_t g_net_refused_said_ms;  /* when; 0: never */

/* Count live connections from a peer IP (for the accept throttle).
 *
 * Connections from `src`: a lookup, not a walk. An empty address is nobody's. */
int ocd_nl_conns_from_ip(conn **conns, const char *src) {
    (void)conns;
    return ocd_srccount_get(&ocd_nl_by_src, src);
}

/* Sized at twice the most connections the loop holds, so an increment always
 * finds room (srccount.h). */
void ocd_nl_src_count_add(conn *c) {
    if (c->src_counted || !c->source[0]) return;
    if (ocd_srccount_inc(&ocd_nl_by_src, c->source) > 0) c->src_counted = 1;
}

void ocd_nl_src_count_del(conn *c) {
    if (!c->src_counted) return;
    ocd_srccount_dec(&ocd_nl_by_src, c->source);
    c->src_counted = 0;
}

/* NULL `allowed` is no list: everyone. */
int ocd_nl_network_allowed(const ocd_trusted_proxies *allowed, const struct sockaddr_storage *ss) {
    return !allowed || ocd_trusted_proxies_match(allowed, ss);
}

/* The same for an address as text, as a forwarder's header gives it; one that
 * does not parse is outside any list. */
int ocd_nl_network_allowed_text(const ocd_trusted_proxies *allowed, const char *src) {
    if (!allowed) return 1;
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof ss);
    struct sockaddr_in *v4 = (struct sockaddr_in *)&ss;
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&ss;
    if (inet_pton(AF_INET, src, &v4->sin_addr) == 1) v4->sin_family = AF_INET;
    else if (inet_pton(AF_INET6, src, &v6->sin6_addr) == 1) v6->sin6_family = AF_INET6;
    else return 0;
    return ocd_trusted_proxies_match(allowed, &ss);
}

void ocd_nl_network_refused(const char *src) {
    uint64_t total = __atomic_add_fetch(&ocd_nl_net_refused, 1, __ATOMIC_RELAXED);
    uint64_t now = ocd_nl_now_ms();
    if (g_net_refused_said_ms && now - g_net_refused_said_ms < 60000) return;
    fprintf(stderr, "openchimed: closed %llu connection(s) from outside OPENCHIME_ALLOWED_NETWORKS "
                    "since this was last said; the last from %s\n",
            (unsigned long long)(total - g_net_refused_said), src[0] ? src : "an unknown address");
    g_net_refused_said = total;
    g_net_refused_said_ms = now;
}

/* Whether this daemon listens on 127.0.0.1 only: a development daemon with
 * OPENCHIME_DEV_LOOPBACK on (run by hand, TESTING.md §6), never a deployment. */
int ocd_nl_dev_loopback(void) {
    const ocd_config *cfg = ocd_config_get();
    return cfg->mode == OCD_MODE_DEVELOPMENT && cfg->dev.loopback;
}

/* Close every connection that has not signed in within its time (REQ-191): each
 * holds a slot under the per-address cap and a descriptor, and one that never
 * finishes TLS or never signs in would hold them for as long as its peer liked.
 * HTTP is the I/O thread's, with its own deadline, and a page waiting on the
 * writer is answered when it is done. Once a second is often enough. */
void ocd_nl_close_unauthed(int ep, conn **conns) {
    static __thread uint64_t last;
    uint64_t now = ocd_nl_now_ms();
    if (now - last < 1000) return;
    last = now;
    uint64_t limit = __atomic_load_n(&ocd_nl_unauthed_ms, __ATOMIC_RELAXED);
    if (!limit) limit = OCD_UNAUTHED_MS;
    for (size_t i = 0; i < ocd_nl_nlive; i++) {
        conn *c = ocd_nl_live[i];
        /* A test harness's clock, unsigned in, is the one exception while its
         * advance is answered: it is the advance that made it old. */
        /* So is a web widget's WebSocket once its session is known (widget_ws 2),
         * and an app's Socket Mode connection, signed in by its address. */
        if (c && !c->authed && !c->http && !c->clock_pending && c->widget_ws != 2 && !c->app_ws && now - c->accepted_ms >= limit)
            ocd_nl_conn_close(ep, conns, c->fd);
    }
}
