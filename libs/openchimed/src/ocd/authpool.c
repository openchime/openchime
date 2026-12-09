/* The auth pool. See authpool.h. */

#include "ocd/authpool.h"
#include "ocd/harness.h"
#include "ocx/hpke.h"

#include <pthread.h>
#include <stdlib.h>

#define AUTHPOOL_MAX 8

struct ocd_authpool {
    pthread_mutex_t  mu;
    pthread_cond_t   cv;
    ocd_auth_check   *head, *tail;
    int              stop;
    int              hold;
    size_t           waiting;
    pthread_t        th[AUTHPOOL_MAX];
    int              n;
    ocd_authpool_done done;
    void            *ctx;
};

/* One check, made and handed back. */
static void run_check(ocd_authpool *p, ocd_auth_check *c) {
    uint8_t derived[OCD_PW_HASH_LEN];
    if (c->password)
        c->ok = ocd_pw_derive(c->password, c->pwlen, c->salt, c->slen, c->mem, derived) == 0 &&
                ocd_ct_eq(derived, c->stored, OCD_PW_HASH_LEN);
    else
        c->ok = c->new_password != NULL;   /* derive-only */
    ocx_e2e_wipe(derived, sizeof derived);
    c->derived = c->ok == 1 && c->new_password &&
                 ocd_pw_derive(c->new_password, c->new_pwlen, c->new_salt, sizeof c->new_salt,
                              c->new_mem, c->new_hash) == 0;
    p->done(c, p->ctx);
    OCD_HARNESS_WORK_END();
}

/* The next check to make, taken off the queue; NULL when there is none, the
 * queue is held, or the pool is stopping. Called with `mu` held. */
static ocd_auth_check *take_locked(ocd_authpool *p) {
    if (p->stop || p->hold || !p->head) return NULL;
    ocd_auth_check *c = p->head;
    p->head = c->next;
    if (!p->head) p->tail = NULL;
    p->waiting--;
    return c;
}

static void *pool_loop(void *arg) {
    ocd_authpool *p = arg;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        while (!p->stop && (!p->head || p->hold)) pthread_cond_wait(&p->cv, &p->mu);
        if (p->stop) { pthread_mutex_unlock(&p->mu); break; }   /* the rest go back in stop */
        ocd_auth_check *c = take_locked(p);
        pthread_mutex_unlock(&p->mu);
        run_check(p, c);
    }
    return NULL;
}

ocd_authpool *ocd_authpool_start(int nthreads, ocd_authpool_done done, void *ctx) {
    if (nthreads < 0) nthreads = 0;
    if (nthreads > AUTHPOOL_MAX) nthreads = AUTHPOOL_MAX;
    ocd_authpool *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
    p->done = done;
    p->ctx = ctx;
    for (int i = 0; i < nthreads; i++)
        if (pthread_create(&p->th[p->n], NULL, pool_loop, p) == 0) p->n++;
    if (p->n < nthreads) {
        p->stop = 1;
        pthread_cond_broadcast(&p->cv);
        for (int i = 0; i < p->n; i++) pthread_join(p->th[i], NULL);
        pthread_cond_destroy(&p->cv);
        pthread_mutex_destroy(&p->mu);
        free(p);
        return NULL;
    }
    return p;
}

void ocd_authpool_submit(ocd_authpool *p, ocd_auth_check *chk) {
    chk->next = NULL;
    OCD_HARNESS_WORK_BEGIN();                /* until it comes back (harness.h) */
    pthread_mutex_lock(&p->mu);
    if (p->stop) {
        pthread_mutex_unlock(&p->mu);
        chk->ok = -1;
        p->done(chk, p->ctx);
        OCD_HARNESS_WORK_END();
        return;
    }
    if (p->tail) p->tail->next = chk; else p->head = chk;
    p->tail = chk;
    p->waiting++;
    pthread_cond_signal(&p->cv);
    pthread_mutex_unlock(&p->mu);
}

void ocd_authpool_hold(ocd_authpool *p, int on) {
    pthread_mutex_lock(&p->mu);
    p->hold = on;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
}

size_t ocd_authpool_waiting(ocd_authpool *p) {
    pthread_mutex_lock(&p->mu);
    size_t n = p->waiting;
    pthread_mutex_unlock(&p->mu);
    return n;
}

#ifdef OC_TEST_SEAMS
int ocd_authpool_seam_step(ocd_authpool *p) {
    pthread_mutex_lock(&p->mu);
    ocd_auth_check *c = take_locked(p);
    pthread_mutex_unlock(&p->mu);
    if (!c) return 0;
    run_check(p, c);
    return 1;
}
#endif

void ocd_authpool_stop(ocd_authpool *p) {
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    p->stop = 1;
    ocd_auth_check *rest = p->head;
    p->head = p->tail = NULL;
    p->waiting = 0;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
    for (ocd_auth_check *c = rest, *n; c; c = n) {
        n = c->next;
        c->ok = -1;
        p->done(c, p->ctx);
        OCD_HARNESS_WORK_END();
    }
    for (int i = 0; i < p->n; i++) pthread_join(p->th[i], NULL);
    pthread_cond_destroy(&p->cv);
    pthread_mutex_destroy(&p->mu);
    free(p);
}
