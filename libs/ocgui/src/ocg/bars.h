/* The floating bars: the recording bar and the screen-share bar. */
#ifndef OCG_BARS_H
#define OCG_BARS_H

#include "ocg/ui.h"
#include "ocg/crash.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/menu.h"
#include "ocg/msgtext.h"
#include "occ/share.h"

#define OCG_ATOK(kind, payload) (((uint64_t)(kind) << 56) | (uint64_t)(payload))

enum { OCG_VMC_OPEN = 1, OCG_VMC_RECORD, OCG_VMC_STOP, OCG_VMC_DISCARD, OCG_VMC_RETAKE, OCG_VMC_SEND,
       OCG_VMC_PRIVACY, OCG_VMC_PLAYPAUSE, OCG_VMC_MUTE, OCG_VMC_DOWNLOAD, OCG_VMC_EXPORT, OCG_VMC_CLOSE, OCG_VMC_CAMERA, OCG_VMC_MIC,
       OCG_VMC_QUALITY, OCG_VMC_SOURCE, OCG_VMC_CORNER, OCG_VMC_SOUND, OCG_VMC_OPEN_AUDIO, OCG_VMC_CAPTIONS };

/* --- the accessibility tree's identifiers (REQ-290) ----------------
 *
 * An invoke token is what a press TURNS INTO, carried opaquely through a11y.h
 * and posted back to this thread. The high byte is the kind and the rest is its
 * payload, so one 64-bit value covers every actionable element without a11y.h
 * knowing what any of them mean.
 *
 * Ids are composed from IDENTITY, never from position: `conv.7` is a particular
 * conversation, where `conv.3` would be whichever one happens to be third today.
 * They are part of the control, reviewed like any other name — renaming one is a
 * breaking change to anything that drives this app. */
enum {
    OCG_AT_VIEW = 1,      /* payload: a VIEW_* / NAV_* rail act */
    OCG_AT_CONV,          /* payload: channel id */
    OCG_AT_MENU,          /* payload: a ocg_dispatch_menu_dispatch command */
    OCG_AT_VIDEO,         /* payload: a video overlay command (VMC_*) */
    OCG_AT_SEND,          /* the composer's send */
    OCG_AT_NMTO,          /* New message: the To: field */
    OCG_AT_NMBODY,        /* New message: the message box */
    OCG_AT_NMCHIP,        /* New message: remove one recipient */
    OCG_AT_NMPICK,        /* New message: accept one match */
    OCG_AT_GRPTO,         /* Add people (a group's, or the members pane's): the field */
    OCG_AT_GRPCHIP,       /* ... drop one chosen person */
    OCG_AT_GRPPICK,       /* ... accept one match */
    OCG_AT_GRPADD,        /* ... add the chosen people */
    OCG_AT_ADDPPL,        /* the header's Add people */
    OCG_AT_HIST,          /* payload: 0 back, 1 forward */
    OCG_AT_GRPPLUS,       /* the members pane's Add a group */
    OCG_AT_MEMADDPPL,     /* the members pane's Add person */
    OCG_AT_DTAB,          /* payload: drafts tab index */
    OCG_AT_REACTCHIP,     /* payload: who-reacted chip index — add or take back yours */
    OCG_AT_POLLOPT,       /* payload: poll option hit index -- vote, or take it back (REQ-225) */
    OCG_AT_POLLWHO,       /* payload: poll "See who voted" hit index */
    OCG_AT_POLLEDIT,      /* payload: poll "Edit" hit index -- the composer, on that poll */
    OCG_AT_POLLCOMP,      /* payload: a poll composer control (PCA_*), or a deadline day as YYYYMMDD */
    OCG_AT_HOVERREACT,    /* payload: quick-reaction index on the hovered message */
    OCG_AT_FMORE,         /* the files list's next page (REQ-143) */
    OCG_AT_DRAFTROW,      /* payload: Drafts row index — open it */
    OCG_AT_DRAFTDEL,      /* payload: Drafts row index — delete it, after asking */
    OCG_AT_ACTFILTER,     /* payload: activity filter index */
    OCG_AT_THREAD,        /* payload: thread root id — open it */
    OCG_AT_PEOPLE,        /* payload: user id — open the profile */
    OCG_AT_MODALBTN,      /* payload: modal button index */
    OCG_AT_WSMGR,         /* payload: Workspaces dialog hit-box index */
    OCG_AT_FMT,           /* payload: formatting-toolbar button index */
    OCG_AT_EMOJI,         /* the composer's emoji picker */
    OCG_AT_MENTION,       /* insert the @ trigger, as typing it does */
    OCG_AT_TIMEINS,       /* the composer's Insert a time */
    OCG_AT_SCHEDMENU,     /* the send-later menu */
    OCG_AT_THREADFILTER,  /* the Threads pane's unreads-only toggle */
    OCG_AT_STATUSEMOJI,   /* the status dialog's emoji button */
    OCG_AT_STATUSSUGG,    /* payload: status suggestion row index */
    OCG_AT_STATUSCHIP,    /* payload: status clear-after chip index */
    OCG_AT_FORMSIDE,      /* payload: 0 = the form's upload photo, 1 = remove photo, 2 = the action beside a field */
    OCG_AT_QUICKSLOT,     /* payload: slot index; +100 = that slot's clear */
    OCG_AT_SCHED,         /* payload: 1 prev month, 2 next, yyyymmdd a day, 10000+min a slot */
    OCG_AT_FSCOPE,        /* payload: Files ownership-scope index */
    OCG_AT_FSORT,         /* the Files sort dropdown */
    OCG_AT_FTYPE,         /* the Files type dropdown */
    OCG_AT_FUPLOAD,       /* the Files view's Upload button */
    OCG_AT_FCHAN,         /* payload: channel id, or 0 for "All files" */
    OCG_AT_FILEROW,       /* payload: file id — open it */
    OCG_AT_VOICE,         /* payload: 0 = the microphone (talk / stop), 1 = free talk on/off */
    OCG_AT_FTRAY,         /* payload: upload-tray chip index — remove it, or cancel its post */
    OCG_AT_ADMTAB,        /* payload: Admin tab index */
    OCG_AT_TOAST,         /* payload: toast id * 2, + 1 for its close */
    OCG_AT_ALERTACK,      /* payload: Admin > Alerts hit-box index — acknowledge it (or all) */
    OCG_AT_AGENTBTN,      /* payload: Admin > Agents button index (agtbtns) — press it */
    OCG_AT_WEBHOOKBTN,    /* payload: Admin > Webhooks button index (whbtns) — press it */
    OCG_AT_APPBTN,        /* payload: Admin > Apps button index (ocg_apps_btns) — press it */
    OCG_AT_PREFCAT,       /* payload: Preferences' category (PC_*) — show it */
    OCG_AT_SUMITEM,       /* payload: a citation's number (go to its message), or 100000 + a topic (show/hide its details) */
    OCG_AT_SUMCAL,        /* payload: 1 previous month, 2 next, else a day as YYYYMMDD — the summary range card */
    OCG_AT_TABLEED,       /* payload: a table editor control (TEA_*) */
    OCG_AT_CTABLE,        /* payload: a composer card's slot * 2, + 1 for its Remove (else its Edit) */
    OCG_AT_PASTECHOICE,   /* payload: the paste chooser's choice (PCH_*) */
    OCG_AT_EMOJIDEL,      /* payload: Admin > Custom emoji's Delete hit-box index */
    OCG_AT_EMOJIREN,      /* payload: its Rename hit-box index (REQ-072) */
    OCG_AT_EMOJIFIND,     /* Admin > Custom emoji's search box */
    OCG_AT_PICKMANAGE,    /* the emoji picker's Manage link */
    OCG_AT_PREVIEW,       /* the composer's Preview / Edit */
    OCG_AT_SPOILER,       /* payload: index into splhits -- reveal or cover it */
    OCG_AT_MORE,          /* payload: index into morehits -- open that cut message */
    OCG_AT_THRDATE,       /* the thread pane's Jump to date */
    OCG_AT_RXSHOW,        /* payload: index into ocg_reactions_rx_show_hits() -- show that muted person's reaction */
    OCG_AT_JUMPCAL,       /* payload: 1 previous month, 2 next, else a day as YYYYMMDD — the jump-to-date calendar */
    OCG_AT_PREFCHOICE,    /* payload: a Preferences row (PREF_ROW_*) * 256 + the choice's value — choose it */
    OCG_AT_ALSO,          /* the thread composer's "Also send to #channel" -- toggle it */
    OCG_AT_NAVPREF,       /* payload: a Navigation row's index in rail * 4 + 0 show/hide, 1 up, 2 down */
    OCG_AT_TOPSEARCH,     /* the top bar's search field -- the keyboard to it */
    OCG_AT_TOPCLEAR,      /* the field's clear button */
    OCG_AT_TOPHELP,       /* the bar's help menu */
    OCG_AT_BANNER,        /* the banner's button (Retry now) */
    OCG_AT_DRAWN,         /* payload: a drawn control's index (ocg_draw_control) -- pressed where it is */
    OCG_AT_MENUSUB,       /* payload: a menu row's flyout, by its command negated -- opened */
    OCG_AT_SFILTER,       /* payload: a filters-panel control (SF_*) -- do what it does */
    OCG_AT_FTRAY_ALT      /* payload: upload-tray chip index -- ask for its image's description */
};

enum { OCG_REC_PREVIEW, OCG_REC_COUNTDOWN, OCG_REC_RECORDING, OCG_REC_FINISHING, OCG_REC_REVIEW, OCG_REC_ERROR };

ocg_window *ocg_bars_main(void);
#define OCG_BARS_SHARE_ID_CAP 256
char *ocg_bars_share_id(void);                       /* OCG_BARS_SHARE_ID_CAP bytes */
#define OCG_BARS_SHARE_NAME_CAP 128
char *ocg_bars_share_name(void);                     /* OCG_BARS_SHARE_NAME_CAP bytes */
ocg_window *ocg_bars_sharebar(void);
ocg_window *ocg_bars_shareborder(void);
ocv_recorder *ocg_bars_rec(void);
void          ocg_bars_rec_set(ocv_recorder *rec);
int  ocg_bars_rec_phase(void);
void ocg_bars_rec_phase_set(int phase);
uint64_t ocg_bars_rec_count_at(void);
void     ocg_bars_rec_count_at_set(uint64_t at_ms);
ocg_window *ocg_bars_recbar(void);
int  ocg_bars_recbar_stop_on(void);
ocg_rectf (*ocg_bars_bar_btn_r(void))[2];           /* [bar][button] */
int *ocg_bars_bar_hover(void);                       /* one a bar */

void ocg_bars_shareborder_place(void);
void ocg_bars_sharebar_open(ocg_window *owner);
void ocg_bars_sharebar_close(void);
/* The `n` strokes of `st`, each in its drawer's colour and as faded as it is at
 * `now`, over the picture drawn at `pic`, `width` wide, in `rt`'s units. */
void ocg_bars_strokes_draw(ocg_gfx *rt, const occ_stroke *st, int n, uint64_t now, ocg_gfx_rect pic, float width);
/* The sharer's overlay (CALLS.md §6.10), once a tick while sharing: a window
 * clicks pass through, over what is shared, with the strokes on it. Not `on`
 * (drawing is off) closes it, as ocg_bars_sharebar_close does; where a window
 * cannot be kept out of the capture it is not shown. */
void ocg_bars_shareover_tick(int on, const occ_stroke *st, int n, uint64_t now);
/* How many strokes are on it; -1 when it is not shown. */
int  ocg_bars_shareover_strokes(void);
#if defined(OC_HARNESS)
/* It as last drawn, in RGBA, or NULL: what the harness's "shot" of it answers. */
const SDL_Surface *ocg_bars_shareover_shot(void);
#endif
int ocg_bars_bar_ix(const ocg_window *w);
void ocg_bars_recbar_paint(void);
/* What the recording (0) or sharing (1) bar last published: its buttons into
 * `items`, its line into `line`; how many buttons, 0 when the bar is not up.
 * The harness's tree lists them beside the main window's. */
int  ocg_bars_published(int ix, const ocg_acc_item **items, const char **line);
void ocg_bars_sharebar_paint(void);
void ocg_bars_recbar_open(ocg_window *owner);
void ocg_bars_recbar_close(void);
/* What the bar says: the countdown, the time, or that it is finishing. */
void ocg_bars_recbar_update(void);

#endif /* OCG_BARS_H */
