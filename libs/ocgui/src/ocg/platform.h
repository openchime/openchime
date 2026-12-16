/* OpenChime GUI -- the platform contract (ARCH-80, docs/details/CLIENT.md §1).
 *
 * The application layer (libs/ocgui/src/ocg/) is one portable program: SDL3 for
 * the window, input, timers, clipboard text and cursors; gfx for drawing;
 * sdltext for text. What a platform must still supply itself is listed here,
 * and nothing else in the application names a platform API. Each directory
 * under libs/ocgui/src/ocg/ implements every function in this header:
 *
 *   win32/   Windows: the reference implementation
 *   web/     the browser, under Emscripten
 *   linux/   Linux: FreeType text, AT-SPI, libsecret, the desktop portals
 *   mac/     (next) Core Text, NSAccessibility, the Keychain
 *
 * A function a platform cannot provide answers "not available" (0, NULL, an
 * empty string) and the application carries on without it; that is the rule,
 * so a new platform starts from stubs and earns each capability.
 *
 * Everything here runs on the main thread unless it says otherwise. What the
 * platform has to tell the application asynchronously -- a URL handed over by
 * a second launch, a tray click, an accessibility invoke -- arrives as an SDL
 * user event of type ocg_plat_event_type() with one of the OCG_PLAT_EV_* codes,
 * so the application has exactly one inbox. */
#ifndef OCG_PLATFORM_H
#define OCG_PLATFORM_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <SDL3/SDL.h>
#include "st/sdltext.h"
#include "ocv/audio_dev.h"   /* ocv_audio_device, for ocg_plat_audio_list */

/* ---- the process ----------------------------------------------------------- */

/* The application's part of a crash report: it appends its state and the
 * breadcrumbs. Runs inside the platform's crash handler, so it must not
 * allocate. */
typedef void (*ocg_plat_report_fn)(FILE *report, void *user);

/* First thing in main(), before SDL: crash handlers, COM, anything a process
 * declares once. */
void  ocg_plat_boot(void);
/* After SDL_Init: re-assert whatever SDL replaced (its own crash filter). */
void  ocg_plat_after_sdl_init(void);
/* Where crash reports go and what the application adds to one. `dir` is copied. */
void  ocg_plat_crash_reports(const char *dir, ocg_plat_report_fn app_part, void *user);
/* The per-user data directory for this application, created if needed.
 * 0 when the platform has none (then the caller uses the current directory). */
int   ocg_plat_data_dir(char *out, size_t cap);
/* Memory backed by the file at `path`, `size` bytes, zero-filled when new, so
 * what is written there survives the process however it dies. NULL when the
 * platform cannot (then the application keeps a plain buffer). */
void *ocg_plat_ring_map(const char *path, size_t size);
void  ocg_plat_ring_unmap(void *p, size_t size);
/* Deliver `payload` of `kind` ("url", "action") to the instance of this
 * application already running. 1 when one took it: this process should exit. */
int   ocg_plat_handoff(const char *kind, const char *payload);
/* Navigation history (back and forward). A platform with a history of its own
 * -- the browser's -- is told of each place the application records, by its
 * sequence number (`replace`: the first, which takes the page's own entry
 * rather than adding one), and moves through it when asked; it then hands the
 * place it arrived at back as a "nav" handoff carrying the number. 0 from both
 * where the application keeps the history alone (a desktop). */
int   ocg_plat_nav_push(uint32_t seq, int replace);
int   ocg_plat_nav_go(int delta);
/* A browser sign-in's start and its result (AUTH.md §8.10, WEB.md). The
 * application sends the person to `url` to sign in: a desktop opens the
 * default browser and keeps running; a page IS the browser and goes there
 * itself, to be served again with the result. 1 when the platform did. */
int   ocg_plat_open_signin(const char *url);
/* A link from a message (an http or https address) in the default browser:
 * through the platform, so the harness's driver stands in for the browser and
 * a test never opens one on the desktop. 1 when the platform did. */
int   ocg_plat_open_link(const char *url);
/* The result this process was started with, if any: the token the sign-in
 * page sent back (`?token=` on a page's address, taken and stripped), into
 * `out`. 1 when there was one. A desktop has none: its listener hears it. */
int   ocg_plat_signin_result(char *out, size_t cap);
/* Text kept under `name` where the process can be ended at any moment, with no
 * time to send what it was asked to: a page that is loaded again or closed.
 * `ocg_plat_kept` gives what is kept there, or "", in `*text` for the caller to
 * free; "" kept takes the name away. 0 where nothing needs keeping: a desktop
 * ends by its own close, which sends what is queued. */
int   ocg_plat_kept(const char *name, char **text);
void  ocg_plat_keep(const char *name, const char *text);
/* Last thing before exit. */
void  ocg_plat_quit(void);
/* A frame of the main window was presented. The page takes its load screen
 * down on the first (WEB.md, "Loading"); a desktop has nothing to do. */
void  ocg_plat_frame_shown(void);
const char *ocg_plat_name(void);
/* Whether the application has windows of its own to open, place and remember.
 * Not on the web: a page has one canvas, and its window is the browser's
 * (WEB.md). */
int   ocg_plat_own_windows(void);
/* Whether the application's code comes from the workspace's server each time
 * it is opened, as a page's does. */
int   ocg_plat_served_code(void);
/* The process's id, for the name of what a crash leaves. */
uint32_t ocg_plat_pid(void);
/* Where the person allows the microphone when the platform blocks it, for
 * the message that says so ("Windows privacy settings", "the browser's site
 * settings"). */
const char *ocg_plat_mic_settings_name(void);
/* The largest frame a shared screen is sent at (REQ-161), fitted inside
 * max_w x max_h: 1920x1080 on a desktop; a browser's wasm encoder keeps to
 * 960x540. */
void  ocg_plat_share_limits(int *max_w, int *max_h);
/* The most a camera is sent at in a call (REQ-160): max_w x max_h at max_fps --
 * 640x480 at 30 on a desktop; a browser's wasm encoder keeps to 15 fps. */
void  ocg_plat_camera_limits(int *max_w, int *max_h, int *max_fps);
/* The platform as the one that grants or blocks a device, for messages
 * ("Windows is blocking camera access", "The browser ..."). */
const char *ocg_plat_privacy_name(void);
/* Open the platform's privacy settings for the microphone (1) or camera (0):
 * 1 when it has such a page and opened it; 0 where there is none (then no
 * button offers it). */
int   ocg_plat_open_privacy_settings(int microphone);
int   ocg_plat_has_privacy_settings(void);

/* ---- events the platform raises ------------------------------------------- */

enum {
    OCG_PLAT_EV_HANDOFF = 1,     /* data1: malloc'd "kind\npayload"; the application frees it */
    OCG_PLAT_EV_A11Y_INVOKE,     /* data1/data2: the high and low halves of the token */
    OCG_PLAT_EV_TASKBAR_RESET,   /* the shell restarted: the badge is gone, apply it again */
    OCG_PLAT_EV_TRAY             /* code2 in data1: OCG_TRAY_* */
};
enum { OCG_TRAY_CLICK = 1, OCG_TRAY_RCLICK, OCG_TRAY_BALLOON_CLICK };
uint32_t ocg_plat_event_type(void);

/* ---- the main window ------------------------------------------------------ */

/* The flags the main window is made with, beside hidden and high-density:
 * resizable on a desktop; in a browser, the page itself (SDL sizes the canvas
 * to the browser window at its pixel ratio and follows its resizes). */
SDL_WindowFlags ocg_plat_window_flags(void);
/* The next event, waited for at most `ms`: 1 with it in *e, 0 when none came.
 * The page's thread in a browser cannot block, so there the wait is a yield to
 * the browser (at most 8 ms) and then a look. */
int   ocg_plat_wait_event(SDL_Event *e, int ms);

/* Once, after the window exists: the application's identity for the shell,
 * its icon, file drops, and the hooks the platform needs on the window. */
void  ocg_plat_window_attach(SDL_Window *w);
/* The accessibility layer's answer when the system asks the main window for
 * its accessible object (Windows' WM_GETOBJECT, ARCH-99): set once, by
 * ocg_a11y_init, so the platform calls up into accessibility without
 * depending on it. `handled` 0 leaves the message to the default. A platform
 * whose accessibility does not go through the window keeps it and never
 * calls it. */
typedef intptr_t (*ocg_plat_a11y_root_fn)(void *hwnd, uintptr_t wp, intptr_t lp, int *handled);
void  ocg_plat_set_a11y_root(ocg_plat_a11y_root_fn fn);
/* Where the caret is, in window coordinates, so an input method puts its
 * candidates there: SDL's own text input area on a desktop; in a browser the
 * platform's hidden input element moves there, since the browser's IME
 * composes into an element, not a canvas (platform.web.c). */
void  ocg_plat_text_input_area(SDL_Window *w, const SDL_Rect *r);
/* The system caret, which screen readers and magnifiers follow (REQ-269,
 * ARCH-99): placed at `r` (window pixels, `r->h` tall) wherever the drawn
 * caret is, and removed with `r` NULL. Never shown -- the application draws
 * the caret people see. A platform whose caret is the text input area itself
 * (a browser's hidden input element) does nothing more here. */
void  ocg_plat_text_caret(SDL_Window *w, const SDL_Rect *r);
/* Bring the window forward and give it the keyboard, however the platform
 * lets a process that does not own the foreground do that. */
void  ocg_plat_window_front(SDL_Window *w);
/* The caption follows the theme (what the application does not paint). */
void  ocg_plat_window_caption_dark(SDL_Window *w, int dark);
/* Round a popup's corners the platform's way. */
void  ocg_plat_window_round(SDL_Window *w);
/* Keep a window out of screen captures and recordings. 1 when honoured. */
int   ocg_plat_window_capture_exclude(SDL_Window *w, int on);
/* Clicks pass through the window to what is under it. */
void  ocg_plat_window_click_through(SDL_Window *w, int on);
/* The taskbar/dock badge: 0 clears, -1 a plain dot, n the count. 1 when applied. */
int   ocg_plat_badge(SDL_Window *w, int count, uint32_t rgb);   /* rgb: the disc's colour */
/* The taskbar entry flashed until the window is focused: for a mention, a
 * keyword, a priority person or a DM when the window is behind. */
void  ocg_plat_flash(SDL_Window *w);
/* Upload progress on the taskbar button: total 0 clears. */
void  ocg_plat_progress(SDL_Window *w, uint64_t done, uint64_t total);
/* The rectangle on screen of a share source ("screen:N", "window:HEX"), in
 * the desktop's pixel coordinates. 0 when it cannot be found. */
int   ocg_plat_share_rect(const char *source_id, int *x, int *y, int *w, int *h);

/* ---- the tray ------------------------------------------------------------- */

int   ocg_plat_tray_init(SDL_Window *w, const char *tooltip);   /* 1 when there is one */
void  ocg_plat_tray_done(void);
/* The platform's notification backend may ride on the tray icon (a balloon).
 * What osnotify's init takes as `window` and `tray_id`; NULL when no tray. */
void *ocg_plat_tray_notify_handle(unsigned *tray_id);

/* ---- files, the shell, settings ------------------------------------------- */

/* A file picker. `filter` is "Label|*.png;*.jpg" or NULL for any file. The
 * paths picked are written NUL-separated and double-NUL-terminated; returns how
 * many, 0 when cancelled or when the platform has no picker. */
int   ocg_plat_pick_files(SDL_Window *owner, const char *filter, int multi, char *out, size_t cap);
/* A save-as picker; `suggested` is the file name offered. 1 with the path in `out`. */
int   ocg_plat_pick_save(SDL_Window *owner, const char *suggested, char *out, size_t cap);
/* The application has finished writing the file a save-as picker named: a
 * platform that saves by other means (a browser's download) acts now. */
void  ocg_plat_file_saved(const char *path);
/* The certificate viewer the platform's administrators know. 0 when there is none. */
int   ocg_plat_view_certificate(SDL_Window *owner, const uint8_t *der, size_t len);
/* Whether there is one: Windows' own; Linux and the browser have none to open. */
#if defined(_WIN32)
#define OCG_PLAT_CERT_VIEWER 1
#else
#define OCG_PLAT_CERT_VIEWER 0
#endif
/* Start with the desktop session. */
int   ocg_plat_autostart_get(void);
void  ocg_plat_autostart_set(int on);
/* Register this executable for `scheme://` links, for this user. */
void  ocg_plat_url_scheme_register(const char *scheme);
/* Play one of the platform's own notification sounds by its name. */
void  ocg_plat_sound(const char *name);
/* Milliseconds since the last keyboard or pointer input anywhere; 0 if unknown. */
uint32_t ocg_plat_idle_ms(void);
/* Whether the person has asked the system for less motion (REQ-269): 1 to
 * reduce, 0 not to, -1 when the platform cannot say. Windows' "Show
 * animations", a browser's prefers-reduced-motion. Read at start and whenever
 * the window gains focus, which is when a change made elsewhere can show. */
int      ocg_plat_reduce_motion(void);
/* Whether the person has asked the system for high contrast (REQ-262): 1 on,
 * 0 off, -1 when the platform cannot say. Windows' high contrast
 * (SPI_GETHIGHCONTRAST), a browser's prefers-contrast: more. Read at start,
 * whenever the window gains focus and when the system's theme changes. */
int      ocg_plat_high_contrast(void);
/* Whether the person has asked the system for light apps rather than dark: 1
 * light, 0 dark, -1 when the platform cannot say. Windows' "Choose your app
 * mode" (AppsUseLightTheme), the desktop portal's color-scheme on Linux; a
 * browser answers -1. Read whenever the SYSTEM theme is resolved (theme.c), so
 * a change made elsewhere shows with the next repaint that resolves it. */
int      ocg_plat_prefers_light(void);

/* ---- the clipboard beyond reading text (that is SDL's) --------------------- */

/* Put text on the clipboard, as Copy does. On a desktop SDL's clipboard is the
 * system's; in a browser the page's is its own, so this also hands the text to
 * the browser's. A paste is read with SDL_GetClipboardText on both. */
void     ocg_plat_clipboard_set_text(const char *utf8);

/* Files on the clipboard: malloc'd, NUL-separated, double-NUL-terminated; NULL none. */
char    *ocg_plat_clipboard_files(void);
/* An image on the clipboard as a file's bytes (PNG or GIF), malloc'd, with its
 * extension in `ext`; NULL when there is none. */
uint8_t *ocg_plat_clipboard_image(size_t *len, char ext[8]);
/* The same picture when the clipboard ALSO carries text, as a spreadsheet's
 * copied cells do (Excel puts both): what "Paste as image" pastes. NULL when
 * there is no picture. */
uint8_t *ocg_plat_clipboard_picture(size_t *len, char ext[8]);
/* The clipboard's HTML as UTF-8, malloc'd and NUL-terminated -- Windows'
 * "HTML Format" without its header, a browser's text/html -- so a table pasted
 * from a sheet keeps its links and bold (MARKDOWN.md §1a). NULL when none. */
char    *ocg_plat_clipboard_html(void);

/* ---- images ---------------------------------------------------------------- */

/* Decode an image file's bytes to premultiplied BGRA, stride w*4, malloc'd.
 * NULL when it cannot. */
uint8_t *ocg_plat_image_decode(const uint8_t *bytes, size_t len, int *w, int *h);

/* ---- text ------------------------------------------------------------------ */

/* The sdltext backend for this platform (DirectWrite, the canvas, ...). */
st_ctx *ocg_plat_text_create(const st_sink *sink);

#ifdef __EMSCRIPTEN__
/* What the page's script hands the application (platform.web.c): a URL or a
 * notification's click (`kind` "url", "nav", ...), the text an IME composed or
 * committed, and a paste with its text, HTML and image. */
void ocg_web_handoff(const char *kind, const char *payload);
void ocg_web_ime(int commit, const char *utf8);
void ocg_web_paste(const char *text, const char *html, uint8_t *img, int img_len, const char *ext);
#endif

/* The audio devices (ocv_audio_list), or under the harness its own list
 * (`audio_inputs`, `audio_outputs`), so a device can come and go in a flow. */
int  ocg_plat_audio_list(int capture, ocv_audio_device *out, int cap);

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* ---- the harness's desktop (TESTING.md §2.2c) ---------------------------------
 *
 * In the harness build, driven (--harness), the client asks nothing of the
 * person's desktop: the tray, the taskbar's badge and progress, sounds, start
 * at login, the openchime:// registration, the browser, the file pickers, the
 * clipboard, the idle time and the desktop's reduced-motion, contrast and
 * light settings are answered here instead. Each call is recorded, in order,
 * as one JSON object ({"what":...}), for the driver's `platform` command to
 * read; what each answers is what the driver set with `platform_set`. */
void ocg_plat_harness_on(int on);
int  ocg_plat_harness_active(void);
/* Append one event, `json` a whole object. */
void ocg_plat_harness_record(const char *json);
/* One event {"what":`what`, then the members `fmt` makes}, `fmt` and its
 * arguments printf's ("\"count\":%d"), or "" for none. A string member's
 * value is passed through ocg_plat_harness_esc first. */
void ocg_plat_harness_event(const char *what, const char *fmt, ...);
/* `s` as the inside of a JSON string, in `out` (always terminated); `out`. */
const char *ocg_plat_harness_esc(const char *s, char *out, size_t cap);
/* Every event so far as a JSON array, into `out`; its length, or -1 when it
 * does not fit. */
int  ocg_plat_harness_events(char *out, size_t cap);
void ocg_plat_harness_clear(void);
/* What a stub answers: `key` set to `value` (a string the stub reads). Keys:
 * pick_files (paths, '\n' between; "" cancels), pick_save (a path; "" cancels),
 * clipboard_text, clipboard_files, clipboard_html, clipboard_image (a file whose
 * bytes are the picture), idle_ms, reduce_motion, high_contrast, prefers_light
 * ("0" or "1"), autostart ("0" or "1"), browser ("fail": opening a link fails),
 * share_rect ("x,y,w,h": where a share is on the screen; unset, not found),
 * capture_exclude ("1": a window can be kept out of a capture).
 * 1 when the key is one of these. */
int  ocg_plat_harness_set(const char *key, const char *value);
/* The answer set for `key`, or NULL when none is. */
const char *ocg_plat_harness_answer(const char *key);

/* Each stand-in, as the platform's function calls it when the harness is
 * active: recorded, and answered from what the driver set. */
int      ocg_plat_harness_badge(int count, uint32_t rgb);
void     ocg_plat_harness_flash(void);
void     ocg_plat_harness_progress(uint64_t done, uint64_t total);
int      ocg_plat_harness_capture_exclude(void);
int      ocg_plat_harness_share_rect(int *x, int *y, int *w, int *h);
int      ocg_plat_harness_browser(const char *url);
/* How many addresses the app has asked the browser to open, since it started. */
unsigned ocg_plat_harness_browser_opens(void);
int      ocg_plat_harness_tray(const char *tooltip);
void     ocg_plat_harness_tray_done(void);
int      ocg_plat_harness_pick_files(const char *filter, int multi, char *out, size_t cap);
int      ocg_plat_harness_pick_save(const char *suggested, char *out, size_t cap);
void     ocg_plat_harness_file_saved(const char *path);
int      ocg_plat_harness_autostart_get(void);
void     ocg_plat_harness_autostart_set(int on);
void     ocg_plat_harness_url_scheme(const char *scheme);
void     ocg_plat_harness_sound(const char *name);
uint32_t ocg_plat_harness_idle_ms(void);
/* reduce_motion, high_contrast or prefers_light: 0 or 1 as set, -1 unset. */
int      ocg_plat_harness_desktop(const char *key);
void     ocg_plat_harness_clipboard_set(const char *utf8);
char    *ocg_plat_harness_clipboard_files(void);
char    *ocg_plat_harness_clipboard_html(void);
uint8_t *ocg_plat_harness_clipboard_image(size_t *len, char ext[8]);
/* The driven client's clock (`clock {set_ms}` and `{advance_ms}`): held at
 * `wall_ms` with the media clock held beside it, and each step moving both,
 * so the synthetic devices, the recorder, the player and the call engine move
 * only with the driver's steps. */
void     ocg_plat_harness_clock_hold(uint64_t wall_ms);
void     ocg_plat_harness_clock_advance(uint64_t ms);
#endif

#endif /* OCG_PLATFORM_H */
