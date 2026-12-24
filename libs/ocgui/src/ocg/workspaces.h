/* Workspaces: the book of workspaces, connecting and switching, certificates a
 * person must judge, unread counts elsewhere, and removing unused ones
 * (REQ-012-015). */
#ifndef OCG_WORKSPACES_H
#define OCG_WORKSPACES_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/prefs.h"
#include "ocg/summary.h"
#include "ocg/feedback.h"
#include "ocg/voice.h"

#define OCG_OSN_TRACK 64

enum { OCG_APP_EV_TRUST_RESUME = 1 };

typedef struct { uint64_t ws, cid; int raised; uint64_t sound_at; } ocg_osn_track;

typedef struct {
    char       fp[65];         /* hex */
    uint8_t    der[OCA_CERT_DER_MAX];   /* the certificate, for View certificate */
    size_t     der_len;        /* 0: too large to carry; judged by fingerprint alone */
    int        changed;        /* it replaced a certificate trusted before */
    char       shown_ws[256];  /* the workspace, as the question names it */
    oca_client *client;         /* the connection that met it, or NULL: a probe */
    uint32_t   err_seq;        /* its refusal, which trusting answers */
    int        answered;       /* Trust was pressed */
    char       key[256];       /* a probe's: the key the trust is filed under */
    int        resume;         /* ...and the step to run again (TRUST_*) */
    char       ws[256], user[128];
} ocg_trust;

/* What's new: opened from About, the workspace menu and the palette; and its
 * card's "Open on openchime.io". */
enum { OCG_ABOUT_CMD_WHATSNEW = 2704, OCG_WN_CMD_OPEN = 2705 };

/* ...its Remove unused (the day dialog), and that dialog's Continue; its
 * Remove unreachable. */
enum { OCG_WSM_CMD_UNUSED = 2720, OCG_WSM_CMD_UNUSED_GO = 2721, OCG_WSM_CMD_UNREACH = 2722, OCG_WSM_CMD_UNREACH_GO = 2723 };

enum { OCG_WS_OPEN_MAX = 8 };

typedef struct {
    oca_client *client;
    char     ws[256];
    char     cred[320];
    char     host[256];
    int      port;
    /* Per-workspace view state, swapped with the active globals. */
    uint64_t sel;
    float    scroll;
    int      post_auth;
    uint64_t backfilled[64];
    int      n_backfilled;
    char     aud[132];      /* the audience last kept in the book for it (CLIENT.md "Links") */
} ocg_wslot;

/* The book as last read (ocg_workspaces_sw_book_load), one entry per remembered workspace,
 * grown as the store has more; last_used is the store's stamp, in ms. */
typedef struct { char ws[256], label[80], user[80]; int current; uint64_t last_used; } ocg_sw_entry;

uint32_t ocg_workspaces_app_evtype(void);
void     ocg_workspaces_app_evtype_set(uint32_t type);
/* The OS credential store (Windows Credential Manager), opened once at startup.
 * NULL means this machine has none — the core then persists no session token at
 * all rather than writing one to the plaintext SQLite file (secret.h). */
ocp_secret *ocg_workspaces_secret(void);
void        ocg_workspaces_secret_set(ocp_secret *s);
char *ocg_workspaces_cred(void);
#define OCG_WORKSPACES_CUR_WS_CAP 256
char *ocg_workspaces_cur_ws(void);                    /* OCG_WORKSPACES_CUR_WS_CAP bytes */
uint8_t ocg_workspaces_post_auth(void);
void    ocg_workspaces_post_auth_set(uint8_t done);
ocg_wslot *ocg_workspaces_wss(void);                  /* OCG_WS_OPEN_MAX of them, ocg_workspaces_n_wss() open */
int  ocg_workspaces_n_wss(void);
void ocg_workspaces_n_wss_set(int n);
int  ocg_workspaces_logging_out(void);
void ocg_workspaces_logging_out_set(int on);
int  ocg_workspaces_forget_after_logout(void);
void ocg_workspaces_forget_after_logout_set(int on);
ocg_sw_entry *ocg_workspaces_sw(void);                /* ocg_workspaces_n_sw() of them */
int ocg_workspaces_n_sw(void);
ocg_rectf ocg_workspaces_wsu_erect(void);
uint32_t ocg_workspaces_err_seq(void);
void     ocg_workspaces_err_seq_set(uint32_t seq);
#define OCG_WORKSPACES_ERR_SEEN_CAP 160
char *ocg_workspaces_err_seen(void);                  /* OCG_WORKSPACES_ERR_SEEN_CAP bytes */
int  ocg_workspaces_n_notify_hw(void);
void ocg_workspaces_n_notify_hw_set(int n);
/* The conversations the OS is showing a notification for, so each is withdrawn
 * once its unread is gone -- read here, or on any other device, since a read
 * there reaches this model too (REQ-138): the Notification Center then agrees
 * with the badge. And when each last played a sound: a busy conversation chimes
 * once in a while, not at every message. */
ocg_osn_track *ocg_workspaces_osn_track(void);        /* OCG_OSN_TRACK of them */
int  ocg_workspaces_si_step(void);
void ocg_workspaces_si_step_set(int step);
/* Render the card over the live shell rather than instead of it — true whenever
 * signing in while another workspace is still connected. */
int  ocg_workspaces_si_overlay(void);
/* The client being signed in, kept SEPARATE from the active one. Signing in to
 * an additional workspace must not disturb the one you are already in: it stays
 * connected and on screen behind the card for the whole attempt, and is only
 * parked once the new workspace actually authenticates. On failure or cancel
 * nothing about it has changed. */
oca_client *ocg_workspaces_si_client(void);
void        ocg_workspaces_si_client_set(oca_client *c);
/* An invite token entered on step 2. Non-empty turns the next attempt
 * into a redeem: the account is created and signed in together. */
#define OCG_WORKSPACES_SI_INVITE_CAP 128
char *ocg_workspaces_si_invite(void);                 /* OCG_WORKSPACES_SI_INVITE_CAP bytes */
ocg_rectf ocg_workspaces_si_invite_link(void);
ocg_rectf ocg_workspaces_si_reset_link(void);
ocg_rectf ocg_workspaces_si_cancel(void);
#define OCG_WORKSPACES_SI_ERR_CAP 192
char *ocg_workspaces_si_err(void);                    /* OCG_WORKSPACES_SI_ERR_CAP bytes */
int  ocg_workspaces_si_remember(void);
void ocg_workspaces_si_remember_set(int on);
/* Step 1 has two modes. The default is the managed case — type just `acme` and
 * the ocg_field shows a fixed `.openchime.io` suffix, exactly as Slack shows
 * `.slack.com` — because the short name is the common case. "Advanced
 * options" reveals the self-hosted case: a full domain, host:port, or an IP.
 * Both end up in the same oc_resolve() call; only the chrome differs, since a
 * dotted name or an explicit :port passes through suffixing untouched. */
int  ocg_workspaces_si_advanced(void);
ocg_rectf ocg_workspaces_si_adv_link(void);
/* The workspace input as drawn: a press anywhere on it focuses the field,
 * the part beside the service's suffix included. */
ocg_rectf ocg_workspaces_si_ws_box(void);
/* Give up what the card waits for, as its Cancel does: the server, back to the
 * address as typed; or the browser, for which the core has an answer still to
 * give -- whether that one is still under way, its answer not yet in. */
void ocg_workspaces_si_cancel_wait(ocg_window *hwnd);
int  ocg_workspaces_si_cancel_pending(void);
void ocg_workspaces_si_cancel_forget(void);
/* The card is finding the workspace, or asking how it signs people in; and that
 * given up without a word (the app closing). */
int  ocg_workspaces_si_looking(void);
void ocg_workspaces_si_lookup_drop(void);
/* When the browser was given the link the attempt waits on. */
uint64_t ocg_workspaces_si_link_opened_ms(void);
int  ocg_workspaces_si_connecting(void);
ocg_rectf ocg_workspaces_si_btn(void);
ocg_rectf ocg_workspaces_si_remember_box(void);
ocg_rectf ocg_workspaces_si_back(void);
/* How the workspace signs people in (AUTH.md §8.1), asked of it at step 1: a
 * password form, a browser button, or both. */
const oca_signin_source *ocg_workspaces_si_src(void); /* ocg_workspaces_si_nsrc() of them */
int  ocg_workspaces_si_nsrc(void);
int  ocg_workspaces_si_browser(void);
const ocg_rectf *ocg_workspaces_si_browser_btn(void);  /* one a source */
ocg_rectf ocg_workspaces_si_wait_cancel(void);
ocg_rectf ocg_workspaces_si_wait_copy(void);
ocg_trust *ocg_workspaces_trust(void);

/* Enter submits from any sign-in field; Esc goes back. */
int ocg_workspaces_si_key(ocg_field *f, int key, int ctrl, int shift);
/* The suffix comes and goes with what is typed, and the field's width with it. */
void ocg_workspaces_si_ws_changed(ocg_field *f);
/* Refresh sw[] from the credential-store book. */
void ocg_workspaces_sw_book_load(void);
void ocg_workspaces_open_ws_menu(ocg_window *hwnd);
void ocg_workspaces_open_switcher(ocg_window *hwnd);
/* Defined with the rest of the flow, below the core wiring they depend on. */

/* One centred sign-in card, both steps. Field *chrome* is drawn here; the text
 * is drawn fields (g_si_e_*) over it, which ocg_ui_layout_signin() shows or hides --
 * the same arrangement as the composer and find box. */
void ocg_workspaces_draw_signin(ocg_gfx *rt, float W, float H);
/* Tear a session down to the state a fresh sign-in expects. Shared by the
 * workspace switcher and sign-out so the two can never drift. */
void ocg_workspaces_reset_session(void);
/* Sign back in to a workspace we already know: the book has its address and the
 * account that used it, so the address step is answered already. Land straight
 * on the password — which is the whole point of keeping the entry after a
 * sign-out rather than forgetting it. */
void ocg_workspaces_signin_begin_known(ocg_window *hwnd, const char *ws, const char *user);
/* Abandon an overlay sign-in and go back to the workspace behind it. Only
 * possible when there IS one — at cold start there is nowhere to return to. */
void ocg_workspaces_signin_cancel(ocg_window *hwnd);
/* Sign in to an ADDITIONAL workspace, leaving the current one connected. The
 * card renders over the live shell (see ocg_workspaces_si_overlay()) so the app never blanks
 * while you have somewhere to be. */
void ocg_workspaces_signin_begin_add(ocg_window *hwnd);
/* Enter the sign-in view at step 1, pre-filled with `ws`/`user` when known. */
void ocg_workspaces_signin_begin(ocg_window *hwnd, const char *ws, const char *user);
/* Back to step 1 from step 2 (or from a failure), keeping what was typed. */
void ocg_workspaces_signin_back(ocg_window *hwnd);
/* Switch step 1 between the managed short-name ocg_field and the full-address field.
 * The cue banner and the ocg_field width change with it; what was typed is kept, so
 * flipping modes to correct a mistake never costs the user their input. */
void ocg_workspaces_signin_set_advanced(ocg_window *hwnd, int on);
/* The primary button / Enter. Step 1 resolves the workspace (REQ-010/011) and
 * advances; step 2 starts the client and hands off to the tick, which watches
 * the model for the outcome (ocg_workspaces_signin_poll). */
void ocg_workspaces_signin_submit(ocg_window *hwnd);
void ocg_workspaces_signin_start_browser(ocg_window *hwnd, const char *source_id, const char *invite);
/* A local account an administrator reset: the browser opens first on the page
 * that sets the new password, which goes on to this sign-in. */
void ocg_workspaces_signin_start_reset(ocg_window *hwnd, const char *reset);
/* The web client's two entries into the browser sign-in (WEB.md). Served by
 * the daemon for the workspace `ws` (its own address), with nothing
 * remembered: begin the sign-in at once, no probe -- the daemon the page
 * came from names the way in (AUTH_BEGIN) and the page goes to it. */
void ocg_workspaces_signin_served(ocg_window *hwnd, const char *ws, const char *invite);
/* ...and back with the token: the sign-in resumes from what was stashed on
 * the way out, and the first connection presents it (AUTH, §8.2). */
void ocg_workspaces_signin_resume(ocg_window *hwnd, const char *ws, const char *token);
/* The daemon's authorize URL, to the default browser. The core has already
 * refused anything that is not https (or http to loopback); re-checked here, at
 * the call that does the opening. Its own buffer: a sign-in URL is longer than a
 * link in a message. */
void ocg_workspaces_signin_open_url(const char *url);
/* The sign-in link to the clipboard, for a browser of the person's choosing. */
void ocg_workspaces_signin_copy_link(void);
/* Called each tick while an attempt is in flight. Mirrors the TUI's await_auth:
 * authed wins; a sticky last_error with no connection is the failure; and a
 * deadline stops us waiting forever on a black-hole endpoint. */
void ocg_workspaces_signin_poll(ocg_window *hwnd);
/* A one-time secret (invite / webhook token). A MessageBox cannot be selected
 * from, so the token was easy to lose the moment it was dismissed — the one
 * thing that must not happen to a value shown exactly once. This gives
 * it a read-only-ish field, puts it on the clipboard immediately, and says
 * plainly that it will not be shown again. */
void ocg_workspaces_show_secret(ocg_window *owner, const char *title, const char *what,
                        const char *token, const char *note);
/* The invitation, once INVITE_CREATED lands: the whole text to send the invited
 * person -- workspace, how to sign in, expiry -- in a ocg_field that can be selected
 * from, and already on the clipboard, as ocg_workspaces_show_secret does for a bare token. The
 * clipboard gets CRLF line ends, which is what a Windows paste target expects. */
void ocg_workspaces_show_invitation(ocg_window *owner, const oca_model *m);
void ocg_workspaces_show_invitations(ocg_window *owner, const oca_model *m);   /* several at once */
/* A reset, to send its person: the workspace and the code they enter in their
 * own app, which opens the page through its own connection -- and the page's
 * link too where a browser anywhere can reach it. A link through this client's
 * tunnel would work only here, so it is never the one sent. */
void ocg_workspaces_show_reset(ocg_window *owner, const oca_model *m);
int ocg_workspaces_pick_last_workspace(char *ws, size_t wscap, char *user, size_t ucap);
/* The key a workspace's credential entry is filed under: the workspace as named,
 * normalised (oca_workspace_key) — one key for the token, the pin and the book
 * entry, whatever address the name resolves to today. `ws` may already be a key;
 * the function is idempotent. */
void ocg_workspaces_ws_key(const char *ws, char *out, size_t cap);
/* Lay the body out in `body` -- drawing it when `rt` is set -- and return the
 * height it takes, so the card is sized by the same arithmetic that fills it. */
float ocg_workspaces_cert_q_body(ocg_gfx *rt, ocg_rectf body);
void ocg_workspaces_cert_q_copy(ocg_window *hwnd);
/* Windows' own certificate viewer -- the one its administrators know -- over the
 * certificate that was shown. cryptui is loaded when asked for, as dbghelp is:
 * a dialog few will open is no reason for every start to import it. */
void ocg_workspaces_cert_q_view(ocg_window *hwnd);
/* A connection met a certificate to judge (model->cert_seq moved): ask. Not over
 * another dialog -- that would cancel it -- so it waits for that one to close.
 * A connection that is up has had its answer. `seen` is the last seq handled
 * for `c`, 0 for one not looked at yet: the question may have come before the
 * first look, as it does for a workspace connected at start-up. */
void ocg_workspaces_cert_tick(ocg_window *hwnd, oca_client *c, const char *ws, uint32_t *seen);
/* Trust was pressed. A connection is told, and reconnects -- if it is still one
 * of ours: the sign-in may have been abandoned while the question was up. A probe's
 * trust is filed under the workspace and its step run again. */
void ocg_workspaces_cert_trust_run(ocg_window *hwnd);
void ocg_workspaces_cert_trust_resume(ocg_window *hwnd);
/* A still-valid session token stored for `ws`? Then the net thread can reconnect
 * silently and we skip the login dialog entirely (uniform with the TUI). */
int ocg_workspaces_have_stored_token(const char *ws);
/* The account a browser sign-in ended in, into the book: the roster's name for
 * the signed-in user, once the roster has come. */
void ocg_workspaces_remember_tick(const oca_model *m);
/* The workspace on screen said it is under another address now: its slot,
 * and its entry in the book (whenever the sign-in wrote it), filed there. */
void ocg_workspaces_moved_tick(const oca_model *m);
/* The workspace now in front, said to a screen reader, as a switch is. */
void ocg_workspaces_announce_current(void);
/* Unread across every workspace that is NOT the one on screen — the number the
 * rail badge exists to show. */
/* What ONE workspace contributes to a badge.
 *
 * Both badges ask this, and that is the fix rather than an tidiness: the rail's
 * "N elsewhere" and the taskbar overlay each summed unread themselves, and the
 * two rules drifted — the taskbar honoured mute and counted thread replies, the
 * rail did neither, so muting a noisy channel in a background workspace still
 * lit the rail. Two places computing "unread" is what produced that, so there
 * is now one.
 *
 * The rule is the one the taskbar comment already stated and REQ-137 already
 * decided: every unread message in every conversation that is NOT muted, plus
 * thread replies, which bump no channel's unread (a separate counter feeds the
 * Threads shelf) and would otherwise let a day of nothing but replies leave a
 * badge claiming there is nothing. REQ-284's finer rule — count only what would
 * have notified — is still an open call and is deliberately not decided here. */
/* A workspace's badge, two tiers as each conversation's (oca_model_badge): the
 * count of what is about you, followed thread replies with it; and whether
 * anything else is unread, for the dot. */
int ocg_workspaces_ws_unread_of(const oca_model *m);
/* Withdraw what the OS shows for each conversation now read (ocg_notify_deliver). */
void ocg_workspaces_osn_withdraw_read(void);
int ocg_workspaces_ws_any_unread(const oca_model *m);
int ocg_workspaces_ws_unread_elsewhere(void);
int ocg_workspaces_ws_find(const char *ws);
/* Give the workspace now in ocg_workspaces_cur_ws() a slot and make it active. Both
 * entry points must call this — boot goes through ocg_workspaces_connect_start, but the
 * interactive sign-in builds its client itself and used to skip registration
 * entirely, leaving a live client in no slot: invisible to the switcher, to the
 * tick loop's "other workspaces" pass, and to the unread badge. */
void ocg_workspaces_ws_register(void);
/* The first workspace with a live client other than `except` (-1 for any) —
 * where to land when the one you were in goes away. */
int ocg_workspaces_ws_first_live(int except);
/* Drop a workspace's stored session token, keeping its book entry so it stays
 * in the switcher. After a sign-out the server has revoked that token, so
 * leaving it behind means the next launch tries a corpse and falls back to the
 * sign-in view — which is what made returning feel worse than it should. */
void ocg_workspaces_ws_clear_session(const char *ws);
/* Forget a workspace, as its dialog's OK does: the active one is signed out
 * first (LOGOUT_THIS) and its entry deleted once that lands, so the running
 * client cannot write its session back; a background one is stopped here and
 * forgotten at once; one that is not running is forgotten at once. */
void ocg_workspaces_ws_forget_begin(const char *ws);
void ocg_workspaces_ws_forget_all(void);
/* The set a bulk removal's confirmation named (wsx), each as Remove takes one. */
void ocg_workspaces_ws_forget_set(void);
/* Remove unused, from the Workspaces dialog: it comes back to that dialog. */
void ocg_workspaces_wsu_open(ocg_window *hwnd);
void ocg_workspaces_draw_wsunused(ocg_gfx *rt, ocg_rectf body);
/* Continue: the workspaces last used before the day, to be confirmed. */
void ocg_workspaces_wsu_continue(ocg_window *hwnd);
/* Remove unreachable: every remembered workspace not connected is checked at
 * once, with no time limit (wsp_on while the check is shown). Each is
 * checking until it answers or cannot be reached; the person picks which to
 * remove, any of them at any moment, and one not reachable is picked as found.
 * Closing the dialog, or removing, ends it. */
enum { OCG_WSP_CHECKING = 0, OCG_WSP_ANSWERED, OCG_WSP_GONE };
int  ocg_workspaces_wsp_on(void);
int  ocg_workspaces_wsp_checking(void);        /* how many have yet to answer */
void ocg_workspaces_wsp_start(void);
void ocg_workspaces_wsp_tick(ocg_window *hwnd);
void ocg_workspaces_wsp_stop(void);
/* `ws`'s state in the check (OCG_WSP_*), or -1 when it is not being checked. */
int  ocg_workspaces_wsp_state(const char *ws);
int  ocg_workspaces_wsp_picked(const char *ws);
/* `ws` picked to be removed, or no longer. */
void ocg_workspaces_wsp_pick(const char *ws);
int  ocg_workspaces_wsp_n_picked(void);
/* Remove N, pressed: the picked ones, to be confirmed. */
void ocg_workspaces_wsp_remove(ocg_window *hwnd);
/* Remove a workspace from this device entirely (REQ-012): credential, trusted fingerprint
 * and book entry in one delete, so "forget" leaves nothing behind. */
void ocg_workspaces_ws_forget(const char *ws);
/* Park the active globals in their slot.
 *
 * The composer is one control shared by every workspace, so its text belongs to
 * the workspace on screen and has to be written THERE before anything else
 * changes. Left to the draft debounce, it fired after the switch with the new
 * workspace's client and channel id — and channel ids collide across workspaces,
 * so one workspace's half-typed message was saved as a draft in another's channel,
 * and never reached its own. Every switch parks through here, so flushing here is
 * the one place that covers them all. */
void ocg_workspaces_ws_save_active(void);
/* Put slot `i` on screen, from wherever the request came: the rail's switcher,
 * or Ctrl+<number>. 1 if it went, 0 if there is no such workspace
 * -- Ctrl+5 with three signed in does nothing rather than something surprising.
 * Announced, because a switch with no visible cursor movement is silent to a
 * screen reader (REQ-269). */
int ocg_workspaces_ws_go(ocg_window *hwnd, int i);
/* Make slot `i` the one on screen. */
void ocg_workspaces_ws_load(int i);
/* Open a workspace with the session stored for it. Its server is found by the
 * client's own thread; ocg_workspaces_found_tick says so when there is none.
 * Returns 0 when `ws` is no workspace at all, having started nothing, which the
 * caller must SAY. */
int ocg_workspaces_connect_start(const char *ws, const char *cred);
/* Connect every remembered workspace except `skip`, which is already up. Only
 * those with a stored session token: one without a credential would sit at a
 * failed connection with nothing to offer, and boot is not the place to ask. */
void ocg_workspaces_boot_other_workspaces(const char *skip);
/* What the opened workspaces' clients found: each server's address kept with
 * its workspace. One with no server to be found is closed; the one in front
 * opens its sign-in, saying why. */
void ocg_workspaces_found_tick(ocg_window *hwnd);

#endif /* OCG_WORKSPACES_H */
