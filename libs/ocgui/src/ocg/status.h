/* Status: the status card, recent statuses, and out of office. */
#ifndef OCG_STATUS_H
#define OCG_STATUS_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/modal.h"

#define OCG_MODAL_TITLE_H OCG_UIS(52.0f)

typedef struct { char emoji[24]; char text[80]; uint8_t clear; ocg_rectf r; } ocg_status_sugg;

extern const char *const ocg_status_clears[5];
/* Apply the chosen emoji to whichever caller opened the picker. */
#define OCG_STATUS_EMOJI_CAP 24
char *ocg_status_emoji(void);                   /* OCG_STATUS_EMOJI_CAP bytes */
void  ocg_status_clear_set(int clear);
ocg_rectf ocg_status_emoji_btn(void);
ocg_rectf ocg_status_erect(void);
const ocg_rectf *ocg_status_chip_hits(void);    /* 5 of them */
ocg_status_sugg *ocg_status_suggs(void);        /* ocg_status_n_status_suggs() of them */
int   ocg_status_n_status_suggs(void);

/* "Notifications paused until 5:03 PM" — the one place a pause's end time
 * appears at all. It is MY pause: the server never sends anyone else's instant
 * (REQ-122), so there is deliberately no version of this for another person.
 *
 * The ALL-CAPS section-head form that used to sit above this went with the
 * menu that had a section head: the You menu became the profile popover, and
 * nothing has called it since. */
void ocg_status_snooze_until_sentence(uint64_t until_ms, char *out, size_t cap);
/* Minutes from now until `hh:mm` LOCAL, tomorrow if that has already passed
 * today. The wire takes minutes precisely so this arithmetic happens where the
 * timezone is known (REQ-278) — the daemon would have to guess. */
uint32_t ocg_status_minutes_until_local(int hh, int mm, int force_tomorrow);
/* Out of office (REQ-122): from a day (empty for now) until a day, which is the
 * day they are back, and a message for whoever writes to them. Asked again,
 * the ocg_field in red, until the days make sense. */
void ocg_status_ooo_dialog(ocg_window *hwnd);
void ocg_status_commit(void);
void ocg_status_open(ocg_window *hwnd);
void ocg_status_draw_status_body(ocg_gfx *rt, ocg_rectf body);
/* Content-measured card height for the status body, in unscaled DIPs. */
float ocg_status_want_h(void);

#endif /* OCG_STATUS_H */
