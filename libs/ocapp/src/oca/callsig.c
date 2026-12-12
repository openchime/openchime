/* Call signaling and media keys — see callsig.h and docs/details/CALLS.md §5. */

#include "oca/callsig.h"

#include "ocx/hpke.h"
#include "oca/model.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void oca_callsig_init(oca_callsig *cs) {
    memset(cs, 0, sizeof *cs);
    ocs_mutex_init(&cs->mu);
    ocs_mutex_init(&cs->tq_mu);
}

void oca_callsig_destroy(oca_callsig *cs) {
    ocx_e2e_wipe(cs->sk, sizeof cs->sk);
    ocs_mutex_destroy(&cs->mu);
    ocs_mutex_destroy(&cs->tq_mu);
}

/* The engine's way onto the connection: queue one packet, dropping the oldest
 * when full, and wake the connection thread to write it. Any thread; never
 * blocks on the connection. The wake is called under the queue's lock, so one
 * cleared by oca_callsig_set_wake is never called after. */
static int tcp_enqueue(void *sctx, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len) {
    oca_callsig *cs = sctx;
    if (len > OCA_CALLSIG_TCPMAX) return -1;
    ocs_mutex_lock(&cs->tq_mu);
    if (cs->tq_n == OCA_CALLSIG_TCPQ) { cs->tq_head = (cs->tq_head + 1) % OCA_CALLSIG_TCPQ; cs->tq_n--; }
    int k = (cs->tq_head + cs->tq_n) % OCA_CALLSIG_TCPQ;
    cs->tq[k].seq = seq;
    cs->tq[k].stream = stream;
    cs->tq[k].len = (uint16_t)len;
    if (len) memcpy(cs->tq[k].ct, ct, len);
    cs->tq_n++;
    if (cs->wake) cs->wake(cs->wake_ctx);
    ocs_mutex_unlock(&cs->tq_mu);
    return 0;
}

void oca_callsig_set_wake(oca_callsig *cs, void (*wake)(void *wctx), void *wctx) {
    ocs_mutex_lock(&cs->tq_mu);
    cs->wake = wake;
    cs->wake_ctx = wctx;
    ocs_mutex_unlock(&cs->tq_mu);
}

int oca_callsig_pump(oca_callsig *cs, oca_callsig_write write, void *wctx) {
    for (;;) {
        uint8_t ct[OCA_CALLSIG_TCPMAX];
        uint16_t seq, len;
        uint8_t stream;
        ocs_mutex_lock(&cs->tq_mu);
        if (!cs->tq_n) { ocs_mutex_unlock(&cs->tq_mu); break; }
        seq = cs->tq[cs->tq_head].seq;
        stream = cs->tq[cs->tq_head].stream;
        len = cs->tq[cs->tq_head].len;
        memcpy(ct, cs->tq[cs->tq_head].ct, len);
        cs->tq_head = (cs->tq_head + 1) % OCA_CALLSIG_TCPQ;
        cs->tq_n--;
        ocs_mutex_unlock(&cs->tq_mu);
        uint8_t buf[OCA_CALLSIG_TCPMAX + 32];
        ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_call_media_pkt m = { 0, seq, { ct, len }, stream };
        if (ocw_encode_call_media_up(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) write(wctx, buf, w.len);
    }
    return 0;
}

void oca_callsig_set_media(oca_callsig *cs, const occ_call_media *media, void *ctx) {
    ocs_mutex_lock(&cs->mu);
    cs->media = media;
    cs->mctx = ctx;
    ocs_mutex_unlock(&cs->mu);
}

void oca_callsig_info(uint64_t call_id, uint32_t epoch, uint64_t sender, uint64_t recipient,
                     uint8_t out[OCA_CALLSIG_INFO_LEN]) {
    static const char label[] = "OpenChime call key v1";   /* 21 bytes, no NUL */
    size_t n = 0;
    memcpy(out, label, sizeof label - 1); n += sizeof label - 1;
    for (int i = 0; i < 8; i++) out[n++] = (uint8_t)(call_id >> (56 - 8 * i));
    for (int i = 0; i < 4; i++) out[n++] = (uint8_t)(epoch >> (24 - 8 * i));
    for (int i = 0; i < 8; i++) out[n++] = (uint8_t)(sender >> (56 - 8 * i));
    for (int i = 0; i < 8; i++) out[n++] = (uint8_t)(recipient >> (56 - 8 * i));
}

/* --- events for the model --------------------------------------------------- */

/* `cam_back`: on a JOINED that got back in, the camera comes back on (op 1). */
static void push_view(oca_queue *to_ui, int type, const oca_callsig *cs, uint64_t starter, uint64_t started,
                      int cam_back) {
    oca_ev *e = oca_ev_new(type);
    if (!e) return;
    e->call_id = cs->call_id;
    e->op = (uint8_t)(cam_back ? 1 : 0);
    if (!(e->call = calloc(1, sizeof *e->call))) { oca_ev_free(e); return; }
    oca_call_view *v = e->call;
    v->call_id = cs->call_id;
    v->starter = starter;
    v->started_at = started;
    v->epoch = cs->epoch;
    v->my_slot = cs->slot;
    v->n_parts = cs->n;
    for (uint16_t i = 0; i < cs->n; i++) {
        v->parts[i] = cs->parts[i].user_id;
        v->slots[i] = cs->parts[i].slot;
        v->away[i] = (cs->parts[i].flags & OCW_CALL_PART_AWAY) != 0;
        v->camera[i] = (cs->parts[i].flags & OCW_CALL_PART_CAMERA) != 0;
        v->recorder[i] = (cs->parts[i].flags & OCW_CALL_PART_RECORDER) != 0;
    }
    oca_queue_push(to_ui, e);
}

static void push_left(oca_queue *to_ui, uint64_t call_id) {
    oca_ev *e = oca_ev_new(OCA_EV_CALL_LEFT);
    if (!e) return;
    e->call_id = call_id;
    oca_queue_push(to_ui, e);
}

/* --- keys ------------------------------------------------------------------- */

/* A new epoch: make this device's key for it, hand it to the engine, and seal a
 * copy to every other participant's device key in one CALL_KEY (CALLS.md §5.3). */
static void rekey(oca_callsig *cs, oca_callsig_write write, void *wctx) {
    uint8_t key[OCC_CALL_KEY_LEN];
    if (ocx_e2e_random(key, sizeof key) != 0) return;
    ocs_mutex_lock(&cs->mu);
    if (cs->media && cs->media->tx_key) cs->media->tx_key(cs->mctx, cs->epoch, cs->slot, key);
    ocs_mutex_unlock(&cs->mu);

    uint8_t sealed[OCW_MAX_CALL_PARTICIPANTS][OCW_CALL_SEALED_LEN];
    ocw_call_key_entry ents[OCW_MAX_CALL_PARTICIPANTS];
    uint16_t ne = 0;
    for (uint16_t i = 0; i < cs->n; i++) {
        const ocw_call_part *pt = &cs->parts[i];
        if (pt->slot == cs->slot) continue;          /* not to ourselves */
        uint8_t info[OCA_CALLSIG_INFO_LEN];
        oca_callsig_info(cs->call_id, cs->epoch, cs->self_user, pt->user_id, info);
        uint8_t *s = sealed[ne];
        if (ocx_hpke_seal_auth(pt->device_key, cs->sk, info, sizeof info, NULL, 0,
                              key, sizeof key, s, s + OCX_X25519_LEN) != 0) continue;
        ents[ne].recipient = pt->user_id;
        ents[ne].sealed = (ocw_slice){ s, OCW_CALL_SEALED_LEN };
        ne++;
    }
    ocx_e2e_wipe(key, sizeof key);
    if (ne) {
        uint8_t buf[OCW_MAX_CALL_PARTICIPANTS * (OCW_CALL_SEALED_LEN + 16) + 64];
        ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_call_key ck = { cs->call_id, cs->epoch, ne, ents };
        if (ocw_encode_call_key(&w, OCW_PROTOCOL_VERSION, &ck) == OCW_OK) write(wctx, buf, w.len);
    }
    ocx_e2e_wipe(sealed, sizeof sealed);
}

static void media_roster(oca_callsig *cs) {
    ocs_mutex_lock(&cs->mu);
    if (cs->media && cs->media->roster) cs->media->roster(cs->mctx, cs->epoch, cs->parts, cs->n);
    ocs_mutex_unlock(&cs->mu);
}

static void media_stop(oca_callsig *cs) {
    ocs_mutex_lock(&cs->mu);
    if (cs->media && cs->media->stop) cs->media->stop(cs->mctx);
    ocs_mutex_unlock(&cs->mu);
}

/* The share this device shows (REQ-161): the viewer's choice while that
 * person shares, else whoever began sharing last who is not this device; 0 for
 * none. A change tells the engine, which starts the new share from a keyframe,
 * and the relay, which then sends this device that share alone. The engine is
 * also told whether this device is among the sharers: its own share goes out
 * only once it is. */
static void watch_update(oca_callsig *cs, oca_callsig_write write, void *wctx) {
    uint64_t want = 0;
    int self = 0;
    for (int i = 0; i < cs->n_sharers; i++) {
        if (cs->sharers[i] == cs->self_user) { self = 1; continue; }
        if (cs->sharers[i] == cs->watch_pref) want = cs->watch_pref;
    }
    for (int i = cs->n_sharers - 1; !want && i >= 0; i--)
        if (cs->sharers[i] != cs->self_user) want = cs->sharers[i];
    ocs_mutex_lock(&cs->mu);
    if (cs->media && cs->media->sharing) cs->media->sharing(cs->mctx, self);
    if (want != cs->watching && cs->media && cs->media->sharer) cs->media->sharer(cs->mctx, want);
    ocs_mutex_unlock(&cs->mu);
    if (want == cs->watching) return;
    cs->watching = want;
    if (!write || !cs->in_call) return;
    ocw_call_share_sub ss = { cs->call_id, want };
    uint8_t buf[48]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_call_share_sub(&w, OCW_PROTOCOL_VERSION, &ss) == OCW_OK) write(wctx, buf, w.len);
}

static void leave_local(oca_callsig *cs, oca_queue *to_ui) {
    if (!cs->in_call) return;
    uint64_t call = cs->call_id;
    media_stop(cs);
    cs->n_sharers = 0;
    cs->watching = cs->watch_pref = 0;
    cs->in_call = 0;
    cs->n = 0;
    cs->call_id = 0;
    push_left(to_ui, call);
}

/* --- getting back in (PROTOCOL.md §5.17) -------------------------------------- */

static void push_call(oca_queue *to_ui, int type, uint64_t call_id) {
    oca_ev *e = oca_ev_new(type);
    if (!e) return;
    e->call_id = call_id;
    oca_queue_push(to_ui, e);
}

/* Still getting back in, and the next try waits until `next_at` (the model's
 * clock): the call view counts it down. */
static void push_rejoining(oca_queue *to_ui, uint64_t call_id, uint64_t next_at) {
    oca_ev *e = oca_ev_new(OCA_EV_CALL_REJOINING);
    if (!e) return;
    e->call_id = call_id;
    e->server_time = next_at;
    oca_queue_push(to_ui, e);
}

/* Out of the call by no act of this device's: media stops -- its token is dead
 * -- but the call is remembered, to get back into. `connected`: on a
 * connection that is signed in now, as after a sweep or a moved path. */
static void rejoin_begin(oca_callsig *cs, oca_queue *to_ui, int connected) {
    uint64_t call = cs->call_id;
    int cam = cs->cam_on;
    cs->cam_on = 0;
    media_stop(cs);
    cs->in_call = 0;
    cs->n = 0;
    cs->call_id = 0;
    cs->rj.on = 1;
    cs->rj.call_id = call;
    cs->rj.since_ms = cs->now_ms;
    cs->rj.authed_ms = connected ? cs->now_ms : 0;
    cs->rj.sent = 0;
    cs->rj.ready = connected;      /* swept or a moved path: the call is there */
    cs->rj.cam = cam;
    /* The backoff carries on from the last rejoin, unless the device held its
     * place long enough since (oca_callsig_tick resets it). */
    cs->rj.next_at = cs->rj_delay ? cs->rj_sent_at + cs->rj_delay : 0;
    if (cs->rj.next_at < cs->now_ms) cs->rj.next_at = 0;
    push_rejoining(to_ui, call, 0);
}

/* No more rejoining: LOST when it could not be done, LEFT when this device
 * left, 0 when a join of its own took over. */
static void rejoin_end(oca_callsig *cs, oca_queue *to_ui, int ev) {
    uint64_t call = cs->rj.call_id;
    memset(&cs->rj, 0, sizeof cs->rj);
    if (ev) push_call(to_ui, ev, call);
}

static int send_join(oca_callsig *cs, uint64_t call_id, oca_callsig_write write, void *wctx) {
    uint8_t buf[512];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocs_mutex_lock(&cs->mu);
    uint8_t codecs = cs->media ? cs->media->codecs : 0;
    ocs_mutex_unlock(&cs->mu);
    ocw_call_join cj = { call_id, {0}, codecs };
    memcpy(cj.device_key, cs->pk, OCW_CALL_DEVICE_KEY_LEN);
    if (ocw_encode_call_join(&w, OCW_PROTOCOL_VERSION, &cj) != OCW_OK) return -1;
    return write(wctx, buf, w.len);
}

/* The join that gets back in, when its backoff allows; otherwise it waits, and
 * the tick sends it when due. A path that keeps failing is tried ever more
 * slowly, never given up on: only the call ending or the person leaving ends it. */
static void rejoin_send(oca_callsig *cs, oca_callsig_write write, void *wctx, oca_queue *to_ui) {
    cs->rj.ready = 1;
    if (cs->now_ms < cs->rj.next_at) { cs->rj.sent = 0; push_rejoining(to_ui, cs->rj.call_id, cs->rj.next_at); return; }
    cs->rj_delay = cs->rj_delay ? cs->rj_delay * 2 : OCA_CALLSIG_BACKOFF_MIN_MS;
    if (cs->rj_delay > OCA_CALLSIG_BACKOFF_MAX_MS) cs->rj_delay = OCA_CALLSIG_BACKOFF_MAX_MS;
    cs->rj.next_at = cs->now_ms + cs->rj_delay;
    cs->rj_sent_at = cs->now_ms;
    cs->rj.sent = 1;
    if (send_join(cs, cs->rj.call_id, write, wctx) != 0) cs->rj.sent = 0;   /* the tick tries again */
}

void oca_callsig_lost(oca_callsig *cs, oca_queue *to_ui, uint64_t now_ms) {
    cs->now_ms = now_ms;
    if (cs->in_call) {
        rejoin_begin(cs, to_ui, 0);
    } else if (cs->rj.on) {
        cs->rj.authed_ms = 0;       /* lost again on the way back: wait for the next */
        cs->rj.sent = 0;
        cs->rj.ready = 0;           /* and for the call to be reported on it */
    }
}

void oca_callsig_authed(oca_callsig *cs, uint64_t now_ms) {
    cs->now_ms = now_ms;
    if (cs->rj.on) { cs->rj.authed_ms = now_ms ? now_ms : 1; cs->rj.sent = 0; cs->rj.ready = 0; }
}

void oca_callsig_quit(oca_callsig *cs, oca_callsig_write write, void *wctx, oca_queue *to_ui) {
    if (cs->in_call) {
        ocw_call_leave cl = { cs->call_id };
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        if (ocw_encode_call_leave(&w, OCW_PROTOCOL_VERSION, &cl) == OCW_OK) write(wctx, buf, w.len);
        leave_local(cs, to_ui);
    }
    if (cs->rj.on) rejoin_end(cs, to_ui, OCA_EV_CALL_LEFT);
}

int oca_callsig_refused(oca_callsig *cs, oca_queue *to_ui, uint16_t code) {
    if (!cs->rj.on || !cs->rj.sent) return 0;
    if (code == OCW_ERR_CALL_FULL) {     /* a seat can open: again, on the backoff */
        cs->rj.sent = 0;
        push_rejoining(to_ui, cs->rj.call_id, cs->rj.next_at);
        return 1;
    }
    rejoin_end(cs, to_ui, OCA_EV_CALL_LOST);
    return 0;
}

void oca_callsig_tick(oca_callsig *cs, uint64_t now_ms, oca_callsig_write write, void *wctx, oca_queue *to_ui) {
    cs->now_ms = now_ms;
    if (cs->in_call && write) {
        ocs_mutex_lock(&cs->mu);
        int lost = cs->media && cs->media->lost && cs->media->lost(cs->mctx);
        ocs_mutex_unlock(&cs->mu);
        if (lost) {
            rejoin_begin(cs, to_ui, 1);
            rejoin_send(cs, write, wctx, to_ui);
        }
    }
    /* Held its place long enough: the next loss starts the backoff afresh. */
    if (cs->in_call && cs->rj_delay && now_ms - cs->joined_at >= OCA_CALLSIG_BACKOFF_HELD_MS) cs->rj_delay = 0;
    if (!cs->rj.on) return;
    /* Signed in, and the daemon has not reported the call: it is over. */
    uint64_t wait = cs->state_wait_ms ? cs->state_wait_ms : OCA_CALLSIG_STATE_WAIT_MS;
    if (write && cs->rj.authed_ms && !cs->rj.ready && now_ms - cs->rj.authed_ms >= wait) {
        rejoin_end(cs, to_ui, OCA_EV_CALL_LOST);
        return;
    }
    /* A try that waited on its backoff, or a full call's: due now. */
    if (write && cs->rj.authed_ms && cs->rj.ready && !cs->rj.sent && now_ms >= cs->rj.next_at)
        rejoin_send(cs, write, wctx, to_ui);
}

static int find_slot(const oca_callsig *cs, uint8_t slot) {
    for (uint16_t i = 0; i < cs->n; i++) if (cs->parts[i].slot == slot) return i;
    return -1;
}

/* --- commands ---------------------------------------------------------------- */

int oca_callsig_command(oca_callsig *cs, const oca_cmd *c, oca_store *store, const char *workspace,
                       oca_callsig_write write, void *wctx, oca_queue *to_ui) {
    uint8_t buf[512];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_result rc = OCW_E_MALFORMED;
    switch (c->type) {
    case OCA_CMD_CALL_START:
    case OCA_CMD_CALL_JOIN: {
        if (!cs->have_key) {
            if (oca_store_device_key(store, workspace, cs->sk, cs->pk) < 0) return -1;
            cs->have_key = 1;
        }
        ocs_mutex_lock(&cs->mu);
        uint8_t codecs = cs->media ? cs->media->codecs : 0;
        ocs_mutex_unlock(&cs->mu);
        if (c->type == OCA_CMD_CALL_JOIN) {
            ocw_call_join cj = { c->call_id, {0}, codecs };
            memcpy(cj.device_key, cs->pk, OCW_CALL_DEVICE_KEY_LEN);
            rc = ocw_encode_call_join(&w, OCW_PROTOCOL_VERSION, &cj);
        } else {
            ocw_call_start st = { c->channel_id, ocw_slice_str(c->body ? c->body : ""), {0}, codecs,
                                 c->n_uids, c->uids, c->message_id /* the thread's root, or 0 */ };
            memcpy(st.device_key, cs->pk, OCW_CALL_DEVICE_KEY_LEN);
            rc = ocw_encode_call_start(&w, OCW_PROTOCOL_VERSION, &st);
        }
        break;
    }
    case OCA_CMD_CALL_RECORD: {
        ocw_call_record rec = { c->call_id, c->op ? 1 : 0 };
        rc = ocw_encode_call_record(&w, OCW_PROTOCOL_VERSION, &rec);
        break;
    }
    case OCA_CMD_CALL_HISTORY: {
        /* A page at a time. */
        ocw_call_history h = { c->start_ms, (uint16_t)OCW_CALL_HISTORY_PAGE };
        rc = ocw_encode_call_history(&w, OCW_PROTOCOL_VERSION, &h);
        break;
    }
    case OCA_CMD_CALL_DETAIL: {
        ocw_call_detail d = { c->call_id, c->req_id };
        rc = ocw_encode_call_detail(&w, OCW_PROTOCOL_VERSION, &d);
        break;
    }
    case OCA_CMD_CALL_DELETE: {
        ocw_call_delete d = { c->call_id, c->op, c->message_id };
        rc = ocw_encode_call_delete(&w, OCW_PROTOCOL_VERSION, OCW_MSG_CALL_DELETE, &d);
        break;
    }
    case OCA_CMD_CALL_SUBJECT: {
        ocw_call_subject su = { c->call_id, ocw_slice_str(c->body ? c->body : "") };
        rc = ocw_encode_call_subject(&w, OCW_PROTOCOL_VERSION, &su);
        break;
    }
    case OCA_CMD_CALL_INVITE: {
        ocw_call_invite ci = { c->call_id, c->n_uids, c->uids };
        rc = ocw_encode_call_invite(&w, OCW_PROTOCOL_VERSION, &ci);
        break;
    }
    case OCA_CMD_CALL_LEAVE: {
        ocw_call_leave cl = { c->call_id };
        rc = ocw_encode_call_leave(&w, OCW_PROTOCOL_VERSION, &cl);
        break;
    }
    case OCA_CMD_CALL_DECLINE: {
        ocw_call_decline cd = { c->call_id };
        rc = ocw_encode_call_decline(&w, OCW_PROTOCOL_VERSION, &cd);
        break;
    }
    case OCA_CMD_CALL_END: {
        ocw_call_end ce = { c->call_id };
        rc = ocw_encode_call_end(&w, OCW_PROTOCOL_VERSION, &ce);
        break;
    }
    case OCA_CMD_CALL_SHARE: {
        ocw_call_share sh = { c->call_id, c->op ? 1 : 0 };
        rc = ocw_encode_call_share(&w, OCW_PROTOCOL_VERSION, &sh);
        break;
    }
    case OCA_CMD_CALL_TRANSCRIBE: {
        ocw_call_transcribe tr = { c->call_id, c->op };
        rc = ocw_encode_call_transcribe(&w, OCW_PROTOCOL_VERSION, &tr);
        break;
    }
    case OCA_CMD_CALL_CAMERA: {
        ocw_call_camera cm = { c->call_id, c->op ? 1 : 0 };
        if (cs->in_call && cs->call_id == c->call_id) cs->cam_on = c->op ? 1 : 0;   /* kept across a loss */
        rc = ocw_encode_call_camera(&w, OCW_PROTOCOL_VERSION, &cm);
        break;
    }
    case OCA_CMD_CALL_SHARE_WATCH:
        /* The viewer chose a share to watch, or the newest (0). */
        if (!cs->in_call || cs->call_id != c->call_id) return 0;
        cs->watch_pref = c->n_uids ? c->uids[0] : 0;
        watch_update(cs, write, wctx);
        return 0;
    case OCA_CMD_CALL_VIDEO_SUB: {
        ocw_call_video_sub vs = { c->call_id, c->op ? 1 : 0, c->op ? 0 : c->n_uids, c->uids };
        rc = ocw_encode_call_video_sub(&w, OCW_PROTOCOL_VERSION, &vs);
        break;
    }
    default:
        return -1;
    }
    if (rc != OCW_OK) return -1;
    int wr = write(wctx, buf, w.len);
    /* Leaving is this device's own act: it is out now, whatever the daemon says
     * next -- which to a leaver is nothing about the call's participants. A
     * leave while getting back in stops that; a join of its own takes over. */
    if (c->type == OCA_CMD_CALL_LEAVE && cs->in_call && cs->call_id == c->call_id) leave_local(cs, to_ui);
    if (c->type == OCA_CMD_CALL_LEAVE && cs->rj.on && cs->rj.call_id == c->call_id)
        rejoin_end(cs, to_ui, OCA_EV_CALL_LEFT);
    if ((c->type == OCA_CMD_CALL_JOIN || c->type == OCA_CMD_CALL_START) && cs->rj.on) rejoin_end(cs, to_ui, 0);
    return wr;
}

/* --- frames ------------------------------------------------------------------ */

static void copy_str(char *dst, size_t cap, ocw_slice s) {
    size_t n = s.len < cap - 1 ? s.len : cap - 1;
    if (n) memcpy(dst, s.ptr, n);
    dst[n] = '\0';
}

/* CALL_HISTORY_PAGE: the rows, as the model keeps them. */
static int history_page(ocw_rbuf *p, oca_queue *to_ui) {
    ocw_call_hist_entry *ent = calloc(OCW_CALL_HISTORY_PAGE, sizeof *ent);
    ocw_call_history_page pg;
    if (!ent || ocw_decode_call_history_page(p, &pg, ent, OCW_CALL_HISTORY_PAGE) != OCW_OK) { free(ent); return -1; }
    oca_ev *e = oca_ev_new(OCA_EV_CALL_HISTORY);
    oca_call_history_view *v = e ? calloc(1, sizeof *v) : NULL;
    if (!v) { oca_ev_free(e); free(ent); return 1; }
    v->count = pg.count;
    v->more = pg.more;
    for (uint16_t i = 0; i < pg.count; i++) {
        const ocw_call_hist_entry *x = &ent[i];
        oca_call_hist_view *r = &v->rows[i];
        r->call_id = x->call_id; r->starter = x->starter; r->started_at = x->started_at; r->ended_at = x->ended_at;
        r->from_channel = x->from_channel; r->chat_channel = x->chat_channel;
        r->end_reason = x->end_reason; r->flags = x->flags; r->n_people = x->n_people;
        r->n_faces = x->n_faces <= OCW_CALL_HIST_FACES ? x->n_faces : (uint8_t)OCW_CALL_HIST_FACES;
        memcpy(r->faces, x->faces, sizeof r->faces);
        copy_str(r->subject, sizeof r->subject, x->subject);
    }
    free(ent);
    e->call_hist = v;
    oca_queue_push(to_ui, e);
    return 1;
}

/* CALL_PAGE: the call's page, its text copied out of the frame. */
static int call_page(ocw_rbuf *p, oca_queue *to_ui) {
    ocw_call_stay *stays = calloc(OCW_CALL_PAGE_STAYS, sizeof *stays);
    ocw_call_invitee *inv = calloc(OCW_CALL_PAGE_INVITEES, sizeof *inv);
    ocw_call_event *evs = calloc(OCW_CALL_PAGE_EVENTS, sizeof *evs);
    ocw_call_recording *recs = calloc(OCW_CALL_PAGE_RECORDINGS, sizeof *recs);
    ocw_call_tline *lines = calloc(OCW_CALL_PAGE_LINES, sizeof *lines);
    ocw_call_page pg;
    oca_call_page_view *v = calloc(1, sizeof *v);
    int rc = 1;
    if (!stays || !inv || !evs || !recs || !lines || !v) goto out;
    if (ocw_decode_call_page(p, &pg, stays, inv, evs, recs, lines) != OCW_OK) { rc = -1; goto out; }
    v->call_id = pg.call_id; v->starter = pg.starter; v->started_at = pg.started_at; v->ended_at = pg.ended_at;
    v->end_reason = pg.end_reason; v->from_channel = pg.from_channel; v->chat_channel = pg.chat_channel;
    copy_str(v->subject, sizeof v->subject, pg.subject);
    v->n_stays = pg.n_stays;           memcpy(v->stays, stays, pg.n_stays * sizeof *stays);
    v->n_invitees = pg.n_invitees;     memcpy(v->invitees, inv, pg.n_invitees * sizeof *inv);
    v->n_recordings = pg.n_recordings; memcpy(v->recordings, recs, pg.n_recordings * sizeof *recs);
    v->n_events = pg.n_events;
    for (uint16_t i = 0; i < pg.n_events; i++) {
        v->events[i].at = evs[i].at; v->events[i].user_id = evs[i].user_id; v->events[i].kind = evs[i].kind;
        copy_str(v->events[i].detail, sizeof v->events[i].detail, evs[i].detail);
    }
    v->has_transcript = pg.has_transcript;
    copy_str(v->transcript_lang, sizeof v->transcript_lang, pg.transcript_lang);
    v->n_lines_total = pg.n_lines_total;
    v->line_from = pg.line_from;
    if (pg.n_lines && !(v->lines = calloc(pg.n_lines, sizeof *v->lines))) goto out;
    for (uint16_t i = 0; i < pg.n_lines; i++) {
        oca_call_line_view *l = &v->lines[i];
        l->id = lines[i].id; l->speaker = lines[i].speaker; l->start_ms = lines[i].start_ms; l->end_ms = lines[i].end_ms;
        if (!(l->text = malloc(lines[i].text.len + 1))) goto out;
        memcpy(l->text, lines[i].text.ptr, lines[i].text.len);
        l->text[lines[i].text.len] = '\0';
        v->n_lines = i + 1u;
    }
    oca_ev *e = oca_ev_new(OCA_EV_CALL_PAGE);
    if (e) { e->call_page = v; e->call_id = v->call_id; v = NULL; oca_queue_push(to_ui, e); }
out:
    oca_call_page_view_free(v);
    free(stays); free(inv); free(evs); free(recs); free(lines);
    return rc;
}

int oca_callsig_frame(oca_callsig *cs, uint16_t type, ocw_rbuf *p, const char *host,
                     oca_callsig_write write, void *wctx, oca_queue *to_ui) {
    switch (type) {
    case OCW_MSG_CALL_JOINED: {
        ocw_call_part parts[OCW_MAX_CALL_PARTICIPANTS];
        ocw_call_joined jd;
        if (ocw_decode_call_joined(p, &jd, parts, OCW_MAX_CALL_PARTICIPANTS) != OCW_OK) return -1;
        /* In another call a moment ago: that one is over for this device. */
        if (cs->in_call) leave_local(cs, to_ui);
        /* Back in: JOINED says so. The camera comes back if it was on. */
        int cam_back = cs->rj.on && cs->rj.call_id == jd.call_id && cs->rj.cam;
        if (cs->rj.on) rejoin_end(cs, to_ui, 0);
        cs->cam_on = 0;
        cs->joined_at = cs->now_ms;
        cs->in_call = 1;
        cs->call_id = jd.call_id;
        cs->epoch = jd.epoch;
        cs->slot = jd.slot;
        cs->n = jd.count;
        memcpy(cs->parts, parts, jd.count * sizeof parts[0]);
        int me = find_slot(cs, jd.slot);
        cs->self_user = me >= 0 ? cs->parts[me].user_id : 0;
        snprintf(cs->host, sizeof cs->host, "%s", host ? host : "");
        ocs_mutex_lock(&cs->mu);
        if (cs->media && cs->media->tcp) cs->media->tcp(cs->mctx, cs->tcp_ok ? tcp_enqueue : NULL, cs);
        int started = cs->media && cs->media->start &&
                      cs->media->start(cs->mctx, cs->host, jd.udp_port, jd.token.ptr, jd.token.len,
                                       cs->self_user, cs->slot) == 0;
        ocs_mutex_unlock(&cs->mu);
        push_view(to_ui, OCA_EV_CALL_JOINED, cs, jd.starter, jd.started_at, started && cam_back);
        if (!started) {
            /* Nothing here can carry the audio: leave rather than sit in the
             * roster, silent, as someone the others think can hear them. */
            ocw_call_leave cl = { cs->call_id };
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_call_leave(&w, OCW_PROTOCOL_VERSION, &cl) == OCW_OK) write(wctx, buf, w.len);
            leave_local(cs, to_ui);
            return 1;
        }
        media_roster(cs);
        rekey(cs, write, wctx);
        if (cam_back) {   /* PROTOCOL.md §5.17: a rejoined device may turn its camera on again */
            uint8_t cb[32]; ocw_wbuf cw; ocw_wbuf_init(&cw, cb, sizeof cb);
            ocw_call_camera cm = { cs->call_id, 1 };
            if (ocw_encode_call_camera(&cw, OCW_PROTOCOL_VERSION, &cm) == OCW_OK && write(wctx, cb, cw.len) == 0)
                cs->cam_on = 1;
        }
        return 1;
    }
    case OCW_MSG_CALL_MEDIA: {
        ocw_call_media_pkt m;
        if (ocw_decode_call_media_down(p, &m) != OCW_OK) return -1;
        ocs_mutex_lock(&cs->mu);
        if (cs->in_call && cs->media && cs->media->rx_tcp)
            cs->media->rx_tcp(cs->mctx, m.sender, m.seq, m.stream, m.ct.ptr, m.ct.len);
        ocs_mutex_unlock(&cs->mu);
        return 1;
    }
    case OCW_MSG_CALL_ROSTER: {
        ocw_call_part parts[OCW_MAX_CALL_PARTICIPANTS];
        ocw_call_roster ro;
        if (ocw_decode_call_roster(p, &ro, parts, OCW_MAX_CALL_PARTICIPANTS) != OCW_OK) return -1;
        if (!cs->in_call || ro.call_id != cs->call_id) return 1;
        int still = 0, elsewhere = 0;
        for (uint16_t i = 0; i < ro.count; i++) {
            if (parts[i].slot == cs->slot && parts[i].user_id == cs->self_user &&
                !memcmp(parts[i].device_key, cs->pk, OCW_CALL_DEVICE_KEY_LEN)) still = 1;
            else if (parts[i].user_id == cs->self_user) elsewhere = 1;
        }
        /* Not here any more. On another device of this user's, it moved there:
         * out. Otherwise the relay swept it -- its path went -- and it gets
         * back in. */
        if (!still && elsewhere) { leave_local(cs, to_ui); return 1; }
        if (!still) { rejoin_begin(cs, to_ui, 1); rejoin_send(cs, write, wctx, to_ui); return 1; }
        /* A roster in the same epoch says only that someone's camera went on
         * or off (REQ-160): nobody came or went, so the keys stand -- a second
         * key under one KID would be one nobody installs. */
        int new_epoch = ro.epoch != cs->epoch;
        cs->epoch = ro.epoch;
        cs->n = ro.count;
        memcpy(cs->parts, parts, ro.count * sizeof parts[0]);
        push_view(to_ui, OCA_EV_CALL_ROSTER, cs, 0, 0, 0);
        media_roster(cs);
        if (new_epoch) rekey(cs, write, wctx);
        return 1;
    }
    case OCW_MSG_CALL_KEY_FOR: {
        ocw_call_key_for kf;
        if (ocw_decode_call_key_for(p, &kf) != OCW_OK) return -1;
        /* This call, this epoch or the one before (a key can cross a roster on
         * the way), from someone in it, and the right size -- else ignored. */
        if (!cs->in_call || kf.call_id != cs->call_id || kf.sealed.len != OCW_CALL_SEALED_LEN ||
            kf.epoch > cs->epoch || kf.epoch + 1 < cs->epoch) return 1;
        const ocw_call_part *from = NULL;
        for (uint16_t i = 0; i < cs->n; i++) if (cs->parts[i].user_id == kf.sender) from = &cs->parts[i];
        if (!from || kf.sender == cs->self_user) return 1;
        uint8_t info[OCA_CALLSIG_INFO_LEN], key[OCC_CALL_KEY_LEN];
        oca_callsig_info(cs->call_id, kf.epoch, kf.sender, cs->self_user, info);
        if (ocx_hpke_open_auth(kf.sealed.ptr, cs->sk, from->device_key, info, sizeof info, NULL, 0,
                              kf.sealed.ptr + OCX_X25519_LEN, OCW_CALL_SEALED_LEN - OCX_X25519_LEN, key) == 0) {
            ocs_mutex_lock(&cs->mu);
            if (cs->media && cs->media->rx_key) cs->media->rx_key(cs->mctx, from->user_id, from->slot, kf.epoch, key);
            ocs_mutex_unlock(&cs->mu);
        }
        ocx_e2e_wipe(key, sizeof key);
        return 1;
    }
    case OCW_MSG_CALL_HISTORY_PAGE:
        return history_page(p, to_ui);
    case OCW_MSG_CALL_PAGE:
        return call_page(p, to_ui);
    case OCW_MSG_CALL_DELETED: {
        ocw_call_delete d;
        if (ocw_decode_call_delete(p, &d) != OCW_OK) return -1;
        oca_ev *e = oca_ev_new(OCA_EV_CALL_DELETED);
        if (e) { e->call_id = d.call_id; e->op = d.what; e->message_id = d.id; oca_queue_push(to_ui, e); }
        return 1;
    }
    case OCW_MSG_CALL_CAPTION: {
        ocw_call_caption cc;
        if (ocw_decode_call_caption(p, &cc) != OCW_OK) return -1;
        oca_ev *e = oca_ev_new(OCA_EV_CALL_CAPTION);
        if (e) {
            e->call_id = cc.call_id;
            e->user_id = cc.speaker;
            e->body = strndup((const char *)cc.text.ptr, cc.text.len);
            oca_queue_push(to_ui, e);
        }
        return 1;
    }
    case OCW_MSG_CALL_TRANSCRIPTION: {
        uint64_t who[OCW_MAX_CALL_PARTICIPANTS];
        ocw_call_transcription t;
        if (ocw_decode_call_transcription(p, &t, who, OCW_MAX_CALL_PARTICIPANTS) != OCW_OK) return -1;
        oca_ev *e = oca_ev_new(OCA_EV_CALL_TRANSCRIPTION);
        if (e && (e->call = calloc(1, sizeof *e->call))) {
            e->call_id = t.call_id;
            e->call->call_id = t.call_id;
            e->call->tr_on = t.on;
            e->call->tr_by = t.by;
            e->call->n_tr_consent = t.count;
            memcpy(e->call->tr_consent, who, t.count * sizeof who[0]);
            oca_queue_push(to_ui, e);
        } else {
            oca_ev_free(e);
        }
        return 1;
    }
    case OCW_MSG_CALL_STATE: {
        uint64_t parts[OCW_MAX_CALL_PARTICIPANTS], inv[OCW_MAX_CALL_INVITES];
        ocw_call_state st;
        if (ocw_decode_call_state(p, &st, parts, OCW_MAX_CALL_PARTICIPANTS, inv, OCW_MAX_CALL_INVITES) != OCW_OK)
            return -1;
        oca_ev *e = oca_ev_new(OCA_EV_CALL_STATE);
        if (e && (e->call = calloc(1, sizeof *e->call))) {
            oca_call_view *v = e->call;
            e->call_id = st.call_id;
            v->from_channel = st.from_channel;
            v->chat_channel = st.chat_channel;
            v->recording = (st.flags & OCW_CALL_STATE_RECORDING) != 0;
            v->rec_by = v->recording ? st.rec_by : 0;
            v->call_id = st.call_id;
            size_t sl = st.subject.len < OCW_CALL_SUBJECT_MAX ? st.subject.len : OCW_CALL_SUBJECT_MAX;
            if (sl) memcpy(v->subject, st.subject.ptr, sl);
            v->subject[sl] = '\0';
            v->starter = st.starter;
            v->started_at = st.started_at;
            v->ended = st.ended;
            v->n_parts = st.n_parts;
            v->n_invited = st.n_invited;
            v->sharer = st.ended ? 0 : st.sharer;
            v->n_sharers = st.ended ? 0 : st.n_sharers;
            memcpy(v->sharers, st.sharers, sizeof v->sharers);
            memcpy(v->parts, parts, st.n_parts * sizeof parts[0]);
            memcpy(v->invited, inv, st.n_invited * sizeof inv[0]);
            oca_queue_push(to_ui, e);
        } else {
            oca_ev_free(e);
        }
        if (cs->in_call && st.call_id == cs->call_id && !st.ended) {
            cs->n_sharers = st.n_sharers;
            memcpy(cs->sharers, st.sharers, sizeof cs->sharers);
            watch_update(cs, write, wctx);
        }
        /* Ended for everyone -- by its starter, or its last participant left. */
        if (st.ended && cs->in_call && st.call_id == cs->call_id) leave_local(cs, to_ui);
        /* The call being got back into: still there, so join it; over, so it
         * cannot be. */
        if (cs->rj.on && st.call_id == cs->rj.call_id) {
            if (st.ended) rejoin_end(cs, to_ui, OCA_EV_CALL_LOST);
            else if (cs->rj.authed_ms && !cs->rj.sent) rejoin_send(cs, write, wctx, to_ui);
        }
        return 1;
    }
    default:
        return 0;
    }
}


