/*
 * OpenChime TUI — taking part in calls (CALLS.md), audio only: start one, join
 * it from an invitation or its page, leave; mute, and talk while a key is held;
 * and, as plain text a screen reader reads, who is in it and who is talking,
 * who is sharing a screen, and who is calling. A terminal shows no picture
 * (ARCH-75). It is the same engine (occ/engine.h) the graphical client plugs
 * into the same core (oca_client_set_call_media), so the same encrypted calls.
 *
 * What it plays through and what it reads and tells are tables, so a test
 * drives it with no audio device and no connection.
 */

#ifndef OCUI_CALL_H
#define OCUI_CALL_H

#include <stddef.h>
#include <stdint.h>

#include "oca/model.h"
#include "occ/engine.h"

/* The engine: one at a time, since there is one microphone. */
typedef struct {
    void *(*open)(void);                              /* NULL: no memory for one */
    void  (*close)(void *e);
    void  (*set_mute)(void *e, int muted);
    int   (*muted)(void *e);
    void  (*set_ptt)(void *e, int held);
    void  (*stats)(void *e, occ_call_stats *out);
    int   (*gated)(void *e);                          /* a recorded call's notice is unseen */
    void  (*ack)(void *e);
    const occ_call_media *(*media)(void);
} ocui_engine_ops;

/* occ_call_engine, on the system's microphone and speaker. */
extern const ocui_engine_ops ocui_engine_occ;

/* The core: the client's commands and its model (client.h). */
typedef struct {
    void             *ctx;
    const oca_model *(*model)(void *ctx);
    void (*set_media)(void *ctx, const occ_call_media *media, void *engine);
    void (*start)(void *ctx, uint64_t from, const char *subject, const uint64_t *who, int n);
    void (*join)(void *ctx, uint64_t call_id);
    void (*leave)(void *ctx, uint64_t call_id);
    void (*decline)(void *ctx, uint64_t call_id);
} ocui_call_src;

typedef struct {
    const ocui_engine_ops *ops;
    ocui_call_src src;
    void    *engine;            /* open from the first start or join until let go */
    int      ptt;               /* the talk key is held */
    int      repeating;         /* ...by a keyboard that repeats it */
    uint64_t key_ms;            /* the key last seen */
    int      was_in;            /* in a call at the last tick */
    int      captions;          /* a transcribed call's newest line shown; off to start */
    uint32_t errors_seen;
    char     note[160];         /* what went wrong, or what just happened; "" for nothing */
} ocui_call;

void ocui_call_init(ocui_call *c, const ocui_engine_ops *ops, const ocui_call_src *src);

/* Start a call about `subject` from conversation `from`, asking `who`; join
 * `id`; leave the one this client is in; decline `id`. */
void ocui_call_start(ocui_call *c, uint64_t from, const char *subject, const uint64_t *who, int n);
void ocui_call_join(ocui_call *c, uint64_t id);
void ocui_call_leave(ocui_call *c);
void ocui_call_decline(ocui_call *c, uint64_t id);

/* In a call, or on the way back into one. */
int  ocui_call_in(const ocui_call *c);
/* Muted, or not any more. */
void ocui_call_mute_toggle(ocui_call *c);
/* The talk key seen at `now_ms`: heard while it is held, muted or not. A
 * terminal never says a key was let go, so it is held while its repeats come
 * (dictate.h has the same). */
void ocui_call_talk(ocui_call *c, uint64_t now_ms);
/* "This call is being recorded.", seen: what is said goes out from now. */
int  ocui_call_gated(const ocui_call *c);
void ocui_call_ack(ocui_call *c);

/* Once a loop: the talk key let go, a refusal told. 1 when a line changed. */
int  ocui_call_tick(ocui_call *c, uint64_t now_ms);

/* The invitation to answer first, 0 with none; and what says it: "bob is
 * calling: Lunch plans. Ctrl+Y answer, Ctrl+N decline." */
uint64_t ocui_call_invitation(const ocui_call *c);
int  ocui_call_invite_line(const ocui_call *c, char *out, size_t cap);
/* The call this client is in, 0 when none: "In a call: Lunch plans, 3:12. alice
 * (you, muted), bob (speaking). carol is sharing their screen." `now_ms` is the
 * time of day, for how long it has gone on. */
int  ocui_call_line(const ocui_call *c, uint64_t now_ms, char *out, size_t cap);
/* What went wrong or just happened, "" for nothing. */
const char *ocui_call_note(const ocui_call *c);

/* Whom a start from conversation `from` would ask, most recent speakers first:
 * at most `cap`, and the call's cap less oneself. Their count. */
int  ocui_call_candidates(const oca_model *m, uint64_t from, uint64_t *out, int cap);
/* What the call could be about: the channel's name, or "Call with bob". */
void ocui_call_subject(const oca_model *m, uint64_t from, char *out, size_t cap);

/* Out of any call and the engine let go of, as when its client is stopped. */
void ocui_call_drop(ocui_call *c);

#endif /* OCUI_CALL_H */
