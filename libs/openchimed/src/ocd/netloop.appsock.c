/* The event loop (netloop.h): apps' Socket Mode connections (appsocket.h,
 * docs/details/APPS.md §5.3) -- the address apps.connections.open hands out,
 * hello, envelopes from the install's queue, their acknowledgements and the
 * ones never acknowledged, and disconnect when an install ends. */

#include "ocd/netloop.priv.h"
#include "ocd/appsocket.h"

static __thread ocd_appsock *g_as;
static __thread uint64_t     g_last_take;
/* Outcomes found where no writer is at hand (a connection closing), sent on
 * the next tick. */
static __thread ocd_appsock_done *g_lost;
static __thread size_t            g_nlost, g_caplost;

static ocd_appsock *as(void) {
    if (!g_as) g_as = ocd_appsock_new();
    return g_as;
}

/* One message to the app: one JSON object, one text frame. */
static void as_send(conn *c, ocd_mcp_buf *b) {
    if (c && b->p && !b->failed) {
        ocd_nl_out_append(c, (const uint8_t *)b->p, b->len);
        ocd_nl_out_append(c, (const uint8_t *)"\n", 1);
        ocd_nl_flush_out(c);
    }
    ocd_mcp_buf_free(b);
}

static void as_done(int ep, conn **conns, ocd_dbwriter *dbw, const ocd_appsock_done *d) {
    if (d->delivery & OCD_APPSOCK_RUN_BIT) {         /* a command's or shortcut's, not the queue's */
        ocd_nl_app_run_answered(ep, conns, dbw, d->delivery & ~OCD_APPSOCK_RUN_BIT, d->ok, d->reason, d->payload);
        return;
    }
    free(d->payload);
    ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_DONE, 0);
    if (!j) return;
    j->owh_delivery = d->delivery;
    j->owh_app = 1;
    j->owh_ok = (uint8_t)(d->ok ? 1 : 0);
    j->owh_reason = strdup(d->reason);
    ocd_dbwriter_submit(dbw, j);
}

static void as_take(ocd_dbwriter *dbw, uint64_t install, int all) {
    unsigned room = ocd_appsock_room(as(), install);
    if (!room || ocd_appsock_taking(as(), install)) return;
    ocd_job *j = ocd_job_new(OCD_JOB_APP_SOCK_TAKE, 0);
    if (!j) return;
    j->app_install_id = install;
    j->owh_limit = (uint16_t)room;
    j->app_on = (uint8_t)(all ? 1 : 0);
    ocd_appsock_set_taking(as(), install, 1);
    ocd_dbwriter_submit(dbw, j);
}

int ocd_nl_appsock_url(const char *base, uint64_t install, ocd_mcp_buf *b) {
    char ticket[OCD_APPSOCK_TICKET_LEN + 1];
    if (!base || strncmp(base, "https://", 8) != 0 || ocd_appsock_ticket(as(), install, ocd_nl_wall_ms(), ticket) != 0)
        return -1;
    char url[400];
    snprintf(url, sizeof url, "wss://%s%s?ticket=%s", base + 8, OCD_APPSOCK_PATH, ticket);
    ocd_webapi_open(b);
    ocd_mcp_put(b, ",\"url\":");
    ocd_mcp_put_str(b, url, strlen(url));
    ocd_webapi_close(b);
    return b->failed ? -1 : 0;
}

void ocd_nl_appsock_opened(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, const uint8_t *path, size_t n) {
    ocd_mcp_buf b = { 0 };
    uint64_t install = ocd_appsock_redeem(as(), (const char *)path, n, ocd_nl_wall_ms());
    int first = 0;
    if (!install || ocd_appsock_attach(as(), c->conn_id, install, &first) != 0) {
        /* An address used, late or made up; or an app at its limit. */
        ocd_appsock_disconnect(install ? "too_many_connections" : "link_disabled", &b);
        as_send(c, &b);
        c->app_ws = 0;
        ocd_nl_conn_close(ep, conns, c->fd);
        return;
    }
    if (!c->busy) { c->busy = 1; ocd_activity_begin(OCD_BUSY_SESSIONS); }
    ocd_appsock_hello(as(), install, &b);
    as_send(c, &b);
    /* Its first connection takes all that waited; another shares what comes. */
    as_take(dbw, install, first);
}

int ocd_nl_appsock_frame(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, const uint8_t *data, size_t len) {
    ocd_appsock_done d;
    int r = ocd_appsock_message(as(), c->conn_id, (const char *)data, len, &d);
    if (r == 1) {
        as_done(ep, conns, dbw, &d);
        as_take(dbw, ocd_appsock_install_of(as(), c->conn_id), 0);
    }
    return 0;   /* anything else an app says is not ours to answer */
}

void ocd_nl_appsock_closed(conn *c) {
    ocd_appsock_done d[OCD_APPSOCK_INFLIGHT];
    size_t n = ocd_appsock_detach(as(), c->conn_id, d, OCD_APPSOCK_INFLIGHT);
    c->app_ws = 0;
    if (!n) return;
    if (g_nlost + n > g_caplost) {
        size_t nc = g_caplost ? g_caplost : 64;
        while (nc < g_nlost + n) nc *= 2;
        ocd_appsock_done *g = realloc(g_lost, nc * sizeof *g);
        if (!g) return;              /* their lease runs out: taken again later */
        g_lost = g; g_caplost = nc;
    }
    memcpy(g_lost + g_nlost, d, n * sizeof *d);
    g_nlost += n;
}

void ocd_nl_appsock_end(int ep, conn **conns, uint64_t install, const char *reason) {
    uint64_t ids[OCD_APPSOCK_PER_APP];
    size_t n = ocd_appsock_conns_of(as(), install, ids, OCD_APPSOCK_PER_APP);
    for (size_t i = 0; i < n; i++) {
        conn *c = ocd_nl_find_by_id(conns, ids[i]);
        if (!c) continue;
        ocd_mcp_buf b = { 0 };
        ocd_appsock_disconnect(reason, &b);
        as_send(c, &b);
        ocd_nl_conn_close(ep, conns, c->fd);
    }
}

void ocd_nl_appsock_tick(int ep, conn **conns, ocd_dbwriter *dbw) {
    if (!g_as) return;
    for (size_t i = 0; i < g_nlost; i++) as_done(ep, conns, dbw, &g_lost[i]);
    g_nlost = 0;
    uint64_t now = ocd_nl_wall_ms();
    ocd_appsock_done d[64];
    size_t n;
    while ((n = ocd_appsock_expired(g_as, now, d, 64)) > 0)
        for (size_t i = 0; i < n; i++) as_done(ep, conns, dbw, &d[i]);
    if (now - g_last_take < 1000) return;
    g_last_take = now;
    uint64_t inst[256];
    size_t k = ocd_appsock_installs(g_as, inst, 256);
    for (size_t i = 0; i < k; i++) as_take(dbw, inst[i], 0);
}

void ocd_nl_result_app_sock_due(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    uint64_t install = r->app_install_id;
    ocd_appsock_set_taking(as(), install, 0);
    uint64_t now = ocd_nl_wall_ms();
    for (size_t i = 0; i < r->n_owh_due; i++) {
        const ocd_outwh_due *e = &r->owh_due[i];
        uint64_t cid = ocd_appsock_pick(as(), install);
        conn *c = cid ? ocd_nl_find_by_id(conns, cid) : NULL;
        ocd_mcp_buf b = { 0 };
        if (!c || ocd_appsock_envelope(as(), cid, e->id, "events_api", e->payload, 0, e->attempts,
                                       e->last_reason, now, &b) != 0) {
            /* Gone meanwhile: back to the queue, for the next connection. */
            ocd_mcp_buf_free(&b);
            ocd_appsock_done lost = { e->id, cid, 0, "connection_closed", NULL };
            as_done(ep, conns, dbw, &lost);
            continue;
        }
        as_send(c, &b);
    }
}

int ocd_nl_appsock_run(int ep, conn **conns, uint64_t install, uint64_t tag, const char *type, const char *payload, int accepts) {
    (void)ep;
    uint64_t cid = ocd_appsock_pick(as(), install);
    conn *c = cid ? ocd_nl_find_by_id(conns, cid) : NULL;
    if (!c) return -1;
    ocd_mcp_buf b = { 0 };
    if (ocd_appsock_envelope(as(), cid, tag | OCD_APPSOCK_RUN_BIT, type, payload, accepts, 0, "", ocd_nl_wall_ms(), &b) != 0) {
        ocd_mcp_buf_free(&b);
        return -1;
    }
    as_send(c, &b);
    return 0;
}
