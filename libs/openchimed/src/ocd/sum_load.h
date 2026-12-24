/*
 * OpenChime — whether the machine is quiet enough to summarize (REQ-310,
 * ARCH-116, docs/details/SUMMARIES.md §5).
 *
 * Summaries are made in idle time only. The worker asks this gate before each
 * piece and every few tokens; while the machine's CPU is busy, its available
 * memory low, or the daemon itself busy with people's traffic, the gate holds the
 * worker (the generation keeps its place) and lets it go once things are quiet
 * again. Memory that stays low makes the worker give the model's memory back.
 *
 * The readings come through a table of functions, so the tests drive the gate
 * with made-up numbers.
 */
#ifndef OCD_SUM_LOAD_H
#define OCD_SUM_LOAD_H

#include <stdint.h>

/* The gate's thresholds: code constants, tuned while summaries are evaluated. */
#define OCD_SUM_LOAD_SAMPLE_MS   1000u   /* how often the readings are taken */
#define OCD_SUM_CPU_BUSY_PCT     70u     /* whole-machine CPU above this: pause */
#define OCD_SUM_CPU_RESUME_PCT   50u     /* ...and below this again: carry on */
#define OCD_SUM_MEM_MIN_MB       256u    /* available memory under this: pause */
#define OCD_SUM_MEM_UNLOAD_MS    30000u  /* ...for this long: unload the model too */
#define OCD_SUM_NET_BUSY_BPS     65536u  /* the daemon reading more than this a second: pause */
#define OCD_SUM_IDLE_SETTLE_MS   15000u  /* quiet this long before background work starts */

typedef struct {
    /* Cumulative CPU jiffies of the whole machine: busy and total. 0 or -1. */
    int (*cpu)(void *ctx, uint64_t *busy, uint64_t *total);
    /* Available memory in MB. 0 or -1. */
    int (*mem)(void *ctx, uint64_t *avail_mb);
    /* Cumulative bytes the daemon has read from people. 0 or -1. */
    int (*net)(void *ctx, uint64_t *bytes);
    /* Milliseconds on a monotonic clock. */
    uint64_t (*now_ms)(void *ctx);
    void *ctx;
} ocd_sum_probe;

/* The real readings: /proc/stat, /proc/meminfo, and the daemon's own traffic
 * through `ocd_sum_probe_set_net` (the daemon passes the net loop's counter of
 * bytes read; unset, traffic is not counted). */
const ocd_sum_probe *ocd_sum_probe_system(void);

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness's readings (OPENCHIME_DEV_HARNESS_LOAD, TESTING.md §2.2c): from
 * `spec`, `cpu=<percent>,mem=<available MB>,net=<bytes a second>` (any left out
 * reads as idle: 0 %, plenty of memory, no traffic), the machine as if it ran
 * so steadily; the time is the daemon's clock. NULL for a spec that does not
 * parse. */
const ocd_sum_probe *ocd_sum_probe_harness(const char *spec);
#endif
void ocd_sum_probe_set_net(int (*reader)(uint64_t *bytes));

typedef struct {
    const ocd_sum_probe *probe;
    uint64_t last_sample_ms;
    uint64_t prev_busy, prev_total, prev_bytes;
    int      have_prev;
    int      busy;              /* the last verdict */
    uint64_t quiet_since_ms;    /* when the machine last became quiet (0: busy) */
    uint64_t mem_low_since_ms;  /* when available memory went low (0: it is not) */
    unsigned cpu_pct;           /* the last readings, for the log and the tests */
    uint64_t avail_mb, net_bps;
} ocd_sum_load;

void ocd_sum_load_init(ocd_sum_load *g, const ocd_sum_probe *probe);

/* Take a reading if one is due; 1 if the machine is busy (pause), 0 if quiet. */
int ocd_sum_load_busy(ocd_sum_load *g);

/* 1 once the machine has been quiet for OCD_SUM_IDLE_SETTLE_MS. */
int ocd_sum_load_settled(const ocd_sum_load *g);

/* 1 once available memory has been low for OCD_SUM_MEM_UNLOAD_MS. */
int ocd_sum_load_should_unload(const ocd_sum_load *g);

#endif
