/* The event loop (netloop.h): presence, typing and a client's sync
 * (REQ-120, ARCH-67). */

#include "ocd/netloop.priv.h"
#include "ocd/harness.h"

static uint32_t presence_rate_ms(void);

static __thread int       g_presence_deferred;   /* some connection owes a broadcast */

/* Test hooks: SYNCs waiting, and the answer to one once every job there is --
 * its connection's, another's, the daemon's own sweeps -- is done and its
 * results delivered: ocd_dbwriter_outstanding counts a result until it is
 * taken from the queue, so neither where a SYNC is read nor after the drain
 * answers ahead of a result still queued. Through ocd_nl_out_append, so it
 * goes after everything already sent or held for that connection. */
int ocd_nl_syncs_pending;

/* The presence-change window (PRESENCE_RATE_MS), or a test's shorter one; 0
 * restores the default. */
uint32_t ocd_nl_presence_rate_ms;

/* Presence broadcasts held past PRESENCE_RATE_MAX, sent once the window
 * allows, carrying the state as it is by then. */
void ocd_nl_flush_deferred_presence(int ep, conn **conns) {
    if (!g_presence_deferred) return;
    g_presence_deferred = 0;
    uint64_t now = ocd_nl_now_ms();
    for (size_t i = 0; i < ocd_nl_nlive; i++) {
        conn *c = ocd_nl_live[i];
        if (!c || !c->presence_deferred) continue;
        if (now - c->presence_rl.start < presence_rate_ms()) { g_presence_deferred = 1; continue; }
        c->presence_rl.start = now;
        c->presence_rl.count = 1;
        c->presence_deferred = 0;
        ocd_nl_broadcast_presence(ep, conns, c->user_id, ocd_nl_presence_of(conns, c->user_id));
    }
}

int ocd_nl_sync_try(conn *c, ocd_dbwriter *dbw) {
    if (!c || !(c->sync_pending || c->clock_pending) || ocd_dbwriter_outstanding(dbw, OCD_DBW_EVERY) != 0) return 0;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    /* And the work off the writer: transfers, previews, pushes, the workers'
     * jobs and the results they hand back (harness.h). */
    if (!ocd_nl_io_settled_harness(c) || ocd_harness_work_count() != 0) return 0;
    if (c->clock_pending) {
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_sync cd = { c->clock_token };
        c->clock_pending = 0;
        if (ocd_nl_syncs_pending > 0) ocd_nl_syncs_pending--;
        if (ocw_encode_clock_advance_done_harness(&w, c->version, &cd) != OCW_OK) return -1;
        if (ocd_nl_out_append(c, buf, w.len) != 0) return -1;
    }
    if (!c->sync_pending) return 0;
#endif
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_sync sd = { c->sync_token };
    c->sync_pending = 0;
    if (ocd_nl_syncs_pending > 0) ocd_nl_syncs_pending--;
    if (ocw_encode_sync_done(&w, c->version, &sd) != OCW_OK) return -1;
    return ocd_nl_out_append(c, buf, w.len);
}

static uint32_t presence_rate_ms(void) {
    uint32_t v = __atomic_load_n(&ocd_nl_presence_rate_ms, __ATOMIC_RELAXED);
    return v ? v : PRESENCE_RATE_MS;
}

ocd_push *ocd_nl_cur_push(void) { return __atomic_load_n(&ocd_nl_push, __ATOMIC_ACQUIRE); }

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)   /* the harness and test builds only */
/* A test harness's barrier (protocol 54), with test hooks on only: off,
 * it is no type this daemon knows, and falls to the refusal below. */
int ocd_nl_frame_harness_sync(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_sync sy;
    if (ocw_decode_sync(&p, &sy) != OCW_OK) return -1;
    if (!c->sync_pending) ocd_nl_syncs_pending++;
    c->sync_pending = 1;
    c->sync_token = sy.token;
    ocd_nl_io_settle_harness(c);
    if (ocd_nl_sync_try(c, dbw) != 0) return -1;
    return FRAME_NEXT;
}
#endif

/* A user's aggregate presence across their connections: online if any is online,
 * away if all connected are away, offline if none are connected. */
uint8_t ocd_nl_presence_of(conn **conns, uint64_t uid) {
    (void)conns;
    uint8_t st = OCW_PRESENCE_OFFLINE;
    for (conn *c = ocd_nl_user_head(uid); c; c = c->u_next) {
        if (c->presence == OCW_PRESENCE_ONLINE) return OCW_PRESENCE_ONLINE;
        st = OCW_PRESENCE_AWAY;
    }
    return st;
}

/* Best-effort append+flush that never closes the connection — so presence fan-out
 * can't recurse into ocd_nl_conn_close (which itself broadcasts presence). A dead
 * connection is reaped on its next epoll event. */
void ocd_nl_presence_send(int ep, conn *c, const uint8_t *buf, size_t len) {
    if (!c) return;
    if (ocd_nl_out_append(c, buf, len) == 0) { ocd_nl_flush_out(c); ocd_nl_update_interest(ep, c); }
}

/* Is this user not to be disturbed right now? BOTH halves of do-not-disturb
 * answer, because a viewer deciding whether to write cares about the fact and
 * not which mechanism produced it (REQ-122):
 *
 *   the PAUSE (REQ-278) — any of their connections carrying a stamp in the
 *   future answers yes; a stamp that has passed answers no without anyone
 *   having to clear it, which is the same rule the database applies on read;
 *
 *   the SCHEDULE (REQ-136) — through oct_notify_quiet, the SHARED evaluator the
 *   push path already decides delivery with. Not re-implemented here: the
 *   daemon decides whether to notify and the client decides whether to show
 *   itself as quiet, and a third copy of the rule would disagree with both in
 *   a way none of the three could see (libs/octext/src/oct/notify.h).
 *
 * The schedule is a per-user fact, so every connection holds the same copy and
 * the first authenticated one answers for all of them. */
int ocd_nl_dnd_of(conn **conns, uint64_t uid) {
    uint64_t now = ocs_clock_wall_ms();
    (void)conns;
    int paused = 0, quiet = 0, seen = 0;
    for (conn *c = ocd_nl_user_head(uid); c; c = c->u_next) {
        if (c->dnd_until_ms > now) paused = 1;
        if (seen) continue;
        seen = 1;
        /* The USER'S clock, never the server's (ARCH-103): a per-weekday window
         * against a UTC day puts a large part of the world's Friday evening on
         * Saturday. 1970-01-01 was a Thursday, hence the +4. */
        long long lmin = (long long)(now / 60000) + c->sc_tz_offset_min;
        int local_min  = (int)(((lmin % 1440) + 1440) % 1440);
        int weekday    = (int)(((lmin / 1440) + 4) % 7);
        if (weekday < 0) weekday += 7;
        int day_present = 0, day_enabled = 0, day_start = 0, day_end = 0;
        for (uint8_t i = 0; i < c->sc_n_days; i++)
            if (c->sc_days[i].weekday == weekday) {
                day_present = 1;
                day_enabled = c->sc_days[i].enabled;
                day_start   = c->sc_days[i].start_min;
                day_end     = c->sc_days[i].end_min;
                break;
            }
        quiet = oct_notify_quiet(c->sc_mode, c->sc_start_min, c->sc_end_min,
                                day_present, day_enabled, day_start, day_end,
                                local_min, weekday);
    }
    return (paused || quiet) ? 1 : 0;
}

void ocd_nl_encode_presence(uint8_t *buf, size_t cap, size_t *outlen, uint64_t uid,
                            uint8_t status, int dnd) {
    ocw_wbuf w; ocw_wbuf_init(&w, buf, cap);
    /* The FACT only, never the instant: a colleague needs to know whether to
     * write, and when you are back is a movement report (REQ-122/278). */
    ocw_presence_update pu = { uid, status, (uint8_t)(dnd ? 1 : 0) };
    ocw_encode_presence_update(&w, OCW_PROTOCOL_VERSION, &pu);
    *outlen = w.len;
}

/* Tell every other authenticated connection that `uid` is now `status`
 * (tenant-wide). The subject's own connections are skipped — a client tracks its
 * own presence locally. */
void ocd_nl_broadcast_presence(int ep, conn **conns, uint64_t uid, uint8_t status) {
    uint8_t buf[32]; size_t len = 0;
    uint8_t dnd = (uint8_t)ocd_nl_dnd_of(conns, uid);
    ocd_nl_encode_presence(buf, sizeof buf, &len, uid, status, dnd);
    /* Record what was said, on every connection this user holds, whatever
     * prompted the announcement. The maintenance tick fires on a DIFFERENCE, so
     * this is the one place that can honestly answer "what do other people
     * currently believe" — updating it at the tick alone would make an ordinary
     * presence change look like a DND change on the next turn. */
    (void)conns;
    for (conn *c = ocd_nl_user_head(uid); c; c = c->u_next) c->dnd_announced = dnd;
    LIVE_EACH(i) {
        conn *c = ocd_nl_live[i];
        if (c && c->authed && c->user_id != uid) ocd_nl_presence_send(ep, c, buf, len);
    }
}

/* Broadcast that a user has gone offline if the just-closed connection was their
 * last one (REQ-120). */
void ocd_nl_presence_offline_if_gone(int ep, conn **conns, uint64_t user_id) {
    if (ocd_nl_presence_of(conns, user_id) == OCW_PRESENCE_OFFLINE)
        ocd_nl_broadcast_presence(ep, conns, user_id, OCW_PRESENCE_OFFLINE);
}

/* `uid`'s presence set from the HTTP API (users.setPresence, API.md §8.4):
 * every connection of theirs, as each would set its own with SET_PRESENCE,
 * then told to everyone else the same way. */
void ocd_nl_presence_set_user(int ep, conn **conns, uint64_t uid, uint8_t status) {
    uint8_t st = status == OCW_PRESENCE_AWAY ? OCW_PRESENCE_AWAY : OCW_PRESENCE_ONLINE;
    for (conn *c = ocd_nl_user_head(uid); c; c = c->u_next) { c->presence = st; c->presence_deferred = 0; }
    ocd_nl_broadcast_presence(ep, conns, uid, ocd_nl_presence_of(conns, uid));
}

int ocd_nl_frame_set_presence(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    ocw_set_presence sp;
    if (ocw_decode_set_presence(&p, &sp) != OCW_OK) return -1;
    /* Only online/away are settable while connected (REQ-120). */
    c->presence = (sp.status == OCW_PRESENCE_AWAY) ? OCW_PRESENCE_AWAY : OCW_PRESENCE_ONLINE;
    if (ocd_nl_win_ok(&c->presence_rl, PRESENCE_RATE_MAX, presence_rate_ms())) {
        c->presence_deferred = 0;
        ocd_nl_broadcast_presence(ep, conns, c->user_id, ocd_nl_presence_of(conns, c->user_id));
    } else {
        c->presence_deferred = 1;
        g_presence_deferred = 1;
    }
    return FRAME_NEXT;
}
