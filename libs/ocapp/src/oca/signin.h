/*
 * The client's half of a browser sign-in (AUTH.md §8.1, §8.2): the per-attempt
 * verifier and its challenge, and the loopback listener the browser is sent
 * back to. Portable (POSIX and Winsock); no UI, no protocol frames — the network
 * thread drives it and the frontends only open a URL.
 */

#ifndef OCA_SIGNIN_H
#define OCA_SIGNIN_H

#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>

#include "oct/url.h"   /* oct_query_get, for what the browser brings back */

#define OCA_SIGNIN_VERIFIER_LEN  43   /* base64url of 32 random bytes */
#define OCA_SIGNIN_CHALLENGE_LEN 43   /* base64url(SHA-256(verifier)) */

/* A fresh verifier and the challenge that goes in AUTH_BEGIN — RFC 7636's
 * construction. Both NUL-terminated. Returns 0, or -1 when the operating system
 * gives no random bytes: there is no weaker fallback, because a guessable
 * verifier is no proof of anything. */
int oca_signin_verifier(char verifier[OCA_SIGNIN_VERIFIER_LEN + 1],
                       char challenge[OCA_SIGNIN_CHALLENGE_LEN + 1]);

/* Wipe a secret in a way the compiler may not remove. */
void oca_signin_wipe(void *p, size_t n);

/* The web client (WEB.md): a browser sign-in leaves the page and comes back
 * to it as a new page. What only this client holds -- the PKCE verifier and
 * the source signed in with -- is stashed in the tab's session storage on the
 * way out and taken back, once, on the way in (signin.web.c). Natively there
 * is nothing to stash: the listener hears the result in this process, and
 * oca_signin_unstash is 0. */
void oca_signin_stash(const char *source, const char *verifier);
int  oca_signin_unstash(char *source, size_t scap, char *verifier, size_t vcap);

typedef struct oca_loopback oca_loopback;

/* Listen on 127.0.0.1, port chosen by the kernel, and write the redirect to give
 * the daemon — "http://127.0.0.1:<port>/cb/<secret>" — into `redirect_uri`. The
 * secret is per attempt: another local process that finds the port still cannot
 * hand this listener an answer. NULL on failure. */
oca_loopback *oca_loopback_open(char *redirect_uri, size_t cap);
/* For a direct connection's provider (AUTH.md §8.5), which registers a redirect
 * with no path and matches it: "http://127.0.0.1:<port>", the callback a GET of
 * "/". The provider's `state`, which the daemon checks, does the secret path's
 * work. It listens on [::1] at the same port as well, where it can, so a redirect
 * the daemon writes as `localhost` arrives whichever address that resolves to. */
oca_loopback *oca_loopback_open_provider(char *redirect_uri, size_t cap);
/* A test's knob: open the listener on IPv6 loopback, as a host without IPv4
 * loopback does (the redirect is then http://[::1]:<port>/...). */
void oca_loopback_force_v6(int on);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness and test builds: the listener's port, in place of one the system
 * picks; one that is taken opens no listener. 0: the system's again. */
void oca_loopback_port_harness(unsigned port);
#endif

typedef enum {
    OCA_LOOPBACK_OK        = 0,
    OCA_LOOPBACK_TIMEOUT   = -1,
    OCA_LOOPBACK_CANCELLED = -2,
    OCA_LOOPBACK_ERROR     = -3
} oca_loopback_result;

/* Serve until ONE GET arrives on the secret path and copy its query string
 * (after the '?', undecoded) into `query`. That request is left unanswered --
 * the browser keeps waiting -- until oca_loopback_answer says how the sign-in
 * went, because only the daemon knows that: a page answered at once could only
 * guess. Requests for any other path or method are answered 404 and ignored,
 * so a port scanner or a second tab ends nothing. `cancel` (may be NULL) is
 * polled; set it non-zero from another thread to stop. */
oca_loopback_result oca_loopback_wait(oca_loopback *lb, int timeout_ms, const atomic_int *cancel,
                                    char *query, size_t qcap);

typedef enum {
    OCA_LOOPBACK_UNKNOWN   = 0,   /* the outcome is not known here: "go back to OpenChime" */
    OCA_LOOPBACK_SIGNED_IN = 1,   /* the daemon accepted the sign-in */
    OCA_LOOPBACK_REFUSED   = 2    /* it did not; `why` says why, in the person's words */
} oca_loopback_outcome;

/* Answer the browser tab whose callback oca_loopback_wait returned, and close it.
 * Nothing once it has been answered; oca_loopback_close answers one still
 * waiting with OCA_LOOPBACK_UNKNOWN, so no tab is left hanging or told a guess.
 * The page's heading carries the outcome as data-oc-result: "signed-in",
 * "refused" or "pending", the stable marker a test reads. */
void oca_loopback_answer(oca_loopback *lb, oca_loopback_outcome outcome, const char *why);

void oca_loopback_close(oca_loopback *lb);

/* One request handed to the listener as bytes rather than over its socket --
 * `request` whole, as a browser sends it -- and judged as oca_loopback_wait
 * judges what arrives: 1 for the callback, its query (after the '?',
 * undecoded) copied into `query` and its tab left waiting for
 * oca_loopback_answer; 0 for anything else, answered at once with 404; -1 for
 * a callback whose query does not fit. What a request handed in was answered
 * with is kept for oca_loopback_page. */
int oca_loopback_take(oca_loopback *lb, const char *request, size_t len, char *query, size_t qcap);
/* That page, NUL-terminated, into `out`; its length. */
size_t oca_loopback_page(const oca_loopback *lb, char *out, size_t cap);

/* The tunnel (AUTH.md §8.10): for a daemon the browser cannot be sent to
 * directly -- its certificate is one this client trusts by fingerprint, not one
 * a browser would -- the listener also carries the daemon's sign-in pages, under
 * "/p/<secret>/", to the daemon over TLS. The browser sees a loopback origin,
 * which it treats as secure, so there is no certificate warning. Only the
 * sign-in pages are carried, only for a request naming this listener as its
 * Host, and only to the certificate the client's own connection accepted. */
typedef struct {
    char          host[256];       /* where the daemon is dialled */
    int           port;
    char          name[256];       /* the name its certificate is checked for (SNI), or "" */
    char          authority[300];  /* its origin's host[:port]: the Host and Origin the pages see */
    unsigned char fp[32];          /* the certificate the client accepted */
} oca_tunnel_target;
void oca_loopback_set_tunnel(oca_loopback *lb, const oca_tunnel_target *t);
/* "http://127.0.0.1:<port>/p/<secret>": a page's path goes after it. */
int  oca_loopback_tunnel_base(const oca_loopback *lb, char *out, size_t cap);
/* A test's knob: the tunnel's two budgets -- reaching the daemon with the
 * request, and waiting for its answer -- in ms; 0 keeps a default. */
void oca_loopback_tunnel_times(int send_ms, int answer_ms);
/* Carry pages only -- no callback is awaited -- until `timeout_ms` passes or
 * `cancel` is set: a page opened on its own (the password page). */
oca_loopback_result oca_loopback_serve(oca_loopback *lb, int timeout_ms, const atomic_int *cancel);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness, after moving the clock: every listener served past its time
 * stops taking connections now, as it would by itself at that time. */
int  oca_loopback_harness_expire(void);   /* how many */
#endif

/* One browser connection, already accepted, served as oca_loopback_wait (with
 * `query`) or oca_loopback_serve (`query` NULL) serves each one it accepts; the
 * connection is the listener's from then on. 1: it was the callback, its query
 * in `query` and the tab held for oca_loopback_answer; 0: answered and closed;
 * -1: the callback's query does not fit. For a test, which hands over one end
 * of a socket pair with the request already written. */
int  oca_loopback_handle(oca_loopback *lb, int fd, char *query, size_t qcap);

/* A test's knob: in place of each wait the listener does -- for a browser to
 * connect or send, for the daemon the tunnel dialled, `fd`, for up to `ms` --
 * call `fn`, then look without waiting. `fn` does what that much time would
 * bring: it moves the held clock (ocs/clock.h) the listener reads, presses
 * cancel, or steps a peer on the caller's thread. NULL restores the waits. */
void oca_loopback_set_waiter(void (*fn)(void *ctx, int fd, int ms), void *ctx);

#endif /* OCA_SIGNIN_H */
