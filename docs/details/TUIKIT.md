# tuikit — the OpenChime TUI toolbox

`tuikit` is an in-tree C library that merges the terminal layer (termbox2 + the Windows
console backend + utf8proc width) with a small set of widgets, a formatting/style layer, and
a keymap/help model. It is the foundation the OpenChime TUI is built from, and it is written
to be **generic and reusable** — nothing in `tuikit` knows about OpenChime, `oca_model`, or
chat. See ARCH-83 for the decision record.

It is **not** a Bubble Tea runtime port. There is no Model/Update/View loop and no async Cmd
system — `tuikit` is a widget library of plain C structs + functions. The app owns the widget
structs and drives them from its own event loop.

## What's in the box

**Terminal layer**
- `tk_term` — merges termbox2 (POSIX single-header) + the Windows Console backend behind one
  API (init/shutdown/present/poll + raw cell ops). Owns the single `TB_IMPL` instantiation.

**Primitives**
- `tk_draw` — width-correct text: `tk_cp_width`, `tk_str_width`, `tk_text` (clipped UTF-8
  blit), `tk_text_right` (right-aligned blit), `tk_fill`. Wraps `utf8proc` so every glyph's
  display width is correct (the thing that otherwise corrupts a whole layout).
- `tk_style` — bordered boxes: `tk_panel` (titled, focus-aware border) and `tk_box` (border +
  cleared interior, the frame under a modal). There is deliberately no full Lip Gloss-style struct (padding/align/
  attrs) — helpers grow here as widgets need them.
- `tk_qr` — a QR code as terminal text: `tk_qr_render` gives the rows, two modules to a cell
  in half blocks, with a quiet zone (the device code's URL, [AUTH.md](./AUTH.md) §8.11). Pure, no terminal;
  the encoding is `external/qrcodegen`.

**Theme / color**
- `tk_theme` — semantic 256-color tokens (`bg`, `surface`, `fg`, `muted`, `faint`, `accent`,
  `accent2`, `sel_bg`, `sel_fg`, `border`, `border_active`, `ok`, `warn`, `err`,
  `presence_on/away/off`, `header_bg`, `footer_bg`). One dark default, returned by
  `tk_theme_active()`; every widget draws through it. See **Color model** below.

**Widgets (the 6)**
- `tk_list` — generic filterable/selectable list (items + a render delegate). Arrow-nav with
  always-live type-to-filter (no `/` gate, no `j/k`). The backbone of the TUI's action menus.
- `tk_input` — single-line text field (placeholder, password echo; end cursor, append/backspace
  only — no left/right movement; fixed 512-byte UTF-8 buffer).
- `tk_modal` — centered overlay frame. Draws the box and returns the inner rect; **focus
  capture is the app's job** (it routes events to the modal's widgets while open).
- `tk_palette` — an opencode-style command palette: a borrowed item array
  (`section`/`label`/`desc`/`keyhint`/`id`), always-on incremental search, ↑/↓ select,
  Enter → id, Esc cancels; section headers in `accent`, right-aligned key hints, gray
  descriptions; self-centers as its own modal. Backs the Ctrl+K / `:` action launcher.

**Keymap / help**
- `tk_key` — bindings as data (`tk_binding { key, ch, help_key, help_desc, enabled }`) and
  a footer of hints drawn from them (`tk_help_footer`), so the hints cannot drift from the
  bindings. The TUI's key handling and `?` screen are still hand-written.

## Color model

The toolbox runs in **256-color** mode (`tb_set_output_mode(TB_OUTPUT_256)`) — set by the app
at startup. Widgets never hardcode palette indices; they draw through the semantic
tokens `tk_theme_active()` returns.

One gotcha is baked in: termbox2's named color constants (`TB_RED`, `TB_GREEN`, …) are
off-by-one in 256-color mode. `libs/tuikit/src/tk/theme.h` therefore `#undef`s and **remaps** the eight names
to their true xterm-256 indices, so a named color still looks like its name. Every color-writing
translation unit includes `libs/tuikit/src/tk/theme.h` — but `libs/tuikit/src/tk/term.linux.c` must **never** include it, because
termbox2's own `TB_IMPL` there relies on the original (unremapped) constants.

## Widget API shape

Every widget is a struct the app owns, with an init / handle-event / draw triad:

```c
typedef struct tk_list tk_list;
void      tk_list_init(tk_list *l, const tk_list_opts *o);         /* delegate + count fn */
tk_result tk_list_handle(tk_list *l, const tk_event *ev);   /* TK_NONE/USED/SELECT/CANCEL/CHANGED */
void      tk_list_draw(tk_list *l, tk_rect r);
int       tk_list_selected(tk_list *l);
```

Shared types: `tk_rect { int x, y, w, h }`; events are `tk_event` (`tk/term.h`, termbox2's event under tuikit's name); results are a small
`tk_result` enum. Widgets render generic data through a **delegate callback** — the app
supplies a function that formats item *i* into a styled string. This is the rule that keeps
`tuikit` free of app types: e.g. the TUI's action menu is a `tk_list` whose delegate
(`menu_text`) reads the app's menu array, but `tk_list` itself never sees it.

## Blocks

An app's blocks ([APPS.md](./APPS.md) §7) are not a `tuikit` widget: they are
chat, so they live in the app (`libs/octui/src/ocui/blocks.c`), drawn with the widgets
above. One parser (`libs/octext/src/oct/blocks.c`) reads them for the daemon and both
clients, and gives every block a text form: what the terminal client shows in the place
of the message's text, and what a notification or a search says. Each block is one line
or more:

| Block or element | Text form |
|---|---|
| `header` | its text |
| `divider` | `----` |
| `section` | its text, then its fields, then its accessory, a line each |
| `context` | its elements joined ` \| ` |
| `actions` | its elements, space-separated |
| `input` | `Label: ` (`Label (optional): `), its element, then its hint on a line of its own |
| `image` | `[image: <alt>] <title>` |
| `rich_text` | its words, with `<@U…>`, `<#C…>`, `:emoji:`, `1. ` and `- ` lists and `> ` quotes |
| `markdown` | its text |
| `table` | a line a row, its cells joined ` \| ` |
| `file` | `[file]` |
| `video` | `[video: <title>] <address>` |
| `alert` | its words, after `Info: `, `Warning: `, `Error: ` or `Success: ` for those levels |
| `card` | `[image: <alt>]`, title, subtitle, body, subtext, a line each, then its buttons |
| `carousel` | each card's, in order |
| `container` | its title, subtitle, then what it holds; collapsed, its title only |
| `layout` | its label when shown, then each item's in reading order |
| `context_actions` | its elements, space-separated |
| `data_table` | its caption, then a line a row, its cells joined ` \| ` |
| `data_visualization` | its title; a pie a line a segment, `<label>: <value> (<share>%)`; else `<y> by <x>` and a line a series, `<name>: <category> <value>, …` |
| `plan`, `task_card` | the plan's title; each task `[<status>] <title>`, its details, output and sources indented |
| a block the client does not know | its words, else `[<type> block]` |
| `button` | `[<label>]` |
| a select (static, external, users, conversations, channels, single or multi) | `[<chosen, or the placeholder> v]` |
| `overflow` | `[...]` |
| `datepicker`, `timepicker`, `datetimepicker` | `[date: <YYYY-MM-DD>]`, `[time: <HH:MM>]`, `[date and time: <YYYY-MM-DD HH:MM> UTC]` |
| `checkboxes` | a line an option, `[x] ` checked, `[ ] ` not |
| `radio_buttons` | a line an option, `(*) ` chosen, `( ) ` not |
| `plain_text_input`, `email_text_input`, `url_text_input`, `number_input` | `[<value, or the placeholder>]` |
| `file_input` | `[file]` |
| `feedback_buttons` | `[+ <positive>] [- <negative>]` |
| `icon_button` | `[<label>]` |
| `rich_text_input` | `[<words, or the placeholder>]` |
| `url_source` | `<words> (<address>)` |

What can be acted on is offered as a list of choices, in order (`ocui_blocks_choices`): a
button is pressed, and one with a link opens it too; an overflow is one choice per option; a
static select opens a menu of its options, `(*)` chosen, or `[x]` for a multi-select; a
checkbox is toggled and a radio button chosen, one choice per option; the other selects,
the pickers, the inputs and a file are typed at a prompt that says what it wants
(a rich text input's words too, its spaces kept; `Date (YYYY-MM-DD)`, `Time (HH:MM)`, `Date and time (YYYY-MM-DD HH:MM)`, `Email address`,
`Address (https://...)`, `Number`, `Person's name`, `Path of the file`, `Text`), the
typed value checked before it is sent: a real date, a time within the day, a number
within its bounds, an address that starts `https://`, text within its lengths. A date
and time is read in the reader's zone and sent as Unix seconds. Feedback buttons are two
choices, 👍 and 👎; an icon button is a choice only for the people it is shown to. Inside a
container, a carousel or a layout, the elements of the blocks it holds are offered in
reading order, a card's buttons among them.

## Dependencies & boundaries

- `tuikit` depends **only** on `external/termbox2`, `external/utf8proc` and
  `external/qrcodegen` (for `tk_qr`).
- It must **never** include the app-core (`libs/ocapp/`), `oca_model`, `oca_client`, or any OpenChime header.
- Chat-specific code stays in the app (`libs/octui/src/ocui/main.c`: the message/roster/search row
  builders, `layout()`, the `ws_session` table; and `config.c`). The credential backends are **not** among them — they live in
  `libs/ocplat/src/ocp/` (`libs/ocplat/src/ocp/secret.linux.c`, `libs/ocplat/src/ocp/secret.win32.c`) behind the `ocp_secret`
  vtable (`libs/ocplat/src/ocp/secret.h`), because both frontends use them.

## Build

Compiled into the TUI targets (repo style — one gcc invocation, no separate archive step):
`TUIKIT_SRC := $(wildcard libs/tuikit/src/tk/*.c) $(QRCODEGEN)` +
`TUIKIT_INC` (`-Ituikit -Iexternal/qrcodegen`), added to both the Linux
and the Windows TUI.
`tk_term` owns the Windows console backend. `termbox2.h`/`utf8proc`/`qrcodegen` stay
vendored in `external/`. The build archives tuikit as `build/<flavour>/lib/libtuikit.a`.
