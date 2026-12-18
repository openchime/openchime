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

#ifndef OCD_NETLOOP_H
#define OCD_NETLOOP_H

#include <signal.h>
#include <stdint.h>

#include "ocd/config.h"     /* ocd_oidc_connect */
#include "ocd/dbwriter.h"
#include "ocd/relay.h"     /* ocd_relay_traffic */
#include "ocn/tls.h"

/* Serve the binary protocol on `port` (TCP, all interfaces), terminating TLS
 * with `tls` and routing DB work through `dbw`. Blocks until *stop becomes
 * non-zero (checked between epoll cycles). Returns 0 on clean shutdown, -1 on a
 * fatal setup error. */
int ocd_netloop_run(int port, ocn_tls_server *tls, ocd_dbwriter *dbw,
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
} ocd_netloop_view;

/* ocd_netloop_run, keeping `view` (may be NULL) up to date while it serves.
 * `port` 0 binds whatever port the kernel picks; view->proto_port says which,
 * before the ready hook (ocd_netloop_set_ready) runs. The health port
 * (ocd_netloop_set_health_port) may be 0 likewise. */
int ocd_netloop_run_ex(int port, ocn_tls_server *tls, ocd_dbwriter *dbw,
                      volatile sig_atomic_t *stop, ocd_netloop_view *view);

/* The body of the missed-call line a call that nobody took leaves in its
 * conversation (REQ-304): a message of kind OCW_MSG_KIND_CALL, which is what a
 * client goes by; the words are for whatever ignores the kind. */
#define OCD_CALL_MISSED_TEXT "Missed call"

/* Serve the plaintext health port (ARCH-25) beside the TLS port: `/healthz`
 * and the landing page, through the same HTTP stack. -1 (the default) serves
 * none. Call before ocd_netloop_run. */
void ocd_netloop_set_health_port(int port);

/* Connections the TLS port has closed, since the process started, because their
 * client is outside OPENCHIME_ALLOWED_NETWORKS (REQ-192). For tests and the log. */
uint64_t ocd_netloop_refused_networks(void);

/* Wire call media (REQ-150, ARCH-18/73): the bound UDP socket the loop's relay
 * runs on (relay.h), and the port it is bound to. The caller keeps the socket.
 * A loop takes it when it starts and gives it back when it stops, so set it
 * before ocd_netloop_run; a second loop started meanwhile finds none. With
 * udp_fd < 0 (the default) there is no media endpoint and calls are refused. */
void ocd_netloop_set_audio(int udp_fd, uint16_t udp_port);

/* Drop a call participant after `ms` without a packet rather than
 * OCD_AUDIO_SILENCE_MS (0 restores it); a test's knob, so a sweep can be seen
 * without waiting twenty seconds. Any thread; applied on the loop's next tick. */
void ocd_netloop_set_relay_silence_ms(uint64_t ms);

/* Hold a lost connection's seat in a call for `ms` rather than
 * OCD_CALL_REJOIN_GRACE_MS (0 restores it); a test's knob, so a seat's expiry can
 * be seen without waiting fifteen seconds. Any thread. */
void ocd_netloop_set_call_grace_ms(uint64_t ms);

/* A connection not signed in within OCD_UNAUTHED_MS of being accepted is closed,
 * TLS handshake included. A test's knob for a shorter time (0 restores it). Any
 * thread. */
#define OCD_UNAUTHED_MS 60000u
void ocd_netloop_set_unauthed_ms(uint64_t ms);

/* A session in use has its last_seen_ms written at most this often (REQ-181),
 * so an idle limit measures disuse and costs nothing per message. A test's knob
 * for a shorter interval (0 restores it). Any thread. */
#define OCD_SESSION_SEEN_MS (60u * 60u * 1000u)
void ocd_netloop_set_seen_ms(uint64_t ms);

/* The names a passkey may be made for (AUTH.md §8.6): the workspace's own,
 * comma-separated, when its certificate is one a CA vouches for -- never a
 * self-signed daemon's, nor the loopback tunnel's. NULL or "": none. Safe to
 * call while serving: published as an immutable copy, swapped atomically. */
void ocd_netloop_set_passkey_names(const char *names);
/* The public demo's terms, linked on its sign-up page (OPENCHIME_DEMO_TERMS_URL);
 * NULL or "" for none. Set once at boot; the string is copied. */
void ocd_netloop_set_demo_terms(const char *url);
/* The in-workspace apps' runtime and its bindings (apprt.h), or NULL for none:
 * each loop takes their calls, runs their events, commands and schedules, and
 * serves their inbound webhooks and connect pages. Set before serving. The
 * runtime's hooks and the bindings' loop are the three below. */
struct ocd_apprt;
struct ocd_apphost;
void ocd_netloop_set_apprt(struct ocd_apprt *rt, struct ocd_apphost *host);
char *ocd_netloop_apprt_loop(void *ctx, uint64_t install, const char *kind, const char *json, char *err, size_t cap);
void ocd_netloop_apprt_done(void *ctx, uint64_t install, uint64_t ticket, int rc, const char *answer);
void ocd_netloop_apprt_quarantined(void *ctx, uint64_t install, int why);
/* The name a self-hosted daemon adopted from central's certificate as its
 * address (TLS.md, the `central` source), or NULL for none: sent to clients in
 * WORKSPACE_ADDRESS and linked from the landing page, when no
 * OPENCHIME_MANAGED_ADDRESS is set. Safe to call while serving: published as an
 * immutable copy, swapped atomically. */
void ocd_netloop_set_adopted_address(const char *name);
/* The direct connections (AUTH.md §8.5): offered as sources oidc-1 to oidc-<n>
 * in the order configured, begun here and exchanged by `rp`. Before serving. */
struct ocd_oidcrp;
void ocd_netloop_set_direct(struct ocd_oidcrp *rp, const ocd_oidc_connect *conns, int n);

/* Hold a connection's presence changes to PRESENCE_RATE_MAX per `ms` rather
 * than per ten seconds (0 restores it); a test's knob, so the deferred last word
 * can be seen without waiting out the window. Any thread. */
void ocd_netloop_set_presence_rate_ms(uint32_t ms);

/* How long a device code lives (AUTH.md §8.11); 0 restores ten minutes. A
 * test's knob, read when a loop starts. */
void ocd_netloop_set_device_ttl_ms(uint64_t ms);
#ifdef OC_TEST_SEAMS
/* The test builds only (OC_TEST_SEAMS; AUTH.md §8.13): an AI client's metadata document may be at
 * http://127.0.0.1 and on a private address, where a test serves one. */
void ocd_netloop_seam_oauth_documents(int on);
#endif

/* Wire the outbound push emitter (ARCH-85). When set, a committed SEND fans a
 * contentless notify decision to it for offline mobile delivery. NULL (the
 * default) disables push. May be called while the loop runs: a managed box
 * starts push once it has claimed its binding. */
struct ocd_push;
void ocd_netloop_set_push(struct ocd_push *push);

/* Mail in (mail_in.h): `start` is called on the loop's thread once the blob store is
 * open, with it, and answers the pipeline, whose posts `submit` (here) takes from
 * any thread; _set_mail_in(NULL) before that is closed. `sources` says whether
 * mail can come at all. */
struct ocd_mail_in;
typedef struct ocd_mail_in *(*ocd_netloop_mail_start)(void *ctx, struct ocd_blobstore *blobs);
/* Noto Sans CJK, which a PDF's page is drawn with when its own Chinese, Japanese or
 * Korean font is not in the file (IMAGE-PREVIEWS.md §3). Borrowed for the loop's life;
 * before it starts. Without it that text is left out. */
void ocd_netloop_pdf_font(const uint8_t *font, size_t len);
void ocd_netloop_mail(ocd_netloop_mail_start start, void *ctx, int sources);
void ocd_netloop_mail_stop(void);
void ocd_netloop_mail_submit(void *ctx, struct ocd_job *j);

/* Wire the outbox's worker (email.h), woken when something is owed; and, with
 * the smtp provider, the key its confirm and unsubscribe links are signed with
 * (copied; NULL serves no such page). NULL for none. */
struct ocd_email;
void ocd_netloop_set_email(struct ocd_email *e, const uint8_t link_key[32]);
/* Webhook forwarding's worker (hookfwd.h), once it has started. */
struct ocd_hookfwd;
void ocd_netloop_set_hookfwd(struct ocd_hookfwd *h);

/* Wire the invitations central queues (central_invites.h). When set, what came of
 * each invitation central asked for -- made, or refused and why -- is handed to
 * it to report. NULL turns it off. */
struct ocd_central_invites;
void ocd_netloop_set_central_invites(struct ocd_central_invites *ci);

/* Wire the outgoing webhooks' delivery worker (webhooks_out.h), before the loop
 * runs; NULL (the default) delivers nothing and refuses creations. */
struct ocd_webhooks_out;
void ocd_netloop_set_webhooks_out(struct ocd_webhooks_out *o);
/* Release notes for the clients (release_notes.h): the worker that asks central,
 * NULL when this box is not connected to the OpenChime services. */
struct ocd_release_notes_worker;
/* Returns once no loop uses the worker it replaces, so that one may be stopped
 * at once. */
void ocd_netloop_set_release_notes(struct ocd_release_notes_worker *w);
/* The loops holding a release-notes worker, the current or the one being
 * replaced: for tests. */
unsigned ocd_netloop_release_notes_holders(void);

/* The enrollment the address proof signs with (AUTH.md §3.6): set once the
 * binding is active, after which POST /enroll-proof answers central's check of
 * the address this workspace reported. NULL (the default) answers 404. Both
 * strings must outlive the loop. May be called while the loop runs. */
void ocd_netloop_set_enrollment(const char *audience, const char *privkey_pem);

/* Called once, on the loop's thread, when the listener is bound and taking
 * connections and the loop is about to serve: the moment a workspace is up. It
 * must return promptly -- anything slow belongs on a thread it starts. NULL (the
 * default) calls nothing. Call before ocd_netloop_run. */
void ocd_netloop_set_ready(void (*ready)(void *ctx), void *ctx);

/* Wire the link-unfurl worker (REQ-222, ARCH-105). When set, a committed SEND
 * or EDIT has its URLs extracted and queued for fetching, and a stored unfurl
 * fans an UNFURL frame to the channel. Call before ocd_netloop_run; NULL (the
 * default) disables unfurls; there is no switch. */
struct ocd_unfurler;
void ocd_netloop_set_unfurler(struct ocd_unfurler *u);
/* The worker that fetches channels' feeds (feed_worker.h, REQ-403); NULL none. */
struct ocd_feed_worker;
void ocd_netloop_set_feed_worker(struct ocd_feed_worker *w);

/* Wire read-aloud's synthesis engine (REQ-291-295, ARCH-111). The daemon passes
 * the voice model built into it; a test passes a stub. Call before
 * ocd_netloop_run; NULL (the default, and a daemon built with TTS=0) means the
 * daemon advertises no read-aloud and answers AUDIO_GET with TTS_UNAVAILABLE. */
struct ocd_tts_engine;
/* The export of a video message (ARCH-135): the codecs a daemon built with
 * EXPORT=1 carries (ocd_export_codecs_builtin), or a test's stub, or NULL. The
 * worker runs only when OPENCHIME_H264_EXPORT is on as well. */
struct ocd_export_codecs;
void ocd_netloop_set_export(const struct ocd_export_codecs *codecs);
/* The engine that makes a call's recording from its spool (CALLS.md §8),
 * when the daemon carries one (CALLREC=1); NULL, the default: calls are not
 * recorded here, and CAPABILITIES names no call-recording. Set before the loop
 * runs; a test that sets it later has the worker started by the first
 * recording that stops. */
struct ocd_callrec_codecs;
void ocd_netloop_set_callrec(const struct ocd_callrec_codecs *codecs);
/* Tests: hold the recordings' worker (1) so a spool can be read before it is
 * made into the recording, and let it go (0). */
void ocd_netloop_hold_callrec(int on);
void ocd_netloop_set_tts(const struct ocd_tts_engine *engine);

/* Wire voice input's recognizer (REQ-296-300, ARCH-112). The daemon passes the
 * model built into it; a test passes a stub. Call before ocd_netloop_run; NULL
 * (the default, and a daemon built with STT=0) means the daemon advertises no
 * voice input and refuses STT_BEGIN with STT_UNAVAILABLE. */
struct ocd_stt_engine;
void ocd_netloop_set_stt(const struct ocd_stt_engine *engine);

/* Wire the summary worker (REQ-310, ARCH-116). Set only when summaries are on
 * and the model loaded at startup; NULL (the default) means the daemon
 * advertises no "summarize" and answers SUMMARIZE with OCW_SUM_UNAVAILABLE. */
struct ocd_sum_worker;
void ocd_netloop_set_summary(struct ocd_sum_worker *w);
/* Summaries are configured and coming up: offered, and requests queued, until
 * set_summary (they are on) or summary_failed (every waiting request is told
 * they are unavailable, and they are no longer offered). */
void ocd_netloop_summary_starting(void);
void ocd_netloop_summary_failed(void);

/* What the loop's turns cost, for the load harness and the tests that hold the
 * loop to a bound. A turn is the work between one epoll_wait returning and the
 * next being called; waiting is not counted. Counted by the loop with
 * relaxed atomics and read from any thread; a snapshot taken while the loop runs
 * may be a turn out of step between fields, which no reader relies on. */
typedef struct {
    uint64_t turns;
    uint64_t turn_max_us;
    uint64_t results;      /* database results delivered */
    uint64_t bytes_read;   /* plaintext read from clients */
    uint64_t turn_read_max;/* the most plaintext read in any one turn */
    uint64_t live_visits;  /* connections examined by walks of every connection
                            * that something arriving caused -- a fan-out, a
                            * snapshot -- and not by the sweeps every turn makes */
} ocd_netloop_stats;

void ocd_netloop_stats_get(ocd_netloop_stats *out);

void ocd_netloop_stats_reset(void);

#ifdef OC_TEST_SEAMS
/* The test seam: the loop's dispatch, result delivery and timed sweeps for any
 * number of connections, driven from the caller's thread, with no listening
 * socket and no I/O threads (docs/details/TESTING.md §2.2b, the session
 * harness). Compiled only into the test builds (OC_TEST_SEAMS), never into a
 * daemon that ships.
 *
 * With a writer started inline (ocd_dbwriter_seam_start_inline) its jobs are run on
 * the caller's thread as part of every call below. A writer with threads needs
 * the configuration loaded with OPENCHIME_DEV_TEST_HOOKS on, so it counts each
 * connection's outstanding jobs (ocd_dbwriter_outstanding): that count, not a
 * clock, says when a connection's work is done. The transfer pool has no
 * threads: its jobs run on the caller's thread as part of every call below, and
 * an AI client's metadata document is fetched there too. The other workers a
 * loop starts -- read-aloud's, voice input's, the export's and the
 * recordings', each when the loop would start it -- are made without their
 * threads and do nothing until the caller steps them (ocd_netloop_seam_work);
 * the release-notes and summary workers are the caller's own, set with their
 * setters, and stepped by it. Attachments go in the configuration's blob
 * directory; the admission settings (allowed networks, trusted forwarders, the
 * per-address cap, the send rate) are the configuration's when the seam starts.
 * One seam at a time per thread, and no loop (ocd_netloop_run) on the same
 * thread meanwhile. */
typedef struct ocd_netloop_test ocd_netloop_test;

/* The loop's state over `dbw`, which the caller started and stops after
 * ocd_netloop_seam_stop. It takes the call socket (ocd_netloop_set_audio) as a
 * loop does. NULL when the writer has threads and test hooks are off, or
 * something could not be set up. */
ocd_netloop_test *ocd_netloop_seam_start(ocd_dbwriter *dbw);
/* A connection, as if accepted and through its handshake (oc/1), from `source`
 * (an address, for the per-source limits), with no admission checks. Its id,
 * or 0 if it could not be made. */
uint64_t ocd_netloop_seam_open(ocd_netloop_test *t, const char *source);
/* An HTTP connection from the address `source` -- a peer that did not negotiate
 * oc/1 on the TLS port, or (`plain`) one on the plaintext health port -- whose
 * bytes are a request, parsed and routed as the I/O thread does. Admitted as
 * the loop admits one: refused (0) over the per-address cap, or on the TLS port
 * from outside the allowed networks. */
uint64_t ocd_netloop_seam_open_http(ocd_netloop_test *t, const char *source, int plain);
/* A connection from the address `peer`, through admission as the loop accepts
 * one: outside the allowed networks, or over the per-address cap, it is
 * refused (0); from a trusted forwarder, `prefix` is what the forwarder wrote
 * before TLS (a PROXY v2 header), and the client it names is the one judged.
 * Its id once it is through its handshake, or 0 if it was closed. */
uint64_t ocd_netloop_seam_connect(ocd_netloop_test *t, const char *peer, const uint8_t *prefix, size_t prefix_len);
/* `len` bytes from the peer of connection `id`: frames cut as the I/O thread
 * cuts them, or an HTTP request; then every frame is dispatched, every result
 * delivered, and every write reported done, until nothing started is
 * outstanding. 1 while the connection is open, 0 once it is closed (bytes to a
 * closed connection are dropped, as a socket's would be). */
int ocd_netloop_seam_feed_to(ocd_netloop_test *t, uint64_t id, const uint8_t *data, size_t len);
/* Everything written to connection `id` so far (whole frames, in order, or an
 * HTTP response), and its length; the view lasts until the next call here. */
const uint8_t *ocd_netloop_seam_output_of(const ocd_netloop_test *t, uint64_t id, size_t *len);
/* Forget connection `id`'s output so far. */
void ocd_netloop_seam_take_of(ocd_netloop_test *t, uint64_t id);
/* Whether connection `id` is open: neither end has closed it. */
int ocd_netloop_seam_is_open(const ocd_netloop_test *t, uint64_t id);
/* The peer of connection `id` goes away, as the I/O thread reports it. */
void ocd_netloop_seam_hangup(ocd_netloop_test *t, uint64_t id);
/* Hold back (1) the reports that connection `id`'s writes were written, as a
 * peer that stops reading holds them back, and let them go (0). */
void ocd_netloop_seam_hold_written(ocd_netloop_test *t, uint64_t id, int on);
/* While on, the transfer workers take nothing up, as if they were busy with it. */
void ocd_netloop_seam_hold_transfers(ocd_netloop_test *t, int on);
/* Run whatever is outstanding -- writer jobs a hold kept back and has since let
 * go, results, transfers -- until nothing is. */
void ocd_netloop_seam_pump(ocd_netloop_test *t);
/* One turn's timed sweeps (maintenance, scheduled sends, lapsed pauses and
 * presence, connections that never signed in, sessions in use, the relay's
 * silent participants and the call seats nobody came back to), at whatever the
 * clock reads -- held and advanced by the test (ocs/clock.h) -- and then what
 * they started, run to the end. */
void ocd_netloop_seam_tick(ocd_netloop_test *t);
/* The call relay, pumped: every datagram waiting on its socket relayed, and
 * what that started run to the end. How many it took in. */
size_t ocd_netloop_seam_relay(ocd_netloop_test *t);
/* What has crossed the relay's UDP socket so far (relay.h); zeros with none. */
void ocd_netloop_seam_relay_traffic(ocd_netloop_test *t, ocd_relay_traffic *out);
/* The loop's workers stepped on the caller's thread at the clock as it reads
 * now -- read-aloud's renders, voice input's segments, the exports and the
 * recordings waiting -- and what they posted delivered, until none has anything
 * left to do. How many things they did. */
size_t ocd_netloop_seam_work(ocd_netloop_test *t);
/* In-workspace apps (ocd_netloop_set_apprt): up to `ms` for one of their
 * workers to call or end, then what it asked done and delivered. 1 if one did. */
int ocd_netloop_seam_apprt_wait(ocd_netloop_test *t, int ms);
/* The content checks with the DLP workers now (DLP.md): a lane's first only. */
int ocd_netloop_seam_dlp_queued(ocd_netloop_test *t);
/* The first connection's feed, output and take, as above. */
int ocd_netloop_seam_feed(ocd_netloop_test *t, const uint8_t *data, size_t len);
const uint8_t *ocd_netloop_seam_output(const ocd_netloop_test *t, size_t *len);
void ocd_netloop_seam_take(ocd_netloop_test *t);
/* Whether bytes were written to any connection after it was closed (a broken
 * contract: a closed connection is sent nothing more). */
int ocd_netloop_seam_wrote_after_close(const ocd_netloop_test *t);
/* Close every connection still open, wait for whatever their jobs still owe,
 * and free the loop's state, its workers included; the call socket is given
 * back. */
void ocd_netloop_seam_stop(ocd_netloop_test *t);
#endif /* OC_TEST_SEAMS */

#endif /* OCD_NETLOOP_H */
