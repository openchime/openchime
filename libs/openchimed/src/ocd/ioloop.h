/*
 * The daemon's I/O threads (ARCH-22): everything a connection does on the wire,
 * so the event loop sees only plaintext.
 *
 * The event loop accepts a connection and hands its socket here. From then on
 * one I/O thread owns it for its life -- the PROXY v2 header, the TLS handshake,
 * decryption, reassembly into frames, encryption and writing -- and talks to the
 * event loop through two queues:
 *
 *   events, I/O -> loop   SOURCE (a forwarder's PROXY v2 header named the
 *                         client; the thread waits for PROCEED or CLOSE before
 *                         spending a handshake on it), OPENED (handshake done: the peer, and whether it
 *                         negotiated oc/1), FRAME (one whole binary-protocol
 *                         frame), HTTP_REQ (an HTTP connection's request for a
 *                         route the loop answers, parsed), BODY (a piece of a
 *                         streamed request's body, OCD_HTTP_STREAM, in order),
 *                         WRITTEN (how much has been written so far),
 *                         CLOSED (the connection is finished).
 *   commands, loop -> I/O PROCEED (after SOURCE), SEND (bytes to write, optionally closing after),
 *                         PAUSE / RESUME reading, CLOSE.
 *
 * A connection belongs to thread conn_id % nthreads, so each of its mbedTLS
 * contexts is only ever touched by one thread, as mbedTLS requires, and the one
 * FIFO each way keeps its frames in the order they arrived and its output in
 * the order it was sent.
 *
 * HTTP (ARCH-32) is parsed and routed here, against the site of the listener
 * the connection came from (http.h): the TLS port's for a peer that did not
 * negotiate oc/1, the health port's for a plaintext connection (ARCH-25). A
 * route that touches no state, and every refusal -- 400, 404, 405, 408, 413 --
 * is answered on the I/O thread; only a request for an OCD_HTTP_LOOP route is
 * reported. A request that has not arrived whole within the request timeout is
 * answered 408. One request per connection: what follows it is not read.
 *
 * The socket is closed only when the loop says so (CLOSE), never by the I/O
 * thread alone: the loop indexes connections by descriptor, and a descriptor
 * closed underneath it could be handed to the next connection it accepts while
 * it still held the old one. An I/O thread that finds a connection finished
 * reports CLOSED and waits.
 */

#ifndef OCD_IOLOOP_H
#define OCD_IOLOOP_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/http.h"
#include "ocw/protocol.h"
#include "ocd/proxyproto.h"
#include "ocn/tls.h"

typedef struct ocd_ioloop ocd_ioloop;

typedef enum { OCD_IO_SOURCE, OCD_IO_OPENED, OCD_IO_FRAME, OCD_IO_HTTP_REQ, OCD_IO_WRITTEN, OCD_IO_CLOSED,
               OCD_IO_BODY } ocd_io_kind;

/* How long an HTTP connection has to send its whole request, from the moment
 * it can (the handshake done, or the plaintext socket adopted). */
#define OCD_HTTP_REQUEST_TIMEOUT_MS 10000u

typedef struct ocd_io_event {
    ocd_io_kind kind;
    uint64_t   conn_id;
    int        fd;
    int        http;           /* OPENED: did not negotiate oc/1 (ARCH-54), or plaintext */
    char       source[46];     /* SOURCE / OPENED: the peer, as a PROXY v2 header named it if trusted */
    uint64_t   written;        /* WRITTEN: bytes written to the socket since it opened.
                                * The loop counts what it sent; the difference is
                                * what is waiting, and no report can be stale. */
    uint8_t   *data;           /* FRAME: the frame. HTTP_REQ: method, path and body, in turn */
    size_t     len;
    /* HTTP_REQ: the parts' lengths, and whether the body is JSON. Only one is
     * reported per connection: what follows it is not read. */
    size_t     method_len, path_len, body_len;
    int        is_json;
    /* ...and, after the body, the Host and Origin headers (the sign-in pages'
     * same-origin check), and whether the body is a form. */
    size_t     host_len, origin_len;
    int        is_form;
    /* ...and, after those, the headers the MCP endpoint reads (http.h). */
    size_t     auth_len, mcpv_len, mcpm_len, mcpn_len, htime_len, hsig_len;
    size_t     idem_len;   /* ...and Idempotency-Key, last */
    /* HTTP_REQ on an OCD_HTTP_STREAM route: the body's declared length, which
     * follows in BODY events (`data`, `len`) rather than in this one. A
     * streamed request whose sender goes quiet for the request timeout while
     * its connection is being read is closed (CLOSED). */
    uint64_t   stream_len;
    struct ocd_io_event *next;
} ocd_io_event;

/* `nthreads` threads terminating TLS with `tls`, whose configuration they share
 * (it is read-only, and its random generator is mbedTLS's thread-safe one).
 * `trusted` names the forwarders whose PROXY v2 header is read. `tls_site` is
 * what an HTTP peer on the TLS port is served, `plain_site` what a plaintext
 * connection is (either NULL: 404 for everything). All three must outlive the
 * pool. With `nthreads` 0, no thread is started: one thread's work waits
 * until ocd_ioloop_step does it on the caller's thread (a test's stepped
 * mode). NULL on failure. */
ocd_ioloop *ocd_ioloop_start(int nthreads, ocn_tls_server *tls, const ocd_trusted_proxies *trusted,
                           const ocd_http_site *tls_site, const ocd_http_site *plain_site);
/* Without threads: one turn of the one thread's work, on the caller's thread,
 * never waiting -- the commands queued, every connection whose socket is
 * ready, those whose read budget ran out on the turn before, and the HTTP
 * requests past their deadline on the one clock (ocs/clock.h). How many
 * connections and command batches were served: 0 when nothing was ready. 0,
 * doing nothing, for a pool with threads. */
int ocd_ioloop_step(ocd_ioloop *io);
/* Stop the threads and close every socket they still hold. */
void ocd_ioloop_stop(ocd_ioloop *io);

/* Plaintext the I/O threads have read from clients since the last reset: the
 * total, and the most read from one connection in one turn of its thread
 * (ocd_netloop_stats_get reports both). */
void ocd_ioloop_read_stats(uint64_t *bytes, uint64_t *turn_max);
void ocd_ioloop_read_stats_reset(void);

/* Readable when events are waiting. */
int          ocd_ioloop_eventfd(const ocd_ioloop *io);
ocd_io_event *ocd_ioloop_next(ocd_ioloop *io);
void         ocd_io_event_free(ocd_io_event *e);

/* Hand an accepted, non-blocking socket over. `via_proxy`: it came from a trusted
 * forwarder and begins with a PROXY v2 header. -1 if the command could not be
 * queued (the caller closes the socket). */
int  ocd_ioloop_adopt(ocd_ioloop *io, int fd, uint64_t conn_id, const char *source, int via_proxy);
/* Hand over a plaintext HTTP socket (the health port, ARCH-25): no TLS and no
 * PROXY header; it is OPENED at once, as HTTP, and served `plain_site`. */
int  ocd_ioloop_adopt_plain(ocd_ioloop *io, int fd, uint64_t conn_id, const char *source);
/* Write `len` bytes (copied), in order after everything sent before; with
 * `close_after`, finish the connection once they are written. */
int  ocd_ioloop_send(ocd_ioloop *io, uint64_t conn_id, int fd, const uint8_t *buf, size_t len,
                    int close_after);
void ocd_ioloop_pause(ocd_ioloop *io, uint64_t conn_id, int fd, int paused);
/* After SOURCE: go on to the handshake. */
void ocd_ioloop_proceed(ocd_ioloop *io, uint64_t conn_id, int fd);
/* Write what is queued if the socket takes it now, then close the socket. The
 * connection's last message is this; nothing more is reported for it. */
void ocd_ioloop_close(ocd_ioloop *io, uint64_t conn_id, int fd);

/* The request timeout, OCD_HTTP_REQUEST_TIMEOUT_MS unless set (0 restores it); a
 * test's knob, so a stalled client can be seen without waiting ten seconds.
 * Any thread; process-wide. */
void ocd_ioloop_set_http_timeout_ms(uint64_t ms);

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* A test harness's barrier over the threads: each takes in all its sockets
 * hold, and answers the requests the clock has run out on, until a turn finds
 * nothing. A number for ocd_ioloop_settled_harness, 1 once every thread has
 * done so and the loop has taken every event they made; the event descriptor
 * is written as each finishes. With no threads there is nothing to wait for. */
uint64_t ocd_ioloop_settle_harness(ocd_ioloop *io);
int      ocd_ioloop_settled_harness(ocd_ioloop *io, uint64_t n);
#endif

/* The soft level: WRITTEN is reported each time a connection's waiting output
 * falls to or below it from above, and whenever it empties. */
#define OCD_IO_SOFT (256u * 1024u)

#endif /* OCD_IOLOOP_H */
