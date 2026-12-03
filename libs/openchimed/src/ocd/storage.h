/*
 * Storage pressure policy + measurement (REQ-212..218, ARCH-77/78).
 *
 * The daemon assumes an **unmanaged box**: nobody is watching the disk, and
 * nobody will intervene before it fills. A full disk is worse than it sounds —
 * SQLite stops writing and WAL stops checkpointing, so messaging dies, not just
 * attachments. This module holds the thresholds that keep that from happening
 * and the `statvfs` sampling behind them.
 *
 * The policy is three tiers, cheapest and least destructive first (ARCH-77):
 *
 *   1. reclaim   — orphaned/aborted uploads; nothing was promised to keep them
 *   2. expire    — attachments past `max_age_ms`, and under pressure the oldest
 *                  attachments regardless of age (eviction)
 *   3. refuse    — reject new uploads so the database keeps its reserve
 *
 * All of it applies to the LOCAL blob backend. With external S3 the blobs are
 * off-box, so only database growth is local and only the reserve matters.
 */

#ifndef OCD_STORAGE_H
#define OCD_STORAGE_H

#include <stdint.h>

typedef struct {
    /* Sampled from statvfs; 0 if the path could not be measured. */
    uint64_t total_bytes;
    uint64_t avail_bytes;
    uint64_t sampled_ms;      /* when, so a stale sample is recognizable */
    int      valid;
} ocd_storage_stats;

typedef struct {
    uint64_t interval_ms;     /* how often the maintenance pass runs           */
    uint64_t max_age_ms;      /* attachments older than this expire; 0 = never */
    uint64_t grace_ms;        /* never evict anything younger than this        */
    uint64_t reserve_bytes;   /* free space belonging to SQLite, never to blobs */
    uint64_t pressure_bytes;  /* below this free, start reclaiming             */
    uint64_t recover_bytes;   /* reclaim until free is back above this         */
    uint32_t batch;           /* max blobs reclaimed per pass                  */
    int      evict_enabled;   /* pressure eviction (REQ-215); default on       */
    uint64_t audit_max_age_ms;/* audit entries older than this age out, per family */
} ocd_storage_policy;

/* The policy comes from the configuration (config.h: the OPENCHIME_*_MB,
 * _DAYS and _HOURS rows, in these units). The two watermarks are distinct:
 * reclaiming down to the same threshold that triggered it would leave the
 * daemon oscillating at the boundary, running a pass on nearly every tick. */

/* Sample free space on the filesystem holding `path`. Never fails loudly: an
 * unmeasurable path yields `valid = 0`, and the caller then treats storage as
 * unconstrained rather than refusing service on a measurement error. */
void ocd_storage_sample(const char *path, uint64_t now_ms, ocd_storage_stats *out);

/* Is free space below the point where reclamation should run? */
int ocd_storage_under_pressure(const ocd_storage_stats *s, const ocd_storage_policy *p);

/* Is free space so low that new uploads must be refused (REQ-216)? This is the
 * database's reserve: past here, accepting more bytes risks the outage that
 * REQ-212 exists to prevent. */
int ocd_storage_must_refuse(const ocd_storage_stats *s, const ocd_storage_policy *p);

#endif /* OCD_STORAGE_H */
