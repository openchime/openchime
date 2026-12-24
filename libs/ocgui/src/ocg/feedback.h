/* Feedback: the short notes that confirm, fail or offer undo after an action. */
#ifndef OCG_FEEDBACK_H
#define OCG_FEEDBACK_H

#include "ocg/ui.h"

/* ---- failure surface: toasts + connection banner (REQ-263) ----------
 * Until now the only way a failure reached the user was `last_error` drawn into
 * an *empty* transcript — so a failed send, a rate-limit, or a storage refusal
 * on a working connection was silent. Two surfaces fix that:
 *
 *   toast   — transient, bottom-right of the main pane, auto-expiring, click to
 *             dismiss. For things that just happened.
 *   banner  — persistent strip under the header while the connection is down,
 *             carrying the reason and a Retry now button. For a state.
 *
 * The core has no "an error occurred" callback, so we detect errors by watching
 * the model's sticky `last_error` change between ticks. Known limit: the same
 * text arriving twice in a row is one toast (we refresh its timer instead of
 * stacking a duplicate), because there is nothing in the model to tell the two
 * apart. A monotonic error counter in oc_model would remove that; it is a core
 * change, deliberately out of this item's scope. */
/* The toasts and banners themselves are ocplat's (ocp/feedback.h): what is
 * showing, until when, and what was said. This component says them and gives
 * the client the four kinds by name. */
ocp_fb *ocg_feedback_fb(void);

/* Spoken as each toast and banner appears (ARCH-99): politely, or -- for a
 * failure and an error banner -- assertively, so a screen reader interrupts. */
void ocg_feedback_say(const char *text, int assertive);
uint64_t ocg_feedback_now(void);
/* The four kinds, by what the message is (feedback.h). */
uint32_t ocg_feedback_confirm(const char *text);
uint32_t ocg_feedback_failed(const char *text);
uint32_t ocg_feedback_progress(const char *text);
uint32_t ocg_feedback_undo(const char *text, int action);
/* A note with one button of its own, `label`, that runs `action`
 * (ocg_dispatch_main_toast_action_run). */
uint32_t ocg_feedback_action(const char *text, const char *label, int action);
/* A preferred device's notice during a call: its action, by device. */
#define OCG_FBA_DEVICE  1100   /* + 1 microphone, + 0 speaker */

#endif /* OCG_FEEDBACK_H */
