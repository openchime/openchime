/* Focus (OC's focus mode): notifications paused and the status 🎧 "Focusing"
 * for a while, the status from before put back after. The client composes it
 * from the pause and the status; this is the state it keeps to do so. */
#ifndef OCA_FOCUS_H
#define OCA_FOCUS_H

#include <stddef.h>
#include <stdint.h>

#define OCA_FOCUS_EMOJI "\xF0\x9F\x8E\xA7"
#define OCA_FOCUS_TEXT  "Focusing"
/* The longest pause there is (7 days): focus until turned off. */
#define OCA_FOCUS_FOREVER_MIN (7u * 24u * 60u)

typedef struct {
    int      active;
    uint64_t until_ms;                 /* 0: until turned off */
    char     prev_emoji[40], prev_text[80];
    uint64_t prev_expires;
} oca_focus;

/* Start: `minutes` 0 for until turned off, from `now_ms`, keeping the status
 * there before (emoji, text, its end). */
void oca_focus_start(oca_focus *f, uint32_t minutes, uint64_t now_ms,
                     const char *emoji, const char *text, uint64_t expires);
/* Whether focus has run out by `now_ms`. */
int  oca_focus_expired(const oca_focus *f, uint64_t now_ms);
/* End it. Returns 1 when the earlier status is to be put back: the status
 * showing is still "Focusing"; 0 when it was changed during focus, and is left. */
int  oca_focus_end(oca_focus *f, const char *now_text);

#endif
