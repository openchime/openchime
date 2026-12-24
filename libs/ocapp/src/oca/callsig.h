/*
 * OpenChime client — call signaling and media keys (REQ-150, REQ-301-305,
 * ARCH-113, docs/details/CALLS.md §4-§5).
 *
 * Runs on the network thread, which owns the connection and the credential
 * store: it answers the CALL_* frames, keeps this device's key pair, makes and
 * seals a fresh media key on every epoch, opens the keys the others seal to it,
 * and hands the media engine what it needs. The engine itself — capture, Opus,
 * SFrame, the relay socket, jitter buffers, the mixer — is behind the
 * occ_call_media seam, so the core links no codec (the TUI has no calls) and a
 * frontend that does calls plugs one in (libs/occall/src/occ/).
 */

#ifndef OCA_CALLSIG_H
#define OCA_CALLSIG_H

#include <stddef.h>
#include <stdint.h>

#include "oca/event.h"
#include "ocs/thread.h"
#include "ocw/protocol.h"
#include "oca/queue.h"
#include "oca/store.h"

#include "occ/call_media.h"   /* the media engine's seam, occ_call_media */

/* Getting back into a call this device was put out of (PROTOCOL.md §5.17): the
 * first rejoin at once, each later one after a delay doubling from
 * OCA_CALLSIG_BACKOFF_MIN_MS to OCA_CALLSIG_BACKOFF_MAX_MS, reset once the device
 * has held its place for OCA_CALLSIG_BACKOFF_HELD_MS. There is no overall limit:
 * it stops when it is back in, when the call ends -- or is not reported within
 * OCA_CALLSIG_STATE_WAIT_MS of signing in -- or when the person leaves. */
#define OCA_CALLSIG_BACKOFF_MIN_MS  1000u
#define OCA_CALLSIG_BACKOFF_MAX_MS  30000u
#define OCA_CALLSIG_BACKOFF_HELD_MS 30000u
#define OCA_CALLSIG_STATE_WAIT_MS   5000u

/* Packets queued for the connection, oldest first; past OCA_CALLSIG_TCPQ the
 * oldest is dropped, as a UDP one would be. */
#define OCA_CALLSIG_TCPQ  64
#define OCA_CALLSIG_TCPMAX 1300

/* Sends one encoded frame on the connection; 0 on success. */
typedef int (*oca_callsig_write)(void *wctx, const uint8_t *buf, size_t len);

typedef struct {
    ocs_mutex           mu;       /* guards media/mctx, set from the UI thread */
    const occ_call_media *media;
    void                *mctx;

    int      have_key;
    uint8_t  sk[32], pk[32];       /* this device's key pair (CALLS.md §5.2) */

    int      in_call;
    uint64_t call_id, self_user;
    uint8_t  slot;
    uint32_t epoch;
    uint16_t n;
    ocw_call_part parts[OCW_MAX_CALL_PARTICIPANTS];
    char     host[256];

    int      tcp_ok;               /* the daemon offers calls-tcp (CAPABILITIES) */
    ocs_mutex tq_mu;              /* guards the queue: filled by the engine's threads */
    struct { uint16_t seq, len; uint8_t stream; uint8_t ct[OCA_CALLSIG_TCPMAX]; } tq[OCA_CALLSIG_TCPQ];
    int      tq_head, tq_n;
    void   (*wake)(void *wctx);    /* ends the connection thread's wait: a packet is queued */
    void    *wake_ctx;

    /* A call this device is getting back into: put out of it by its connection,
     * a sweep or a moved media path, not by its own act. */
    struct {
        int      on;
        uint64_t call_id;
        uint64_t since_ms;         /* when it was lost */
        uint64_t authed_ms;        /* a connection signed in since; 0 = none yet */
        int      sent;             /* its CALL_JOIN went on this connection, unanswered */
        int      ready;            /* the call is known to be there: join when due */
        uint64_t next_at;          /* no rejoin before this (the backoff) */
        int      cam;              /* the camera was on when it was lost */
    } rj;
    uint64_t rj_delay;                    /* the next wait after a rejoin; 0 = none yet */
    uint64_t rj_sent_at;                  /* when the last rejoin went */
    uint64_t joined_at;                   /* when this device last got in */
    int      cam_on;                      /* this device's camera, as last told the daemon */
    uint64_t state_wait_ms;               /* a test's shorter bound; 0 = the default */

    /* Screens shared in the call (REQ-161): everyone sharing, in the order they
     * began; the one this device shows -- the viewer's choice while it shares,
     * else the newest that is not this device's -- and that choice. */
    uint64_t sharers[OCW_MAX_CALL_SHARERS];
    uint8_t  n_sharers;
    uint64_t watching, watch_pref;
    uint64_t now_ms;                      /* the clock, as last told (lost, authed, tick) */
} oca_callsig;

void oca_callsig_init(oca_callsig *cs);
void oca_callsig_destroy(oca_callsig *cs);
void oca_callsig_set_media(oca_callsig *cs, const occ_call_media *media, void *ctx);
/* What the connection thread gives the queue to wake it with (NULL: nothing).
 * Once this returns with NULL, `wake` is not called again. */
void oca_callsig_set_wake(oca_callsig *cs, void (*wake)(void *wctx), void *wctx);

/* The info HPKE binds a sealed key to (CALLS.md §5.3); `out` holds
 * OCA_CALLSIG_INFO_LEN bytes. Exposed for the tests. */
#define OCA_CALLSIG_INFO_LEN (21u + 8u + 4u + 8u + 8u)
void oca_callsig_info(uint64_t call_id, uint32_t epoch, uint64_t sender, uint64_t recipient,
                     uint8_t out[OCA_CALLSIG_INFO_LEN]);

/* A UI command: OCA_CMD_CALL_*. `store`/`workspace` find or make the device key
 * a join publishes. 0 on success. */
int oca_callsig_command(oca_callsig *cs, const oca_cmd *c, oca_store *store, const char *workspace,
                       oca_callsig_write write, void *wctx, oca_queue *to_ui);

/* A server frame. Returns 1 if it was a call frame and was handled, 0 if it is
 * not one, -1 if it was malformed. Events for the model go to `to_ui`. */
int oca_callsig_frame(oca_callsig *cs, uint16_t type, ocw_rbuf *p, const char *host,
                     oca_callsig_write write, void *wctx, oca_queue *to_ui);

/* The connection dropped. A call this device was in is held for it by the
 * daemon for a while (PROTOCOL.md §5.17); it is rejoined once a connection
 * signs in again and the daemon still reports it. `now_ms` is the caller's
 * clock, the one oca_callsig_authed and oca_callsig_tick are given. */
void oca_callsig_lost(oca_callsig *cs, oca_queue *to_ui, uint64_t now_ms);

/* A connection signed in. */
void oca_callsig_authed(oca_callsig *cs, uint64_t now_ms);

/* Going on purpose (the client is closing): a CALL_LEAVE for the call this
 * device is in, and no rejoin. */
void oca_callsig_quit(oca_callsig *cs, oca_callsig_write write, void *wctx, oca_queue *to_ui);

/* A call request was refused with `code`. A rejoin waiting on it is tried again
 * on its backoff when the call was full (a seat can open), and given up
 * otherwise. 1 when it will be tried again: the refusal is not the person's to
 * see. */
int oca_callsig_refused(oca_callsig *cs, oca_queue *to_ui, uint16_t code);

/* Time passing: a moved media path is rejoined, and a rejoin past its bounds is
 * given up. `write` NULL while there is no connection. */
void oca_callsig_tick(oca_callsig *cs, uint64_t now_ms, oca_callsig_write write, void *wctx, oca_queue *to_ui);

/* Write the media packets the engine queued for the connection, as CALL_MEDIA.
 * The network thread calls it at the top of every turn, and is woken to (see
 * oca_callsig_set_wake) when a packet is queued. Returns 0. */
int oca_callsig_pump(oca_callsig *cs, oca_callsig_write write, void *wctx);

#endif /* OCA_CALLSIG_H */
