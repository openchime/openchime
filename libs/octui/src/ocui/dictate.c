/*
 * OpenChime TUI — voice input in the composer (dictate.h).
 */

#include "ocui/dictate.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocvo/dictate.h"
#include "ocw/protocol.h"

/* --- ocvo_dictate behind the table ------------------------------------------------ */

static void *voc_start(ocui_dictate_out out, void *ctx, uint8_t mode, uint64_t channel_id, uint64_t thread_root,
                       uint32_t max_ms, int *err) {
    return ocvo_dictate_start(out, ctx, mode, channel_id, thread_root, NULL, max_ms, err);
}
static void voc_stop(void *s, int send_rest) { ocvo_dictate_stop(s, send_rest); }
static int  voc_speaking(void *s)            { return ocvo_dictate_speaking(s); }

const ocui_mic_ops ocui_mic_ocvo = { voc_start, voc_stop, voc_speaking };

/* --- the session -------------------------------------------------------------------- */

void ocui_dictate_init(ocui_dictate *d, const ocui_mic_ops *mic, const ocui_dictate_src *src) {
    memset(d, 0, sizeof *d);
    d->mic = mic;
    d->src = *src;
    uint16_t code = 0;
    d->refused_seen = src->refused(src->ctx, &code);
    d->answered_from = src->answered(src->ctx);
}

/* Utterances sent and not yet answered. */
static unsigned waiting(const ocui_dictate *d) {
    unsigned sent = atomic_load(&((ocui_dictate *)d)->sent), back = d->src.answered(d->src.ctx) - d->answered_from;
    return back < sent ? sent - back : 0;
}

static int say(ocui_dictate *d, const char *s) {
    if (!strcmp(s, d->status)) return 0;
    snprintf(d->status, sizeof d->status, "%s", s);
    return 1;
}

/* The line as things stand. What went wrong stays until there is something newer. */
static int restate(ocui_dictate *d) {
    if (d->session) {
        int hears = d->mic->speaking(d->session);
        if (d->mode == OCW_STT_MODE_FREE) return say(d, hears ? "Free talk: on, hearing you" : "Free talk: on, each thing you say is posted");
        return say(d, hears ? "Voice input: listening, hearing you" : "Voice input: listening");
    }
    if (waiting(d)) return say(d, "Voice input: recognizing");
    if (!strncmp(d->status, "Voice input:", 12) || !strncmp(d->status, "Free talk: on", 13))
        return say(d, !strncmp(d->status, "Free talk", 9) ? "Free talk: off" : "");
    return 0;
}

static void on_utterance(void *ctx, uint8_t mode, uint64_t channel_id, uint64_t thread_root, const int16_t *pcm, size_t samples) {
    ocui_dictate *d = ctx;
    atomic_fetch_add(&d->sent, 1);
    d->src.send(d->src.ctx, mode, channel_id, thread_root, pcm, samples);
}

static void end_session(ocui_dictate *d, int send_rest) {
    void *s = d->session;
    d->session = NULL;
    if (s) d->mic->stop(s, send_rest);
}

/* Why the microphone did not open, with where to look. */
static const char *mic_why(int err) {
    switch (err) {
    case OCVO_DICTATE_DENIED:   return "The system does not let this program use the microphone.";
    case OCVO_DICTATE_NODEVICE: return "No microphone was found.";
    case OCVO_DICTATE_BUSY:     return "The microphone is in use.";
    default:                    return "The microphone could not be opened.";
    }
}

static const char *refusal(uint16_t code) {
    switch (code) {
    case OCW_ERR_SEGMENT_TOO_LONG:  return "That was too long to recognize in one piece.";
    case OCW_ERR_STT_UNAVAILABLE:   return "Voice input is unavailable right now.";
    case OCW_ERR_NOT_A_MEMBER:      return "You are not a member of this channel.";
    case OCW_ERR_UNKNOWN_CHANNEL:   return "This conversation no longer exists.";
    case OCW_ERR_CHANNEL_ARCHIVED:  return "This channel is archived: it is read-only.";
    case OCW_ERR_SEND_RATE_LIMITED: return "Sending too fast. That piece was not posted.";
    default:                        return "What you said could not be recognized.";
    }
}

static int begin(ocui_dictate *d, uint8_t mode, uint64_t channel, uint64_t root) {
    if (!d->src.available(d->src.ctx)) { say(d, "Voice input isn't available on this workspace."); return 0; }
    if (!channel) { say(d, "Open a conversation first."); return 0; }
    if (mode == OCW_STT_MODE_FREE && !d->src.may_free(d->src.ctx, channel)) { say(d, "You cannot post here, so there is no free talk."); return 0; }
    if (!waiting(d)) { atomic_store(&d->sent, 0); d->answered_from = d->src.answered(d->src.ctx); }
    int err = 0;
    d->mode = mode; d->channel = channel; d->root = root;
    d->session = d->mic->start(on_utterance, d, mode, channel, root, d->src.max_ms(d->src.ctx), &err);
    if (!d->session) { say(d, mic_why(err)); return 0; }
    restate(d);
    return 1;
}

void ocui_dictate_talk(ocui_dictate *d, uint64_t channel, uint64_t root, uint64_t now_ms) {
    if (d->session && d->mode == OCW_STT_MODE_PTT) { d->repeating = 1; d->key_ms = now_ms; return; }
    end_session(d, 1);                                  /* free talk gives way, what was being said with it */
    d->repeating = 0;
    d->key_ms = now_ms;
    begin(d, OCW_STT_MODE_PTT, channel, root);
}

void ocui_dictate_free(ocui_dictate *d, uint64_t channel, uint64_t root) {
    int was = d->session && d->mode == OCW_STT_MODE_FREE;
    end_session(d, 1);
    if (was) say(d, "Free talk: off");
    else begin(d, OCW_STT_MODE_FREE, channel, root);
}

int ocui_dictate_tick(ocui_dictate *d, uint64_t channel, uint64_t root, uint64_t now_ms, char **words) {
    int changed = 0;
    *words = NULL;
    if (d->session) {
        if (channel != d->channel || root != d->root || !d->src.available(d->src.ctx)) {
            end_session(d, 0);                          /* elsewhere: what was being said is dropped */
        } else if (d->mode == OCW_STT_MODE_PTT &&
                   now_ms - d->key_ms > (d->repeating ? OCUI_TALK_REPEAT_MS : OCUI_TALK_FIRST_MS)) {
            end_session(d, 1);                          /* let go */
        }
    }
    uint16_t code = 0;
    uint32_t refused = d->src.refused(d->src.ctx, &code);
    if (refused != d->refused_seen) { d->refused_seen = refused; changed |= say(d, refusal(code)); }
    else changed |= restate(d);
    if (channel && d->src.take(d->src.ctx, channel, root, words)) changed = 1;
    return changed;
}

const char *ocui_dictate_status(const ocui_dictate *d) { return d->status; }
void ocui_dictate_say(ocui_dictate *d, const char *s) { say(d, s); }

void ocui_dictate_put(char *text, size_t *len, size_t cap, const char *words) {
    size_t n = strlen(words), room = cap > *len + 1 ? cap - *len - 1 : 0;
    if (!n || !room) return;
    if (*len && text[*len - 1] != ' ' && text[*len - 1] != '\n') {
        if (room < 2) return;
        text[(*len)++] = ' ';
        room--;
    }
    if (n > room) { n = room; while (n && ((unsigned char)words[n] & 0xC0) == 0x80) n--; }
    memcpy(text + *len, words, n);
    *len += n;
    text[*len] = '\0';
}

void ocui_dictate_drop(ocui_dictate *d) {
    if (!d->mic) return;
    end_session(d, 0);
    atomic_store(&d->sent, 0);
    d->answered_from = d->src.answered(d->src.ctx);
    d->status[0] = '\0';
}
