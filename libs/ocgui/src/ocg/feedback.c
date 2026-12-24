/* Feedback: the short notes that confirm, fail or offer undo after an action. */

#include "ocg/feedback.h"
#include "ocg/ui.h"

static ocp_fb g_fb;

void ocg_feedback_say(const char *text, int assertive) {
    if (assertive) ocg_a11y_announce_assertive(text);
    else           ocg_a11y_announce(text);
}

uint64_t ocg_feedback_now(void) { return (uint64_t)ocg_ui_now_ms(); }

uint32_t ocg_feedback_confirm(const char *text) { return ocp_fb_show(&g_fb, OCP_FB_CONFIRM, text, NULL, 0, ocg_feedback_now()); }

uint32_t ocg_feedback_failed(const char *text)  { return ocp_fb_show(&g_fb, OCP_FB_FAILED, text, NULL, 0, ocg_feedback_now()); }

uint32_t ocg_feedback_progress(const char *text) { return ocp_fb_show(&g_fb, OCP_FB_PROGRESS, text, NULL, 0, ocg_feedback_now()); }

uint32_t ocg_feedback_undo(const char *text, int action) {
    return ocp_fb_show(&g_fb, OCP_FB_UNDO, text, "Undo", action, ocg_feedback_now());
}

uint32_t ocg_feedback_action(const char *text, const char *label, int action) {
    return ocp_fb_show(&g_fb, OCP_FB_UNDO, text, label, action, ocg_feedback_now());
}

/* This component's state, as the other components reach it. */
ocp_fb *ocg_feedback_fb(void) { return &g_fb; }
