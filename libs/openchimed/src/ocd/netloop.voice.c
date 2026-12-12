/* The event loop (netloop.h): voice input and read-aloud (ARCH-111, ARCH-112). */

#include "ocd/netloop.priv.h"

static int audio_open_blob(int ep, conn **conns, conn *c, const char *key, uint64_t bytes);
static int stt_refuse(conn *c, uint32_t segment_id, uint16_t code, const char *why);
static stt_pend *stt_find(uint64_t req);
static void stt_unlink(stt_pend *x);

/* Read-aloud (ARCH-111): the render worker and the engine it runs. The engine is
 * injected before the loop starts (a daemon built with read-aloud passes the
 * voice model; a test passes a stub), and the worker exists only when the
 * operator left the feature on. */
const ocd_tts_engine *ocd_nl_tts_engine;

__thread tts_wait *ocd_nl_tts_waits;

static __thread uint64_t  g_tts_req_seq;

__thread tts_fresh *ocd_nl_tts_fresh;

/* Lookups (TTS_LOOKUP, TTS_PREVIEW) by the count each was sent with, and those
 * not yet answered. */
__thread uint64_t  ocd_nl_tts_lookup_seq;

__thread uint64_t *ocd_nl_tts_out;

/* Voice input (ARCH-112): the recognizer and its worker, injected as read-aloud's
 * are. A segment, once wholly received, is checked (STT_PREP, a read job), then
 * recognized, then -- in free talk -- posted through the ordinary send path; this
 * list holds it through those stages, in the order segments arrived, which is the
 * order every stage answers in. */
const ocd_stt_engine *ocd_nl_stt_engine;

__thread stt_pend *ocd_nl_stt_pend;

static __thread uint64_t  g_stt_req_seq;

/* Let go of every stored rendering whose lookups have all been answered. */
static void tts_fresh_prune(void) {
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < ocd_nl_n_tts_out; i++) if (ocd_nl_tts_out[i] < oldest) oldest = ocd_nl_tts_out[i];
    for (tts_fresh **link = &ocd_nl_tts_fresh; *link; ) {
        tts_fresh *f = *link;
        if (f->stored && f->release_seq < oldest) { *link = f->next; free(f); continue; }
        link = &f->next;
    }
}

static void tts_lookup_sent(ocd_job *j) {
    j->tts_seq = ++ocd_nl_tts_lookup_seq;
    if (ocd_nl_n_tts_out == ocd_nl_cap_tts_out) {
        size_t nc = ocd_nl_cap_tts_out ? ocd_nl_cap_tts_out * 2 : 16;
        uint64_t *na = realloc(ocd_nl_tts_out, nc * sizeof *na);
        if (!na) return;            /* untracked: its entry may go early, and it renders again */
        ocd_nl_tts_out = na; ocd_nl_cap_tts_out = nc;
    }
    ocd_nl_tts_out[ocd_nl_n_tts_out++] = j->tts_seq;
}

/* Every voice's audition asked for through the ordinary preview job, as a loop
 * starts (REQ-292): one already rendered is a probe and nothing more. How many
 * were asked for. */
int ocd_nl_tts_warm(ocd_dbwriter *dbw) {
    int warmed = 0;
    for (int v = 0; ocd_nl_tts_engine->preview && ocd_nl_tts_engine->preview[0] && v < ocd_nl_tts_engine->voices; v++) {
        ocd_job *wj = ocd_job_new(OCD_JOB_TTS_PREVIEW, 0);
        if (!wj) break;
        wj->tts_warm = 1;
        wj->message_id = 0;
        wj->tts_voice = (uint8_t)v;
        wj->tts_text = strdup(ocd_nl_tts_engine->preview);
        wj->tts_model_version = strdup(ocd_nl_tts_engine->version);
        tts_lookup_sent(wj);
        ocd_dbwriter_submit(dbw, wj);
        warmed++;
    }
    return warmed;
}

static void tts_lookup_answered(uint64_t seq) {
    for (size_t i = 0; i < ocd_nl_n_tts_out; i++)
        if (ocd_nl_tts_out[i] == seq) { ocd_nl_tts_out[i] = ocd_nl_tts_out[--ocd_nl_n_tts_out]; break; }
    tts_fresh_prune();
}

/* The segment a free-talk post came from, by the connection and the token the
 * speaker gave it -- the same token the send path deduplicates on. */
static stt_pend *stt_posting(uint64_t conn_id, const uint8_t idem[OCW_IDEM_SIZE]) {
    for (stt_pend *x = ocd_nl_stt_pend; x; x = x->next)
        if (x->stage == STT_AT_POST && x->conn_id == conn_id && !memcmp(x->idem, idem, OCW_IDEM_SIZE)) return x;
    return NULL;
}

static void stt_send_text(int ep, conn **conns, conn *c, uint32_t segment_id, uint64_t message_id, const char *text) {
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_stt_text t = { segment_id, message_id, ocw_slice_str(text ? text : "") };
    if (ocw_encode_stt_text(&w, OCW_PROTOCOL_VERSION, &t) == OCW_OK)
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* A free-talk post landed: close the segment with the message it became. */
void ocd_nl_stt_posted(int ep, conn **conns, const ocd_dbres *r) {
    stt_pend *x = r->conn_id ? stt_posting(r->conn_id, r->idem) : NULL;
    if (!x) return;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (c) stt_send_text(ep, conns, c, x->segment_id, r->message_id, x->text);
    stt_unlink(x);
}

void ocd_nl_stt_replaced(uint64_t conn_id, const uint8_t idem[OCD_IDEM_LEN], const char *text, size_t len) {
    stt_pend *x = conn_id ? stt_posting(conn_id, idem) : NULL;
    if (!x) return;
    char *t = malloc(len + 1);
    if (!t) return;
    memcpy(t, text, len);
    t[len] = '\0';
    free(x->text);
    x->text = t;
}

/* A free-talk post was refused by the send path (archived meanwhile, rate,
 * membership): told as a refusal of the segment. Returns 1 if it was one. */
int ocd_nl_stt_post_failed(int ep, conn **conns, conn *c, const ocd_dbres *r) {
    stt_pend *x = stt_posting(r->conn_id, r->idem);
    if (!x) return 0;
    uint32_t sid = x->segment_id;
    stt_unlink(x);
    int fd = c->fd;
    if (stt_refuse(c, sid, r->err_code, "post refused") != 0) { ocd_nl_conn_close(ep, conns, fd); return 1; }
    ocd_nl_flush_out(c);
    ocd_nl_update_interest(ep, c);
    return 1;
}

/* Recognized segments, in the order they were submitted. Push to talk: the
 * words go back. Free talk: they are posted as the speaker, through the send
 * path a typed message takes, and the segment closes when that lands. */
void ocd_nl_deliver_stt_results(int ep, conn **conns, ocd_dbwriter *dbw) {
    ocd_stt_result res;
    while (ocd_nl_stt && ocd_stt_worker_next_result(ocd_nl_stt, &res)) {
        stt_pend *x = stt_find(res.req_id);
        conn *c = x ? ocd_nl_find_by_id(conns, x->conn_id) : NULL;
        if (x && x->mode == OCW_STT_MODE_CALL) {
            /* A call's transcript (CALLS.md §8.5): the words are a line of it,
             * kept though their speaker has gone since, and go back to the
             * speaker as push to talk's do. A stopping run may be told now. */
            uint64_t call = x->channel_id;
            uint32_t sid = x->segment_id;
            uint64_t speaker = x->user_id, heard = x->heard_ms;
            size_t samples = x->samples;
            if (!res.ok) fprintf(stderr, "stt: %s\n", res.reason);
            stt_unlink(x);
            if (c) {
                if (res.ok) stt_send_text(ep, conns, c, sid, 0, res.text ? res.text : "");
                else if (stt_refuse(c, sid, OCW_ERR_STT_UNAVAILABLE, "recognition failed") == 0) {
                    ocd_nl_flush_out(c);
                    ocd_nl_update_interest(ep, c);
                }
            }
            if (res.ok) ocd_nl_call_tr_heard(ep, conns, call, speaker, heard, samples, res.text);
            free(res.text);
            ocd_nl_call_tr_settle(call);
            continue;
        }
        if (!x || !c) {
            if (x) stt_unlink(x);
            free(res.text);
            continue;
        }
        int fd = c->fd;
        if (!res.ok) {
            fprintf(stderr, "stt: %s\n", res.reason);
            uint32_t sid = x->segment_id;
            stt_unlink(x);
            if (stt_refuse(c, sid, OCW_ERR_STT_UNAVAILABLE, "recognition failed") != 0) ocd_nl_conn_close(ep, conns, fd);
            else { ocd_nl_flush_out(c); ocd_nl_update_interest(ep, c); }
            continue;
        }
        size_t cap = strlen(res.text) * 2 + 64;
        char *text = malloc(cap);
        if (text) ocd_stt_mentions(res.text, (const char *const *)x->names, x->n_names, text, cap);
        free(res.text);
        if (!text) { uint32_t sid = x->segment_id; stt_unlink(x); (void)stt_refuse(c, sid, OCW_ERR_INTERNAL, "out of memory"); continue; }
        if (x->mode == OCW_STT_MODE_PTT || x->mode == OCW_STT_MODE_TRANSCRIPT || !text[0]) {
            stt_send_text(ep, conns, c, x->segment_id, 0, text);
            free(text);
            stt_unlink(x);
            continue;
        }
        if (!ocd_nl_send_rate_ok(c)) {
            uint32_t sid = x->segment_id;
            free(text);
            stt_unlink(x);
            if (stt_refuse(c, sid, OCW_ERR_SEND_RATE_LIMITED, "send rate exceeded") != 0) ocd_nl_conn_close(ep, conns, fd);
            else { ocd_nl_flush_out(c); ocd_nl_update_interest(ep, c); }
            continue;
        }
        ocd_job *j = ocd_job_new(x->thread_root ? OCD_JOB_SEND_REPLY : OCD_JOB_SEND, c->conn_id);
        if (!j || ocd_job_set_body(j, (const uint8_t *)text, strlen(text)) != 0) {
            free(j);   /* nothing else of it was allocated */
            uint32_t sid = x->segment_id;
            free(text);
            stt_unlink(x);
            (void)stt_refuse(c, sid, OCW_ERR_INTERNAL, "out of memory");
            continue;
        }
        j->user_id = c->user_id;
        j->channel_id = x->channel_id;
        j->parent_id = x->thread_root;
        memcpy(j->idem, x->idem, OCD_IDEM_LEN);
        x->text = text;
        x->stage = STT_AT_POST;
        ocd_nl_submit_content(ep, conns, dbw, j, "send", c->conn_id);
    }
}

/* A render the worker finished: record it, then start every connection that was
 * waiting for that handle. A waiter whose connection has gone, or which moved on
 * to something else, is simply dropped. */
/* Renders waiting for memory, by handle: a listener who comes while one waits
 * is told so too (heavy_budget.h). */
#define TTS_QUEUED_MAX 32
static uint8_t g_tts_queued[TTS_QUEUED_MAX][32];
static int     g_n_tts_queued;

static int tts_queued_at(const uint8_t handle[32]) {
    for (int i = 0; i < g_n_tts_queued; i++) if (!memcmp(g_tts_queued[i], handle, 32)) return i;
    return -1;
}

void ocd_nl_deliver_tts_results(int ep, conn **conns, ocd_dbwriter *dbw) {
    ocd_tts_result res;
    while (ocd_nl_tts && ocd_tts_worker_next_result(ocd_nl_tts, &res)) {
        int qi = tts_queued_at(res.handle);
        if (res.status == OCD_TTS_QUEUED) {
            if (qi < 0 && g_n_tts_queued < TTS_QUEUED_MAX) memcpy(g_tts_queued[g_n_tts_queued++], res.handle, 32);
            /* It waits for memory: each listener waiting for it is told, and keeps waiting. */
            for (tts_wait *wt = ocd_nl_tts_waits; wt; wt = wt->next) {
                if (memcmp(wt->handle, res.handle, 32) != 0) continue;
                conn *c = ocd_nl_find_by_id(conns, wt->conn_id);
                if (c) ocd_nl_send_heavy_queued(ep, conns, c, OCW_HEAVY_KIND_TTS, wt->message_id);
            }
            continue;
        }
        if (qi >= 0) memcpy(g_tts_queued[qi], g_tts_queued[--g_n_tts_queued], 32);   /* done waiting */
        if (res.status == OCD_TTS_OK) {
            ocd_job *sj = ocd_job_new(OCD_JOB_TTS_STORE, 0);
            if (sj) {
                memcpy(sj->tts_handle, res.handle, 32);
                sj->tts_model_version = strdup(ocd_nl_tts_engine->version);
                sj->tts_blob_key = strdup(res.key);
                sj->tts_bytes = res.bytes;
                sj->tts_duration_ms = res.duration_ms;
                ocd_dbwriter_submit(dbw, sj);
            }
            tts_fresh *f = sj && strlen(res.key) < OCD_TTS_KEY_MAX ? calloc(1, sizeof *f) : NULL;
            if (f) {                                   /* held until its store answers */
                memcpy(f->handle, res.handle, 32);
                snprintf(f->key, sizeof f->key, "%s", res.key);
                f->bytes = res.bytes;
                f->duration_ms = res.duration_ms;
                f->next = ocd_nl_tts_fresh;
                ocd_nl_tts_fresh = f;
            }
        } else if (res.status == OCD_TTS_FAILED) {
            fprintf(stderr, "tts: render failed: %s\n", res.reason);
        }
        tts_wait **link = &ocd_nl_tts_waits;
        while (*link) {
            tts_wait *wt = *link;
            if (memcmp(wt->handle, res.handle, 32) != 0) { link = &wt->next; continue; }
            *link = wt->next;
            conn *c = ocd_nl_find_by_id(conns, wt->conn_id);
            if (c && c->xfer.state == XFER_AUDIO_AWAIT_RENDER && c->xfer.audio) {
                int fd = c->fd;
                if (res.status == OCD_TTS_OK) {
                    c->xfer.audio_duration_ms = res.duration_ms;
                    c->xfer.state = XFER_NONE;              /* audio_open_blob sets the next one */
                    audio_open_blob(ep, conns, c, res.key, res.bytes);
                } else {
                    ocd_nl_send_transfer_error(c, wt->message_id,
                                        res.status == OCD_TTS_NOTHING ? OCW_ERR_NOT_RENDERABLE
                                                                     : OCW_ERR_TTS_UNAVAILABLE);
                    if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
                }
            }
            free(wt);
        }
    }
}

/* A connection that goes away while its render is in flight leaves no waiter
 * behind: the render still finishes and is cached, it simply has no listener. */
void ocd_nl_tts_drop_waiters(uint64_t conn_id) {
    tts_wait **link = &ocd_nl_tts_waits;
    while (*link) {
        tts_wait *wt = *link;
        if (wt->conn_id == conn_id) { *link = wt->next; free(wt); continue; }
        link = &wt->next;
    }
}

/* Start streaming a stored rendering: open the blob, then AUDIO_INFO and the
 * pump, exactly as an attachment download does (ARCH-69). Returns -1 if the
 * connection was told about a failure instead. */
static int audio_open_blob(int ep, conn **conns, conn *c, const char *key, uint64_t bytes) {
    conn_xfer *x = &c->xfer;
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_R, c->conn_id);
    if (!j || !key || !(j->key = strdup(key))) {
        ocd_xfer_job_free(j);
        int fd = c->fd;
        ocd_nl_send_transfer_error(c, x->audio_message_id, OCW_ERR_INTERNAL);
        if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
        return -1;
    }
    x->remaining = bytes;
    x->next_seq = 0;
    x->state = XFER_DOWN_AWAIT_OPEN;
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, j);
    ocd_nl_update_interest(ep, c);
    return 0;
}

/* Read-aloud's per-connection limit, the shape of ocd_nl_send_rate_ok: a fixed window,
 * counted on the connection, so one client cannot occupy the render worker. */
static int audio_rate_ok(conn *c) {
    uint64_t now = ocd_nl_now_ms();
    if (now - c->audio_win_start >= 60000u) { c->audio_win_start = now; c->audio_count = 0; }
    if (c->audio_count >= (unsigned)OCD_TTS_GETS_PER_MIN) return 0;
    c->audio_count++;
    return 1;
}

/* The engine's voices as one comma-separated string, which is how the dbwriter
 * is told what it may choose from without knowing anything about the model. */
static char *tts_voice_list(void) {
    char buf[512];
    size_t n = 0;
    for (int i = 0; ocd_nl_tts_engine && i < ocd_nl_tts_engine->voices; i++) {
        const char *id = ocd_nl_tts_engine->voice_id ? ocd_nl_tts_engine->voice_id(i) : NULL;
        if (!id) break;
        n += (size_t)snprintf(buf + n, sizeof buf - n, "%s%s", n ? "," : "", id);
        if (n >= sizeof buf) { n = sizeof buf - 1; break; }
    }
    buf[n] = '\0';
    return strdup(buf);
}

/* Read-aloud is not running here -- not built in, or built in with no engine --
 * so a request for speech is refused by name and the connection stays open, the
 * same answer from either build (READ-ALOUD.md §6). Preview is message 0. The
 * frame is ocd_nl_send_transfer_error's, but nothing was started, so a download already
 * running on the connection is left alone. */
static int tts_refuse(conn *c, uint64_t message_id) {
    uint8_t ctxb[8];
    for (int i = 0; i < 8; i++) ctxb[i] = (uint8_t)(message_id >> (56 - 8 * i));
    uint8_t tmp[96]; ocw_wbuf w; ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_error e = { OCW_ERR_TTS_UNAVAILABLE, 0, { ctxb, 8 }, ocw_slice_str("transfer error") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    return ocd_nl_out_append(c, tmp, w.len);
}

int ocd_nl_frame_audio_get(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_audio_get ag;
    if (ocw_decode_audio_get(&p, &ag) != OCW_OK) return -1;
    if (!ocd_nl_tts) {
        if (tts_refuse(c, ag.message_id) != 0) return -1;
        return FRAME_NEXT;
    }
    c->xfer.audio_message_id = ag.message_id;
    /* One transfer at a time on a connection, as for an attachment: the
     * pump and its backpressure are per connection, not per request. */
    if (c->xfer.state != XFER_NONE) {
        c->xfer.audio = 1;
        int rc = ocd_nl_send_transfer_error(c, ag.message_id, OCW_ERR_TRANSFER_PROTOCOL);
        if (rc != 0) return -1;
        return FRAME_NEXT;
    }
    /* A listener plays messages one at a time; this bounds a client that
     * asks for a whole history at once and would occupy the worker. */
    if (!audio_rate_ok(c)) {
        c->xfer.audio = 1;
        int rc = ocd_nl_send_transfer_error(c, ag.message_id, OCW_ERR_TTS_UNAVAILABLE);
        c->xfer.audio = 0;
        if (rc != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_TTS_LOOKUP, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->message_id = ag.message_id;
    j->tts_model_version = strdup(ocd_nl_tts_engine->version);
    j->tts_voices = tts_voice_list();
    j->tts_lang = strdup(ocd_nl_tts_engine->lang ? ocd_nl_tts_engine->lang : "");
    tts_lookup_sent(j);
    ocd_nl_xfer_submit(dbw, &c->xfer, j);
    c->xfer.audio = 1;
    c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
    return FRAME_NEXT;
}

/* Refuse a segment: an ERROR naming it (its id, big-endian, in `context`). */
static int stt_refuse(conn *c, uint32_t segment_id, uint16_t code, const char *why) {
    uint8_t ctx[4] = { (uint8_t)(segment_id >> 24), (uint8_t)(segment_id >> 16),
                       (uint8_t)(segment_id >> 8), (uint8_t)segment_id };
    uint8_t tmp[160]; ocw_wbuf w; ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_error e = { code, 0, { ctx, sizeof ctx }, ocw_slice_str(why) };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    return ocd_nl_out_append(c, tmp, w.len);
}

/* Segments per connection per minute (OCD_STT_SEGS_PER_MIN): free talk sends one
 * every few seconds; this bounds a client sending far faster than anyone talks. */
static int stt_rate_ok(conn *c) {
    uint64_t now = ocd_nl_now_ms();
    if (now - c->stt_win_start >= 60000u) { c->stt_win_start = now; c->stt_count = 0; }
    if (c->stt_count >= (unsigned)OCD_STT_SEGS_PER_MIN) return 0;
    c->stt_count++;
    return 1;
}

static size_t stt_waiting(uint64_t conn_id) {
    size_t n = 0;
    for (stt_pend *p = ocd_nl_stt_pend; p; p = p->next) if (p->conn_id == conn_id) n++;
    return n;
}

static stt_pend *stt_find(uint64_t req) {
    for (stt_pend *p = ocd_nl_stt_pend; p; p = p->next) if (p->req == req) return p;
    return NULL;
}

void ocd_nl_stt_free(stt_pend *p) {
    free(p->pcm);
    for (size_t i = 0; i < p->n_names; i++) free(p->names[i]);
    free(p->names);
    free(p->text);
    free(p);
}

static void stt_unlink(stt_pend *x) {
    for (stt_pend **pp = &ocd_nl_stt_pend; *pp; pp = &(*pp)->next)
        if (*pp == x) { *pp = x->next; ocd_nl_stt_free(x); return; }
}

static void stt_append(stt_pend *x) {
    stt_pend **pp = &ocd_nl_stt_pend;
    while (*pp) pp = &(*pp)->next;
    x->next = NULL;
    *pp = x;
}

/* A connection closed: whatever it had waiting is dropped, audio included. A
 * segment already with the worker comes back to nobody and is freed then --
 * but for a call's transcript, which keeps its words (CALLS.md §8.5). */
void ocd_nl_stt_drop_conn(uint64_t conn_id) {
    for (stt_pend **pp = &ocd_nl_stt_pend; *pp;) {
        stt_pend *x = *pp;
        if (x->conn_id == conn_id && !(x->mode == OCW_STT_MODE_CALL && x->stage == STT_AT_WORKER)) {
            *pp = x->next;
            uint64_t call = x->mode == OCW_STT_MODE_CALL ? x->channel_id : 0;
            ocd_nl_stt_free(x);
            if (call) ocd_nl_call_tr_settle(call);
        }
        else pp = &x->next;
    }
}

size_t ocd_nl_stt_for_call(uint64_t call_id) {
    size_t n = 0;
    for (stt_pend *p = ocd_nl_stt_pend; p; p = p->next) if (p->mode == OCW_STT_MODE_CALL && p->channel_id == call_id) n++;
    return n;
}

/* Voice input (REQ-296-300, ARCH-112): one segment of speech, uploaded
 * whole before anything is done with it. */
int ocd_nl_frame_stt_begin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr;
    ocw_stt_begin sb;
    if (ocw_decode_stt_begin(&p, &sb) != OCW_OK) return -1;
    uint16_t refuse = 0;
    const char *why = "";
    if (!ocd_nl_stt) { refuse = OCW_ERR_STT_UNAVAILABLE; why = "voice input is off"; }
    else if (c->stt_up.active || sb.sample_count == 0 ||
             (sb.mode != OCW_STT_MODE_PTT && sb.mode != OCW_STT_MODE_FREE && sb.mode != OCW_STT_MODE_TRANSCRIPT &&
              sb.mode != OCW_STT_MODE_CALL) ||
             ((sb.mode == OCW_STT_MODE_FREE || sb.mode == OCW_STT_MODE_CALL) && sb.channel_id == 0)) {
        refuse = OCW_ERR_TRANSFER_PROTOCOL; why = "bad segment";
    }
    else if (sb.mode == OCW_STT_MODE_CALL && !ocd_nl_call_tr_may_send(c->conn_id, c->user_id, sb.channel_id)) {
        /* Only a consenting participant's speech, while the call is transcribed. */
        refuse = OCW_ERR_FORBIDDEN; why = "this call is not transcribing your speech";
    }
    else if (sb.sample_count > (uint32_t)OCD_STT_MAX_SECS * OCW_STT_RATE) {
        refuse = OCW_ERR_SEGMENT_TOO_LONG; why = "segment too long";
    }
    else if (sb.mode != OCW_STT_MODE_CALL && sb.channel_id && ocd_nl_pdm_find(sb.channel_id)) {
        refuse = OCW_ERR_FORBIDDEN; why = "voice input is not offered in an encrypted conversation";
    }
    else if (stt_waiting(c->conn_id) >= STT_WAIT_MAX || !stt_rate_ok(c)) {
        refuse = OCW_ERR_STT_UNAVAILABLE; why = "too many segments";
    }
    if (!refuse) {
        c->stt_up.pcm = malloc((size_t)sb.sample_count * sizeof(int16_t));
        if (!c->stt_up.pcm) { refuse = OCW_ERR_STT_UNAVAILABLE; why = "out of memory"; }
    }
    if (refuse) { if (stt_refuse(c, sb.segment_id, refuse, why) != 0) return -1; return FRAME_NEXT; }
    c->stt_up.active = 1;
    c->stt_up.id = sb.segment_id;
    c->stt_up.mode = sb.mode;
    c->stt_up.channel_id = sb.channel_id;
    c->stt_up.thread_root = sb.thread_root;
    memcpy(c->stt_up.idem, sb.idem, OCW_IDEM_SIZE);
    c->stt_up.samples = sb.sample_count;
    c->stt_up.got = 0;
    c->stt_up.next_seq = 0;
    return FRAME_NEXT;
}

int ocd_nl_frame_stt_chunk(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr;
    ocw_stt_chunk sc;
    if (ocw_decode_stt_chunk(&p, &sc) != OCW_OK) return -1;
    if (!c->stt_up.active || sc.segment_id != c->stt_up.id || sc.seq != c->stt_up.next_seq ||
        (sc.data.len & 1) || sc.data.len / 2 > (size_t)(c->stt_up.samples - c->stt_up.got)) {
        /* Out of order or over the declared length: the segment is void. */
        if (c->stt_up.active && sc.segment_id == c->stt_up.id) {
            free(c->stt_up.pcm);
            memset(&c->stt_up, 0, sizeof c->stt_up);
        }
        if (stt_refuse(c, sc.segment_id, OCW_ERR_TRANSFER_PROTOCOL, "bad chunk") != 0) return -1;
        return FRAME_NEXT;
    }
    /* The bytes as they came, little-endian; the worker orders them
     * (stt_worker.h). */
    memcpy(c->stt_up.pcm + c->stt_up.got, sc.data.ptr, sc.data.len);
    c->stt_up.got += (uint32_t)(sc.data.len / 2);
    c->stt_up.next_seq++;
    return FRAME_NEXT;
}

int ocd_nl_frame_stt_end(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_stt_end se;
    if (ocw_decode_stt_end(&p, &se) != OCW_OK) return -1;
    if (!c->stt_up.active || se.segment_id != c->stt_up.id || c->stt_up.got != c->stt_up.samples) {
        if (c->stt_up.active && se.segment_id == c->stt_up.id) {
            free(c->stt_up.pcm);
            memset(&c->stt_up, 0, sizeof c->stt_up);
        }
        if (stt_refuse(c, se.segment_id, OCW_ERR_TRANSFER_PROTOCOL, "incomplete segment") != 0) return -1;
        return FRAME_NEXT;
    }
    stt_pend *x = calloc(1, sizeof *x);
    if (!x) return -1;
    x->req = ++g_stt_req_seq;
    x->conn_id = c->conn_id;
    x->segment_id = c->stt_up.id;
    x->mode = c->stt_up.mode;
    x->channel_id = c->stt_up.channel_id;
    x->thread_root = c->stt_up.thread_root;
    memcpy(x->idem, c->stt_up.idem, OCW_IDEM_SIZE);
    x->pcm = c->stt_up.pcm;
    x->samples = c->stt_up.samples;
    x->user_id = c->user_id;
    x->heard_ms = ocd_nl_wall_ms();
    memset(&c->stt_up, 0, sizeof c->stt_up);
    stt_append(x);
    if (x->channel_id == 0 || x->mode == OCW_STT_MODE_CALL) {
        /* Push to talk with no conversation yet (the New message pane), or a
         * call's transcript, checked when it began: nothing to check and
         * nobody to mention, so straight to the worker. */
        x->stage = STT_AT_WORKER;
        int16_t *pcm = x->pcm;
        x->pcm = NULL;
        if (ocd_stt_worker_submit(ocd_nl_stt, x->req, pcm, x->samples) != 0) {
            uint32_t sid = x->segment_id;
            stt_unlink(x);
            if (stt_refuse(c, sid, OCW_ERR_STT_UNAVAILABLE, "recognizer busy") != 0) return -1;
        }
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_STT_PREP, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = x->channel_id;
    j->stt_mode = x->mode;
    j->stt_req = x->req;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* Hear a voice before choosing it (REQ-292): the voice's audition
 * sentence, downloaded exactly as a message's speech is, as message 0.
 * The same one-transfer rule and the same rate limit apply; there is no
 * read gate, because a preview is nobody's message. */
int ocd_nl_frame_voice_preview_get(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_voice_preview_get vp;
    if (ocw_decode_voice_preview_get(&p, &vp) != OCW_OK) return -1;
    if (!ocd_nl_tts) {
        if (tts_refuse(c, 0) != 0) return -1;
        return FRAME_NEXT;
    }
    if (c->xfer.state != XFER_NONE) {
        /* Busy with another download -- most often the next message being
         * read aloud. Refuse the preview WITHOUT touching that transfer:
         * ocd_nl_send_transfer_error resets the connection's transfer, and would
         * silently abort a listen for the sake of a voice sample. */
        uint8_t ctxb[8] = { 0 };               /* message 0: the preview */
        uint8_t tmp[96]; ocw_wbuf ew; ocw_wbuf_init(&ew, tmp, sizeof tmp);
        ocw_error e = { OCW_ERR_TRANSFER_PROTOCOL, 0, { ctxb, 8 }, ocw_slice_str("transfer busy") };
        ocw_encode_error(&ew, OCW_PROTOCOL_VERSION, &e);
        if (ocd_nl_out_append(c, tmp, ew.len) != 0) return -1;
        return FRAME_NEXT;
    }
    c->xfer.audio_message_id = 0;
    int voice = -1;
    if (ocd_nl_tts && ocd_nl_tts_engine && ocd_nl_tts_engine->voice_id && vp.voice_id.len) {
        for (int i = 0; i < ocd_nl_tts_engine->voices; i++) {
            const char *vid = ocd_nl_tts_engine->voice_id(i);
            if (vid && strlen(vid) == vp.voice_id.len && memcmp(vid, vp.voice_id.ptr, vp.voice_id.len) == 0) {
                voice = i;
                break;
            }
        }
    }
    /* A person's name (REQ-240): their pronunciation, looked up by the writer,
     * in the voice named, or the first when theirs is not one of these. */
    if (vp.user_id && voice < 0 && ocd_nl_tts && ocd_nl_tts_engine && ocd_nl_tts_engine->voices > 0) voice = 0;
    const char *preview = vp.user_id ? "name"
                        : ocd_nl_tts_engine && ocd_nl_tts_engine->preview ? ocd_nl_tts_engine->preview : "";
    int refuse = voice < 0 || !preview[0] ? OCW_ERR_TTS_UNAVAILABLE
               : !audio_rate_ok(c) ? OCW_ERR_TTS_UNAVAILABLE : 0;
    if (refuse) {                              /* nothing in flight to disturb */
        if (ocd_nl_send_transfer_error(c, 0, (uint16_t)refuse) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_TTS_PREVIEW, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->message_id = 0;
    j->tts_voice = (uint8_t)voice;
    j->tts_text = vp.user_id ? NULL : strdup(preview);
    j->target_user_id = vp.user_id;
    j->tts_model_version = strdup(ocd_nl_tts_engine->version);
    tts_lookup_sent(j);
    ocd_nl_xfer_submit(dbw, &c->xfer, j);
    c->xfer.audio = 1;
    c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
    return FRAME_NEXT;
}

void ocd_nl_result_stt_prep(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* The check before recognition (ARCH-112). Refused: the segment is
     * dropped, audio and all, and the speaker told why. Allowed: the member
     * names ride with it and the audio goes to the worker. */
    stt_pend *x = stt_find(r->stt_req);
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!x || !c) { if (x) stt_unlink(x); return; }
    int fd = c->fd;
    if (r->err_code) {
        uint32_t sid = x->segment_id;
        stt_unlink(x);
        if (stt_refuse(c, sid, r->err_code, "segment refused") != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
        ocd_nl_flush_out(c);
        ocd_nl_update_interest(ep, c);
        return;
    }
    x->names = r->stt_names;
    x->n_names = r->n_stt_names;
    r->stt_names = NULL;
    r->n_stt_names = 0;
    x->stage = STT_AT_WORKER;
    int16_t *pcm = x->pcm;
    x->pcm = NULL;
    if (ocd_stt_worker_submit(ocd_nl_stt, x->req, pcm, x->samples) != 0) {
        uint32_t sid = x->segment_id;
        stt_unlink(x);
        if (stt_refuse(c, sid, OCW_ERR_STT_UNAVAILABLE, "recognizer busy") != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
        ocd_nl_flush_out(c);
        ocd_nl_update_interest(ep, c);
    }
}

void ocd_nl_result_tts_meta(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    tts_lookup_answered(r->tts_seq);
    /* Which message this rendering speaks, so it goes when the message
     * ages out (REQ-250). A voice's preview is message 0, nobody's. */
    if (r->message_id) {
        ocd_job *uj = ocd_job_new(OCD_JOB_TTS_USE, 0);
        if (uj) {
            uj->message_id = r->message_id;
            memcpy(uj->tts_handle, r->tts_handle, 32);
            ocd_dbwriter_submit(dbw, uj);
        }
    }
    /* A warming probe has no listener: render what is missing and stop. The
     * point is that the next person to press Play waits for a database read
     * rather than for the model. Missing means not stored, not just
     * finished, and not being rendered now. */
    if (r->tts_warm) {
        int have = r->tts_cached;
        for (const tts_fresh *f = ocd_nl_tts_fresh; f && !have; f = f->next) have = !memcmp(f->handle, r->tts_handle, 32);
        for (const tts_wait *wt = ocd_nl_tts_waits; wt && !have; wt = wt->next) have = !memcmp(wt->handle, r->tts_handle, 32);
        if (!have && ocd_nl_tts)
            ocd_tts_worker_submit(ocd_nl_tts, ++g_tts_req_seq, r->tts_handle, r->tts_voice, r->tts_text);
        return;
    }
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    conn_xfer *x = &c->xfer;
    if (!ocd_nl_xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP || !x->audio) return;
    /* The voice the daemon picked for this author becomes a fact on their
     * profile, written once (REQ-292). */
    if (r->tts_persist && ocd_nl_tts_engine && ocd_nl_tts_engine->voice_id) {
        const char *vid = ocd_nl_tts_engine->voice_id(r->tts_voice);
        ocd_job *vj = vid ? ocd_job_new(OCD_JOB_TTS_VOICE_SET, 0) : NULL;
        if (vj) {
            vj->user_id = r->tts_author_id;
            vj->pf_voice_id = strdup(vid);
            ocd_dbwriter_submit(dbw, vj);
        }
    }
    if (r->tts_cached) {
        /* Already rendered: serve it, and mark it used so the storage sweep
         * evicts the renderings nobody listens to first. */
        ocd_job *tj = ocd_job_new(OCD_JOB_TTS_TOUCH, 0);
        if (tj) {
            memcpy(tj->tts_handle, r->tts_handle, 32);
            tj->tts_model_version = strdup(ocd_nl_tts_engine->version);
            ocd_dbwriter_submit(dbw, tj);
        }
        x->audio_duration_ms = r->tts_duration_ms;
        if (audio_open_blob(ep, conns, c, r->tts_blob_key, r->tts_bytes) != 0) return;
        return;
    }
    for (const tts_fresh *f = ocd_nl_tts_fresh; f; f = f->next)
        if (memcmp(f->handle, r->tts_handle, 32) == 0) {
            x->audio_duration_ms = f->duration_ms;
            audio_open_blob(ep, conns, c, f->key, f->bytes);
            return;
        }
    if (!ocd_nl_tts) { ocd_nl_send_transfer_error(c, r->message_id, OCW_ERR_TTS_UNAVAILABLE); return; }
    /* Not rendered yet. If the same handle is already being rendered for
     * somebody else, wait on it rather than paying for it twice. */
    int in_flight = 0;
    for (tts_wait *wt = ocd_nl_tts_waits; wt; wt = wt->next)
        if (memcmp(wt->handle, r->tts_handle, 32) == 0) { in_flight = 1; break; }
    tts_wait *wait = calloc(1, sizeof *wait);
    if (!wait) { ocd_nl_send_transfer_error(c, r->message_id, OCW_ERR_INTERNAL); return; }
    memcpy(wait->handle, r->tts_handle, 32);
    wait->conn_id = c->conn_id;
    wait->message_id = r->message_id;
    if (!in_flight &&
        ocd_tts_worker_submit(ocd_nl_tts, ++g_tts_req_seq, r->tts_handle, r->tts_voice, r->tts_text) != 0) {
        free(wait);
        ocd_nl_send_transfer_error(c, r->message_id, OCW_ERR_TTS_UNAVAILABLE);   /* the queue is full */
        return;
    }
    wait->next = ocd_nl_tts_waits;
    ocd_nl_tts_waits = wait;
    x->state = XFER_AUDIO_AWAIT_RENDER;
    /* Joining a render that waits for memory: told so now. */
    if (tts_queued_at(r->tts_handle) >= 0) ocd_nl_send_heavy_queued(ep, conns, c, OCW_HEAVY_KIND_TTS, r->message_id);
}

void ocd_nl_result_tts_stored(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)ep; (void)conns; (void)dbw;
    /* The row is written: a lookup sent from now on finds it, and one sent
     * before may not have -- so the copy held for the meantime goes once
     * those are answered. One per store, as one was added per render. */
    for (tts_fresh *f = ocd_nl_tts_fresh; f; f = f->next)
        if (!f->stored && memcmp(f->handle, r->tts_handle, 32) == 0) {
            f->stored = 1;
            f->release_seq = ocd_nl_tts_lookup_seq;
            return;
        }
    tts_fresh_prune();
}

void ocd_nl_result_tts_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    tts_lookup_answered(r->tts_seq);
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    if (ocd_nl_xfer_current(&c->xfer, r) && c->xfer.state == XFER_DOWN_AWAIT_LOOKUP && c->xfer.audio) {
        int fd = c->fd;
        ocd_nl_send_transfer_error(c, r->message_id, r->err_code);
        if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
    }
}
