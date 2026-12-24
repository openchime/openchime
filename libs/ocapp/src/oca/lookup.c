/*
 * OpenChime client — finding a workspace. See lookup.h.
 */

#include "oca/lookup.h"

#include "ocs/thread.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct oca_lookup {
    char               ws[256];
    int                ask, have_fp;
    unsigned char      fp[32];
    oca_cancel        *cancel;
    atomic_int         done;           /* `r` is written, and is the owner's to read */
    atomic_int         holders;        /* the owner, and the thread while it runs */
    oca_lookup_result  r;
#ifdef OC_TEST_SEAMS
    oca_lookup_steps   steps;
#endif
};

static void let_go(oca_lookup *l) {
    if (atomic_fetch_sub(&l->holders, 1) != 1) return;
    oca_cancel_free(l->cancel);
    free(l);
}

static oca_resolve_status step_resolve(oca_lookup *l) {
#ifdef OC_TEST_SEAMS
    if (l->steps.resolve) return l->steps.resolve(l->steps.ctx, l->ws, &l->r.ep, l->cancel);
#endif
    return oca_resolve_ex(l->ws, oca_default_suffix(), &l->r.ep, l->cancel);
}

static int step_probe(oca_lookup *l) {
    const oca_endpoint *ep = &l->r.ep;
    const unsigned char *fp = l->have_fp ? l->fp : NULL;
#ifdef OC_TEST_SEAMS
    if (l->steps.probe) return l->steps.probe(l->steps.ctx, ep, fp, l->r.src, OCA_LOOKUP_SOURCES, &l->r.seen, l->cancel);
#endif
    return oca_net_probe_ex(ep->domain, ep->host, ep->port, ep->fingerprint, fp, l->r.src, OCA_LOOKUP_SOURCES,
                            &l->r.seen, l->cancel);
}

/* Both steps, then the thread's hold on it. */
static void run(oca_lookup *l) {
    l->r.status = step_resolve(l);
    if (l->r.status == OCA_RESOLVE_OK && l->ask && !oca_cancelled(l->cancel)) l->r.n = step_probe(l);
    atomic_store(&l->done, 1);
    let_go(l);
}

static void *lookup_main(void *arg) {
    run(arg);
    return NULL;
}

static oca_lookup *lookup_new(const char *workspace, int ask, const unsigned char *trusted_fp) {
    oca_lookup *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    if (!(l->cancel = oca_cancel_new())) { free(l); return NULL; }
    snprintf(l->ws, sizeof l->ws, "%s", workspace ? workspace : "");
    l->ask = ask;
    if (trusted_fp) { memcpy(l->fp, trusted_fp, sizeof l->fp); l->have_fp = 1; }
    atomic_init(&l->done, 0);
    atomic_init(&l->holders, 2);
    return l;
}

oca_lookup *oca_lookup_start(const char *workspace, int ask, const unsigned char *trusted_fp) {
    oca_lookup *l = lookup_new(workspace, ask, trusted_fp);
    if (!l) return NULL;
    ocs_thread th;
    if (ocs_thread_create(&th, lookup_main, l) != 0) {
        oca_cancel_free(l->cancel);
        free(l);
        return NULL;
    }
    ocs_thread_detach(th);
    return l;
}

const oca_lookup_result *oca_lookup_done(oca_lookup *l) {
    return l && atomic_load(&l->done) ? &l->r : NULL;
}

void oca_lookup_end(oca_lookup *l) {
    if (!l) return;
    oca_cancel_set(l->cancel);
    let_go(l);
}

void oca_lookup_name(const char *workspace, char *out, size_t cap) {
    char domain[288];
    if (oca_workspace_key(workspace, oca_default_suffix(), domain, sizeof domain) != 0)
        snprintf(domain, sizeof domain, "%s", workspace ? workspace : "");
    snprintf(out, cap, "%s", domain);
}

#ifdef OC_TEST_SEAMS
oca_lookup *oca_lookup_seam_start(const char *workspace, int ask, const unsigned char *trusted_fp,
                                  const oca_lookup_steps *steps) {
    oca_lookup *l = lookup_new(workspace, ask, trusted_fp);
    if (l) l->steps = *steps;
    return l;
}
void oca_lookup_seam_run(oca_lookup *l) { run(l); }
#endif
