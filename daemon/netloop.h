/*
 * OpenChime network event loop (ARCH-22).
 *
 * A single-threaded epoll loop multiplexes all client connections with
 * non-blocking I/O — not thread-per-connection. It owns the listening socket
 * and, per connection, the TLS session (src/tls.c) and the frame reassembler
 * (src/framebuf.c). Accepted writes (AUTH, SEND) are handed to the DB-writer
 * thread (ARCH-5) as jobs; results come back through the writer's eventfd,
 * which this loop polls, and are delivered to the right connections here — so
 * all socket I/O stays on this thread and all DB writes stay on the writer.
 */

#ifndef OPENCHIME_NETLOOP_H
#define OPENCHIME_NETLOOP_H

#include <signal.h>
#include <stdint.h>

#include "config.h"     /* oc_oidc_connect */
#include "dbwriter.h"
#include "tls.h"

/* Serve the binary protocol on `port` (TCP, all interfaces), terminating TLS
 * with `tls` and routing DB work through `dbw`. Blocks until *stop becomes
 * non-zero (checked between epoll cycles). Returns 0 on clean shutdown, -1 on a
 * fatal setup error. */
int oc_netloop_run(int port, oc_tls_server *tls, oc_dbwriter *dbw,
                   volatile sig_atomic_t *stop);

/* What one running loop shows of itself, for a caller that started it on a
 * port the kernel picks (0) or must wait on its connections rather than
 * sleep: written by the loop with atomic stores, read with atomic loads
 * (__atomic_load_n) from any thread. */
typedef struct {
    int proto_port;    /* the protocol port, once bound and listening; 0 before */
    int health_port;   /* the health port, once listening; 0 when it has none */
    int open_conns;    /* connections the loop holds now: counted at accept, out
                        * at close, as the per-address cap counts them */
    int ended;         /* 1 once the loop has returned (or failed to start) */
    uint64_t relay_received;   /* call-media datagrams the relay has taken in */
} oc_netloop_view;

/* oc_netloop_run, keeping `view` (may be NULL) up to date while it serves.
 * `port` 0 binds whatever port the kernel picks; view->proto_port says which,
 * before the ready hook (oc_netloop_set_ready) runs. The health port
 * (oc_netloop_set_health_port) may be 0 likewise. */
int oc_netloop_run_ex(int port, oc_tls_server *tls, oc_dbwriter *dbw,
                      volatile sig_atomic_t *stop, oc_netloop_view *view);

/* The body of the missed-call line a call that nobody took leaves in its
 * conversation (REQ-304): a message of kind OC_MSG_KIND_CALL, which is what a
 * client goes by; the words are for whatever ignores the kind. */
#define OC_CALL_MISSED_TEXT "Missed call"

/* The free space the blob cache in front of S3 leaves alone (blob_cache.c); 0,
 * the default, is the storage-pressure point. A test that has to see every
 * write and read reach a slow store sets it past any disk, so nothing is
 * staged or kept. Call before oc_netloop_run. */
void oc_netloop_set_blob_cache_floor(uint64_t bytes);

/* Serve the plaintext health port (ARCH-25) beside the TLS port: `/healthz`
 * and the landing page, through the same HTTP stack. -1 (the default) serves
 * none. Call before oc_netloop_run. */
void oc_netloop_set_health_port(int port);

/* Connections the TLS port has closed, since the process started, because their
 * client is outside OPENCHIME_ALLOWED_NETWORKS (REQ-192). For tests and the log. */
uint64_t oc_netloop_refused_networks(void);

/* Wire call media (REQ-150, ARCH-18/73): the bound UDP socket the loop's relay
 * runs on (relay.h), and the port it is bound to. The caller keeps the socket.
 * A loop takes it when it starts and gives it back when it stops, so set it
 * before oc_netloop_run; a second loop started meanwhile finds none. With
 * udp_fd < 0 (the default) there is no media endpoint and calls are refused. */
void oc_netloop_set_audio(int udp_fd, uint16_t udp_port);

/* Drop a call participant after `ms` without a packet rather than
 * OC_AUDIO_SILENCE_MS (0 restores it); a test's knob, so a sweep can be seen
 * without waiting twenty seconds. Any thread; applied on the loop's next tick. */
void oc_netloop_set_relay_silence_ms(uint64_t ms);

/* Hold a lost connection's seat in a call for `ms` rather than
 * OC_CALL_REJOIN_GRACE_MS (0 restores it); a test's knob, so a seat's expiry can
 * be seen without waiting fifteen seconds. Any thread. */
void oc_netloop_set_call_grace_ms(uint64_t ms);

/* A connection not signed in within OC_UNAUTHED_MS of being accepted is closed,
 * TLS handshake included. A test's knob for a shorter time (0 restores it). Any
 * thread. */
#define OC_UNAUTHED_MS 60000u
void oc_netloop_set_unauthed_ms(uint64_t ms);

/* A session in use has its last_seen_ms written at most this often (REQ-181),
 * so an idle limit measures disuse and costs nothing per message. A test's knob
 * for a shorter interval (0 restores it). Any thread. */
#define OC_SESSION_SEEN_MS (60u * 60u * 1000u)
void oc_netloop_set_seen_ms(uint64_t ms);

/* A test's clock: from now on the loop's clock reads `ms` further ahead of the
 * system's, as if that much time had passed at once -- a window closing, a
 * code's life running out -- without a test sitting it out. 0 puts it back,
 * which is for when no loop runs (a clock going back is not one the loop
 * expects). Any thread. */
void oc_netloop_advance_clock_ms(uint64_t ms);

/* The names a passkey may be made for (AUTH.md §8.6): the workspace's own,
 * comma-separated, when its certificate is one a CA vouches for -- never a
 * self-signed daemon's, nor the loopback tunnel's. NULL or "": none. Safe to
 * call while serving: published as an immutable copy, swapped atomically. */
void oc_netloop_set_passkey_names(const char *names);
/* The public demo's terms, linked on its sign-up page (OPENCHIME_DEMO_TERMS_URL);
 * NULL or "" for none. Set once at boot; the string is copied. */
void oc_netloop_set_demo_terms(const char *url);
/* The name a self-hosted daemon adopted from central's certificate as its
 * address (TLS.md, the `central` source), or NULL for none: sent to clients in
 * WORKSPACE_ADDRESS and linked from the landing page, when no
 * OPENCHIME_MANAGED_ADDRESS is set. Safe to call while serving: published as an
 * immutable copy, swapped atomically. */
void oc_netloop_set_adopted_address(const char *name);
/* The direct connections (AUTH.md §8.5): offered as sources oidc-1 to oidc-<n>
 * in the order configured, begun here and exchanged by `rp`. Before serving. */
struct oc_oidcrp;
void oc_netloop_set_direct(struct oc_oidcrp *rp, const oc_oidc_connect *conns, int n);

/* Hold a connection's presence changes to OC_PRESENCE_RATE_MAX per `ms` rather
 * than per ten seconds (0 restores it); a test's knob, so the deferred last word
 * can be seen without waiting out the window. Any thread. */
void oc_netloop_set_presence_rate_ms(uint32_t ms);

/* How long a device code lives (AUTH.md §8.11); 0 restores ten minutes. A
 * test's knob, read when a loop starts. */
void oc_netloop_set_device_ttl_ms(uint64_t ms);
/* ...and the interval, in seconds, a client is asked to poll at; 0 restores five. */
void oc_netloop_set_device_interval_s(unsigned s);
/* A test's knob (AUTH.md §8.13): an AI client's metadata document may be at
 * http://127.0.0.1 and on a private address, where a test serves one. */
void oc_netloop_set_oauth_test_documents(int on);

/* Wire the outbound push emitter (ARCH-85). When set, a committed SEND fans a
 * contentless notify decision to it for offline mobile delivery. NULL (the
 * default) disables push. May be called while the loop runs: a managed box
 * starts push once it has claimed its binding. */
struct oc_push;
void oc_netloop_set_push(struct oc_push *push);

/* Wire the invitation mail report (invite_mail.h). When set, a committed invite
 * bound to an address is reported to central for its mail. NULL (the default)
 * reports nothing. May be called while the loop runs. */
struct oc_invite_mail;
void oc_netloop_set_invite_mail(struct oc_invite_mail *m);

/* Wire the invitations central queues (central_invites.h). When set, what came of
 * each invitation central asked for -- made, or refused and why -- is handed to
 * it to report. NULL turns it off. */
struct oc_central_invites;
void oc_netloop_set_central_invites(struct oc_central_invites *ci);

/* Wire the outgoing webhooks' delivery worker (webhooks_out.h), before the loop
 * runs; NULL (the default) delivers nothing and refuses creations. */
struct oc_webhooks_out;
void oc_netloop_set_webhooks_out(struct oc_webhooks_out *o);
/* Release notes for the clients (release_notes.h): the worker that asks central,
 * NULL when this box is not connected to the OpenChime services. */
struct oc_release_notes_worker;
/* Returns once no loop uses the worker it replaces, so that one may be stopped
 * at once. */
void oc_netloop_set_release_notes(struct oc_release_notes_worker *w);
/* The loops holding a release-notes worker, the current or the one being
 * replaced: for tests. */
unsigned oc_netloop_release_notes_holders(void);

/* The enrollment the address proof signs with (AUTH.md §3.6): set once the
 * binding is active, after which POST /enroll-proof answers central's check of
 * the address this workspace reported. NULL (the default) answers 404. Both
 * strings must outlive the loop. May be called while the loop runs. */
void oc_netloop_set_enrollment(const char *audience, const char *privkey_pem);

/* Called once, on the loop's thread, when the listener is bound and taking
 * connections and the loop is about to serve: the moment a workspace is up. It
 * must return promptly -- anything slow belongs on a thread it starts. NULL (the
 * default) calls nothing. Call before oc_netloop_run. */
void oc_netloop_set_ready(void (*ready)(void *ctx), void *ctx);

/* Wire the link-unfurl worker (REQ-222, ARCH-105). When set, a committed SEND
 * or EDIT has its URLs extracted and queued for fetching, and a stored unfurl
 * fans an UNFURL frame to the channel. Call before oc_netloop_run; NULL (the
 * default) disables unfurls; there is no switch. */
struct oc_unfurler;
void oc_netloop_set_unfurler(struct oc_unfurler *u);

/* Wire read-aloud's synthesis engine (REQ-291-295, ARCH-111). The daemon passes
 * the voice model built into it; a test passes a stub. Call before
 * oc_netloop_run; NULL (the default, and a daemon built with TTS=0) means the
 * daemon advertises no read-aloud and answers AUDIO_GET with TTS_UNAVAILABLE. */
struct oc_tts_engine;
/* The export of a video message (ARCH-135): the codecs a daemon built with
 * EXPORT=1 carries (oc_export_codecs_builtin), or a test's stub, or NULL. The
 * worker runs only when OPENCHIME_H264_EXPORT is on as well. */
struct oc_export_codecs;
void oc_netloop_set_export(const struct oc_export_codecs *codecs);
/* The engine that makes a call's recording from its spool (CALLS.md §8),
 * when the daemon carries one (CALLREC=1); NULL, the default: calls are not
 * recorded here, and CAPABILITIES names no call-recording. Set before the loop
 * runs; a test that sets it later has the worker started by the first
 * recording that stops. */
struct oc_callrec_codecs;
void oc_netloop_set_callrec(const struct oc_callrec_codecs *codecs);
/* Tests: hold the recordings' worker (1) so a spool can be read before it is
 * made into the recording, and let it go (0). */
void oc_netloop_hold_callrec(int on);
void oc_netloop_set_tts(const struct oc_tts_engine *engine);

/* Wire voice input's recognizer (REQ-296-300, ARCH-112). The daemon passes the
 * model built into it; a test passes a stub. Call before oc_netloop_run; NULL
 * (the default, and a daemon built with STT=0) means the daemon advertises no
 * voice input and refuses STT_BEGIN with STT_UNAVAILABLE. */
struct oc_stt_engine;
void oc_netloop_set_stt(const struct oc_stt_engine *engine);

/* Wire the summary worker (REQ-310, ARCH-116). Set only when summaries are on
 * and the model loaded at startup; NULL (the default) means the daemon
 * advertises no "summarize" and answers SUMMARIZE with OC_SUM_UNAVAILABLE. */
struct oc_sum_worker;
void oc_netloop_set_summary(struct oc_sum_worker *w);
/* Summaries are configured and coming up: offered, and requests queued, until
 * set_summary (they are on) or summary_failed (every waiting request is told
 * they are unavailable, and they are no longer offered). */
void oc_netloop_summary_starting(void);
void oc_netloop_summary_failed(void);

/* What the loop's turns cost, for the load harness and the tests that hold the
 * loop to a bound. A turn is the work between one epoll_wait returning and the
 * next being called; waiting is not counted. Durations go into a histogram of
 * OC_NETLOOP_HIST_BUCKETS buckets, four to each doubling of microseconds, so a
 * percentile is known to within a quarter-octave. Counted by the loop with
 * relaxed atomics and read from any thread; a snapshot taken while the loop runs
 * may be a turn out of step between fields, which no reader relies on. */
#define OC_NETLOOP_HIST_BUCKETS 96
typedef struct {
    uint64_t turns;
    uint64_t turn_max_us;
    uint64_t turn_hist[OC_NETLOOP_HIST_BUCKETS];
    uint64_t results;      /* database results delivered */
    uint64_t bytes_read;   /* plaintext read from clients */
    uint64_t turn_read_max;/* the most plaintext read in any one turn */
    uint64_t live_visits;  /* connections examined by walks of every connection
                            * that something arriving caused -- a fan-out, a
                            * snapshot -- and not by the sweeps every turn makes */
} oc_netloop_stats;

void oc_netloop_stats_get(oc_netloop_stats *out);
/* For the I/O threads (ioloop.h): `bytes` of plaintext read from one connection
 * in one turn of its thread. */
void oc_netloop_stats_note_read(uint64_t bytes, uint64_t conn_id);
void oc_netloop_stats_reset(void);
/* The turn duration, in microseconds, at or below which `pct` percent of the
 * snapshot's turns fall: the upper edge of the bucket that holds it. */
uint64_t oc_netloop_stats_pct_us(const oc_netloop_stats *s, double pct);

#ifdef OC_NETLOOP_SEAM
/* The test seam: the loop's dispatch and result delivery for one connection,
 * driven from the caller's thread, with no listening socket and no I/O threads
 * (docs/details/TESTING.md §2.2b, the session harness). Compiled only into the
 * test binary and the session harness (-DOC_NETLOOP_SEAM), never the daemon.
 *
 * It needs the configuration loaded with OPENCHIME_DEV_TEST_HOOKS on, so the
 * writer counts each connection's outstanding jobs (oc_dbwriter_outstanding):
 * that count, not a clock, says when the connection's work is done. Its
 * attachments go in the configuration's blob directory. One seam at a time
 * per thread, and no loop (oc_netloop_run) on the same thread meanwhile. */
typedef struct oc_netloop_test oc_netloop_test;

/* The loop's state over `dbw`, which the caller started and stops after
 * oc_netloop_test_stop. NULL when test hooks are off or something could not
 * be set up. */
oc_netloop_test *oc_netloop_test_start(oc_dbwriter *dbw);
/* One connection, as if accepted and through its handshake, from `source` (an
 * address, for the per-source limits). Its id, or 0 if one is already open or
 * it could not be made. */
uint64_t oc_netloop_test_open(oc_netloop_test *t, const char *source);
/* `len` bytes from the peer, cut into frames as the I/O thread cuts them; then
 * every frame is dispatched, every result the connection's jobs produce is
 * delivered, and every write it makes is reported done, until nothing it
 * started is outstanding. 1 while the connection is open, 0 once it is closed
 * (bytes to a closed connection are dropped, as a socket's would be). */
int oc_netloop_test_feed(oc_netloop_test *t, const uint8_t *data, size_t len);
/* Everything written to the connection so far (whole frames, in order), and
 * its length; the view lasts until the next feed or take. */
const uint8_t *oc_netloop_test_output(const oc_netloop_test *t, size_t *len);
/* Forget the output so far. */
void oc_netloop_test_take(oc_netloop_test *t);
/* Whether bytes were written to the connection after it was closed (a broken
 * contract: a closed connection is sent nothing more). */
int oc_netloop_test_wrote_after_close(const oc_netloop_test *t);
/* Close the connection if open, wait for whatever its jobs still owe, and free
 * the loop's state, its transfer workers included. */
void oc_netloop_test_stop(oc_netloop_test *t);
#endif

#endif /* OPENCHIME_NETLOOP_H */
