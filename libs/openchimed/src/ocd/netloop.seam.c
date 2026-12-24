/* The event loop (netloop.h): the test seam, compiled only into the test
 * builds (OC_TEST_SEAMS). */

#include "ocd/netloop.priv.h"
#include "ocd/dlp.h"
#include "ocd/widget.h"
#include "ocd/harness.h"
#include <poll.h>

__thread size_t    ocd_nl_n_tts_out, ocd_nl_cap_tts_out;

/* Per-webhook-token rate limit for the incoming-webhook endpoint (REQ-170). A
 * fixed window keyed by the token, so one noisy integration can't flood a
 * channel. Created in ocd_netloop_run. */
__thread ocd_ratelimit *ocd_nl_webhook_rl;

__thread ocd_ratelimit *ocd_nl_proof_rl;   /* /enroll-proof, per caller */

__thread ocd_ratelimit *ocd_nl_device_rl;

__thread int       ocd_nl_loop_udp = -1;       /* the socket this loop took */

__thread conn **ocd_nl_rec_conns;     /* the loop's connections, for the Recorder's sends */

#ifdef OC_TEST_SEAMS

/* The seam running on this thread, if one is (ocd_netloop_seam_start). */
__thread struct ocd_netloop_test *ocd_nl_seam;

int ocd_nl_seam_ep(void) { return ocd_nl_seam ? ocd_nl_seam->ep : -1; }

static seam_conn *seam_find(const ocd_netloop_test *t, uint64_t id) {
    for (size_t i = 0; t && i < t->nsc; i++)
        if (t->sc[i]->id == id) return t->sc[i];
    return NULL;
}

static int seam_out(seam_conn *s, const uint8_t *buf, size_t n) {
    if (s->out_len + n > s->out_cap) {
        size_t nc = s->out_cap ? s->out_cap : 4096;
        while (nc < s->out_len + n) nc *= 2;
        uint8_t *g = realloc(s->out, nc);
        if (!g) return -1;
        s->out = g; s->out_cap = nc;
    }
    memcpy(s->out + s->out_len, buf, n);
    s->out_len += n;
    return 0;
}

int ocd_nl_seam_capture(conn *c, const uint8_t *buf, size_t n) {
    seam_conn *s = seam_find(ocd_nl_seam, c->conn_id);
    if (!s) return 0;
    if (s->closed) { s->wrote_after_close = 1; return 0; }
    return seam_out(s, buf, n);
}

void ocd_nl_seam_closed(const conn *c) {
    seam_conn *s = seam_find(ocd_nl_seam, c->conn_id);
    if (s) s->closed = 1;
}

static int seam_drain_counter(int fd) {
    uint64_t cnt;
    int any = 0;
    while (fd >= 0 && read(fd, &cnt, sizeof cnt) > 0) any = 1;   /* drain the counter */
    return any;
}

/* An event as the I/O thread makes one (ioloop.c's ev_new): freed by the loop. */
static ocd_io_event *seam_event(const seam_conn *s, ocd_io_kind kind, const uint8_t *data, size_t len) {
    ocd_io_event *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->kind = kind;
    e->conn_id = s->id;
    e->fd = s->fd;
    if (len) {
        e->data = malloc(len);
        if (!e->data) { free(e); return NULL; }
        memcpy(e->data, data, len);
        e->len = len;
    }
    return e;
}

static void seam_post(ocd_netloop_test *t, seam_conn *s, ocd_io_event *e) {
    if (!e) { ocd_nl_conn_close(t->ep, t->conns, s->fd); return; }   /* as the thread's finish() */
    ocd_nl_on_io_event(t->ep, t->conns, t->dbw, e, t->max_per_ip, t->allowed);
}

/* The connection the loop holds for `s`, while it holds one. */
static conn *seam_conn_of(const ocd_netloop_test *t, const seam_conn *s) {
    if (s->closed) return NULL;
    conn *c = t->conns[s->fd];
    return c && c->conn_id == s->id ? c : NULL;
}

/* Every write to a connection whose peer reads reported done, as its I/O thread
 * reports it once the socket has taken it. 1 if any was. */
static int seam_written(ocd_netloop_test *t) {
    int any = 0;
    for (size_t i = 0; i < t->nsc; i++) {
        seam_conn *s = t->sc[i];
        conn *c = seam_conn_of(t, s);
        if (!c || s->held || c->sent_total <= c->written_total) continue;
        ocd_io_event *e = seam_event(s, OCD_IO_WRITTEN, NULL, 0);
        if (e) e->written = c->sent_total;
        seam_post(t, s, e);
        any = 1;
    }
    return any;
}

/* Deliver what is ready: results, transfers, renders, recognized segments,
 * exports, recordings, release notes, and writes reported done -- after each
 * result, as a peer that reads keeps up with what one result sends it. 1 if
 * anything was. */
static int seam_deliver(ocd_netloop_test *t) {
    int any = 0;
    seam_drain_counter(t->evfd);
    ocd_dbres *r;
    while ((r = ocd_dbwriter_next_result(t->dbw)) != NULL) {
        any = 1;
        __atomic_add_fetch(&ocd_nl_stats.results, 1, __ATOMIC_RELAXED);
        if (r->type == OCD_RES_BACKFILL_OK) ocd_nl_backfill_accept(t->ep, t->conns, r);
        else {
            ocd_nl_deliver_result(t->ep, t->conns, t->dbw, r);
            ocd_nl_close_revoked(t->ep, t->conns, r);
            ocd_dbres_free(r);
        }
        (void)seam_written(t);
    }
    /* Every result queued is delivered: a SYNC whose connection has nothing left
     * outstanding is answered, as the loop answers it after its drain. */
    if (ocd_nl_syncs_pending)
        for (size_t i = 0; i < t->nsc; i++) {
            conn *c = seam_conn_of(t, t->sc[i]);
            if (c && (c->sync_pending || c->clock_pending) && (ocd_nl_sync_try(c, t->dbw) != 0 || ocd_nl_flush_out(c) < 0))
                ocd_nl_conn_close(t->ep, t->conns, c->fd);
        }
    /* Forwarded webhooks (hookfwd.h), each waiting one handled as a direct post. */
    {
        ocd_hookfwd *hf = __atomic_load_n(&ocd_nl_hfw, __ATOMIC_ACQUIRE);
        if (hf && seam_drain_counter(ocd_hookfwd_eventfd(hf))) { any = 1; ocd_nl_hfw_drain(t->ep, t->conns, t->dbw); }
    }
    seam_drain_counter(ocd_xferpool_eventfd(ocd_nl_xfers));
    ocd_xfer_job *xj;
    while ((xj = ocd_xferpool_next_result(ocd_nl_xfers)) != NULL) {
        any = 1;
        ocd_nl_deliver_xfer_result(t->ep, t->conns, t->dbw, xj);
        ocd_xfer_job_free(xj);
    }
    /* The workers' results, each when its worker has posted one. */
    if (ocd_nl_stt && seam_drain_counter(ocd_stt_worker_eventfd(ocd_nl_stt))) {
        any = 1;
        ocd_nl_deliver_stt_results(t->ep, t->conns, t->dbw);
    }
    if (ocd_nl_tts && seam_drain_counter(ocd_tts_worker_eventfd(ocd_nl_tts))) {
        any = 1;
        ocd_nl_deliver_tts_results(t->ep, t->conns, t->dbw);
    }
    if (ocd_nl_export && seam_drain_counter(ocd_export_worker_eventfd(ocd_nl_export))) {
        any = 1;
        ocd_nl_deliver_export_results(t->ep, t->conns, t->dbw);
    }
    if (ocd_nl_callrec && seam_drain_counter(ocd_callrec_worker_eventfd(ocd_nl_callrec))) {
        any = 1;
        ocd_nl_deliver_callrec_results(t->dbw);
    }
    if (ocd_nl_dlp && seam_drain_counter(ocd_nl_dlp_fd)) {
        any = 1;
        ocd_nl_dlp_deliver(t->ep, t->conns, t->dbw);
    }
    /* Release notes: the worker set now taken up, as the loop takes it up at the
     * top of a turn, and what it fetched sent to whoever asked. */
    if (ocd_nl_rn_held && seam_drain_counter(ocd_nl_rn_fd)) any = 1;
    ocd_nl_deliver_release_notes(t->ep, t->conns);
    /* In-workspace apps' calls and ends (netloop.apprt.c). */
    if (ocd_nl_apprt_fd >= 0) { ocd_nl_apprt_drain(t->ep, t->conns, t->dbw); }
    return seam_written(t) || any;
}

/* Whether a writer with threads still has work out (counted under test hooks,
 * per connection and for the daemon's own jobs). In the inline mode it never
 * has: what it could do is done. Every other worker here runs on the caller's
 * thread, so nothing else is ever out. */
static int seam_waiting(const ocd_netloop_test *t) {
    if (ocd_dbwriter_seam_is_inline(t->dbw)) return 0;
    if (ocd_dbwriter_outstanding(t->dbw, 0) != 0) return 1;
    for (size_t i = 0; i < t->nsc; i++)
        if (ocd_dbwriter_outstanding(t->dbw, t->sc[i]->id) != 0) return 1;
    return 0;
}

/* Until nothing started is outstanding: the writer's jobs, run here in the
 * inline mode; the transfer pool's, run here; their results, delivered;
 * writes not yet reported (unless held). With a writer that has threads it
 * waits between rounds on the writer's eventfd, which is signalled when a
 * result is queued -- never on a clock. The other workers' jobs wait for the
 * caller (ocd_netloop_seam_work). */
static void seam_settle(ocd_netloop_test *t) {
    for (;;) {
        size_t ran = ocd_dbwriter_seam_run(t->dbw);
        if (!t->hold_transfers) ran += ocd_xferpool_step(ocd_nl_xfers);
        if (seam_deliver(t) || ran) continue;
        if (!seam_waiting(t)) return;
        struct epoll_event ev[4];
        if (epoll_wait(t->ep, ev, 4, -1) < 0 && errno != EINTR) return;
    }
}

static void seam_watch(int ep, int fd) {
    if (fd < 0) return;
    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN; ev.data.fd = fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
}

ocd_netloop_test *ocd_netloop_seam_start(ocd_dbwriter *dbw) {
    const ocd_config *cfg = ocd_config_get();
    if (ocd_nl_seam || !dbw || (!cfg->dev.test_hooks && !ocd_dbwriter_seam_is_inline(dbw))) return NULL;
    ocd_netloop_test *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    ocd_harness_work_reset();               /* an earlier suite's count is not this loop's */
    t->dbw = dbw;
    t->ep = t->evfd = -1;
    t->conns = calloc(NETLOOP_MAX_FD, sizeof *t->conns);
    ocd_nl_enc = malloc(OCW_MAX_FRAME_SIZE);
    ocd_nl_enc_participant = malloc(OCW_MAX_FRAME_SIZE);
    ocd_nl_calls = calloc(MAX_CALLS, sizeof *ocd_nl_calls);
    ocd_nl_pdms = calloc(PDM_MAX, sizeof *ocd_nl_pdms);
    ocd_nl_live = calloc(LIVE_CAP, sizeof *ocd_nl_live);
    ocd_nl_nlive = 0;
    ocd_nl_sched_tick_ms = cfg->sched_tick_ms;
    ocd_nl_last_sched_ms = 0; ocd_nl_sched_more = 0; ocd_nl_next_conn_id = 1;
    ocd_nl_last_maint_ms = 0; ocd_nl_dnd_dirty = 0;
    ocd_nl_tts_waits = NULL; ocd_nl_tts_fresh = NULL;
    ocd_nl_tts_out = NULL; ocd_nl_n_tts_out = ocd_nl_cap_tts_out = 0; ocd_nl_tts_lookup_seq = 0;
    ocd_nl_stt_pend = NULL;
    ocd_nl_export_waits = NULL; ocd_nl_export_fresh = NULL; ocd_nl_export_req_seq = 0;
    ocd_nl_owh_taking = 0; ocd_nl_owh_last_take = 0; ocd_nl_owh_fd = -1;
    ocd_nl_feeds_taking = 0; ocd_nl_feeds_last_take = 0;
    ocd_nl_rn_held = NULL; ocd_nl_rn_fd = -1;
    ocd_nl_callrec_fd = -1;
    ocd_nl_relay = NULL;
    ocd_nl_call_dbw = dbw;
    int ok = t->conns && ocd_nl_enc && ocd_nl_enc_participant && ocd_nl_calls && ocd_nl_pdms && ocd_nl_live &&
             ocd_idmap_init(&ocd_nl_by_id, 2 * NETLOOP_MAX_FD) == 0 &&
             ocd_idmap_init(&ocd_nl_by_user, 2 * NETLOOP_MAX_FD) == 0 &&
             ocd_srccount_init(&ocd_nl_by_src, 2 * NETLOOP_MAX_FD) == 0;
    if (ok) {
        ocd_nl_blobs = ocd_blobstore_open(cfg->blob_dir, NULL);
        ocd_sum_set_blobs(ocd_nl_blobs);   /* a file's text, for its summary (OCW_SUM_FILE) */
        snprintf(ocd_nl_blob_dir, sizeof ocd_nl_blob_dir, "%s", cfg->blob_dir);
        ocd_nl_spol = cfg->storage;
        memset(&ocd_nl_sstat, 0, sizeof ocd_nl_sstat);
        ocd_nl_max_attach = OCW_MAX_ATTACHMENT_SIZE;
        ocd_nl_max_video  = cfg->max_video_size;
        /* The transfer pool without threads: its jobs run as the seam settles. */
        ocd_nl_xfers = ocd_nl_blobs ? ocd_xferpool_start(ocd_nl_blobs, 0) : NULL;
        ok = ocd_nl_xfers != NULL;
    }
    if (ok) {
        ocd_nl_webhook_rl = ocd_ratelimit_new(WEBHOOK_RATE_MAX, WEBHOOK_RATE_WINDOW, 1024);
        ocd_nl_proof_rl = ocd_ratelimit_new(PROOF_RATE_MAX, PROOF_RATE_WINDOW, 256);
        ocd_nl_mcp_fail_rl = ocd_ratelimit_new(MCP_FAIL_MAX, MCP_FAIL_WINDOW, 1024);
        ocd_nl_oa_reg_rl = ocd_ratelimit_new(MCP_FAIL_MAX, MCP_FAIL_WINDOW, 1024);
        ocd_nl_oa_begin_rl = ocd_ratelimit_new(MCP_FAIL_MAX, MCP_FAIL_WINDOW, 1024);
        ocd_nl_devcodes = ocd_devcodes_new();
        ocd_nl_websteps = ocd_websteps_new();
        if (ocd_nl_devcodes) {
            ocd_devcodes_set_ttl(ocd_nl_devcodes, __atomic_load_n(&ocd_nl_device_ttl_ms, __ATOMIC_RELAXED));
            ocd_devcodes_set_interval(ocd_nl_devcodes, __atomic_load_n(&ocd_nl_device_interval_s, __ATOMIC_RELAXED));
        }
        ocd_nl_device_rl = ocd_ratelimit_new(DEVICE_LOOKUPS_MAX, DEVICE_LOOKUPS_WINDOW, 1024);
        /* The admission settings, read once as the loop reads them. */
        t->max_per_ip = cfg->max_conns_per_ip;
        t->send_rate_max = (uint32_t)cfg->send_rate_max;
        t->trusted = ocd_trusted_proxies_parse(cfg->trusted_proxies, NULL, 0);
        t->allowed = cfg->allowed_networks && cfg->allowed_networks[0]
                   ? ocd_trusted_proxies_parse(cfg->allowed_networks, NULL, 0) : NULL;
        if (cfg->mode == OCD_MODE_DEMO && !ocd_nl_demo_limits) {
            ocd_nl_demo_limits = ocd_dl_new();
            t->own_demo_limits = 1;
        }
        ocd_nl_sites_init();
        t->ep = epoll_create1(EPOLL_CLOEXEC);
        t->evfd = ocd_dbwriter_eventfd(dbw);
        ok = t->ep >= 0;
        seam_watch(t->ep, t->evfd);
        /* The workers, as the loop starts them, each without its thread: voice
         * input and read-aloud when an engine is wired and the operator left
         * it on, the export of a video message when it is on and the codecs
         * are here. The caller steps them (ocd_netloop_seam_work). */
        if (ok && ocd_nl_stt_engine && cfg->stt.enabled)
            ocd_nl_stt = ocd_stt_worker_new(ocd_nl_stt_engine, (size_t)OCD_STT_QUEUE, (unsigned)OCD_STT_IDLE_SECS * 1000u);
        if (ok && ocd_nl_tts_engine && cfg->tts.enabled)
            ocd_nl_tts = ocd_tts_worker_new(ocd_nl_tts_engine, ocd_nl_blobs, (size_t)OCD_TTS_QUEUE,
                                      (unsigned)OCD_TTS_IDLE_SECS * 1000u);
        /* Data-loss prevention's workers, stepped (DLP.md). */
        if (ok) ocd_nl_dlp_start(dbw, 0);
        if (ok && ocd_nl_export_codecs && cfg->export_h264.enabled) {
            char tmp_dir[1100];
            snprintf(tmp_dir, sizeof tmp_dir, "%s/export", cfg->data_dir ? cfg->data_dir : ".");
            if (mkdir(tmp_dir, 0700) != 0 && errno != EEXIST)
                fprintf(stderr, "export: cannot make %s: %s\n", tmp_dir, strerror(errno));
            ocd_nl_export = ocd_export_worker_new(ocd_nl_export_codecs, ocd_nl_blobs, tmp_dir, NULL, NULL);
        }
    }
    ocd_nl_relay_ctx = (relay_ctx){ t->ep, t->conns };
    ocd_nl_rec_conns = t->conns; ocd_nl_rec_ep = t->ep;
    /* Call media on the socket set for it (ocd_netloop_set_audio), as the loop
     * takes it; read only when the caller pumps it (ocd_netloop_seam_relay). */
    ocd_nl_loop_udp_port = __atomic_load_n(&ocd_nl_audio_udp_port, __ATOMIC_RELAXED);
    ocd_nl_loop_udp = __atomic_exchange_n(&ocd_nl_audio_udp, -1, __ATOMIC_ACQ_REL);
    if (ok && ocd_nl_loop_udp >= 0) {
        ocd_relay_hooks rh = { ocd_nl_relay_gone, ocd_nl_relay_tcp_send, ocd_nl_relay_record };
        ocd_nl_relay = ocd_relay_open(ocd_nl_loop_udp, &rh, &ocd_nl_relay_ctx);
    }
    ocd_nl_seam = t;
    if (!ok) { ocd_netloop_seam_stop(t); return NULL; }
    /* As the loop starts: the recordings' worker, where calls may be recorded
     * here, and every voice's audition asked for. */
    ocd_nl_callrec_ensure(t->ep, dbw);
    if (ocd_nl_tts) (void)ocd_nl_tts_warm(dbw);
    ocd_nl_apprt_start(t->ep, dbw);
    seam_settle(t);   /* what they asked of the writer, done and delivered before the caller's first call */
    return t;
}

void ocd_netloop_seam_apprt_settle(ocd_netloop_test *t) {
    if (!t || ocd_nl_apprt_fd < 0) return;
    seam_settle(t);
    while (ocd_nl_apprt_pending()) {
        struct pollfd pf = { ocd_nl_apprt_fd, POLLIN, 0 };
        (void)poll(&pf, 1, -1);               /* a worker's call, or its end */
        ocd_nl_live_compact();
        ocd_nl_apprt_drain(t->ep, t->conns, t->dbw);
        seam_settle(t);
    }
    ocd_nl_apprt_quiet();
}

/* A connection made, as accepted: in the table and the indexes, from `src`. */
static seam_conn *seam_add(ocd_netloop_test *t, const char *src) {
    if (t->nsc == t->capsc) {
        size_t nc = t->capsc ? t->capsc * 2 : 16;
        seam_conn **g = realloc(t->sc, nc * sizeof *g);
        if (!g) return NULL;
        t->sc = g; t->capsc = nc;
    }
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) return NULL;
    if (fd >= NETLOOP_MAX_FD) { close(fd); return NULL; }
    seam_conn *s = calloc(1, sizeof *s);
    conn *c = calloc(1, sizeof *c);
    if (!s || !c || ocw_framebuf_init(&s->fb) != 0) { free(s); free(c); close(fd); return NULL; }
    c->fd = fd;
    snprintf(c->source, sizeof c->source, "%s", src ? src : "");
    c->send_rate_max = t->send_rate_max;
    c->conn_id = ocd_nl_next_conn_id++;
    c->accepted_ms = ocd_nl_now_ms();
    c->state = CONN_OPENING;
    if (ocd_nl_index_add(c) != 0) { ocw_framebuf_free(&s->fb); free(s); free(c); close(fd); return NULL; }
    t->conns[fd] = c;
    s->id = c->conn_id;
    s->fd = fd;
    t->sc[t->nsc++] = s;
    return s;
}

/* The handshake done: oc/1, or an HTTP peer. */
static uint64_t seam_opened(ocd_netloop_test *t, seam_conn *s, int http) {
    ocd_io_event *e = seam_event(s, OCD_IO_OPENED, NULL, 0);
    if (e) e->http = http;
    s->http = http;
    seam_post(t, s, e);
    seam_settle(t);
    return s->closed ? 0 : s->id;
}

uint64_t ocd_netloop_seam_open(ocd_netloop_test *t, const char *source) {
    seam_conn *s = t ? seam_add(t, source) : NULL;
    return s ? seam_opened(t, s, 0) : 0;
}

uint64_t ocd_netloop_seam_open_http(ocd_netloop_test *t, const char *source, int plain) {
    if (!t) return 0;
    const char *src = source ? source : "";
    /* As accept_all: only the TLS port is held to the allowed networks; both
     * count against the per-address cap. */
    if (!plain && !ocd_nl_network_allowed_text(t->allowed, src)) { ocd_nl_network_refused(src); return 0; }
    if (t->max_per_ip > 0 && ocd_nl_conns_from_ip(t->conns, src) >= t->max_per_ip) return 0;
    seam_conn *s = seam_add(t, src);
    if (!s) return 0;
    s->plain = plain;
    return seam_opened(t, s, 1);
}

uint64_t ocd_netloop_seam_connect(ocd_netloop_test *t, const char *peer, const uint8_t *prefix, size_t prefix_len) {
    if (!t || !peer) return 0;
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof ss);
    struct sockaddr_in *v4 = (struct sockaddr_in *)&ss;
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&ss;
    if (inet_pton(AF_INET, peer, &v4->sin_addr) == 1) v4->sin_family = AF_INET;
    else if (inet_pton(AF_INET6, peer, &v6->sin6_addr) == 1) v6->sin6_family = AF_INET6;
    else return 0;
    char src[46] = {0};
    ocd_listen_peer_text(&ss, src, sizeof src);
    /* As accept_all: a direct client outside the allowed networks, or over the
     * cap, is closed before anything is spent on it; a forwarder's client once
     * its header is read. */
    int via_proxy = ocd_trusted_proxies_match(t->trusted, &ss);
    if (!via_proxy && !ocd_nl_network_allowed(t->allowed, &ss)) { ocd_nl_network_refused(src); return 0; }
    if (!via_proxy && t->max_per_ip > 0 && ocd_nl_conns_from_ip(t->conns, src) >= t->max_per_ip) return 0;
    seam_conn *s = seam_add(t, src);
    if (!s) return 0;
    /* As the I/O thread: a trusted forwarder's connection begins with its
     * header, and one without (or anything else before TLS) is finished. */
    char named[46] = "";
    long hl = via_proxy ? ocd_proxy_v2_parse(prefix, prefix ? prefix_len : 0, named) : 0;
    if (via_proxy ? hl <= 0 || (size_t)hl != prefix_len : prefix_len != 0) {
        ocd_nl_conn_close(t->ep, t->conns, s->fd);
        return 0;
    }
    if (via_proxy) {
        ocd_io_event *e = seam_event(s, OCD_IO_SOURCE, NULL, 0);
        if (e) memcpy(e->source, named, sizeof e->source);
        seam_post(t, s, e);
        if (s->closed) return 0;
    }
    return seam_opened(t, s, 0);
}

/* An HTTP connection's bytes, as the I/O thread takes them (ioloop.c's
 * http_bytes): gathered until the head is whole, routed against the site --
 * refused at once when no route takes it or its declared body is over the
 * route's limit -- then gathered to the end of the body. A static route, a
 * redirect and every refusal are answered here and the connection finished; a
 * loop route is handed over as the parts the loop dispatches on. */
static void seam_http_answer(ocd_netloop_test *t, seam_conn *s, const char *head, size_t hl,
                             const char *body, size_t blen) {
    s->http_done = 1;
    free(s->hin); s->hin = NULL; s->hlen = s->hcap = 0;
    if (hl) (void)seam_out(s, (const uint8_t *)head, hl);
    if (blen) (void)seam_out(s, (const uint8_t *)body, blen);
    seam_post(t, s, seam_event(s, OCD_IO_CLOSED, NULL, 0));
}

static void seam_http_refuse(ocd_netloop_test *t, seam_conn *s, int status, const char *extra) {
    size_t blen = 0;
    const char *b = status == 302 ? "" : ocd_http_error_body(status, &blen);
    char head[OCD_HTTP_HEAD_MAX];
    size_t hl = ocd_http_head_ex(head, sizeof head, status, "text/plain", blen, extra);
    seam_http_answer(t, s, head, hl, b, blen);
}

static ocd_io_event *seam_req_event(seam_conn *s, const ocd_http_req *req);

/* A streamed body's bytes as they come, as the I/O thread posts them. */
static void seam_stream_bytes(ocd_netloop_test *t, seam_conn *s, const uint8_t *chunk, size_t n) {
    if (n > s->stream_left) n = (size_t)s->stream_left;
    if (!n) return;
    s->stream_left -= n;
    seam_post(t, s, seam_event(s, OCD_IO_BODY, chunk, n));
}

static void seam_http_bytes(ocd_netloop_test *t, seam_conn *s, const uint8_t *chunk, size_t n) {
    if (s->stream_left) { seam_stream_bytes(t, s, chunk, n); return; }
    if (s->http_done) return;
    if (s->route && n > s->need - s->hlen) n = s->need - s->hlen;
    if (s->hlen + n > s->hcap) {
        size_t nc = s->hcap ? s->hcap : 4096;
        while (nc < s->hlen + n) nc *= 2;
        char *g = realloc(s->hin, nc);
        if (!g) { seam_post(t, s, NULL); return; }
        s->hin = g; s->hcap = nc;
    }
    memcpy(s->hin + s->hlen, chunk, n);
    s->hlen += n;
    ocd_http_req req;
    if (!s->route) {
        int pr = ocd_http_parse_head(s->hin, s->hlen, &req);
        if (pr == 0) return;
        if (pr < 0) { seam_http_refuse(t, s, 400, NULL); return; }
        int status = 404;
        const ocd_http_route *rt = ocd_http_route_find(s->plain ? &ocd_nl_health_site : &ocd_nl_tls_site, &req, &status);
        if (!rt) { seam_http_refuse(t, s, status, NULL); return; }
        if (req.content_length > rt->max_body) { seam_http_refuse(t, s, 413, NULL); return; }
        s->route = rt;
        s->need = req.head_len + req.content_length;
        if (!s->plain) ocd_activity_request();     /* as the I/O threads count it (ioloop.c) */
        if (rt->kind == OCD_HTTP_STREAM) {
            req.body = NULL; req.body_len = 0;
            ocd_io_event *e = seam_req_event(s, &req);
            if (e) e->stream_len = req.content_length;
            s->http_done = 1;
            s->stream_left = req.content_length;
            size_t had = s->hlen - req.head_len;
            uint8_t *rest = had ? malloc(had) : NULL;
            if (rest) memcpy(rest, s->hin + req.head_len, had);
            free(s->hin); s->hin = NULL; s->hlen = s->hcap = 0;
            seam_post(t, s, e);
            if (rest) seam_stream_bytes(t, s, rest, had);
            free(rest);
            return;
        }
    }
    if (s->hlen < s->need) return;
    const ocd_http_route *rt = s->route;
    if (ocd_http_parse(s->hin, s->hlen, rt->max_body, &req) != 1) { seam_http_refuse(t, s, 400, NULL); return; }
    if (rt->kind == OCD_HTTP_WS_TEXT) {
        /* The widget's, as the I/O thread upgrades it: only from an allowed
         * site; then OPENED as the widget's, carrying the site. */
        if (!req.origin || req.origin_len >= 256 ||
            !ocd_widget_origin_allowed(ocd_config_get()->widget.origins, req.origin, req.origin_len)) {
            seam_http_refuse(t, s, 403, NULL); return;
        }
        static const char UP[] = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
        (void)seam_out(s, (const uint8_t *)UP, sizeof UP - 1);
        ocd_io_event *e = seam_event(s, OCD_IO_OPENED, (const uint8_t *)req.origin, req.origin_len);
        free(s->hin); s->hin = NULL; s->hlen = s->hcap = 0;
        s->http_done = 1;
        s->http = 0;
        s->ws_text = 1;
        if (e) e->http = 2;
        seam_post(t, s, e);
        return;
    }
    if (rt->kind == OCD_HTTP_WS_APP) {
        /* An app's Socket Mode connection, as the I/O thread upgrades it:
         * OPENED carrying the path, whose ticket the loop redeems. */
        static const char UP[] = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
        (void)seam_out(s, (const uint8_t *)UP, sizeof UP - 1);
        ocd_io_event *e = seam_event(s, OCD_IO_OPENED, (const uint8_t *)req.path, req.path_len < 512 ? req.path_len : 0);
        free(s->hin); s->hin = NULL; s->hlen = s->hcap = 0;
        s->http_done = 1;
        s->http = 0;
        s->ws_text = 1;
        if (e) e->http = 3;
        seam_post(t, s, e);
        return;
    }
    if (rt->kind == OCD_HTTP_WS) { seam_http_refuse(t, s, 400, NULL); return; }   /* no WebSocket here */
    if (rt->kind == OCD_HTTP_STATIC) {
        ocd_http_static_pick p;
        ocd_http_static_choose(rt, &req, &p);
        char head[OCD_HTTP_HEAD_MAX];
        size_t hl = ocd_http_static_head(head, sizeof head, rt, &p);
        seam_http_answer(t, s, head, hl, p.body, p.len);
        return;
    }
    if (rt->kind == OCD_HTTP_REDIRECT) {
        char loc[OCD_HTTP_HEAD_MAX / 2];
        snprintf(loc, sizeof loc, "Location: %s\r\nCache-Control: no-store\r\n", rt->body);
        seam_http_refuse(t, s, 302, loc);
        return;
    }
    s->http_done = 1;
    ocd_io_event *e = seam_req_event(s, &req);
    free(s->hin); s->hin = NULL; s->hlen = s->hcap = 0;
    seam_post(t, s, e);
}

static ocd_io_event *seam_req_event(seam_conn *s, const ocd_http_req *rq) {
    const ocd_http_req req = *rq;
    size_t len = req.method_len + req.path_len + req.body_len + req.host_len + req.origin_len +
                 req.authorization_len + req.mcp_version_len + req.mcp_method_len + req.mcp_name_len + req.idem_key_len;
    ocd_io_event *e = seam_event(s, OCD_IO_HTTP_REQ, NULL, 0);
    if (e && len && !(e->data = malloc(len))) { free(e); e = NULL; }
    if (e) {
        uint8_t *o = e->data;
        /* The mail webhook's two headers are not carried here: the seam has
         * none, so Idempotency-Key follows the MCP ones directly. */
        const char *parts[10] = { req.method, req.path, req.body, req.host, req.origin, req.authorization,
                                  req.mcp_version, req.mcp_method, req.mcp_name, req.idem_key };
        size_t lens[10] = { req.method_len, req.path_len, req.body_len, req.host_len, req.origin_len,
                            req.authorization_len, req.mcp_version_len, req.mcp_method_len, req.mcp_name_len,
                            req.idem_key_len };
        for (int i = 0; i < 10; i++) if (lens[i]) { memcpy(o, parts[i], lens[i]); o += lens[i]; }
        e->len = len;
        e->method_len = req.method_len; e->path_len = req.path_len; e->body_len = req.body_len;
        e->host_len = req.host_len; e->origin_len = req.origin_len;
        e->auth_len = req.authorization_len; e->mcpv_len = req.mcp_version_len;
        e->mcpm_len = req.mcp_method_len; e->mcpn_len = req.mcp_name_len;
        e->idem_len = req.idem_key_len;
        e->is_json = req.is_json; e->is_form = req.is_form;
    }
    return e;
}

int ocd_netloop_seam_feed_to(ocd_netloop_test *t, uint64_t id, const uint8_t *data, size_t len) {
    seam_conn *s = seam_find(t, id);
    if (!s || s->closed) return 0;
    ocd_nl_live_compact();   /* between turns, as the loop does */
    ocd_nl_rn_sync(t->ep);   /* a release-notes worker set since, taken up as a turn begins */
    while (len && !s->closed) {
        size_t n = len < OCW_READ_CHUNK ? len : OCW_READ_CHUNK;
        if (s->http) { seam_http_bytes(t, s, data, n); data += n; len -= n; seam_settle(t); continue; }
        if (s->ws_text) {                       /* the widget's: one message a feed */
            seam_post(t, s, seam_event(s, OCD_IO_FRAME, data, len));
            len = 0;
            seam_settle(t);
            continue;
        }
        if (ocw_framebuf_push(&s->fb, data, n) != 0) { ocd_nl_conn_close(t->ep, t->conns, s->fd); break; }
        data += n; len -= n;
        const uint8_t *frame; size_t flen; int r = 0;
        while (!s->closed && (r = ocw_framebuf_next(&s->fb, &frame, &flen)) == 1) {
            seam_post(t, s, seam_event(s, OCD_IO_FRAME, frame, flen));
            seam_settle(t);
        }
        if (!s->closed && r < 0) ocd_nl_conn_close(t->ep, t->conns, s->fd);   /* as the thread's finish() */
    }
    seam_settle(t);
    return !s->closed;
}

int ocd_netloop_seam_feed(ocd_netloop_test *t, const uint8_t *data, size_t len) {
    return t && t->nsc ? ocd_netloop_seam_feed_to(t, t->sc[0]->id, data, len) : 0;
}

const uint8_t *ocd_netloop_seam_output_of(const ocd_netloop_test *t, uint64_t id, size_t *len) {
    const seam_conn *s = seam_find(t, id);
    *len = s ? s->out_len : 0;
    return s ? s->out : NULL;
}

const uint8_t *ocd_netloop_seam_output(const ocd_netloop_test *t, size_t *len) {
    return ocd_netloop_seam_output_of(t, t && t->nsc ? t->sc[0]->id : 0, len);
}

void ocd_netloop_seam_take_of(ocd_netloop_test *t, uint64_t id) {
    seam_conn *s = seam_find(t, id);
    if (s) s->out_len = 0;
}

void ocd_netloop_seam_take(ocd_netloop_test *t) {
    if (t && t->nsc) ocd_netloop_seam_take_of(t, t->sc[0]->id);
}

int ocd_netloop_seam_is_open(const ocd_netloop_test *t, uint64_t id) {
    const seam_conn *s = seam_find(t, id);
    return s && !s->closed;
}

int ocd_netloop_seam_wrote_after_close(const ocd_netloop_test *t) {
    for (size_t i = 0; t && i < t->nsc; i++)
        if (t->sc[i]->wrote_after_close) return 1;
    return 0;
}

void ocd_netloop_seam_hangup(ocd_netloop_test *t, uint64_t id) {
    seam_conn *s = seam_find(t, id);
    if (!s || s->closed) return;
    seam_post(t, s, seam_event(s, OCD_IO_CLOSED, NULL, 0));   /* as the thread reports the peer gone */
    seam_settle(t);
}

void ocd_netloop_seam_hold_written(ocd_netloop_test *t, uint64_t id, int on) {
    seam_conn *s = seam_find(t, id);
    if (!s) return;
    s->held = on;
    if (!on) seam_settle(t);
}

void ocd_netloop_seam_hold_transfers(ocd_netloop_test *t, int on) {
    if (!t) return;
    t->hold_transfers = on;
    if (!on) seam_settle(t);
}

void ocd_netloop_seam_pump(ocd_netloop_test *t) {
    if (!t) return;
    ocd_nl_live_compact();
    seam_settle(t);
}

void ocd_netloop_seam_tick(ocd_netloop_test *t) {
    if (!t) return;
    ocd_nl_live_compact();
    seam_settle(t);
    uint64_t last_sweep = 0;   /* the relay's sweep too, whatever the last one was */
    ocd_nl_loop_sweeps(t->ep, t->conns, t->dbw, &last_sweep);
    seam_settle(t);
}

void ocd_netloop_seam_relay_traffic(ocd_netloop_test *t, ocd_relay_traffic *out) {
    (void)t;
    ocd_relay_traffic_of(ocd_nl_relay, out);
}

size_t ocd_netloop_seam_relay(ocd_netloop_test *t) {
    if (!t || !ocd_nl_relay) return 0;
    uint64_t before = ocd_relay_received(ocd_nl_relay);
    ocd_nl_live_compact();
    while (ocd_relay_on_readable(ocd_nl_relay, RELAY_BUDGET)) { /* until the socket is empty */ }
    seam_settle(t);
    return (size_t)(ocd_relay_received(ocd_nl_relay) - before);
}

size_t ocd_netloop_seam_work(ocd_netloop_test *t) {
    if (!t) return 0;
    size_t total = 0;
    ocd_nl_live_compact();
    seam_settle(t);
    for (;;) {
        uint64_t now = ocs_clock_mono_ms();
        size_t n = 0;
        if (ocd_nl_tts) n += ocd_tts_worker_step(ocd_nl_tts, now);
        if (ocd_nl_stt) n += ocd_stt_worker_step(ocd_nl_stt, now);
        if (ocd_nl_export) n += ocd_export_worker_step(ocd_nl_export, now);
        if (ocd_nl_callrec) n += ocd_callrec_worker_step(ocd_nl_callrec, now);
        n += ocd_nl_dlp_step();
        seam_settle(t);
        if (!n) return total;
        total += n;
    }
}

int ocd_netloop_seam_dlp_queued(ocd_netloop_test *t) {
    (void)t;
    return ocd_nl_dlp ? ocd_dlp_pending(ocd_nl_dlp) : 0;
}

void ocd_netloop_seam_stop(ocd_netloop_test *t) {
    if (!t) return;
    for (size_t i = 0; i < t->nsc; i++) {
        conn *c = seam_conn_of(t, t->sc[i]);
        if (c) ocd_nl_conn_close(t->ep, t->conns, c->fd);
    }
    ocd_nl_dlp_stop(t->ep, t->conns, t->dbw);   /* what waits for a content check, refused */
    if (t->ep >= 0) seam_settle(t);   /* what their jobs still owe, delivered to nobody */
    for (int fd = 0; t->conns && fd < NETLOOP_MAX_FD; fd++)
        if (t->conns[fd]) ocd_nl_conn_close(t->ep, t->conns, fd);
    ocd_stt_worker_stop(ocd_nl_stt); ocd_nl_stt = NULL;
    for (stt_pend *x = ocd_nl_stt_pend, *next; x; x = next) { next = x->next; ocd_nl_stt_free(x); }
    ocd_nl_stt_pend = NULL;
    if (t->ep >= 0) ocd_nl_rn_leave(t->ep);
    ocd_export_worker_stop(ocd_nl_export); ocd_nl_export = NULL;
    if (t->ep >= 0) ocd_nl_apprt_stop(t->ep);
    /* Before the store they write to, like the transfer pool. */
    ocd_callrec_worker_stop(ocd_nl_callrec); ocd_nl_callrec = NULL; ocd_nl_callrec_fd = -1;
    ocd_tts_worker_stop(ocd_nl_tts); ocd_nl_tts = NULL;
    ocd_xferpool_stop(ocd_nl_xfers); ocd_nl_xfers = NULL;
    ocd_sum_set_blobs(NULL);
    ocd_blobstore_close(ocd_nl_blobs); ocd_nl_blobs = NULL;
    ocd_ratelimit_free(ocd_nl_webhook_rl); ocd_nl_webhook_rl = NULL;
    ocd_ratelimit_free(ocd_nl_proof_rl); ocd_nl_proof_rl = NULL;
    ocd_ratelimit_free(ocd_nl_mcp_fail_rl); ocd_nl_mcp_fail_rl = NULL;
    ocd_ratelimit_free(ocd_nl_oa_reg_rl); ocd_nl_oa_reg_rl = NULL;
    ocd_ratelimit_free(ocd_nl_oa_begin_rl); ocd_nl_oa_begin_rl = NULL;
    ocd_ratelimit_free(ocd_nl_device_rl); ocd_nl_device_rl = NULL;
    ocd_devcodes_free(ocd_nl_devcodes); ocd_nl_devcodes = NULL;
    ocd_websteps_free(ocd_nl_websteps); ocd_nl_websteps = NULL;
    ocd_nl_oa_fetches_wait();
    free(ocd_nl_mcp_toks); ocd_nl_mcp_toks = NULL; ocd_nl_mcp_ntoks = 0;
    ocd_nl_webapi_reset();
    for (export_wait *wt = ocd_nl_export_waits, *next; wt; wt = next) { next = wt->next; free(wt); }
    ocd_nl_export_waits = NULL;
    for (export_fresh *f = ocd_nl_export_fresh, *next; f; f = next) { next = f->next; free(f); }
    ocd_nl_export_fresh = NULL;
    for (owh_wait *x = ocd_nl_owh_waits, *next; x; x = next) { next = x->next; ocd_nl_owh_wait_free(x); }
    ocd_nl_owh_waits = NULL;
    for (tts_wait *wt = ocd_nl_tts_waits, *next; wt; wt = next) { next = wt->next; free(wt); }
    ocd_nl_tts_waits = NULL;
    for (tts_fresh *f = ocd_nl_tts_fresh, *next; f; f = next) { next = f->next; free(f); }
    ocd_nl_tts_fresh = NULL;
    free(ocd_nl_tts_out); ocd_nl_tts_out = NULL; ocd_nl_n_tts_out = ocd_nl_cap_tts_out = 0;
    ocd_relay_close(ocd_nl_relay); ocd_nl_relay = NULL;
    if (ocd_nl_loop_udp >= 0) {   /* give the socket back, unless another was set meanwhile */
        int none = -1;
        __atomic_compare_exchange_n(&ocd_nl_audio_udp, &none, ocd_nl_loop_udp, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        ocd_nl_loop_udp = -1;
    }
    ocd_trusted_proxies_free(t->trusted);
    ocd_trusted_proxies_free(t->allowed);
    if (t->own_demo_limits) { ocd_dl_free(ocd_nl_demo_limits); ocd_nl_demo_limits = NULL; }
    if (t->ep >= 0) close(t->ep);
    for (size_t i = 0; i < t->nsc; i++) {
        seam_conn *s = t->sc[i];
        close(s->fd);
        ocw_framebuf_free(&s->fb);
        free(s->hin);
        free(s->out);
        free(s);
    }
    free(t->sc);
    if (t->conns) ocd_nl_loop_state_free(t->conns);
    else { free(ocd_nl_enc); free(ocd_nl_enc_participant); free(ocd_nl_calls); free(ocd_nl_pdms);
           ocd_nl_enc = ocd_nl_enc_participant = NULL; ocd_nl_calls = NULL; ocd_nl_pdms = NULL; }
    free(ocd_nl_live); ocd_nl_live = NULL; ocd_nl_nlive = 0;
    ocd_idmap_free(&ocd_nl_by_id);
    ocd_idmap_free(&ocd_nl_by_user);
    ocd_srccount_free(&ocd_nl_by_src);
    ocd_nl_rec_conns = NULL; ocd_nl_call_dbw = NULL;
    free(t);
    ocd_nl_seam = NULL;
}

#endif /* OC_TEST_SEAMS */
