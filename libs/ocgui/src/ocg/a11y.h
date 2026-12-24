/* OpenChime GUI -- the accessibility provider (REQ-269, ARCH-99).
 *
 * The application publishes what is on screen as a flat list of items with
 * their rects, names and what invoking them does; the platform exposes that
 * to assistive technology its own way (UIA on Windows, AT-SPI on Linux,
 * NSAccessibility on the Mac, ARIA on the web) and hands an invoke back as an
 * OCG_PLAT_EV_A11Y_INVOKE event. The provider cannot see the application's
 * state, so the only thing it can serve is what it was given. */
#ifndef OCG_A11Y_H
#define OCG_A11Y_H

#include <stdint.h>
#include <SDL3/SDL.h>

typedef enum {
    OCG_ACC_CONVERSATION = 0,   /* a sidebar row: channel or DM */
    OCG_ACC_MESSAGE,            /* one message in the transcript */
    OCG_ACC_COMPOSER,           /* the message box (exactly one) */
    OCG_ACC_BUTTON,
    OCG_ACC_TAB,                /* a tab or filter chip: one of a set, selectable */
    OCG_ACC_LISTITEM,           /* a row in a pane's list (threads, people, drafts) */
    OCG_ACC_TEXT                /* text drawn for reading: a heading, a label, a note, an error */
} ocg_acc_kind;

enum { OCG_ACC_NAME_MAX = 320, OCG_ACC_MAX = 1600, OCG_ACC_AID_MAX = 64 };

typedef struct {
    ocg_acc_kind kind;
    uint64_t    id;                      /* channel id / message id */
    int         l, t, r, b;              /* device pixels, window-relative */
    char        name[OCG_ACC_NAME_MAX];   /* UTF-8, what a screen reader speaks */
    char        aid[OCG_ACC_AID_MAX];     /* a stable automation id */
    uint64_t    invoke;                  /* what pressing it does; 0 = nothing */
    int         layer;
} ocg_acc_item;

void ocg_a11y_init(SDL_Window *w);
void ocg_a11y_shutdown(void);
int  ocg_a11y_available(void);
/* The tree, replaced whole; `composer` is the message box's text in UTF-16
 * with the caret and the selection's anchor as unit offsets. */
void ocg_a11y_publish(const ocg_acc_item *items, int n,
                     const uint16_t *composer, int caret, int anchor);
void ocg_a11y_announce(const char *utf8);
void ocg_a11y_announce_assertive(const char *utf8);
unsigned ocg_a11y_announced(void);
void ocg_a11y_focus(ocg_acc_kind kind, uint64_t id);
/* A bar: a small window of its own beside the main one (the recording and
 * sharing bars), with a line of text and one or two buttons (items of kind
 * OCG_ACC_BUTTON; one with no invoke token is switched off). Published whole
 * whenever it changes, and served as that window's own tree; closed before the
 * window is destroyed. */
void ocg_a11y_bar_publish(SDL_Window *w, const char *aid, const char *name, const char *line,
                         const ocg_acc_item *buttons, int n);
void ocg_a11y_bar_close(SDL_Window *w);

#ifdef __EMSCRIPTEN__
/* The page's accessible mirror invokes the item whose id is (hi << 32 | lo):
 * called from its script. */
void ocg_web_a11y_invoke(uint32_t hi, uint32_t lo);
#endif

#endif /* OCG_A11Y_H */
