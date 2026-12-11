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

/* Reminders for me, another person or a channel, once or repeating (REQ-283).
 * The form: `edit` a reminder of mine to change, or NULL for a new one;
 * `about` the message it is about (0 none), its text the form's start. */
struct oca_reminder;
void ocg_reminders_form(ocg_window *hwnd, const struct oca_reminder *edit, uint64_t about, const char *text);
/* Later's Reminders section, from `top`: where the rest of the view begins. */
float ocg_reminders_draw_section(ocg_gfx *rt, const oca_model *m, float left, float right, float top);
/* A click on that section's New, Edit or Delete: 1 when it was one. */
int ocg_reminders_click(ocg_window *hwnd, float x, float y);

#endif /* OCG_REMINDERS_H */
