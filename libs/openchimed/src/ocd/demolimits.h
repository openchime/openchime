/* A demo workspace's daily limits (OPENCHIME_MODE=demo, AUTH.md §8.12): what
 * each visitor, and the workspace as a whole, may do in a UTC day, so a public
 * demo stays usable. Everything works; past a
 * limit the thing is refused with OCW_ERR_DEMO_LIMIT and a sentence saying so.
 *
 * Counted in memory on the event loop's thread, which owns it: a restart
 * forgets the day, and the nightly reset forgets everything anyway. */
#ifndef OCD_DEMOLIMITS_H
#define OCD_DEMOLIMITS_H

#include <stdint.h>

typedef enum {
    OCD_DL_MESSAGE = 0,   /* a message or a reply */
    OCD_DL_UPLOAD,        /* a file sent */
    OCD_DL_CALL,          /* a call joined or started */
    OCD_DL_INVITE,        /* an invitation made */
    OCD_DL_SUMMARY,       /* a summary asked for */
    OCD_DL_PUSH,          /* a push notification sent (the workspace's only) */
    OCD_DL_MAIL,          /* an invitation mailed (the workspace's only) */
    OCD_DL_N
} ocd_dl_kind;

/* What a demo does not do at all: record a call (CALLS.md §8). */
#define OCD_DEMO_RECORDING 0

/* The bounds a demo's limits do not count, but cap. */
#define OCD_DEMO_MAX_UPLOAD   (10u * 1024u * 1024u)    /* bytes in one file */
#define OCD_DEMO_CALL_MAX_MS  (20u * 60u * 1000u)      /* how long one call may last */

typedef struct ocd_dl ocd_dl;

ocd_dl *ocd_dl_new(void);
void   ocd_dl_free(ocd_dl *d);

/* Count one `k` by `user` (0: the workspace's alone) at `now_ms`. 1 when it is
 * within both the person's and the workspace's limit for the day, and counted;
 * 0 when not, and nothing counted. */
int ocd_dl_take(ocd_dl *d, ocd_dl_kind k, uint64_t user, uint64_t now_ms);

/* The sentence a refusal of `k` carries. */
const char *ocd_dl_why(ocd_dl_kind k);

/* The limits, for the docs' table and the tests: per person and per workspace
 * (0: none of that kind). */
void ocd_dl_limits(ocd_dl_kind k, unsigned *per_user, unsigned *per_workspace);

#endif
