/* What keeps the daemon busy, and when its timed work is next due: the
 * activity a managed box reports to central (activity_report.h, AUTH.md §3.6),
 * so central can stop its machine while nobody uses it and start it again
 * when it is needed.
 *
 * The daemon is busy while any kind of work below is under way, and idle only
 * when none is: a client connected, a request answered in the last minute, a
 * call, a call's recording, transcript or notes being made, outgoing mail,
 * webhooks or push still queued, an import or export running, an app running
 * a command or a job. Work that runs on a timer is not busy until it runs: it
 * is reported instead as when it is next due (nextWakeAt).
 *
 * Each source raises its kind's count where its work starts and lowers it where
 * it ends, from any thread. Going from busy to idle stamps idleSince with the
 * wall clock; going busy clears it; each change calls the watcher, if one is
 * set (the report, which sends at once on a change).
 *
 * Only a managed box keeps any of it (ocd_activity_start): central stops and
 * starts only the machines it runs. On a self-hosted box every call below does
 * nothing, and the timed sources skip the queries that would find their next
 * due time (ocd_activity_on). */
#ifndef OCD_ACTIVITY_H
#define OCD_ACTIVITY_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/config.h"

/* The kinds of busy work, in the report's order; each is a key of its "busy". */
typedef enum {
    OCD_BUSY_SESSIONS = 0,   /* "sessions": a client, an app's socket or an MCP session connected */
    OCD_BUSY_REQUESTS,       /* "requests": requests answered in the last minute */
    OCD_BUSY_CALLS,          /* "calls": calls in progress */
    OCD_BUSY_CALL_WORK,      /* "callWork": a recording, transcript or call's notes being made */
    OCD_BUSY_OUTGOING,       /* "outgoing": mail, webhooks and push queued and not yet sent */
    OCD_BUSY_IMPORTS,        /* "imports": imports running */
    OCD_BUSY_EXPORTS,        /* "exports": exports running */
    OCD_BUSY_APP_JOBS,       /* "appJobs": an app running a command or a job */
    OCD_BUSY_KINDS
} ocd_busy_kind;

/* The timed sources, each with when it is next due. */
typedef enum {
    OCD_WAKE_SCHEDULED = 0,  /* a scheduled message */
    OCD_WAKE_REMINDERS,      /* a reminder */
    OCD_WAKE_FEEDS,          /* a feed's poll */
    OCD_WAKE_MAIL,           /* a mailbox's poll */
    OCD_WAKE_CERTS,          /* certificate renewal */
    OCD_WAKE_MAINTENANCE,    /* database maintenance */
    OCD_WAKE_KINDS
} ocd_wake_kind;

/* How long an answered request keeps the daemon busy. */
#define OCD_ACTIVITY_REQUEST_WINDOW_MS 60000u

/* Storage maintenance runs every few minutes while the daemon is up, but
 * nothing it does is worth starting a stopped machine for sooner than a day
 * after its last pass: so that is its next wake. */
#define OCD_ACTIVITY_MAINT_WAKE_MS (24ull * 60 * 60 * 1000)

/* The report's version: its shape. */
#define OCD_ACTIVITY_VERSION 1

/* At start, before any work: kept on a managed box, off on a self-hosted one.
 * Off is the default, so nothing is counted until this says otherwise. Starts
 * idle, from the wall clock now, with nothing under way or due. */
void ocd_activity_start(ocd_deploy_mode mode);
/* Whether anything is kept: a timed source looks before it queries. */
int  ocd_activity_on(void);

/* Work of `kind` started, or ended. An end with none started is ignored. */
void ocd_activity_begin(ocd_busy_kind kind);
void ocd_activity_end(ocd_busy_kind kind);
/* A request answered now: busy for the next OCD_ACTIVITY_REQUEST_WINDOW_MS. */
void ocd_activity_request(void);
/* `kind`'s work is next due at `wall_ms` (the wall clock), 0 for nothing due. */
void ocd_activity_wake_at(ocd_wake_kind kind, uint64_t wall_ms);

typedef struct {
    int      idle;
    uint64_t idle_since_ms;              /* wall clock; 0 while busy */
    uint32_t busy[OCD_BUSY_KINDS];       /* requests: those in the last minute */
    uint64_t next_wake_ms;               /* wall clock; 0 when nothing is due */
} ocd_activity_snap;

/* The activity now, the request window and idleSince brought up to date. */
void ocd_activity_snapshot(ocd_activity_snap *out);
/* When, on the monotonic clock, the last request stops counting; UINT64_MAX
 * when none counts now. The report wakes then, to see whether it went idle. */
uint64_t ocd_activity_quiet_at_ms(void);

/* The report's body (AUTH.md §3.6):
 * {"version":1,"idle":<bool>,"idleSince":"<UTC ISO 8601>"|null,
 *  "busy":{"sessions":<n>,...},"nextWakeAt":"<UTC ISO 8601>"|null}.
 * The length written, or -1 when it does not fit. */
int ocd_activity_body(const ocd_activity_snap *s, char *out, size_t cap);

/* Called, after the change, each time the daemon goes idle or busy, under the
 * activity's lock: it must not call back into this file. NULL for none. Once
 * this returns, the watcher it replaced is never called again. One watcher:
 * the report's. */
void ocd_activity_watch(void (*fn)(void *ctx), void *ctx);

/* Back to nothing under way and nothing due, idle from the wall clock now, and
 * no watcher: at start, and between tests. */
void ocd_activity_reset(void);

#endif
