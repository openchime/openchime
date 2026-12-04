/* The crash breadcrumbs: a ring of what the client last did, written out when
 * it dies, and read back after a crash. */
#ifndef OCG_CRASH_H
#define OCG_CRASH_H

#include "ocg/ui.h"

void ocg_crash_crumb(const char *fmt, ...);
/* Report anything the last run left, then map our own ring. */
void ocg_crash_crumbs_start(void);
/* A clean exit marks the ring and removes it, so the next start has nothing to
 * report. Anything that does NOT reach here leaves the file, which is exactly
 * the signal the post-mortem reads. */
void ocg_crash_crumbs_clean_exit(void);

#endif /* OCG_CRASH_H */
