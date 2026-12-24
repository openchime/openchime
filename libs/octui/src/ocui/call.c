/*
 * OpenChime TUI — taking part in calls (call.h).
 */

#include "ocui/call.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ocui/dictate.h"     /* how long a held key may go unseen */

/* --- occ_call_engine behind the table ------------------------------------------------ */

static void *eng_open(void) {
    occ_call_engine_opts o;
    memset(&o, 0, sizeof o);
    o.noise_suppression = 1;
    return occ_call_engine_new(&o);
}
static void eng_close(void *e)                     { occ_call_engine_free(e); }
static void eng_mute(void *e, int m)               { occ_call_engine_set_mute(e, m); }
static int  eng_muted(void *e)                     { return occ_call_engine_muted(e); }
static void eng_ptt(void *e, int h)                { occ_call_engine_set_ptt(e, h); }
static void eng_stats(void *e, occ_call_stats *s)  { occ_call_engine_stats(e, s); }
static int  eng_gated(void *e)                     { return occ_call_engine_recording_gated(e); }
static void eng_ack(void *e)                       { occ_call_engine_ack_recording(e); }

const ocui_engine_ops ocui_engine_occ = { eng_open, eng_close, eng_mute, eng_muted, eng_ptt, eng_stats, eng_gated, eng_ack,
                                          occ_call_engine_media };

/* --- the call -------------------------------------------------------------------------- */

static const oca_model *model(const ocui_call *c) { return c->ops ? c->src.model(c->src.ctx) : NULL; }

static void note(ocui_call *c, const char *s) { snprintf(c->note, sizeof c->note, "%s", s); }

void ocui_call_init(ocui_call *c, const ocui_engine_ops *ops, const ocui_call_src *src) {
    memset(c, 0, sizeof *c);
    c->ops = ops;
    c->src = *src;
    const oca_model *m = model(c);
    if (m) c->errors_seen = m->call_error_seq;
}

int ocui_call_in(const ocui_call *c) {
    const oca_model *m = model(c);
    return m && (m->in_call || m->call_rejoining || m->call_pending);
}

/* The engine, plugged into the core before it is asked for a call. */
static int claim(ocui_call *c) {
    const oca_model *m = model(c);
    if (!m) return 0;
    if (!oca_model_calls_available(m)) { note(c, "Calls aren't available on this workspace."); return 0; }
    if (!c->engine && !(c->engine = c->ops->open())) { note(c, "The call could not be started."); return 0; }
    c->src.set_media(c->src.ctx, c->ops->media(), c->engine);
    c->note[0] = '\0';
    return 1;
}

void ocui_call_start(ocui_call *c, uint64_t from, const char *subject, const uint64_t *who, int n) {
    if (ocui_call_in(c)) { note(c, "You are in a call already. Leave it first."); return; }
    if (claim(c)) c->src.start(c->src.ctx, from, subject, who, n);
}

void ocui_call_join(ocui_call *c, uint64_t id) {
    const oca_model *m = model(c);
    if (!m || !id || (m->in_call && m->call.call_id == id)) return;
    if (!claim(c)) return;
    if (m->in_call || m->call_rejoining) c->src.leave(c->src.ctx, m->call.call_id);
    c->src.join(c->src.ctx, id);
}

void ocui_call_leave(ocui_call *c) {
    const oca_model *m = model(c);
    if (m && (m->in_call || m->call_rejoining)) c->src.leave(c->src.ctx, m->call.call_id);
}

void ocui_call_decline(ocui_call *c, uint64_t id) { if (c->ops && id) c->src.decline(c->src.ctx, id); }

void ocui_call_mute_toggle(ocui_call *c) {
    if (ocui_call_in(c) && c->engine) c->ops->set_mute(c->engine, !c->ops->muted(c->engine));
}

void ocui_call_talk(ocui_call *c, uint64_t now_ms) {
    if (!ocui_call_in(c) || !c->engine) return;
    c->key_ms = now_ms;
    if (c->ptt) { c->repeating = 1; return; }
    c->ptt = 1;
    c->repeating = 0;
    c->ops->set_ptt(c->engine, 1);
}

int  ocui_call_gated(const ocui_call *c) { return ocui_call_in(c) && c->engine && c->ops->gated(c->engine); }
void ocui_call_ack(ocui_call *c) { if (ocui_call_gated(c)) c->ops->ack(c->engine); }

static const char *refusal(uint16_t code) {
    switch (code) {
    case OCW_ERR_CALL_FULL:        return "That call is full.";
    case OCW_ERR_CALL_UNAVAILABLE: return "Calls are not available right now.";
    case OCW_ERR_CALLS_RESTRICTED: return "Only some people can start calls from this channel.";
    case OCW_ERR_CALL_SUBJECT:     return "That subject can't be used.";
    case OCW_ERR_NOT_IN_CALL:      return "That call is over.";
    default:                       return "The call was refused.";
    }
}

int ocui_call_tick(ocui_call *c, uint64_t now_ms) {
    const oca_model *m = model(c);
    int changed = 0;
    if (!m) return 0;
    if (c->ptt && (!ocui_call_in(c) || now_ms - c->key_ms > (c->repeating ? OCUI_TALK_REPEAT_MS : OCUI_TALK_FIRST_MS))) {
        c->ptt = 0;
        if (c->engine) c->ops->set_ptt(c->engine, 0);
        changed = 1;
    }
    if (m->call_error_seq != c->errors_seen) {
        c->errors_seen = m->call_error_seq;
        note(c, refusal(m->call_error));
        changed = 1;
    }
    int in = ocui_call_in(c);
    if (in != c->was_in) {
        c->was_in = in;
        changed = 1;
        /* Each call starts as the last did not leave it: heard. */
        if (!in && c->engine) c->ops->set_mute(c->engine, 0);
    }
    return changed;
}

uint64_t ocui_call_invitation(const ocui_call *c) {
    const oca_model *m = model(c);
    for (size_t i = 0; m && i < m->n_calls; i++)
        if (!m->calls[i].ended && oca_model_call_invited(&m->calls[i], m->user_id) && !(m->in_call && m->call.call_id == m->calls[i].call_id))
            return m->calls[i].call_id;
    return 0;
}

static void put(char *out, size_t cap, size_t *at, const char *fmt, ...) {
    va_list ap;
    if (*at + 1 >= cap) return;
    va_start(ap, fmt);
    int n = vsnprintf(out + *at, cap - *at, fmt, ap);
    va_end(ap);
    if (n > 0) *at = *at + (size_t)n < cap ? *at + (size_t)n : cap - 1;
}

static const char *name_of(const oca_model *m, uint64_t uid) {
    const char *n = oca_model_user_name((oca_model *)m, uid);
    return n && n[0] ? n : "someone";
}

int ocui_call_invite_line(const ocui_call *c, char *out, size_t cap) {
    const oca_model *m = model(c);
    uint64_t id = ocui_call_invitation(c);
    const oca_call_view *v = id ? oca_model_call(m, id) : NULL;
    size_t at = 0;
    if (cap) out[0] = '\0';
    if (!v) return 0;
    put(out, cap, &at, "%s is calling%s%s. Ctrl+Y answer, Ctrl+N decline.", name_of(m, v->starter), v->subject[0] ? ": " : "", v->subject);
    return 1;
}

int ocui_call_line(const ocui_call *c, uint64_t now_ms, char *out, size_t cap) {
    const oca_model *m = model(c);
    size_t at = 0;
    if (cap) out[0] = '\0';
    if (!m || !ocui_call_in(c)) return 0;
    const oca_call_view *v = &m->call;
    if (!m->in_call) {
        put(out, cap, &at, m->call_rejoining ? "Reconnecting to the call\xE2\x80\xA6" : "Calling\xE2\x80\xA6");
        return 1;
    }
    if (ocui_call_gated(c)) {
        put(out, cap, &at, "This call is being recorded. Nothing of yours is sent until you press Ctrl+Y; Ctrl+E leaves.");
        return 1;
    }
    uint64_t s = v->started_at && now_ms > v->started_at ? (now_ms - v->started_at) / 1000 : 0;
    put(out, cap, &at, "In a call%s%s, ", v->subject[0] ? ": " : "", v->subject);
    if (s >= 3600) put(out, cap, &at, "%u:%02u:%02u.", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    else           put(out, cap, &at, "%u:%02u.", (unsigned)(s / 60), (unsigned)(s % 60));
    if (v->recording) put(out, cap, &at, " Recording.");
    static occ_call_stats st;
    memset(&st, 0, sizeof st);
    if (c->engine) c->ops->stats(c->engine, &st);
    if (st.mic_error)     put(out, cap, &at, " The microphone could not be opened: you can listen, but not be heard.");
    if (st.speaker_error) put(out, cap, &at, " The speaker could not be opened.");
    int shown = 0;
    for (int i = 0; i < v->n_parts; i++) {
        if (v->recorder[i]) continue;                  /* the recording is no one in it */
        const char *mark = "";
        if (v->parts[i] == m->user_id) {
            mark = st.muted ? (c->ptt ? " (you, talking)" : " (you, muted)") : st.speaking ? " (you, speaking)" : " (you)";
        } else if (v->away[i]) {
            mark = " (reconnecting)";
        } else {
            for (int k = 0; k < st.n_peers; k++)
                if (st.peers[k].user_id == v->parts[i]) mark = st.peers[k].muted ? " (muted)" : st.peers[k].speaking ? " (speaking)" : "";
        }
        put(out, cap, &at, "%s%s%s", shown++ ? ", " : " ", name_of(m, v->parts[i]), mark);
    }
    put(out, cap, &at, ".");
    /* What was said last, while it is transcribed and captions are on. */
    if (c->captions && v->tr_on && m->n_captions) {
        const char *t = m->captions[m->n_captions - 1].text;
        put(out, cap, &at, " %s: %s", name_of(m, m->captions[m->n_captions - 1].speaker), t);
        return 1;
    }
    if (v->tr_on) put(out, cap, &at, " Transcribed.");
    for (int i = 0; i < v->n_sharers; i++)
        if (v->sharers[i] != m->user_id) put(out, cap, &at, " %s is sharing their screen.", name_of(m, v->sharers[i]));
    return 1;
}

const char *ocui_call_note(const ocui_call *c) { return c->note; }

int ocui_call_candidates(const oca_model *m, uint64_t from, uint64_t *out, int cap) {
    const oca_channel *c = oca_model_channel((oca_model *)m, from);
    uint64_t all[512];
    int n = 0;
    if (cap > (int)OCW_MAX_CALL_PARTICIPANTS - 1) cap = (int)OCW_MAX_CALL_PARTICIPANTS - 1;
    if (!c) return 0;
    if (c->kind == OCW_CHANNEL_KIND_DM) {
        if (c->n_peers) for (int i = 0; i < c->n_peers; i++) all[n++] = c->peers[i];
        else all[n++] = c->peer_id;
    } else {
        for (size_t i = c->n_msgs; i-- > 0 && n < 256; ) all[n++] = c->msgs[i].author_id;
        if (m->chanmem_channel == from)
            for (size_t i = 0; i < m->n_chanmem && n < 512; i++) all[n++] = m->chanmem[i].user_id;
    }
    int k = 0;
    for (int i = 0; i < n && k < cap; i++) {
        int skip = !all[i] || all[i] == m->user_id || oca_model_is_workspace_sender(m, all[i]) || oca_model_user_is_agent(m, all[i]);
        for (int j = 0; j < k && !skip; j++) skip = out[j] == all[i];
        if (!skip) out[k++] = all[i];
    }
    return k;
}

void ocui_call_subject(const oca_model *m, uint64_t from, char *out, size_t cap) {
    const oca_channel *c = oca_model_channel((oca_model *)m, from);
    if (cap) out[0] = '\0';
    if (!c) return;
    if (c->kind != OCW_CHANNEL_KIND_DM) snprintf(out, cap, "%s", c->name ? c->name : "");
    else if (!c->n_peers) snprintf(out, cap, "Call with %s", name_of(m, c->peer_id));
    else snprintf(out, cap, "Group call");
}

void ocui_call_drop(ocui_call *c) {
    if (!c->ops) return;
    ocui_call_leave(c);
    if (c->engine) {
        c->src.set_media(c->src.ctx, NULL, NULL);      /* nothing calls into it once this returns */
        c->ops->close(c->engine);
    }
    memset(c, 0, sizeof *c);
}
