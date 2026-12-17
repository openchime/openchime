/*
 * OpenChime client — finding a workspace without holding up the app.
 *
 * Two steps, on a thread of the lookup's own: where the workspace's server is
 * (oca_resolve), then, if asked to, how it signs people in (oca_net_probe_ex).
 * There is no time limit. It ends on an answer, a refusal or a lost
 * connection, and oca_lookup_end gives it up at any moment.
 */
#ifndef OCA_LOOKUP_H
#define OCA_LOOKUP_H

#include "oca/cancel.h"
#include "oca/net.h"
#include "oca/resolve.h"

#define OCA_LOOKUP_SOURCES 8

typedef struct oca_lookup oca_lookup;

typedef struct {
    oca_resolve_status status;         /* how finding the server went; the rest only when OCA_RESOLVE_OK */
    oca_endpoint       ep;
    int                n;              /* the sources in `src`, or OCA_PROBE_*; 0 when not asked */
    oca_signin_source  src[OCA_LOOKUP_SOURCES];
    oca_cert_seen      seen;           /* the certificate to judge, when `n` is OCA_PROBE_UNTRUSTED */
} oca_lookup_result;

/* Look `workspace` up, with the suffix a bare name takes (oca_default_suffix).
 * With `ask`, also how it signs people in; `trusted_fp` is the certificate the
 * person trusted for it, or NULL. NULL when it could not be started. */
oca_lookup *oca_lookup_start(const char *workspace, int ask, const unsigned char *trusted_fp);

/* What it found, or NULL while it is still looking. Belongs to the lookup. */
const oca_lookup_result *oca_lookup_done(oca_lookup *l);

/* Done with it: finished or not, it is let go at once and never reports
 * anything again. A name already handed to the system's resolver cannot be
 * called back; that finishes unseen, and its answer is dropped. NULL is fine. */
void oca_lookup_end(oca_lookup *l);

/* The server's name as a person reads it while it is looked for: the
 * workspace's domain, with the suffix a bare name takes and the port if one was
 * typed. */
void oca_lookup_name(const char *workspace, char *out, size_t cap);

#ifdef OC_TEST_SEAMS
/* A lookup whose steps are the test's, run by the test (oca_lookup_seam_run)
 * on its own thread: neither network nor thread. */
typedef struct {
    oca_resolve_status (*resolve)(void *ctx, const char *workspace, oca_endpoint *out, oca_cancel *cancel);
    int (*probe)(void *ctx, const oca_endpoint *ep, const unsigned char *trusted_fp, oca_signin_source *out,
                 int max, oca_cert_seen *seen, oca_cancel *cancel);
    void *ctx;
} oca_lookup_steps;
oca_lookup *oca_lookup_seam_start(const char *workspace, int ask, const unsigned char *trusted_fp,
                                  const oca_lookup_steps *steps);
void oca_lookup_seam_run(oca_lookup *l);
#endif

#endif /* OCA_LOOKUP_H */
