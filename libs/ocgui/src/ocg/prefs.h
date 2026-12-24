/* Preferences: the page and its rows, notification preferences and the
 * schedule, appearance and theme, AI connections, and the sidebar's options. */
#ifndef OCG_PREFS_H
#define OCG_PREFS_H

#include "ocg/ui.h"
#include "ocg/activity.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/reactions.h"

/* The timezone list (REQ-240). US and the rest of North America FIRST, because
 * that is where the people using this are; the rest follows, roughly west to
 * east, and is deliberately a short list of zones people actually pick rather
 * than the whole IANA database — a select you scroll for a minute is a text box
 * with extra steps.
 *
 * The stored value is the IANA name, which is what `users.timezone` holds and
 * what a profile shows. It is NOT what quiet hours run on: the schedule is
 * evaluated against `users.tz_offset_min`, which the app-core refreshes from
 * the OS on every connect (ARCH-103). Setting a zone here says where you are,
 * not when to stop notifying you — wiring the two together would mean carrying
 * tzdata into a daemon thread that answers per push, which ARCH-103 declined. */
#define OCG_TZ_UNSET "Not set"

#define OCG_TZ_OPTIONS \
    OCG_TZ_UNSET "|" \
    "Pacific/Honolulu|America/Anchorage|America/Los_Angeles|America/Phoenix|" \
    "America/Denver|America/Chicago|America/New_York|America/Toronto|" \
    "America/Vancouver|America/Halifax|America/Mexico_City|America/Bogota|" \
    "America/Sao_Paulo|Atlantic/Reykjavik|Europe/Lisbon|Europe/London|" \
    "Europe/Dublin|Europe/Paris|Europe/Berlin|Europe/Madrid|Europe/Rome|" \
    "Europe/Warsaw|Europe/Athens|Europe/Kyiv|Europe/Istanbul|Europe/Moscow|" \
    "Africa/Lagos|Africa/Johannesburg|Africa/Nairobi|Asia/Jerusalem|Asia/Dubai|" \
    "Asia/Karachi|Asia/Kolkata|Asia/Dhaka|Asia/Bangkok|Asia/Shanghai|" \
    "Asia/Singapore|Asia/Hong_Kong|Asia/Tokyo|Asia/Seoul|" \
    "Australia/Perth|Australia/Adelaide|Australia/Sydney|Pacific/Auckland"

#define OCG_VOICE_AUTO "Automatic"

#define OCG_PREFS_SETTING_KEY "prefs"

typedef struct { ocg_rectf r; int row, val; const char *label, *text; int on; } ocg_pref_hits;

enum { OCG_NOTIFY_OFF = 0, OCG_NOTIFY_COUNT = 1, OCG_NOTIFY_FULL = 2 };

/* WHERE a notification appears, which is a different question from how much it
 * says (NOTIFY_* above). Slack asks both, and so does this: one setting for the
 * surface, one for the content.
 *
 * The default is the real Windows notification. Until now the only surface was
 * a tray balloon, which cannot carry a button, an image or a replace-by-tag,
 * and which vanished entirely if Shell_NotifyIcon happened to fail at logon. */
enum { OCG_DELIVER_OS = 0, OCG_DELIVER_OWN = 1, OCG_DELIVER_NONE = 2 };

/* WHAT THE CLOSE BUTTON DOES. Defaulting to Quit is a deliberate reversal:
 * hiding was unconditional when it shipped, and close meaning close is what
 * most people expect from a window. The cost is real and worth naming -- a
 * client that quits on close stops notifying, which is the whole reason hiding
 * existed -- so it is one switch away rather than gone. */
enum { OCG_CLOSE_QUITS = 0, OCG_CLOSE_HIDES = 1 };

/* ---- taskbar badge + flash (REQ-138, REQ-286) -----------------------------
 * The taskbar is the notification surface that keeps working when toasts are
 * suppressed — by Focus Assist, by the per-app Windows setting, or by the
 * balloon channel failing — so neither signal here sits behind the toast
 * preference. Two signals: an overlay badge carrying the unread count, and a
 * flash for a message that names you. The badge counts what the sidebar
 * counts — every unread message in every conversation that is not muted; mute
 * is the half of the counting rule REQ-137 already decides, and REQ-284's
 * finer rule (count only what would have notified) is still an open call. */
enum { OCG_FLASH_NEVER = 0, OCG_FLASH_IDLE = 1, OCG_FLASH_ALWAYS = 2 };

typedef struct { ocg_rectf r; uint64_t cid; uint8_t level; } ocg_notify_hits;

/* Where toasts sit (a preference): above the composer, centred in the
 * conversation pane; bottom-right of the window; or top-right, under the header,
 * clear of the composer and the newest messages. */
enum { OCG_TOASTPOS_BOTTOM_CENTRE = 0, OCG_TOASTPOS_BOTTOM_RIGHT = 1, OCG_TOASTPOS_TOP_RIGHT = 2 };

enum { OCG_PC_APPEARANCE = 0, OCG_PC_MESSAGES, OCG_PC_NOTIFICATIONS, OCG_PC_SYSTEM, OCG_PC_AICLIENTS,
       OCG_PC_ACCESSIBILITY, OCG_PC_COUNT };

/* ---- Admin > Agents (docs/details/MCP.md §3.1, §6) -----------------------------
 * The workspace's agents, each with its tokens; New agent and New token ask for
 * a name and the scopes, each scope shown with what it allows; a token minted
 * is shown here once, with Copy, until Done. Every button is one entry in
 * agtbtns, so a click and the keyboard's invoke press the same thing. */
enum { OCG_AGB_NEW = 1, OCG_AGB_TOKENS, OCG_AGB_REMOVE, OCG_AGB_BACK, OCG_AGB_MINT, OCG_AGB_REVOKE, OCG_AGB_COPY, OCG_AGB_DONE,
       /* AI clients (AUTH.md §8.13), in Preferences and on Admin's tab: the same buttons. */
       OCG_AGB_CN_APPROVE, OCG_AGB_CN_LIFE, OCG_AGB_CN_ALLOW, OCG_AGB_CN_DECLINE, OCG_AGB_CN_REVOKE, OCG_AGB_CN_REVOKE_ALL,
       /* An account connected to an app, ended: `id` its index in the model's app_links. */
       OCG_AGB_APP_LINK_END,
       /* An app acting as me, ended: `id` its index in the model's app_grants. */
       OCG_AGB_APP_GRANT_END,
       /* An app asking to act as me: its page's code entered, then approved or declined. */
       OCG_AGB_APP_GRANT_CODE, OCG_AGB_APP_GRANT_ALLOW, OCG_AGB_APP_GRANT_DECLINE };

/* What each message says to a screen reader (REQ-269, ARCH-99): which of its
 * parts are read and in what order (oca/spoken.h), and whether a new
 * message from someone else is announced as it arrives. The defaults are how
 * the client has always read, so nobody's screen reader changes until they
 * choose to change it. */
oca_spoken_opts *ocg_prefs_pref_spoken(void);
int  ocg_prefs_pref_announce_new(void);
/* The account's stored preferences have been read (or it has none), so a save
 * now carries them rather than this build's defaults. Until then prefs_save
 * writes nothing and notes that it was asked (g_prefs_save_held): the window's
 * placement settling at start used to write every preference at its default
 * over the account's before they had arrived. */
void ocg_prefs_read_set(int v);
int  ocg_prefs_save_held(void);
void ocg_prefs_save_held_set(int v);
/* Window placement, remembered across runs. It rides in the same synced bucket
 * as the other preferences because a client writes no files (ARCH-88) — which
 * does mean it is stored per workspace rather than per machine. Acceptable: the
 * alternative is not remembering it at all.
 *
 * Stored in the units SDL_SetWindowPosition / SDL_SetWindowSize take; a move
 * to a differently-scaled monitor arrives afterwards as
 * SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED (dpi_set). */
int  ocg_prefs_win_x(void);
void ocg_prefs_win_x_set(int v);
int  ocg_prefs_win_y(void);
void ocg_prefs_win_y_set(int v);
int  ocg_prefs_win_w(void);
void ocg_prefs_win_w_set(int v);
int  ocg_prefs_win_h(void);
void ocg_prefs_win_h_set(int v);
int  ocg_prefs_win_max(void);
void ocg_prefs_win_max_set(int v);
/* 24, not 16: Appearance alone is 3 + 4 + 4 + 2 + 2 = 15 chips, and a table that
 * silently stops recording makes the last control on a pane simply not respond. */
/* Each also carries what assistive technology is told about it (REQ-269): its
 * row's label, the choice's own text, and whether it is the current choice. */
const ocg_pref_hits *ocg_prefs_pref_hits(void);        /* ocg_prefs_n_pref_hits() of them */
int  ocg_prefs_n_pref_hits(void);
/* The quick-reaction slots in Preferences: the tile that opens the picker for a
 * slot, and the small clear badge on it (empty when it is not offered). */
const ocg_rectf *ocg_prefs_quick_tile(void);
/* The quick-reaction slots in Preferences: the tile that opens the picker for a
 * slot, and the small clear badge on it (empty when it is not offered). */
const ocg_rectf *ocg_prefs_quick_clear(void);
int  ocg_prefs_pref_toastpos(void);
void ocg_prefs_pref_density_set(int v);
uint64_t ocg_prefs_calls_seen_ms(void);
void     ocg_prefs_calls_seen_ms_set(uint64_t ms);
/* Self-view (CALLS.md §2): 0 your card among the others, 1 small in a corner,
 * 2 hidden; kept with the preferences (S:). */
int  ocg_prefs_selfview(void);
void ocg_prefs_selfview_set(int v);
int  ocg_prefs_call_captions(void);
void ocg_prefs_call_captions_set(int v);
int  ocg_prefs_call_ns(void);
void ocg_prefs_call_ns_set(int v);
/* The blur of this device's camera's background in calls (REQ-428, CALLS.md §7.9), an
 * OCC_BLUR_*, off by default; kept with the preferences (B:). The call's engine follows it
 * (ocg_calls_call_tick). */
int  ocg_prefs_call_blur(void);
void ocg_prefs_call_blur_set(int v);
extern const char *const ocg_prefs_blur_name[OCC_BLUR_COUNT];   /* "Off", "Light", ... */
uint32_t ocg_prefs_call_mic_h(void);
void     ocg_prefs_call_mic_h_set(uint32_t hash);
uint32_t ocg_prefs_call_spk_h(void);
void     ocg_prefs_call_spk_h_set(uint32_t hash);
uint32_t ocg_prefs_cam_h(void);
void     ocg_prefs_cam_h_set(uint32_t hash);
int  ocg_prefs_call_layout(void);
void ocg_prefs_call_layout_set(int v);
int  ocg_prefs_pref_notify(void);
int  ocg_prefs_pref_deliver(void);
int  ocg_prefs_pref_close(void);
int  ocg_prefs_pref_min_tray(void);
int  ocg_prefs_close_to_tray_told(void);
void ocg_prefs_close_to_tray_told_set(int v);
int  ocg_prefs_snd_muted(void);
/* The sound each event plays (REQ-138), OCG_OCSND_COUNT of them, OCG_SNDV_*:
 * chosen in Preferences, read by the notifications and the call ring. A
 * sound's name as offered, the system sound it is (NULL: Silent), and each
 * event's own before anyone chooses. */
int        *ocg_prefs_snd_choice(void);
const char *ocg_prefs_sound_label(int v);
const char *ocg_prefs_sound_alias(int v);
int         ocg_prefs_snd_default(int event);
/* A sound row's Play pressed at (x, y): its chosen sound played once. 1 when
 * it was one. */
int         ocg_prefs_snd_play_click(float x, float y);
int  ocg_prefs_pref_flash(void);
/* SYSTEM is where the application behaves as an application rather than as a
 * chat surface: what the close button does, whether it starts with Windows.
 * Those had no home, which is why closing to the tray shipped with no way to
 * turn it off. */
/* AI CLIENTS is a person's own connections (docs/details/AUTH.md §8.13): what
 * they let act as them is theirs, so it lives with their other settings. It is
 * not part of Save and Cancel: approving and revoking act at once. */
extern const char *const ocg_prefs_pc_name[OCG_PC_COUNT];
int  ocg_prefs_pref_cat(void);
void ocg_prefs_pref_cat_set(int v);
const ocg_rectf *ocg_prefs_pref_cats(void);
/* Preferences -> Appearance -> Navigation: the rail's views in their order,
 * each with a show/hide box and Move up / Move down. Home is first, always shown
 * and not movable; Admin is listed only for an admin. Changes apply to the rail
 * at once and, like every row here, persist on Save and revert on Cancel. */
const ocg_rectf *ocg_prefs_nav_show(void);
const ocg_rectf *ocg_prefs_nav_up(void);
/* Preferences -> Appearance -> Navigation: the rail's views in their order,
 * each with a show/hide box and Move up / Move down. Home is first, always shown
 * and not movable; Admin is listed only for an admin. Changes apply to the rail
 * at once and, like every row here, persist on Save and revert on Cancel. */
const ocg_rectf *ocg_prefs_nav_dn(void);
/* Whether each drawn Move up / Move down can move (OCA_RAIL_MAX of them). */
const int *ocg_prefs_nav_up_on(void);
const int *ocg_prefs_nav_dn_on(void);
void ocg_prefs_nav_jump_set(int v);
const ocg_notify_hits *ocg_prefs_notify_hits(void);    /* ocg_prefs_n_notify_hits() of them */
/* The two Edit buttons on the notifications overlay (REQ-135). */
ocg_rectf ocg_prefs_notify_kw_btn(void);
ocg_rectf ocg_prefs_notify_vip_btn(void);
ocg_rectf ocg_prefs_notify_mute_btn(void);
/* The daily recap's Edit (REQ-310), and its time and days said: "Weekdays at 08:00". */
ocg_rectf ocg_prefs_notify_recap_btn(void);
void ocg_prefs_recap_when(uint16_t time_min, uint8_t days, char *out, size_t cap);
ocg_rectf ocg_prefs_notify_block_btn(void);
/* The two Edit buttons on the notifications overlay (REQ-135). */
ocg_rectf ocg_prefs_notify_dmpriv_btn(void);
const ocg_rectf *ocg_prefs_sched_mode_hit(void);
ocg_rectf ocg_prefs_sched_default_hit(void);
ocg_rectf ocg_prefs_receipts_hit(void);
const ocg_rectf *ocg_prefs_sched_base_hit(void);
const ocg_rectf *ocg_prefs_sched_day_chk(void);
ocg_rectf (*ocg_prefs_sched_day_hit(void))[2];          /* [day][from, to] */
int  ocg_prefs_n_notify_hits(void);
#define OCG_PREFS_FIND_FILTER_CAP 64
char *ocg_prefs_find_filter(void);                     /* OCG_PREFS_FIND_FILTER_CAP bytes */

/* Preferences' choice `v` of row `row` (PREF_ROW_*), as clicking its chip or
 * swatch makes it: the one path the click and an accessibility invoke both
 * take (REQ-269, ARCH-99). */
void ocg_prefs_pref_choose(ocg_window *hwnd, int row, int v);
/* Where `tz` sits in `opts`, or -1 when it is not there. */
int ocg_prefs_tz_find(const char *opts, const char *tz);
const char *ocg_prefs_tz_options_for(const char *tz);
const char *ocg_prefs_voice_options(const oca_model *m);
/* Which option a stored voice id is (0 = automatic, or unknown to this daemon). */
int ocg_prefs_voice_index_of(const oca_model *m, const char *voice_id);
void ocg_prefs_conns_refresh(void);
/* Preferences' category shown; its AI clients are asked for as it opens. */
void ocg_prefs_pref_cat_select(int i);
void ocg_prefs_conns_press(ocg_window *hwnd, int kind, uint64_t id);
void ocg_prefs_conn_line(const oca_conn_view *v, int with_person, char *out, size_t cap);
/* Force a scale factor. Shared by SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED, the
 * and the Advanced pane's override, because the text rasters and
 * every laid-out ocg_field carry the old DPI and forgetting one of them leaves the
 * window drawing at two scales at once. */
void ocg_prefs_dpi_set(ocg_window *hwnd, unsigned dpi);
/* Every text-size or zoom change goes through here. An sdltext format's size is
 * immutable, so a scale change means rebuilding the whole table and relaying
 * out — steps that were each forgettable at each call site. */
void ocg_prefs_scale_apply(ocg_window *hwnd);
/* Every theme switch goes through here so no caller can forget the children. */
void ocg_prefs_theme_set(int mode);
/* High contrast on or off, as the preference and the system now say, through
 * palette_changed like any other palette change -- and only when the answer
 * moved, so a focus change that finds the system as it was costs nothing. */
void ocg_prefs_contrast_apply(void);
/* Sidebar prefs persist through the daemon's per-(user, client_type) settings
 * bucket — the client itself stores nothing (ARCH-88). First caller of
 * oca_client_set_setting; the `gui` bucket is separate from the TUI's by design,
 * so a terminal and a window can keep different sidebar shapes. */
void ocg_prefs_save(void);
void ocg_prefs_load(const oca_model *m);
/* The preferred microphone (capture 1) or speaker (0): a hash of its
 * id (0 for none) and its name; set, it is saved at once. */
void ocg_prefs_audio_pref(int capture, uint32_t *hash, const char **name);
void ocg_prefs_audio_pref_set(int capture, uint32_t hash, const char *name);
void ocg_prefs_load_audio_prefs(const oca_model *m);
void ocg_prefs_load_sidebar(const oca_model *m);   /* the sidebar's width alone */
void ocg_prefs_load_read(const oca_model *m);   /* read_mode and confirm_mark_all alone */
int  ocg_prefs_read_mode(void);       /* 1: opening leaves what has not been on screen unread */
int  ocg_prefs_confirm_all(void);     /* 1: Mark all read asks first */
void ocg_prefs_load_status_call(const oca_model *m);   /* status_in_call alone */
int  ocg_prefs_status_in_call(void);   /* 1: a call shows "In a call" as your status */
void     ocg_prefs_load_away_idle(const oca_model *m);   /* away_idle_min alone */
unsigned ocg_prefs_away_idle_min(void);                  /* 0: off */
void ocg_prefs_load_emoji_text(const oca_model *m);   /* emoji_text alone */
void ocg_prefs_snapshot(void);
void ocg_prefs_restore(void);
/* The seven days as the model holds them, with the ones it has no row for filled
 * in. A missing day is OFF, which is what the daemon means by it (ARCH-103) —
 * seeding it as "on" here would make the UI disagree with the notifier. */
void ocg_prefs_sched_days_from_model(const oca_model *m, ocw_schedule_day *out);
/* Send the whole schedule, always. It is one setting: the op replaces what is
 * stored, so building the complete week from the model plus this one change is
 * both simpler than a diff and the only thing the wire can express. */
void ocg_prefs_sched_send(uint8_t mode, uint16_t start, uint16_t end,
                       const ocw_schedule_day *days);
/* Apply one ocg_field of the schedule, reading everything else from the model. */
void ocg_prefs_sched_set_field(int field, uint16_t value);
void ocg_prefs_draw_notify_prefs(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
void ocg_prefs_nav_conversation(ocg_window *hwnd, int delta, int unread_only);
const char *ocg_prefs_pref_row_aid(int row);
const char *ocg_prefs_nav_label(const char *name);
/* A Navigation row's control: 0 show/hide, 1 up, 2 down. */
void ocg_prefs_nav_pref_act(int j, int kind);
void ocg_prefs_draw_prefs(ocg_gfx *rt, ocg_rectf reg);

#endif /* OCG_PREFS_H */
