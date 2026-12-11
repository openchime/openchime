/* Read-aloud: hearing a message or a voice's sample (REQ-291-293). */

#include "ocg/voice.h"
#include "ocg/crash.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

/* Turn talking mode on for the conversation on screen, or off. */
static int g_listen_heard;   /* a message finished playing since the channel was last marked read */

static ocv_player *g_listen_player;

/* A voice's audition, played while choosing a voice (REQ-292). Separate from the
 * listen player: hearing a sample must not disturb a channel being read aloud. */
static ocv_player *g_preview_player;

static uint64_t  g_preview_asked_ms;   /* when the sample was asked for */

static uint8_t   *g_preview_bytes;

static uint8_t   *g_listen_bytes;

void ocg_voice_listen_drop_player(void) {
    if (g_listen_player) ocv_player_close(g_listen_player);
    g_listen_player = NULL;
    free(g_listen_bytes);
    g_listen_bytes = NULL;
    ocg_msgtext_listen_msg_set(0);
}

void ocg_voice_listen_set(ocg_window *hwnd, int on) {
    (void)hwnd;
    if (!ocg_ui_client()) return;
    ocg_voice_listen_drop_player();
    g_listen_heard = 0;
    oca_client_listen(ocg_ui_client(), on ? ocg_ui_sel() : 0, on);
    if (on) ocg_feedback_confirm("Reading new messages aloud");
    ocg_a11y_announce(on ? "Reading new messages aloud" : "Stopped reading aloud");
    ocg_ui_invalidate();
}

void ocg_voice_listen_tick(ocg_window *hwnd, const oca_model *m) {
    if (!ocg_ui_client() || !m) return;
    uint64_t ch = oca_model_listening_channel(m);
    if (ch && ch != ocg_ui_sel()) { ocg_voice_listen_set(hwnd, 0); return; }

    if (g_listen_player) {
        ocv_player_status st;
        ocv_player_status_get(g_listen_player, &st);
        if (st.state == OCV_PLAYER_ENDED || st.state == OCV_PLAYER_ERROR) {
            ocg_voice_listen_drop_player();
            oca_client_listen_done(ocg_ui_client());      /* on to the next message */
            g_listen_heard = 1;
            ocg_ui_invalidate();
        }
        return;
    }
    if (!ch) return;

    /* Heard is read. Once everything that arrived has been spoken -- nothing
     * queued, fetching or waiting to play -- the conversation is caught up, and
     * its unread badge would be claiming otherwise. Not before: a message still
     * in the queue has not been heard, and marking read is the whole channel. */
    if (g_listen_heard && !oca_model_listen_queued(m) && !m->listen_fetching && !m->listen_ready) {
        g_listen_heard = 0;
        const oca_channel *lc = oca_model_channel((oca_model *)m, ch);
        if (lc && lc->unread) {
            oca_client_mark_read(ocg_ui_client(), ch);
            ocg_ui_invalidate();
        }
    }

    uint8_t *mp4 = NULL;
    size_t len = 0;
    uint64_t id = oca_model_listen_take_audio((oca_model *)m, &mp4, &len);
    if (!id) return;
    g_listen_bytes = mp4;
    ocg_msgtext_listen_msg_set(id);
    g_listen_player = ocv_player_open(mp4, len);
    if (!g_listen_player) {
        /* Nothing to be done with it: drop it and move on rather than stopping. */
        ocg_voice_listen_drop_player();
        oca_client_listen_done(ocg_ui_client());
        return;
    }
    ocv_player_play(g_listen_player);
    ocg_ui_invalidate();
}

static uint64_t g_name_asked_ms;   /* a name asked to be heard (REQ-240), when */

void ocg_voice_preview_drop(void) {
    if (g_preview_player) ocv_player_close(g_preview_player);
    g_preview_player = NULL;
    free(g_preview_bytes);                  /* the player borrowed these */
    g_preview_bytes = NULL;
}

void ocg_voice_preview_tick(const oca_model *m) {
    if (g_preview_player) {
        ocv_player_status st;
        ocv_player_status_get(g_preview_player, &st);
        if (st.state == OCV_PLAYER_ENDED || st.state == OCV_PLAYER_ERROR) {
            ocg_voice_preview_drop();
            ocg_modal_form_action_busy_set(0);          /* the button is a button again */
        }
    }
    /* Nothing came back. The daemon may have refused (read-aloud off, an unknown
     * voice) or the connection may have gone; either way the button must not
     * stay disabled forever waiting for a sample that is not coming. */
    if (ocg_modal_form_action_busy() && !g_preview_player && g_preview_asked_ms &&
        ocg_ui_now_ms() - g_preview_asked_ms > 12000) {
        ocg_modal_form_action_busy_set(0);
        g_preview_asked_ms = 0;
        ocg_feedback_failed("That voice could not be played just now.");
    }
    if (g_name_asked_ms && !g_preview_player && ocg_ui_now_ms() - g_name_asked_ms > 12000) {
        g_name_asked_ms = 0;
        ocg_feedback_failed("That name could not be played just now.");
    }
    uint8_t *mp4 = NULL;
    size_t len = 0;
    if (!m || !oca_model_preview_take_audio((oca_model *)m, &mp4, &len)) return;
    g_name_asked_ms = 0;
    ocg_voice_preview_drop();
    g_preview_bytes = mp4;
    g_preview_player = ocv_player_open(mp4, len);
    if (!g_preview_player) { ocg_voice_preview_drop(); ocg_modal_form_action_busy_set(0); return; }
    ocv_player_play(g_preview_player);
    /* How long the whole round trip took, measured where the user feels it:
     * from the press to the first sound. */
    if (g_preview_asked_ms) {
        ocg_crash_crumb("preview ready in %llu ms",
              (unsigned long long)(ocg_ui_now_ms() - g_preview_asked_ms));
        g_preview_asked_ms = 0;
    }
}

void ocg_voice_name_say(uint64_t uid) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client() || !uid) return;
    const char *voice = "";
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == uid) { voice = m->users[i].voice_id; break; }
    ocg_voice_preview_drop();
    oca_client_name_say(ocg_ui_client(), uid, voice);
    g_name_asked_ms = ocg_ui_now_ms();
}

void ocg_voice_profile_voice_picked(int field, int val) {
    (void)val;
    if (field != 6) return;
    /* A new voice retires the last sample: what is playing must be what the
     * ocg_field says, or the button is lying about which voice you heard. */
    ocg_voice_preview_drop();
    ocg_modal_form_action_busy_set(0);
}

void ocg_voice_profile_voice_play(int field) {
    if (field != 6 || !ocg_ui_client()) return;
    int val = atoi(ocg_modal_form_f()[field].value);
    if (val <= 0) { ocg_feedback_confirm("Pick a voice first. \u201cAutomatic\u201d is chosen by the server."); return; }
    const char *id = ocg_ui_voice_id_at(ocg_ui_model(), val);
    if (!id[0]) return;
    ocg_voice_preview_drop();
    oca_client_voice_preview(ocg_ui_client(), id);
    ocg_modal_form_action_busy_set(1);
    g_preview_asked_ms = ocg_ui_now_ms();
}
