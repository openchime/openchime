/* Tidying up channels not visited in a while: the prompt, at most once a
 * session and not while snoozed, and the list it opens. */
#ifndef OCG_TIDY_H
#define OCG_TIDY_H

#include "ocg/ui.h"

/* On each tick: offers the prompt when there is something to tidy. */
void ocg_tidy_tick(ocg_window *hwnd);
/* Tidy up, from the prompt or the menu: the list, then leave or mute. */
void ocg_tidy_open(ocg_window *hwnd);
/* The prompt closed without Tidy up: hidden for OCA_TIDY_SNOOZE_MS. */
void ocg_tidy_later(void);

#endif
