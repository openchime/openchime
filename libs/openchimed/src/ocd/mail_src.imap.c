/*
 * Mail from a mailbox of the operator's (mail_src.h).
 */

#include "ocd/activity.h"
#include "ocd/mail_src.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocs/clock.h"

struct ocd_mail_box {
    ocd_mail_in    *in;
    ocd_imap_opts   o;
    char           *s[5];
    pthread_t       thread;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             stop;
};

uint64_t ocd_mail_box_backoff(int n) {
    uint64_t ms = 5000;
    for (int i = 1; i < n && ms < 600000; i++) ms *= 2;
    return ms < 600000 ? ms : 600000;
}

static int stopping(void *ctx) { return __atomic_load_n(&((ocd_mail_box *)ctx)->stop, __ATOMIC_ACQUIRE); }

/* What could not be posted now is offered again; everything else is put away. */
static int take(void *ctx, const char *raw, size_t len) {
    ocd_mail_box *b = ctx;
    ocd_mail_trust t = { NULL, -1 };
    int s = raw ? ocd_mail_in_take(b->in, raw, len, &t) : OCD_MAIL_OVER;
    if (s != OCD_MAIL_TAKEN && s != OCD_MAIL_RETRY && s != OCD_MAIL_BUSY) fprintf(stderr, "openchimed: an email from the mailbox was not posted (%d)\n", s);
    return s != OCD_MAIL_RETRY && s != OCD_MAIL_BUSY;
}

static void *worker(void *arg) {
    ocd_mail_box *b = arg;
    int failed = 0;
    while (!stopping(b)) {
        char err[200] = "";
        int ready = 0;
        if (ocd_imap_watch(&b->o, take, stopping, b, &ready, err, sizeof err) == 0) break;
        failed = ready ? 1 : failed + 1;
        if (!stopping(b) && (failed == 1 || failed % 10 == 0)) fprintf(stderr, "openchimed: the mailbox: %s\n", err);
        uint64_t until = ocs_clock_mono_ms() + ocd_mail_box_backoff(failed);
        ocd_activity_wake_at(OCD_WAKE_MAIL, ocs_clock_wall_ms() + ocd_mail_box_backoff(failed));   /* the next look (activity.h) */
        pthread_mutex_lock(&b->mu);
        while (!b->stop && ocs_clock_mono_ms() < until) ocs_clock_wait_until(&b->cv, &b->mu, CLOCK_MONOTONIC, until);
        pthread_mutex_unlock(&b->mu);
        ocd_activity_wake_at(OCD_WAKE_MAIL, 0);
    }
    return NULL;
}

static void drop(ocd_mail_box *b) {
    for (volatile char *z = b->s[2]; z && *z; z++) *z = 0;
    for (int i = 0; i < 5; i++) free(b->s[i]);
    pthread_mutex_destroy(&b->mu);
    pthread_cond_destroy(&b->cv);
    free(b);
}

ocd_mail_box *ocd_mail_box_start(ocd_mail_in *in, const ocd_imap_opts *o) {
    ocd_mail_box *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    const char *from[5] = { o->host, o->user, o->password, o->folder, o->done };
    int ok = 1;
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&b->cv, &a);
    pthread_condattr_destroy(&a);
    pthread_mutex_init(&b->mu, NULL);
    b->in = in;
    b->o = *o;
    for (int i = 0; i < 5; i++) ok &= (b->s[i] = strdup(from[i] ? from[i] : "")) != NULL;
    b->o.host = b->s[0]; b->o.user = b->s[1]; b->o.password = b->s[2]; b->o.folder = b->s[3]; b->o.done = b->s[4];
    if (!ok || pthread_create(&b->thread, NULL, worker, b) != 0) { drop(b); return NULL; }
    return b;
}

void ocd_mail_box_stop(ocd_mail_box *b) {
    if (!b) return;
    pthread_mutex_lock(&b->mu);
    __atomic_store_n(&b->stop, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&b->cv);
    pthread_mutex_unlock(&b->mu);
    pthread_join(b->thread, NULL);
    drop(b);
}
