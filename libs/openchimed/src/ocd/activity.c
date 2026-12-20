/* What keeps the daemon busy (activity.h). One lock over a handful of counts:
 * the sources change them at the pace work starts and ends, which a mutex
 * carries, and a change of idle or busy is decided under it, once. */

#include "ocd/activity.h"
#include "ocs/clock.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *const KIND_KEY[OCD_BUSY_KINDS] = {
    "sessions", "requests", "calls", "callWork", "outgoing", "imports", "exports", "appJobs",
};

/* The requests of the last minute, by the second they were answered in on the
 * monotonic clock: a bucket counts while its second is under a minute old. */
#define REQ_BUCKETS (OCD_ACTIVITY_REQUEST_WINDOW_MS / 1000u)

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_count[OCD_BUSY_KINDS];        /* the requests' slot is unused: the buckets count them */
static uint64_t g_req_sec[REQ_BUCKETS];
static uint32_t g_req_n[REQ_BUCKETS];
static uint64_t g_req_last_ms;                  /* monotonic: the last request answered, 0 for none */
static uint64_t g_wake[OCD_WAKE_KINDS];
static int      g_on;                           /* a managed box: kept (ocd_activity_start) */
static int      g_known;                        /* idle or busy decided at least once */
static int      g_idle;
static uint64_t g_idle_since;
static void   (*g_watch)(void *ctx);
static void    *g_watch_ctx;

/* The requests answered in the minute before `now_ms` (monotonic). Lock held. */
static uint32_t requests_in_window(uint64_t now_ms) {
    uint64_t sec = now_ms / 1000u;
    uint32_t n = 0;
    for (unsigned i = 0; i < REQ_BUCKETS; i++)
        if (g_req_n[i] && g_req_sec[i] + REQ_BUCKETS > sec) n += g_req_n[i];
    return n;
}

/* Decide idle or busy now, and on a change call the watcher. Lock held: the
 * watcher runs under it, so once ocd_activity_watch returns the old one is
 * never called again. The watcher takes only its own lock. */
static void decide(uint64_t now_mono) {
    int busy = requests_in_window(now_mono) > 0;
    for (int k = 0; k < OCD_BUSY_KINDS && !busy; k++)
        if (k != OCD_BUSY_REQUESTS && g_count[k]) busy = 1;
    int idle = !busy;
    if (g_known && idle == g_idle) return;
    int changed = g_known;
    g_known = 1;
    g_idle = idle;
    g_idle_since = idle ? ocs_clock_wall_ms() : 0;
    if (changed && g_watch) g_watch(g_watch_ctx);
}

static void settle(void) {
    decide(ocs_clock_mono_ms());
    pthread_mutex_unlock(&g_mu);
}

int ocd_activity_on(void) { return __atomic_load_n(&g_on, __ATOMIC_RELAXED); }

void ocd_activity_start(ocd_deploy_mode mode) {
    ocd_activity_reset();
    __atomic_store_n(&g_on, mode == OCD_DEPLOY_MANAGED, __ATOMIC_RELAXED);
}

void ocd_activity_begin(ocd_busy_kind kind) {
    if (!ocd_activity_on()) return;
    if ((unsigned)kind >= OCD_BUSY_KINDS || kind == OCD_BUSY_REQUESTS) return;
    pthread_mutex_lock(&g_mu);
    g_count[kind]++;
    settle();
}

void ocd_activity_end(ocd_busy_kind kind) {
    if (!ocd_activity_on()) return;
    if ((unsigned)kind >= OCD_BUSY_KINDS || kind == OCD_BUSY_REQUESTS) return;
    pthread_mutex_lock(&g_mu);
    if (g_count[kind]) g_count[kind]--;
    settle();
}

void ocd_activity_request(void) {
    if (!ocd_activity_on()) return;
    pthread_mutex_lock(&g_mu);
    uint64_t now = ocs_clock_mono_ms(), sec = now / 1000u;
    unsigned i = (unsigned)(sec % REQ_BUCKETS);
    if (g_req_sec[i] != sec) { g_req_sec[i] = sec; g_req_n[i] = 0; }
    g_req_n[i]++;
    g_req_last_ms = now;
    settle();
}

void ocd_activity_wake_at(ocd_wake_kind kind, uint64_t wall_ms) {
    if (!ocd_activity_on()) return;
    if ((unsigned)kind >= OCD_WAKE_KINDS) return;
    pthread_mutex_lock(&g_mu);
    g_wake[kind] = wall_ms;
    pthread_mutex_unlock(&g_mu);
}

void ocd_activity_snapshot(ocd_activity_snap *out) {
    pthread_mutex_lock(&g_mu);
    uint64_t now = ocs_clock_mono_ms();
    decide(now);
    out->idle = g_idle;
    out->idle_since_ms = g_idle_since;
    for (int k = 0; k < OCD_BUSY_KINDS; k++) out->busy[k] = g_count[k];
    out->busy[OCD_BUSY_REQUESTS] = requests_in_window(now);
    out->next_wake_ms = 0;
    for (int w = 0; w < OCD_WAKE_KINDS; w++)
        if (g_wake[w] && (!out->next_wake_ms || g_wake[w] < out->next_wake_ms)) out->next_wake_ms = g_wake[w];
    pthread_mutex_unlock(&g_mu);
}

uint64_t ocd_activity_quiet_at_ms(void) {
    pthread_mutex_lock(&g_mu);
    uint64_t now = ocs_clock_mono_ms();
    /* The bucket of the last request stops counting a minute after its second began. */
    uint64_t at = g_req_last_ms ? (g_req_last_ms / 1000u + REQ_BUCKETS) * 1000u : 0;
    pthread_mutex_unlock(&g_mu);
    return at && at > now ? at : UINT64_MAX;
}

/* "2026-12-20T10:15:30Z" for a wall-clock time in ms, or null for 0. */
static int put_time(char *out, size_t cap, uint64_t wall_ms) {
    if (!wall_ms) return snprintf(out, cap, "null");
    time_t t = (time_t)(wall_ms / 1000u);
    struct tm tm;
    if (!gmtime_r(&t, &tm)) return -1;
    return snprintf(out, cap, "\"%04d-%02d-%02dT%02d:%02d:%02dZ\"", tm.tm_year + 1900, tm.tm_mon + 1,
                    tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

int ocd_activity_body(const ocd_activity_snap *s, char *out, size_t cap) {
    if (!s || !out || cap == 0) return -1;
    char since[32], wake[32];
    if (put_time(since, sizeof since, s->idle ? s->idle_since_ms : 0) < 0 ||
        put_time(wake, sizeof wake, s->next_wake_ms) < 0) return -1;
    size_t n = 0;
    int w = snprintf(out, cap, "{\"version\":%d,\"idle\":%s,\"idleSince\":%s,\"busy\":{", OCD_ACTIVITY_VERSION,
                     s->idle ? "true" : "false", since);
    if (w < 0 || (size_t)w >= cap) return -1;
    n = (size_t)w;
    for (int k = 0; k < OCD_BUSY_KINDS; k++) {
        w = snprintf(out + n, cap - n, "%s\"%s\":%u", k ? "," : "", KIND_KEY[k], (unsigned)s->busy[k]);
        if (w < 0 || (size_t)w >= cap - n) return -1;
        n += (size_t)w;
    }
    w = snprintf(out + n, cap - n, "},\"nextWakeAt\":%s}", wake);
    if (w < 0 || (size_t)w >= cap - n) return -1;
    return (int)(n + (size_t)w);
}

void ocd_activity_watch(void (*fn)(void *ctx), void *ctx) {
    pthread_mutex_lock(&g_mu);
    g_watch = fn;
    g_watch_ctx = ctx;
    pthread_mutex_unlock(&g_mu);
}

void ocd_activity_reset(void) {
    pthread_mutex_lock(&g_mu);
    memset(g_count, 0, sizeof g_count);
    memset(g_req_sec, 0, sizeof g_req_sec);
    memset(g_req_n, 0, sizeof g_req_n);
    memset(g_wake, 0, sizeof g_wake);
    g_req_last_ms = 0;
    g_watch = NULL;
    g_watch_ctx = NULL;
    g_known = 1;
    g_idle = 1;
    g_idle_since = ocs_clock_wall_ms();
    pthread_mutex_unlock(&g_mu);
}
