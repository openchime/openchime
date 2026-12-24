/*
 * OpenChime client — network thread (ARCH-62).
 *
 * Owns the TLS socket for one connection: connect → TLS handshake (ARCH-10) →
 * HELLO/WELCOME → (stub) AUTH → read loop dispatching server frames into `to_ui`
 * as oca_ev, while draining user oca_cmd from `from_ui` to send. Blocking-style
 * over a non-blocking socket polled with a short timeout so it can interleave
 * sends.
 */

#ifndef OCA_NET_H
#define OCA_NET_H

#include "oca/cancel.h"
#include "oca/callsig.h"
#include "oca/event.h"
#include "oca/queue.h"
#include "oca/resolve.h"
#include "ocp/secret.h"

#include <stdatomic.h>

typedef struct oca_net oca_net;

/* One way a workspace signs people in, as its AUTH_CHALLENGE lists it. `kind` is
 * OCW_SOURCE_LOCAL (a password form) or a browser source (a button). */
typedef struct { char id[64]; char label[96]; uint8_t kind; } oca_signin_source;
#define OCA_PROBE_UNREACHABLE (-1)
#define OCA_PROBE_VERSION     (-2)   /* the server speaks another protocol version */

/* Connect, read how the workspace signs people in, and leave — so a frontend can
 * draw the right controls before asking for anything. Blocking, until the server
 * answers or its connection ends (lookup.h asks off the thread that draws); returns the number of sources written to `out`, or OCA_PROBE_*.
 * `workspace` is the workspace's domain or key, named in the handshake as the
 * sign-in connection names it; NULL names `host`. */
int oca_net_probe(const char *workspace, const char *host, int port, oca_signin_source *out, int max);

/* A certificate shown to the person to judge (ARCH-10): its fingerprint, and
 * the certificate itself for a frontend that shows it (der_len 0 if it was
 * larger than OCA_CERT_DER_MAX). */
typedef struct {
    char    fp_hex[65];
    uint8_t der[OCA_CERT_DER_MAX];
    size_t  der_len;
} oca_cert_seen;

/* The certificate a probe was shown was not one to trust (ARCH-10): no trusted
 * root vouches for it and `trusted_fp` (what the person trusted, or NULL) is not
 * it. It is described in `seen`. */
#define OCA_PROBE_UNTRUSTED   (-3)
/* The workspace published a fingerprint (`published`, its hex as the
 * `.well-known` document gives it, else NULL or "") and the certificate is
 * not that one: refused, never put to the person to trust. */
#define OCA_PROBE_UNPUBLISHED (-4)
#define OCA_UNPUBLISHED_SENTENCE "this workspace publishes the certificate its server should present, and the " \
                                 "server presented a different one: the connection was refused"
/* Given up, as unreachable, once `cancel` (NULL: none) is set. */
int oca_net_probe_ex(const char *workspace, const char *host, int port, const char *published,
                    const unsigned char *trusted_fp, oca_signin_source *out, int max, oca_cert_seen *seen,
                    oca_cancel *cancel);

/* What a probe makes of a daemon's answer to its HELLO -- `answer`, the
 * WELCOME (or REJECT) and the AUTH_CHALLENGE as they came -- with no connection:
 * the number of sources written to `out`, or OCA_PROBE_*. */
int oca_net_probe_read(const uint8_t *answer, size_t len, oca_signin_source *out, int max);

/* Trust the certificate with this fingerprint -- one the person was shown
 * (OCA_EV_CERT_UNTRUSTED) and accepted: kept for the workspace, and presented to
 * the next attempt. Any thread. */
void oca_net_trust_cert(oca_net *n, const unsigned char fp[32]);

/* 1 when the daemon's pages open directly, its certificate vouched for by a
 * trusted authority -- so a link to one works from any browser -- else 0. */
int oca_net_pages_direct(oca_net *n);

/* One of the daemon's own pages -- `page` "account/password", `query` its
 * query or NULL -- as the browser should open it (AUTH.md §8.10): the daemon's
 * own https origin when a trusted authority vouched for its certificate, else a
 * loopback tunnel carried for ten minutes to the certificate this client
 * accepted. The URL into `url`. -1 before any connection has got that far. UI
 * thread. */
int oca_net_open_page(oca_net *n, const char *page, const char *query, char *url, size_t cap);

/* Start the network thread for `host`:`port` with the session `token`, the store
 * at `store_path` and the OS secret store `secret`, talking to the UI through
 * `to_ui` and `from_ui`. `workspace_key` is the key the workspace's credential
 * entry is filed under (oca_workspace_key of what the person typed); NULL keys
 * it by "host:port". An entry found under "host:port" is moved to the key on
 * first use. With `pin_only` set nothing about the session is kept —
 * no token, owner, device key or book entry, which is what Remember-me off means —
 * but the workspace's trusted fingerprint still is: it is not a secret, and without it every
 * connection is a first connection (ARCH-10).
 * `published_pin` is the certificate fingerprint the workspace PUBLISHED
 * (ARCH-10, via `.well-known`; NULL when it published none, 32 bytes when it
 * did). It is used only where there is no stored pin yet -- the first connection,
 * the one trust-on-first-use cannot check -- and a daemon presenting anything
 * else is refused rather than pinned. A stored pin still wins: it is what this
 * person already trusted, and a document cannot overrule it.
 * It signs in with `source_id`
 * and, for a browser sign-in, carrying the invitation `invite` (hex) to the
 * sign-up page -- both set before the thread runs. */
oca_net *oca_net_start_signin(const char *workspace_key, const char *host, int port,
                            const char *token, const char *source_id, const char *invite,
                            const char *store_path, ocp_secret *secret,
                            int pin_only, const unsigned char *published_pin,
                            oca_queue *to_ui, oca_queue *from_ui);
/* A browser sign-in's result, for a client that could not wait for it: the
 * token the daemon's page sent back (AUTH.md §8.2), with the source and the
 * PKCE verifier the sign-in began with, and the state for a provider's code
 * (NULL otherwise). The web client (WEB.md) resumes its sign-in this way after
 * the browser comes back to it. */
typedef struct {
    const char *source_id, *verifier, *token, *state;
} oca_signin_result;
/* As oca_net_start_signin, presenting `result` as the first thing: AUTH with
 * it, no AUTH_BEGIN. */
oca_net *oca_net_start_signin_result(const char *workspace_key, const char *host, int port,
                                   const oca_signin_result *result,
                                   const char *store_path, ocp_secret *secret,
                                   int pin_only, const unsigned char *published_pin,
                                   oca_queue *to_ui, oca_queue *from_ui);
/* As oca_net_start_signin to a local account, opening first the page that sets
 * a new password with the reset's token `reset` (hex), which goes on to the
 * sign-in (AUTH.md §2). */
oca_net *oca_net_start_reset(const char *workspace_key, const char *host, int port, const char *reset,
                           const char *store_path, ocp_secret *secret,
                           int pin_only, const unsigned char *published_pin,
                           oca_queue *to_ui, oca_queue *from_ui);
/* With the session stored, for a workspace whose server the thread finds first,
 * by the name `workspace` (oca_client_start_named): OCA_EV_FOUND. `finder` is
 * called on the thread, and returns at once when `stop` is set. */
typedef oca_resolve_status (*oca_net_finder)(const char *workspace, oca_endpoint *out, const atomic_int *stop);
oca_net *oca_net_start_named(const char *workspace_key, const char *workspace, oca_net_finder finder,
                             const char *store_path, ocp_secret *secret,
                             int pin_only, oca_queue *to_ui, oca_queue *from_ui);
/* As oca_net_start_signin, signing in to a local account with a device code
 * (AUTH.md §8.11): OCA_EV_AUTH_DEVICE carries the code and where to enter it,
 * and the thread polls until it is approved, refused or runs out. */
oca_net *oca_net_start_device(const char *workspace_key, const char *host, int port,
                            const char *store_path, ocp_secret *secret,
                            int pin_only, const unsigned char *published_pin,
                            oca_queue *to_ui, oca_queue *from_ui);

/* Cut short the reconnect backoff so the next attempt happens immediately (no-op
 * if not currently backing off). */
void oca_net_reconnect(oca_net *n);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* 1 when the thread has nothing under way: it has ended, or it waits for the
 * person or for a time the held clock has not reached. While a connection
 * serves, a SYNC is what says when it is done. */
int  oca_net_idle_harness(oca_net *n);
int  oca_net_transfers_harness(oca_net *n);   /* its transfers not over yet; one held is at rest */
/* Every upload stopped once `bytes` of it are sent; UINT64_MAX lets them go. */
void oca_net_upload_hold_harness(uint64_t bytes);
#endif

/* Stop waiting for the browser (the person pressed cancel). */
void oca_net_cancel_signin(oca_net *n);

/* Set the synced-settings bucket id for this client (default "tui"). Call once
 * right after start, before soliciting settings; identifies the per-frontend
 * bucket so a TUI's synced prefs stay separate from a future GUI's. */
void oca_net_set_client_type(oca_net *n, const char *client_type);

/* The media engine calls go to (callsig.h); NULL removes it. Returns once no call
 * into the old one is running, so it may be freed after. */
void oca_net_set_call_media(oca_net *n, const occ_call_media *media, void *ctx);

/* Signal the thread to stop, join it, and free. */
void oca_net_stop(oca_net *n);

/* Sends queued in the in-memory outbox but not yet acked (REQ-102/ARCH-88).
 * Safe from the UI thread: the net thread only ever publishes a count here. */
int oca_net_outbox_pending(oca_net *n);

/* How a certificate is judged (ARCH-10), in order: one a trusted root vouches
 * for under the workspace's name is taken; where the workspace published a
 * fingerprint (`published`, else NULL), the certificate is taken if it is that
 * one and refused if not; one the person trusted (`pinned`, else NULL) is
 * taken; a daemon on this machine (`host` loopback) is taken; any other is
 * refused -- as changed when the person trusted another, else as untrusted. */
typedef enum {
    OCA_CERT_TAKEN = 0,
    OCA_CERT_UNPUBLISHED,   /* not the one the workspace published */
    OCA_CERT_CHANGED,       /* not the one the person trusted */
    OCA_CERT_UNTRUSTED      /* nothing vouches for it */
} oca_cert_verdict;
oca_cert_verdict oca_net_cert_verdict(int ca_trusted, const unsigned char fp[32], const unsigned char *published,
                                    const unsigned char *pinned, const char *host);

#ifdef OC_TEST_SEAMS
/* A client whose connections run on the caller's thread, with no socket, no
 * TLS and no thread: what a daemon would send is fed in (oca_net_step_feed),
 * oca_net_step runs the connection loop one turn, and what it wrote is taken
 * out (oca_net_step_take). It is the same loop the network thread runs -- the
 * handshake, the sign-in, the serving, the reconnect and its backoff on the
 * one clock -- so a test drives it frame by frame. Each connection is opened
 * by the step that finds none: it reads WELCOME, AUTH_CHALLENGE and what
 * answers its sign-in from what was fed, and a frame not all there by then is
 * a connection lost. `result` presents a browser's sign-in, `device` signs in
 * with a device code, and neither signs in with the session the store holds
 * or else in the browser; the rest is as oca_net_start_signin's. */
oca_net *oca_net_seam_start_stepped(const char *workspace_key, const char *host, int port,
                             const oca_signin_result *result, int device,
                             const char *store_path, ocp_secret *secret,
                             int pin_only, const unsigned char *published_pin,
                             oca_queue *to_ui, oca_queue *from_ui);
#endif
/* One turn: 1 while the loop goes on, 0 once it is over (a stop, a refusal,
 * nothing to reconnect with). */
int    oca_net_step(oca_net *n);
/* Bytes from the daemon, for the connection's next reads. */
void   oca_net_step_feed(oca_net *n, const uint8_t *bytes, size_t len);
/* The daemon closes the connection: the next turn reads what was fed and ends it. */
void   oca_net_step_close(oca_net *n);
/* The daemon is gone and the connection not told of it yet: writes fail, what was fed is still read. */
void   oca_net_step_gone(oca_net *n);
/* What the connections wrote since the last take (heap, the caller frees); its length. */
size_t oca_net_step_take(oca_net *n, uint8_t **out);
#ifdef OC_TEST_SEAMS
/* The certificate the next connections present: its fingerprint, whether a
 * trusted root vouches for it, and the certificate. NULL `fp`: none, and
 * nothing is judged. */
void   oca_net_seam_step_peer(oca_net *n, const unsigned char fp[32], int ca_trusted, const uint8_t *der, size_t der_len);
#endif
/* The name the last connection would have sent in its handshake (SNI); "" for none. */
const char *oca_net_step_sni(oca_net *n);
/* How many connections have been opened. */
int    oca_net_step_connections(oca_net *n);
/* A browser sign-in's tab coming back: `request`, the HTTP request as the
 * browser sends it, handed to the listener the sign-in is waiting on. 1 when
 * it was the callback, which the next step presents; 0 for another request,
 * answered at once; -1 when nothing is waiting for a browser. */
int    oca_net_step_browser(oca_net *n, const char *request, size_t len);
/* The page the last tab handed in was answered with, NUL-terminated; its length. */
size_t oca_net_step_page(oca_net *n, char *out, size_t cap);

/* The frame dispatch with no connection behind it: bytes in, the events a live
 * connection would hand the UI out on `to_ui`. It exists so that what the
 * network thread promises about ORDER can be proven one frame at a time --
 * above all that a live message is held until its ACTION and handed on with it
 * (REQ-058, ARCH-115), which a real socket delivers in one read and so never
 * shows. `feed` returns -1 where a connection would be dropped; `free` hands on
 * whatever is still held, as a closing connection does. */
typedef struct oca_net_frames oca_net_frames;
oca_net_frames *oca_net_frames_new(oca_queue *to_ui);
int          oca_net_frames_push(oca_net_frames *f, const uint8_t *bytes, size_t len);
void         oca_net_frames_free(oca_net_frames *f);

/* Which app this is, as its devices are listed: "Desktop app", "Web app",
 * "Terminal"; a static string, set before the first connection. */
void oca_net_app_name(const char *name);

#endif /* OCA_NET_H */
