/* One memory budget for the daemon's heavy work: see heavy_budget.h. */
#include "ocs/clock.h"
#include "ocd/heavy_budget.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define MB (1024ull * 1024ull)

struct ocd_heavy {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    uint64_t        budget, held, seq;
    ocd_heavy_ask  *asks;          /* waiting and granted, in priority order */
};

static ocd_heavy *g_global;

ocd_heavy *ocd_heavy_new(uint64_t bytes) {
    ocd_heavy *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->budget = bytes ? bytes : 1;
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    int ok = pthread_mutex_init(&h->mu, NULL) == 0;
    if (ok && pthread_cond_init(&h->cv, &ca) != 0) { pthread_mutex_destroy(&h->mu); ok = 0; }
    pthread_condattr_destroy(&ca);
    if (!ok) { free(h); return NULL; }
    return h;
}

void ocd_heavy_free(ocd_heavy *h) {
    if (!h) return;
    if (g_global == h) g_global = NULL;
    pthread_cond_destroy(&h->cv);
    pthread_mutex_destroy(&h->mu);
    free(h);
}

uint64_t ocd_heavy_budget_bytes(uint64_t machine_bytes, uint64_t setting_mb) {
    uint64_t b = setting_mb ? setting_mb * MB : machine_bytes / 10 * 6;
    return b < 256 * MB ? 256 * MB : b;
}

static uint64_t cg_value(const char *t) {
    if (!t) return 0;
    while (*t == ' ' || *t == '\t') t++;
    if (*t < '0' || *t > '9') return 0;                  /* "max", or nothing */
    uint64_t v = 0;
    for (; *t >= '0' && *t <= '9'; t++) {
        if (v > (UINT64_MAX - 9) / 10) return 0;          /* beyond anything: no limit */
        v = v * 10 + (uint64_t)(*t - '0');
    }
    return v >= (1ull << 62) ? 0 : v;                     /* v1 says "none" with a figure near 2^63 */
}

uint64_t ocd_heavy_limit_of(uint64_t phys, const char *v2, const char *v1, int *limited) {
    uint64_t lim = cg_value(v2);
    if (!lim) lim = cg_value(v1);
    int smaller = lim && (!phys || lim < phys);
    if (limited) *limited = smaller;
    return smaller ? lim : phys;
}

static int read_small(const char *path, char *buf, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = '\0';
    return n > 0;
}

uint64_t ocd_heavy_machine_bytes(const char **from) {
    long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    uint64_t phys = pages > 0 && size > 0 ? (uint64_t)pages * (uint64_t)size : 0;
    char v2[64], v1[64];
    int has2 = read_small("/sys/fs/cgroup/memory.max", v2, sizeof v2);
    int has1 = read_small("/sys/fs/cgroup/memory/memory.limit_in_bytes", v1, sizeof v1);
    int limited = 0;
    uint64_t b = ocd_heavy_limit_of(phys, has2 ? v2 : NULL, has1 ? v1 : NULL, &limited);
    if (from) *from = limited ? "the container's limit" : "the machine's memory";
    return b;
}

/* Grant, in priority order, each waiting ask that fits; one larger than the
 * whole budget only when nothing is held, holding back what is below it. With
 * the lock held. */
static void grant(ocd_heavy *h) {
    int changed = 0;
    for (ocd_heavy_ask *a = h->asks; a; a = a->next) {
        if (a->state != 1) continue;
        if (a->bytes > h->budget) {
            if (h->held) break;                       /* it waits, and what is below it */
            a->state = 2;                             /* alone: nothing more until it is done */
            h->held += a->bytes;
            changed = 1;
            break;
        }
        if (h->held > h->budget || a->bytes > h->budget - h->held) continue;   /* it waits; a lower one may fit */
        a->state = 2;
        h->held += a->bytes;
        changed = 1;
    }
    if (changed) pthread_cond_broadcast(&h->cv);
}

static void unlink_ask(ocd_heavy *h, ocd_heavy_ask *a) {
    for (ocd_heavy_ask **p = &h->asks; *p; p = &(*p)->next)
        if (*p == a) { *p = a->next; break; }
    a->next = NULL;
}

int ocd_heavy_ask_for(ocd_heavy *h, ocd_heavy_ask *a, int stream, uint64_t bytes) {
    if (!a) return 0;
    a->next = NULL;
    a->stream = stream < 0 ? 0 : stream >= OCD_HEAVY_STREAMS ? OCD_HEAVY_STREAMS - 1 : stream;
    a->bytes = bytes;
    if (!h) { a->state = 2; return 1; }
    pthread_mutex_lock(&h->mu);
    a->seq = ++h->seq;
    a->state = 1;
    ocd_heavy_ask **p = &h->asks;
    while (*p && ((*p)->stream < a->stream || ((*p)->stream == a->stream && (*p)->seq < a->seq))) p = &(*p)->next;
    a->next = *p;
    *p = a;
    grant(h);
    int ok = a->state == 2;
    pthread_mutex_unlock(&h->mu);
    return ok;
}

int ocd_heavy_granted(ocd_heavy *h, const ocd_heavy_ask *a) {
    if (!a) return 0;
    if (!h) return a->state == 2;
    pthread_mutex_lock(&h->mu);
    int ok = a->state == 2;
    pthread_mutex_unlock(&h->mu);
    return ok;
}

int ocd_heavy_wait(ocd_heavy *h, ocd_heavy_ask *a, int (*quit)(void *ctx), void *ctx) {
    if (!a) return 0;
    if (!h) return a->state == 2;
    for (;;) {
        pthread_mutex_lock(&h->mu);
        int st = a->state;
        pthread_mutex_unlock(&h->mu);
        if (st == 2) return 1;
        if (st != 1) return 0;
        if (quit && quit(ctx)) { ocd_heavy_release(h, a); return 0; }   /* stopping: withdrawn */
        pthread_mutex_lock(&h->mu);
        if (a->state == 1) ocs_clock_wait_until(&h->cv, &h->mu, CLOCK_MONOTONIC, ocs_clock_mono_ms() + 500);
        pthread_mutex_unlock(&h->mu);
    }
}

void ocd_heavy_release(ocd_heavy *h, ocd_heavy_ask *a) {
    if (!a) return;
    if (!h) { a->state = 0; return; }
    pthread_mutex_lock(&h->mu);
    if (a->state == 2) h->held -= a->bytes < h->held ? a->bytes : h->held;
    if (a->state) unlink_ask(h, a);
    a->state = 0;
    grant(h);
    pthread_cond_broadcast(&h->cv);
    pthread_mutex_unlock(&h->mu);
}

void ocd_heavy_wake(ocd_heavy *h) {
    if (!h) return;
    pthread_mutex_lock(&h->mu);
    pthread_cond_broadcast(&h->cv);
    pthread_mutex_unlock(&h->mu);
}

void ocd_heavy_status_get(ocd_heavy *h, ocd_heavy_status *st) {
    if (!st) return;
    for (int i = 0; i < OCD_HEAVY_STREAMS; i++) st->waiting[i] = 0;
    st->budget = st->held = 0;
    if (!h) return;
    pthread_mutex_lock(&h->mu);
    st->budget = h->budget;
    st->held = h->held;
    for (ocd_heavy_ask *a = h->asks; a; a = a->next)
        if (a->state == 1 && st->waiting[a->stream] < UINT16_MAX) st->waiting[a->stream]++;
    pthread_mutex_unlock(&h->mu);
}

void ocd_heavy_set_global(ocd_heavy *h) { g_global = h; }
ocd_heavy *ocd_heavy_global(void) { return g_global; }

/* ---- the estimates ----
 * Each is a stream's peak resident memory, rounded up, from where it was
 * measured on the development machine (an i5-1335U under WSL2):
 *  - read-aloud: `openchimed --tts-pack bench` peaks at 161 MB, voice.bin's
 *    mapped pages included, whatever the length: pieces are freed as they go.
 *    What grows with the text is its finished file, Opus at about 3 KB a second
 *    of speech, 15 characters a second: 300 bytes a character covers it.
 *  - voice input: `openchimed --stt-check bench` on one segment alone peaks at
 *    44.0 MB for 1.5 s and 51.9 MB for 6.35 s: 1.63 MB a second over 41.6.
 *  - an export: the real codecs on a 10 s video peak at 6.1 MB for 320x240,
 *    22.5 MB for 1280x720 and 44.0 MB for 1920x1080 (44.2 MB for 40 s: the
 *    length does not count): 5 MB and 20 bytes a pixel covers each.
 *  - a recording: made at 1280x720, it holds up to about 200 MB (CALLS.md §8).
 *  - a summary: the pinned model peaks at 1,375 MB (SUMKIT.md §7), under its
 *    1.4 GB file, with its whole context's cache made when it loads: the file
 *    and 8 KB a token of context. A hosted model holds none of it here. */
#define TTS_PEAK_MB          165u
#define TTS_PER_CHAR_B       300u
#define STT_BASE_MB           42u
#define STT_PER_SEC_KB      1700u
#define EXPORT_BASE_MB         5u
#define EXPORT_PER_PIXEL_B    20u
#define CALLREC_PEAK_MB      200u
#define SUMMARY_PER_TOKEN_KB   8u

uint64_t ocd_heavy_est_tts(size_t text_bytes) { return (uint64_t)TTS_PEAK_MB * MB + (uint64_t)text_bytes * TTS_PER_CHAR_B; }
uint64_t ocd_heavy_est_stt(uint32_t audio_ms) {
    return (uint64_t)STT_BASE_MB * MB + (uint64_t)audio_ms * STT_PER_SEC_KB * 1024u / 1000u;
}
uint64_t ocd_heavy_est_export(uint32_t width, uint32_t height) {
    return (uint64_t)EXPORT_BASE_MB * MB + (uint64_t)width * height * EXPORT_PER_PIXEL_B;
}
uint64_t ocd_heavy_est_callrec(uint32_t width, uint32_t height) {
    /* Its one size's measure, per pixel, so a size made later scales with it. */
    return (uint64_t)CALLREC_PEAK_MB * MB / (1280u * 720u) * width * height;
}
uint64_t ocd_heavy_est_summary(uint64_t model_bytes, uint32_t context_tokens) {
    return model_bytes + (uint64_t)context_tokens * SUMMARY_PER_TOKEN_KB * 1024u;
}
