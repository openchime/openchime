/* The composer: voice input into the text (REQ-296). */

#include "ocg/composer.h"
#include "ocg/composer.priv.h"
#include "ocg/bars.h"
#include "ocg/crash.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

static uint32_t g_dict_err_seen;      /* the model's stt_error_seq already reported */

static int  g_dict_hold;                        /* what holds push to talk down */

static oca_client  *g_dict_client;         /* the client the session sends through */

/* Where the composer's words go: the open thread, else the conversation. */
static void dict_target(uint64_t *ch, uint64_t *root) {
    const oca_model *m = ocg_ui_model();
    if (m && m->thread_open) { *ch = m->thread_channel; *root = m->thread_parent; }
    else                     { *ch = ocg_ui_sel();             *root = 0; }
}

int ocg_composer_dict_offered(void) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_client() || !m || !m->authed || !oca_model_stt_available(m)) return 0;
    if (ocg_ui_view() == OCG_VIEW_NEWMSG || ocg_ui_vm() || !ocg_ui_main_is_conversation()) return 0;
    uint64_t ch, root;
    dict_target(&ch, &root);
    return ch != 0;
}

int ocg_composer_dict_free_offered(void) {
    if (!ocg_composer_dict_offered()) return 0;
    uint64_t ch, root;
    dict_target(&ch, &root);
    const oca_channel *c = oca_model_channel((oca_model *)ocg_ui_model(), ch);
    return !(c && c->archived);
}

void ocg_composer_dict_stop(ocg_window *hwnd, int send_rest) {
    g_dict_hold = OCG_DH_NONE;
    if (!ocg_composer_dict()) return;
    ocg_crash_crumb("dict_stop rest=%d", send_rest);
    ocvo_dictate_stop(ocg_composer_dict(), send_rest);
    ocg_composer_dict_set(NULL);
    g_dict_client = NULL;
    if (hwnd) ocg_ui_invalidate();
}

void ocg_composer_dict_forget(oca_client *c) {
    if (ocg_composer_dict() && g_dict_client == c) ocg_composer_dict_stop(NULL, 0);
    ocg_ui_call_forget(c);                   /* and a call it was carrying */
}

static const char *dict_error_text(int err) {
    switch (err) {
    /* One line: a toast is. It names where the fix is, and is spoken whole. */
    case OCVO_DICTATE_DENIED: {
        static char why[128];
        snprintf(why, sizeof why, "Microphone blocked by %s", ocg_plat_mic_settings_name());
        return why;
    }
    case OCVO_DICTATE_NODEVICE: return "No microphone was found.";
    case OCVO_DICTATE_BUSY:     return "The microphone is in use by a recording.";
    default:                  return "The microphone could not be opened.";
    }
}

/* What a refused segment means to the person who spoke it. */
static const char *dict_refusal_text(uint16_t code) {
    switch (code) {
    case OCW_ERR_SEGMENT_TOO_LONG:  return "That was too long to recognize in one piece.";
    case OCW_ERR_STT_UNAVAILABLE:   return "Voice input is unavailable right now.";
    case OCW_ERR_NOT_A_MEMBER:      return "You are not a member of this channel.";
    case OCW_ERR_UNKNOWN_CHANNEL:   return "This conversation no longer exists.";
    case OCW_ERR_CHANNEL_ARCHIVED:  return "This channel is archived: it is read-only.";
    case OCW_ERR_SEND_RATE_LIMITED: return "Sending too fast. That piece was not posted";
    default:                       return "What you said could not be recognized.";
    }
}

/* Where dictation sends what it heard: the client, which queues it for the
 * daemon. */
static void dict_send(void *ctx, uint8_t mode, uint64_t channel_id, uint64_t thread_root,
                      const int16_t *pcm, size_t samples) {
    (void)oca_client_stt_send((oca_client *)ctx, mode, channel_id, thread_root, pcm, samples);
}

static int dict_start(ocg_window *hwnd, uint8_t mode) {
    ocg_composer_dict_stop(hwnd, 1);
    if (mode == OCW_STT_MODE_FREE ? !ocg_composer_dict_free_offered() : !ocg_composer_dict_offered()) return 0;
    uint64_t ch, root;
    dict_target(&ch, &root);
    ocg_ui_command(hwnd, OCG_CMD_DEVICE_CHECK_MIC);   /* the preferred microphone, asked about first */
    /* The microphone chosen for video messages, when one was: it is the same
     * device a person picked to be heard through. */
    const char *mic = ocg_composer_vm_nmics && ocg_composer_vm_mic < ocg_composer_vm_nmics ? ocg_composer_vm_mics[ocg_composer_vm_mic].id : NULL;
    int err = 0;
    ocg_composer_dict_set(ocvo_dictate_start(dict_send, ocg_ui_client(), mode, ch, root, mic, ocg_ui_model()->stt_max_ms, &err));
    ocg_crash_crumb("dict_start mode=%u ch=%llu root=%llu err=%d", (unsigned)mode,
          (unsigned long long)ch, (unsigned long long)root, err);
    if (!ocg_composer_dict()) { ocg_feedback_failed(dict_error_text(err)); return 0; }
    g_dict_client = ocg_ui_client();
    ocg_a11y_announce(mode == OCW_STT_MODE_FREE ? "Free talk on" : "Listening");
    ocg_ui_invalidate();
    return 1;
}

void ocg_composer_dict_ptt_down(ocg_window *hwnd, int by) {
    if (g_dict_hold) return;
    if (dict_start(hwnd, OCW_STT_MODE_PTT)) g_dict_hold = by;
}

void ocg_composer_dict_ptt_up(ocg_window *hwnd, int by) {
    if (!g_dict_hold || g_dict_hold != by) return;
    ocg_composer_dict_stop(hwnd, 1);
}

void ocg_composer_dict_freetalk_toggle(ocg_window *hwnd) {
    if (ocg_composer_dict() && ocvo_dictate_mode(ocg_composer_dict()) == OCW_STT_MODE_FREE) {
        ocg_composer_dict_stop(hwnd, 1);
        ocg_a11y_announce("Free talk off");
    } else if (!g_dict_hold) {
        dict_start(hwnd, OCW_STT_MODE_FREE);
    }
}

void ocg_composer_dict_tick(ocg_window *hwnd, const oca_model *m) {
    if (ocg_composer_dict()) {
        uint64_t ch, root;
        dict_target(&ch, &root);
        if (g_dict_client != ocg_ui_client() || !ocg_composer_dict_offered() ||
            ch != ocvo_dictate_channel(ocg_composer_dict()) || root != ocvo_dictate_thread_root(ocg_composer_dict()) ||
            (ocvo_dictate_mode(ocg_composer_dict()) == OCW_STT_MODE_FREE && !ocg_composer_dict_free_offered()))
            ocg_composer_dict_stop(hwnd, 0);
    }
    if (!m) return;
    if (m->stt_error_seq != g_dict_err_seen) {
        g_dict_err_seen = m->stt_error_seq;
        ocg_feedback_failed(dict_refusal_text(m->stt_error_code));
    }
    if (ocg_ui_view() == OCG_VIEW_NEWMSG || !ocg_ui_main_is_conversation()) return;
    uint64_t ch, root;
    dict_target(&ch, &root);
    char *text = NULL;
    while (ch && oca_model_stt_take_words((oca_model *)m, ch, root, &text)) {
        int n = ((int)strlen(text) + 1);
        ocg_wch *w = n > 0 ? (ocg_wch *)malloc(((size_t)n + 1) * sizeof(ocg_wch)) : NULL;
        if (w) {
            /* A space between these words and any before them on the line. */
            int at = ocg_composer_ed_caret_pos(), o = 0;
            if (at > 0 && ocg_composer_ed()[at - 1] != u' ' && ocg_composer_ed()[at - 1] != u'\n') w[o++] = u' ';
            ocg_ui_to_w(text, w + o, n);
            ocg_composer_ed_insert(w);
            ocg_composer_ed_changed(hwnd);
            free(w);
        }
        free(text);
        text = NULL;
        ocg_ui_invalidate();
    }
}

void ocg_composer_dict_draw_btn(ocg_gfx *rt, ocg_rectf r, int icon, int live, uint32_t live_col) {
    if (r.right <= r.left) return;
    uint32_t ink = OCG_COL_MUTED;
    if (live) {
        ocg_draw_fill_round(rt, r, OCG_R_CONTROL, live_col);
        if (ocvo_dictate_speaking(ocg_composer_dict()))
            ocg_draw_stroke_round(rt, ocg_draw_rf(r.left - 2, r.top - 2, r.right + 2, r.bottom + 2), OCG_R_CONTROL + 2,
                         live_col, 2.0f);
        ink = OCG_COL_ON_ACCENT;
    }
    ocg_draw_lucide(rt, icon, ocg_composer_glyph(r), ink);
}

/* This component's state, as the other components reach it. */
int ocg_composer_dict_hold(void) { return g_dict_hold; }
