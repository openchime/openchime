/* Preferences: the page and its rows, notification preferences and the
 * schedule, appearance and theme, AI connections, and the sidebar's options. */

#include "ocg/feedback.h"
#include "ocg/prefs.h"
#include "oca/smartpunct.h"   /* oca_smart_punct_setting_on */
#include "ocg/activity.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/platform.h"
#include "ocg/reactions.h"
#include "ocg/ui.h"

#define EMOTICONS_SETTING_KEY "compose.emoticons"
/* The preferred microphone and speaker: "<hash of the id>|<name>". */
#define PREF_MIC_SETTING_KEY "audio.pref_mic"
#define PREF_SPK_SETTING_KEY "audio.pref_spk"
#define SPELL_SETTING_KEY     "spell"
#define SMART_PUNCT_SETTING_KEY "smart_punct"
#define SHORT_LINKS_SETTING_KEY "short_links"
#define READ_MODE_SETTING_KEY "read_mode"
#define CONFIRM_ALL_SETTING_KEY "confirm_mark_all"
#define STATUS_CALL_SETTING_KEY "status_in_call"
#define AWAY_IDLE_SETTING_KEY "away_idle_min"
#define EMOJI_TEXT_SETTING_KEY "emoji_text"

#define local_utc_offset_min() ocs_utc_offset_min()

/* A label narrower than this is not worth drawing beside the chips — below it,
 * with the full width of the card, is more readable than four ellipsised
 * characters. */
#define NOTIFY_LABEL_MIN OCG_UIS(96.0f)

/* System's "Preferred microphone" and "Preferred speaker". */
enum { PREF_ROW_PREF_MIC = 190, PREF_ROW_PREF_SPK = 191 };
/* System's "Blur my background" in calls (REQ-428, CALLS.md §7.9). */
enum { PREF_ROW_CALL_BLUR = 192 };
static uint32_t g_pref_dev_h[2];          /* [1] microphone, [0] speaker; 0 = none */
static char     g_pref_dev_name[2][256];
static ocv_audio_device g_pref_devs[2][4];   /* the rows' choices, as last drawn */
static int      g_pref_ndevs[2];
/* Messages' Smart punctuation and Show long links shortened. */
enum { PREF_ROW_SMART_PUNCT = 140, PREF_ROW_SHORT_LINKS };
/* Messages' "When I open a conversation" and "Ask before marking everything read". */
enum { PREF_ROW_READ_MODE = 150, PREF_ROW_CONFIRM_ALL };

static int g_pref_read_mode;      /* 1: leave what has not been on screen unread */
static int g_pref_confirm_all;    /* 1: Mark all read asks first */

/* Notifications' "Show 'In a call' as my status". */
enum { PREF_ROW_STATUS_CALL = 160 };

static int g_pref_status_call = 1;   /* on unless turned off */

/* Notifications' "Set me away when I'm idle for". */
enum { PREF_ROW_AWAY_IDLE = 170 };
static const unsigned AWAY_MINS[4] = { 0, 5, 10, 30 };
static int g_pref_away_idle = 2;     /* an index into AWAY_MINS: 10 minutes */

/* Notifications' email (REQ-367): the server keeps it, not the settings. What is
 * chosen here is held until Save; until something is, the page shows what the
 * server last said. */
enum { PREF_ROW_EMAIL_MENTIONS = 500, PREF_ROW_EMAIL_DIGEST, PREF_ROW_EMAIL_TIME, PREF_ROW_EMAIL_SIGNIN, PREF_ROW_EMAIL_MINE, PREF_ROW_EMAIL_FROM };
static const uint16_t EMAIL_DELAY[5] = { 0, 10, 30, 60, 240 };
static const uint8_t  EMAIL_DAYS[4]  = { 0, 0x3E, 0x7F, 0x02 };   /* off, weekdays, every day, Mondays */
static const uint16_t EMAIL_TIME[4]  = { 7 * 60, 8 * 60, 12 * 60, 17 * 60 };
static ocw_email_prefs g_email_pref;
static int g_email_chosen;

static const ocw_email_prefs *email_prefs(void) {
    static const ocw_email_prefs NONE;
    const oca_model *m = ocg_ui_model();
    return g_email_chosen ? &g_email_pref : m ? &m->email : &NONE;
}

static void email_choose(int row, int v) {
    if (!g_email_chosen) { g_email_pref = *email_prefs(); g_email_chosen = 1; }
    ocw_email_prefs *p = &g_email_pref;
    if (row == PREF_ROW_EMAIL_MENTIONS && v >= 0 && v < 5) {
        p->mentions = v > 0;
        if (v) p->delay_min = EMAIL_DELAY[v];
    } else if (row == PREF_ROW_EMAIL_DIGEST && v >= 0 && v < 4) {
        p->digest = v > 0;
        if (v) p->digest_days = EMAIL_DAYS[v];
    } else if (row == PREF_ROW_EMAIL_TIME && v >= 0 && v < 4) p->digest_min = EMAIL_TIME[v];
    else if (row == PREF_ROW_EMAIL_SIGNIN) p->new_signin = v != 0;
}

/* Appearance's "Show emoji as text". */
enum { PREF_ROW_EMOJI_TEXT = 180 };

enum { PREF_ROW_DELIVER = 90, PREF_ROW_SNDMUTE = 91,
       PREF_ROW_CLOSE = 92, PREF_ROW_MINTRAY = 93, PREF_ROW_STARTUP = 94 };

/* THE SYSTEM'S OWN SOUNDS, named rather than shipped (REQ-138). The system has
 * notification sounds a person has already chosen how to hear, and both
 * surfaces ask for one by name -- a notification by its event, the app's own
 * window and the call ring through the platform's player -- so nothing is
 * bundled, and a person who quietened their system is followed. The names are
 * the system's own events, so "a message" and "a mention" differ the way the
 * system already tells them apart. Per event, because a cue is only useful if
 * it distinguishes. Owned here, with the choices, since Preferences is where
 * they are chosen; the notifications and the call ring read them. */
static const struct { const char *label, *alias; } g_sound[OCG_SNDV_COUNT] = {
    { "Default",  "Notification.Default"  },
    { "Message",  "Notification.IM"       },
    { "Mail",     "Notification.Mail"     },
    { "Reminder", "Notification.Reminder" },
    { "Silent",   NULL                    },
};
static const char *const g_sound_labels[OCG_SNDV_COUNT] = { "Default", "Message", "Mail", "Reminder", "Silent" };
static const int g_snd_default[OCG_OCSND_COUNT] = { OCG_SNDV_IM, OCG_SNDV_REMINDER, OCG_SNDV_MAIL, OCG_SNDV_DEFAULT };
static int g_snd_choice[OCG_OCSND_COUNT] = { OCG_SNDV_IM, OCG_SNDV_REMINDER, OCG_SNDV_MAIL, OCG_SNDV_DEFAULT };
static ocg_rectf g_snd_play[OCG_OCSND_COUNT];   /* each sound row's Play, where drawn */

int        *ocg_prefs_snd_choice(void) { return g_snd_choice; }
const char *ocg_prefs_sound_label(int v) { return v >= 0 && v < OCG_SNDV_COUNT ? g_sound[v].label : ""; }
const char *ocg_prefs_sound_alias(int v) { return v >= 0 && v < OCG_SNDV_COUNT ? g_sound[v].alias : NULL; }
int ocg_prefs_snd_play_click(float x, float y) {
    for (int i = 0; i < OCG_OCSND_COUNT; i++)
        if (ocg_draw_in_rect(g_snd_play[i], x, y)) {
            /* The choice as it stands, muted or not: asked for, so heard. Silent
             * plays nothing. */
            const char *alias = ocg_prefs_sound_alias(g_snd_choice[i]);
            if (alias) ocg_plat_sound(alias);
            return 1;
        }
    return 0;
}

int         ocg_prefs_snd_default(int event) { return event >= 0 && event < OCG_OCSND_COUNT ? g_snd_default[event] : OCG_SNDV_DEFAULT; }

/* A sound per event (REQ-138), one row each, in OCG_OCSND_* order: the row
 * less PREF_ROW_SND_FIRST is the event. */
enum { PREF_ROW_SND_FIRST = 95, PREF_ROW_SND_MESSAGE = PREF_ROW_SND_FIRST, PREF_ROW_SND_PRIORITY,
       PREF_ROW_SND_DM, PREF_ROW_SND_CALL };

enum { PREF_ROW_THEME = 0, PREF_ROW_TIME, PREF_ROW_MEMBERS, PREF_ROW_DAYSEP,
       PREF_ROW_NOTIFY, PREF_ROW_QUICK, PREF_ROW_ACCENT, PREF_ROW_TEXTSIZE,
       PREF_ROW_DENSITY, PREF_ROW_RESET,
       PREF_ROW_EDITOR, PREF_ROW_FLASH, PREF_ROW_TOASTPOS, PREF_ROW_EMOTICONS,
       PREF_ROW_ENTER, PREF_ROW_FONT, PREF_ROW_SPELL };

/* Accessibility's rows: what each message says to a screen reader. */
enum { PREF_ROW_SAY_SENDER = 120, PREF_ROW_SAY_TIME, PREF_ROW_SAY_REACTIONS,
       PREF_ROW_SAY_REPLIES, PREF_ROW_SAY_ORDER, PREF_ROW_ANNOUNCE_NEW };

/* Appearance's Reduce motion (REQ-269): a number of its own, so the rows
 * above keep theirs. */
enum { PREF_ROW_MOTION = 130 };

/* ...and High contrast (REQ-262), beside it. */
enum { PREF_ROW_CONTRAST = 131 };

/* ...and Accessibility's reminder to describe an image before it is sent. */
enum { PREF_ROW_ALT_REMIND = 176 };

/* Each row's name in its choices' automation ids, `prefs.<name>.<value>`
 * (REQ-290). Fixed here rather than derived from the label, so rewording a row
 * or re-laying its chips out cannot move an id. */
typedef struct { int row; const char *aid; } pref_row_aids;

/* Preferences: everything pref_row() can change, plus the quick reactions. Theme
 * is applied live while the sheet is open — it is its own preview, and you cannot
 * judge a theme from a label — but it reverts with the rest on Cancel. */
typedef struct {
    int theme, time24, members, daysep, notify;
    int accent, textsize, density, font;
    unsigned dpi;
    char quick[160];
    int  richtext;
    int  enter_newline;
    int  emoticons;
    int  spell;
    int  smart_punct, short_links;
    int  read_mode, confirm_all;
    int  status_call;
    int  away_idle;
    int  emoji_text;
    int  flash;
    int  toastpos;
    oca_spoken_opts spoken;
    int  announce_new;
    int  alt_remind;
    int  motion;
    int  contrast;
    oca_rail_opts rail;       /* the Navigation group (rail_opts_*) */
    int  snd[OCG_OCSND_COUNT];   /* the sound per event (REQ-138) */
    int  call_blur;
} prefs_snap;

static void scheme_set(int scheme);
static void startup_set(int on);
static int spoken_pref_set(int row, int v);

/* The option list to offer for a stored zone: the standard set, plus that zone
 * appended when it is not among them.
 *
 * Without the append, a value this build does not list would resolve to index 0
 * — "Not set" — and the next Save would SILENTLY CLEAR a timezone the user
 * never touched. `users.timezone` holds free text and the ocg_field it replaced was
 * a text box, so zones outside this list demonstrably exist. Offering the
 * stored value back is what makes opening the screen a safe act: a select can
 * only write one of its own options, so its options have to include whatever it
 * was given. */
static char g_tz_opts[2048];

/* The voices this daemon offers, as a select's "a|b|c" (REQ-292, ARCH-111).
 * Index 0 is "Automatic", which is the daemon choosing one and is what an empty
 * voice means; the rest are the labels people pick from. */
static char g_voice_opts[512];

static int g_pref_members   = 1;   /* members pane shown by default */

static oca_spoken_opts g_pref_spoken = { 1, 1, 0, 0, 0 };   /* oca_spoken_defaults() */

static int g_pref_announce_new = 1;

static int g_read;

static int g_save_held;

static int g_win_x = -1;

static int g_win_y;

static int g_win_w;

static int g_win_h;

static int g_win_max;

static ocg_pref_hits g_pref_hits[96];   /* every chip on the busiest page, Notifications, with room */

static int g_n_pref_hits;

static ocg_rectf g_quick_tile[6];

static ocg_rectf g_quick_clear[6];

static int g_pref_toastpos = OCG_TOASTPOS_BOTTOM_CENTRE;

static int   g_pref_density = 1;       /* 0 compact, 1 cozy */

/* ---- AI clients (docs/details/AUTH.md §8.13) -----------------------------------
 * A person's own, in Preferences (reached too from the profile menu): each with
 * Revoke, and Approve an AI client -- the code its page shows, then what is
 * asking and where it returns, a lifetime and Approve or Decline. Everyone's,
 * each with Revoke, is Admin's tab, an owner's or admin's. */
static uint32_t g_cn_life = 30;   /* the lifetime chosen, in days; 0 never */

static uint64_t        g_calls_seen_ms;     /* missed calls before this are seen (prefs b:) */

static int g_selfview;

static int             g_call_captions;     /* a transcribed call's captions shown (prefs T:) */
static int             g_call_ns = 1;       /* noise suppression and gain (prefs z:) */
static int             g_call_blur;         /* the camera's background blur, an OCC_BLUR_* (prefs B:) */

static uint32_t        g_call_mic_h;   /* the chosen devices, by id hash (prefs o:/p:) */

static uint32_t        g_call_spk_h;

static uint32_t g_cam_h;                 /* the chosen camera, by a hash of its id (prefs j:) */

static int      g_call_layout;           /* 0 the grid, 1 the speaker large (prefs l:) */

static prefs_snap g_prefs_snap;

static int  g_pref_notify = OCG_NOTIFY_FULL;

static int  g_pref_deliver = OCG_DELIVER_OS;

static int  g_pref_close = OCG_CLOSE_QUITS;

static int  g_pref_min_tray;        /* minimise hides too, off by default */

static int  g_close_to_tray_told;

static int  g_snd_muted;           /* one switch, leaving the choices intact */

static int  g_pref_flash = OCG_FLASH_IDLE;

static const char *const g_notify_levels[3] = { "All", "Mentions", "None" };

/* The card's drawn height, measured on the previous frame. It is measured rather
 * than computed because computing it means restating every section's height a
 * second time, and the two copies drift the first time a row is added. One frame
 * of lag costs nothing: the offset starts clamped to 0 (the top), and the card
 * redraws continuously while it is open. */
static float g_notify_content_h;

const char *const ocg_prefs_pc_name[OCG_PC_COUNT] = { "Appearance", "Messages", "Notifications",
                                         "System", "AI clients", "Accessibility" };

static int g_pref_cat = OCG_PC_APPEARANCE;

static ocg_rectf g_pref_cats[OCG_PC_COUNT];

static ocg_rectf g_nav_show[OCA_RAIL_MAX];

static ocg_rectf g_nav_up[OCA_RAIL_MAX];

static ocg_rectf g_nav_dn[OCA_RAIL_MAX];

/* Whether each drawn Move up / Move down can move: one that cannot is drawn
 * dimmed, and published switched off rather than left out. */
static int g_nav_up_on[OCA_RAIL_MAX], g_nav_dn_on[OCA_RAIL_MAX];

static int   g_nav_jump;   /* "Customize navigation…": scroll to the group once */

static ocg_notify_hits g_notify_hits[128];

static ocg_rectf g_notify_kw_btn;

static ocg_rectf g_notify_vip_btn;

static ocg_rectf g_notify_mute_btn;
static ocg_rectf g_notify_recap_btn;    /* the daily recap's Edit (REQ-310) */

static ocg_rectf g_notify_block_btn;

static ocg_rectf g_notify_dmpriv_btn;

static ocg_rectf g_sched_mode_hit[4];

static ocg_rectf g_sched_default_hit;   /* "Use the workspace default" (REQ-136) */

static ocg_rectf g_receipts_hit;        /* "Share my read receipts" (REQ-090) */

static ocg_rectf g_sched_base_hit[2];

static ocg_rectf g_sched_day_chk[7];

static ocg_rectf g_sched_day_hit[7][2];

static int g_n_notify_hits;

static char     g_find_filter[OCG_PREFS_FIND_FILTER_CAP];      /* current filter text (lowercased) */

/* Measured from the previous frame's draw, for the same reason the notifications
 * card's is: computing it means restating every row's height a second time. */
static float g_prefs_content_h;

static const pref_row_aids g_pref_row_aids[] = {
    { PREF_ROW_THEME, "theme" },         { PREF_ROW_ACCENT, "scheme" },
    { PREF_ROW_FONT, "font" },           { PREF_ROW_TEXTSIZE, "textsize" },
    { PREF_ROW_DENSITY, "density" },     { PREF_ROW_MOTION, "motion" },
    { PREF_ROW_CONTRAST, "contrast" },
    { PREF_ROW_MEMBERS, "members" },     { PREF_ROW_TOASTPOS, "notices" },
    { PREF_ROW_TIME, "time" },           { PREF_ROW_DAYSEP, "daysep" },
    { PREF_ROW_EDITOR, "editor" },       { PREF_ROW_ENTER, "enter" },
    { PREF_ROW_EMOTICONS, "emoticons" }, { PREF_ROW_DELIVER, "deliver" },
    { PREF_ROW_PREF_MIC, "prefmic" }, { PREF_ROW_PREF_SPK, "prefspk" },
    { PREF_ROW_SPELL, "spell" },
    { PREF_ROW_SMART_PUNCT, "smartpunct" }, { PREF_ROW_SHORT_LINKS, "shortlinks" },
    { PREF_ROW_READ_MODE, "readmode" },  { PREF_ROW_CONFIRM_ALL, "confirmall" },
    { PREF_ROW_STATUS_CALL, "statuscall" },
    { PREF_ROW_AWAY_IDLE, "awayidle" },
    { PREF_ROW_EMAIL_MENTIONS, "email.mentions" }, { PREF_ROW_EMAIL_DIGEST, "email.digest" },
    { PREF_ROW_EMAIL_TIME, "email.time" },         { PREF_ROW_EMAIL_SIGNIN, "email.signin" },
    { PREF_ROW_EMAIL_MINE, "email.mine" },         { PREF_ROW_EMAIL_FROM, "email.from" },
    { PREF_ROW_EMOJI_TEXT, "emojitext" },
    { PREF_ROW_NOTIFY, "notify" },       { PREF_ROW_SNDMUTE, "sound" },
    { PREF_ROW_SND_MESSAGE, "snd.message" }, { PREF_ROW_SND_PRIORITY, "snd.priority" },
    { PREF_ROW_SND_DM, "snd.dm" },           { PREF_ROW_SND_CALL, "snd.call" },
    { PREF_ROW_FLASH, "flash" },         { PREF_ROW_NOTIFY + 100, "levels" },
    { PREF_ROW_CLOSE, "close" },         { PREF_ROW_MINTRAY, "mintray" },
    { PREF_ROW_STARTUP, "startup" },     { PREF_ROW_RESET, "reset" },
    { PREF_ROW_CALL_BLUR, "callblur" },
    { PREF_ROW_SAY_SENDER, "say.sender" },       { PREF_ROW_SAY_TIME, "say.time" },
    { PREF_ROW_SAY_REACTIONS, "say.reactions" }, { PREF_ROW_SAY_REPLIES, "say.replies" },
    { PREF_ROW_SAY_ORDER, "say.order" },         { PREF_ROW_ANNOUNCE_NEW, "announcenew" },
    { PREF_ROW_ALT_REMIND, "altremind" },
};

void ocg_prefs_pref_choose(ocg_window *hwnd, int row, int v) {
    switch (row) {
    case PREF_ROW_THEME:   ocg_prefs_theme_set(v); break;
    case PREF_ROW_TIME:    ocg_ui_pref_time24_set(v); break;
    /* Applying it live as well as saving it: a preference you have to
     * restart to see is indistinguishable from one that did nothing. */
    case PREF_ROW_MEMBERS: g_pref_members = v; ocg_ui_show_members_set(v); ocg_composer_layout_composer(hwnd); break;
    case PREF_ROW_DAYSEP:  ocg_msgtext_pref_daysep_set(v); break;
    case PREF_ROW_PREF_MIC: case PREF_ROW_PREF_SPK: {   /* saved at once: it is about this machine's devices */
        int cap = row == PREF_ROW_PREF_MIC;
        if (v <= 0) ocg_prefs_audio_pref_set(cap, 0, "");
        else if (v - 1 < g_pref_ndevs[cap])
            ocg_prefs_audio_pref_set(cap, ocg_ui_hash32(g_pref_devs[cap][v - 1].id), g_pref_devs[cap][v - 1].name);
        break; }
    case PREF_ROW_EMOJI_TEXT: ocg_msgtext_pref_emoji_text_set(v); break;
    case PREF_ROW_EDITOR:
        ocg_composer_pref_richtext_set(v ? 1 : 0);
        ocg_composer_ed_mode_changed();        /* drawn a different way, and measured against a different baseline */
        if (ocg_composer_remeasure()) ocg_composer_layout_composer(hwnd);
        break;
    case PREF_ROW_ENTER:   ocg_composer_pref_enter_newline_set(v ? 1 : 0); break;
    case PREF_ROW_NOTIFY:  g_pref_notify = v; break;
    case PREF_ROW_EMOTICONS: ocg_composer_pref_emoticons_set(v ? 1 : 0); break;
    case PREF_ROW_SPELL:   ocg_composer_pref_spell_set(v ? 1 : 0); break;
    case PREF_ROW_SMART_PUNCT: ocg_composer_pref_smart_punct_set(v ? 1 : 0); break;
    case PREF_ROW_SHORT_LINKS: ocg_msgtext_pref_short_links_set(v ? 1 : 0); ocg_ui_invalidate(); break;
    case PREF_ROW_READ_MODE: g_pref_read_mode = v ? 1 : 0; break;
    case PREF_ROW_CONFIRM_ALL: g_pref_confirm_all = v ? 1 : 0; break;
    case PREF_ROW_STATUS_CALL: g_pref_status_call = v ? 1 : 0; break;
    case PREF_ROW_AWAY_IDLE: if (v >= 0 && v < 4) g_pref_away_idle = v; break;
    /* My own address acts at once, as a button does: it is made and unmade on
     * the server, and Cancel could not put the old one back. */
    case PREF_ROW_EMAIL_MINE: case PREF_ROW_EMAIL_FROM: {
        const struct oca_mail_address *a = ocg_ui_model() ? &ocg_ui_model()->mail_mine : NULL;
        if (!a || !ocg_ui_client()) break;
        if (row == PREF_ROW_EMAIL_FROM) oca_client_mail_address(ocg_ui_client(), OCW_MAIL_ON, 0, v ? OCW_MAIL_ANYONE : OCW_MAIL_ME, NULL);
        else if (!a->on) oca_client_mail_address(ocg_ui_client(), OCW_MAIL_ON, 0, OCW_MAIL_ME, NULL);
        else if (v == 0) { ocg_plat_clipboard_set_text(a->address); ocg_feedback_confirm("Address copied."); }
        else oca_client_mail_address(ocg_ui_client(), v == 1 ? OCW_MAIL_RENEW : OCW_MAIL_OFF, 0, a->policy, a->allow);
        break; }
    case PREF_ROW_EMAIL_MENTIONS: case PREF_ROW_EMAIL_DIGEST: case PREF_ROW_EMAIL_TIME: case PREF_ROW_EMAIL_SIGNIN:
        email_choose(row, v); break;
    case PREF_ROW_FLASH:   g_pref_flash = v; break;
    case PREF_ROW_TOASTPOS: g_pref_toastpos = v; break;
    case PREF_ROW_SAY_SENDER: case PREF_ROW_SAY_TIME: case PREF_ROW_SAY_REACTIONS:
    case PREF_ROW_SAY_REPLIES: case PREF_ROW_SAY_ORDER: case PREF_ROW_ANNOUNCE_NEW: case PREF_ROW_ALT_REMIND:
        spoken_pref_set(row, v);
        break;
    case PREF_ROW_DELIVER: g_pref_deliver = v; break;
    case PREF_ROW_SNDMUTE: g_snd_muted = v; break;
    case PREF_ROW_SND_MESSAGE: case PREF_ROW_SND_PRIORITY: case PREF_ROW_SND_DM: case PREF_ROW_SND_CALL:
        if (v >= 0 && v < OCG_SNDV_COUNT) ocg_prefs_snd_choice()[row - PREF_ROW_SND_FIRST] = v;
        break;
    case PREF_ROW_CLOSE:   g_pref_close = v; break;
    case PREF_ROW_MINTRAY: g_pref_min_tray = v; break;
    /* Applied at once, as the call view's own switch is (the call's tick tells
     * its engine); Cancel puts it back. */
    case PREF_ROW_CALL_BLUR: ocg_prefs_call_blur_set(v); break;
    /* Applied immediately, not on Save: it is a registry fact rather
     * than a value in the settings bucket, and a checkbox that lies
     * until you press Save is worse than no checkbox. */
    case PREF_ROW_STARTUP: startup_set(v); break;
    /* Appearance applies LIVE while the sheet is open — a colour, a text
     * size and a density are their own preview and cannot be judged from a
     * label — and reverts with everything else on Cancel. */
    case PREF_ROW_ACCENT:   scheme_set(v); break;
    case PREF_ROW_TEXTSIZE: ocg_draw_pref_textsize_set(v); ocg_prefs_scale_apply(hwnd); break;
    case PREF_ROW_FONT:     ocg_draw_pref_font_set(v); ocg_prefs_scale_apply(hwnd); break;
    case PREF_ROW_DENSITY:  g_pref_density = v; ocg_msgtext_density_set(v ? 1.0f : 0.6f); break;

    case PREF_ROW_MOTION:   ocg_ui_pref_motion_set(v); break;
    case PREF_ROW_CONTRAST: ocg_ui_pref_contrast_set(v); ocg_prefs_contrast_apply(); break;
    case PREF_ROW_RESET:
        /* Not persisted here: Save commits, like every other control on
         * this card. Cancel puts the old values back from the snapshot. */
        ocg_prefs_theme_set(OCG_THEME_SYSTEM);
        scheme_set(OCG_SCHEME_MIDNIGHT);
        ocg_ui_pref_time24_set(1); g_pref_members = 1; ocg_msgtext_pref_daysep_set(1);
        g_pref_notify = OCG_NOTIFY_FULL;
        ocg_ui_pref_motion_set(OCG_MOTION_SYSTEM);
        ocg_ui_pref_contrast_set(OCG_HC_SYSTEM);
        ocg_prefs_contrast_apply();
        g_pref_flash = OCG_FLASH_IDLE;
        ocg_draw_pref_textsize_set(1); g_pref_density = 1; ocg_msgtext_density_set(1.0f);
        ocg_draw_pref_font_set(OCG_TYPEFACE_DEFAULT);
        snprintf(ocg_reactions_quick_names(), OCG_REACTIONS_QUICK_NAMES_CAP, "%s", OCG_QUICK_DEFAULT);
        ocg_reactions_quick_rebuild();
        ocg_prefs_scale_apply(hwnd);
        break;
    case PREF_ROW_NOTIFY + 100:
        /* The notifications sheet, from here. ocg_ui_modal_finish first, so this
         * card's snapshot is committed rather than left half-open behind
         * another modal. */
        ocg_ui_modal_finish(1);
        ocg_ui_modal_enter(hwnd, ocg_ui_notify_open_ref());
        break;
    }
}

int ocg_prefs_tz_find(const char *opts, const char *tz) {
    if (!tz || !tz[0]) return -1;
    char opt[64];
    for (int i = 0; ocg_ui_sel_opt(opts, i, opt, sizeof opt); i++)
        if (!strcmp(opt, tz)) return i;
    return -1;
}

const char *ocg_prefs_tz_options_for(const char *tz) {
    snprintf(g_tz_opts, sizeof g_tz_opts, "%s", OCG_TZ_OPTIONS);
    if (tz && tz[0] && ocg_prefs_tz_find(g_tz_opts, tz) < 0) {
        size_t n = strlen(g_tz_opts);
        snprintf(g_tz_opts + n, sizeof g_tz_opts - n, "|%s", tz);
    }
    return g_tz_opts;
}

const char *ocg_prefs_voice_options(const oca_model *m) {
    snprintf(g_voice_opts, sizeof g_voice_opts, "%s", OCG_VOICE_AUTO);
    for (uint8_t i = 0; m && i < oca_model_tts_voice_count(m); i++) {
        const oca_voice *v = oca_model_tts_voice(m, i);
        size_t n = strlen(g_voice_opts);
        snprintf(g_voice_opts + n, sizeof g_voice_opts - n, "|%s", v->label[0] ? v->label : v->id);
    }
    return g_voice_opts;
}

int ocg_prefs_voice_index_of(const oca_model *m, const char *voice_id) {
    for (uint8_t i = 0; m && voice_id && voice_id[0] && i < oca_model_tts_voice_count(m); i++)
        if (strcmp(oca_model_tts_voice(m, i)->id, voice_id) == 0) return i + 1;
    return 0;
}

/* Ask DWM for a caption that matches the shell. Attr 20 = DWMWA_USE_IMMERSIVE_DARK_MODE
 * on Win10 1903+, 19 on 1809.
 *
 * It follows the RESOLVED theme, not a constant: with SYSTEM as the default, a light
 * machine drew a light shell under a dark caption, which is the one part of the window
 * we do not paint and therefore the one part that gives the mismatch away. */
static void apply_titlebar(ocg_window *h) {
    if (h && h->sdl) ocg_plat_window_caption_dark(h->sdl, !ocg_theme_is_light());
}

void ocg_prefs_conns_refresh(void) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_client() || !m) return;
    oca_client_list_connections(ocg_ui_client(), 0);
    if (ocg_ui_self_role(m) >= OCW_ROLE_ADMIN) oca_client_list_connections(ocg_ui_client(), 1);
    oca_client_app_links(ocg_ui_client(), 0);   /* the accounts this person connected to apps */
    oca_client_app_grants(ocg_ui_client());     /* the apps acting as this person */
}

void ocg_prefs_pref_cat_select(int i) {
    g_pref_cat = i;
    if (i == OCG_PC_AICLIENTS) ocg_prefs_conns_refresh();
}

void ocg_prefs_conns_press(ocg_window *hwnd, int kind, uint64_t id) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client()) return;
    switch (kind) {
    case OCG_AGB_CN_APPROVE: {
        ocg_text_field f[1];
        memset(f, 0, sizeof f);
        f[0].kind = OCG_FF_TEXT; f[0].label = "Code";
        f[0].hint = "The eight letters the AI client's page shows.";
        if (ocg_modal_form_dialog(hwnd, "Approve an AI client", f, 1) && f[0].value[0]) oca_client_connection_code(ocg_ui_client(), f[0].value);
        break;
    }
    case OCG_AGB_CN_LIFE: g_cn_life = (uint32_t)id; break;
    case OCG_AGB_CN_ALLOW:
        if (m->conn_req_open) oca_client_connection_decide(ocg_ui_client(), m->conn_req_code, 1, g_cn_life);
        break;
    case OCG_AGB_CN_DECLINE:
        if (m->conn_req_open) oca_client_connection_decide(ocg_ui_client(), m->conn_req_code, 0, 0);
        break;
    case OCG_AGB_CN_REVOKE:
        ocg_modal_confirm_open(hwnd, OCG_CONF_CONN_REVOKE, id, "Revoke this AI client?",
                     "It is refused from its next request, and must be approved again to come back.", "Revoke");
        break;
    case OCG_AGB_CN_REVOKE_ALL:
        ocg_modal_confirm_open(hwnd, OCG_CONF_CONN_REVOKE_ALL, id, "Revoke this person's AI client?",
                     "It is refused from its next request. They are not told; the audit log records it.", "Revoke");
        break;
    case OCG_AGB_APP_LINK_END:
        ocg_modal_confirm_open(hwnd, OCG_CONF_APP_LINK_END, id, "End this connection?",
                     "The app can no longer act on that account for you. You can connect it again when the app asks.", "End it");
        break;
    case OCG_AGB_APP_GRANT_CODE: {
        ocg_text_field f[1];
        memset(f, 0, sizeof f);
        f[0].kind = OCG_FF_TEXT; f[0].label = "Code";
        f[0].hint = "The eight letters the app's page shows.";
        if (ocg_modal_form_dialog(hwnd, "Let an app act as you", f, 1) && f[0].value[0])
            oca_client_app_code(ocg_ui_client(), OCW_APP_CODE_FIND, f[0].value);
        break;
    }
    case OCG_AGB_APP_GRANT_ALLOW:
    case OCG_AGB_APP_GRANT_DECLINE: {
        oca_model *mm = (oca_model *)m;
        if (mm->app_code_have) {
            oca_client_app_code(ocg_ui_client(), kind == OCG_AGB_APP_GRANT_ALLOW ? OCW_APP_CODE_APPROVE : OCW_APP_CODE_DECLINE,
                                mm->app_code);
            oca_model_clear_app_code(mm);
            if (kind == OCG_AGB_APP_GRANT_ALLOW) oca_client_app_grants(ocg_ui_client());
        }
        break;
    }
    case OCG_AGB_APP_GRANT_END:
        if (id < m->n_app_grants) {
            char title[160];
            snprintf(title, sizeof title, "Stop %.100s acting as you?", m->app_grants[id].app_name);
            ocg_modal_confirm_open(hwnd, OCG_CONF_APP_GRANT_END, m->app_grants[id].install_id, title,
                         "It is refused from its next request. You can let it in again when it asks.", "Revoke");
        }
        break;
    }
}

void ocg_prefs_conn_line(const oca_conn_view *v, int with_person, char *out, size_t cap) {
    char made[24] = "", used[40] = "never used", ends[40] = "no end";
    ocg_ui_rel_time(v->created_at, made, sizeof made);
    if (v->last_used_at) { char lu[24]; ocg_ui_rel_time(v->last_used_at, lu, sizeof lu); snprintf(used, sizeof used, "used %s", lu); }
    if (v->expires_at) {
        time_t t = (time_t)(v->expires_at / 1000);
        struct tm tv;
        if (ocs_localtime_r(&t, &tv)) strftime(ends, sizeof ends, "ends %d %b %Y", &tv);
    }
    snprintf(out, cap, "%s%s%s  \xC2\xB7  approved %s  \xC2\xB7  %s  \xC2\xB7  %s", with_person ? "for " : "",
             with_person ? v->user_name : "", with_person ? "" : "", made, used, ends);
}

/* The accounts this person connected to apps (APPS.md §10.4): each ended here. */
static float draw_my_app_links(ocg_gfx *rt, const oca_model *m, float x, float right, float y) {
    char aid[OCG_ACC_AID_MAX], nm[200], line[300];
    ocg_draw_text(rt, "Accounts connected to apps", ocg_draw_title(), ocg_draw_rf(x, y, right, y + 26), OCG_COL_TEXT);
    y += 34;
    ocg_draw_text(rt, "An app you connected an account to acts on that account for you.", ocg_draw_meta(),
                  ocg_draw_rf(x, y, right, y + 20), OCG_COL_MUTED);
    y += 30;
    if (!m->app_links_have || m->app_links_all || !m->n_app_links) {
        ocg_draw_text(rt, m->app_links_have && !m->app_links_all ? "None connected." : "Loading.", ocg_draw_meta(),
                      ocg_draw_rf(x, y, right, y + 22), OCG_COL_MUTED);
        return y + 30;
    }
    for (uint16_t i = 0; i < m->n_app_links; i++) {
        const oca_app_link_view *l = &m->app_links[i];
        snprintf(line, sizeof line, "%s  \xC2\xB7  %s", l->app_name, l->provider);
        ocg_draw_text(rt, line, ocg_draw_ui_b(), ocg_draw_rf(x, y, right - 90, y + 20), OCG_COL_TEXT);
        char when[24] = "";
        ocg_ui_rel_time(l->at_ms, when, sizeof when);
        snprintf(line, sizeof line, "connected %s", when);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 20, right - 90, y + 40), OCG_COL_MUTED);
        snprintf(aid, sizeof aid, "settings.applink.%u.end", (unsigned)i);
        snprintf(nm, sizeof nm, "End %.80s's %.60s connection", l->app_name, l->provider);
        ocg_draw_agtbtn(rt, ocg_draw_rf(right - 80, y + 6, right, y + 32), "End", 1, OCG_AGB_APP_LINK_END, i, aid, nm);
        y += 48;
    }
    return y;
}

/* The apps acting as this person by a user token (APPS.md §4): what each may
 * do, and when it last did, each revoked here. */
static float draw_my_app_grants(ocg_gfx *rt, const oca_model *m, float x, float right, float y) {
    char aid[OCG_ACC_AID_MAX], nm[200], line[1200];
    ocg_draw_text(rt, "Apps acting as you", ocg_draw_title(), ocg_draw_rf(x, y, right - 200, y + 26), OCG_COL_TEXT);
    ocg_draw_agtbtn(rt, ocg_draw_rf(right - 190, y, right, y + 28), "Approve by code", 0, OCG_AGB_APP_GRANT_CODE, 0,
                    "settings.appgrant.code", "Let an app act as you, by its page's code");
    y += 34;
    ocg_draw_text(rt, "Apps that set your reminders, to-dos, presence or profile for you.", ocg_draw_meta(),
                  ocg_draw_rf(x, y, right, y + 20), OCG_COL_MUTED);
    y += 30;
    if (m->app_code_have && m->app_code_as_me) {
        /* What the code names: an installed app asking to act as me, and in what. */
        const oca_app_view *a = &m->app_code_app;
        float wh = ocg_draw_text_height(a->words, ocg_draw_meta(), right - x - 24);
        ocg_rectf card = ocg_draw_rf(x, y, right, y + 104 + wh);
        ocg_draw_fill_round(rt, card, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, card, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        snprintf(line, sizeof line, "%s wants to act as you", a->name);
        ocg_draw_text(rt, line, ocg_draw_ui_b(), ocg_draw_rf(x + 12, y + 10, right - 12, y + 32), OCG_COL_TEXT);
        snprintf(line, sizeof line, "It returns to %.300s", m->app_code_redirect);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x + 12, y + 34, right - 12, y + 54), OCG_COL_MUTED);
        ocg_draw_text(rt, a->words, ocg_draw_meta(), ocg_draw_rf(x + 12, y + 58, right - 12, y + 58 + wh), OCG_COL_TEXT);
        float by = y + 66 + wh;
        snprintf(nm, sizeof nm, "Let %.100s act as you", a->name);
        ocg_draw_agtbtn(rt, ocg_draw_rf(x + 12, by, x + 112, by + 28), "Approve", 0, OCG_AGB_APP_GRANT_ALLOW, 0,
                        "settings.appgrant.allow", nm);
        snprintf(nm, sizeof nm, "Decline %.100s", a->name);
        ocg_draw_agtbtn(rt, ocg_draw_rf(x + 122, by, x + 222, by + 28), "Decline", 1, OCG_AGB_APP_GRANT_DECLINE, 0,
                        "settings.appgrant.decline", nm);
        y += 118 + wh;
    }
    if (!m->app_grants_have || !m->n_app_grants) {
        ocg_draw_text(rt, m->app_grants_have ? "None." : "Loading.", ocg_draw_meta(), ocg_draw_rf(x, y, right, y + 22), OCG_COL_MUTED);
        return y + 30;
    }
    for (uint16_t i = 0; i < m->n_app_grants; i++) {
        const oca_app_grant_view *g = &m->app_grants[i];
        ocg_draw_text(rt, g->app_name, ocg_draw_ui_b(), ocg_draw_rf(x, y, right - 90, y + 20), OCG_COL_TEXT);
        char made[24] = "", used[40] = "never used";
        ocg_ui_rel_time(g->granted_ms, made, sizeof made);
        if (g->used_ms) { char lu[24]; ocg_ui_rel_time(g->used_ms, lu, sizeof lu); snprintf(used, sizeof used, "used %s", lu); }
        snprintf(line, sizeof line, "%s  \xC2\xB7  approved %s  \xC2\xB7  %s", g->scopes, made, used);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 20, right - 90, y + 40), OCG_COL_MUTED);
        snprintf(aid, sizeof aid, "settings.appgrant.%u.revoke", (unsigned)i);
        snprintf(nm, sizeof nm, "Stop %.100s acting as you", g->app_name);
        ocg_draw_agtbtn(rt, ocg_draw_rf(right - 80, y + 6, right, y + 32), "Revoke", 1, OCG_AGB_APP_GRANT_END, i, aid, nm);
        y += 48;
    }
    return y;
}

/* Preferences > AI clients: the person's own, Approve an AI client, and the
 * request a code named. Returns where it ended, for the card's scroller. */
static float draw_my_connections(ocg_gfx *rt, const oca_model *m, ocg_rectf body, float y) {
    ocg_draw_n_agtbtns_set(0);
    float x = body.left + 24, right = body.right - 24;
    char aid[OCG_ACC_AID_MAX], nm[160], line[400];
    if (!m) return y;
    if (!oca_model_connections_on(m)) {
        ocg_draw_text(rt, "This workspace does not let people connect their own AI clients.", ocg_draw_meta(),
                  ocg_draw_rf(x, y, right, y + 22), OCG_COL_MUTED);
        return draw_my_app_grants(rt, m, x, right, draw_my_app_links(rt, m, x, right, y + 40) + 10);
    }
    ocg_draw_text(rt, "Your AI clients", ocg_draw_title(), ocg_draw_rf(x, y, right - 200, y + 26), OCG_COL_TEXT);
    ocg_draw_agtbtn(rt, ocg_draw_rf(right - 190, y, right, y + 28), "Approve an AI client", 0, OCG_AGB_CN_APPROVE, 0, "settings.conn.approve",
           "Approve an AI client");
    y += 34;
    ocg_draw_text(rt, "An AI client you connect acts as you, reading and posting where you can.", ocg_draw_meta(),
              ocg_draw_rf(x, y, right, y + 20), OCG_COL_MUTED);
    y += 30;
    if (m->conn_req_open) {
        /* What the code names: checked here before it is let in. */
        ocg_rectf card = ocg_draw_rf(x, y, right, y + 150);
        ocg_draw_fill_round(rt, card, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, card, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        snprintf(line, sizeof line, "%s wants to connect as you", m->conn_req_client);
        ocg_draw_text(rt, line, ocg_draw_ui_b(), ocg_draw_rf(x + 12, y + 10, right - 12, y + 32), OCG_COL_TEXT);
        snprintf(line, sizeof line, "It returns to %s", m->conn_req_return);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x + 12, y + 34, right - 12, y + 54), OCG_COL_MUTED);
        ocg_draw_text(rt, "For how long", ocg_draw_ui(), ocg_draw_rf(x + 12, y + 62, x + 140, y + 88), OCG_COL_TEXT);
        static const struct { uint32_t days; const char *label; } LIFE[] = {
            { 30, "30 days" }, { 90, "90 days" }, { 365, "365 days" }, { 0, "No end" } };
        float bx = x + 140;
        for (size_t i = 0; i < sizeof LIFE / sizeof LIFE[0]; i++) {
            snprintf(aid, sizeof aid, "settings.conn.life.%u", LIFE[i].days);
            snprintf(nm, sizeof nm, "Lasts %s%s", LIFE[i].label, g_cn_life == LIFE[i].days ? ", chosen" : "");
            snprintf(line, sizeof line, "%s%s", g_cn_life == LIFE[i].days ? "\xE2\x9C\x93 " : "", LIFE[i].label);
            ocg_draw_agtbtn(rt, ocg_draw_rf(bx, y + 60, bx + 100, y + 88), line, 0, OCG_AGB_CN_LIFE, LIFE[i].days, aid, nm);
            bx += 108;
        }
        snprintf(nm, sizeof nm, "Approve %s", m->conn_req_client);
        ocg_draw_agtbtn(rt, ocg_draw_rf(x + 12, y + 106, x + 112, y + 134), "Approve", 0, OCG_AGB_CN_ALLOW, 0, "settings.conn.allow", nm);
        snprintf(nm, sizeof nm, "Decline %s", m->conn_req_client);
        ocg_draw_agtbtn(rt, ocg_draw_rf(x + 122, y + 106, x + 222, y + 134), "Decline", 1, OCG_AGB_CN_DECLINE, 0, "settings.conn.decline", nm);
        y += 164;
    }
    if (!m->n_my_conns) {
        ocg_draw_text(rt, "None connected.", ocg_draw_meta(), ocg_draw_rf(x, y, right, y + 22), OCG_COL_MUTED);
        y += 30;
    }
    for (size_t i = 0; i < m->n_my_conns; i++) {
        const oca_conn_view *v = &m->my_conns[i];
        ocg_draw_text(rt, v->client_name, ocg_draw_ui_b(), ocg_draw_rf(x, y, right - 90, y + 20), OCG_COL_TEXT);
        ocg_prefs_conn_line(v, 0, line, sizeof line);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 20, right - 90, y + 40), OCG_COL_MUTED);
        snprintf(aid, sizeof aid, "settings.conn.%llu.revoke", (unsigned long long)v->id);
        snprintf(nm, sizeof nm, "Revoke %s", v->client_name);
        ocg_draw_agtbtn(rt, ocg_draw_rf(right - 80, y + 6, right, y + 32), "Revoke", 1, OCG_AGB_CN_REVOKE, v->id, aid, nm);
        y += 48;
    }
    return draw_my_app_grants(rt, m, x, right, draw_my_app_links(rt, m, x, right, y + 10) + 10);
}

/* What re-skinned the native children after a theme change. Nothing is left to
 * do: every ocg_field and the composer are drawn from ocg_theme()[] each frame, so this
 * is empty. */
static void theme_restyle_children(void) { }

void ocg_prefs_dpi_set(ocg_window *hwnd, unsigned dpi) {
    if (dpi < 48 || dpi > 480) return;
    ocg_ui_dpi_set(dpi);
    /* Rasters carry the old scale; the next paint's ocg_ui_scene_scale_apply() bumps
     * the text generation and the caches rebuild lazily. Thumbnails are
     * content images drawn in DIPs — they survive as they are. */
    ocg_ui_layout_natives(hwnd);
    ocg_ui_layout_signin(hwnd);
    ocg_ui_invalidate();
}

void ocg_prefs_scale_apply(ocg_window *hwnd) {
    ocg_ui_text_scale_set(ocg_draw_textsize_mult());
    ocg_draw_fonts_build();      /* body's uniform line spacing scales inside it */
    ocg_msgtext_mlay_drop_all();
    /* The composer draws through body, which ocg_draw_fonts_build() just replaced, so its
     * cached layout is stale — and stale is not visibly wrong, which is worse. */
    ocg_composer_ed_invalidate_layout();
    /* The composer's height is measured, not constant, so it has to be re-measured
     * when the measurement changes — without this the box kept its old height and
     * the text grew inside it. */
    ocg_composer_remeasure();
    /* The emoji formats are built once in d2d_init and were never rebuilt, so
     * every glyph stayed its original size while the words around it grew. */
    ocg_draw_emoji_fonts_build();
    ocg_ui_layout_natives(hwnd);
    ocg_ui_invalidate();
}

/* EVERYTHING A PALETTE CHANGE HAS TO DO. Both switches below funnel through it,
 * so neither can do half the job.
 *
 * THE RASTER CACHES ARE PART OF THAT JOB, and this is where they were missed.
 * Text is rasterized once and re-blitted for free on the frames between
 * changes; a cached raster therefore holds not only the glyphs but the COLOUR
 * they were drawn in. The chrome cache survived a theme change by accident --
 * txt_hash folds the colour into its key, so a label whose colour moved landed
 * on a fresh key and re-rasterized. The message-layout cache is keyed on the
 * message, a content signature, the column width and the generation, and on
 * nothing about the palette, so it kept handing back the OUTGOING theme's ink.
 * Switching to dark left every message body near-black on the dark canvas -- a
 * measured 1.07:1, against 13.56:1 for the sender name on the same row, which
 * is why the two halves of one message disagreed.
 *
 * Bumping the generation is the fix rather than adding the colour to that one
 * key, because the generation is the mechanism EVERY raster cache in this file
 * already consults. A cache cannot opt out of it, so the next one added is
 * correct the day it is written; a second key taught to fold in a colour would
 * only have moved the trap one cache along.
 *
 * The rule, stated once: a raster cache key names every input the raster
 * depends on, and the palette is one of those inputs. */
static void palette_changed(void) {
    ocg_draw_txt_drop_all();
    theme_restyle_children();
    /* The caption is not ours to paint, so it has to be told. */
    apply_titlebar(ocg_bars_main());
    ocg_ui_invalidate();
}

void ocg_prefs_theme_set(int mode) {
    ocg_theme_apply(mode);
    palette_changed();
}

void ocg_prefs_contrast_apply(void) {
    int on = ocg_ui_contrast_on();
    if (on == ocg_theme_high_contrast()) return;
    ocg_theme_set_high_contrast(on);
    palette_changed();
}

/* And every SCHEME switch through here, for the same reason. A scheme changes
 * the rail and the accent rather than the ink, so it has not yet been seen to
 * strand a raster -- but "has not yet" is the state the theme switch was in
 * until somebody looked, and the two are one event as far as a cache is
 * concerned. */
static void scheme_set(int scheme) {
    ocg_theme_set_scheme(scheme);
    palette_changed();
}

void ocg_prefs_save(void) {
    if (!ocg_ui_client()) return;
    ocg_ui_rail_opts_save(ocg_ui_model());              /* the Navigation group, its own key */
    if (g_email_chosen) oca_client_set_email_prefs(ocg_ui_client(), &g_email_pref);
    g_email_chosen = 0;
    if (!g_read) { g_save_held = 1; return; }
    char enc[448];   /* within OCW_SETTING_VALUE_MAX; the quick reactions alone may take 160 */
    /* Zoom is deliberately absent: it is per window and transient (ARCH-97), so
     * persisting it would make one window's temporary magnification follow the
     * account to every other machine. */
    snprintf(enc, sizeof enc, "t:%d;h:%d;m:%d;d:%d;n:%d;a:%d;s:%d;y:%d;r:%d;w:%d,%d,%d,%d,%d;q:%s",
             ocg_theme_mode(), ocg_ui_pref_time24(), g_pref_members, ocg_msgtext_pref_daysep(),
             g_pref_notify, ocg_theme_scheme(), ocg_draw_pref_textsize(), g_pref_density,
             ocg_composer_pref_richtext(),
             g_win_x, g_win_y, g_win_w, g_win_h, g_win_max,
             ocg_reactions_quick_names());
    /* Appended rather than folded into the format string above so an older
     * build, which stops at `q:`, still reads everything it understands. */
    {
        size_t at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";k:%d;f:%d;c:%d;v:%d;u:%d;g:%d;i:%d;x:%d",
                 ocg_ui_skin_tone(), g_pref_flash, g_close_to_tray_told,
                 g_pref_deliver, g_snd_muted, g_pref_close, g_pref_min_tray, ocg_composer_vm_quality());
        /* Calls: noise suppression, and the devices by a hash of their ids --
         * an id this machine lacks matches nothing here, which is the default. */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";z:%d;o:%u;p:%u;e:%d", g_call_ns, g_call_mic_h, g_call_spk_h,
                 g_pref_toastpos);
        /* ...and the camera, by its id's hash too, and the grid or the speaker. */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";j:%u;l:%d", g_cam_h, g_call_layout);
        /* ...and when the missed calls were last seen (CALLS.md §2). */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";b:%llu;S:%d", (unsigned long long)g_calls_seen_ms, g_selfview);
        /* ...and whether a transcribed call's captions show. */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";T:%d", g_call_captions);
        /* ...and the camera's background blur: 0 off, else 2 light, 3 medium,
         * 4 heavy. 1 is what "on" was saved as before there were strengths. */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";B:%d", g_call_blur ? g_call_blur + 1 : 0);
        /* ...and what Enter does in the composer. */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";N:%d", ocg_composer_pref_enter_newline());
        /* ...and what a message says to a screen reader: its parts as bits
         * (oca_spoken_bits), and whether arrivals are announced. */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";R:%u;A:%d;D:%d", oca_spoken_bits(&g_pref_spoken),
                 g_pref_announce_new, ocg_ui_pref_alt_remind());
        /* ...and the interface font (ARCH-97). */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";F:%d", ocg_draw_pref_font());
        /* ...and Reduce motion: Off, On or Follow system. */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";M:%d", ocg_ui_pref_motion());
        /* ...and High contrast: Off, On or Follow system. */
        at = strlen(enc);
        snprintf(enc + at, sizeof enc - at, ";H:%d", ocg_ui_pref_contrast());
        /* ...and the sound for each event (REQ-138), in OCG_OCSND_* order. */
        at = strlen(enc);
        const int *snd = ocg_prefs_snd_choice();
        snprintf(enc + at, sizeof enc - at, ";P:%d,%d,%d,%d", snd[0], snd[1], snd[2], snd[3]);
    }
    oca_client_set_setting(ocg_ui_client(), OCG_PREFS_SETTING_KEY, enc);
    oca_client_set_setting(ocg_ui_client(), EMOTICONS_SETTING_KEY, ocg_composer_pref_emoticons() ? "on" : "off");
    oca_client_set_setting(ocg_ui_client(), SPELL_SETTING_KEY, ocg_composer_pref_spell() ? "on" : "off");
    oca_client_set_setting(ocg_ui_client(), SMART_PUNCT_SETTING_KEY, ocg_composer_pref_smart_punct() ? "on" : "off");
    oca_client_set_setting(ocg_ui_client(), SHORT_LINKS_SETTING_KEY, ocg_msgtext_pref_short_links() ? "on" : "off");
    oca_client_set_setting(ocg_ui_client(), READ_MODE_SETTING_KEY, g_pref_read_mode ? "seen" : "all");
    oca_client_set_setting(ocg_ui_client(), CONFIRM_ALL_SETTING_KEY, g_pref_confirm_all ? "on" : "off");
    oca_client_set_setting(ocg_ui_client(), STATUS_CALL_SETTING_KEY, g_pref_status_call ? "on" : "off");
    {
        char v[8];
        snprintf(v, sizeof v, "%u", AWAY_MINS[g_pref_away_idle]);
        oca_client_set_setting(ocg_ui_client(), AWAY_IDLE_SETTING_KEY, v);
    }
    oca_client_set_setting(ocg_ui_client(), EMOJI_TEXT_SETTING_KEY, ocg_msgtext_pref_emoji_text() ? "on" : "off");
}

/* "Show emoji as text": its own setting, off unless it says on, read whether or
 * not the rest are stored. */
void ocg_prefs_load_emoji_text(const oca_model *m) {
    const char *v = m ? oca_model_setting(m, EMOJI_TEXT_SETTING_KEY) : NULL;
    ocg_msgtext_pref_emoji_text_set(v && !strcmp(v, "on"));
}

void ocg_prefs_audio_pref(int capture, uint32_t *hash, const char **name) {
    int c = capture ? 1 : 0;
    if (hash) *hash = g_pref_dev_h[c];
    if (name) *name = g_pref_dev_name[c];
}

void ocg_prefs_audio_pref_set(int capture, uint32_t hash, const char *name) {
    int c = capture ? 1 : 0;
    g_pref_dev_h[c] = hash;
    snprintf(g_pref_dev_name[c], sizeof g_pref_dev_name[c], "%s", hash && name ? name : "");
    if (!ocg_ui_client()) return;
    char v[300];
    if (hash) snprintf(v, sizeof v, "%u|%s", hash, g_pref_dev_name[c]); else v[0] = '\0';
    oca_client_set_setting(ocg_ui_client(), c ? PREF_MIC_SETTING_KEY : PREF_SPK_SETTING_KEY, v);
}

/* The preferred devices: their own settings, read whether or not the rest are. */
void ocg_prefs_load_audio_prefs(const oca_model *m) {
    for (int c = 0; c < 2; c++) {
        const char *v = m ? oca_model_setting(m, c ? PREF_MIC_SETTING_KEY : PREF_SPK_SETTING_KEY) : NULL;
        g_pref_dev_h[c] = 0; g_pref_dev_name[c][0] = '\0';
        if (!v || !v[0]) continue;
        const char *bar = strchr(v, '|');
        g_pref_dev_h[c] = (uint32_t)strtoul(v, NULL, 10);
        snprintf(g_pref_dev_name[c], sizeof g_pref_dev_name[c], "%s", bar ? bar + 1 : "");
    }
}

/* The sidebar's width, its own setting, whether or not the rest are stored;
 * none: as it is. */
void ocg_prefs_load_sidebar(const oca_model *m) {
    const char *sw = m ? oca_model_setting(m, OCG_SIDEBAR_SETTING_KEY) : NULL;
    if (sw && sw[0]) ocg_ui_sidebar_pts_set((float)atof(sw));
}

/* How opening marks read, and whether Mark all read asks: each its own
 * setting, read whether or not the rest are stored. */
void ocg_prefs_load_read(const oca_model *m) {
    const char *rm = m ? oca_model_setting(m, READ_MODE_SETTING_KEY) : NULL;
    const char *ca = m ? oca_model_setting(m, CONFIRM_ALL_SETTING_KEY) : NULL;
    g_pref_read_mode = rm && !strcmp(rm, "seen");
    g_pref_confirm_all = ca && !strcmp(ca, "on");
}
int  ocg_prefs_read_mode(void) { return g_pref_read_mode; }
int  ocg_prefs_confirm_all(void) { return g_pref_confirm_all; }

/* "Show 'In a call' as my status": its own setting, on unless it says off,
 * read whether or not the rest are stored. */
void ocg_prefs_load_status_call(const oca_model *m) {
    const char *v = m ? oca_model_setting(m, STATUS_CALL_SETTING_KEY) : NULL;
    g_pref_status_call = !(v && !strcmp(v, "off"));
}
int  ocg_prefs_status_in_call(void) { return g_pref_status_call; }

/* "Set me away when I'm idle for": its own setting, 10 minutes unless it says
 * otherwise, read whether or not the rest are stored. */
void ocg_prefs_load_away_idle(const oca_model *m) {
    const char *v = m ? oca_model_setting(m, AWAY_IDLE_SETTING_KEY) : NULL;
    g_pref_away_idle = 2;
    for (int i = 0; v && v[0] && i < 4; i++) if ((unsigned)atoi(v) == AWAY_MINS[i]) g_pref_away_idle = i;
}
unsigned ocg_prefs_away_idle_min(void) { return AWAY_MINS[g_pref_away_idle]; }

void ocg_prefs_load(const oca_model *m) {
    ocg_prefs_load_audio_prefs(m);
    ocg_prefs_load_sidebar(m);
    ocg_prefs_load_read(m);
    ocg_prefs_load_status_call(m);
    ocg_prefs_load_away_idle(m);
    ocg_prefs_load_emoji_text(m);
    const char *ev = m ? oca_model_setting(m, EMOTICONS_SETTING_KEY) : NULL;
    ocg_composer_pref_emoticons_set(oca_emoticon_setting_on(ev));
    const char *sv = m ? oca_model_setting(m, SPELL_SETTING_KEY) : NULL;
    ocg_composer_pref_spell_set(!(sv && !strcmp(sv, "off")));    /* on unless turned off */
    ocg_composer_spell_load(m);
    /* Smart punctuation and shortened links: each its own setting, off unless "on". */
    ocg_composer_pref_smart_punct_set(oca_smart_punct_setting_on(m ? oca_model_setting(m, SMART_PUNCT_SETTING_KEY) : NULL));
    ocg_msgtext_pref_short_links_set(oca_smart_punct_setting_on(m ? oca_model_setting(m, SHORT_LINKS_SETTING_KEY) : NULL));
    const char *v = m ? oca_model_setting(m, OCG_PREFS_SETTING_KEY) : NULL;
    if (!v || !v[0]) return;
    int t = ocg_theme_mode(), h = ocg_ui_pref_time24(), mm = g_pref_members, d = ocg_msgtext_pref_daysep();
    int nl = 0;   /* no `N:` (an older build wrote it): Enter sends */
    int mo = OCG_MOTION_SYSTEM;   /* no `M:`: follow the system */
    int hc = OCG_HC_SYSTEM;       /* no `H:`: follow the system */
    /* No `R:` or `A:` (an older build wrote it): read as the client always has. */
    oca_spoken_opts spk = oca_spoken_defaults();
    int an = 1, ar = 1;
    int font = OCG_TYPEFACE_DEFAULT;   /* no `F:`: the default font */
    /* Tolerant of missing keys and of any order, so a value written by a newer
     * build with extra fields still loads what this one understands. */
    for (const char *p = v; *p; ) {
        char k = *p;
        if (p[1] == ':') {
            int val = atoi(p + 2);
            if (k == 't') t = val; else if (k == 'h') h = val;
            else if (k == 'm') mm = val; else if (k == 'd') d = val;
            else if (k == 'n') g_pref_notify = (val < 0 || val > 2) ? OCG_NOTIFY_FULL : val;
            else if (k == 'a') scheme_set(val);
            else if (k == 's') ocg_draw_pref_textsize_set((val < 0 || val > 3) ? 1 : val);
            else if (k == 'y') { g_pref_density = val ? 1 : 0; ocg_msgtext_density_set(val ? 1.0f : 0.6f); }
            else if (k == 'r') { ocg_composer_pref_richtext_set(val ? 1 : 0); ocg_composer_ed_mode_changed(); }
            else if (k == 'w') {
                int a, b2, c2, d2, e2;
                if (sscanf(p + 2, "%d,%d,%d,%d,%d", &a, &b2, &c2, &d2, &e2) == 5 && c2 > 200 && d2 > 150) {
                    g_win_x = a; g_win_y = b2; g_win_w = c2; g_win_h = d2; g_win_max = e2;
                }
            }
            else if (k == 'k') ocg_ui_skin_tone_set((val < 0 || val >= OCA_SKIN_COUNT)
                                             ? OCA_SKIN_DEFAULT : val);
            else if (k == 'f') g_pref_flash = (val < 0 || val > 2) ? OCG_FLASH_IDLE : val;
            /* Told once per ACCOUNT, not per machine: the surprise is learning
             * what closing does, and you only learn it once. */
            else if (k == 'c') g_close_to_tray_told = val ? 1 : 0;
            /* WHERE notifications appear (REQ-138), distinct from how much they
             * say -- which is `n:` above. */
            else if (k == 'v') g_pref_deliver = (val < 0 || val > 2) ? OCG_DELIVER_OS : val;
            else if (k == 'u') g_snd_muted = val ? 1 : 0;
            else if (k == 'x') ocg_composer_vm_quality_set((val == 360 || val == 1080) ? val : 720);   /* video messages */
            else if (k == 'g') g_pref_close = (val == OCG_CLOSE_HIDES) ? OCG_CLOSE_HIDES : OCG_CLOSE_QUITS;
            else if (k == 'i') g_pref_min_tray = val ? 1 : 0;
            else if (k == 'z') g_call_ns = val ? 1 : 0;
            else if (k == 'T') g_call_captions = val ? 1 : 0;
            else if (k == 'B') ocg_prefs_call_blur_set(val == 1 ? OCC_BLUR_MEDIUM : val - 1);
            else if (k == 'e') g_pref_toastpos = (val < 0 || val > 2) ? OCG_TOASTPOS_BOTTOM_CENTRE : val;
            else if (k == 'o') g_call_mic_h = (uint32_t)strtoul(p + 2, NULL, 10);
            else if (k == 'p') g_call_spk_h = (uint32_t)strtoul(p + 2, NULL, 10);
            else if (k == 'j') g_cam_h = (uint32_t)strtoul(p + 2, NULL, 10);
            else if (k == 'l') g_call_layout = val ? 1 : 0;
            else if (k == 'S') g_selfview = val >= 0 && val <= 2 ? val : 0;
            else if (k == 'N') nl = val ? 1 : 0;
            else if (k == 'M') mo = (val < 0 || val >= OCG_MOTION_PREF_COUNT) ? OCG_MOTION_SYSTEM : val;
            else if (k == 'H') hc = (val < 0 || val >= OCG_HC_PREF_COUNT) ? OCG_HC_SYSTEM : val;
            else if (k == 'R') spk = oca_spoken_from_bits((unsigned)strtoul(p + 2, NULL, 10) & 31u);
            else if (k == 'A') an = val ? 1 : 0;
            else if (k == 'D') ar = val ? 1 : 0;
            else if (k == 'F') font = (val < 0 || val >= OCG_TYPEFACE_COUNT) ? OCG_TYPEFACE_DEFAULT : val;
            else if (k == 'P') {
                /* A sound outside the table is that event's own default. */
                int v4[OCG_OCSND_COUNT];
                if (sscanf(p + 2, "%d,%d,%d,%d", &v4[0], &v4[1], &v4[2], &v4[3]) == OCG_OCSND_COUNT)
                    for (int i = 0; i < OCG_OCSND_COUNT; i++)
                        ocg_prefs_snd_choice()[i] = (v4[i] >= 0 && v4[i] < OCG_SNDV_COUNT) ? v4[i] : ocg_prefs_snd_default(i);
            }
            else if (k == 'b') {
                /* The missed calls already seen, and the history asked for, so
                 * those missed while away are marked. */
                g_calls_seen_ms = strtoull(p + 2, NULL, 10);
                if (m) oca_model_calls_seen((oca_model *)m, g_calls_seen_ms);
                if (ocg_ui_client() && m == oca_client_model(ocg_ui_client())) oca_client_call_history(ocg_ui_client(), 0);
            }
            else if (k == 'q') {
                size_t n2 = 0;
                for (const char *q = p + 2; *q && *q != ';' && n2 + 1 < OCG_REACTIONS_QUICK_NAMES_CAP; q++)
                    ocg_reactions_quick_names()[n2++] = *q;
                ocg_reactions_quick_names()[n2] = '\0';
                ocg_reactions_quick_rebuild();
            }
        }
        while (*p && *p != ';') p++;
        while (*p == ';') p++;
    }
    ocg_ui_pref_time24_set(h ? 1 : 0);
    g_pref_members = mm ? 1 : 0;
    ocg_msgtext_pref_daysep_set(d ? 1 : 0);
    ocg_composer_pref_enter_newline_set(nl);
    ocg_ui_pref_motion_set(mo);
    ocg_ui_pref_contrast_set(hc);
    /* Before ocg_prefs_theme_set, which applies the palette: high contrast decides which. */
    ocg_theme_set_high_contrast(ocg_ui_contrast_on());
    g_pref_spoken = spk;
    g_pref_announce_new = an;
    ocg_ui_pref_alt_remind_set(ar);
    ocg_draw_pref_font_set(font);
    ocg_ui_show_members_set(g_pref_members);
    ocg_prefs_theme_set(t);
    /* After ocg_prefs_theme_set: the accent pair is resolved per mode, so the mode has to be
     * in force first. ocg_prefs_scale_apply needs a window and ocg_prefs_load runs before one is
     * around on some paths, so the caller's next layout picks it up. */
    ocg_ui_text_scale_set(ocg_draw_textsize_mult());
    ocg_draw_fonts_build();
}

void ocg_prefs_snapshot(void) {
    g_email_chosen = 0;
    g_prefs_snap.theme   = ocg_theme_mode();
    g_prefs_snap.time24  = ocg_ui_pref_time24();
    g_prefs_snap.members = g_pref_members;
    g_prefs_snap.daysep  = ocg_msgtext_pref_daysep();
    g_prefs_snap.notify  = g_pref_notify;
    g_prefs_snap.flash   = g_pref_flash;
    g_prefs_snap.toastpos = g_pref_toastpos;
    g_prefs_snap.accent   = ocg_theme_scheme();
    g_prefs_snap.textsize = ocg_draw_pref_textsize();
    g_prefs_snap.font     = ocg_draw_pref_font();
    g_prefs_snap.density  = g_pref_density;
    g_prefs_snap.richtext = ocg_composer_pref_richtext();
    g_prefs_snap.enter_newline = ocg_composer_pref_enter_newline();
    g_prefs_snap.emoticons = ocg_composer_pref_emoticons();
    g_prefs_snap.spell = ocg_composer_pref_spell();
    g_prefs_snap.smart_punct = ocg_composer_pref_smart_punct();
    g_prefs_snap.short_links = ocg_msgtext_pref_short_links();
    g_prefs_snap.read_mode = g_pref_read_mode;
    g_prefs_snap.confirm_all = g_pref_confirm_all;
    g_prefs_snap.status_call = g_pref_status_call;
    g_prefs_snap.away_idle = g_pref_away_idle;
    g_prefs_snap.emoji_text = ocg_msgtext_pref_emoji_text();
    g_prefs_snap.spoken   = g_pref_spoken;
    g_prefs_snap.announce_new = g_pref_announce_new;
    g_prefs_snap.alt_remind = ocg_ui_pref_alt_remind();
    g_prefs_snap.motion   = ocg_ui_pref_motion();
    g_prefs_snap.contrast = ocg_ui_pref_contrast();
    g_prefs_snap.dpi      = ocg_ui_dpi();
    snprintf(g_prefs_snap.quick, sizeof g_prefs_snap.quick, "%s", ocg_reactions_quick_names());
    g_prefs_snap.rail = (*ocg_ui_rail());
    for (int i = 0; i < OCG_OCSND_COUNT; i++) g_prefs_snap.snd[i] = ocg_prefs_snd_choice()[i];
    g_prefs_snap.call_blur = g_call_blur;
}

void ocg_prefs_restore(void) {
    /* Through ocg_prefs_theme_set, not ocg_theme_apply: CANCELLING a preference change is a
     * palette change like any other, and restoring the old palette while every
     * raster still holds the previewed one is the same defect arriving by the
     * back door. */
    g_email_chosen = 0;
    if (ocg_theme_mode() != g_prefs_snap.theme) ocg_prefs_theme_set(g_prefs_snap.theme);
    ocg_ui_pref_time24_set(g_prefs_snap.time24);
    g_pref_members = g_prefs_snap.members;
    ocg_msgtext_pref_daysep_set(g_prefs_snap.daysep);
    g_pref_notify  = g_prefs_snap.notify;
    g_pref_flash   = g_prefs_snap.flash;
    g_pref_toastpos = g_prefs_snap.toastpos;
    if (ocg_theme_scheme() != g_prefs_snap.accent) scheme_set(g_prefs_snap.accent);
    g_pref_density = g_prefs_snap.density;
    ocg_msgtext_density_set(g_prefs_snap.density ? 1.0f : 0.6f);
    ocg_composer_pref_richtext_set(g_prefs_snap.richtext);
    ocg_composer_pref_enter_newline_set(g_prefs_snap.enter_newline);
    ocg_composer_pref_emoticons_set(g_prefs_snap.emoticons);
    ocg_composer_pref_spell_set(g_prefs_snap.spell);
    ocg_composer_pref_smart_punct_set(g_prefs_snap.smart_punct);
    ocg_msgtext_pref_short_links_set(g_prefs_snap.short_links);
    g_pref_read_mode = g_prefs_snap.read_mode;
    g_pref_confirm_all = g_prefs_snap.confirm_all;
    g_pref_status_call = g_prefs_snap.status_call;
    g_pref_away_idle = g_prefs_snap.away_idle;
    ocg_msgtext_pref_emoji_text_set(g_prefs_snap.emoji_text);
    g_pref_spoken = g_prefs_snap.spoken;
    g_pref_announce_new = g_prefs_snap.announce_new;
    ocg_ui_pref_alt_remind_set(g_prefs_snap.alt_remind);
    ocg_ui_pref_motion_set(g_prefs_snap.motion);
    if (ocg_ui_pref_contrast() != g_prefs_snap.contrast) {
        ocg_ui_pref_contrast_set(g_prefs_snap.contrast);
        ocg_prefs_contrast_apply();
    }
    ocg_composer_ed_mode_changed();
    snprintf(ocg_reactions_quick_names(), OCG_REACTIONS_QUICK_NAMES_CAP, "%s", g_prefs_snap.quick);
    ocg_reactions_quick_rebuild();
    (*ocg_ui_rail()) = g_prefs_snap.rail;
    for (int i = 0; i < OCG_OCSND_COUNT; i++) ocg_prefs_snd_choice()[i] = g_prefs_snap.snd[i];
    g_call_blur = g_prefs_snap.call_blur;
    /* Text size, zoom and DPI each cost a font-table rebuild, so restore them
     * through the one path that knows that — and only when they actually moved. */
    if (ocg_ui_dpi() != g_prefs_snap.dpi) ocg_prefs_dpi_set(ocg_bars_main(), g_prefs_snap.dpi);
    if (ocg_draw_pref_textsize() != g_prefs_snap.textsize || ocg_draw_pref_font() != g_prefs_snap.font) {
        ocg_draw_pref_textsize_set(g_prefs_snap.textsize);
        ocg_draw_pref_font_set(g_prefs_snap.font);
        ocg_prefs_scale_apply(ocg_bars_main());
    }
}

/* START WITH WINDOWS. Read live from the registry rather than mirrored into the
 * settings bucket: the installer writes a startup shortcut too, and a copy of
 * this in two places is a copy that can disagree. The registry IS the setting. */
static int  startup_enabled(void) { return ocg_plat_autostart_get(); }

static void startup_set(int on)   { ocg_plat_autostart_set(on); }

void ocg_prefs_sched_days_from_model(const oca_model *m, ocw_schedule_day *out) {
    for (int d = 0; d < 7; d++) {
        out[d].weekday = (uint8_t)d;
        out[d].enabled = 0;
        out[d].start_min = 540;    /* 09:00, the value a day takes when switched on */
        out[d].end_min   = 1020;   /* 17:00 */
    }
    if (!m) return;
    for (uint8_t i = 0; i < m->n_sched_days; i++) {
        const ocw_schedule_day *d = &m->sched_days[i];
        if (d->weekday > 6) continue;
        out[d->weekday].enabled   = d->enabled;
        out[d->weekday].start_min = d->start_min;
        out[d->weekday].end_min   = d->end_min;
    }
}

void ocg_prefs_sched_send(uint8_t mode, uint16_t start, uint16_t end,
                       const ocw_schedule_day *days) {
    oca_client_set_schedule(ocg_ui_client(), mode, (int16_t)local_utc_offset_min(),
                           start, end,
                           mode == OCW_DND_CUSTOM ? days : NULL,
                           mode == OCW_DND_CUSTOM ? 7 : 0);
}

void ocg_prefs_sched_set_field(int field, uint16_t value) {
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    ocw_schedule_day days[7];
    ocg_prefs_sched_days_from_model(m, days);
    uint16_t start = m->allow_start_min, end = m->allow_end_min;
    if (field == 0) start = value;
    else if (field == 1) end = value;
    else {
        int d = (field - 2) / 2, which = (field - 2) % 2;
        if (d < 0 || d > 6) return;
        if (which == 0) days[d].start_min = value; else days[d].end_min = value;
    }
    ocg_prefs_sched_send(m->dnd_mode, start, end, days);
}

/* What the three chips actually need, measured from the same scaled font that
 * draws them. The label column used to reserve a flat 260 DIP for them instead,
 * which is a second opinion about one number: at 240 DPI that left about 66 DIP
 * for the name and a channel row read as "#...". */
static float notify_chips_w(void) {
    float w = 12;   /* the two 6 DIP gaps between them */
    for (int L = 0; L < 3; L++) w += ocg_draw_text_width(g_notify_levels[L], ocg_draw_meta()) + 20;
    return w;
}

static int notify_row_stacked(ocg_rectf body) {
    return (body.right - 24 - notify_chips_w()) - (body.left + 20) < NOTIFY_LABEL_MIN;
}

/* The row height a level row needs: one line, or two when the chips have to sit
 * under the label rather than beside it. */
static float notify_rowh(ocg_rectf body) {
    return notify_row_stacked(body) ? OCG_UIS(38) + 34 : OCG_UIS(38);
}

static void notify_chip_one(ocg_gfx *rt, ocg_rectf b, int L,
                            uint64_t cid, uint8_t level) {
    int on = (level == L);
    ocg_draw_chip_r(rt, b, g_notify_levels[L], on);
    if (g_n_notify_hits < 128) {
        g_notify_hits[g_n_notify_hits].r = b;
        g_notify_hits[g_n_notify_hits].cid = cid;
        g_notify_hits[g_n_notify_hits].level = (uint8_t)L;
        g_n_notify_hits++;
    }
}

/* Right-aligned beside the label, or left-aligned on a line of their own when
 * the card is too narrow to hold both. */
static void notify_chips(ocg_gfx *rt, ocg_rectf body, float y, float rowh,
                         uint64_t cid, uint8_t level) {
    if (notify_row_stacked(body)) {
        float cy = y + rowh - 28, bx = body.left + 20;
        for (int L = 0; L < 3; L++) {
            float bw = ocg_draw_text_width(g_notify_levels[L], ocg_draw_meta()) + 20;
            ocg_rectf b = ocg_draw_rf(bx, cy, bx + bw, cy + 24);
            notify_chip_one(rt, b, L, cid, level);
            bx = b.right + 6;
        }
        return;
    }
    float bx = body.right - 24;
    for (int L = 2; L >= 0; L--) {
        float bw = ocg_draw_text_width(g_notify_levels[L], ocg_draw_meta()) + 20;
        ocg_rectf b = ocg_draw_rf(bx - bw, y + (rowh - 24) / 2, bx, y + (rowh - 24) / 2 + 24);
        notify_chip_one(rt, b, L, cid, level);
        bx = b.left - 6;
    }
}

/* The keyword / priority-people blocks put their Edit button on a line of their
 * own once the text column beside it drops below this, on the same principle as
 * the level rows: a sentence cut to three words explains nothing. */
static int notify_edit_stacked(ocg_rectf body) {
    return (body.right - OCG_UIS(140)) - (body.left + 20) < OCG_UIS(200);
}

/* Where a label drawn beside the chips has to stop. */
static float notify_label_right(ocg_rectf body) {
    return notify_row_stacked(body) ? body.right - 20
                                    : body.right - 24 - notify_chips_w() - 8;
}

/* Confine a hit rectangle to the region that was actually painted.
 *
 * This is the half of the clipping defect that is worse than invisible. The card
 * publishes its hit rectangles while drawing, and the click dispatcher tested
 * them with a bare ocg_draw_in_rect — so a row the clip had painted away stayed live, and
 * a click on apparently-empty card background toggled a weekday the user could
 * not see. Intersecting rather than dropping keeps a half-scrolled row clickable
 * over exactly the half of it that is visible. */
static ocg_rectf hit_visible(ocg_rectf r, ocg_rectf vis) {
    ocg_rectf o = ocg_draw_rf(r.left   > vis.left   ? r.left   : vis.left,
                       r.top    > vis.top    ? r.top    : vis.top,
                       r.right  < vis.right  ? r.right  : vis.right,
                       r.bottom < vis.bottom ? r.bottom : vis.bottom);
    return (o.right <= o.left || o.bottom <= o.top) ? ocg_draw_rf(0, 0, 0, 0) : o;
}

void ocg_prefs_draw_notify_prefs(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_rectf body = reg;   /* the frame drew the title bar (ocg_modal_frame) */
    ocg_draw_ovl_use(OCG_OVL_NOTIFY);
    g_n_notify_hits = 0;

    /* The WHOLE body scrolls, not just the channel list at the end.
     *
     * The card's content is a fixed ~420 DIP tall and the card is clamped to the
     * window, whose DIP extent shrinks in inverse proportion to DPI — so at 240
     * DPI a default-sized window leaves ~310 DIP of body and everything from the
     * weekday rows down was simply drawn outside the clip. It was never a
     * scaling bug: the layout math is DIP and DPI-independent (gfx and sdltext
     * apply the DPI as the scene scale). The card just had no way to reach content
     * taller than the window, which is the exact problem ocg_draw_ovl_begin() already
     * solved for every other list overlay. */
    float top = ocg_draw_ovl_begin(rt, reg, g_notify_content_h);
    body.top = top;

    /* Keyword alerts and priority people (REQ-135), above the per-channel list
     * for the same reason the default is: they are rules that cut ACROSS the
     * rows below, not another row. Slack keeps them on this screen too. */
    {
        /* Same stacking rule as the level rows, for the same reason: the Edit
         * button reserved a flat strip on the right whatever the card's width,
         * so at 240 DPI the sentence explaining what keywords DO was cut to
         * "None: messages con\u2026". Below the text, the sentence gets the card. */
        int estack = notify_edit_stacked(body);
        float er   = estack ? body.right - 20 : body.right - OCG_UIS(140);
        float dw   = er - (body.left + 20);
        float y0 = body.top;
        char kw[256] = "";
        for (uint8_t i = 0; i < m->n_kw_terms; i++) {
            if (kw[0]) strncat(kw, ", ", sizeof kw - strlen(kw) - 1);
            strncat(kw, m->kw_terms[i], sizeof kw - strlen(kw) - 1);
        }
        /* These two lines say what the setting DOES, and they are the first thing
         * a narrow card threw away. They wrap now, and the block's height is
         * measured from the wrap rather than fixed at one line. */
        const char *kwtext = kw[0] ? kw
            : "None: messages containing a keyword notify you like a mention.";
        float kwh = ocg_draw_text_height(kwtext, ocg_draw_meta_w(), dw);
        if (kwh < 20) kwh = 20;
        float kwblk = estack ? 18 + kwh + 34 : 18 + kwh + 6;
        ocg_draw_text(rt, "My keywords", ocg_draw_ui_b(),
                  ocg_draw_rf(body.left + 20, y0, er, y0 + 20), OCG_COL_TEXT);
        ocg_draw_text(rt, kwtext, ocg_draw_meta_w(), ocg_draw_rf(body.left + 20, y0 + 18, er, y0 + 18 + kwh),
                  kw[0] ? OCG_COL_MUTED : OCG_COL_FAINT);
        g_notify_kw_btn = estack
            ? ocg_draw_rf(body.left + 20, y0 + 22 + kwh, body.left + 20 + OCG_UIS(96), y0 + 48 + kwh)
            : ocg_draw_rf(body.right - OCG_UIS(120), y0 + 2, body.right - OCG_UIS(24), y0 + 28);
        ocg_draw_fill_round(rt, g_notify_kw_btn, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_notify_kw_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Edit", ocg_draw_meta(), g_notify_kw_btn, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;

        float y1 = y0 + kwblk;
        char vips[256] = "";
        for (uint8_t i = 0; i < m->n_pri_people; i++) {
            const char *nm = oca_model_user_name((oca_model *)m, m->pri_people[i]);
            if (!nm || !nm[0]) continue;
            if (vips[0]) strncat(vips, ", ", sizeof vips - strlen(vips) - 1);
            strncat(vips, nm, sizeof vips - strlen(vips) - 1);
        }
        const char *viptext = vips[0] ? vips
            : "None: they reach you through a level and a pause, never a mute.";
        float viph = ocg_draw_text_height(viptext, ocg_draw_meta_w(), dw);
        if (viph < 20) viph = 20;
        float vipblk = estack ? 18 + viph + 34 : 18 + viph + 6;
        ocg_draw_text(rt, "Priority people", ocg_draw_ui_b(),
                  ocg_draw_rf(body.left + 20, y1, er, y1 + 20), OCG_COL_TEXT);
        ocg_draw_text(rt, viptext, ocg_draw_meta_w(), ocg_draw_rf(body.left + 20, y1 + 18, er, y1 + 18 + viph),
                  vips[0] ? OCG_COL_MUTED : OCG_COL_FAINT);
        g_notify_vip_btn = estack
            ? ocg_draw_rf(body.left + 20, y1 + 22 + viph, body.left + 20 + OCG_UIS(96), y1 + 48 + viph)
            : ocg_draw_rf(body.right - OCG_UIS(120), y1 + 2, body.right - OCG_UIS(24), y1 + 28);
        ocg_draw_fill_round(rt, g_notify_vip_btn, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_notify_vip_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Edit", ocg_draw_meta(), g_notify_vip_btn, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;

        /* Muted people: whom I have stopped hearing from. Nothing of theirs
         * notifies me or counts as unread, and their messages show folded away;
         * Edit takes a name off to unmute them. */
        float y2 = y1 + vipblk;
        char muted[256] = "";
        for (uint16_t i = 0; i < m->n_muted_users; i++) {
            const char *nm = oca_model_user_name((oca_model *)m, m->muted_users[i]);
            if (!nm || !nm[0]) continue;
            if (muted[0]) strncat(muted, ", ", sizeof muted - strlen(muted) - 1);
            strncat(muted, nm, sizeof muted - strlen(muted) - 1);
        }
        const char *mutetext = muted[0] ? muted
            : "None: mute someone from their profile or a message of theirs.";
        float muteh = ocg_draw_text_height(mutetext, ocg_draw_meta_w(), dw);
        if (muteh < 20) muteh = 20;
        float muteblk = estack ? 18 + muteh + 34 : 18 + muteh + 6;
        ocg_draw_text(rt, "Muted people", ocg_draw_ui_b(), ocg_draw_rf(body.left + 20, y2, er, y2 + 20), OCG_COL_TEXT);
        ocg_draw_text(rt, mutetext, ocg_draw_meta_w(), ocg_draw_rf(body.left + 20, y2 + 18, er, y2 + 18 + muteh),
                  muted[0] ? OCG_COL_MUTED : OCG_COL_FAINT);
        g_notify_mute_btn = estack
            ? ocg_draw_rf(body.left + 20, y2 + 22 + muteh, body.left + 20 + OCG_UIS(96), y2 + 48 + muteh)
            : ocg_draw_rf(body.right - OCG_UIS(120), y2 + 2, body.right - OCG_UIS(24), y2 + 28);
        ocg_draw_fill_round(rt, g_notify_mute_btn, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_notify_mute_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Edit", ocg_draw_meta(), g_notify_mute_btn, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;

        /* Blocked people: who cannot start a conversation with me, and whose
         * direct messages I do not get. Edit takes a name off to unblock. */
        float yb = y2 + muteblk;
        char blocked[256] = "";
        for (uint16_t i = 0; i < m->n_blocks; i++) {
            const char *nm = oca_model_user_name((oca_model *)m, m->blocks[i]);
            if (!nm || !nm[0]) continue;
            if (blocked[0]) strncat(blocked, ", ", sizeof blocked - strlen(blocked) - 1);
            strncat(blocked, nm, sizeof blocked - strlen(blocked) - 1);
        }
        const char *bltext = blocked[0] ? blocked
            : "None: block someone from their profile or a message of theirs.";
        float blh = ocg_draw_text_height(bltext, ocg_draw_meta_w(), dw);
        if (blh < 20) blh = 20;
        float blblk = estack ? 18 + blh + 34 : 18 + blh + 6;
        ocg_draw_text(rt, "Blocked people", ocg_draw_ui_b(), ocg_draw_rf(body.left + 20, yb, er, yb + 20), OCG_COL_TEXT);
        ocg_draw_text(rt, bltext, ocg_draw_meta_w(), ocg_draw_rf(body.left + 20, yb + 18, er, yb + 18 + blh),
                  blocked[0] ? OCG_COL_MUTED : OCG_COL_FAINT);
        g_notify_block_btn = estack
            ? ocg_draw_rf(body.left + 20, yb + 22 + blh, body.left + 20 + OCG_UIS(96), yb + 48 + blh)
            : ocg_draw_rf(body.right - OCG_UIS(120), yb + 2, body.right - OCG_UIS(24), yb + 28);
        ocg_draw_fill_round(rt, g_notify_block_btn, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_notify_block_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Edit", ocg_draw_meta(), g_notify_block_btn, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;

        /* Who may start a new direct conversation with me: one switch, which
         * leaves every conversation already started as it is. */
        float y3 = yb + blblk;
        const char *dptext = m->dm_privacy == OCW_DM_PRIVACY_NOBODY
            ? "Nobody: no one can start a new direct conversation with you."
            : "Anyone in the workspace can start a direct conversation with you.";
        float dph = ocg_draw_text_height(dptext, ocg_draw_meta_w(), dw);
        if (dph < 20) dph = 20;
        float dpblk = estack ? 18 + dph + 34 : 18 + dph + 6;
        ocg_draw_text(rt, "Direct messages", ocg_draw_ui_b(), ocg_draw_rf(body.left + 20, y3, er, y3 + 20), OCG_COL_TEXT);
        ocg_draw_text(rt, dptext, ocg_draw_meta_w(), ocg_draw_rf(body.left + 20, y3 + 18, er, y3 + 18 + dph), OCG_COL_MUTED);
        g_notify_dmpriv_btn = estack
            ? ocg_draw_rf(body.left + 20, y3 + 22 + dph, body.left + 20 + OCG_UIS(120), y3 + 48 + dph)
            : ocg_draw_rf(body.right - OCG_UIS(120), y3 + 2, body.right - OCG_UIS(24), y3 + 28);
        ocg_draw_fill_round(rt, g_notify_dmpriv_btn, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_notify_dmpriv_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, m->dm_privacy == OCW_DM_PRIVACY_NOBODY ? "Allow anyone" : "Allow nobody", ocg_draw_meta(),
                  g_notify_dmpriv_btn, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;

        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y3 + dpblk, body.right - 20, y3 + dpblk + 1), OCG_COL_BORDER);
        body.top = y3 + dpblk + 10;
    }

    /* The daily recap (REQ-310): the channels chosen from their menus, and
     * when it comes; Edit sets the time and the days. Only where summaries are. */
    g_notify_recap_btn = ocg_draw_rf(0, 0, 0, 0);
    if (oca_model_summarize_available(m)) {
        float y0 = body.top;
        char line[600] = "", when[64];
        for (uint8_t i = 0; i < m->recap_n; i++) {
            const oca_channel *rc = oca_model_channel((oca_model *)m, m->recap_ch[i]);
            if (!rc || !rc->name) continue;
            size_t at = strlen(line);
            snprintf(line + at, sizeof line - at, "%s#%s", at ? ", " : "", rc->name);
        }
        ocg_prefs_recap_when(m->recap_time, m->recap_days, when, sizeof when);
        char text[700];
        if (line[0]) snprintf(text, sizeof text, "%s \xC2\xB7 %s", line, when);
        else snprintf(text, sizeof text, "None: add a channel from its menu, with Add to my daily recap. %s", when);
        float er = body.right - OCG_UIS(140);
        float th = ocg_draw_text_height(text, ocg_draw_meta_w(), er - (body.left + 20));
        if (th < 20) th = 20;
        ocg_draw_text(rt, "Daily recap", ocg_draw_ui_b(), ocg_draw_rf(body.left + 20, y0, er, y0 + 20), OCG_COL_TEXT);
        ocg_rectf tr = ocg_draw_rf(body.left + 20, y0 + 18, er, y0 + 18 + th);
        ocg_draw_text(rt, text, ocg_draw_meta_w(), tr, line[0] ? OCG_COL_MUTED : OCG_COL_FAINT);
        ocg_draw_control("notify.recap.text", text, tr);
        g_notify_recap_btn = ocg_draw_rf(body.right - OCG_UIS(120), y0 + 2, body.right - OCG_UIS(24), y0 + 28);
        ocg_draw_fill_round(rt, g_notify_recap_btn, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_notify_recap_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Edit", ocg_draw_meta(), g_notify_recap_btn, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        float blk = 18 + th + 10;
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y0 + blk, body.right - 20, y0 + blk + 1), OCG_COL_BORDER);
        body.top = y0 + blk + 10;
    }

    /* Read receipts (REQ-090): whether others see what I have read. Mine
     * alone -- theirs still show -- and nothing at all when the workspace has
     * them off, which this says instead of offering a switch that does nothing. */
    {
        float y0 = body.top;
        g_receipts_hit = ocg_draw_rf(0, 0, 0, 0);
        ocg_draw_text(rt, "Read receipts", ocg_draw_ui_b(), ocg_draw_rf(body.left + 20, y0, body.right - 20, y0 + 20), OCG_COL_TEXT);
        if (!oca_model_receipts_on(m)) {
            ocg_draw_text(rt, "Off for this workspace: nobody sees who has read what.", ocg_draw_meta(),
                      ocg_draw_rf(body.left + 20, y0 + 22, body.right - 20, y0 + 44), OCG_COL_MUTED);
        } else {
            const char *lbl = "Share my read receipts";
            float bw = ocg_draw_text_width(lbl, ocg_draw_meta()) + 22;
            g_receipts_hit = ocg_draw_rf(body.left + 20, y0 + 24, body.left + 20 + bw, y0 + 50);
            ocg_draw_chip_r(rt, g_receipts_hit, lbl, m->share_receipts);
            /* As a control (REQ-290): drawn and clickable, and absent from the tree. */
            ocg_draw_control("prefs.receipts", m->share_receipts ? "Share my read receipts, on" : "Share my read receipts, off",
                             g_receipts_hit);
        }
        body.top = y0 + 60;
    }

    /* The SCHEDULE (REQ-136), in Slack's shape: one row of choices, a time range
     * beside it, and — for Custom — the seven days expanded in place. Inline
     * rather than behind a dialog because that is where Slack keeps it, and
     * because a schedule is read as a week, not as seven separate answers. */
    {
        float y0 = body.top;
        ocg_draw_text(rt, "Allow notifications", ocg_draw_ui_b(),
                  ocg_draw_rf(body.left + 20, y0, body.right - 20, y0 + 20), OCG_COL_TEXT);
        static const char *MODES[4] = { "Any time", "Every day", "Weekdays", "Custom" };
        /* The row WRAPS. Each chip is measured from the scaled font and the row
         * used to advance without ever consulting the card's right edge, so at a
         * large text size the last chip — Custom, the one that opens the whole
         * weekday editor — was laid out past the card and drawn over the shell.
         * It was clickable there, which is why nothing noticed; clamping the hit
         * rectangles to what is painted turned that into a control no sequence of
         * inputs could reach, which is how it was found. */
        float mx = body.left + 20, my = y0 + 24;
        for (int i = 0; i < 4; i++) {
            float bw = ocg_draw_text_width(MODES[i], ocg_draw_meta()) + 22;
            if (mx > body.left + 20 && mx + bw > body.right - 20) {
                mx = body.left + 20;
                my += 34;
            }
            ocg_rectf b = ocg_draw_rf(mx, my, mx + bw, my + 26);
            int on = (m->dnd_mode == i);
            ocg_draw_chip_r(rt, b, MODES[i], on);
            g_sched_mode_hit[i] = b;
            mx = b.right + 8;
        }
        float ny = my + 34;
        /* Whose schedule this is (REQ-136): the workspace's default, followed
         * until a choice above makes it your own, or your own, with the way
         * back to the default when the workspace has one. */
        g_sched_default_hit = ocg_draw_rf(0, 0, 0, 0);
        if (m->dnd_default) {
            ocg_draw_text(rt, "Workspace default. Change it to make it your own.", ocg_draw_meta(),
                      ocg_draw_rf(body.left + 20, ny, body.right - 20, ny + 20), OCG_COL_MUTED);
            ny += 26;
        } else if (oca_model_has_default_quiet_hours(m)) {
            ocg_draw_text(rt, "Your own.", ocg_draw_meta(), ocg_draw_rf(body.left + 20, ny, body.left + 100, ny + 26), OCG_COL_MUTED);
            float bw = ocg_draw_text_width("Use the workspace default", ocg_draw_meta()) + 22;
            g_sched_default_hit = ocg_draw_rf(body.left + 100, ny, body.left + 100 + bw, ny + 26);
            ocg_draw_chip_r(rt, g_sched_default_hit, "Use the workspace default", 0);
            ny += 34;
        }
        for (int i = 0; i < 7; i++) {
            g_sched_day_chk[i] = ocg_draw_rf(0, 0, 0, 0);
            g_sched_day_hit[i][0] = g_sched_day_hit[i][1] = ocg_draw_rf(0, 0, 0, 0);
        }
        g_sched_base_hit[0] = g_sched_base_hit[1] = ocg_draw_rf(0, 0, 0, 0);

        if (m->dnd_mode == OCW_DND_EVERY_DAY || m->dnd_mode == OCW_DND_WEEKDAYS) {
            char t0[16], t1[16];
            ocg_ui_sched_time_label(m->allow_start_min, t0, sizeof t0);
            ocg_ui_sched_time_label(m->allow_end_min,   t1, sizeof t1);
            ocg_draw_text(rt, "from", ocg_draw_meta(), ocg_draw_rf(body.left + 20, ny, body.left + 56, ny + 26), OCG_COL_MUTED);
            g_sched_base_hit[0] = ocg_field_time_field(rt, body.left + 58, ny, t0);
            ocg_draw_text(rt, "to", ocg_draw_meta(), ocg_draw_rf(g_sched_base_hit[0].right + 10, ny,
                                           g_sched_base_hit[0].right + 34, ny + 26), OCG_COL_MUTED);
            g_sched_base_hit[1] = ocg_field_time_field(rt, g_sched_base_hit[0].right + 36, ny, t1);
            ny += 34;
        } else if (m->dnd_mode == OCW_DND_CUSTOM) {
            static const char *DAYS[7] = { "Sunday", "Monday", "Tuesday", "Wednesday",
                                           "Thursday", "Friday", "Saturday" };
            ocw_schedule_day days[7];
            ocg_prefs_sched_days_from_model(m, days);
            /* Monday first, as a working week is read — the storage is Sunday-first
             * because strftime's %w is, and those are different questions. */
            static const int ORDER[7] = { 1, 2, 3, 4, 5, 6, 0 };
            for (int k = 0; k < 7; k++) {
                int d = ORDER[k];
                ocg_draw_text(rt, DAYS[d], ocg_draw_ui(), ocg_draw_rf(body.left + 20, ny, body.left + 120, ny + 26),
                          OCG_COL_TEXT);
                /* The same checkbox the form fields draw — box, fill, and the ✓
                 * glyph. There is no check in the icon set, and the send arrow I
                 * reached for first read as a paper plane in a tick's place. */
                ocg_rectf chk = ocg_draw_rf(body.left + 124, ny + 3, body.left + 144, ny + 23);
                ocg_draw_fill_round(rt, chk, OCG_R_CONTROL, days[d].enabled ? OCG_COL_ACCENT : OCG_COL_INPUT);
                if (!days[d].enabled) ocg_draw_stroke_round(rt, chk, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                if (days[d].enabled) {
                    ocg_draw_meta()->align = ST_ALIGN_CENTER;
                    ocg_draw_text(rt, "\u2713", ocg_draw_meta(), chk, OCG_COL_ON_ACCENT);
                    ocg_draw_meta()->align = ST_ALIGN_LEFT;
                }
                g_sched_day_chk[d] = chk;
                if (days[d].enabled) {
                    char t0[16], t1[16];
                    ocg_ui_sched_time_label(days[d].start_min, t0, sizeof t0);
                    ocg_ui_sched_time_label(days[d].end_min,   t1, sizeof t1);
                    g_sched_day_hit[d][0] = ocg_field_time_field(rt, body.left + 152, ny, t0);
                    ocg_draw_text(rt, "\u2013", ocg_draw_meta(),
                              ocg_draw_rf(g_sched_day_hit[d][0].right + 6, ny,
                                 g_sched_day_hit[d][0].right + 20, ny + 26), OCG_COL_MUTED);
                    g_sched_day_hit[d][1] = ocg_field_time_field(rt, g_sched_day_hit[d][0].right + 22, ny, t1);
                } else {
                    ocg_draw_text(rt, "No notifications", ocg_draw_meta(),
                              ocg_draw_rf(body.left + 152, ny, body.right - 20, ny + 26), OCG_COL_FAINT);
                }
                ny += 30;
            }
        }
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, ny + 6, body.right - 20, ny + 7), OCG_COL_BORDER);
        body.top = ny + 16;
    }

    /* REQ-134: the level every channel WITHOUT its own row takes. It sits above
     * the list, and outside the scroller, because it is the thing the rows below
     * are exceptions to — a default you have to scroll to find reads as row zero
     * of the list instead of as the rule. cid=0 marks it in the hit table. */
    {
        float rowh0 = notify_rowh(body), y0 = body.top;
        float lr = notify_label_right(body);
        /* The title and its caption keep the ONE-line height whether or not the
         * chips stack; stacking adds a line below them, it does not stretch the
         * two lines that were already there. */
        ocg_draw_text(rt, "Default for all channels", ocg_draw_ui_b(),
                  ocg_draw_rf(body.left + 20, y0, lr, y0 + OCG_UIS(38)), OCG_COL_TEXT);
        notify_chips(rt, body, y0, rowh0, 0, m->notify_default);
        ocg_draw_text(rt, "Channels listed below override this.", ocg_draw_meta(),
                  ocg_draw_rf(body.left + 20, y0 + OCG_UIS(38) - 16, lr, y0 + OCG_UIS(38) + 4),
                  OCG_COL_FAINT);
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y0 + rowh0 + 6, body.right - 20, y0 + rowh0 + 7), OCG_COL_BORDER);
        body.top += rowh0 + 16;
    }

    float rowh = notify_rowh(body);
    float y = body.top;
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        /* Cull against the visible region, and NEVER break out of the loop: the
         * running y is what measures the content, so stopping early would report
         * a height that ends at the fold and the scroll would clamp to it. */
        if (y + rowh >= reg.top && y <= reg.bottom) {
            char label[128];
            ocg_ui_channel_label(m, c, label, sizeof label);
            ocg_draw_text(rt, label, ocg_draw_ui(),
                      ocg_draw_rf(body.left + 20, y, notify_label_right(body), y + OCG_UIS(38)), OCG_COL_TEXT);
            notify_chips(rt, body, y, rowh, c->channel_id, c->notify_level);
            ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 20, y + rowh), OCG_COL_BORDER);
        }
        y += rowh;
    }
    /* Measured from the unscrolled origin, so the height is the content's own and
     * does not move as it is scrolled. */
    g_notify_content_h = y - top;
    ocg_draw_ovl_end(rt, reg);

    /* Everything above published hit rectangles as it drew, including rows the
     * clip discarded. Confine them all to what was painted. Listed explicitly
     * rather than swept, because a rectangle this pass forgets is exactly the
     * silent mis-set this item is about. */
    g_notify_kw_btn  = hit_visible(g_notify_kw_btn,  reg);
    g_notify_vip_btn = hit_visible(g_notify_vip_btn, reg);
    g_notify_mute_btn = hit_visible(g_notify_mute_btn, reg);
    g_notify_recap_btn = hit_visible(g_notify_recap_btn, reg);
    if (g_notify_recap_btn.right > g_notify_recap_btn.left) ocg_draw_control("notify.recap", "Edit the daily recap", g_notify_recap_btn);
    g_notify_block_btn = hit_visible(g_notify_block_btn, reg);
    g_notify_dmpriv_btn = hit_visible(g_notify_dmpriv_btn, reg);
    for (int i = 0; i < 4; i++) g_sched_mode_hit[i] = hit_visible(g_sched_mode_hit[i], reg);
    g_sched_default_hit = hit_visible(g_sched_default_hit, reg);
    g_receipts_hit = hit_visible(g_receipts_hit, reg);
    for (int i = 0; i < 2; i++) g_sched_base_hit[i] = hit_visible(g_sched_base_hit[i], reg);
    for (int d = 0; d < 7; d++) {
        g_sched_day_chk[d]    = hit_visible(g_sched_day_chk[d],    reg);
        g_sched_day_hit[d][0] = hit_visible(g_sched_day_hit[d][0], reg);
        g_sched_day_hit[d][1] = hit_visible(g_sched_day_hit[d][1], reg);
    }
    for (int i = 0; i < g_n_notify_hits; i++)
        g_notify_hits[i].r = hit_visible(g_notify_hits[i].r, reg);

    /* Each of them, as a control (REQ-290), where it was painted: the whole
     * sheet -- levels, lists, who may DM, the schedule -- was drawn and
     * clickable and absent from the tree. The receipts switch publishes itself. */
    {
        static const char *const MODES[4] = { "Any time", "Every day", "Weekdays", "Custom" };
        static const char *const MAID[4]  = { "off", "everyday", "weekdays", "custom" };
        static const char *const DAYN[7]  = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
        char aid[64], nm[160];
        if (g_notify_kw_btn.right > g_notify_kw_btn.left)       ocg_draw_control("notify.keywords", "Edit my keywords", g_notify_kw_btn);
        if (g_notify_vip_btn.right > g_notify_vip_btn.left)     ocg_draw_control("notify.priority", "Edit priority people", g_notify_vip_btn);
        if (g_notify_mute_btn.right > g_notify_mute_btn.left)   ocg_draw_control("notify.muted", "Edit muted people", g_notify_mute_btn);
        if (g_notify_block_btn.right > g_notify_block_btn.left) ocg_draw_control("notify.blocked", "Edit blocked people", g_notify_block_btn);
        if (g_notify_dmpriv_btn.right > g_notify_dmpriv_btn.left)
            ocg_draw_control("notify.dmprivacy", m && m->dm_privacy == OCW_DM_PRIVACY_NOBODY ? "Allow anyone" : "Allow nobody", g_notify_dmpriv_btn);
        for (int i = 0; i < 4; i++) {
            if (g_sched_mode_hit[i].right <= g_sched_mode_hit[i].left) continue;
            snprintf(aid, sizeof aid, "notify.schedule.%s", MAID[i]);
            snprintf(nm, sizeof nm, "Schedule: %s%s", MODES[i], m && m->dnd_mode == i ? ", selected" : "");
            ocg_draw_control(aid, nm, g_sched_mode_hit[i]);
        }
        if (g_sched_default_hit.right > g_sched_default_hit.left) ocg_draw_control("notify.schedule.default", "Use the workspace default", g_sched_default_hit);
        if (g_sched_base_hit[0].right > g_sched_base_hit[0].left) ocg_draw_control("notify.schedule.from", "Allowed from", g_sched_base_hit[0]);
        if (g_sched_base_hit[1].right > g_sched_base_hit[1].left) ocg_draw_control("notify.schedule.to", "Allowed until", g_sched_base_hit[1]);
        for (int d = 0; d < 7; d++) {
            if (g_sched_day_chk[d].right > g_sched_day_chk[d].left) {
                snprintf(aid, sizeof aid, "notify.day.%d", d);
                snprintf(nm, sizeof nm, "%s", DAYN[d]);
                ocg_draw_control(aid, nm, g_sched_day_chk[d]);
            }
            for (int k = 0; k < 2; k++) {
                if (g_sched_day_hit[d][k].right <= g_sched_day_hit[d][k].left) continue;
                snprintf(aid, sizeof aid, "notify.day.%d.%s", d, k ? "to" : "from");
                snprintf(nm, sizeof nm, "%s %s", DAYN[d], k ? "until" : "from");
                ocg_draw_control(aid, nm, g_sched_day_hit[d][k]);
            }
        }
        for (int i = 0; i < g_n_notify_hits; i++) {
            if (g_notify_hits[i].r.right <= g_notify_hits[i].r.left) continue;
            const oca_channel *lc = (m && g_notify_hits[i].cid) ? oca_model_channel((oca_model *)m, g_notify_hits[i].cid) : NULL;
            snprintf(aid, sizeof aid, "notify.level.%llu.%d", (unsigned long long)g_notify_hits[i].cid, (int)g_notify_hits[i].level);
            snprintf(nm, sizeof nm, "%s%s: %s", g_notify_hits[i].cid ? "#" : "Default for all channels",
                     g_notify_hits[i].cid ? (lc && lc->name ? lc->name : "conversation") : "", g_notify_levels[g_notify_hits[i].level]);
            ocg_draw_control(aid, nm, g_notify_hits[i].r);
        }
    }
}

void ocg_prefs_nav_conversation(ocg_window *hwnd, int delta, int unread_only) {
    const oca_model *m = ocg_ui_model();
    if (!m || !m->n_channels) return;
    oca_sidebar_opts o = (*ocg_menu_sb());
    if (ocg_ui_view() == OCG_VIEW_DMS) { o.collapsed[OCA_SB_CHANNELS] = 1; o.collapsed[OCA_SB_STARRED] = 1; o.collapsed[OCA_SB_PINNED] = 1; }
    snprintf(o.find, sizeof o.find, "%s", g_find_filter);
    size_t cap = m->n_channels + OCA_SB_SECTIONS + 2;
    oca_sidebar_row *rows = malloc(cap * sizeof *rows);
    if (!rows) return;
    size_t n = oca_model_sidebar(m, &o, rows, cap);

    /* Collapse to selectable rows only: headers are not destinations. */
    uint64_t ids[256]; int nids = 0, cur = -1;
    for (size_t i = 0; i < n && nids < 256; i++) {
        if (rows[i].is_header || !rows[i].channel_id) continue;
        if (unread_only && rows[i].unread <= 0 && rows[i].channel_id != ocg_ui_sel()) continue;
        if (rows[i].channel_id == ocg_ui_sel()) cur = nids;
        ids[nids++] = rows[i].channel_id;
    }
    free(rows);
    if (nids == 0) return;

    int next;
    if (cur < 0) next = (delta > 0) ? 0 : nids - 1;
    else         next = ((cur + delta) % nids + nids) % nids;   /* wrap */
    if (ids[next] == ocg_ui_sel() && nids == 1) return;
    ocg_ui_select_channel(ids[next]);
    ocg_composer_layout_composer(hwnd);
    ocg_ui_invalidate();
}

/* One preference row: a label, a sub-label, and a segmented set of choices on
 * the right. Returns the y for the next row. */
static float pref_row(ocg_gfx *rt, ocg_rectf body, float y, int row,
                      const char *label, const char *hint,
                      const char *const *opts, int n_opts, int cur) {
    /* The CHIPS are measured first, and the label and hint then run to their left
     * edge. A fixed inset (it was `body.right - 210`) clipped the hint mid-word the
     * moment a row had four choices instead of two — "use zoom f", "not t". The
     * chip row's width is knowable; a magic number is not. */
    /* A label that will not fit beside its chips is not cut to "New mess...":
     * the chips go on a line of their own under it, right-aligned as ever, and
     * the hint under them. */
    float chips_w = 0;
    for (int i = 0; i < n_opts; i++) chips_w += ocg_draw_text_width(opts[i], ocg_draw_meta()) + 26 + (i ? 6 : 0);
    int stacked = ocg_draw_text_width(label, ocg_draw_ui_b()) > (body.right - 24 - chips_w - 12) - (body.left + 24);
    float cy = stacked ? y + 28 : y;          /* the chips' line */
    float bx = body.right - 24;
    float chips_left = body.right - 24;
    for (int i = n_opts - 1; i >= 0; i--) {
        float w = ocg_draw_text_width(opts[i], ocg_draw_meta()) + 26;
        ocg_rectf b = ocg_draw_rf(bx - w, cy + 2, bx, cy + 28);
        int on = (i == cur);
        ocg_draw_chip_r(rt, b, opts[i], on);
        if (g_n_pref_hits < (int)(sizeof g_pref_hits / sizeof g_pref_hits[0])) {
            g_pref_hits[g_n_pref_hits].r = b;
            g_pref_hits[g_n_pref_hits].row = row;
            g_pref_hits[g_n_pref_hits].val = i;
            g_pref_hits[g_n_pref_hits].label = label;
            g_pref_hits[g_n_pref_hits].text = opts[i];
            g_pref_hits[g_n_pref_hits].on = on;
            g_n_pref_hits++;
        }
        bx = b.left - 6;
        chips_left = b.left;
    }
    ocg_draw_text(rt, label, ocg_draw_ui_b(), ocg_draw_rf(body.left + 24, y, stacked ? body.right - 24 : chips_left - 12, y + 22), OCG_COL_TEXT);
    /* The hint runs the FULL width, BELOW the chips, and wraps.
     *
     * It used to share the label's line box -- capped at the chips' left edge
     * and clipped to one line -- so a row with four choices left it a narrow
     * column and it ellipsized mid-sentence: "Follows your account, not this
     * machi...". Shortening the copy was the alternative and was rejected: it
     * fixes the sentences that exist today and breaks again at the next larger
     * text size, because the width the hint gets shrinks as the chips grow.
     *
     * The row's height is MEASURED from the wrapped text rather than fixed at
     * 62, so a hint that needs two lines gets two. `g_prefs_content_h` is
     * accumulated from the returned y, so the scroll extent follows for free. */
    float hint_h = 0;
    if (hint && hint[0]) {
        float hw = (body.right - 24) - (body.left + 24);
        hint_h = ocg_draw_text_height(hint, ocg_draw_meta_w(), hw);
        ocg_draw_text(rt, hint, ocg_draw_meta_w(),
                  ocg_draw_rf(body.left + 24, cy + 30, body.right - 24, cy + 30 + hint_h),
                  OCG_COL_FAINT);
    }
    float rule = cy + 30 + hint_h + 8;
    ocg_draw_fill(rt, ocg_draw_rf(body.left + 24, rule, body.right - 24, rule + 1), OCG_COL_BORDER);
    return rule + 15;
}

/* Notifications' email rows; where the server sends none, or the workspace has a
 * kind off, the row says so in place of its choices. */
static float email_rows(ocg_gfx *rt, ocg_rectf body, float y) {
    const ocw_email_prefs *p = email_prefs();
    static const char *DELAY[5] = { "Off", "10 min", "30 min", "1 hour", "4 hours" }, *DAYS[4] = { "Off", "Weekdays", "Every day", "Mondays" };
    static const char *T24[4] = { "07:00", "08:00", "12:00", "17:00" }, *T12[4] = { "7 AM", "8 AM", "12 PM", "5 PM" }, *ONOFF[2] = { "Off", "On" };
    const char *label = "Email me about unread mentions and messages";
    int cur = p->mentions ? -1 : 0;
    if (!(p->levels & OCW_EMAIL_PROVIDER)) return pref_row(rt, body, y, PREF_ROW_EMAIL_MENTIONS, "Email", "Email isn't set up on this workspace.", NULL, 0, -1);
    for (int i = 1; i < 5; i++) if (p->mentions && p->delay_min == EMAIL_DELAY[i]) cur = i;
    if (p->levels & OCW_EMAIL_WS_MENTIONS)
        y = pref_row(rt, body, y, PREF_ROW_EMAIL_MENTIONS, label, "When you haven't read a mention or direct message after this long. It says who and where, never what was written.", DELAY, 5, cur);
    else y = pref_row(rt, body, y, PREF_ROW_EMAIL_MENTIONS, label, "Your workspace doesn't email about mentions.", NULL, 0, -1);
    cur = p->digest ? -1 : 0;
    for (int i = 1; i < 4; i++) if (p->digest && p->digest_days == EMAIL_DAYS[i]) cur = i;
    if (p->levels & OCW_EMAIL_WS_DIGEST) {
        y = pref_row(rt, body, y, PREF_ROW_EMAIL_DIGEST, "Email me a digest", "What you have unread: mentions, direct messages and starred channels. None comes when there is nothing.", DAYS, 4, cur);
        cur = -1;
        for (int i = 0; i < 4; i++) if (p->digest_min == EMAIL_TIME[i]) cur = i;
        if (p->digest) y = pref_row(rt, body, y, PREF_ROW_EMAIL_TIME, "Digest time", "In your own time zone.", ocg_ui_pref_time24() ? T24 : T12, 4, cur);
    } else y = pref_row(rt, body, y, PREF_ROW_EMAIL_DIGEST, "Email me a digest", "Your workspace doesn't send digests.", NULL, 0, -1);
    return pref_row(rt, body, y, PREF_ROW_EMAIL_SIGNIN, "Email me about a new device", "When your account signs in on a device it hasn't used in 90 days.", ONOFF, 2, p->new_signin ? 1 : 0);
}

const char *ocg_prefs_pref_row_aid(int row) {
    for (size_t i = 0; i < sizeof g_pref_row_aids / sizeof g_pref_row_aids[0]; i++)
        if (g_pref_row_aids[i].row == row) return g_pref_row_aids[i].aid;
    return NULL;
}

/* One of Accessibility's rows set to choice `v`: the one path the rows' clicks
 * take. 0 when `row` is not one of them. Saved by the caller (Save), as every
 * other row is. */
static int spoken_pref_set(int row, int v) {
    v = v ? 1 : 0;
    switch (row) {
    case PREF_ROW_SAY_SENDER:    g_pref_spoken.sender = v; break;
    case PREF_ROW_SAY_TIME:      g_pref_spoken.time = v; break;
    case PREF_ROW_SAY_REACTIONS: g_pref_spoken.reactions = v; break;
    case PREF_ROW_SAY_REPLIES:   g_pref_spoken.replies = v; break;
    case PREF_ROW_SAY_ORDER:     g_pref_spoken.text_first = v; break;
    case PREF_ROW_ANNOUNCE_NEW:  g_pref_announce_new = v; break;
    case PREF_ROW_ALT_REMIND:    ocg_ui_pref_alt_remind_set(v); break;
    default: return 0;
    }
    return 1;
}

static int nav_listed(const oca_model *m, int j) {
    if (j < 0 || j >= ocg_ui_rail()->n) return 0;
    if (!strcmp(ocg_ui_rail()->v[j].name, "admin")) return m && ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
    return 1;
}

const char *ocg_prefs_nav_label(const char *name) {
    for (int i = 0; i < OCG_RAIL_N_ITEMS; i++) if (!strcmp(ocg_ui_rail_items[i].name, name)) return ocg_ui_rail_items[i].label;
    return name;
}

/* The neighbour a Move swaps with: the next listed row up or down, never Home. */
static int nav_neighbour(const oca_model *m, int j, int dir) {
    for (int k = j + dir; k > 0 && k < ocg_ui_rail()->n; k += dir) if (nav_listed(m, k)) return k;
    return -1;
}

void ocg_prefs_nav_pref_act(int j, int kind) {
    const oca_model *m = ocg_ui_model();
    if (!nav_listed(m, j) || j == 0) return;           /* Home: not hidden, not moved */
    if (kind == 0) { ocg_ui_rail()->v[j].shown = !ocg_ui_rail()->v[j].shown; ocg_ui_invalidate(); return; }
    int k = nav_neighbour(m, j, kind == 1 ? -1 : 1);
    if (k < 0) return;
    oca_rail_view t = ocg_ui_rail()->v[j]; ocg_ui_rail()->v[j] = ocg_ui_rail()->v[k]; ocg_ui_rail()->v[k] = t;
    ocg_ui_invalidate();
}

static float pref_nav_group(ocg_gfx *rt, ocg_rectf body, float y) {
    const oca_model *m = ocg_ui_model();
    for (int j = 0; j < OCA_RAIL_MAX; j++) {
        g_nav_show[j] = g_nav_up[j] = g_nav_dn[j] = ocg_draw_rf(0, 0, 0, 0);
        g_nav_up_on[j] = g_nav_dn_on[j] = 0;
    }
    if (!ocg_ui_rail()->n) {                                   /* not read yet: the table's order */
        const char *names[OCG_RAIL_N_ITEMS];
        ocg_ui_rail_names(names);
        oca_rail_opts_default(ocg_ui_rail(), names, OCG_RAIL_N_ITEMS);
    }
    if (g_nav_jump) {                  /* its top at the top of the rows */
        g_nav_jump = 0;
        ocg_draw_ovl_scroll_set(ocg_draw_ovl_scroll() + (y - (body.top + 14)));
        ocg_ui_invalidate();
    }
    const char *hint = "The views on the left rail, in your order. A hidden view is still in the "
                       "command palette (Ctrl+K).";
    ocg_draw_text(rt, "Navigation", ocg_draw_ui_b(), ocg_draw_rf(body.left + 24, y, body.right - 24, y + 22), OCG_COL_TEXT);
    float hw = (body.right - 24) - (body.left + 24);
    float hint_h = ocg_draw_text_height(hint, ocg_draw_meta_w(), hw);
    ocg_draw_text(rt, hint, ocg_draw_meta_w(), ocg_draw_rf(body.left + 24, y + 30, body.right - 24, y + 30 + hint_h), OCG_COL_FAINT);
    y += 30 + hint_h + 8;
    float rowh = OCG_UIS(34.0f), box = OCG_UIS(16.0f), bw = OCG_UIS(84.0f);
    for (int j = 0; j < ocg_ui_rail()->n; j++) {
        if (!nav_listed(m, j)) continue;
        int home = (j == 0);
        float cy = y + rowh / 2;
        ocg_rectf chk = ocg_draw_rf(body.left + 24, cy - box / 2, body.left + 24 + box, cy + box / 2);
        if (ocg_ui_rail()->v[j].shown) {
            ocg_draw_fill_round(rt, chk, OCG_R_CONTROL, home ? OCG_COL_FAINT : OCG_COL_ACCENT);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "\u2713", ocg_draw_meta(), chk, OCG_COL_ON_ACCENT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        } else {
            ocg_draw_stroke_round(rt, chk, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        }
        char lbl[64];
        snprintf(lbl, sizeof lbl, "%s%s", ocg_prefs_nav_label(ocg_ui_rail()->v[j].name), home ? "  (always shown)" : "");
        ocg_draw_text(rt, lbl, ocg_draw_ui(), ocg_draw_rf(chk.right + OCG_UIS(10.0f), y, body.right - 24 - 2 * bw - 16, y + rowh),
                  home ? OCG_COL_MUTED : OCG_COL_TEXT);
        if (!home) {
            g_nav_show[j] = ocg_draw_rf(chk.left - 4, y, chk.right + OCG_UIS(10.0f) + ocg_draw_text_width(lbl, ocg_draw_ui()), y + rowh);
            int can_up = nav_neighbour(m, j, -1) > 0, can_dn = nav_neighbour(m, j, 1) > 0;
            ocg_rectf up = ocg_draw_rf(body.right - 24 - 2 * bw - 8, y + 4, body.right - 24 - bw - 8, y + rowh - 4);
            ocg_rectf dn = ocg_draw_rf(body.right - 24 - bw, y + 4, body.right - 24, y + rowh - 4);
            const struct { ocg_rectf r; int on; const char *t; } B[2] = { { up, can_up, "Move up" }, { dn, can_dn, "Move down" } };
            for (int b = 0; b < 2; b++) {
                int hot = B[b].on && ocg_draw_in_rect(B[b].r, ocg_draw_mouse_x(), ocg_draw_mouse_y());
                if (hot) ocg_draw_fill_round(rt, B[b].r, OCG_R_CONTROL, OCG_COL_HOVER);
                ocg_draw_stroke_round(rt, B[b].r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, B[b].t, ocg_draw_meta(), B[b].r, B[b].on ? OCG_COL_TEXT : OCG_COL_FAINT);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
            g_nav_up[j] = up; g_nav_up_on[j] = can_up;
            g_nav_dn[j] = dn; g_nav_dn_on[j] = can_dn;
        }
        y += rowh;
    }
    return y + 12;
}

/* The colour-scheme row: each choice is a PAIR — the rail colour and the accent —
 * drawn as one swatch showing both, because that is what you are choosing. Discs
 * rather than named chips: the name of a colour is not the thing being chosen. */
static float pref_accent_row(ocg_gfx *rt, ocg_rectf body, float y) {
    float bx = body.right - 24, swatch_left = body.right - 24;
    for (int i = OCG_SCHEME_COUNT - 1; i >= 0; i--) {
        ocg_rectf b = ocg_draw_rf(bx - 30, y + 2, bx, y + 28);
        float cx = (b.left + b.right) / 2, cy = (b.top + b.bottom) / 2;
        /* The rail is the disc and the accent is the dot on it — the same relation
         * they have on screen, where the accent appears ON the rail. Two half-discs
         * were the alternative and read as a single two-tone colour rather than as
         * a surface and a highlight. */
                ocg_gfx_ellipse(rt, cx, cy, 11, 11, ocg_theme_scheme_rail(i), 1.0f);
                ocg_gfx_ellipse(rt, cx, cy, 5.5f, 5.5f, ocg_theme_scheme_accent(i), 1.0f);
        if (i == ocg_theme_scheme()) {
            /* A ring, not a tick: a tick in the accent colour on the accent colour is
             * invisible, and one in white is invisible on the light swatches. */
                        ocg_gfx_ellipse_stroke(rt, cx, cy, 14, 14, 1.6f, OCG_COL_TEXT, 1.0f);
        }
        if (g_n_pref_hits < (int)(sizeof g_pref_hits / sizeof g_pref_hits[0])) {
            g_pref_hits[g_n_pref_hits].r = b;
            g_pref_hits[g_n_pref_hits].row = PREF_ROW_ACCENT;
            g_pref_hits[g_n_pref_hits].val = i;
            g_pref_hits[g_n_pref_hits].label = "Colour scheme";
            g_pref_hits[g_n_pref_hits].text = ocg_theme_scheme_name(i);
            g_pref_hits[g_n_pref_hits].on = (i == ocg_theme_scheme());
            g_n_pref_hits++;
        }
        bx = b.left - 6;
        swatch_left = b.left;
    }
    /* Same rule as pref_row: label and hint stop where the controls start, so
     * neither can be clipped by a row whose controls are wider than a guess. */
    ocg_draw_text(rt, "Colour scheme", ocg_draw_ui_b(),
              ocg_draw_rf(body.left + 24, y, swatch_left - 12, y + 22), OCG_COL_TEXT);
    {
        char hint[96];
        /* High contrast has a fixed palette of its own: the scheme picked is
         * kept, and applies again when high contrast goes off. */
        if (ocg_theme_high_contrast())
            snprintf(hint, sizeof hint, "%s: does not apply while high contrast is on.",
                     ocg_theme_scheme_name(ocg_theme_scheme()));
        else
            snprintf(hint, sizeof hint, "%s: the sidebar and the accent.",
                     ocg_theme_scheme_name(ocg_theme_scheme()));
        ocg_draw_text(rt, hint, ocg_draw_meta(),
                  ocg_draw_rf(body.left + 24, y + 20, swatch_left - 12, y + 40), OCG_COL_FAINT);
    }
    ocg_draw_fill(rt, ocg_draw_rf(body.left + 24, y + 46, body.right - 24, y + 47), OCG_COL_BORDER);
    return y + 62;
}

void ocg_prefs_draw_prefs(ocg_gfx *rt, ocg_rectf reg) {
    g_n_pref_hits = 0; memset(g_snd_play, 0, sizeof g_snd_play);
    for (int i = 0; i < 6; i++) g_quick_tile[i] = g_quick_clear[i] = ocg_draw_rf(0, 0, 0, 0);

    /* The category column. Inside the frame's content rect, with its own right
     * edge — the same treatment every other second column in the app gets.
     *
     * TWO COLUMNS ONLY WHILE BOTH FIT. The rail reserved a flat 168 DIP whatever
     * the card's width, and the rows pane started after it, so at 240 DPI — where
     * a default-sized window leaves the card about 300 DIP of content — the two
     * were laid out on top of each other: "Appearance" printed through "Theme",
     * the colour swatches through their own label. Below that width the rail
     * becomes a wrapping chip row above the rows it filters, which is the same
     * move the notifications card's mode chips make and costs one line instead of
     * a column. The width is scaled now too: the names are text. */
    /* THE COLUMN IS AS WIDE AS ITS WIDEST NAME. A flat 168 DIP was a guess, and
     * it left the divider some 35 DIP clear of the longest label -- a stripe of
     * empty column that read as the content pane being indented rather than as
     * the rail being roomy. Measured in the BOLD face, which is what a selected
     * name is drawn in and therefore the widest the column ever has to hold. */
    float catw = 0.0f;
    for (int i = 0; i < OCG_PC_COUNT; i++) {
        float w = ocg_draw_text_width(ocg_prefs_pc_name[i], ocg_draw_ui_b());
        if (w > catw) catw = w;
    }
    /* 8 out to the pill and 12 more to the text, the same 12 back out, and the 9
     * the row already keeps clear of the divider. */
    catw += OCG_UIS(41.0f) + OCG_MODAL_PAD;
    int narrow = (reg.right - reg.left) < catw + OCG_UIS(260.0f);
    ocg_rectf body;

    if (narrow) {
        float mx = reg.left, my = reg.top + 6, rowbot = my + 28;
        for (int i = 0; i < OCG_PC_COUNT; i++) {
            float bw = ocg_draw_text_width(ocg_prefs_pc_name[i], ocg_draw_meta()) + 22;
            if (mx > reg.left && mx + bw > reg.right) { mx = reg.left; my += 32; }
            ocg_rectf r = ocg_draw_rf(mx, my, mx + bw, my + 28);
            int on = (i == g_pref_cat);
            ocg_draw_chip_r(rt, r, ocg_prefs_pc_name[i], on);
            g_pref_cats[i] = r;
            mx = r.right + 6;
            rowbot = r.bottom;
        }
        ocg_draw_fill(rt, ocg_draw_rf(reg.left, rowbot + 8, reg.right, rowbot + 9), OCG_COL_BORDER);
        body = ocg_draw_rf(reg.left, rowbot + 9, reg.right, reg.bottom);
    } else {
        /* Entirely INSIDE the body: the caller clips the body to itself, so a
         * rail bled left to the card edge lost its left strip to the clip —
         * the selected pill arrived cut and every category name lost its
         * first pixels. What the clip owns, the rail respects. */
        ocg_rectf cats = ocg_draw_rf(reg.left, reg.top, reg.left + catw - OCG_MODAL_PAD, reg.bottom);
        /* NO FILL. The column was painted in the sidebar colour, which put a
         * grey slab down one side of a white card for no work: the hairline
         * below already separates the two panes, and the selected row already
         * carries its own highlight. */
        ocg_draw_fill(rt, ocg_draw_rf(cats.right - 1, cats.top, cats.right, cats.bottom), OCG_COL_BORDER);
        float cy = cats.top + 10;
        for (int i = 0; i < OCG_PC_COUNT; i++) {
            ocg_rectf r = ocg_draw_rf(cats.left + 8, cy, cats.right - 9, cy + 32);
            int on = (i == g_pref_cat);
            if (on) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_SELECT);
            else if (ocg_draw_in_rect(r, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y())) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_text(rt, ocg_prefs_pc_name[i], on ? ocg_draw_ui_b() : ocg_draw_ui(),
                      ocg_draw_rf(r.left + 12, r.top, r.right, r.bottom), on ? OCG_COL_TEXT : OCG_COL_MUTED);
            g_pref_cats[i] = r;
            cy = r.bottom + 2;
        }
        body = ocg_draw_rf(cats.right, reg.top, reg.right, reg.bottom);
    }

    /* The ROWS scroll; the categories do not. Preferences had no scroller at all,
     * so at 240 DPI everything past the first row and a half was drawn outside the
     * card and unreachable — the same defect the notifications card had, in the
     * modal next to it. The category rail stays put because it is navigation: a
     * chip you have to scroll to find is not a way to reach the section it names. */
    ocg_draw_ovl_use(OCG_OVL_PREFS);
    ocg_rectf rows = body;
    float rows_top = ocg_draw_ovl_begin(rt, rows, g_prefs_content_h);
    body.top = rows_top - 14;   /* the callers below start at body.top + 14 */
    float y = body.top + 14;

    static const char *THEMES[3] = { "Dark", "Light", "System" };
    static const char *TIMES[2]  = { "12-hour", "24-hour" };
    static const char *ONOFF[2]  = { "Off", "On" };
    static const char *SIZES[4]  = { "Small", "Default", "Large", "Larger" };
    static const char *DENS[2]   = { "Compact", "Cozy" };
    static const char *EDITORS[2] = { "Plain text", "Rich text" };
    static const char *ENTERS[2]  = { "Send the message", "Start a new line" };

    if (g_pref_cat == OCG_PC_APPEARANCE) {
        /* The platform by its name, as notifications' row says it: "Windows"
         * was said on Linux and on the web too. */
        const char *tpn = ocg_plat_name();
        y = pref_row(rt, body, y, PREF_ROW_THEME, "Theme",
                     !strcmp(tpn, "win32") ? "System follows the Windows theme."
                     : !strcmp(tpn, "web") ? "System follows the browser's theme."
                     : "System follows the desktop's theme.", THEMES, 3, ocg_theme_mode());
        static const char *CONTRASTS[3] = { "Off", "On", "Follow system" };
        y = pref_row(rt, body, y, PREF_ROW_CONTRAST, "High contrast",
                     "Stronger colours, in light and dark; the colour scheme does not apply. "
                     "Follow system uses the system's own setting.",
                     CONTRASTS, 3, ocg_ui_pref_contrast());
        y = pref_accent_row(rt, body, y);
        {
            const char *FONTS[OCG_TYPEFACE_COUNT];
            for (int i = 0; i < OCG_TYPEFACE_COUNT; i++) FONTS[i] = ocg_typefaces[i].label;
            y = pref_row(rt, body, y, PREF_ROW_FONT, "Font",
                         "The whole interface. Code keeps its own.",
                         FONTS, OCG_TYPEFACE_COUNT, ocg_draw_pref_font());
        }
        y = pref_row(rt, body, y, PREF_ROW_TEXTSIZE, "Text size",
                     "Follows your account, not this machine.",
                     SIZES, 4, ocg_draw_pref_textsize());
        y = pref_row(rt, body, y, PREF_ROW_DENSITY, "Message density",
                     "The space between messages, not the text size.",
                     DENS, 2, g_pref_density);
        static const char *MOTIONS[3] = { "Off", "On", "Follow system" };
        y = pref_row(rt, body, y, PREF_ROW_MOTION, "Reduce motion",
                     "A steady caret, and no fades or moving bars. Follow system uses the system's own setting.",
                     MOTIONS, 3, ocg_ui_pref_motion());
        y = pref_row(rt, body, y, PREF_ROW_MEMBERS, "Members pane",
                     "Shown by default when you open a channel.", ONOFF, 2, g_pref_members);
        static const char *TPOS[3] = { "Bottom centre", "Bottom right", "Top right" };
        y = pref_row(rt, body, y, PREF_ROW_TOASTPOS, "Notices",
                     "Where confirmations, Undo and failures appear in the window.", TPOS, 3, g_pref_toastpos);
        y = pref_row(rt, body, y, PREF_ROW_EMOJI_TEXT, "Show emoji as text",
                     "Emoji by their names, :tada:, in messages and reactions.", ONOFF, 2, ocg_msgtext_pref_emoji_text());
        y = pref_nav_group(rt, body, y);
    } else if (g_pref_cat == OCG_PC_MESSAGES) {
        y = pref_row(rt, body, y, PREF_ROW_TIME, "Time format",
                     "How message timestamps are shown.", TIMES, 2, ocg_ui_pref_time24());
        y = pref_row(rt, body, y, PREF_ROW_DAYSEP, "Date dividers",
                     "A separator between days in the transcript.", ONOFF, 2, ocg_msgtext_pref_daysep());
        /* Slack has the same switch, for the same people: one group
         * wants a box that formats what they type, the other types the markup
         * fluently and wants to be left alone. The rich editor is the default
         * because it is the one that needs no explanation. */
        y = pref_row(rt, body, y, PREF_ROW_EDITOR, "Message input",
                     "Rich text formats as you type. Plain text shows the markup "
                     "and never restyles it.",
                     EDITORS, 2, ocg_composer_pref_richtext());
        /* The other convention, for people who write long messages: Enter
         * starts a new line and Ctrl+Enter sends. */
        y = pref_row(rt, body, y, PREF_ROW_ENTER, "When I press Enter",
                     "Ctrl+Enter always sends, and Shift+Enter always starts "
                     "a new line.",
                     ENTERS, 2, ocg_composer_pref_enter_newline());
        y = pref_row(rt, body, y, PREF_ROW_EMOTICONS, "Emoticons",
                     "Typed faces such as :) and <3 become emoji when a space "
                     "follows them, and when you send. Never inside code.",
                     ONOFF, 2, ocg_composer_pref_emoticons());
        y = pref_row(rt, body, y, PREF_ROW_SPELL, "Check spelling",
                     "Underlines words it does not know, in English, as you "
                     "write. Right-click one for suggestions.",
                     ONOFF, 2, ocg_composer_pref_spell());
        y = pref_row(rt, body, y, PREF_ROW_SMART_PUNCT, "Smart punctuation",
                     "Quotes become curly, -- an em dash, ... an ellipsis, and -> <- => arrows, "
                     "as you type. Ctrl+Z takes one back. Never inside code.",
                     ONOFF, 2, ocg_composer_pref_smart_punct());
        y = pref_row(rt, body, y, PREF_ROW_SHORT_LINKS, "Show long links shortened",
                     "A link over 40 characters is drawn cut with \xE2\x80\xA6; it opens and copies whole.",
                     ONOFF, 2, ocg_msgtext_pref_short_links());
        static const char *READM[2] = { "Mark it all read", "Leave what I haven't seen unread" };
        y = pref_row(rt, body, y, PREF_ROW_READ_MODE, "When I open a conversation",
                     "Either everything in it is read, or only what has been on your screen; the rest stays unread.",
                     READM, 2, g_pref_read_mode);
        y = pref_row(rt, body, y, PREF_ROW_CONFIRM_ALL, "Ask before marking everything read",
                     "Mark all read asks first, saying how many conversations it will clear.",
                     ONOFF, 2, g_pref_confirm_all);
        /* The quick reactions: six slots you click, each opening the emoji
         * picker for that slot. A typed list of shortcodes asked people to
         * remember names and separators and showed them nothing until the menu
         * next opened. Changes apply at once and, like every row here, persist
         * on Save and revert on Cancel (the set is part of the snapshot). */
        {
            const char *hint = "The reactions offered on every message. Click a slot "
                               "to choose its emoji.";
            ocg_draw_text(rt, "Quick reactions", ocg_draw_ui_b(),
                      ocg_draw_rf(body.left + 24, y, body.right - 24, y + 22), OCG_COL_TEXT);
            float hw = (body.right - 24) - (body.left + 24);
            float hint_h = ocg_draw_text_height(hint, ocg_draw_meta_w(), hw);
            ocg_draw_text(rt, hint, ocg_draw_meta_w(),
                      ocg_draw_rf(body.left + 24, y + 30, body.right - 24, y + 30 + hint_h),
                      OCG_COL_FAINT);
            float ty = y + 30 + hint_h + 10, tile = OCG_UIS(44.0f), gap = OCG_UIS(10.0f);
            /* The last emoji left cannot be cleared: an empty set falls back to
             * the defaults, so offering to clear it would really offer a reset. */
            int filled = ocg_reactions_quick_slots_filled();
            for (int i = 0; i < OCG_QUICK_SLOTS; i++) {
                float tx = body.left + 24 + i * (tile + gap);
                ocg_rectf t = ocg_draw_rf(tx, ty, tx + tile, ty + tile);
                char nm[40]; ocg_reactions_quick_slot_get(i, nm, sizeof nm);
                const char *glyph = nm[0] ? oca_emoji_by_name(nm) : NULL;
                int hov = ocg_draw_in_rect(t, ocg_draw_mouse_x(), ocg_draw_mouse_y());
                int picking = ocg_ui_pick_open() && ocg_emoji_pick_target() == OCG_PICK_QUICK && ocg_emoji_pick_quick_slot() == i;
                ocg_draw_fill_round(rt, t, OCG_R_CONTROL, hov ? OCG_COL_HOVER : OCG_COL_INPUT);
                ocg_draw_stroke_round(rt, t, OCG_R_CONTROL, picking || hov ? OCG_COL_ACCENT : OCG_COL_BORDER,
                             picking ? 2.0f : 1.0f);
                ocg_rectf gi = ocg_draw_rf(t.left + 7, t.top + 7, t.right - 7, t.bottom - 7);
                if (glyph) ocg_draw_emoji_glyph(rt, glyph, gi);
                else       ocg_draw_lucide(rt, OCP_ICON_PLUS, ocg_draw_rf(t.left + 13, t.top + 13, t.right - 13, t.bottom - 13),
                                       OCG_COL_FAINT);
                g_quick_tile[i] = t;
                if (glyph && filled > 1) {
                    /* The target exists whenever clearing is allowed, so the
                     * keyboard-free routes (automation, a click with no hover
                     * first) reach it; the badge is DRAWN only on hover. */
                    ocg_rectf x = ocg_draw_rf(t.right - 12, t.top - 6, t.right + 6, t.top + 12);
                    g_quick_clear[i] = x;
                    if (hov || ocg_draw_in_rect(x, ocg_draw_mouse_x(), ocg_draw_mouse_y())) {
                        ocg_draw_fill_round(rt, x, OCG_R_PILL, OCG_COL_TEXT);
                        ocg_draw_meta()->align = ST_ALIGN_CENTER;
                        ocg_draw_text(rt, "\xC3\x97", ocg_draw_meta(), ocg_draw_rf(x.left, x.top - 1, x.right, x.bottom - 1), OCG_COL_BASE);
                        ocg_draw_meta()->align = ST_ALIGN_LEFT;
                    }
                }
            }
            float rule = ty + tile + 12;
            ocg_draw_fill(rt, ocg_draw_rf(body.left + 24, rule, body.right - 24, rule + 1), OCG_COL_BORDER);
            y = rule + 15;
        }
    } else if (g_pref_cat == OCG_PC_NOTIFICATIONS) {
        /* WHERE, then how much. Two questions, because they are two questions:
         * a person who wants Windows' own notifications and a person who wants
         * a preview are not answering the same thing. */
        /* The platform's own centre, by its name: "Windows" was offered on
         * Linux and on the web as well. */
        const char *pn = ocg_plat_name();
        int win = !strcmp(pn, "win32"), web = !strcmp(pn, "web");
        const char *DELIV[3] = { win ? "Windows" : web ? "Browser" : "System", "OpenChime", "Off" };
        y = pref_row(rt, body, y, PREF_ROW_DELIVER, "Show notifications with",
                     win ? "Windows' notification centre, or OpenChime's own window."
                         : web ? "The browser's notifications, or OpenChime's own window."
                               : "Your desktop's notifications, or OpenChime's own window.",
                     DELIV, 3, g_pref_deliver);
        static const char *NOTIF[3] = { "Off", "Count", "Preview" };
        y = pref_row(rt, body, y, PREF_ROW_NOTIFY, "Desktop notifications",
                     "When OpenChime is not in front, and outside Do Not Disturb.",
                     NOTIF, 3, g_pref_notify);
        static const char *STCALL[2] = { "Off", "On" };
        y = pref_row(rt, body, y, PREF_ROW_STATUS_CALL, "Show 'In a call' as my status",
                     "While you are in a call, unless you have set a status of your own; cleared when you leave.",
                     STCALL, 2, g_pref_status_call);

        static const char *AWAYV[4] = { "Off", "5 min", "10 min", "30 min" };
        y = pref_row(rt, body, y, PREF_ROW_AWAY_IDLE, "Away when idle",
                     "Sets you away after that long without keyboard or mouse input, and back on your next. Never over an away you set.",
                     AWAYV, 4, g_pref_away_idle);
        static const char *MUTEV[2] = { "On", "Muted" };
        y = pref_row(rt, body, y, PREF_ROW_SNDMUTE, "Notification sound",
                     "Muting keeps your per-event choices; it just stops playing them.",
                     MUTEV, 2, g_snd_muted);
        {
            static const char *const SNDROW[OCG_OCSND_COUNT][2] = {
                { "New message",     "A message that notifies you." },
                { "Priority person", "A mention, a keyword or a priority person." },
                { "Direct message",  "A message in a direct conversation." },
                { "Call",            "A call starting." },
            };
            static const char *const SNDAID[OCG_OCSND_COUNT] = { "message", "priority", "dm", "call" };
            for (int i = 0; i < OCG_OCSND_COUNT; i++) {
                /* Play, after the row's name: hear the choice before keeping it. */
                float top = y, lw = ocg_draw_text_width(SNDROW[i][0], ocg_draw_ui_b());
                float pw = ocg_draw_text_width("Play", ocg_draw_meta()) + 20;
                g_snd_play[i] = ocg_draw_rf(body.left + 24 + lw + 10, top, body.left + 24 + lw + 10 + pw, top + 22);
                y = pref_row(rt, body, y, PREF_ROW_SND_FIRST + i, SNDROW[i][0], SNDROW[i][1],
                             g_sound_labels, OCG_SNDV_COUNT, ocg_prefs_snd_choice()[i]);
                ocg_draw_stroke_round(rt, g_snd_play[i], OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, "Play", ocg_draw_meta(), g_snd_play[i], OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
                char aid[40], nm[64];
                snprintf(aid, sizeof aid, "prefs.snd.%s.play", SNDAID[i]);
                snprintf(nm, sizeof nm, "Play the %s sound", SNDROW[i][0]);
                ocg_draw_control(aid, nm, g_snd_play[i]);
            }
        }
        static const char *FLASHV[3] = { "Never", "When idle", "Always" };
        y = pref_row(rt, body, y, PREF_ROW_FLASH, "Flash the taskbar",
                     "For a mention, a keyword, a priority person or a DM.",
                     FLASHV, 3, g_pref_flash);
        y = email_rows(rt, body, y);
        {
            const struct oca_mail_address *a = ocg_ui_model() ? &ocg_ui_model()->mail_mine : NULL;
            static const char *TURN_ON[1] = { "Turn on" }, *HAVE[3] = { "Copy", "New address", "Turn off" }, *FROM[2] = { "Only me", "Anyone" };
            if (a && a->sources) {
                y = pref_row(rt, body, y, PREF_ROW_EMAIL_MINE, "Forward email to OpenChime", a->on ? a->address : "An address of your own: what you send to it comes to your notes to self.",
                             a->on ? HAVE : TURN_ON, a->on ? 3 : 1, -1);
                if (a->on) y = pref_row(rt, body, y, PREF_ROW_EMAIL_FROM, "Who may write to it", "Only you: from your account's address, when your mail server vouches for it.", FROM, 2, a->policy == OCW_MAIL_ANYONE);
            }
        }
        /* Levels, quiet hours and the global default live in their own sheet, and
         * this points at it rather than duplicating it: two places to set the same
         * value is how they end up disagreeing. */
        static const char *OPEN1[1] = { "Open" };
        y = pref_row(rt, body, y, PREF_ROW_NOTIFY + 100, "Per-conversation levels",
                     "Mute, mention-only, quiet hours and the workspace default.",
                     OPEN1, 1, -1);
    } else if (g_pref_cat == OCG_PC_SYSTEM) {
        static const char *CLOSEV[2] = { "Quit", "Hide to tray" };
        y = pref_row(rt, body, y, PREF_ROW_CLOSE, "Close button",
                     "Hiding keeps OpenChime running so messages still reach you.",
                     CLOSEV, 2, g_pref_close);
        static const char *ONOFF2[2] = { "Off", "On" };
        y = pref_row(rt, body, y, PREF_ROW_MINTRAY, "Minimise to tray",
                     "Minimising hides the window instead of leaving it on the taskbar.",
                     ONOFF2, 2, g_pref_min_tray ? 1 : 0);
        y = pref_row(rt, body, y, PREF_ROW_STARTUP, !strcmp(ocg_plat_name(), "win32") ? "Start with Windows" : "Start at login",
                     "Sign in and start receiving messages when you sign in.",
                     ONOFF2, 2, startup_enabled() ? 1 : 0);
        /* Reset ends the category it belongs to. "Advanced" held this and a DPI
         * override and nothing else; the override had no business being a
         * user-facing setting, and one button is not a category. The app manages DPI from what Windows reports (ARCH-97). */
        /* The preferred devices: None, or one of those here now. One
         * preferred but not here is shown as itself, chosen. */
        for (int cap = 1; cap >= 0; cap--) {
            static char lbl[2][6][96];
            static const char *opts[2][6];
            int n = ocg_plat_audio_list(cap, g_pref_devs[cap], 4);
            g_pref_ndevs[cap] = n < 0 ? 0 : n;
            int k = 0, cur = 0;
            snprintf(lbl[cap][k], sizeof lbl[cap][k], "None"); opts[cap][k] = lbl[cap][k]; k++;
            for (int i = 0; i < g_pref_ndevs[cap]; i++) {
                snprintf(lbl[cap][k], sizeof lbl[cap][k], "%s", g_pref_devs[cap][i].name);
                opts[cap][k] = lbl[cap][k];
                if (g_pref_dev_h[cap] && ocg_ui_hash32(g_pref_devs[cap][i].id) == g_pref_dev_h[cap]) cur = k;
                k++;
            }
            if (g_pref_dev_h[cap] && cur == 0) {   /* preferred, not here */
                snprintf(lbl[cap][k], sizeof lbl[cap][k], "%s (not here)", g_pref_dev_name[cap]);
                opts[cap][k] = lbl[cap][k]; cur = k; k++;
            }
            y = pref_row(rt, body, y, cap ? PREF_ROW_PREF_MIC : PREF_ROW_PREF_SPK,
                         cap ? "Preferred microphone" : "Preferred speaker",
                         "Asked about before a call or voice input when it is missing or not in use. Kept for this kind of device.",
                         opts[cap], k, cur);
        }
        y = pref_row(rt, body, y, PREF_ROW_CALL_BLUR, "Blur my background",
                     "In calls, everything behind you on your camera is blurred, on this computer, before it is sent. "
                     "Also in the call's settings.",
                     ocg_prefs_blur_name, OCC_BLUR_COUNT, g_call_blur);
        static const char *RESET1[1] = { "Reset" };
        y = pref_row(rt, body, y, PREF_ROW_RESET, "Reset preferences",
                     "Back to the defaults; applied on Save.", RESET1, 1, -1);
    } else if (g_pref_cat == OCG_PC_AICLIENTS) {
        y = draw_my_connections(rt, ocg_ui_model(), body, y);
    } else if (g_pref_cat == OCG_PC_ACCESSIBILITY) {
        /* What a screen reader says for each message (REQ-269). The defaults
         * are how the client has always read: the sender, the time, the text,
         * and a new message read out as it arrives. */
        static const char *ORDER[2] = { "Sender first", "Text first" };
        y = pref_row(rt, body, y, PREF_ROW_SAY_SENDER, "Say the sender",
                     "Each message is read with the name of who sent it.",
                     ONOFF, 2, g_pref_spoken.sender);
        y = pref_row(rt, body, y, PREF_ROW_SAY_TIME, "Say the time",
                     "And when it was sent, as the transcript shows it.",
                     ONOFF, 2, g_pref_spoken.time);
        y = pref_row(rt, body, y, PREF_ROW_SAY_REACTIONS, "Say reactions",
                     "Each reaction on the message, with how many people chose it.",
                     ONOFF, 2, g_pref_spoken.reactions);
        y = pref_row(rt, body, y, PREF_ROW_SAY_REPLIES, "Say replies",
                     "How many replies its thread has.",
                     ONOFF, 2, g_pref_spoken.replies);
        y = pref_row(rt, body, y, PREF_ROW_SAY_ORDER, "Order",
                     "Text first reads what was said before who said it and when.",
                     ORDER, 2, g_pref_spoken.text_first);
        y = pref_row(rt, body, y, PREF_ROW_ANNOUNCE_NEW, "Announce new messages",
                     "A message from someone else is read out as it arrives, unless "
                     "its conversation is muted.",
                     ONOFF, 2, g_pref_announce_new);
        y = pref_row(rt, body, y, PREF_ROW_ALT_REMIND, "Remind me to describe images",
                     "A line under an image waiting to be sent without a description says so.",
                     ONOFF, 2, ocg_ui_pref_alt_remind());
    }

    g_prefs_content_h = y - rows_top;
    ocg_draw_ovl_end(rt, rows);

    /* Same reason as the notifications card: these were published while drawing,
     * including rows the clip discarded, and the click router tested them with a
     * bare ocg_draw_in_rect. The category chips are outside the scroller and keep theirs. */
    for (int i = 0; i < g_n_pref_hits; i++)
        g_pref_hits[i].r = hit_visible(g_pref_hits[i].r, rows);
    for (int i = 0; i < OCG_QUICK_SLOTS; i++) {
        g_quick_tile[i]  = hit_visible(g_quick_tile[i], rows);
        g_quick_clear[i] = hit_visible(g_quick_clear[i], rows);
    }
    for (int j = 0; j < OCA_RAIL_MAX; j++) {
        g_nav_show[j] = hit_visible(g_nav_show[j], rows);
        g_nav_up[j]   = hit_visible(g_nav_up[j], rows);
        g_nav_dn[j]   = hit_visible(g_nav_dn[j], rows);
    }
}

/* This component's state, as the other components reach it. */
int  ocg_prefs_pref_announce_new(void) { return g_pref_announce_new; }
int  ocg_prefs_n_pref_hits(void) { return g_n_pref_hits; }
int  ocg_prefs_pref_toastpos(void) { return g_pref_toastpos; }
int  ocg_prefs_pref_notify(void) { return g_pref_notify; }
int  ocg_prefs_pref_deliver(void) { return g_pref_deliver; }
int  ocg_prefs_pref_close(void) { return g_pref_close; }
int  ocg_prefs_pref_min_tray(void) { return g_pref_min_tray; }
int  ocg_prefs_snd_muted(void) { return g_snd_muted; }
int  ocg_prefs_pref_flash(void) { return g_pref_flash; }
int  ocg_prefs_n_notify_hits(void) { return g_n_notify_hits; }
void ocg_prefs_read_set(int v) { g_read = v; }
int  ocg_prefs_save_held(void) { return g_save_held; }
void ocg_prefs_save_held_set(int v) { g_save_held = v; }
int  ocg_prefs_win_x(void) { return g_win_x; }
void ocg_prefs_win_x_set(int v) { g_win_x = v; }
int  ocg_prefs_win_y(void) { return g_win_y; }
void ocg_prefs_win_y_set(int v) { g_win_y = v; }
int  ocg_prefs_win_w(void) { return g_win_w; }
void ocg_prefs_win_w_set(int v) { g_win_w = v; }
int  ocg_prefs_win_h(void) { return g_win_h; }
void ocg_prefs_win_h_set(int v) { g_win_h = v; }
int  ocg_prefs_win_max(void) { return g_win_max; }
void ocg_prefs_win_max_set(int v) { g_win_max = v; }
int  ocg_prefs_selfview(void) { return g_selfview; }
void ocg_prefs_selfview_set(int v) { g_selfview = v; }
int  ocg_prefs_call_captions(void) { return g_call_captions; }
void ocg_prefs_call_captions_set(int v) { g_call_captions = v; }
int  ocg_prefs_call_blur(void) { return g_call_blur; }
void ocg_prefs_call_blur_set(int v) { g_call_blur = v > OCC_BLUR_OFF && v < OCC_BLUR_COUNT ? v : OCC_BLUR_OFF; }
const char *const ocg_prefs_blur_name[OCC_BLUR_COUNT] = { "Off", "Light", "Medium", "Heavy" };
int  ocg_prefs_call_ns(void) { return g_call_ns; }
void ocg_prefs_call_ns_set(int v) { g_call_ns = v; }
int  ocg_prefs_call_layout(void) { return g_call_layout; }
void ocg_prefs_call_layout_set(int v) { g_call_layout = v; }
int  ocg_prefs_close_to_tray_told(void) { return g_close_to_tray_told; }
void ocg_prefs_close_to_tray_told_set(int v) { g_close_to_tray_told = v; }
int  ocg_prefs_pref_cat(void) { return g_pref_cat; }
void ocg_prefs_pref_cat_set(int v) { g_pref_cat = v; }
uint32_t ocg_prefs_call_mic_h(void) { return g_call_mic_h; }
void     ocg_prefs_call_mic_h_set(uint32_t hash) { g_call_mic_h = hash; }
uint32_t ocg_prefs_call_spk_h(void) { return g_call_spk_h; }
void     ocg_prefs_call_spk_h_set(uint32_t hash) { g_call_spk_h = hash; }
uint32_t ocg_prefs_cam_h(void) { return g_cam_h; }
void     ocg_prefs_cam_h_set(uint32_t hash) { g_cam_h = hash; }
uint64_t ocg_prefs_calls_seen_ms(void) { return g_calls_seen_ms; }
void     ocg_prefs_calls_seen_ms_set(uint64_t ms) { g_calls_seen_ms = ms; }
void ocg_prefs_pref_density_set(int v) { g_pref_density = v; }
void ocg_prefs_nav_jump_set(int v) { g_nav_jump = v; }
ocg_rectf ocg_prefs_notify_kw_btn(void) { return g_notify_kw_btn; }
ocg_rectf ocg_prefs_notify_vip_btn(void) { return g_notify_vip_btn; }
ocg_rectf ocg_prefs_notify_mute_btn(void) { return g_notify_mute_btn; }
ocg_rectf ocg_prefs_notify_recap_btn(void) { return g_notify_recap_btn; }

void ocg_prefs_recap_when(uint16_t time_min, uint8_t days, char *out, size_t cap) {
    static const char *const D[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    char ds[40] = "";
    if ((days & 0x7F) == 0x7F) snprintf(ds, sizeof ds, "Every day");
    else if ((days & 0x7F) == 0x3E) snprintf(ds, sizeof ds, "Weekdays");
    else if ((days & 0x7F) == 0x41) snprintf(ds, sizeof ds, "Weekends");
    else if (!(days & 0x7F)) snprintf(ds, sizeof ds, "No days");
    else for (int d = 0; d < 7; d++) if (days & (1u << d)) {
        size_t at = strlen(ds);
        snprintf(ds + at, sizeof ds - at, "%s%s", at ? " " : "", D[d]);
    }
    snprintf(out, cap, "%s at %02u:%02u", ds, (unsigned)(time_min / 60), (unsigned)(time_min % 60));
}
ocg_rectf ocg_prefs_notify_block_btn(void) { return g_notify_block_btn; }
ocg_rectf ocg_prefs_notify_dmpriv_btn(void) { return g_notify_dmpriv_btn; }
ocg_rectf ocg_prefs_sched_default_hit(void) { return g_sched_default_hit; }
ocg_rectf ocg_prefs_receipts_hit(void) { return g_receipts_hit; }
const ocg_rectf *ocg_prefs_quick_tile(void) { return g_quick_tile; }
const ocg_rectf *ocg_prefs_quick_clear(void) { return g_quick_clear; }
const ocg_rectf *ocg_prefs_pref_cats(void) { return g_pref_cats; }
const ocg_rectf *ocg_prefs_nav_show(void) { return g_nav_show; }
const ocg_rectf *ocg_prefs_nav_up(void) { return g_nav_up; }
const ocg_rectf *ocg_prefs_nav_dn(void) { return g_nav_dn; }
const int *ocg_prefs_nav_up_on(void) { return g_nav_up_on; }
const int *ocg_prefs_nav_dn_on(void) { return g_nav_dn_on; }
const ocg_rectf *ocg_prefs_sched_mode_hit(void) { return g_sched_mode_hit; }
const ocg_rectf *ocg_prefs_sched_base_hit(void) { return g_sched_base_hit; }
const ocg_rectf *ocg_prefs_sched_day_chk(void) { return g_sched_day_chk; }
const ocg_pref_hits *ocg_prefs_pref_hits(void) { return g_pref_hits; }
const ocg_notify_hits *ocg_prefs_notify_hits(void) { return g_notify_hits; }
ocg_rectf (*ocg_prefs_sched_day_hit(void))[2] { return g_sched_day_hit; }
oca_spoken_opts *ocg_prefs_pref_spoken(void) { return &g_pref_spoken; }
char *ocg_prefs_find_filter(void) { return g_find_filter; }
