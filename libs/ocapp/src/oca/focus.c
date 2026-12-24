/* Focus mode's state (focus.h). */
#include "oca/focus.h"

#include <stdio.h>
#include <string.h>

void oca_focus_start(oca_focus *f, uint32_t minutes, uint64_t now_ms,
                     const char *emoji, const char *text, uint64_t expires) {
    if (!f) return;
    f->active = 1;
    f->until_ms = minutes ? now_ms + (uint64_t)minutes * 60000u : 0;
    /* A focus started during focus keeps what was there before the first. */
    if (text && !strcmp(text, OCA_FOCUS_TEXT)) return;
    snprintf(f->prev_emoji, sizeof f->prev_emoji, "%s", emoji ? emoji : "");
    snprintf(f->prev_text, sizeof f->prev_text, "%s", text ? text : "");
    f->prev_expires = expires;
}

int oca_focus_expired(const oca_focus *f, uint64_t now_ms) {
    return f && f->active && f->until_ms && now_ms >= f->until_ms;
}

int oca_focus_end(oca_focus *f, const char *now_text) {
    if (!f || !f->active) return 0;
    f->active = 0;
    return now_text && !strcmp(now_text, OCA_FOCUS_TEXT);
}
