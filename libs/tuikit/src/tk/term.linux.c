/*
 * tuikit — the terminal layer on Linux (tk/term.h): termbox2, which the build
 * compiles apart (ext_termbox2, TB_IMPL).
 */
#include "tk/term.h"

#include "termbox2.h"

/* tk/term.h's values are termbox2's own; a difference would draw the wrong
 * colors or read the wrong keys, so it does not compile. */
#define SAME(name) _Static_assert(TK_##name == TB_##name, "TK_" #name " is not termbox2's TB_" #name)
SAME(OK); SAME(ERR); SAME(EVENT_KEY); SAME(EVENT_RESIZE); SAME(EVENT_MOUSE);
SAME(MOD_ALT); SAME(MOD_CTRL); SAME(MOD_SHIFT); SAME(MOD_MOTION);
SAME(INPUT_CURRENT); SAME(INPUT_ESC); SAME(INPUT_ALT); SAME(INPUT_MOUSE);
SAME(KEY_CTRL_B); SAME(KEY_CTRL_C); SAME(KEY_CTRL_D); SAME(KEY_CTRL_E); SAME(KEY_CTRL_N); SAME(KEY_CTRL_U); SAME(KEY_CTRL_Y); SAME(KEY_CTRL_F); SAME(KEY_CTRL_G); SAME(KEY_BACKSPACE); SAME(KEY_TAB);
SAME(KEY_CTRL_K); SAME(KEY_ENTER); SAME(KEY_CTRL_O); SAME(KEY_CTRL_Q); SAME(KEY_CTRL_R);
SAME(KEY_CTRL_T); SAME(KEY_CTRL_W); SAME(KEY_ESC); SAME(KEY_SPACE); SAME(KEY_BACKSPACE2);
SAME(KEY_PGUP); SAME(KEY_PGDN); SAME(KEY_ARROW_UP); SAME(KEY_ARROW_DOWN); SAME(KEY_ARROW_LEFT);
SAME(KEY_ARROW_RIGHT); SAME(KEY_MOUSE_LEFT); SAME(KEY_MOUSE_WHEEL_UP); SAME(KEY_MOUSE_WHEEL_DOWN);
SAME(DEFAULT); SAME(BLACK); SAME(RED); SAME(GREEN); SAME(YELLOW); SAME(BLUE); SAME(MAGENTA);
SAME(CYAN); SAME(WHITE); SAME(BOLD); SAME(REVERSE);
SAME(OUTPUT_CURRENT); SAME(OUTPUT_NORMAL); SAME(OUTPUT_256);
_Static_assert(sizeof(tk_attr) == sizeof(uintattr_t), "tk_attr is not termbox2's attribute width");

/* termbox2's event, as tuikit's. */
static void from_tb(const struct tb_event *t, tk_event *e) {
    e->type = t->type;
    e->mod = t->mod;
    e->key = t->key;
    e->ch = t->ch;
    e->w = t->w;
    e->h = t->h;
    e->x = t->x;
    e->y = t->y;
}

int tk_term_init(void)                { return tb_init(); }
int tk_term_shutdown(void)            { return tb_shutdown(); }
int tk_term_width(void)               { return tb_width(); }
int tk_term_height(void)              { return tb_height(); }
int tk_term_clear(void)               { return tb_clear(); }
int tk_term_present(void)             { return tb_present(); }
int tk_term_set_input_mode(int mode)  { return tb_set_input_mode(mode); }
int tk_term_set_output_mode(int mode) { return tb_set_output_mode(mode); }

int tk_term_set_cell(int x, int y, uint32_t ch, tk_attr fg, tk_attr bg) {
    return tb_set_cell(x, y, ch, fg, bg);
}

int tk_term_poll_event(tk_event *event) {
    struct tb_event t;
    int rc = tb_poll_event(&t);
    if (rc == TB_OK) from_tb(&t, event);
    return rc;
}

int tk_term_peek_event(tk_event *event, int timeout_ms) {
    struct tb_event t;
    int rc = tb_peek_event(&t, timeout_ms);
    if (rc == TB_OK) from_tb(&t, event);
    return rc;
}
