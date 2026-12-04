/* Reminders: when a reminder is due, and the reminder menu. */
#ifndef OCG_REMINDERS_H
#define OCG_REMINDERS_H

#include "ocg/ui.h"
#include "ocg/menu.h"
#include "ocg/feedback.h"

/* "Remind me…" (REQ-283): the usual moments, any other, and a clear when one
 * is set. A menu of its own about the same message. */
void ocg_reminders_menu_open(ocg_window *hwnd, uint64_t mid, uint64_t chan, float x, float y, uint64_t current);
/* Set a reminder and say when, in the reader's words. */
void ocg_reminders_set(uint64_t mid, uint64_t at);

#endif /* OCG_REMINDERS_H */
