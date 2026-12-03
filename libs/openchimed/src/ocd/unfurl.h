/* Link-unfurl fetch worker (REQ-222, ARCH-105). The net thread hands it the
 * URLs of a just-committed message; it fetches each one off the hot path,
 * extracts a title + description from the HTML, and submits the result back to
 * the DB writer as an OCD_JOB_UNFURL_STORE — the same worker-owns-the-outbound
 * shape as the push emitter (ARCH-85). Fire-and-forget throughout: a fetch
 * that fails, times out, or is refused leaves nothing behind.
 *
 * The daemon dialling a USER-SUPPLIED destination is what is new here — no
 * other outbound client takes an attacker-chosen address — so every fetch
 * passes an SSRF gate first: the host is resolved and the whole fetch is
 * refused if ANY resolved address is loopback, private, link-local, multicast
 * or otherwise reserved; a redirect re-enters the same gate; responses are
 * capped in bytes, in redirects, and in time. HTTPS is CA-verified with
 * hostname checking (ARCH-10's daemon-as-client rule). */

#ifndef OCD_UNFURL_H
#define OCD_UNFURL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

struct ocd_dbwriter;   /* ocd/dbwriter.h: the writer the unfurler reports to */

/* At most OCD_UNFURL_MAX_URLS URLs of a message are unfurled (dbwriter.h, which
 * stores them). */

typedef struct ocd_unfurler ocd_unfurler;

/* Start the worker. `dbw` receives the completed fetches; every address a
 * fetch connects to is checked public first (ocd_unfurl_addr_public).
 * Returns NULL on failure. */
ocd_unfurler *ocd_unfurler_start(struct ocd_dbwriter *dbw);

/* Queue one URL of one message for fetching. Non-blocking; drops silently when
 * the queue is full (an unfurl is best-effort, a message is not). `url` need
 * not be NUL-terminated. No-op if u is NULL. */
void ocd_unfurler_fetch(ocd_unfurler *u, uint64_t channel_id, uint64_t message_id,
                       const char *url, size_t url_len);

void ocd_unfurler_stop(ocd_unfurler *u);

/* ---- exposed for testing ---- */

/* The SSRF gate's per-address verdict: 1 when `sa` is publicly routable, 0 for
 * loopback / private / link-local / CGNAT / multicast / reserved / documentation
 * ranges, in both families (a v4-mapped v6 address is judged as its v4). */
int ocd_unfurl_addr_public(const struct sockaddr *sa);

/* The host and port a link would be fetched from -- the host without the
 * brackets an IPv6 address wears in a URL -- or -1 for a link the fetcher does
 * not take (not http/https, no host, a malformed authority). */
int ocd_unfurl_url_target(const char *url, char *host, size_t hcap, char *port, size_t pcap);

/* Scan a fetched HTML buffer for og:title / og:description, falling back to
 * <title> and <meta name="description">. Decodes the basic entities, collapses
 * whitespace, and truncates on a UTF-8 boundary. Returns 0 when a non-empty
 * title was found (descr may still be empty), -1 otherwise. */
int ocd_unfurl_extract_html(const char *html, size_t len,
                           char *title, size_t title_cap,
                           char *descr, size_t descr_cap);

/* 1 when the extracted title/descr reads as a BLOCK PAGE — a bot wall's
 * access-denied, a verification challenge, a soft not-found — served with a
 * 200 the status check cannot catch. A preview of the refusal is worse than
 * no preview, so these fetches produce nothing. A false positive costs only
 * a missing card, which is this feature's normal outcome (ARCH-105). */
int ocd_unfurl_blocked(const char *title, const char *descr);

#endif /* OCD_UNFURL_H */
