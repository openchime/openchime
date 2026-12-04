/* Notifications: the operating system's, their sounds, the taskbar badge and
 * flash, and start at login. */
#ifndef OCG_NOTIFY_H
#define OCG_NOTIFY_H

#include "ocg/ui.h"
#include "ocg/emoji.h"
#include "ocg/menu.h"
#include "ocg/prefs.h"
#include "ocg/toasts.h"
#include "ocg/workspaces.h"

enum { OCG_OCSND_MESSAGE = 0, OCG_OCSND_PRIORITY, OCG_OCSND_DM, OCG_OCSND_CALL, OCG_OCSND_COUNT };

/* The test harness (--harness, docs/details/TESTING.md §2.2c): on;
 * frames drawn; and the last frame's pixels and accessibility items, as the
 * driver asks for them (`shot`, `tree`). */
#ifdef OC_HARNESS
int  ocg_notify_harness(void);
void ocg_notify_harness_set(int on);
#else
/* Never driven outside the harness build: every driven branch is dropped. */
static inline int ocg_notify_harness(void) { return 0; }
#endif
/* What the last notification was ABOUT. The balloon cannot carry a launch
 * argument the way a toast can, so the only way its click can open the right
 * conversation is to remember. */
uint64_t ocg_notify_last_notify_ws(void);
void     ocg_notify_last_notify_ws_set(uint64_t ws);
/* What the last notification was ABOUT. The balloon cannot carry a launch
 * argument the way a toast can, so the only way its click can open the right
 * conversation is to remember. */
uint64_t ocg_notify_last_notify_cid(void);
void     ocg_notify_last_notify_cid_set(uint64_t cid);
int *ocg_notify_snd_choice(void);                      /* OCG_OCSND_COUNT of them */
int  ocg_notify_badge_shown(void);
void ocg_notify_badge_shown_set(int n);

/* The tray's own menu (REQ-138). Deliberately short: this is reached from an
 * icon, so it offers the two things the icon is for — getting back to the
 * window, and leaving — plus the pause, because "stop bothering me" is the
 * thought somebody has while looking at a tray icon.
 *
 * OCG_MENU_WS's command numbers are reused rather than duplicated: 8 is the
 * palette, 71 is Notifications, 3 is Sign out. One dispatcher, one meaning per
 * number. */
void ocg_notify_tray_menu_open(void);
/* Which system sound this event asks for. Returns an index into g_sndv; muting
 * answers SILENT without disturbing what each event is set to. */
int ocg_notify_sound_choice_for(int is_priority, int is_dm);
/* A notice from the app itself rather than about a conversation -- no key, no
 * sound, nothing to do from it: through the OS like any other (osnotify.h). */
int ocg_notify_plain(const char *title, const char *body);
/* Deliver one notification (REQ-138). ONE call site, three backends, and a
 * FALLBACK CHAIN rather than a single mechanism.
 *
 * The chain is the point. The old code had exactly one surface and returned
 * silently when it was unavailable -- so a Shell_NotifyIcon that failed at
 * logon, which is the common case on a busy shell, dropped every notification
 * for the rest of the session with no setting to reach for and no way to tell.
 * Now: the real toast, else the balloon, else the client's own window. A
 * notification that cannot be delivered at all is a bug, not a state.
 *
 * `g_delivered_by` records which one actually carried it, because "asked for
 * OS" and "got OS" are different facts and the test needs the second. */
void ocg_notify_deliver(const char *title, const char *body, const char *source,
                           uint64_t ws_slot, uint64_t channel_id, int snd);
void ocg_notify_taskbar_badge_apply(ocg_window *hwnd, int count);
/* Flash the taskbar button for a message that NAMES you (REQ-286), until the
 * window comes forward. "When idle" is the split the always case forces --
 * essential when you have stepped away, intrusive when you are typing in the
 * next window -- read as no keyboard or mouse input for thirty seconds. */
void ocg_notify_taskbar_flash(ocg_window *hwnd);

#endif /* OCG_NOTIFY_H */
