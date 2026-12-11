/* Read-aloud: hearing a message or a voice's sample (REQ-291-293). */
#ifndef OCG_VOICE_H
#define OCG_VOICE_H

#include "ocg/ui.h"
#include "ocg/crash.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/feedback.h"

void ocg_voice_listen_drop_player(void);
void ocg_voice_listen_set(ocg_window *hwnd, int on);
/* Once a frame: start what is ready, retire what has finished, and stop
 * altogether if the user has gone somewhere else -- nothing plays from a
 * conversation that is not on screen. */
void ocg_voice_listen_tick(ocg_window *hwnd, const oca_model *m);
void ocg_voice_preview_drop(void);
/* Once a frame: retire a finished sample, and play one that has arrived. A new
 * sample cuts off one still playing -- the voice worth hearing is the one just
 * chosen, not the one before it. */
void ocg_voice_preview_tick(const oca_model *m);
/* Hear how a person's name is said (REQ-240), in their voice: played as a
 * voice's sample is, through the preview's player. */
void ocg_voice_name_say(uint64_t uid);
/* The Edit-profile form's voice ocg_field changed. Choosing is not hearing: the
 * sample plays when you ask for it, from the button beside the field, so picking
 * your way down a list of eight does not fire eight requests at a daemon that
 * renders each one. */
void ocg_voice_profile_voice_picked(int field, int val);
/* "Play" beside the voice field: ask the daemon for this voice saying the
 * audition sentence. The button goes to "Playing…" and stops being a button
 * until the sample has played, failed, or given up -- a second press while the
 * first is in flight would queue a second render of the same thing. */
void ocg_voice_profile_voice_play(int field);

#endif /* OCG_VOICE_H */
