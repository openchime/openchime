/*
 * OpenChime — one memory budget for the daemon's heavy work (ARCH-111, ARCH-112,
 * ARCH-116, ARCH-135, docs/details/CALLS.md §8).
 *
 * Each heavy stream keeps its own thread: voice input, read-aloud, exports, call
 * recordings and summaries. Before a job, its worker asks the budget for the
 * job's estimated peak and releases it once done, its failure paths included.
 * An ask that does not fit waits; when memory frees, the waiting asks are granted
 * in priority order (the stream's, then arrival), each that fits. A waiting ask
 * does not hold back a lower one that fits, except one larger than the whole
 * budget: it is granted only when nothing is held, and holds back everything
 * below it until then, so it waits but is never refused.
 *
 * Asks are the caller's own structs. A worker thread waits with
 * ocd_heavy_wait; a stepped worker (the tests') asks, finds it not granted, and
 * leaves its job queued for a later step, withdrawing the ask meanwhile.
 */
#ifndef OCD_HEAVY_BUDGET_H
#define OCD_HEAVY_BUDGET_H

#include <stddef.h>
#include <stdint.h>

/* The streams, in priority order: the first is granted first. */
enum {
    OCD_HEAVY_STT = 0,     /* voice input: someone is speaking now */
    OCD_HEAVY_TTS,         /* read-aloud: someone is listening */
    OCD_HEAVY_EXPORT,      /* a compatible copy someone asked for */
    OCD_HEAVY_CALLREC,     /* a call's recording, rendered after it */
    OCD_HEAVY_SUMMARY,     /* summaries, idle work */
    /* A file's scan for data-loss prevention (DLP.md): its body. Last because
     * the streams before it are counted on the wire (OCW_HEAVY_STREAMS), not
     * because it waits on idle work: an ask that fits is granted whatever waits
     * above it. */
    OCD_HEAVY_DLP,
    OCD_HEAVY_STREAMS
};

typedef struct ocd_heavy ocd_heavy;

typedef struct ocd_heavy_ask {
    struct ocd_heavy_ask *next;
    uint64_t bytes;
    uint64_t seq;          /* arrival, within a stream */
    int      stream;
    int      state;        /* 0 none, 1 waiting, 2 granted */
} ocd_heavy_ask;

typedef struct {
    uint64_t budget, held;                 /* bytes */
    uint16_t waiting[OCD_HEAVY_STREAMS];   /* asks not yet granted, per stream */
} ocd_heavy_status;

/* A budget of `bytes` (at least 1). NULL when out of memory. */
ocd_heavy *ocd_heavy_new(uint64_t bytes);
void       ocd_heavy_free(ocd_heavy *h);

/* The budget OPENCHIME_HEAVY_MEMORY_MB asks for: `setting_mb` when not 0, or 60%
 * of `machine_bytes`; never under 256 MB. */
uint64_t ocd_heavy_budget_bytes(uint64_t machine_bytes, uint64_t setting_mb);
/* The memory the daemon may use: the machine's, or its container's limit when
 * that is smaller (a cgroup's memory.max, or memory.limit_in_bytes under cgroup
 * v1), since a container sees the whole host's RAM; 0 when it cannot say.
 * `*from` names which it was, for the log. */
uint64_t ocd_heavy_machine_bytes(const char **from);
/* The smaller of `phys` and the limit a cgroup file's text gives (`v2` the
 * contents of memory.max, `v1` of memory.limit_in_bytes, NULL when there is
 * none); "max", an empty or unreadable text, and v1's no-limit figure are no
 * limit. `*limited` is 1 when the limit was the smaller. */
uint64_t ocd_heavy_limit_of(uint64_t phys, const char *v2, const char *v1, int *limited);

/* Ask for `bytes` for `stream`; 1 when granted at once. A NULL budget grants
 * everything. */
int  ocd_heavy_ask_for(ocd_heavy *h, ocd_heavy_ask *a, int stream, uint64_t bytes);
int  ocd_heavy_granted(ocd_heavy *h, const ocd_heavy_ask *a);
/* Wait until `a` is granted (1), or until `quit(ctx)` says the worker is
 * stopping (0, the ask withdrawn). `quit` is asked with no lock of the budget's
 * held, at least every half second and after every ocd_heavy_wake. */
int  ocd_heavy_wait(ocd_heavy *h, ocd_heavy_ask *a, int (*quit)(void *ctx), void *ctx);
/* Done with `a`, granted or still waiting: its bytes are free, or its wait ends.
 * Safe on an ask never made or already released. */
void ocd_heavy_release(ocd_heavy *h, ocd_heavy_ask *a);
/* Wake every waiter to ask its `quit` again: a worker stopping. */
void ocd_heavy_wake(ocd_heavy *h);
void ocd_heavy_status_get(ocd_heavy *h, ocd_heavy_status *st);

/* The daemon's one budget, set as the net loop starts; NULL when there is none
 * (a test that has not set one), and every ask is granted. */
void       ocd_heavy_set_global(ocd_heavy *h);
ocd_heavy *ocd_heavy_global(void);

/* ---- what each stream's job is estimated to hold at its peak (bytes) ---- */
uint64_t ocd_heavy_est_tts(size_t text_bytes);
uint64_t ocd_heavy_est_stt(uint32_t audio_ms);
uint64_t ocd_heavy_est_export(uint32_t width, uint32_t height);
uint64_t ocd_heavy_est_callrec(uint32_t width, uint32_t height);
uint64_t ocd_heavy_est_summary(uint64_t model_bytes, uint32_t context_tokens);

#endif
