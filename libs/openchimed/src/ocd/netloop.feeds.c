/* The event loop (netloop.h): a channel's RSS and Atom feeds (REQ-403). */

#include "ocd/netloop.priv.h"

#include "ocd/feed_worker.h"

/* The feed worker (feed_worker.h), NULL = none. Published like the unfurler. */
ocd_feed_worker *ocd_nl_feeds;

__thread int      ocd_nl_feeds_taking;      /* a FEEDS_DUE is with the writer */
__thread uint64_t ocd_nl_feeds_last_take;

void ocd_netloop_set_feed_worker(ocd_feed_worker *w) {
    __atomic_store_n(&ocd_nl_feeds, w, __ATOMIC_RELEASE);
}

/* Each turn: once a minute, while the worker has room, the feeds due are asked
 * for (and at once after a feed is added: its first fetch is not a minute off). */
void ocd_nl_feeds_tick(ocd_dbwriter *dbw) {
    ocd_feed_worker *fw = __atomic_load_n(&ocd_nl_feeds, __ATOMIC_ACQUIRE);
    if (!fw || ocd_nl_feeds_taking) return;
    uint64_t now = ocd_nl_now_ms();
    int room = OCD_FEED_INFLIGHT_MAX - ocd_feed_worker_pending(fw);
    if (room <= 0 || (ocd_nl_feeds_last_take && now - ocd_nl_feeds_last_take < 60000)) return;
    ocd_job *j = ocd_job_new(OCD_JOB_FEEDS_DUE, 0);
    if (!j) return;
    j->feed_limit = (uint16_t)room;
    ocd_nl_feeds_taking = 1;
    ocd_nl_feeds_last_take = now;
    ocd_dbwriter_submit(dbw, j);
}

int ocd_nl_frame_channel_feeds(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_LIST_CHANNEL_FEEDS) {
        ocw_list_channel_feeds lf;
        if (ocw_decode_list_channel_feeds(&p, &lf) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_LIST_CHANNEL_FEEDS, c->conn_id))) return -1;
        j->channel_id = lf.channel_id;
    } else {
        ocw_set_channel_feed sf;
        if (ocw_decode_set_channel_feed(&p, &sf) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_SET_CHANNEL_FEED, c->conn_id))) return -1;
        j->channel_id = sf.channel_id;
        j->feed_op = sf.op;
        j->feed_id = sf.feed_id;
        /* One past the cap is kept, so the writer refuses it rather than this cutting it to fit. */
        size_t ul = sf.url.len < OCW_FEED_URL_MAX + 1 ? sf.url.len : OCW_FEED_URL_MAX + 1;
        j->feed_url = strndup((const char *)sf.url.ptr, ul);
        if (sf.url.len && memchr(sf.url.ptr, 0, ul)) { free(j->feed_url); j->feed_url = strdup(""); }
    }
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_channel_feeds(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (r->type == OCD_RES_FEEDS_DUE) {
        ocd_nl_feeds_taking = 0;
        ocd_feed_worker *fw = __atomic_load_n(&ocd_nl_feeds, __ATOMIC_ACQUIRE);
        for (size_t i = 0; fw && i < r->n_feed_due; i++) {
            ocd_feed_due d;
            memset(&d, 0, sizeof d);
            d.feed_id = r->feed_due[i].id;
            snprintf(d.url, sizeof d.url, "%s", r->feed_due[i].url ? r->feed_due[i].url : "");
            snprintf(d.etag, sizeof d.etag, "%s", r->feed_due[i].etag ? r->feed_due[i].etag : "");
            snprintf(d.last_modified, sizeof d.last_modified, "%s", r->feed_due[i].last_modified ? r->feed_due[i].last_modified : "");
            snprintf(d.last_item, sizeof d.last_item, "%s", r->feed_due[i].last_item ? r->feed_due[i].last_item : "");
            ocd_feed_worker_poll(fw, &d);
        }
        return;
    }
    if (r->type == OCD_RES_FEED_ERR) {
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (!c) return;
        ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("feed refused") };
        if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        return;
    }
    ocw_channel_feed_entry e[OCW_MAX_CHANNEL_FEEDS];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_feeds && n < OCW_MAX_CHANNEL_FEEDS; i++, n++) {
        e[n].feed_id = r->feeds[i].id;
        e[n].url = ocw_slice_str(r->feeds[i].url ? r->feeds[i].url : "");
        e[n].title = ocw_slice_str(r->feeds[i].title ? r->feeds[i].title : "");
        e[n].added_by = r->feeds[i].added_by;
        e[n].paused = r->feeds[i].paused;
        e[n].last_ok_ms = r->feeds[i].last_ok_ms;
    }
    ocw_channel_feeds cf = { r->channel_id, n, e };
    if (ocw_encode_channel_feeds(&w, OCW_PROTOCOL_VERSION, &cf) != OCW_OK) return;
    if (r->ch_fanout) {
        /* A change: every member connected, and a feed just added is fetched soon. */
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
        ocd_nl_feeds_last_take = 0;
        return;
    }
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (c) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}
