/* The event loop (netloop.h): calls -- their state and relay, encrypted DMs,
 * and the Recorder (CALLS.md). */

#include "ocd/netloop.priv.h"

static void rec_key_for(void *ctx, uint64_t call_id, uint32_t epoch, uint64_t recipient,
                        const uint8_t sealed[OCW_CALL_SEALED_LEN]);
static void rec_inject(void *ctx, uint64_t call_id, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len);
static void call_drop_token(int ep, conn **conns, const uint8_t *token);
static void call_rec_stop(int ep, conn **conns, call_t *c, uint64_t by, int tell);

__thread ocd_callrec_worker *ocd_nl_callrec;   /* makes stopped recordings (CALLS.md §8) */

__thread int ocd_nl_callrec_fd = -1;          /* its eventfd, in the loop's epoll */

__thread uint64_t ocd_nl_fan_gen;

__thread call_t  *ocd_nl_calls;   /* MAX_CALLS, the loop's own */

/* The writer, for the jobs raised with no frame behind them: a call's record
 * as it changes, and taking a connection's summary requests out of the queue
 * -- both of which can happen as a connection closes. */
__thread ocd_dbwriter *ocd_nl_call_dbw;

uint64_t ocd_nl_relay_silence_ms;

__thread ocd_relay *ocd_nl_relay;

/* How long a lost connection's seat in a call is held for its rejoin
 * (OCD_CALL_REJOIN_GRACE_MS), or a test's shorter time; 0 restores it. */
uint64_t ocd_nl_call_grace_ms;

__thread relay_ctx ocd_nl_relay_ctx;

static const ocd_callrec_io g_rec_io = { rec_key_for, rec_inject, NULL };

/* The engine that makes a recording from its spool, set by main.c when the
 * daemon carries it (CALLREC=1); NULL: nobody records here (CALLS.md §8). */
const struct ocd_callrec_codecs *ocd_nl_callrec_codecs;

/* Recordings made, or not (CALLS.md §8): written to their rows. */
void ocd_nl_deliver_callrec_results(ocd_dbwriter *dbw) {
    ocd_callrec_result res;
    while (ocd_nl_callrec && ocd_callrec_worker_next_result(ocd_nl_callrec, &res)) {
        ocd_job *j = ocd_job_new(OCD_JOB_RECORDING_DONE, 0);
        if (!j) continue;
        j->rec_id = res.rec_id;
        if (res.status == OCD_CALLREC_OK) {
            j->call_spool = strdup(res.key);
            j->exp_bytes = res.bytes;
            j->exp_duration_ms = res.duration_ms;
            memcpy(j->att_sha256, res.sha256, sizeof j->att_sha256);
        } else {
            j->rec_failed = 1;
            ocd_job_set_body(j, res.reason, strlen(res.reason));
        }
        ocd_dbwriter_submit(dbw, j);
    }
}

static uint64_t call_grace_ms(void) {
    uint64_t v = __atomic_load_n(&ocd_nl_call_grace_ms, __ATOMIC_RELAXED);
    return v ? v : OCD_CALL_REJOIN_GRACE_MS;
}

static size_t audio_token_len(void) {
    return ocd_config_get()->audio_token_prefix_len + OCD_AUDIO_TOKEN_RAND;
}

/* The UDP port CALL_JOINED names: the one a front door forwards from, where it
 * is not the one bound. */
static uint16_t audio_advertised_port(void) {
    int adv = ocd_config_get()->audio_advertise_port;
    return adv > 0 ? (uint16_t)adv : ocd_nl_loop_udp_port;
}

static void audio_authorize(uint64_t call_id, uint64_t user_id, uint64_t conn_id,
                            const uint8_t *token) {
    ocd_relay_authorize(ocd_nl_relay, call_id, user_id, conn_id, token, audio_token_len());
}

static void audio_revoke(const uint8_t *token) {
    ocd_relay_revoke(ocd_nl_relay, token, audio_token_len());
}

static void call_drop_token(int ep, conn **conns, const uint8_t *token);

void ocd_nl_relay_gone(void *ctx, const uint8_t *token, size_t len) {
    relay_ctx *rc = ctx;
    if (len == audio_token_len()) call_drop_token(rc->ep, rc->conns, token);
}

/* A packet of a call being recorded, for its Recorder (CALLS.md §8). */
static call_t *call_find(uint64_t call_id);

void ocd_nl_relay_tcp_send(void *ctx, uint64_t conn_id, uint64_t sender, uint16_t seq, uint8_t stream,
                           const uint8_t *ct, size_t len) {
    relay_ctx *rc = ctx;
    conn *c = ocd_nl_find_by_id(rc->conns, conn_id);
    if (!c || ocd_nl_pending_out(c) >= MEDIA_SOFT) return;
    uint8_t buf[OCD_AUDIO_MAX_PACKET + 64];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_media_pkt m = { sender, seq, { ct, len }, stream };
    if (ocw_encode_call_media_down(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return;
    if (ocd_nl_out_append(c, buf, w.len) == 0) ocd_nl_flush_out(c);
}

/* Every call frame goes out through this, as presence does: queued and flushed,
 * but never closing the connection on a failed write. A call fan-out runs inside
 * frame handling, result delivery and ocd_nl_conn_close alike, and closing a connection
 * from there -- perhaps the one whose frame is being handled -- would free it
 * under its caller. A connection that cannot be written is closed by its own
 * next poll event instead. */
void ocd_nl_call_send(int ep, conn *c, const uint8_t *buf, size_t len) {
    ocd_nl_presence_send(ep, c, buf, len);
}

static call_t *call_find(uint64_t call_id) {
    if (!call_id) return NULL;
    for (int i = 0; i < MAX_CALLS; i++)
        if (ocd_nl_calls[i].call_id == call_id) return &ocd_nl_calls[i];
    return NULL;
}

static int call_slots_free(void) {
    int n = 0;
    for (int i = 0; i < MAX_CALLS; i++) if (!ocd_nl_calls[i].call_id) n++;
    return n;
}

/* A call whose row was just made: its starter is its first invitee. NULL when
 * every slot is busy. */
static call_t *call_new(uint64_t call_id, uint64_t starter, uint64_t started_at,
                        const char *subject, uint64_t from_channel) {
    for (int i = 0; i < MAX_CALLS; i++)
        if (ocd_nl_calls[i].call_id == 0) {
            call_t *c = &ocd_nl_calls[i];
            memset(c, 0, sizeof *c);
            c->call_id = call_id;
            c->starter = starter;
            c->started_at = started_at;
            c->from_channel = from_channel;
            snprintf(c->subject, sizeof c->subject, "%s", subject);
            ocd_activity_begin(OCD_BUSY_CALLS);
            return c;
        }
    return NULL;
}

/* A change to the call's record (SCHEMA.md `calls`), written as it happens. */
static void call_log(const call_t *c, uint8_t op, uint64_t user_id) {
    if (!ocd_nl_call_dbw || !c->call_id) return;
    ocd_job *j = ocd_job_new(OCD_JOB_CALL_LOG, 0);
    if (!j) return;
    j->call_id = c->call_id;
    j->call_log = op;
    j->user_id = user_id;
    ocd_dbwriter_submit(ocd_nl_call_dbw, j);
}

static void call_log_event(const call_t *c, uint8_t ev, uint64_t user_id) {
    if (!ocd_nl_call_dbw) return;
    ocd_job *j = ocd_job_new(OCD_JOB_CALL_LOG, 0);
    if (!j) return;
    j->call_id = c->call_id;
    j->call_log = OCD_CALL_LOG_EVENT;
    j->call_event = ev;
    j->user_id = user_id;
    ocd_dbwriter_submit(ocd_nl_call_dbw, j);
}

/* The call a connection is in, and where in it; one at most (CALLS.md §1). */
static call_t *call_of_conn(uint64_t conn_id, int *idx) {
    for (int i = 0; i < MAX_CALLS; i++) {
        call_t *c = &ocd_nl_calls[i];
        if (!c->call_id) continue;
        for (int k = 0; k < c->n; k++)
            if (c->parts[k].conn_id == conn_id) { if (idx) *idx = k; return c; }
    }
    return NULL;
}

static int call_part_of_user(const call_t *c, uint64_t user_id) {
    for (int k = 0; k < c->n; k++) if (c->parts[k].user_id == user_id) return k;
    return -1;
}

/* The people in the call: its participants but the Recorder, which is not
 * counted toward the cap (CALLS.md §8). */
static int call_people(const call_t *c) {
    int n = 0;
    for (int k = 0; k < c->n; k++) if (!c->parts[k].recorder) n++;
    return n;
}

static int call_invited(const call_t *c, uint64_t user_id) {
    for (int k = 0; k < c->n_inv; k++) if (c->invited[k] == user_id) return k;
    return -1;
}

/* Whether connection `conn_id` is sharing a screen in the call (REQ-161). */
static int call_sharing(const call_t *c, uint64_t conn_id) {
    for (int k = 0; conn_id && k < c->n_sharers; k++) if (c->sharers[k] == conn_id) return 1;
    return 0;
}

/* It stops sharing, the others keeping their order: 1 when it was. */
static int call_unshare(call_t *c, uint64_t conn_id) {
    for (int k = 0; conn_id && k < c->n_sharers; k++)
        if (c->sharers[k] == conn_id) {
            memmove(&c->sharers[k], &c->sharers[k + 1], (size_t)(c->n_sharers - k - 1) * sizeof c->sharers[0]);
            c->n_sharers--;
            return 1;
        }
    return 0;
}

/* --- its transcript (REQ-306, CALLS.md §8.5) ------------------------------------ */

static int tr_consents(const call_t *c, uint64_t user) {
    for (int i = 0; i < c->tr_n_consent; i++) if (c->tr_consent[i] == user) return i;
    return -1;
}

static void tr_consent_drop(call_t *c, uint64_t user) {
    int i = tr_consents(c, user);
    if (i >= 0) c->tr_consent[i] = c->tr_consent[--c->tr_n_consent];
}

/* CALL_TRANSCRIPTION to every participant: on, by whom, and whose speech is
 * taken. A run that is stopping is already off to them. */
static void call_send_transcription(int ep, conn **conns, const call_t *c) {
    uint8_t on = c->tr_on && !c->tr_stopping;
    ocw_call_transcription t = { c->call_id, on, on ? c->tr_by : 0, on ? (uint16_t)c->tr_n_consent : 0, c->tr_consent };
    uint8_t buf[64 + 8 * OCW_MAX_CALL_PARTICIPANTS];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_call_transcription(&w, OCW_PROTOCOL_VERSION, &t) != OCW_OK) return;
    for (int k = 0; k < c->n; k++) {
        conn *pc = c->parts[k].conn_id ? ocd_nl_find_by_id(conns, c->parts[k].conn_id) : NULL;
        if (pc) ocd_nl_call_send(ep, pc, buf, w.len);
    }
}

/* A run is over and nothing said in it is still being heard: every line of
 * the call stored, and this run's told in the call's chat, its notes made
 * first when summaries are on. */
static void tr_tell(call_t *c) {
    int told = c->tr_n > c->tr_run_first;
    c->tr_on = c->tr_stopping = 0;
    c->tr_n_consent = 0;
    if (!told || !ocd_nl_call_dbw) return;
    const char *lang = ocd_nl_stt_engine && ocd_nl_stt_engine->lang ? ocd_nl_stt_engine->lang : NULL;
    /* The lines are what was said: checked before they are stored (DLP.md),
     * and the post that tells them waits behind them in the call's lane. */
    ocd_job *tj = ocd_dbwriter_call_transcript_job(c->call_id, lang, c->tr_lines, c->tr_n);
    if (!tj) return;
    tj->user_id = c->tr_by;              /* who has it heard, for the check alone */
    tj->tr_checked = c->tr_checked;      /* the lines checked before: not asked about again */
    uint64_t lane = ocd_nl_dlp_lane_call(c->call_id);
    ocd_nl_submit_content(-1, NULL, ocd_nl_call_dbw, tj, "transcript", lane);
    ocd_nl_submit_after(-1, NULL, ocd_nl_call_dbw,
                        ocd_dbwriter_transcript_post_job(c->call_id, c->tr_by, c->tr_from_ms, ocd_nl_sum_offered(), NULL),
                        lane);
}

int ocd_nl_call_tr_may_send(uint64_t conn_id, uint64_t user_id, uint64_t call_id) {
    call_t *c = call_of_conn(conn_id, NULL);
    return c && c->call_id == call_id && c->tr_on && !c->tr_stopping && tr_consents(c, user_id) >= 0;
}

void ocd_nl_call_tr_heard(int ep, conn **conns, uint64_t call_id, uint64_t speaker, uint64_t heard_ms, size_t samples, const char *text) {
    call_t *c = call_find(call_id);
    if (!c || !c->tr_on || !text || !*text) return;
    if (c->tr_n == c->tr_cap) {
        size_t cap = c->tr_cap ? c->tr_cap * 2 : 64;
        ocd_transcript_line *g = realloc(c->tr_lines, cap * sizeof *g);
        if (!g) return;
        c->tr_lines = g;
        c->tr_cap = cap;
    }
    char *t = strdup(text);
    if (!t) return;
    /* When it was said, from the call's start: it ended as its last chunk
     * came, and lasted as long as its samples. Never before this run. */
    uint64_t end = heard_ms > c->started_at ? heard_ms - c->started_at : 0;
    uint64_t dur = samples * 1000u / OCW_STT_RATE;
    uint64_t start = end > dur ? end - dur : 0;
    if (start < c->tr_from_ms) start = c->tr_from_ms;
    if (end < start) end = start;
    ocd_transcript_line *l = &c->tr_lines[c->tr_n++];
    l->speaker = speaker;
    l->start_ms = (uint32_t)start;
    l->end_ms = (uint32_t)end;
    l->text = t;
    /* Live, to everyone in the call, who are hearing it said: a caption. Not
     * one heard as the transcript stops, which is already off to them. */
    if (c->tr_stopping) return;
    ocw_call_caption cap = { c->call_id, speaker, l->start_ms, ocw_slice_str(t) };
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_call_caption(&w, OCW_PROTOCOL_VERSION, &cap) != OCW_OK) return;
    for (int k = 0; k < c->n; k++) {
        conn *pc = c->parts[k].conn_id ? ocd_nl_find_by_id(conns, c->parts[k].conn_id) : NULL;
        if (pc) ocd_nl_call_send(ep, pc, ocd_nl_enc, w.len);
    }
}

void ocd_nl_call_tr_checked(uint64_t call_id, size_t from, size_t n, char *const *texts, int stored) {
    call_t *c = call_find(call_id);
    if (!c) return;
    if (n > c->tr_n) n = c->tr_n;
    if (from > n) from = n;
    if (stored) {
        /* Replaced: what is kept is the endpoint's, so no later run stores the original. */
        for (size_t i = from; texts && i < n; i++) {
            char *t = strdup(texts[i - from] ? texts[i - from] : "");
            if (!t) continue;
            free(c->tr_lines[i].text);
            c->tr_lines[i].text = t;
        }
        if (n > c->tr_checked) c->tr_checked = n;
        return;
    }
    /* Refused: those lines go, so no later run stores them either. */
    size_t k = n - from;
    for (size_t i = from; i < n; i++) free(c->tr_lines[i].text);
    memmove(c->tr_lines + from, c->tr_lines + n, (c->tr_n - n) * sizeof *c->tr_lines);
    c->tr_n -= k;
    if (c->tr_run_first > from) c->tr_run_first = c->tr_run_first - from > k ? c->tr_run_first - k : from;
    if (c->tr_checked > from) c->tr_checked = from;
}

void ocd_nl_call_tr_settle(uint64_t call_id) {
    call_t *c = call_find(call_id);
    if (c && c->tr_stopping && ocd_nl_stt_for_call(call_id) == 0) tr_tell(c);
}

static void tr_lines_free(ocd_transcript_line *l, size_t n) {
    for (size_t i = 0; i < n; i++) free(l[i].text);
    free(l);
}

/* Take participant `idx` out of the list; a sharer who goes stops sharing, and
 * a consent to the transcript goes with its giver (a rejoin is asked again). */
static void call_remove_part(call_t *c, int idx) {
    tr_consent_drop(c, c->parts[idx].user_id);
    call_unshare(c, c->parts[idx].conn_id);
    c->parts[idx] = c->parts[--c->n];
}

/* The user on connection `conn_id`; 0 for none. */
static uint64_t call_user_of_conn(const call_t *c, uint64_t conn_id) {
    for (int k = 0; conn_id && k < c->n; k++) if (c->parts[k].conn_id == conn_id) return c->parts[k].user_id;
    return 0;
}

/* Who began sharing last, by user; 0 for nobody. */
static uint64_t call_sharer(const call_t *c) {
    return c->n_sharers ? call_user_of_conn(c, c->sharers[c->n_sharers - 1]) : 0;
}

static void call_uninvite(call_t *c, uint64_t user_id) {
    int k = call_invited(c, user_id);
    if (k >= 0) c->invited[k] = c->invited[--c->n_inv];
}

/* The lowest slot no participant holds. A slot is reused only in a later epoch,
 * so a KID (epoch << 8 | slot) never names two senders' keys. */
static uint8_t call_free_slot(const call_t *c) {
    for (int s = 0; s < 256; s++) {
        int used = 0;
        for (int k = 0; k < c->n; k++) if (c->parts[k].slot == s) used = 1;
        if (!used) return (uint8_t)s;
    }
    return 0;   /* unreachable: a call holds at most OCW_MAX_CALL_PARTICIPANTS */
}

/* Who may see and join the call (CALLS.md §1): everyone ever asked, the
 * starter included. Participants are among them, since only they may join. */
int ocd_nl_call_audience(const call_t *c, uint64_t user_id) {
    for (size_t i = 0; i < c->n_invitees; i++) if (c->invitees[i] == user_id) return 1;
    return 0;
}

static int call_add_invitee(call_t *c, uint64_t user_id) {
    if (ocd_nl_call_audience(c, user_id)) return 0;
    if (c->n_invitees == c->cap_invitees) {
        size_t cap = c->cap_invitees ? c->cap_invitees * 2 : 16;
        uint64_t *g = realloc(c->invitees, cap * sizeof *g);
        if (!g) return -1;
        c->invitees = g;
        c->cap_invitees = cap;
    }
    c->invitees[c->n_invitees++] = user_id;
    return 0;
}

size_t ocd_nl_call_encode_state(const call_t *c, int ended, uint8_t *buf, size_t cap) {
    uint64_t parts[OCW_MAX_CALL_PARTICIPANTS];
    int np = 0;
    for (int k = 0; k < c->n; k++) if (!c->parts[k].recorder) parts[np++] = c->parts[k].user_id;
    ocw_call_state st = { c->call_id, ocw_slice_str(c->subject), c->starter, c->started_at, c->from_channel,
                         c->chat_channel, (uint8_t)(!ended && c->rec ? OCW_CALL_STATE_RECORDING : 0),
                         (uint8_t)(ended ? 1 : 0),
                         (uint16_t)(ended ? 0 : np), parts, (uint16_t)(ended ? 0 : c->n_inv), c->invited,
                         ended ? 0 : call_sharer(c),
                         !ended && c->rec ? c->rec_by : 0, 0, { 0 } };
    for (int k = 0; !ended && k < c->n_sharers; k++) {
        uint64_t u = call_user_of_conn(c, c->sharers[k]);
        if (u) st.sharers[st.n_sharers++] = u;
    }
    ocw_wbuf w; ocw_wbuf_init(&w, buf, cap);
    return ocw_encode_call_state(&w, OCW_PROTOCOL_VERSION, &st) == OCW_OK ? w.len : 0;
}

/* Send `buf` to every connection of the users `uids` names that has not had it
 * in this round (`gen`). */
static void call_send_users(int ep, const uint64_t *uids, size_t n, uint64_t gen,
                            const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < n; i++)
        for (conn *pc = ocd_nl_user_head(uids[i]); pc; pc = pc->u_next) {
            if (pc->fan_gen == gen) continue;
            pc->fan_gen = gen;
            ocd_nl_call_send(ep, pc, buf, len);
        }
}

/* CALL_STATE to the call's audience -- its invitees, the starter and every
 * participant among them -- and nobody else (CALLS.md §1), found through the
 * user index rather than by walking every connection, each connection once. A
 * call send never closes a connection (an over-full one misses the frame), so
 * nothing it does can change the lists or the call while they are walked. */
static void call_send_state(int ep, conn **conns, const call_t *c, int ended) {
    (void)conns;
    /* A recording shows the share that began last (CALLS.md §8). */
    if (c->rec && !ended) ocd_callrec_sharer(c->rec, call_sharer(c), ocd_nl_wall_ms());
    uint8_t buf[1536];
    size_t len = ocd_nl_call_encode_state(c, ended, buf, sizeof buf);
    if (!len) return;
    uint64_t gen = ++ocd_nl_fan_gen;
    call_send_users(ep, c->invitees, c->n_invitees, gen, buf, len);
    /* While it is transcribed, its participants -- one who just joined
     * among them -- hear who consents with every change. */
    if (!ended && c->tr_on && !c->tr_stopping) call_send_transcription(ep, conns, c);
}

static void call_fill_parts(const call_t *c, ocw_call_part *out) {
    for (int k = 0; k < c->n; k++) {
        out[k].user_id = c->parts[k].user_id;
        out[k].slot = c->parts[k].slot;
        memcpy(out[k].device_key, c->parts[k].device_key, OCW_CALL_DEVICE_KEY_LEN);
        out[k].codecs = c->parts[k].codecs;
        out[k].flags = (uint8_t)((c->parts[k].detached_ms ? OCW_CALL_PART_AWAY : 0) |
                                 (c->parts[k].camera ? OCW_CALL_PART_CAMERA : 0) |
                                 (c->parts[k].recorder ? OCW_CALL_PART_RECORDER : 0));
    }
}

/* A key the Recorder sealed to a participant, sent as from it. */
static void rec_key_for(void *ctx, uint64_t call_id, uint32_t epoch, uint64_t recipient,
                        const uint8_t sealed[OCW_CALL_SEALED_LEN]) {
    (void)ctx;
    call_t *c = call_find(call_id);
    int k = c ? call_part_of_user(c, recipient) : -1;
    conn *pc = k >= 0 && c->parts[k].conn_id && ocd_nl_rec_conns ? ocd_nl_find_by_id(ocd_nl_rec_conns, c->parts[k].conn_id) : NULL;
    if (!pc) return;
    ocw_call_key_for kf = { call_id, epoch, OCW_CALL_RECORDER_ID, { sealed, OCW_CALL_SEALED_LEN } };
    uint8_t buf[256];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_call_key_for(&w, OCW_PROTOCOL_VERSION, &kf) == OCW_OK) ocd_nl_call_send(ocd_nl_rec_ep, pc, buf, w.len);
}

/* A packet the Recorder puts into the call: a NACK or a keyframe request. */
static void rec_inject(void *ctx, uint64_t call_id, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len) {
    (void)ctx;
    if (ocd_nl_relay) ocd_relay_inject(ocd_nl_relay, call_id, OCW_CALL_RECORDER_ID, seq, stream, ct, len);
}

/* The roster as the Recorder must know it: on every change, and its own key
 * for a new epoch. */
static void call_rec_roster(const call_t *c) {
    if (!c->rec) return;
    ocd_callrec_part rp[OCW_MAX_CALL_PARTICIPANTS];
    uint8_t mine = 0;
    for (int k = 0; k < c->n; k++) {
        rp[k].user = c->parts[k].user_id;
        rp[k].slot = c->parts[k].slot;
        memcpy(rp[k].key, c->parts[k].device_key, OCW_CALL_DEVICE_KEY_LEN);
        if (c->parts[k].recorder) mine = c->parts[k].slot;
    }
    ocd_callrec_roster(c->rec, c->epoch, mine, rp, c->n, &g_rec_io);
}

/* Whether calls may be recorded here: built in, not turned off by an admin,
 * not a public demo, and the relay up to carry calls at all. */
int ocd_nl_recording_offered(void) {
    return ocd_nl_callrec_codecs && ocd_nl_relay && ocd_config_get()->call_recording.enabled &&
           !(ocd_nl_demo_limits && !OCD_DEMO_RECORDING);
}

/* The directory recordings are spooled in, under the data directory. */
static void recordings_dir(char *out, size_t cap) {
    const ocd_config *cfg = ocd_config_get();
    snprintf(out, cap, "%s/recordings", cfg->data_dir ? cfg->data_dir : ".");
}

/* CALL_ROSTER -- the participants, their slots and keys, and the epoch -- to
 * every participant but `except_conn` (0 = all), and to `also_conn` when it is
 * not one: a device its user just moved away from, which sees its slot gone. */
static void call_send_roster(int ep, conn **conns, const call_t *c, uint64_t except_conn, uint64_t also_conn) {
    ocw_call_part parts[OCW_MAX_CALL_PARTICIPANTS];
    uint64_t cids[OCW_MAX_CALL_PARTICIPANTS + 1];
    int nc = 0;
    call_fill_parts(c, parts);
    for (int k = 0; k < c->n; k++) if (c->parts[k].conn_id != except_conn) cids[nc++] = c->parts[k].conn_id;
    if (also_conn) cids[nc++] = also_conn;
    ocw_call_roster ro = { c->call_id, c->epoch, (uint16_t)c->n, parts };
    call_rec_roster(c);
    uint8_t buf[2048];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_call_roster(&w, OCW_PROTOCOL_VERSION, &ro) != OCW_OK) return;
    for (int i = 0; i < nc; i++) {
        conn *pc = ocd_nl_find_by_id(conns, cids[i]);
        if (pc) ocd_nl_call_send(ep, pc, buf, w.len);
    }
}

/* A call is over (REQ-301): its record says how (OCD_CALL_END_*), its audience
 * is told, and every participant is off the relay. A call nobody but its
 * starter joined writes nothing more -- Calls home shows it as missed from its
 * record. The slot is freed before anything is sent, so nothing a send sets
 * off can find the call again. */
void ocd_nl_relay_record(void *ctx, uint64_t call_id, uint64_t sender, uint16_t seq, uint8_t stream,
                         const uint8_t *ct, size_t len) {
    (void)ctx;
    call_t *c = call_find(call_id);
    if (c && c->rec) ocd_callrec_packet(c->rec, sender, seq, stream, ct, len, ocd_nl_wall_ms(), &g_rec_io);
}

/* The Recorders' clocks: what they are missing is asked for again. */
void ocd_nl_call_recorders_tick(void) {
    uint64_t now = ocd_nl_wall_ms();
    for (int i = 0; ocd_nl_calls && i < MAX_CALLS; i++)
        if (ocd_nl_calls[i].call_id && ocd_nl_calls[i].rec) ocd_callrec_tick(ocd_nl_calls[i].rec, now, &g_rec_io);
}

static void call_rec_stop(int ep, conn **conns, call_t *c, uint64_t by, int tell);

static void call_finish(int ep, conn **conns, call_t *c, uint8_t reason) {
    if (c->rec) call_rec_stop(ep, conns, c, c->rec_by, 0);
    /* A transcript is told with what was heard; what was still being heard
     * when the call ended is not waited for. */
    if (c->tr_on) tr_tell(c);
    tr_lines_free(c->tr_lines, c->tr_n);
    c->tr_lines = NULL;
    c->tr_n = c->tr_cap = c->tr_run_first = 0;
    c->tr_checked = 0;
    c->rec_pending = 0;
    call_t done = *c;
    c->call_id = 0;
    ocd_activity_end(OCD_BUSY_CALLS);
    c->invitees = NULL;
    c->n_invitees = c->cap_invitees = 0;
    for (int k = 0; k < done.n; k++) audio_revoke(done.parts[k].token);
    if (ocd_nl_call_dbw) {
        ocd_job *j = ocd_job_new(OCD_JOB_CALL_LOG, 0);
        if (j) {
            j->call_id = done.call_id;
            j->call_log = OCD_CALL_LOG_END;
            j->call_reason = reason;
            ocd_dbwriter_submit(ocd_nl_call_dbw, j);
        }
    }
    call_send_state(ep, conns, &done, 1);
    free(done.invitees);
}

/* Take participant `idx` out of `c`: off the relay, its stay closed, and a new
 * epoch for the rest, who rekey (CALLS.md §5.3). The last one out ends the
 * call. `tell_conn`, when not 0, is a connection that was the participant and
 * is still open -- one the relay swept -- and is sent the roster without it, so
 * it knows it is out and can rejoin (PROTOCOL.md §5.17). */
static void call_drop_tell(int ep, conn **conns, call_t *c, int idx, uint64_t tell_conn) {
    audio_revoke(c->parts[idx].token);
    call_log(c, OCD_CALL_LOG_LEAVE, c->parts[idx].user_id);
    if (call_sharing(c, c->parts[idx].conn_id))
        call_log_event(c, OCW_CALL_EV_SHARE_OFF, c->parts[idx].user_id);
    if (c->parts[idx].camera) call_log_event(c, OCW_CALL_EV_CAMERA_OFF, c->parts[idx].user_id);
    if (c->rec) ocd_callrec_presence(c->rec, c->parts[idx].user_id, 0, ocd_nl_wall_ms());
    call_remove_part(c, idx);
    if (call_people(c) == 0) { call_finish(ep, conns, c, OCD_CALL_END_LEFT); return; }
    c->epoch++;
    uint64_t id = c->call_id;
    call_send_roster(ep, conns, c, 0, tell_conn);
    call_t *cc = call_find(id);
    if (cc) call_send_state(ep, conns, cc, 0);
}

static void call_drop(int ep, conn **conns, call_t *c, int idx) {
    call_drop_tell(ep, conns, c, idx, 0);
}

/* Drop a closed connection from any audio call it was in (REQ-152). Defined
 * below; declared here for ocd_nl_conn_close.
 *
 * A participant's connection went (REQ-152). Its seat is held, not emptied:
 * off the relay, so nothing reaches it, but still in the roster -- marked away,
 * so the others can say so -- for call_grace_ms(): long enough for a client to
 * reconnect and rejoin, which takes the seat back (the join's same-user path)
 * in the same stay. A call whose members all lose their connection together,
 * as a front door's failover does, is still there when they come back. The
 * rest are told in a new epoch, as for any change to the roster; a sharer that
 * goes stops sharing at once. */
void ocd_nl_call_conn_closed(int ep, conn **conns, uint64_t conn_id) {
    int idx;
    call_t *c = call_of_conn(conn_id, &idx);
    if (!c) return;
    call_part *pt = &c->parts[idx];
    audio_revoke(pt->token);
    int was_sharer = call_unshare(c, conn_id);
    if (was_sharer) call_log_event(c, OCW_CALL_EV_SHARE_OFF, pt->user_id);
    if (pt->camera) call_log_event(c, OCW_CALL_EV_CAMERA_OFF, pt->user_id);
    pt->conn_id = 0;
    pt->camera = 0;                  /* a rejoin turns it on again if it wants */
    pt->detached_ms = ocd_nl_now_ms();
    if (!pt->detached_ms) pt->detached_ms = 1;
    c->epoch++;
    call_send_roster(ep, conns, c, 0, 0);
    if (was_sharer) call_send_state(ep, conns, c, 0);
}

/* Seats whose grace has run out are dropped as a leave would be. */
void ocd_nl_call_expire_detached(int ep, conn **conns) {
    uint64_t t = ocd_nl_now_ms(), grace = call_grace_ms();
    for (int i = 0; i < MAX_CALLS; i++) {
        call_t *c = &ocd_nl_calls[i];
        /* A demo's calls last at most twenty minutes (demolimits.h). */
        if (ocd_nl_demo_limits && c->call_id && c->started_at && t - c->started_at >= OCD_DEMO_CALL_MAX_MS) {
            call_finish(ep, conns, c, OCD_CALL_END_ENDED);
            continue;
        }
        for (int k = c->call_id ? c->n - 1 : -1; k >= 0 && c->call_id; k--)
            if (c->parts[k].detached_ms && t - c->parts[k].detached_ms >= grace)
                call_drop(ep, conns, c, k);   /* swaps the last, already seen, into k */
    }
}

/* The relay swept a participant for silence (CALLS.md §3: a client keeps alive
 * every 5 s, so this is one that vanished). */
static void call_drop_token(int ep, conn **conns, const uint8_t *token) {
    for (int i = 0; i < MAX_CALLS; i++) {
        call_t *c = &ocd_nl_calls[i];
        if (!c->call_id) continue;
        for (int k = 0; k < c->n; k++)
            if (memcmp(c->parts[k].token, token, audio_token_len()) == 0) {
                call_drop_tell(ep, conns, c, k, c->parts[k].conn_id);
                return;
            }
    }
}

static void send_call_error(int ep, conn *c, uint16_t code, const char *msg) {
    uint8_t buf[256];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_error e = { code, 0, { NULL, 0 }, ocw_slice_str(msg) };
    if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_call_send(ep, c, buf, w.len);
}

/* Invitations were just made (REQ-302): a push to each invitee's phones, where
 * their notification settings allow it, treated as a mention (ARCH-103). The
 * desktop's toast comes from CALL_STATE, decided by the client that shows it. */
static void call_push_invites(const call_t *c, const uint64_t *uids, int n, uint64_t inviter) {
    for (int i = 0; i < n; i++)
        if (ocd_nl_demo_ok(OCD_DL_PUSH, 0)) ocd_push_notify_call(ocd_nl_cur_push(), c->from_channel, inviter, uids[i]);
}

/* Ask the people in `uids` -- already known to be accounts that may be asked
 * -- who are neither in the call nor asked already, keeping participants plus
 * invitations within the cap (REQ-305). Returns how many were added, left at
 * `added`; or -1, adding none, when they would not fit. Each becomes an
 * invitee for good: declining or leaving does not take that away. */
static int call_add_invites(call_t *c, const uint64_t *uids, size_t n, uint64_t *added) {
    int cap = ocd_config_get()->call_max, na = 0;
    for (size_t i = 0; i < n && na < (int)OCW_MAX_CALL_INVITES; i++) {
        uint64_t u = uids[i];
        if (call_part_of_user(c, u) >= 0 || call_invited(c, u) >= 0) continue;
        int dup = 0;
        for (int k = 0; k < na; k++) if (added[k] == u) dup = 1;
        if (!dup) added[na++] = u;
    }
    if (call_people(c) + c->n_inv + na > cap) return -1;
    for (int k = 0; k < na; k++) {
        if (call_add_invitee(c, added[k]) != 0) { na = k; break; }
        c->invited[c->n_inv++] = added[k];
    }
    return na;
}

/* Who these people are, for the recording's picture: asked of the writer for
 * those the Recorder does not know yet (ocd_callrec_person). */
static void call_rec_people(call_t *c, const uint64_t *users, int n) {
    if (!c->rec || !ocd_nl_call_dbw || n <= 0) return;
    ocd_job *j = ocd_job_new(OCD_JOB_REC_PEOPLE, 0);
    if (!j || !(j->call_uids = calloc((size_t)n, sizeof *j->call_uids))) { ocd_job_free(j); return; }
    j->call_id = c->call_id;
    for (int i = 0; i < n; i++)
        if (users[i] && !ocd_callrec_knows(c->rec, users[i])) j->call_uids[j->n_call_uids++] = users[i];
    if (!j->n_call_uids) { ocd_job_free(j); return; }
    ocd_dbwriter_submit(ocd_nl_call_dbw, j);
}

/* The Recorder joins (CALLS.md §8): its row made, it comes in as a
 * participant of its own -- a slot, its key, marked RECORDER, no connection --
 * at a new epoch, so the devices seal their keys to it from now on and never
 * for anything said before. The relay hands it the call's packets from now. */
static void call_rec_begin(int ep, conn **conns, call_t *c, uint64_t rec_id, uint64_t by) {
    c->rec_pending = 0;
    if (c->rec || c->n >= (int)OCW_MAX_CALL_PARTICIPANTS) return;
    char dir[1200], base[1100];
    recordings_dir(base, sizeof base);
    snprintf(dir, sizeof dir, "%s/%llu", base, (unsigned long long)rec_id);
    c->rec = ocd_callrec_start(c->call_id, rec_id, dir, ocd_nl_wall_ms());
    if (!c->rec) {
        ocd_job *j = ocd_nl_call_dbw ? ocd_job_new(OCD_JOB_RECORDING_STOP, 0) : NULL;
        if (j) { j->rec_id = rec_id; ocd_dbwriter_submit(ocd_nl_call_dbw, j); }
        return;
    }
    c->rec_id = rec_id;
    c->rec_by = by;
    call_part *pt = &c->parts[c->n];
    memset(pt, 0, sizeof *pt);
    pt->user_id = OCW_CALL_RECORDER_ID;
    pt->slot = call_free_slot(c);
    pt->recorder = 1;
    memcpy(pt->device_key, ocd_callrec_public_key(c->rec), OCW_CALL_DEVICE_KEY_LEN);
    c->n++;
    c->epoch++;
    uint64_t now = ocd_nl_wall_ms();
    for (int k = 0; k < c->n; k++) {
        if (c->parts[k].recorder) continue;
        ocd_callrec_presence(c->rec, c->parts[k].user_id, 1, now);
        if (c->parts[k].camera) ocd_callrec_camera(c->rec, c->parts[k].user_id, 1, now);
    }
    if (ocd_nl_relay) ocd_relay_set_recorded(ocd_nl_relay, c->call_id, 1);
    {   /* Everyone in it and everyone asked: who each is, for its picture. */
        uint64_t who[OCW_MAX_CALL_PARTICIPANTS + OCW_MAX_CALL_INVITES];
        int nw = 0;
        for (int k = 0; k < c->n; k++) if (!c->parts[k].recorder) who[nw++] = c->parts[k].user_id;
        for (int k = 0; k < c->n_inv && nw < (int)(sizeof who / sizeof who[0]); k++) who[nw++] = c->invited[k];
        call_rec_people(c, who, nw);
    }
    call_log_event(c, OCW_CALL_EV_RECORD_ON, by);
    call_send_roster(ep, conns, c, 0, 0);   /* the Recorder is given the roster, and makes its key */
    call_send_state(ep, conns, c, 0);
}

/* No recording is made while a test holds it. Memory is the heavy budget's
 * (heavy_budget.h), as for every heavy job. */
static int callrec_gate(void *ctx) {
    (void)ctx;
    return __atomic_load_n(&ocd_nl_callrec_held, __ATOMIC_ACQUIRE);
}

/* The recordings' worker, started if calls may be recorded here and it is not
 * yet: as the loop starts, and when a recording stops after the codecs came
 * (ocd_netloop_set_callrec, after the start). Those waiting from before are
 * asked for and given it. 0 when it runs. */
int ocd_nl_callrec_ensure(int ep, ocd_dbwriter *dbw) {
    if (ocd_nl_callrec) return 0;
    if (!ocd_nl_recording_offered()) return -1;
    char rdir[1100];
    recordings_dir(rdir, sizeof rdir);
    if (mkdir(rdir, 0700) != 0 && errno != EEXIST)
        fprintf(stderr, "callrec: cannot make %s: %s\n", rdir, strerror(errno));
    /* The test seam's is made without its thread: the caller steps it
     * (ocd_netloop_seam_work). */
    ocd_nl_callrec = ocd_nl_seam ? ocd_callrec_worker_new(ocd_nl_callrec_codecs, ocd_nl_blobs, rdir, callrec_gate, NULL)
                       : ocd_callrec_worker_start(ocd_nl_callrec_codecs, ocd_nl_blobs, rdir, callrec_gate, NULL);
    if (!ocd_nl_callrec) {
        fprintf(stderr, "callrec: cannot start the recordings' worker; recordings wait\n");
        return -1;
    }
    ocd_nl_callrec_fd = ocd_callrec_worker_eventfd(ocd_nl_callrec);
    struct epoll_event cev;
    memset(&cev, 0, sizeof cev);
    cev.events = EPOLLIN; cev.data.fd = ocd_nl_callrec_fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, ocd_nl_callrec_fd, &cev);
    ocd_job *pj = dbw ? ocd_job_new(OCD_JOB_RECORDINGS_PENDING, 0) : NULL;
    if (pj) ocd_dbwriter_submit(dbw, pj);
    return 0;
}

/* The Recorder leaves: at a new epoch, so nothing said from now is sealed to
 * it; its keys are wiped, its spool closed, and the recording goes to be
 * processed. `tell`: the rest are sent the roster and the state (not when the
 * call is ending anyway). */
static void call_rec_stop(int ep, conn **conns, call_t *c, uint64_t by, int tell) {
    if (!c->rec) return;
    if (ocd_nl_relay) ocd_relay_set_recorded(ocd_nl_relay, c->call_id, 0);
    for (int k = 0; k < c->n; k++)
        if (c->parts[k].recorder) { c->parts[k] = c->parts[--c->n]; break; }
    ocd_callrec_stop(c->rec);
    c->rec = NULL;
    call_log_event(c, OCW_CALL_EV_RECORD_OFF, by);
    /* The worker first: starting it asks the writer for the recordings an
     * earlier start left unmade, and that question must be answered before
     * this one is marked stopped, or it is found among them and made twice. */
    int worker = ocd_nl_callrec_ensure(ep, ocd_nl_call_dbw) == 0;
    ocd_job *j = ocd_nl_call_dbw ? ocd_job_new(OCD_JOB_RECORDING_STOP, 0) : NULL;
    if (j) { j->rec_id = c->rec_id; ocd_dbwriter_submit(ocd_nl_call_dbw, j); }
    /* Made into the recording now, behind the net loop. */
    char dir[1200], base[1100];
    recordings_dir(base, sizeof base);
    snprintf(dir, sizeof dir, "%s/%llu", base, (unsigned long long)c->rec_id);
    if (worker && ocd_callrec_worker_submit(ocd_nl_callrec, c->rec_id, dir) != 0)
        fprintf(stderr, "callrec: recording %llu waits for the next start: the queue is full\n",
                (unsigned long long)c->rec_id);
    c->rec_id = 0;
    if (!tell) return;
    c->epoch++;
    call_send_roster(ep, conns, c, 0, 0);
    call_send_state(ep, conns, c, 0);
}

/* A subject as a call may have it (CALLS.md §1): not blank, at most
 * OCW_CALL_SUBJECT_MAX bytes. */
static int call_subject_ok(ocw_slice s) {
    if (!s.ptr || s.len > OCW_CALL_SUBJECT_MAX) return 0;
    for (size_t i = 0; i < s.len; i++) if (!isspace((unsigned char)s.ptr[i])) return 1;
    return 0;
}

/* Put connection `jc` in call `c` (CALLS.md §1, PROTOCOL.md §5.17), its user
 * already known to be an invitee: out of any other call first; out of this
 * one and straight back in for a rejoin, with a fresh token and slot -- how a
 * client whose address changed is relayed again; a held seat or another device
 * of the same user taken over, which is the same stay. A new participant is a
 * new stay in the record. */
static void call_join_conn(int ep, conn **conns, call_t *c, conn *jc, const uint8_t *key, uint8_t codecs) {
    uint64_t call_id = c->call_id, jconn = jc->conn_id, uid = jc->user_id;
    int idx;
    call_t *prev = call_of_conn(jconn, &idx);
    int same_stay = 0;
    if (prev == c) {
        audio_revoke(c->parts[idx].token);
        if (call_sharing(c, c->parts[idx].conn_id)) call_log_event(c, OCW_CALL_EV_SHARE_OFF, uid);
        if (c->parts[idx].camera) call_log_event(c, OCW_CALL_EV_CAMERA_OFF, uid);
        call_remove_part(c, idx);
        same_stay = 1;
    } else if (prev) {
        call_drop(ep, conns, prev, idx);
    }
    jc = ocd_nl_find_by_id(conns, jconn);
    c = call_find(call_id);
    if (!c) return;   /* cannot happen: only another call was left */
    if (!jc) { if (call_people(c) == 0) call_finish(ep, conns, c, OCD_CALL_END_LEFT); return; }
    /* The same user on another device moves here (one device per user per
     * call); that device is told by a roster without it. */
    uint64_t moved_from = 0;
    int k = call_part_of_user(c, uid);
    if (k >= 0) {
        moved_from = c->parts[k].conn_id;   /* 0 for a held seat: nobody to tell */
        audio_revoke(c->parts[k].token);
        if (call_sharing(c, c->parts[k].conn_id))
            call_log_event(c, OCW_CALL_EV_SHARE_OFF, uid);
        if (c->parts[k].camera) call_log_event(c, OCW_CALL_EV_CAMERA_OFF, uid);
        call_remove_part(c, k);
        same_stay = 1;
    }
    if (call_people(c) >= ocd_config_get()->call_max) {
        send_call_error(ep, jc, OCW_ERR_CALL_FULL, "the call is full");
        if (same_stay) call_log(c, OCD_CALL_LOG_LEAVE, uid);
        if (call_people(c) == 0) { call_finish(ep, conns, c, OCD_CALL_END_LEFT); return; }
        if (moved_from || same_stay) { c->epoch++; call_send_roster(ep, conns, c, 0, moved_from); call_send_state(ep, conns, c, 0); }
        return;
    }
    uint8_t token[OCD_AUDIO_TOKEN_MAX];
    const ocd_config *acfg = ocd_config_get();
    memcpy(token, acfg->audio_token_prefix, acfg->audio_token_prefix_len);
    if (ocd_rand_bytes(token + acfg->audio_token_prefix_len, OCD_AUDIO_TOKEN_RAND) != 0) {
        if (same_stay) call_log(c, OCD_CALL_LOG_LEAVE, uid);
        if (call_people(c) == 0) call_finish(ep, conns, c, OCD_CALL_END_LEFT);
        send_call_error(ep, jc, OCW_ERR_INTERNAL, "no randomness");
        return;
    }
    call_part *pt = &c->parts[c->n];
    memset(pt, 0, sizeof *pt);
    pt->user_id = uid;
    pt->conn_id = jconn;
    pt->slot = call_free_slot(c);
    memcpy(pt->token, token, audio_token_len());
    memcpy(pt->device_key, key, OCW_CALL_DEVICE_KEY_LEN);
    pt->codecs = codecs;
    c->n++;
    c->epoch++;
    call_uninvite(c, uid);
    if (!same_stay) call_log(c, OCD_CALL_LOG_JOIN, uid);
    if (c->rec) { ocd_callrec_presence(c->rec, uid, 1, ocd_nl_wall_ms()); call_rec_people(c, &uid, 1); }
    /* Register the participant + token with the relay (ARCH-31). */
    audio_authorize(c->call_id, pt->user_id, pt->conn_id, token);
    ocw_call_part parts[OCW_MAX_CALL_PARTICIPANTS];
    call_fill_parts(c, parts);
    ocw_call_joined jd = { c->call_id, audio_advertised_port(), { token, audio_token_len() },
                          pt->slot, c->epoch, c->starter, c->started_at, (uint16_t)c->n, parts };
    uint8_t buf[2048];
    ocw_wbuf jw; ocw_wbuf_init(&jw, buf, sizeof buf);
    if (ocw_encode_call_joined(&jw, OCW_PROTOCOL_VERSION, &jd) == OCW_OK) ocd_nl_call_send(ep, jc, buf, jw.len);
    call_send_roster(ep, conns, c, jconn, moved_from);
    call_send_state(ep, conns, c, 0);
}

int ocd_nl_frame_call_start(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr; (void)p;
    if (ocd_nl_reject_rate(c, 0, "call signalling rate exceeded") != 0) return -1;
    return FRAME_NEXT;
}

int ocd_nl_frame_call_start_2(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)conns; (void)frame; (void)flen; (void)hdr;
    /* A new call (CALLS.md §1): its row is made by the writer, which
     * checks that the starter may read the conversation it is started
     * from, if any, and which of the people named may be asked; the
     * starter joins it when the answer comes back. */
    uint64_t uids[OCW_MAX_CALL_INVITES];
    ocw_call_start cs;
    if (ocw_decode_call_start(&p, &cs, uids, OCW_MAX_CALL_INVITES) != OCW_OK) return -1;
    c->call_gen++;   /* overtakes any start still out */
    if (!call_subject_ok(cs.subject)) {
        send_call_error(ep, c, OCW_ERR_CALL_SUBJECT, "a call needs a subject");
        return FRAME_NEXT;
    }
    if (!ocd_nl_relay) { send_call_error(ep, c, OCW_ERR_CALL_UNAVAILABLE, "calls are unavailable"); return FRAME_NEXT; }
    if (!call_slots_free()) { send_call_error(ep, c, OCW_ERR_CALL_UNAVAILABLE, "too many calls"); return FRAME_NEXT; }
    if (!ocd_nl_demo_ok(OCD_DL_CALL, c->user_id)) {
        if (ocd_nl_demo_refuse(c, NULL, 0, OCD_DL_CALL) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_CALL_START, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = cs.from_channel;
    j->parent_id = cs.from_channel ? cs.from_thread : 0;   /* from a thread: its root (REQ-304) */
    j->gen = c->call_gen;
    memcpy(j->call_key, cs.device_key, OCW_CALL_DEVICE_KEY_LEN);
    j->call_codecs = cs.codecs;
    j->call_subject = malloc(cs.subject.len + 1);
    if (!j->call_subject) { ocd_job_free(j); return -1; }
    memcpy(j->call_subject, cs.subject.ptr, cs.subject.len);
    j->call_subject[cs.subject.len] = '\0';
    /* No more than fit beside the starter, in the order given. */
    uint16_t room = (uint16_t)(ocd_config_get()->call_max > 1 ? ocd_config_get()->call_max - 1 : 0);
    j->n_call_uids = cs.n_invite < room ? cs.n_invite : room;
    if (j->n_call_uids) {
        j->call_uids = malloc(j->n_call_uids * sizeof *j->call_uids);
        if (!j->call_uids) j->n_call_uids = 0;
        else memcpy(j->call_uids, uids, j->n_call_uids * sizeof *j->call_uids);
    }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_join(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* Join a call (CALLS.md §1): only its invitees may. */
    ocw_call_join cj;
    if (ocw_decode_call_join(&p, &cj) != OCW_OK) return -1;
    c->call_gen++;   /* a start still out is overtaken */
    call_t *cc = call_find(cj.call_id);
    if (!cc) { send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "no such call"); return FRAME_NEXT; }
    if (!ocd_nl_call_audience(cc, c->user_id)) {
        send_call_error(ep, c, OCW_ERR_NOT_A_MEMBER, "not invited to this call");
        return FRAME_NEXT;
    }
    if (!ocd_nl_relay) { send_call_error(ep, c, OCW_ERR_CALL_UNAVAILABLE, "calls are unavailable"); return FRAME_NEXT; }
    if (!ocd_nl_demo_ok(OCD_DL_CALL, c->user_id)) {
        if (ocd_nl_demo_refuse(c, NULL, 0, OCD_DL_CALL) != 0) return -1;
        return FRAME_NEXT;
    }
    call_join_conn(ep, conns, cc, c, cj.device_key, cj.codecs);   /* a call send never closes c */
    return FRAME_NEXT;
}

int ocd_nl_frame_call_invite(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)conns; (void)frame; (void)flen; (void)hdr;
    /* A participant asks more people (REQ-302): the writer says which of
     * them may be asked, and the call changes when the answer comes. */
    uint64_t uids[OCW_MAX_CALL_INVITES];
    ocw_call_invite ci;
    if (ocw_decode_call_invite(&p, &ci, uids, OCW_MAX_CALL_INVITES) != OCW_OK) return -1;
    int idx;
    call_t *cc = call_of_conn(c->conn_id, &idx);
    if (!cc || cc->call_id != ci.call_id) { send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "not in this call"); return FRAME_NEXT; }
    if (!ci.count) return FRAME_NEXT;
    ocd_job *j = ocd_job_new(OCD_JOB_CALL_AUTH, c->conn_id);
    if (!j) return -1;
    j->call_op = OCD_CALL_OP_INVITE;
    j->call_id = ci.call_id;
    j->user_id = c->user_id;
    j->call_uids = malloc(ci.count * sizeof *j->call_uids);
    if (!j->call_uids) { ocd_job_free(j); return -1; }
    memcpy(j->call_uids, uids, ci.count * sizeof *j->call_uids);
    j->n_call_uids = ci.count;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_subject(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* Anyone in the call may rename it; the rename is on its timeline. */
    ocw_call_subject su;
    if (ocw_decode_call_subject(&p, &su) != OCW_OK) return -1;
    int idx;
    call_t *cc = call_of_conn(c->conn_id, &idx);
    if (!cc || cc->call_id != su.call_id) { send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "not in this call"); return FRAME_NEXT; }
    if (!call_subject_ok(su.subject)) { send_call_error(ep, c, OCW_ERR_CALL_SUBJECT, "a call needs a subject"); return FRAME_NEXT; }
    memcpy(cc->subject, su.subject.ptr, su.subject.len);
    cc->subject[su.subject.len] = '\0';
    ocd_job *j = ocd_nl_call_dbw ? ocd_job_new(OCD_JOB_CALL_LOG, 0) : NULL;
    if (j) {
        j->call_id = cc->call_id;
        j->call_log = OCD_CALL_LOG_SUBJECT;
        j->user_id = c->user_id;
        j->call_subject = strdup(cc->subject);
        ocd_dbwriter_submit(ocd_nl_call_dbw, j);
    }
    call_send_state(ep, conns, cc, 0);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_record(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)frame; (void)flen; (void)hdr;
    /* Anyone in the call may start or stop recording it (CALLS.md §8),
     * where recording is offered; everyone in it is told. */
    ocw_call_record rc;
    if (ocw_decode_call_record(&p, &rc) != OCW_OK) return -1;
    int idx;
    call_t *cc = call_of_conn(c->conn_id, &idx);
    if (!cc || cc->call_id != rc.call_id) { send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "not in this call"); return FRAME_NEXT; }
    if (!rc.on) { call_rec_stop(ep, conns, cc, c->user_id, 1); return FRAME_NEXT; }
    if (cc->rec || cc->rec_pending) return FRAME_NEXT;
    if (!ocd_nl_recording_offered()) {
        send_call_error(ep, c, OCW_ERR_RECORDING_UNAVAILABLE, "recording is unavailable");
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_RECORDING_START, c->conn_id);
    if (!j) return -1;
    char base[1100];
    recordings_dir(base, sizeof base);
    j->call_id = cc->call_id;
    j->user_id = c->user_id;
    j->call_spool = strdup(base);
    j->call_cap_bytes = ocd_config_get()->call_recording.max_mb * 1024u * 1024u;
    cc->rec_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_history(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    /* Calls home's history and a call's page (CALLS.md §1): the reader
     * answers, to this user's calls only. */
    ocd_job *j;
    if (hdr.msg_type == OCW_MSG_CALL_HISTORY) {
        ocw_call_history ch;
        if (ocw_decode_call_history(&p, &ch) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_CALL_HISTORY, c->conn_id))) return -1;
        j->call_before_ms = ch.before_ms;
        j->call_limit = ch.limit;
    } else {
        ocw_call_detail cd;
        if (ocw_decode_call_detail(&p, &cd) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_CALL_DETAIL, c->conn_id))) return -1;
        j->call_id = cd.call_id;
        j->call_line_from = cd.line_from;
    }
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_delete(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    /* A transcript (an admin's) or a recording (its starter's, or an
     * admin's) deleted; the writer checks who may. */
    ocw_call_delete cd;
    if (ocw_decode_call_delete(&p, &cd) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_CALL_DELETE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->call_id = cd.call_id;
    j->call_del_what = cd.what;
    j->call_del_id = cd.id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_leave(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* Leave THIS call; a leave naming another is a no-op, so a late leave
     * cannot take someone out of the call they moved to. */
    ocw_call_leave cl;
    if (ocw_decode_call_leave(&p, &cl) != OCW_OK) return -1;
    c->call_gen++;   /* a start still out is void */
    int idx;
    call_t *cc = call_of_conn(c->conn_id, &idx);
    if (cc && cc->call_id == cl.call_id) call_drop(ep, conns, cc, idx);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_decline(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    ocw_call_decline cd;
    if (ocw_decode_call_decline(&p, &cd) != OCW_OK) return -1;
    call_t *cc = call_find(cd.call_id);
    if (cc && call_invited(cc, c->user_id) >= 0) {
        call_uninvite(cc, c->user_id);
        call_log(cc, OCD_CALL_LOG_DECLINE, c->user_id);
        call_send_state(ep, conns, cc, 0);
    }
    return FRAME_NEXT;
}

int ocd_nl_frame_call_end(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* The starter ends it for everyone (REQ-301); nobody else may. */
    ocw_call_end ce;
    if (ocw_decode_call_end(&p, &ce) != OCW_OK) return -1;
    call_t *cc = call_find(ce.call_id);
    if (!cc || !ocd_nl_call_audience(cc, c->user_id)) send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "no call here");
    else if (cc->starter != c->user_id) send_call_error(ep, c, OCW_ERR_NOT_CALL_STARTER,
                                                        "only the starter can end the call");
    else call_finish(ep, conns, cc, OCD_CALL_END_ENDED);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_media(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* Media over the connection, when UDP cannot reach the relay: the
     * relay forwards it as it would a datagram (relay.h). Not rate
     * limited beyond what the relay does -- it goes only to the
     * sender's call, and a call is capped. */
    ocw_call_media_pkt cm;
    if (ocw_decode_call_media_up(&p, &cm) != OCW_OK) return -1;
    if (ocd_nl_relay) ocd_relay_from_tcp(ocd_nl_relay, c->conn_id, cm.seq, cm.stream, cm.ct.ptr, cm.ct.len);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_camera(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* Turn a camera on or off (REQ-160): the relay carries its stream
     * only while on, and the others learn it from the roster, which
     * keeps its epoch -- nobody joined or left, so nobody rekeys. */
    ocw_call_camera cam;
    if (ocw_decode_call_camera(&p, &cam) != OCW_OK) return -1;
    int idx;
    call_t *cc = call_of_conn(c->conn_id, &idx);
    if (!cc || cc->call_id != cam.call_id) {
        send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "not in this call");
        return FRAME_NEXT;
    }
    uint8_t on = cam.on ? 1 : 0;
    if (ocd_nl_relay) ocd_relay_set_camera(ocd_nl_relay, c->conn_id, on);
    if (cc->parts[idx].camera != on) {
        cc->parts[idx].camera = on;
        call_log_event(cc, on ? OCW_CALL_EV_CAMERA_ON : OCW_CALL_EV_CAMERA_OFF, c->user_id);
        if (cc->rec) ocd_callrec_camera(cc->rec, c->user_id, on, ocd_nl_wall_ms());
        call_send_roster(ep, conns, cc, 0, 0);
    }
    return FRAME_NEXT;
}

int ocd_nl_frame_call_video_sub(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* Whose cameras the relay sends this participant (REQ-160): a view
     * asks only for the pictures it shows. */
    ocw_call_video_sub vs;
    uint64_t who[OCW_MAX_CALL_PARTICIPANTS];
    if (ocw_decode_call_video_sub(&p, &vs, who, OCW_MAX_CALL_PARTICIPANTS) != OCW_OK) return -1;
    int idx;
    call_t *cc = call_of_conn(c->conn_id, &idx);
    if (!cc || cc->call_id != vs.call_id) {
        send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "not in this call");
        return FRAME_NEXT;
    }
    if (ocd_nl_relay) ocd_relay_subscribe(ocd_nl_relay, c->conn_id, vs.all, vs.users, vs.count);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_transcribe(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* A call's transcript (REQ-306, CALLS.md §8.5): anyone in the call starts
     * it, consenting for themselves, and anyone stops it; each participant
     * allows or refuses their own speech. */
    ocw_call_transcribe t;
    if (ocw_decode_call_transcribe(&p, &t) != OCW_OK) return -1;
    call_t *cc = call_of_conn(c->conn_id, NULL);
    if (!cc || cc->call_id != t.call_id) {
        send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "not in this call");
        return FRAME_NEXT;
    }
    switch (t.action) {
    case OCW_TRANSCRIBE_START:
        if (!ocd_nl_stt) { send_call_error(ep, c, OCW_ERR_STT_UNAVAILABLE, "voice input is off"); return FRAME_NEXT; }
        if (cc->from_channel && ocd_nl_pdm_find(cc->from_channel)) {
            send_call_error(ep, c, OCW_ERR_FORBIDDEN, "an encrypted conversation's call is not transcribed");
            return FRAME_NEXT;
        }
        if (cc->tr_on && !cc->tr_stopping) {                       /* already on: a consent */
            if (tr_consents(cc, c->user_id) < 0) cc->tr_consent[cc->tr_n_consent++] = c->user_id;
            break;
        }
        if (cc->tr_stopping) tr_tell(cc);                           /* the last run, as heard so far */
        cc->tr_on = 1;
        cc->tr_by = c->user_id;
        cc->tr_run_first = cc->tr_n;
        uint64_t now = ocd_nl_wall_ms();
        cc->tr_from_ms = (uint32_t)(now > cc->started_at ? now - cc->started_at : 0);
        cc->tr_consent[0] = c->user_id;
        cc->tr_n_consent = 1;
        break;
    case OCW_TRANSCRIBE_STOP:
        if (!cc->tr_on || cc->tr_stopping) return FRAME_NEXT;
        cc->tr_stopping = 1;
        call_send_transcription(ep, conns, cc);
        ocd_nl_call_tr_settle(cc->call_id);
        return FRAME_NEXT;
    case OCW_TRANSCRIBE_ALLOW:
        if (!cc->tr_on || cc->tr_stopping) return FRAME_NEXT;
        if (tr_consents(cc, c->user_id) < 0) cc->tr_consent[cc->tr_n_consent++] = c->user_id;
        break;
    case OCW_TRANSCRIBE_REFUSE:
        if (tr_consents(cc, c->user_id) < 0) return FRAME_NEXT;
        tr_consent_drop(cc, c->user_id);
        break;
    default:
        return -1;
    }
    call_send_transcription(ep, conns, cc);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_share(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* Start or stop sharing a screen (REQ-161). Up to OCW_MAX_CALL_SHARERS at
     * once, each beside the others; a start past them is refused with
     * SHARE_LIMIT. Starting again, or stopping when not sharing, is a no-op. */
    ocw_call_share sh;
    if (ocw_decode_call_share(&p, &sh) != OCW_OK) return -1;
    int idx;
    call_t *cc = call_of_conn(c->conn_id, &idx);
    if (!cc || cc->call_id != sh.call_id) {
        send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "not in this call");
        return FRAME_NEXT;
    }
    int changed = 0;
    if (sh.on && !call_sharing(cc, c->conn_id)) {
        if (cc->n_sharers >= (int)OCW_MAX_CALL_SHARERS) {
            send_call_error(ep, c, OCW_ERR_SHARE_LIMIT, "four people are sharing already");
            return FRAME_NEXT;
        }
        cc->sharers[cc->n_sharers++] = c->conn_id;
        call_log_event(cc, OCW_CALL_EV_SHARE_ON, c->user_id);
        changed = 1;
    } else if (!sh.on && call_unshare(cc, c->conn_id)) {
        call_log_event(cc, OCW_CALL_EV_SHARE_OFF, c->user_id);
        changed = 1;
    }
    if (changed) call_send_state(ep, conns, cc, 0);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_share_sub(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* Whose shared screen the relay sends this participant (REQ-161): the
     * one its view shows, or every one. */
    ocw_call_share_sub ss;
    if (ocw_decode_call_share_sub(&p, &ss) != OCW_OK) return -1;
    int idx;
    call_t *cc = call_of_conn(c->conn_id, &idx);
    if (!cc || cc->call_id != ss.call_id) {
        send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "not in this call");
        return FRAME_NEXT;
    }
    if (ocd_nl_relay) ocd_relay_share_subscribe(ocd_nl_relay, c->conn_id, ss.sharer);
    return FRAME_NEXT;
}

int ocd_nl_frame_call_key(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)dbw; (void)frame; (void)flen; (void)hdr;
    /* Sealed media keys (ARCH-113): forwarded, unread, from a participant
     * to the other participants it names, for the epoch that is current.
     * A copy for an earlier epoch is stale -- the sender will make one
     * for this epoch from the roster it is about to get -- and dropped. */
    ocw_call_key ck;
    ocw_call_key_entry ents[OCW_MAX_CALL_PARTICIPANTS];
    if (ocw_decode_call_key(&p, &ck, ents, OCW_MAX_CALL_PARTICIPANTS) != OCW_OK) return -1;
    int idx;
    call_t *cc = call_of_conn(c->conn_id, &idx);
    if (!cc || cc->call_id != ck.call_id) {
        send_call_error(ep, c, OCW_ERR_NOT_IN_CALL, "not in this call");
        return FRAME_NEXT;
    }
    if (ck.epoch != cc->epoch) return FRAME_NEXT;
    uint64_t sender = c->user_id;
    uint64_t to_conn[OCW_MAX_CALL_PARTICIPANTS];
    ocw_call_key_for kf[OCW_MAX_CALL_PARTICIPANTS];
    int nk = 0;
    for (uint16_t i = 0; i < ck.count; i++) {
        int r = call_part_of_user(cc, ents[i].recipient);
        if (r < 0 || ents[i].recipient == sender || ents[i].sealed.len != OCW_CALL_SEALED_LEN) continue;
        if (cc->parts[r].recorder) {   /* sealed to the Recorder: opened here, by it alone */
            if (cc->rec) ocd_callrec_key(cc->rec, sender, ck.epoch, ents[i].sealed.ptr, ents[i].sealed.len);
            continue;
        }
        to_conn[nk] = cc->parts[r].conn_id;
        kf[nk] = (ocw_call_key_for){ cc->call_id, cc->epoch, sender, ents[i].sealed };
        nk++;
    }
    for (int i = 0; i < nk; i++) {
        uint8_t buf[256];
        ocw_wbuf kw; ocw_wbuf_init(&kw, buf, sizeof buf);
        if (ocw_encode_call_key_for(&kw, OCW_PROTOCOL_VERSION, &kf[i]) != OCW_OK) continue;
        conn *rc = ocd_nl_find_by_id(conns, to_conn[i]);
        if (rc) ocd_nl_call_send(ep, rc, buf, kw.len);
    }
    return FRAME_NEXT;
}

void ocd_nl_result_call_auth(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* More people asked (REQ-302), by someone in the call, within the cap. */
    conn *jc = ocd_nl_find_by_id(conns, r->conn_id);
    if (!jc || !jc->authed) return;
    int idx;
    call_t *c = call_of_conn(jc->conn_id, &idx);
    if (!c || c->call_id != r->call_id) {
        send_call_error(ep, jc, OCW_ERR_NOT_IN_CALL, "not in this call");
        return;
    }
    uint64_t added[OCW_MAX_CALL_INVITES];
    int na = call_add_invites(c, r->call_uids, r->n_call_uids, added);
    if (na < 0) { send_call_error(ep, jc, OCW_ERR_CALL_FULL, "the call is full"); return; }
    if (na == 0) return;
    ocd_job *lj = ocd_nl_call_dbw ? ocd_job_new(OCD_JOB_CALL_LOG, 0) : NULL;
    if (lj) {
        lj->call_id = c->call_id;
        lj->call_log = OCD_CALL_LOG_INVITE;
        lj->user_id = jc->user_id;
        lj->call_uids = malloc((size_t)na * sizeof *lj->call_uids);
        if (lj->call_uids) { memcpy(lj->call_uids, added, (size_t)na * sizeof *added); lj->n_call_uids = (uint16_t)na; }
        ocd_dbwriter_submit(ocd_nl_call_dbw, lj);
    }
    call_send_state(ep, conns, c, 0);
    call_push_invites(c, added, na, jc->user_id);
}

void ocd_nl_result_call_started(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* A call's row is made (CALLS.md §1). The message it leaves in the
     * conversation it was started from goes to that conversation as any
     * message does, notifying nobody; then the call is held here and its
     * starter put in it -- unless the starter went, or started or joined
     * something else, meanwhile: then nobody is in it and it ends at once. */
    if (r->message_id && r->parent_id) {
        /* From a thread (REQ-304): a reply there, a call's card, and nothing in
         * the channel's main scroll. */
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_thread_reply tr = { .message_id = r->message_id, .channel_id = r->channel_id, .parent_id = r->parent_id,
                               .author_id = r->author_id, .server_time = r->server_time, .reply_count = r->reply_count,
                               .body = { r->body, r->body_len }, .via = ocw_slice_str(""),
                               .kind = OCW_MSG_KIND_CALL, .call_id = r->call_id };
        ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &tr);
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
        ocd_nl_fanout_actions(ep, conns, r);
    } else if (r->message_id) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_slice body = { r->body, r->body_len };
        ocw_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, OCW_MSG_KIND_CALL,
                           body, 0, {{0}}, {0}, 0, 0, r->call_id, {0}, {0} };
        ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &b);
        size_t blen = w.len;
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
        ocd_nl_fanout_actions(ep, conns, r);   /* "not an action", as every live message is answered (ARCH-115) */
    }
    conn *jc = ocd_nl_find_by_id(conns, r->conn_id);
    call_t *c = NULL;
    if (jc && jc->authed && r->gen == jc->call_gen && ocd_nl_relay)
        c = call_new(r->call_id, r->user_id, r->server_time, "", r->channel_id);
    if (!c) {
        if (ocd_nl_call_dbw) {
            ocd_job *ej = ocd_job_new(OCD_JOB_CALL_LOG, 0);
            if (ej) { ej->call_id = r->call_id; ej->call_log = OCD_CALL_LOG_END; ej->call_reason = OCD_CALL_END_LEFT;
                      ocd_dbwriter_submit(ocd_nl_call_dbw, ej); }
        }
        if (jc && jc->authed && r->gen == jc->call_gen)
            send_call_error(ep, jc, OCW_ERR_CALL_UNAVAILABLE, ocd_nl_relay ? "too many calls" : "calls are unavailable");
        return;
    }
    if (r->call_subject) snprintf(c->subject, sizeof c->subject, "%s", r->call_subject);
    c->chat_channel = r->call_chat;
    call_add_invitee(c, r->user_id);
    uint64_t added[OCW_MAX_CALL_INVITES];
    int na = r->n_call_uids ? call_add_invites(c, r->call_uids, r->n_call_uids, added) : 0;
    if (na < 0) na = 0;   /* the writer took no more than fit beside the starter */
    call_join_conn(ep, conns, c, jc, r->call_key, r->call_codecs);
    c = call_find(r->call_id);
    if (c && na > 0) call_push_invites(c, added, na, r->user_id);
}

void ocd_nl_result_call_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    if (r->err_code == OCW_ERR_RECORDING_UNAVAILABLE) {   /* the recordings' space is used up */
        call_t *rc = call_find(r->call_id);
        if (rc) rc->rec_pending = 0;
    }
    conn *jc = ocd_nl_find_by_id(conns, r->conn_id);
    if (!jc) return;
    if (r->gen && r->gen != jc->call_gen) return;   /* a start overtaken: nobody is waiting */
    send_call_error(ep, jc, r->err_code, r->err_code == OCW_ERR_CALL_SUBJECT ? "a call needs a subject"
                                       : r->err_code == OCW_ERR_RECORDING_UNAVAILABLE ? "recording is unavailable"
                                       : r->err_code == OCW_ERR_NOT_A_MEMBER ? "not invited to this call"
                                                                            : "call refused");
}

void ocd_nl_result_recording_started(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* The recording's row is made: the Recorder joins, if the call still
     * wants it; otherwise the row is closed as stopped, with nothing in it. */
    call_t *c = call_find(r->call_id);
    if (c && c->rec_pending && !c->rec) {
        call_rec_begin(ep, conns, c, r->rec_id, r->user_id);
    } else if (ocd_nl_call_dbw) {
        ocd_job *j = ocd_job_new(OCD_JOB_RECORDING_STOP, 0);
        if (j) { j->rec_id = r->rec_id; ocd_dbwriter_submit(ocd_nl_call_dbw, j); }
    }
}

void ocd_nl_result_rec_people(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)ep; (void)conns; (void)dbw;
    call_t *c = call_find(r->call_id);
    for (size_t i = 0; c && c->rec && i < r->n_rec_people; i++)
        ocd_callrec_person(c->rec, r->rec_people[i].user, r->rec_people[i].name, r->rec_people[i].avatar_key);
}

void ocd_nl_result_recordings_pending(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)ep; (void)conns; (void)dbw;
    /* Recordings the daemon stopped before making: made now. */
    for (size_t i = 0; ocd_nl_callrec && i < r->n_recs; i++)
        ocd_callrec_worker_submit(ocd_nl_callrec, r->rec_ids[i], r->rec_spools[i]);
}

void ocd_nl_result_recording_done(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* The recording, in the call's chat: its people are sent the message
     * carrying it, as any message with a file. */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice body = { r->body, r->body_len };
    ocw_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, OCW_MSG_KIND_MESSAGE,
                       body, 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
    ocd_nl_broadcast_set_attach(&b, r->attach, r->n_attach);
    ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &b);
    size_t blen = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
    ocd_nl_fanout_actions(ep, conns, r);
}

void ocd_nl_result_call_frame(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* An answer the writer encoded whole: Calls home's history or a call's page. */
    conn *jc = ocd_nl_find_by_id(conns, r->conn_id);
    if (jc && r->frame) ocd_nl_call_send(ep, jc, r->frame, r->frame_len);
}

void ocd_nl_result_call_deleted(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Gone from the call's page: every connection of its people is told, the
     * deleter's too, and a recording's bytes go off-thread. */
    ocw_call_delete cd = { r->call_id, r->call_del_what, r->call_del_id };
    uint8_t buf[64];
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_call_delete(&w, OCW_PROTOCOL_VERSION, OCW_MSG_CALL_DELETED, &cd) == OCW_OK) {
        uint64_t gen = ++ocd_nl_fan_gen;
        call_send_users(ep, r->members, r->n_members, gen, buf, w.len);
        conn *dc = ocd_nl_find_by_id(conns, r->conn_id);
        if (dc && dc->fan_gen != gen) ocd_nl_call_send(ep, dc, buf, w.len);
    }
    for (size_t i = 0; i < r->n_reclaim; i++) {
        ocd_xfer_job *dj = ocd_xfer_job_new(OCD_XFER_DELETE, 0);
        if (!dj) break;
        dj->key = strdup(r->reclaim[i].storage_key ? r->reclaim[i].storage_key : "");
        dj->attachment_id = r->reclaim[i].attachment_id;
        if (!dj->key) { ocd_xfer_job_free(dj); break; }
        ocd_xferpool_submit(ocd_nl_xfers, dj);
    }
}

void ocd_nl_result_call_event(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* A call's message, brought up to date as the call is renamed or ends
     * (CALLS.md §1): to the conversation's connected members, as an edit
     * of the daemon's own. */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice body = { r->body, r->body_len };
    ocw_msg_edited m = { r->message_id, r->channel_id, r->author_id, r->server_time, body };
    ocw_encode_msg_edited(&w, OCW_PROTOCOL_VERSION, &m);
    size_t blen = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
    ocd_nl_fanout_actions(ep, conns, r);   /* "not an action", as every live message frame is answered (ARCH-115) */
}
