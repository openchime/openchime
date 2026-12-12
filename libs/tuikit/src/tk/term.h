/*
 * tuikit — the terminal (tk_term): the subset of termbox2 v2.5.0's interface
 * the toolbox and the terminal client use, under tuikit's own names, with
 * termbox2's values, so the same program draws on either backend. termbox2
 * itself drives /dev/tty through termios and is POSIX-only: on POSIX these
 * functions call it (term.linux.c asserts every value here equals its own); on
 * Windows term.win32.c implements them over the Console API (ARCH-81).
 *
 * The attribute model is termbox2's default build (TB_OPT_ATTR_W unset, 16):
 * an attribute is 16 bits, colors are 0..8 (or an xterm-256 index in 256-color
 * output), and TK_BOLD and TK_REVERSE are the 0x0100 and 0x0400 flags.
 */

#ifndef TK_TERM_H
#define TK_TERM_H

#include <stdint.h>
#include <stddef.h>

typedef uint16_t tk_attr;

typedef struct tk_event {
    uint8_t  type;   /* TK_EVENT_*                     */
    uint8_t  mod;    /* TK_MOD_* bitset                */
    uint16_t key;    /* TK_KEY_* (0 if a printable ch) */
    uint32_t ch;     /* Unicode codepoint             */
    int32_t  w;      /* resize width                  */
    int32_t  h;      /* resize height                 */
    int32_t  x;      /* mouse x                       */
    int32_t  y;      /* mouse y                       */
} tk_event;

/* Return codes */
#define TK_OK    0
#define TK_ERR  -1

/* Event types */
#define TK_EVENT_KEY     1
#define TK_EVENT_RESIZE  2
#define TK_EVENT_MOUSE   3

/* Modifier bits */
#define TK_MOD_ALT     1
#define TK_MOD_CTRL    2
#define TK_MOD_SHIFT   4
#define TK_MOD_MOTION  8

/* Input modes (bitset) */
#define TK_INPUT_CURRENT 0
#define TK_INPUT_ESC     1
#define TK_INPUT_ALT     2
#define TK_INPUT_MOUSE   4

/* Keys (control range == the raw control codes) */
#define TK_KEY_CTRL_B     0x02
#define TK_KEY_CTRL_C     0x03
#define TK_KEY_CTRL_D     0x04
#define TK_KEY_CTRL_E     0x05
#define TK_KEY_CTRL_F     0x06
#define TK_KEY_CTRL_G     0x07
#define TK_KEY_BACKSPACE  0x08
#define TK_KEY_TAB        0x09
#define TK_KEY_CTRL_K     0x0b
#define TK_KEY_CTRL_L     0x0c
#define TK_KEY_ENTER      0x0d
#define TK_KEY_CTRL_N     0x0e
#define TK_KEY_CTRL_O     0x0f
#define TK_KEY_CTRL_Q     0x11
#define TK_KEY_CTRL_R     0x12
#define TK_KEY_CTRL_T     0x14
#define TK_KEY_CTRL_U     0x15
#define TK_KEY_CTRL_W     0x17
#define TK_KEY_CTRL_Y     0x19
#define TK_KEY_ESC        0x1b
#define TK_KEY_SPACE      0x20
#define TK_KEY_BACKSPACE2 0x7f

/* Special keys (top of the u16 space, same as termbox2) */
#define TK_KEY_PGUP             (0xffff - 16)
#define TK_KEY_PGDN             (0xffff - 17)
#define TK_KEY_ARROW_UP         (0xffff - 18)
#define TK_KEY_ARROW_DOWN       (0xffff - 19)
#define TK_KEY_ARROW_LEFT       (0xffff - 20)
#define TK_KEY_ARROW_RIGHT      (0xffff - 21)
#define TK_KEY_MOUSE_LEFT       (0xffff - 23)
#define TK_KEY_MOUSE_WHEEL_UP   (0xffff - 27)
#define TK_KEY_MOUSE_WHEEL_DOWN (0xffff - 28)

/* Colors + attributes (16-bit / normal mode) */
#define TK_DEFAULT  0x0000
#define TK_BLACK    0x0001
#define TK_RED      0x0002
#define TK_GREEN    0x0003
#define TK_YELLOW   0x0004
#define TK_BLUE     0x0005
#define TK_MAGENTA  0x0006
#define TK_CYAN     0x0007
#define TK_WHITE    0x0008
#define TK_BOLD     0x0100
#define TK_REVERSE  0x0400

/* Output modes (termbox2 values): 8-color vs xterm-256. */
#define TK_OUTPUT_CURRENT 0
#define TK_OUTPUT_NORMAL  1
#define TK_OUTPUT_256     2

/* The functions the toolbox and the terminal client call. */
int tk_term_init(void);
int tk_term_shutdown(void);
int tk_term_width(void);
int tk_term_height(void);
int tk_term_clear(void);
int tk_term_present(void);
int tk_term_set_cell(int x, int y, uint32_t ch, tk_attr fg, tk_attr bg);
int tk_term_set_input_mode(int mode);
int tk_term_set_output_mode(int mode);
int tk_term_poll_event(tk_event *event);
int tk_term_peek_event(tk_event *event, int timeout_ms);

#endif /* TK_TERM_H */
