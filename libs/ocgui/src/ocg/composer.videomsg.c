/* The composer: recording, playing and sending a video message (REQ-160-165). */

#include "ocg/composer.h"
#include "ocg/platform.h"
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
#include "oca/transcript.h"
#include "ocvo/segmenter.h"

#define VM_CACHE_N     8

#define VM_CACHE_BYTES (256u * 1024u * 1024u)

typedef struct { uint64_t id; uint8_t *d; size_t n; uint64_t used; } vcache;

static int          g_rec_err;

static char         g_rec_detail[200];

static ocv_player   *g_vplayer;

static uint64_t     g_vplay_aid;              /* the video message being played (0 = a review) */
static uint64_t     g_vplay_tid;              /* its transcript, for captions (VIDEO-MESSAGES.md §10b), or 0 */

/* Captions over a playing video message: on unless turned off (the client
 * setting vm_captions). */
static int vm_captions_on(void) {
    const oca_model *m = ocg_ui_model();
    const char *v = m ? oca_model_setting(m, "vm_captions") : NULL;
    return !(v && !strcmp(v, "off"));
}

static char         g_vplay_name[128];

static int          g_vplay_loading;

static int          g_vm_muted;

/* The chosen devices, by list index (0 = the first, which is the default). */
static ocv_capture_device g_vm_cams[8];

static int          g_vm_ncams;

static int          g_vm_cam;

static ocv_capture_device g_vm_screens[24];

static int          g_vm_nscreens;

static char         g_vm_src[OCG_COMPOSER_VM_SRC_CAP];

static int          g_vm_corner = OCV_CORNER_BR;

static int          g_vm_nocam;

static int          g_vm_sound;

static float        g_vm_volume = 1.0f;      /* 0..1, Up and Down in the player */

static uint64_t     g_vm_post_tag;            /* the last send, for its outcome toast */

static int          g_vm_audio;               /* the card records an audio clip (REQ-273) */

static int          g_vm_post_audio;          /* the last send was an audio clip */

/* The recording's transcript in the making (VIDEO-MESSAGES.md §10b): each speech
 * segment sent to the workspace's recognizer, and where it began; a send
 * waits for their words, up to TS_WAIT_MS. */
enum { TS_SEGMENTS = 128, TS_WAIT_MS = 15000 };
static uint32_t g_ts_seg[TS_SEGMENTS], g_ts_start[TS_SEGMENTS];
static int      g_ts_n;
static uint64_t g_ts_send_since;            /* a send waiting on them, since; 0 for none */

static void ts_reset(void) {
    g_ts_n = 0;
    g_ts_send_since = 0;
    if (ocg_ui_model()) oca_model_transcript_forget((oca_model *)ocg_ui_model());
}

/* The take's speech, cut into segments the recognizer takes, each sent in
 * transcript mode. Nothing is sent where the workspace has no recognizer. */
static void ts_begin(void) {
    const oca_model *m = ocg_ui_model();
    ts_reset();
    if (!m || !oca_model_stt_available(m) || !ocg_composer_rec_res.speech || !ocg_ui_client()) return;
    size_t cap = (size_t)(m->stt_max_ms ? m->stt_max_ms : 30000) * 16;
    ocvo_segmenter *sg = ocvo_seg_new(0, cap, 2);
    if (!sg) return;
    const int16_t *pcm = ocg_composer_rec_res.speech;
    size_t n = ocg_composer_rec_res.speech_samples;
    for (size_t at = 0; at + OCVO_SEG_FRAME <= n || at == n; at += OCVO_SEG_FRAME) {
        int ready = at + OCVO_SEG_FRAME <= n ? ocvo_seg_push(sg, pcm + at) : ocvo_seg_finish(sg);
        if (ready) {
            size_t len = 0;
            uint64_t start = 0;
            int16_t *seg = ocvo_seg_take_at(sg, &len, &start);
            if (seg && g_ts_n < TS_SEGMENTS) {
                uint32_t id = oca_client_stt_send(ocg_ui_client(), OCW_STT_MODE_TRANSCRIPT, ocg_ui_sel(), 0, seg, len);
                if (id) { g_ts_seg[g_ts_n] = id; g_ts_start[g_ts_n] = (uint32_t)(start / 16); g_ts_n++; }
            }
            free(seg);
        }
        if (at == n) break;
    }
    ocvo_seg_free(sg);
}

/* Whether every segment has its words. */
static int ts_ready(const oca_model *m) {
    for (int i = 0; i < g_ts_n; i++) if (!oca_model_transcript_seg(m, g_ts_seg[i], NULL)) return 0;
    return 1;
}

/* The transcript from the words come back; NULL when there is none. */
static char *ts_build(const oca_model *m) {
    if (!g_ts_n || !m) return NULL;
    const char *texts[TS_SEGMENTS];
    for (int i = 0; i < g_ts_n; i++) { texts[i] = NULL; oca_model_transcript_seg(m, g_ts_seg[i], &texts[i]); }
    char *out = malloc(OCW_TRANSCRIPT_MAX + 1);
    if (out && !oca_transcript_build(g_ts_start, texts, (size_t)g_ts_n, out, OCW_TRANSCRIPT_MAX + 1)) { free(out); out = NULL; }
    return out;
}

static uint32_t     g_vm_fb;                  /* its progress toast, until it ends (feedback.h) */

static ocg_gfx_tex     *g_vm_tex;

static int          g_vm_tw;

static int          g_vm_th;

static uint8_t     *g_vm_px;

static size_t       g_vm_pxcap;

static uint64_t     g_vm_seq;

static vcache g_vcache[VM_CACHE_N];

static int g_vm_quality = 720;

static ocg_rectf        g_vm_seek;

static ocg_rectf        g_vm_close_rect;

static ocg_vm_btns g_vm_btns[OCG_VM_MAX_BTNS];

static int          g_n_vm_btns;

static const uint8_t *vcache_get(uint64_t id, size_t *n) {
    for (int i = 0; i < VM_CACHE_N; i++)
        if (g_vcache[i].id == id && g_vcache[i].d) {
            g_vcache[i].used = ocg_ui_now_ms();
            *n = g_vcache[i].n;
            return g_vcache[i].d;
        }
    return NULL;
}

/* Keep the newest videos up to the byte budget; the one playing is never the
 * one evicted, since the player borrows its bytes. */
static void vcache_put(uint64_t id, uint8_t *d, size_t n) {
    for (;;) {
        size_t total = n; int slot = -1, oldest = -1;
        for (int i = 0; i < VM_CACHE_N; i++) {
            if (!g_vcache[i].d) { if (slot < 0) slot = i; continue; }
            total += g_vcache[i].n;
            if (g_vcache[i].id == g_vplay_aid) continue;
            if (oldest < 0 || g_vcache[i].used < g_vcache[oldest].used) oldest = i;
        }
        if (slot >= 0 && total <= VM_CACHE_BYTES) {
            g_vcache[slot].id = id; g_vcache[slot].d = d; g_vcache[slot].n = n;
            g_vcache[slot].used = ocg_ui_now_ms();
            return;
        }
        if (oldest < 0) { free(d); return; }
        free(g_vcache[oldest].d);
        memset(&g_vcache[oldest], 0, sizeof g_vcache[oldest]);
    }
}

void ocg_composer_vm_tex_drop(void) {
    if (g_vm_tex) ocg_gfx_tex_destroy(g_vm_tex);
    g_vm_tex = NULL; g_vm_tw = g_vm_th = 0; g_vm_seq = 0;
}

/* Pull the newest frame from whichever source is live and upload it. */
static void vm_frame_update(void) {
    if (!ocg_draw_gfx()) return;
    size_t want = 1920u * 1080u * 4u;
    if (g_vm_pxcap < want) {
        uint8_t *p = realloc(g_vm_px, want);
        if (!p) return;
        g_vm_px = p; g_vm_pxcap = want;
    }
    int w = 0, h = 0, rc = 0;
    uint64_t seq = g_vm_seq;
    if (ocg_bars_rec())          rc = ocv_recorder_preview(ocg_bars_rec(), g_vm_px, g_vm_pxcap, &w, &h, &seq);
    else if (g_vplayer) rc = ocv_player_frame(g_vplayer, g_vm_px, g_vm_pxcap, &w, &h, &seq);
    if (rc != 1 || w <= 0 || h <= 0) return;
    g_vm_seq = seq;
    if (g_vm_tex) ocg_gfx_tex_destroy(g_vm_tex);
    g_vm_tex = ocg_gfx_tex_create_text(ocg_draw_gfx(), g_vm_px, w * 4, w, h);
    g_vm_tw = w; g_vm_th = h;
}

static void vm_set_title(ocg_window *hwnd, int recording) {
    (void)hwnd;
    if (ocg_draw_win()) SDL_SetWindowTitle(ocg_draw_win(), recording ? "\xE2\x97\x8F Recording - OpenChime" : "OpenChime");
}

static void vm_player_close(void) {
    if (g_vplayer) ocv_player_close(g_vplayer);
    g_vplayer = NULL;
    ocg_composer_vm_tex_drop();
}

/* Step the card aside for a screen recording, or bring it back. Called after
 * anything that can change the phase. */
static void vm_update_away(ocg_window *hwnd) {
    int away = ocg_ui_vm() == OCG_VM_REC && g_vm_src[0] &&
               (ocg_bars_rec_phase() == OCG_REC_COUNTDOWN || ocg_bars_rec_phase() == OCG_REC_RECORDING || ocg_bars_rec_phase() == OCG_REC_FINISHING);
    if (away && !ocg_bars_recbar()->sdl) ocg_bars_recbar_open(hwnd);
    if (!away && ocg_bars_recbar()->sdl) {
        ocg_bars_recbar_close();
        /* The card is back: so is the window it lives in. */
        ocg_field_show_and_focus(hwnd);
    }
    ocg_ui_vm_away_set(away);
    ocg_bars_recbar_update();
}

void ocg_composer_vm_close(ocg_window *hwnd) {
    vm_player_close();
    ts_reset();
    if (ocg_bars_rec()) { ocv_recorder_close(ocg_bars_rec()); ocg_bars_rec_set(NULL); }
    ocv_rec_result_free(&ocg_composer_rec_res);
    ocg_ui_vm_set(OCG_VM_CLOSED); ocg_bars_rec_phase_set(OCG_REC_PREVIEW); g_rec_err = 0;
    g_vplay_aid = 0; g_vplay_tid = 0; g_vplay_loading = 0;
    vm_update_away(hwnd);
    vm_set_title(hwnd, 0);
    ocg_ui_invalidate();
}

/* The chosen screen or window, or NULL for the camera (or when it has gone). */
static void clip_close(void);   /* an audio clip playing in its message: below */

static const ocv_capture_device *vm_source(void) {
    if (!g_vm_src[0]) return NULL;
    for (int i = 0; i < g_vm_nscreens; i++)
        if (!strcmp(g_vm_screens[i].id, g_vm_src)) return &g_vm_screens[i];
    return NULL;
}

void ocg_composer_rec_open_devices(ocg_window *hwnd) {
    ocv_recorder_opts o = {0};
    if (g_vm_audio) {
        /* An audio clip: the microphone alone, no camera or screen opened. */
        ocg_composer_vm_nmics = ocv_audio_list(1, ocg_composer_vm_mics, 8);
        if (ocg_composer_vm_nmics < 0) ocg_composer_vm_nmics = 0;
        if (ocg_composer_vm_mic >= ocg_composer_vm_nmics) ocg_composer_vm_mic = 0;
        if (ocg_composer_vm_nmics) o.mic_id = ocg_composer_vm_mics[ocg_composer_vm_mic].id;
        o.audio_only = 1;
        o.max_bytes = ocv_recorder_budget(ocg_ui_model()->max_video_size);
        int err = 0;
        ocg_bars_rec_set(ocv_recorder_open(&o, &err));
        g_rec_err = err;
        snprintf(g_rec_detail, sizeof g_rec_detail, "%s", ocg_bars_rec() ? "" : ocv_capture_detail());
        ocg_bars_rec_phase_set(ocg_bars_rec() ? OCG_REC_PREVIEW : OCG_REC_ERROR);
        ocg_crash_crumb("rec_open audio err=%d mic=%d/%d", err, ocg_composer_vm_mic, ocg_composer_vm_nmics);
        (void)hwnd;
        return;
    }
    g_vm_ncams = ocv_capture_list(g_vm_cams, 8);
    if (g_vm_ncams < 0) g_vm_ncams = 0;
    ocg_composer_vm_nmics = ocg_plat_audio_list(1, ocg_composer_vm_mics, 8);
    if (ocg_composer_vm_nmics < 0) ocg_composer_vm_nmics = 0;
    g_vm_nscreens = ocv_capture_list_screens(g_vm_screens, 24);
    if (g_vm_nscreens < 0) g_vm_nscreens = 0;
    if (!vm_source()) g_vm_src[0] = '\0';          /* the window chosen last time is gone */
    if (g_vm_cam >= g_vm_ncams) g_vm_cam = 0;
    if (ocg_composer_vm_mic >= ocg_composer_vm_nmics) ocg_composer_vm_mic = 0;
    if (g_vm_ncams) o.camera_id = g_vm_cams[g_vm_cam].id;
    if (ocg_composer_vm_nmics) o.mic_id = ocg_composer_vm_mics[ocg_composer_vm_mic].id;
    o.height = g_vm_quality;
    /* Within the workspace's own cap, which WORKSPACE_INFO told us (REQ-164). */
    o.max_bytes = ocv_recorder_budget(ocg_ui_model()->max_video_size);
    const ocv_capture_device *src = vm_source();
    if (src) {
        o.screen_id = src->id;
        o.with_camera = g_vm_ncams > 0 && !g_vm_nocam;
        o.corner = g_vm_corner;
        o.computer_sound = g_vm_sound;
    }
    int err = 0;
    ocg_bars_rec_set(ocv_recorder_open(&o, &err));
    g_rec_err = err;
    /* The step that failed, kept for the card and the crash crumbs: "could not
     * start" alone cannot be diagnosed from a report. */
    snprintf(g_rec_detail, sizeof g_rec_detail, "%s", ocg_bars_rec() ? "" : ocv_capture_detail());
    ocg_bars_rec_phase_set(ocg_bars_rec() ? OCG_REC_PREVIEW : OCG_REC_ERROR);
    ocg_crash_crumb("rec_open err=%d cam=%d/%d mic=%d/%d detail=%s", err, g_vm_cam, g_vm_ncams, ocg_composer_vm_mic, ocg_composer_vm_nmics, g_rec_detail);
    (void)hwnd;
}

static void vm_open_recorder(ocg_window *hwnd, int audio) {
    if (!ocg_ui_client() || !ocg_ui_sel() || ocg_ui_vm()) return;
    clip_close();                       /* a clip playing would be recorded */
    g_vm_audio = audio;
    /* The microphone has one owner (ARCH-112): recording ends voice input. */
    ocg_composer_dict_stop(hwnd, 1);
    ocg_ui_vm_set(OCG_VM_REC);
    ocg_field_focus_set(NULL);
    ocg_composer_rec_open_devices(hwnd);
    ocg_ui_invalidate();
}

void ocg_composer_vm_open_player(ocg_window *hwnd, const oca_attachment *at) {
    (void)hwnd;
    if (!ocg_ui_client() || !at || at->reclaimed || ocg_ui_vm()) return;
    clip_close();
    ocg_ui_vm_set(OCG_VM_PLAY);
    oca_client_file_opened(ocg_ui_client(), at->id);
    g_vplay_aid = at->id;
    g_vplay_tid = at->transcript_id;
    if (g_vplay_tid) ocg_msgtext_snip_want(g_vplay_tid);   /* its words, for captions */
    snprintf(g_vplay_name, sizeof g_vplay_name, "%s", at->filename);
    ocg_field_focus_set(NULL);
    size_t n = 0;
    const uint8_t *d = vcache_get(at->id, &n);
    if (d) {
        g_vplayer = ocv_player_open(d, n);
        if (g_vplayer) { ocv_player_volume(g_vplayer, g_vm_muted ? 0.0f : g_vm_volume); ocv_player_play(g_vplayer); }
        else ocg_feedback_failed("This video could not be played");
        g_vplay_loading = 0;
    } else {
        g_vplay_loading = 1;
        oca_client_fetch_media(ocg_ui_client(), at->id);
    }
    ocg_ui_invalidate();
}

/* ---- an audio clip played in its message (REQ-273) ---- */
static ocv_player *g_clip_player;
static uint64_t    g_clip_aid;
static int         g_clip_loading;
static uint8_t    *g_clip_bytes;      /* the player borrows them */

static void clip_close(void) {
    if (g_clip_player) ocv_player_close(g_clip_player);
    g_clip_player = NULL;
    free(g_clip_bytes); g_clip_bytes = NULL;
    g_clip_aid = 0; g_clip_loading = 0;
    ocg_msgtext_clip_state_set(0, 0, 0, 0, 0);
}

static void clip_open_bytes(const uint8_t *d, size_t n) {
    g_clip_loading = 0;
    g_clip_bytes = malloc(n ? n : 1);
    if (g_clip_bytes && n) memcpy(g_clip_bytes, d, n);
    g_clip_player = g_clip_bytes ? ocv_player_open(g_clip_bytes, n) : NULL;
    if (g_clip_player) { ocv_player_volume(g_clip_player, g_vm_volume); ocv_player_play(g_clip_player); }
    else { clip_close(); ocg_feedback_failed("This audio clip could not be played"); }
}

void ocg_composer_clip_press(uint64_t aid, float seek) {
    if (!aid || !ocg_ui_client()) return;
    if (aid == g_clip_aid && g_clip_player) {
        ocv_player_status st; ocv_player_status_get(g_clip_player, &st);
        if (seek >= 0) ocv_player_seek(g_clip_player, (uint32_t)(seek * (float)st.duration_ms));
        else if (st.state == OCV_PLAYER_PLAYING) ocv_player_pause(g_clip_player);
        else {
            if (st.state == OCV_PLAYER_ENDED) ocv_player_seek(g_clip_player, 0);
            ocv_player_play(g_clip_player);
        }
    } else if (aid != g_clip_aid || !g_clip_loading) {
        if (seek >= 0 && aid != g_clip_aid) seek = -1;   /* a scrubber not playing starts it */
        clip_close();
        g_clip_aid = aid;
        size_t n = 0;
        const uint8_t *d = vcache_get(aid, &n);
        if (d) clip_open_bytes(d, n);
        else { g_clip_loading = 1; oca_client_fetch_media(ocg_ui_client(), aid); }
    }
    ocg_composer_clip_tick();
    ocg_ui_invalidate();
}

void ocg_composer_clip_tick(void) {
    if (!g_clip_aid) return;
    if (!g_clip_player) { ocg_msgtext_clip_state_set(g_clip_aid, 0, 0, 0, g_clip_loading); return; }
    ocv_player_status st; ocv_player_status_get(g_clip_player, &st);
    if (st.state == OCV_PLAYER_ERROR) { clip_close(); ocg_feedback_failed("This audio clip could not be played"); return; }
    int ended = st.state == OCV_PLAYER_ENDED;
    ocg_msgtext_clip_state_set(g_clip_aid, ended ? 0 : st.position_ms, st.duration_ms, st.state == OCV_PLAYER_PLAYING, 0);
    if (st.state == OCV_PLAYER_PLAYING) ocg_ui_invalidate();   /* the time moves */
}

void ocg_composer_clip_stop(void) { clip_close(); }

int ocg_composer_vm_missed(uint64_t id) {
    if (g_clip_loading && id == g_clip_aid) { clip_close(); ocg_feedback_failed("This clip could not be loaded"); return 1; }
    if (ocg_ui_vm() != OCG_VM_PLAY || !g_vplay_loading || id != g_vplay_aid) return 0;
    g_vplay_loading = 0;
    ocg_feedback_failed("This video could not be loaded");
    return 1;
}

int ocg_composer_vm_take_bytes(uint64_t id, uint8_t *d, size_t n) {
    if (g_clip_loading && id == g_clip_aid) {
        vcache_put(id, d, n);
        size_t cn = 0;
        const uint8_t *cd = vcache_get(id, &cn);
        if (cd) clip_open_bytes(cd, cn); else clip_close();
        return 1;
    }
    if (ocg_ui_vm() != OCG_VM_PLAY || !g_vplay_loading || id != g_vplay_aid) return 0;
    vcache_put(id, d, n);
    size_t cn = 0;
    const uint8_t *cd = vcache_get(id, &cn);
    g_vplay_loading = 0;
    g_vplayer = cd ? ocv_player_open(cd, cn) : NULL;
    if (g_vplayer) { ocv_player_volume(g_vplayer, g_vm_muted ? 0.0f : g_vm_volume); ocv_player_play(g_vplayer); }
    else ocg_feedback_failed("This video could not be played");
    return 1;
}

void ocg_composer_vm_send(ocg_window *hwnd) {
    if (!ocg_composer_rec_res.video || !ocg_ui_client() || !ocg_ui_sel()) return;
    /* Its words still coming: the send waits for them a little (the tick
     * sends it), so the message goes with its transcript. */
    if (g_ts_n && !ts_ready(ocg_ui_model()) &&
        (!g_ts_send_since || ocg_ui_now_ms() - g_ts_send_since < TS_WAIT_MS)) {
        if (!g_ts_send_since) { g_ts_send_since = ocg_ui_now_ms(); g_vm_fb = ocg_feedback_progress("Transcribing\xE2\x80\xA6"); }
        return;
    }
    char cap[8192] = "";
    {
        char *md = ocg_composer_ed_len() > 0 ? ocg_composer_ed_md_all() : NULL;
        if (md) { snprintf(cap, sizeof cap, "%s", md); free(md); }
    }
    /* Into the open thread when the composer is replying there, as a typed
     * message would go (ocg_composer_send). */
    const oca_model *pm = ocg_ui_model();
    uint64_t pch = (pm && pm->thread_open) ? pm->thread_channel : ocg_ui_sel();
    uint64_t proot = (pm && pm->thread_open) ? pm->thread_parent : 0;
    /* The caption is a message body the daemon reads for mentions, so a
     * broadcast in it is checked as the composer's is (REQ-221, ocg_composer_bc_gate).
     * Held, the card and the recording stay as they are, and ocg_composer_bc_resume sends
     * once the caption in the box is still the one judged. */
    if (cap[0] && !ocg_composer_bc_gate(OCG_BCS_VIDEO, pch, 0, cap)) return;
    vm_player_close();                                /* it borrows the bytes being handed over */
    if (g_vm_audio) {
        g_vm_post_tag = oca_client_post_audio_clip(ocg_ui_client(), pch, proot, ocg_composer_rec_res.video,
                                                   ocg_composer_rec_res.video_len, ocg_composer_rec_res.duration_ms, cap,
                                                   proot ? ocg_composer_also_chan() : 0);
        g_vm_post_audio = 1;
        ocg_composer_also_chan_set(0);
        ocg_composer_rec_res.video = NULL;            /* the core owns it now */
        if (cap[0]) ocg_composer_sent_clear();   /* the caption, and its draft */
        g_vm_fb = ocg_feedback_progress("Sending audio clip\xE2\x80\xA6");
        ts_reset();
        ocg_composer_vm_close(hwnd);
        return;
    }
    g_vm_post_audio = 0;
    char *transcript = ts_build(ocg_ui_model());
    g_vm_post_tag = oca_client_post_video_t(ocg_ui_client(), pch, proot,
                                         ocg_composer_rec_res.video, ocg_composer_rec_res.video_len,
                                         ocg_composer_rec_res.poster, ocg_composer_rec_res.poster_len,
                                         ocg_composer_rec_res.duration_ms, (uint16_t)ocg_composer_rec_res.width,
                                         (uint16_t)ocg_composer_rec_res.height, cap, proot ? ocg_composer_also_chan() : 0,
                                         transcript);
    free(transcript);
    ts_reset();
    ocg_composer_also_chan_set(0);                                  /* per send (REQ-062) */
    ocg_composer_rec_res.video = ocg_composer_rec_res.poster = NULL;        /* the core owns them now */
    if (cap[0]) ocg_composer_sent_clear();   /* the caption, and its draft */
    if (g_vm_fb) ocp_fb_update(ocg_feedback_fb(), g_vm_fb, OCP_FB_PROGRESS, "Sending video message\xE2\x80\xA6", ocg_feedback_now());
    else g_vm_fb = ocg_feedback_progress("Sending video message\xE2\x80\xA6");
    ocg_composer_vm_close(hwnd);
}

void ocg_composer_vm_reopen(ocg_window *hwnd) {
    if (ocg_ui_vm() != OCG_VM_REC || (ocg_bars_rec_phase() != OCG_REC_PREVIEW && ocg_bars_rec_phase() != OCG_REC_ERROR)) return;
    if (ocg_bars_rec()) { ocv_recorder_close(ocg_bars_rec()); ocg_bars_rec_set(NULL); }
    ocg_composer_vm_tex_drop();
    ocg_composer_rec_open_devices(hwnd);
    ocg_ui_invalidate();
}

void ocg_composer_vm_pick_device(ocg_window *hwnd, int camera, int ix) {
    if (ocg_ui_vm() != OCG_VM_REC || (ocg_bars_rec_phase() != OCG_REC_PREVIEW && ocg_bars_rec_phase() != OCG_REC_ERROR)) return;
    if (camera && g_vm_nocam && ix < g_vm_ncams) { g_vm_nocam = 0; g_vm_cam = ix; ocg_composer_vm_reopen(hwnd); return; }
    if (camera) { if (ix >= g_vm_ncams || ix == g_vm_cam) return; g_vm_cam = ix; }
    else        { if (ix >= ocg_composer_vm_nmics || ix == ocg_composer_vm_mic) return; ocg_composer_vm_mic = ix; }
    if (ocg_bars_rec()) { ocv_recorder_close(ocg_bars_rec()); ocg_bars_rec_set(NULL); }
    ocg_composer_vm_tex_drop();
    ocg_composer_rec_open_devices(hwnd);
    ocg_ui_invalidate();
}

void ocg_composer_vm_command(ocg_window *hwnd, int cmd) {
    ocg_crash_crumb("vm_command %d", cmd);
    switch (cmd) {
    case OCG_VMC_OPEN:       vm_open_recorder(hwnd, 0); break;
    case OCG_VMC_OPEN_AUDIO: vm_open_recorder(hwnd, 1); break;
    case OCG_VMC_RECORD:
        if (ocg_ui_vm() == OCG_VM_REC && ocg_bars_rec() && ocg_bars_rec_phase() == OCG_REC_PREVIEW) {
            ocg_bars_rec_phase_set(OCG_REC_COUNTDOWN); ocg_bars_rec_count_at_set(ocg_ui_now_ms());
        }
        break;
    case OCG_VMC_STOP:
        if (ocg_bars_rec() && ocg_bars_rec_phase() == OCG_REC_RECORDING) { ocv_recorder_stop(ocg_bars_rec()); ocg_bars_rec_phase_set(OCG_REC_FINISHING); }
        else if (ocg_bars_rec_phase() == OCG_REC_COUNTDOWN) ocg_bars_rec_phase_set(OCG_REC_PREVIEW);
        break;
    case OCG_VMC_DISCARD:
    case OCG_VMC_CLOSE:    ocg_composer_vm_close(hwnd); break;
    case OCG_VMC_RETAKE:
        vm_player_close();
        ts_reset();
        ocv_rec_result_free(&ocg_composer_rec_res);
        ocg_composer_rec_open_devices(hwnd);
        break;
    case OCG_VMC_SEND:     ocg_composer_vm_send(hwnd); break;
    case OCG_VMC_QUALITY: {
        if (ocg_bars_rec_phase() != OCG_REC_PREVIEW && ocg_bars_rec_phase() != OCG_REC_ERROR) break;
        ocg_rectf field = ocg_draw_rf(0, 0, 0, 0);
        for (int i = 0; i < g_n_vm_btns; i++) if (g_vm_btns[i].cmd == cmd) field = g_vm_btns[i].r;
        static const struct { int h; const char *label; } Q[] = {
            { 360, "360p (smallest file)" }, { 720, "720p (standard)" },
            { 1080, "1080p (best quality)" },
        };
        ocg_menu_n_mi_set(0);
        OCG_MI_SECTION("QUALITY");
        char lbl[64];
        for (int i = 0; i < 3; i++) {
            snprintf(lbl, sizeof lbl, "%s%s", g_vm_quality == Q[i].h ? "\xE2\x9C\x93 " : "    ", Q[i].label);
            OCG_MI_ITEM(990 + i, lbl);
        }
        ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
        ocg_menu_w_set(OCG_UIS(220));
        float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
        ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
        ocg_menu_x_set(field.left);
        ocg_menu_y_set(field.bottom + 4);
        if (ocg_menu_y() + h > OCG_DIPF(rc.bottom) - 8) ocg_menu_y_set(field.top - 4 - h);
        if (ocg_menu_y() < 8) ocg_menu_y_set(8);
        break;
    }
    case OCG_VMC_CAMERA:
    case OCG_VMC_MIC: {
        /* An ordinary dropdown: the devices, the one in use ticked. Commands
         * 950+ (cameras) and 970+ (microphones) come back through ocg_dispatch_menu_dispatch. */
        if (ocg_bars_rec_phase() != OCG_REC_PREVIEW && ocg_bars_rec_phase() != OCG_REC_ERROR) break;
        int cam = cmd == OCG_VMC_CAMERA;
        ocg_rectf field = ocg_draw_rf(0, 0, 0, 0);
        for (int i = 0; i < g_n_vm_btns; i++) if (g_vm_btns[i].cmd == cmd) field = g_vm_btns[i].r;
        ocg_menu_n_mi_set(0);
        char lbl[300];
        int n = cam ? g_vm_ncams : ocg_composer_vm_nmics, cur = cam ? g_vm_cam : ocg_composer_vm_mic;
        OCG_MI_SECTION(cam ? "CAMERA" : "MICROPHONE");
        /* A screen recording may leave the camera out altogether. */
        int nocam = cam && vm_source() && g_vm_nocam;
        if (cam && vm_source()) {
            snprintf(lbl, sizeof lbl, "%sNo camera", nocam ? "\xE2\x9C\x93 " : "    ");
            OCG_MI_ITEM(958, lbl);
        }
        for (int i = 0; i < n; i++) {
            snprintf(lbl, sizeof lbl, "%s%s", i == cur && !nocam ? "\xE2\x9C\x93 " : "    ",
                     cam ? g_vm_cams[i].name : ocg_composer_vm_mics[i].name);
            OCG_MI_ITEM((cam ? 950 : 970) + i, lbl);
        }
        ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
        ocg_menu_w_set(field.right - field.left > OCG_UIS(240) ? field.right - field.left : OCG_UIS(240));
        float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
        ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
        float WH = OCG_DIPF(rc.bottom);
        ocg_menu_x_set(field.left);
        ocg_menu_y_set(field.bottom + 4);
        if (ocg_menu_y() + h > WH - 8) ocg_menu_y_set(field.top - 4 - h);   /* above, when below would not fit */
        if (ocg_menu_y() < 8) ocg_menu_y_set(8);
        break;
    }
    case OCG_VMC_SOURCE:
    case OCG_VMC_CORNER: {
        /* What to record -- the camera, a screen, a window -- and where the camera
         * box goes. Commands 2000+ and 2040+ come back through ocg_dispatch_menu_dispatch. The
         * windows are listed afresh: they come and go. */
        if (ocg_bars_rec_phase() != OCG_REC_PREVIEW && ocg_bars_rec_phase() != OCG_REC_ERROR) break;
        ocg_rectf field = ocg_draw_rf(0, 0, 0, 0);
        for (int i = 0; i < g_n_vm_btns; i++) if (g_vm_btns[i].cmd == cmd) field = g_vm_btns[i].r;
        ocg_menu_n_mi_set(0);
        char lbl[300];
        if (cmd == OCG_VMC_SOURCE) {
            g_vm_nscreens = ocv_capture_list_screens(g_vm_screens, 24);
            if (g_vm_nscreens < 0) g_vm_nscreens = 0;
            OCG_MI_SECTION("RECORD");
            snprintf(lbl, sizeof lbl, "%sCamera", !vm_source() ? "\xE2\x9C\x93 " : "    ");
            OCG_MI_ITEM(2000, lbl);
            for (int i = 0; i < g_vm_nscreens && i < 24; i++) {
                snprintf(lbl, sizeof lbl, "%s%s: %s", !strcmp(g_vm_src, g_vm_screens[i].id) ? "\xE2\x9C\x93 " : "    ",
                         g_vm_screens[i].kind == OCV_SOURCE_WINDOW ? "Window" : "Screen", g_vm_screens[i].name);
                OCG_MI_ITEM(2001 + i, lbl);
            }
        } else {
            static const char *CORNER[4] = { "Bottom right", "Bottom left", "Top right", "Top left" };
            OCG_MI_SECTION("CAMERA BOX");
            for (int c = 0; c < 4; c++) {
                snprintf(lbl, sizeof lbl, "%s%s", g_vm_corner == c ? "\xE2\x9C\x93 " : "    ", CORNER[c]);
                OCG_MI_ITEM(2040 + c, lbl);
            }
        }
        ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
        ocg_menu_w_set(field.right - field.left > OCG_UIS(260) ? field.right - field.left : OCG_UIS(260));
        float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
        ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
        ocg_menu_x_set(field.left);
        ocg_menu_y_set(field.bottom + 4);
        if (ocg_menu_y() + h > OCG_DIPF(rc.bottom) - 8) ocg_menu_y_set(field.top - 4 - h);
        if (ocg_menu_y() < 8) ocg_menu_y_set(8);
        break;
    }
    case OCG_VMC_SOUND:
        if (ocg_bars_rec_phase() != OCG_REC_PREVIEW && ocg_bars_rec_phase() != OCG_REC_ERROR) break;
        g_vm_sound = !g_vm_sound;
        ocg_composer_vm_reopen(hwnd);
        break;
    case OCG_VMC_PRIVACY: {
        ocg_plat_open_privacy_settings(g_rec_err == OCV_REC_MIC_DENIED);
        break;
    }
    case OCG_VMC_PLAYPAUSE:
        if (g_vplayer) {
            ocv_player_status st; ocv_player_status_get(g_vplayer, &st);
            if (st.state == OCV_PLAYER_PLAYING) ocv_player_pause(g_vplayer); else ocv_player_play(g_vplayer);
        }
        break;
    case OCG_VMC_CAPTIONS:
        if (ocg_ui_client()) oca_client_set_setting(ocg_ui_client(), "vm_captions", vm_captions_on() ? "off" : "on");
        break;
    case OCG_VMC_MUTE:
        g_vm_muted = !g_vm_muted;
        if (g_vplayer) ocv_player_volume(g_vplayer, g_vm_muted ? 0.0f : g_vm_volume);
        break;
    case OCG_VMC_EXPORT:
        if (g_vplay_aid) ocg_composer_export_video(hwnd, g_vplay_aid, g_vplay_name[0] ? g_vplay_name : "video.mp4");
        break;
    case OCG_VMC_DOWNLOAD:
        if (g_vplay_aid) {
            oca_attachment at; memset(&at, 0, sizeof at);
            at.id = g_vplay_aid;
            snprintf(at.filename, sizeof at.filename, "%s", g_vplay_name[0] ? g_vplay_name : "video.mp4");
            ocg_draw_download_attachment(hwnd, &at);
        }
        break;
    }
    vm_update_away(hwnd);
    ocg_ui_invalidate();
}

void ocg_composer_vm_tick(ocg_window *hwnd, const oca_model *m) {
    if (m && g_vm_post_tag) {
        const oca_xfer_state *st = oca_model_xfer(m, g_vm_post_tag);
        if (m->media_posted_tag == g_vm_post_tag || (st && st->phase == 1)) {
            const char *sent = g_vm_post_audio ? "Audio clip sent." : "Video message sent.";
            if (g_vm_fb) ocp_fb_update(ocg_feedback_fb(), g_vm_fb, OCP_FB_CONFIRM, sent, ocg_feedback_now());
            else ocg_feedback_confirm(sent);
        g_vm_fb = 0;
            g_vm_post_tag = 0;
        } else if (st && st->phase == 2) {
            {
            const char *why = m->status[0] ? m->status : g_vm_post_audio ? "The audio clip could not be sent."
                                                                          : "The video message could not be sent.";
            if (g_vm_fb) ocp_fb_update(ocg_feedback_fb(), g_vm_fb, OCP_FB_FAILED, why, ocg_feedback_now()); else ocg_feedback_failed(why);
            g_vm_fb = 0;
        }
            g_vm_post_tag = 0;
        }
    }
    if (ocg_ui_vm() != OCG_VM_REC) return;
    /* A send waiting on the transcript: sent once its words are in, or the wait is over. */
    if (g_ts_send_since && m && (ts_ready(m) || ocg_ui_now_ms() - g_ts_send_since >= TS_WAIT_MS))
        ocg_composer_vm_send(hwnd);
    if (ocg_bars_rec_phase() == OCG_REC_COUNTDOWN && ocg_ui_now_ms() - ocg_bars_rec_count_at() >= 3000) {
        if (ocg_bars_rec() && ocv_recorder_start(ocg_bars_rec()) == 0) { ocg_bars_rec_phase_set(OCG_REC_RECORDING); vm_set_title(hwnd, 1); }
        else ocg_bars_rec_phase_set(OCG_REC_PREVIEW);
    }
    if (ocg_bars_rec() && (ocg_bars_rec_phase() == OCG_REC_RECORDING || ocg_bars_rec_phase() == OCG_REC_FINISHING)) {
        ocv_rec_status st; ocv_recorder_status(ocg_bars_rec(), &st);
        if (st.state == OCV_REC_FINISHING) ocg_bars_rec_phase_set(OCG_REC_FINISHING);
        if (st.state == OCV_REC_DONE && ocv_recorder_take(ocg_bars_rec(), &ocg_composer_rec_res) == 0) {
            /* The camera goes as soon as the take exists: review plays the
             * recording, not the camera (REQ-166). */
            ocv_recorder_close(ocg_bars_rec()); ocg_bars_rec_set(NULL);
            ocg_composer_vm_tex_drop();
            g_vplayer = ocv_player_open(ocg_composer_rec_res.video, ocg_composer_rec_res.video_len);
            ts_begin();                       /* its words, while it is reviewed */
            ocg_bars_rec_phase_set(OCG_REC_REVIEW);
            vm_set_title(hwnd, 0);
        } else if (st.state == OCV_REC_ERROR) {
            ocg_bars_rec_phase_set(OCG_REC_ERROR); g_rec_err = st.source_gone ? OCV_REC_SCREEN_GONE : OCV_REC_FAILED;
            vm_set_title(hwnd, 0);
        }
    }
    vm_update_away(hwnd);
}

static void vm_btn(ocg_gfx *rt, ocg_rectf r, const char *label, int cmd, int primary, int danger) {
    int hot = ocg_draw_in_rect(r, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
    if (primary)     ocg_draw_fill_round(rt, r, OCG_R_CONTROL, hot ? OCG_COL_ACCENT_DIM : OCG_COL_ACCENT);
    else if (danger) { ocg_draw_fill_round(rt, r, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
                       ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_DANGER, 1.0f); }
    else             { ocg_draw_fill_round(rt, r, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
                       ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f); }
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_ui(), ocg_draw_rf(r.left, r.top + 1, r.right, r.bottom),
              primary ? OCG_COL_ON_ACCENT : danger ? OCG_COL_DANGER : OCG_COL_TEXT);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
    if (g_n_vm_btns < OCG_VM_MAX_BTNS) {
        g_vm_btns[g_n_vm_btns].r = r;
        g_vm_btns[g_n_vm_btns].cmd = cmd;
        snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[g_n_vm_btns].label, "%s", label);
        g_n_vm_btns++;
    }
}

/* The video fitted inside `box` (letterboxed), or a placeholder line. */
static void vm_draw_video(ocg_gfx *rt, ocg_rectf box, const char *placeholder) {
    ocg_draw_fill(rt, box, 0x000000);
    if (g_vm_tex && g_vm_tw > 0 && g_vm_th > 0) {
        float bw = box.right - box.left, bh = box.bottom - box.top;
        float sc = bw / (float)g_vm_tw;
        if (bh / (float)g_vm_th < sc) sc = bh / (float)g_vm_th;
        float dw = (float)g_vm_tw * sc, dh = (float)g_vm_th * sc;
        float cx = (box.left + box.right) / 2, cy = (box.top + box.bottom) / 2;
        ocg_gfx_tex_draw(rt, g_vm_tex, ocg_draw_gr(ocg_draw_rf(cx - dw / 2, cy - dh / 2, cx + dw / 2, cy + dh / 2)), 0.0f, 1.0f);
    } else if (placeholder) {
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        float cy = (box.top + box.bottom) / 2;
        ocg_draw_text(rt, placeholder, ocg_draw_ui(), ocg_draw_rf(box.left + 16, cy - 10, box.right - 16, cy + 12), 0xC8C8C8);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
    }
}

static const char *rec_error_text(int err) {
    /* The platform names itself: what blocks a device, what cannot record. */
    static char why[160];
    switch (err) {
    case OCV_REC_CAMERA_DENIED:
        snprintf(why, sizeof why, "%s is blocking camera access for OpenChime.", ocg_plat_privacy_name()); return why;
    case OCV_REC_MIC_DENIED:
        snprintf(why, sizeof why, "%s is blocking microphone access for OpenChime.", ocg_plat_privacy_name()); return why;
    case OCV_REC_CAMERA_NODEVICE: return "No camera was found.";
    case OCV_REC_CAMERA_BUSY:     return "The camera is in use by another app.";
    case OCV_REC_MIC_BUSY:        return "The microphone is in use by voice input.";
    case OCV_REC_MIC_NODEVICE:    return "No microphone was found.";
    case OCV_REC_SCREEN_DENIED:
        snprintf(why, sizeof why, "%s would not let OpenChime record that.", ocg_plat_privacy_name()); return why;
    case OCV_REC_SCREEN_UNSUPPORTED:
        snprintf(why, sizeof why, "%s cannot record the screen.", ocg_plat_privacy_name()); return why;
    case OCV_REC_SCREEN_GONE:     return "That window is no longer open.";
    default:                     return "The recording could not start.";
    }
}

/* The card recording an audio clip (REQ-273): the microphone, its level and the
 * time while recording; play, retake, discard and send in review. No picture. */
static void vm_draw_audio_card(ocg_gfx *rt, float W, float H) {
    float bh = OCG_UIS(34);
    float cw = OCG_UIS(520); if (cw > W - 40) cw = W - 40;
    float ch = OCG_UIS(56) + OCG_UIS(110) + OCG_UIS(60);
    ocg_rectf card = ocg_draw_rf((W - cw) / 2, (H - ch) / 2, (W + cw) / 2, (H + ch) / 2);
    ocg_draw_fill_round(rt, card, OCG_R_OVERLAY, OCG_COL_BASE);
    ocg_draw_stroke_round(rt, card, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);
    int phase = ocg_bars_rec_phase();
    ocg_draw_text(rt, phase == OCG_REC_REVIEW ? "Review your audio clip" : "Record an audio clip", ocg_draw_display(),
                  ocg_draw_rf(card.left + OCG_UIS(20), card.top + OCG_UIS(16), card.right - OCG_UIS(60), card.top + OCG_UIS(44)), OCG_COL_TEXT);
    g_vm_close_rect = ocg_draw_rf(card.right - OCG_UIS(44), card.top + OCG_UIS(12), card.right - OCG_UIS(16), card.top + OCG_UIS(40));
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "\xC3\x97", ocg_draw_ui(), g_vm_close_rect, OCG_COL_MUTED);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;

    /* The middle: a microphone, then the line under it -- the time, the level. */
    ocg_rectf mid = ocg_draw_rf(card.left + OCG_UIS(20), card.top + OCG_UIS(56), card.right - OCG_UIS(20), card.top + OCG_UIS(156));
    ocg_draw_fill_round(rt, mid, OCG_R_CONTROL, OCG_COL_INPUT);
    ocv_rec_status st; memset(&st, 0, sizeof st);
    if (ocg_bars_rec()) ocv_recorder_status(ocg_bars_rec(), &st);
    float cx = (mid.left + mid.right) / 2, ix = OCG_UIS(30);
    uint32_t icol = phase == OCG_REC_RECORDING ? OCG_COL_DANGER : phase == OCG_REC_ERROR ? OCG_COL_MUTED : OCG_COL_ACCENT;
    ocg_draw_lucide(rt, OCP_ICON_MIC, ocg_draw_rf(cx - ix / 2, mid.top + OCG_UIS(14), cx + ix / 2, mid.top + OCG_UIS(14) + ix), icol);
    char errline[320];
    snprintf(errline, sizeof errline, "%s%s%s%s", rec_error_text(g_rec_err),
             g_rec_detail[0] && g_rec_err == OCV_REC_FAILED ? "  (" : "",
             g_rec_detail[0] && g_rec_err == OCV_REC_FAILED ? g_rec_detail : "",
             g_rec_detail[0] && g_rec_err == OCV_REC_FAILED ? ")" : "");
    char line[96] = "";
    if (phase == OCG_REC_ERROR) snprintf(line, sizeof line, "%s", errline);
    else if (phase == OCG_REC_FINISHING) snprintf(line, sizeof line, "Finishing\xE2\x80\xA6");
    else if (phase == OCG_REC_COUNTDOWN) {
        int left = 3 - (int)((ocg_ui_now_ms() - ocg_bars_rec_count_at()) / 1000);
        snprintf(line, sizeof line, "Recording in %d\xE2\x80\xA6", left < 1 ? 1 : left);
    } else if (phase == OCG_REC_RECORDING) {
        char e[16], c[16];
        oca_model_format_duration(st.elapsed_ms, e, sizeof e);
        oca_model_format_duration(st.cap_ms, c, sizeof c);
        snprintf(line, sizeof line, "Recording  %s / %s", e, c);
    } else if (phase == OCG_REC_REVIEW) {
        char d[16], pp[16];
        ocv_player_status ps; memset(&ps, 0, sizeof ps);
        if (g_vplayer) ocv_player_status_get(g_vplayer, &ps);
        oca_model_format_duration(ps.position_ms, pp, sizeof pp);
        oca_model_format_duration(ocg_composer_rec_res.duration_ms, d, sizeof d);
        snprintf(line, sizeof line, "%s / %s", pp, d);
    } else {
        snprintf(line, sizeof line, ocg_bars_rec() ? "Up to 5 minutes" : "Starting the microphone\xE2\x80\xA6");
    }
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_rectf lr = ocg_draw_rf(mid.left + OCG_UIS(10), mid.top + OCG_UIS(52), mid.right - OCG_UIS(10), mid.top + OCG_UIS(74));
    ocg_draw_text(rt, line, ocg_draw_ui(), lr, phase == OCG_REC_ERROR ? OCG_COL_DANGER : OCG_COL_TEXT);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
    ocg_draw_control("vm.audio.status", line, lr);
    /* The level, or in review how far it has played. */
    ocg_rectf meter = ocg_draw_rf(cx - OCG_UIS(120), mid.top + OCG_UIS(82), cx + OCG_UIS(120), mid.top + OCG_UIS(90));
    float fill = 0;
    if (phase == OCG_REC_REVIEW) {
        ocv_player_status ps; memset(&ps, 0, sizeof ps);
        if (g_vplayer) ocv_player_status_get(g_vplayer, &ps);
        fill = ps.duration_ms ? (float)ps.position_ms / (float)ps.duration_ms : 0;
    } else if (ocg_bars_rec() && st.has_audio && (phase == OCG_REC_PREVIEW || phase == OCG_REC_RECORDING)) {
        fill = (float)st.level / 32767.0f;
    }
    if (fill > 1) fill = 1;
    if (phase != OCG_REC_ERROR) {
        ocg_draw_fill_round(rt, meter, OCG_UIS(4), OCG_COL_BASE);
        if (fill > 0.01f)
            ocg_draw_fill_round(rt, ocg_draw_rf(meter.left, meter.top, meter.left + (meter.right - meter.left) * fill, meter.bottom),
                                OCG_UIS(4), phase == OCG_REC_REVIEW ? OCG_COL_ACCENT : OCG_COL_ONLINE);
    }

    float by = card.bottom - OCG_UIS(16) - bh, bx = card.right - OCG_UIS(20);
    #define VA_RBTN(label, cmd, primary, danger) do { \
        float w_ = ocg_draw_btn_width(label); ocg_rectf r_ = ocg_draw_rf(bx - w_, by, bx, by + bh); \
        vm_btn(rt, r_, label, cmd, primary, danger); bx = r_.left - 10; } while (0)
    switch (phase) {
    case OCG_REC_PREVIEW:   VA_RBTN("Record", OCG_VMC_RECORD, 1, 0); VA_RBTN("Cancel", OCG_VMC_CLOSE, 0, 0); break;
    case OCG_REC_COUNTDOWN: VA_RBTN("Cancel countdown", OCG_VMC_STOP, 0, 0); break;
    case OCG_REC_RECORDING: VA_RBTN("Stop", OCG_VMC_STOP, 1, 0); break;
    case OCG_REC_FINISHING: break;
    case OCG_REC_REVIEW: {
        VA_RBTN("Send", OCG_VMC_SEND, 1, 0);
        VA_RBTN("Retake", OCG_VMC_RETAKE, 0, 0);
        ocv_player_status rps; memset(&rps, 0, sizeof rps);
        if (g_vplayer) ocv_player_status_get(g_vplayer, &rps);
        VA_RBTN(rps.state == OCV_PLAYER_PLAYING ? "Pause" : "Play", OCG_VMC_PLAYPAUSE, 0, 0);
        VA_RBTN("Discard", OCG_VMC_DISCARD, 0, 1);
        break; }
    case OCG_REC_ERROR:
        if (g_rec_err == OCV_REC_MIC_DENIED && ocg_plat_has_privacy_settings())
            VA_RBTN("Open privacy settings", OCG_VMC_PRIVACY, 1, 0);
        VA_RBTN("Close", OCG_VMC_CLOSE, 0, 0);
        break;
    }
    #undef VA_RBTN
    /* Which microphone, left, before recording. */
    if ((phase == OCG_REC_PREVIEW || phase == OCG_REC_ERROR) && ocg_composer_vm_nmics > 0) {
        float lx = card.left + OCG_UIS(20), room = bx - lx - 10;
        if (room > OCG_UIS(260)) room = OCG_UIS(260);
        if (room > OCG_UIS(80)) {
            ocg_rectf f = ocg_draw_rf(lx, by, lx + room, by + bh);
            int hot = ocg_draw_in_rect(f, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
            int open = ocg_ui_menu() == OCG_MENU_SECTION && ocg_menu_x() == f.left;
            ocg_draw_fill_round(rt, f, OCG_R_CONTROL, hot || open ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, f, OCG_R_CONTROL, open ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
            const char *name = ocg_composer_vm_mics[ocg_composer_vm_mic].name;
            ocg_draw_text(rt, name, ocg_draw_ui(), ocg_draw_rf(f.left + OCG_UIS(10), f.top + (bh - OCG_UIS(20)) / 2,
                                                               f.right - OCG_UIS(30), f.top + (bh + OCG_UIS(20)) / 2), OCG_COL_TEXT);
            ocg_draw_text(rt, "\xE2\x96\xBE", ocg_draw_ui(), ocg_draw_rf(f.right - OCG_UIS(22), f.top + (bh - OCG_UIS(20)) / 2,
                                                                       f.right - OCG_UIS(6), f.top + (bh + OCG_UIS(20)) / 2), OCG_COL_MUTED);
            if (g_n_vm_btns < OCG_VM_MAX_BTNS) {
                g_vm_btns[g_n_vm_btns].r = f;
                g_vm_btns[g_n_vm_btns].cmd = OCG_VMC_MIC;
                snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "Microphone: %s", name);
                g_n_vm_btns++;
            }
        }
    }
}

void ocg_composer_draw_video_overlay(ocg_gfx *rt, const oca_model *m, float W, float H) {
    g_n_vm_btns = 0;
    g_vm_seek = g_vm_close_rect = ocg_draw_rf(0, 0, 0, 0);
    if (!OCG_VM_UP()) return;
    vm_frame_update();
    ocg_gfx_fill(rt, ocg_draw_gr(ocg_draw_rf(0, 0, W, H)), 0x000000, ocg_ui_vm() == OCG_VM_PLAY ? 0.95f : 0.55f);
    float bh = OCG_UIS(34);

    if (ocg_ui_vm() == OCG_VM_REC && g_vm_audio) { vm_draw_audio_card(rt, W, H); return; }
    if (ocg_ui_vm() == OCG_VM_REC) {
        float cw = OCG_UIS(640); if (cw > W - 40) cw = W - 40;
        float vh = cw * 9.0f / 16.0f;
        /* A row of its own for what to record, where screens can be recorded. */
        float orow = g_vm_nscreens > 0 ? bh + OCG_UIS(10) : 0;
        float ch = OCG_UIS(56) + vh + OCG_UIS(52) + OCG_UIS(60) + orow;
        if (ch > H - 40) { vh -= ch - (H - 40); ch = H - 40; }
        ocg_rectf card = ocg_draw_rf((W - cw) / 2, (H - ch) / 2, (W + cw) / 2, (H + ch) / 2);
        ocg_draw_fill_round(rt, card, OCG_R_OVERLAY, OCG_COL_BASE);
        ocg_draw_stroke_round(rt, card, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);
        ocg_draw_text(rt, ocg_bars_rec_phase() == OCG_REC_REVIEW ? "Review your video message" : "Record a video message",
                  ocg_draw_display(), ocg_draw_rf(card.left + OCG_UIS(20), card.top + OCG_UIS(16), card.right - OCG_UIS(60), card.top + OCG_UIS(44)),
                  OCG_COL_TEXT);
        g_vm_close_rect = ocg_draw_rf(card.right - OCG_UIS(44), card.top + OCG_UIS(12), card.right - OCG_UIS(16), card.top + OCG_UIS(40));
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "\xC3\x97", ocg_draw_ui(), g_vm_close_rect, OCG_COL_MUTED);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        ocg_rectf vbox = ocg_draw_rf(card.left + OCG_UIS(20), card.top + OCG_UIS(56), card.right - OCG_UIS(20), card.top + OCG_UIS(56) + vh);
        char errline[320];
        snprintf(errline, sizeof errline, "%s%s%s", rec_error_text(g_rec_err),
                 g_rec_detail[0] && g_rec_err == OCV_REC_FAILED ? "  (" : "",
                 g_rec_detail[0] && g_rec_err == OCV_REC_FAILED ? g_rec_detail : "");
        if (g_rec_detail[0] && g_rec_err == OCV_REC_FAILED) strncat(errline, ")", sizeof errline - strlen(errline) - 1);
        const char *ph = ocg_bars_rec_phase() == OCG_REC_ERROR ? errline
                       : ocg_bars_rec_phase() == OCG_REC_FINISHING ? "Finishing\xE2\x80\xA6"
                       : vm_source() ? "Starting the capture\xE2\x80\xA6" : "Starting the camera\xE2\x80\xA6";
        vm_draw_video(rt, vbox, ph);

        /* Status line: countdown, the red recording mark and timer, the level. */
        float sy = vbox.bottom + OCG_UIS(10);
        char line[96] = "";
        ocv_rec_status st; memset(&st, 0, sizeof st);
        if (ocg_bars_rec()) ocv_recorder_status(ocg_bars_rec(), &st);
        if (ocg_bars_rec_phase() == OCG_REC_COUNTDOWN) {
            int left = 3 - (int)((ocg_ui_now_ms() - ocg_bars_rec_count_at()) / 1000);
            snprintf(line, sizeof line, "Recording in %d\xE2\x80\xA6", left < 1 ? 1 : left);
            char big[4]; snprintf(big, sizeof big, "%d", left < 1 ? 1 : left);
            ocg_draw_display()->align = ST_ALIGN_CENTER;
            float cy = (vbox.top + vbox.bottom) / 2;
            ocg_gfx_ellipse(rt, (vbox.left + vbox.right) / 2, cy, OCG_UIS(40), OCG_UIS(40), 0x000000, 0.5f);
            ocg_draw_text(rt, big, ocg_draw_display(), ocg_draw_rf(vbox.left, cy - OCG_UIS(12), vbox.right, cy + OCG_UIS(14)), 0xFFFFFF);
            ocg_draw_display()->align = ST_ALIGN_LEFT;
        } else if (ocg_bars_rec_phase() == OCG_REC_RECORDING) {
            char e[16], c[16];
            oca_model_format_duration(st.elapsed_ms, e, sizeof e);
            oca_model_format_duration(st.cap_ms, c, sizeof c);
            snprintf(line, sizeof line, "Recording  %s / %s", e, c);
            ocg_gfx_ellipse(rt, vbox.left + OCG_UIS(18), vbox.top + OCG_UIS(18), OCG_UIS(6), OCG_UIS(6), OCG_COL_DANGER, 1.0f);
            ocg_gfx_ellipse(rt, card.left + OCG_UIS(26), sy + OCG_UIS(9), OCG_UIS(5), OCG_UIS(5), OCG_COL_DANGER, 1.0f);
        } else if (ocg_bars_rec_phase() == OCG_REC_REVIEW) {
            char d[16]; oca_model_format_duration(ocg_composer_rec_res.duration_ms, d, sizeof d);
            ocv_player_status ps; memset(&ps, 0, sizeof ps);
            if (g_vplayer) ocv_player_status_get(g_vplayer, &ps);
            char p[16]; oca_model_format_duration(ps.position_ms, p, sizeof p);
            snprintf(line, sizeof line, "%s / %s", p, d);
        } else if (ocg_bars_rec_phase() == OCG_REC_PREVIEW) {
            snprintf(line, sizeof line, ocg_bars_rec() && !st.has_audio ? "No microphone: the video will be silent"
                                                               : "Up to 5 minutes");
        }
        if (line[0])
            ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(card.left + OCG_UIS(40), sy, card.right - OCG_UIS(140), sy + OCG_UIS(20)), OCG_COL_MUTED);
        if (ocg_bars_rec() && st.has_audio && (ocg_bars_rec_phase() == OCG_REC_PREVIEW || ocg_bars_rec_phase() == OCG_REC_RECORDING)) {
            ocg_rectf meter = ocg_draw_rf(card.right - OCG_UIS(120), sy + OCG_UIS(5), card.right - OCG_UIS(20), sy + OCG_UIS(13));
            ocg_draw_fill_round(rt, meter, OCG_UIS(4), OCG_COL_INPUT);
            float lv = (float)st.level / 32767.0f; if (lv > 1) lv = 1;
            if (lv > 0.01f)
                ocg_draw_fill_round(rt, ocg_draw_rf(meter.left, meter.top, meter.left + (meter.right - meter.left) * lv, meter.bottom),
                           OCG_UIS(4), OCG_COL_ONLINE);
        }

        /* Buttons, right to left, primary rightmost. */
        float by = card.bottom - OCG_UIS(16) - bh, bx = card.right - OCG_UIS(20);
        #define VM_RBTN(label, cmd, primary, danger) do { \
            float w_ = ocg_draw_btn_width(label); ocg_rectf r_ = ocg_draw_rf(bx - w_, by, bx, by + bh); \
            vm_btn(rt, r_, label, cmd, primary, danger); bx = r_.left - 10; } while (0)
        switch (ocg_bars_rec_phase()) {
        case OCG_REC_PREVIEW:   VM_RBTN("Record", OCG_VMC_RECORD, 1, 0); VM_RBTN("Cancel", OCG_VMC_CLOSE, 0, 0); break;
        case OCG_REC_COUNTDOWN: VM_RBTN("Cancel countdown", OCG_VMC_STOP, 0, 0); break;
        case OCG_REC_RECORDING: VM_RBTN("Stop", OCG_VMC_STOP, 1, 0); break;
        case OCG_REC_FINISHING: break;
        case OCG_REC_REVIEW:
            VM_RBTN("Send", OCG_VMC_SEND, 1, 0);
            VM_RBTN("Retake", OCG_VMC_RETAKE, 0, 0);
            {
                ocv_player_status rps; memset(&rps, 0, sizeof rps);
                if (g_vplayer) ocv_player_status_get(g_vplayer, &rps);
                VM_RBTN(rps.state == OCV_PLAYER_PLAYING ? "Pause" : "Play", OCG_VMC_PLAYPAUSE, 0, 0);
            }
            VM_RBTN("Discard", OCG_VMC_DISCARD, 0, 1);
            break;
        case OCG_REC_ERROR:
            if ((g_rec_err == OCV_REC_CAMERA_DENIED || g_rec_err == OCV_REC_MIC_DENIED) && ocg_plat_has_privacy_settings())
                VM_RBTN("Open privacy settings", OCG_VMC_PRIVACY, 1, 0);
            VM_RBTN("Close", OCG_VMC_CLOSE, 0, 0);
            break;
        }
        #undef VM_RBTN
        if (ocg_bars_rec_phase() == OCG_REC_PREVIEW || ocg_bars_rec_phase() == OCG_REC_ERROR) {
            /* Device dropdowns, left: the device in use, and a chevron. */
            float lx = card.left + OCG_UIS(20);
            {
                float qw = OCG_UIS(84);
                ocg_rectf f = ocg_draw_rf(lx, by, lx + qw, by + bh);
                int hot = ocg_draw_in_rect(f, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
                int open = ocg_ui_menu() == OCG_MENU_SECTION && ocg_menu_x() == f.left;
                ocg_draw_fill_round(rt, f, OCG_R_CONTROL, hot || open ? OCG_COL_HOVER : OCG_COL_INPUT);
                ocg_draw_stroke_round(rt, f, OCG_R_CONTROL, open ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
                char ql[16]; snprintf(ql, sizeof ql, "%dp", g_vm_quality);
                ocg_draw_text(rt, ql, ocg_draw_ui(), ocg_draw_rf(f.left + OCG_UIS(10), f.top + (bh - OCG_UIS(20)) / 2,
                                           f.right - OCG_UIS(24), f.top + (bh + OCG_UIS(20)) / 2), OCG_COL_TEXT);
                ocg_draw_text(rt, "\xE2\x96\xBE", ocg_draw_ui(), ocg_draw_rf(f.right - OCG_UIS(22), f.top + (bh - OCG_UIS(20)) / 2,
                                                         f.right - OCG_UIS(6), f.top + (bh + OCG_UIS(20)) / 2), OCG_COL_MUTED);
                if (g_n_vm_btns < OCG_VM_MAX_BTNS) {
                    g_vm_btns[g_n_vm_btns].r = f;
                    g_vm_btns[g_n_vm_btns].cmd = OCG_VMC_QUALITY;
                    snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "Quality: %s", ql);
                    g_n_vm_btns++;
                }
                lx += qw + 10;
            }
            float room = (bx - lx) / 2 - 10;
            for (int k = 0; k < 2; k++) {
                int cam = k == 0, n = cam ? g_vm_ncams : ocg_composer_vm_nmics;
                if (n <= 0 || room <= OCG_UIS(80)) continue;
                ocg_rectf f = ocg_draw_rf(lx, by, lx + room, by + bh);
                int hot = ocg_draw_in_rect(f, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
                int open = ocg_ui_menu() == OCG_MENU_SECTION && ocg_menu_x() == f.left;
                ocg_draw_fill_round(rt, f, OCG_R_CONTROL, hot || open ? OCG_COL_HOVER : OCG_COL_INPUT);
                ocg_draw_stroke_round(rt, f, OCG_R_CONTROL, open ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
                const char *name = cam ? (vm_source() && g_vm_nocam ? "No camera" : g_vm_cams[g_vm_cam].name)
                                       : ocg_composer_vm_mics[ocg_composer_vm_mic].name;
                ocg_draw_text(rt, name, ocg_draw_ui(), ocg_draw_rf(f.left + OCG_UIS(10), f.top + (bh - OCG_UIS(20)) / 2,
                                             f.right - OCG_UIS(30), f.top + (bh + OCG_UIS(20)) / 2), OCG_COL_TEXT);
                ocg_draw_text(rt, "\xE2\x96\xBE", ocg_draw_ui(), ocg_draw_rf(f.right - OCG_UIS(22), f.top + (bh - OCG_UIS(20)) / 2,
                                                         f.right - OCG_UIS(6), f.top + (bh + OCG_UIS(20)) / 2), OCG_COL_MUTED);
                if (g_n_vm_btns < OCG_VM_MAX_BTNS) {
                    g_vm_btns[g_n_vm_btns].r = f;
                    g_vm_btns[g_n_vm_btns].cmd = cam ? OCG_VMC_CAMERA : OCG_VMC_MIC;
                    snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "%s: %s",
                             cam ? "Camera" : "Microphone", name);
                    g_n_vm_btns++;
                }
                lx += room + 10;
            }
            /* What to record, the camera box's corner, and the computer's sound. */
            if (orow > 0) {
                float oy = by - bh - OCG_UIS(10), ox = card.left + OCG_UIS(20);
                const ocv_capture_device *src = vm_source();
                char sl[200];
                snprintf(sl, sizeof sl, "Record: %s%s", src ? (src->kind == OCV_SOURCE_WINDOW ? "window \xE2\x80\x94 " : "")
                                                            : "Camera", src ? src->name : "");
                float sw = (card.right - card.left - OCG_UIS(40)) * 0.5f;
                struct { ocg_rectf r; const char *label; int cmd, drop, on; } o[3];
                int no = 0;
                o[no].r = ocg_draw_rf(ox, oy, ox + sw, oy + bh); o[no].label = sl; o[no].cmd = OCG_VMC_SOURCE; o[no].drop = 1; o[no].on = 0; no++;
                ox += sw + 10;
                if (src) {
                    static const char *CORNER[4] = { "Box: bottom right", "Box: bottom left", "Box: top right", "Box: top left" };
                    if (g_vm_ncams > 0 && !g_vm_nocam) {
                        float cwid = OCG_UIS(150);
                        o[no].r = ocg_draw_rf(ox, oy, ox + cwid, oy + bh); o[no].label = CORNER[g_vm_corner & 3];
                        o[no].cmd = OCG_VMC_CORNER; o[no].drop = 1; o[no].on = 0; no++;
                        ox += cwid + 10;
                    }
                    float tw = card.right - OCG_UIS(20) - ox;
                    if (tw > OCG_UIS(120)) {
                        o[no].r = ocg_draw_rf(ox, oy, ox + tw, oy + bh); o[no].label = "Computer sound";
                        o[no].cmd = OCG_VMC_SOUND; o[no].drop = 0; o[no].on = g_vm_sound; no++;
                    }
                }
                for (int i = 0; i < no; i++) {
                    ocg_rectf f = o[i].r;
                    int hot = ocg_draw_in_rect(f, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
                    int open = ocg_ui_menu() == OCG_MENU_SECTION && ocg_menu_x() == f.left;
                    ocg_draw_fill_round(rt, f, OCG_R_CONTROL, hot || open ? OCG_COL_HOVER : OCG_COL_INPUT);
                    ocg_draw_stroke_round(rt, f, OCG_R_CONTROL, open ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
                    float tx = f.left + OCG_UIS(10);
                    if (!o[i].drop) {           /* a checkbox */
                        ocg_rectf b = ocg_draw_rf(tx, f.top + (bh - OCG_UIS(14)) / 2, tx + OCG_UIS(14), f.top + (bh + OCG_UIS(14)) / 2);
                        if (o[i].on) ocg_draw_fill_round(rt, b, OCG_UIS(3), OCG_COL_ACCENT);
                        ocg_draw_stroke_round(rt, b, OCG_UIS(3), o[i].on ? OCG_COL_ACCENT : OCG_COL_MUTED, 1.2f);
                        if (o[i].on) {
                            ocg_gfx_line(rt, b.left + OCG_UIS(3), b.top + OCG_UIS(7), b.left + OCG_UIS(6), b.top + OCG_UIS(10), 1.6f, OCG_COL_ON_ACCENT, 1.0f);
                            ocg_gfx_line(rt, b.left + OCG_UIS(6), b.top + OCG_UIS(10), b.right - OCG_UIS(3), b.top + OCG_UIS(4), 1.6f, OCG_COL_ON_ACCENT, 1.0f);
                        }
                        tx = b.right + OCG_UIS(8);
                    }
                    ocg_draw_text(rt, o[i].label, ocg_draw_ui(), ocg_draw_rf(tx, f.top + (bh - OCG_UIS(20)) / 2,
                                                       f.right - (o[i].drop ? OCG_UIS(30) : OCG_UIS(8)), f.top + (bh + OCG_UIS(20)) / 2),
                              OCG_COL_TEXT);
                    if (o[i].drop)
                        ocg_draw_text(rt, "\xE2\x96\xBE", ocg_draw_ui(), ocg_draw_rf(f.right - OCG_UIS(22), f.top + (bh - OCG_UIS(20)) / 2,
                                                                 f.right - OCG_UIS(6), f.top + (bh + OCG_UIS(20)) / 2), OCG_COL_MUTED);
                    if (g_n_vm_btns < OCG_VM_MAX_BTNS) {
                        g_vm_btns[g_n_vm_btns].r = f;
                        g_vm_btns[g_n_vm_btns].cmd = o[i].cmd;
                        if (o[i].drop) snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "%s", o[i].label);
                        else snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "Computer sound, %s",
                                      o[i].on ? "on" : "off");
                        g_n_vm_btns++;
                    }
                }
            }
        }
        return;
    }

    /* The player. */
    float bar = OCG_UIS(52);
    ocg_rectf vbox = ocg_draw_rf(OCG_UIS(40), OCG_UIS(48), W - OCG_UIS(40), H - bar - OCG_UIS(16));
    g_vm_close_rect = ocg_draw_rf(W - OCG_UIS(48), OCG_UIS(10), W - OCG_UIS(16), OCG_UIS(40));
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "\xC3\x97", ocg_draw_display(), g_vm_close_rect, 0xFFFFFF);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
    if (g_vplay_loading) {
        uint64_t done = 0, total = 0;
        if (m && m->xfer_tag == g_vplay_aid) { done = m->xfer_done; total = m->xfer_total; }
        char msg[64];
        if (total) snprintf(msg, sizeof msg, "Loading video\xE2\x80\xA6 %u%%", (unsigned)(done * 100 / total));
        else       snprintf(msg, sizeof msg, "Loading video\xE2\x80\xA6");
        vm_draw_video(rt, vbox, msg);
        if (total) {
            float cx = (vbox.left + vbox.right) / 2, cy = (vbox.top + vbox.bottom) / 2 + OCG_UIS(30);
            ocg_rectf track = ocg_draw_rf(cx - OCG_UIS(120), cy, cx + OCG_UIS(120), cy + OCG_UIS(6));
            ocg_draw_fill_round(rt, track, OCG_UIS(3), 0x404040);
            ocg_draw_fill_round(rt, ocg_draw_rf(track.left, track.top, track.left + (track.right - track.left) * (float)done / (float)total,
                              track.bottom), OCG_UIS(3), OCG_COL_ACCENT);
        }
        return;
    }
    vm_draw_video(rt, vbox, g_vplayer ? NULL : "This video could not be played");
    if (!g_vplayer) return;
    ocv_player_status ps; ocv_player_status_get(g_vplayer, &ps);
    ocg_rectf bb = ocg_draw_rf(vbox.left, H - bar - OCG_UIS(8), vbox.right, H - OCG_UIS(8));
    float ix = bb.left, icy = (bb.top + bb.bottom) / 2, isz = OCG_UIS(28);
    ocg_rectf playr = ocg_draw_rf(ix, icy - isz / 2, ix + isz, icy + isz / 2);
    ocg_draw_lucide(rt, ps.state == OCV_PLAYER_PLAYING ? OCP_ICON_PAUSE : OCP_ICON_PLAY,
                ocg_draw_rf(playr.left + 4, playr.top + 4, playr.right - 4, playr.bottom - 4), 0xFFFFFF);
    if (g_n_vm_btns < OCG_VM_MAX_BTNS) { g_vm_btns[g_n_vm_btns].r = playr; g_vm_btns[g_n_vm_btns].cmd = OCG_VMC_PLAYPAUSE;
        snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "%s", ps.state == OCV_PLAYER_PLAYING ? "Pause" : "Play");
        g_n_vm_btns++; }
    ocg_rectf dlr = ocg_draw_rf(bb.right - isz, icy - isz / 2, bb.right, icy + isz / 2);
    /* Save compatible copy (ARCH-135): beside Download, only when the daemon
     * exports and this is a posted video message, not a take under review. */
    int can_export = g_vplay_aid && ocg_ui_model() && oca_model_export_available(ocg_ui_model());
    ocg_rectf exr = ocg_draw_rf(dlr.left - OCG_UIS(8) - isz, dlr.top, dlr.left - OCG_UIS(8), dlr.bottom);
    ocg_rectf mur = can_export ? ocg_draw_rf(exr.left - OCG_UIS(8) - isz, dlr.top, exr.left - OCG_UIS(8), dlr.bottom)
                           : ocg_draw_rf(dlr.left - OCG_UIS(8) - isz, dlr.top, dlr.left - OCG_UIS(8), dlr.bottom);
    ocg_draw_lucide(rt, OCP_ICON_DOWNLOAD, ocg_draw_rf(dlr.left + 4, dlr.top + 4, dlr.right - 4, dlr.bottom - 4), 0xFFFFFF);
    if (can_export) {
        ocg_draw_lucide(rt, OCP_ICON_FILE, ocg_draw_rf(exr.left + 4, exr.top + 4, exr.right - 4, exr.bottom - 4), 0xFFFFFF);
        if (g_n_vm_btns < OCG_VM_MAX_BTNS) {
            g_vm_btns[g_n_vm_btns].r = exr; g_vm_btns[g_n_vm_btns].cmd = OCG_VMC_EXPORT;
            snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "Save compatible copy");
            g_n_vm_btns++;
        }
    }
    ocg_draw_lucide(rt, g_vm_muted ? OCP_ICON_MUTE : OCP_ICON_VOLUME, ocg_draw_rf(mur.left + 4, mur.top + 4, mur.right - 4, mur.bottom - 4), 0xFFFFFF);
    if (g_n_vm_btns + 1 < OCG_VM_MAX_BTNS) {
        g_vm_btns[g_n_vm_btns].r = mur; g_vm_btns[g_n_vm_btns].cmd = OCG_VMC_MUTE;
        snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "%s", g_vm_muted ? "Unmute" : "Mute");
        g_n_vm_btns++;
        g_vm_btns[g_n_vm_btns].r = dlr; g_vm_btns[g_n_vm_btns].cmd = OCG_VMC_DOWNLOAD;
        snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "Download");
        g_n_vm_btns++;
    }
    /* Captions (VIDEO-MESSAGES.md §10b): the transcript's line at this moment,
     * over the bottom of the picture, and CC beside the volume to turn them
     * off and on. */
    if (g_vplay_tid) {
        ocg_rectf ccr = ocg_draw_rf(mur.left - OCG_UIS(8) - isz, dlr.top, mur.left - OCG_UIS(8), dlr.bottom);
        int on = vm_captions_on();
        if (on) ocg_draw_fill_round(rt, ccr, OCG_UIS(4), 0x606060);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "CC", ocg_draw_meta(), ocg_draw_rf(ccr.left, icy - OCG_UIS(9), ccr.right, icy + OCG_UIS(11)), on ? 0xFFFFFF : 0x909090);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        if (g_n_vm_btns < OCG_VM_MAX_BTNS) {
            g_vm_btns[g_n_vm_btns].r = ccr; g_vm_btns[g_n_vm_btns].cmd = OCG_VMC_CAPTIONS;
            snprintf(g_vm_btns[g_n_vm_btns].label, sizeof g_vm_btns[0].label, "Captions: %s", on ? "on" : "off");
            g_n_vm_btns++;
        }
        mur = ccr;                                   /* the time sits left of it */
        size_t tl = 0;
        const char *tt = on ? ocg_msgtext_snip_text(g_vplay_tid, &tl) : NULL;
        if (on && !tt) ocg_msgtext_snip_want(g_vplay_tid);   /* one fetch at a time: asked again until it comes */
        oca_tline lines[256];
        size_t nl = tt ? oca_transcript_parse(tt, tl, lines, 256) : 0;
        int at = nl ? oca_transcript_line_at(lines, nl, ps.position_ms) : -1;
        if (at >= 0) {
            char cap[512];
            snprintf(cap, sizeof cap, "%.*s", (int)(lines[at].len < 500 ? lines[at].len : 500), lines[at].text);
            float cw = ocg_draw_text_width(cap, ocg_draw_ui()) + OCG_UIS(24), maxw = (vbox.right - vbox.left) * 0.8f;
            if (cw > maxw) cw = maxw;
            float cx = (vbox.left + vbox.right) / 2;
            ocg_rectf cb = ocg_draw_rf(cx - cw / 2, vbox.bottom - OCG_UIS(36), cx + cw / 2, vbox.bottom - OCG_UIS(4));
            ocg_draw_fill_round_a(rt, cb, OCG_UIS(4), 0x000000, 0.72f);
            ocg_draw_ui()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, cap, ocg_draw_ui(), ocg_draw_rf(cb.left + OCG_UIS(8), cb.top + OCG_UIS(6), cb.right - OCG_UIS(8), cb.bottom - OCG_UIS(6)), 0xFFFFFF);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            ocg_draw_control("player.caption", cap, cb);
        }
    }
    char p[16], d[16], t[40];
    oca_model_format_duration(ps.position_ms, p, sizeof p);
    oca_model_format_duration(ps.duration_ms, d, sizeof d);
    if (g_vm_muted) snprintf(t, sizeof t, "%s / %s", p, d);
    else snprintf(t, sizeof t, "%s / %s  \xC2\xB7 %d%%", p, d, (int)(g_vm_volume * 100 + 0.5f));
    float tw = OCG_UIS(150);
    ocg_draw_text(rt, t, ocg_draw_meta(), ocg_draw_rf(mur.left - OCG_UIS(8) - tw, icy - OCG_UIS(9), mur.left - OCG_UIS(8), icy + OCG_UIS(11)), 0xE0E0E0);
    g_vm_seek = ocg_draw_rf(playr.right + OCG_UIS(12), icy - OCG_UIS(8), mur.left - OCG_UIS(16) - tw, icy + OCG_UIS(8));
    ocg_rectf track = ocg_draw_rf(g_vm_seek.left, icy - OCG_UIS(2), g_vm_seek.right, icy + OCG_UIS(2));
    ocg_draw_fill_round(rt, track, OCG_UIS(2), 0x505050);
    float frac = ps.duration_ms ? (float)ps.position_ms / (float)ps.duration_ms : 0.0f;
    if (frac > 1) frac = 1;
    float kx = track.left + (track.right - track.left) * frac;
    ocg_draw_fill_round(rt, ocg_draw_rf(track.left, track.top, kx, track.bottom), OCG_UIS(2), OCG_COL_ACCENT);
    ocg_gfx_ellipse(rt, kx, icy, OCG_UIS(6), OCG_UIS(6), 0xFFFFFF, 1.0f);
}

int ocg_composer_vm_click(ocg_window *hwnd, int x, int y) {
    if (!OCG_VM_UP()) return 0;
    if (ocg_ui_menu()) {                       /* a device dropdown is open over the card */
        for (int i = 0; i < ocg_menu_n_mirows(); i++)
            if ((float)y >= ocg_menu_mirows()[i].top && (float)y < ocg_menu_mirows()[i].bot &&
                (float)x >= ocg_menu_x() && (float)x < ocg_menu_x() + ocg_menu_w()) {
                int cmd = ocg_menu_mirows()[i].cmd;
                ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
                if (cmd > 0) ocg_ui_command(hwnd, cmd);
                return 1;
            }
        ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
        return 1;
    }
    if (ocg_draw_in_rect(g_vm_close_rect, x, y)) { ocg_composer_vm_command(hwnd, OCG_VMC_CLOSE); return 1; }
    for (int i = 0; i < g_n_vm_btns; i++)
        if (ocg_draw_in_rect(g_vm_btns[i].r, x, y)) { ocg_composer_vm_command(hwnd, g_vm_btns[i].cmd); return 1; }
    if (g_vplayer && ocg_draw_in_rect(g_vm_seek, x, y) && g_vm_seek.right > g_vm_seek.left) {
        ocv_player_status ps; ocv_player_status_get(g_vplayer, &ps);
        float frac = ((float)x - g_vm_seek.left) / (g_vm_seek.right - g_vm_seek.left);
        ocv_player_seek(g_vplayer, (uint32_t)(frac * (float)ps.duration_ms));
        ocg_ui_invalidate();
        return 1;
    }
    return 1;
}

int ocg_composer_vm_key(ocg_window *hwnd, int wp) {
    if (!OCG_VM_UP()) return 0;
    if (ocg_ui_menu()) { if (wp == OCG_KEY_ESCAPE) { ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1); } return 1; }
    if (wp == OCG_KEY_ESCAPE) { ocg_composer_vm_command(hwnd, ocg_bars_rec_phase() == OCG_REC_RECORDING ? OCG_VMC_STOP : OCG_VMC_CLOSE); return 1; }
    if (g_vplayer) {
        ocv_player_status ps; ocv_player_status_get(g_vplayer, &ps);
        if (wp == OCG_KEY_SPACE) { ocg_composer_vm_command(hwnd, OCG_VMC_PLAYPAUSE); return 1; }
        if (wp == 'M')      { ocg_composer_vm_command(hwnd, OCG_VMC_MUTE); return 1; }
        if (wp == OCG_KEY_LEFT)  { ocv_player_seek(g_vplayer, ps.position_ms > 5000 ? ps.position_ms - 5000 : 0); return 1; }
        if (wp == OCG_KEY_RIGHT) { ocv_player_seek(g_vplayer, ps.position_ms + 5000); return 1; }
        if (wp == OCG_KEY_UP || wp == OCG_KEY_DOWN) {
            g_vm_volume += wp == OCG_KEY_UP ? 0.1f : -0.1f;
            if (g_vm_volume < 0) g_vm_volume = 0;
            if (g_vm_volume > 1) g_vm_volume = 1;
            g_vm_muted = 0;
            ocv_player_volume(g_vplayer, g_vm_volume);
            return 1;
        }
    }
    if (ocg_ui_vm() == OCG_VM_REC && wp == OCG_KEY_RETURN) {
        if (ocg_bars_rec_phase() == OCG_REC_PREVIEW)   { ocg_composer_vm_command(hwnd, OCG_VMC_RECORD); return 1; }
        if (ocg_bars_rec_phase() == OCG_REC_RECORDING) { ocg_composer_vm_command(hwnd, OCG_VMC_STOP); return 1; }
        if (ocg_bars_rec_phase() == OCG_REC_REVIEW)    { ocg_composer_vm_command(hwnd, OCG_VMC_SEND); return 1; }
    }
    return 1;                                  /* nothing behind the overlay takes keys */
}

void ocg_composer_export_video(ocg_window *hwnd, uint64_t attachment_id, const char *filename) {
    if (!ocg_ui_client() || !attachment_id) return;
    char name[160], path[1024];
    oca_export_copy_name(filename, name, sizeof name);
    if (!ocg_plat_pick_save(hwnd->sdl, name, path, sizeof path)) return;
    oca_client_export(ocg_ui_client(), attachment_id, path);
    for (int i = 0; i < 8; i++)
        if (!ocg_draw_dl()[i].tag) {
            ocg_draw_dl()[i].tag = OCA_EXPORT_TAG(attachment_id);
            snprintf(ocg_draw_dl()[i].path, sizeof ocg_draw_dl()[i].path, "%s", path);
            break;
        }
    ocg_feedback_confirm("Making a compatible copy…");
}

/* This component's state, as the other components reach it. */
ocv_capture_device *ocg_composer_vm_screens(void) { return g_vm_screens; }
int ocg_composer_vm_nscreens(void) { return g_vm_nscreens; }
char *ocg_composer_vm_src(void) { return g_vm_src; }
int ocg_composer_vm_corner(void) { return g_vm_corner; }
void ocg_composer_vm_corner_set(int v) { g_vm_corner = v; }
int ocg_composer_vm_nocam(void) { return g_vm_nocam; }
void ocg_composer_vm_nocam_set(int v) { g_vm_nocam = v; }
int ocg_composer_vm_quality(void) { return g_vm_quality; }
void ocg_composer_vm_quality_set(int v) { g_vm_quality = v; }
ocg_rectf ocg_composer_vm_close_rect(void) { return g_vm_close_rect; }
ocg_vm_btns *ocg_composer_vm_btns(void) { return g_vm_btns; }
int ocg_composer_n_vm_btns(void) { return g_n_vm_btns; }
