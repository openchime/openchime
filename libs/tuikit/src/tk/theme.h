/*
 * tuikit — theme tokens (tk_theme). Semantic 256-color slots so widgets and the
 * app reference roles (accent, muted, selection, …) instead of raw TB_* / palette
 * indices. Requires 256-color output (tk_term_set_output_mode(TK_OUTPUT_256)); values
 * are xterm-256 indices (0 = terminal default; 232-255 = grayscale ramp; 16-231 =
 * the 6×6×6 cube). TK_BOLD is still OR'd in by callers where an *attribute* (not a
 * color) is wanted.
 */

#ifndef TK_THEME_H
#define TK_THEME_H

#include "tk/term.h"   /* tk_attr + the original TB_* */

/* In 256-color output, the color value is a raw xterm-256 index, but termbox2's
 * named constants are offset by one (TK_DEFAULT=0 so TK_BLACK=1, TK_RED=2, …) —
 * so TK_RED(2) would emit index 2 = green. Remap the 8 names to their true xterm
 * indices: indices 1..7 ARE the standard ANSI colors, so the on-screen look is
 * identical to the old 8-color mode, while values 8..255 (the theme tokens below)
 * now render as real 256 colors. TK_DEFAULT(0) and the TK_BOLD/TK_REVERSE
 * attribute bits are unchanged. This header is included by every color-writing
 * TU (widgets + app); term.linux.c does NOT include it, so termbox2's own
 * implementation keeps the original constants and just passes numbers through. */
#undef  TK_BLACK
#undef  TK_RED
#undef  TK_GREEN
#undef  TK_YELLOW
#undef  TK_BLUE
#undef  TK_MAGENTA
#undef  TK_CYAN
#undef  TK_WHITE
#define TK_BLACK   8   /* bright-black / gray (matches the old TK_BLACK|TK_BOLD) */
#define TK_RED     1
#define TK_GREEN   2
#define TK_YELLOW  3
#define TK_BLUE    4
#define TK_MAGENTA 5
#define TK_CYAN    6
#define TK_WHITE   7

typedef struct {
    tk_attr bg;             /* app background (0 = terminal default) */
    tk_attr surface;        /* panels, header/footer bars */
    tk_attr fg;             /* primary text */
    tk_attr muted;          /* secondary text (timestamps, descriptions) */
    tk_attr faint;          /* tertiary (key hints, disabled) */
    tk_attr accent;         /* section headers, active borders, prompts */
    tk_attr accent2;        /* secondary accent (badges, highlights) */
    tk_attr sel_bg, sel_fg; /* selected row */
    tk_attr border;         /* inactive panel/modal border */
    tk_attr border_active;  /* focused panel / modal border */
    tk_attr ok, warn, err;  /* status colors */
    tk_attr presence_on, presence_away, presence_off;
    tk_attr header_bg, footer_bg;
} tk_theme;

/* The active theme (a default is provided; swap later for user themes). */
const tk_theme *tk_theme_active(void);

/* The 256-colour cell nearest `rgb` (0xRRGGBB), by squared distance over the 6x6x6 cube
 * and the grey ramp (16 to 255), the lower on a tie. The first sixteen are the terminal's
 * own to colour, so never one of those. */
tk_attr tk_theme_nearest256(uint32_t rgb);

#endif /* TK_THEME_H */
