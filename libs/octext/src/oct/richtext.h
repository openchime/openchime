/*
 * OpenChime — message formatting (REQ-220, ARCH-100).
 *
 * The parser for the dialect [MARKDOWN.md](../docs/details/MARKDOWN.md) specifies:
 * a Slack-compatible subset of inline emphasis extended with real lists.
 *
 * Shared by every frontend and by the daemon. Rendering formatting needs no
 * server knowledge, but reading a message aloud does: the daemon turns a body
 * into speakable text before it is synthesized (ARCH-111, libs/octext/src/oct/speakable.c),
 * and it must agree with the frontends about what is a code block and what is a
 * delimiter. One implementation is what stops the TUI, the GUI and the spoken
 * version drifting about what counts as bold.
 *
 * It returns SPANS OVER THE ORIGINAL BYTES and never a rewritten string. The
 * body a client renders is byte-identical to the body the daemon stored, which
 * keeps FTS5 search, migration 0021's mention offsets and message editing all
 * addressing the same text.
 */

#ifndef OCT_RICHTEXT_H
#define OCT_RICHTEXT_H

#include <stddef.h>
#include <stdint.h>

#include "oct/url.h"   /* oct_url_span */

/* Styles. A span carries exactly one construct; OCT_RT_DELIM is OR-ed in to say
 * "these bytes are the construct's delimiter, not its content" so a frontend
 * can dim `*`…`*` while keeping a `- ` bullet visible. */
enum {
    OCT_RT_BOLD      = 0x0001,   /* *bold* or **bold** */
    OCT_RT_ITALIC    = 0x0002,   /* _italic_ */
    OCT_RT_STRIKE    = 0x0004,   /* ~struck~ */
    OCT_RT_CODE      = 0x0008,   /* `inline code` */
    OCT_RT_CODEBLOCK = 0x0010,   /* ```fenced```, may span lines */
    OCT_RT_QUOTE     = 0x0020,   /* > quoted */
    OCT_RT_BULLET    = 0x0040,   /* - item */
    OCT_RT_ORDERED   = 0x0080,   /* 1. item */
    OCT_RT_LINK      = 0x0100,   /* a bare http(s) URL, autolinked */
    OCT_RT_LABELLED  = 0x0200,   /* [label](https://...): the label; its address
                                 * is in the `](...)` delimiter after it, found
                                 * with oct_rt_target */
    OCT_RT_TABLE     = 0x0400,   /* a pipe table, the whole of it: one span over
                                 * every byte; its rows and cells come from
                                 * oct_rt_tables, and no other span from
                                 * oct_rt_scan falls inside it */
    OCT_RT_BREAK     = 0x0800,   /* `<br>` in a table cell: a line break. Only
                                 * oct_rt_scan_cell reports it; the bytes are the
                                 * whole construct, drawn as a new line */
    OCT_RT_TIME      = 0x1000,   /* `<time:2026-10-30T15:00Z>`: a moment, the
                                 * whole token, drawn as its time in the
                                 * reader's zone (oct_rt_time_value,
                                 * oct_rt_time_text); no delimiter span */

    OCT_RT_SPOILER   = 0x2000,   /* >!hidden!< on one line: the hidden text, between
                                 * two OCT_RT_DELIM | OCT_RT_SPOILER spans */
    OCT_RT_SPOILER_BLOCK = 0x4000, /* ```spoiler Label ... ```: the hidden lines,
                                 * between the opening line (label included) and
                                 * the closing fence, both OCT_RT_DELIM |
                                 * OCT_RT_SPOILER_BLOCK; see oct_rt_spoilers */

    OCT_RT_DELIM     = 0x8000,   /* the delimiter bytes of the construct above */

    OCT_RT_MATH      = 0x10000,  /* $$x^2$$ within a line: a formula (MARKDOWN.md §1f),
                                 * its source between two OCT_RT_DELIM | OCT_RT_MATH
                                 * spans; nothing inside it is other markup */
    OCT_RT_MATHBLOCK = 0x20000,  /* lines between a line of `$$` and the next one: a
                                 * formula shown on its own line, the two `$$` lines
                                 * OCT_RT_DELIM | OCT_RT_MATHBLOCK */
    OCT_RT_COLOR     = 0x40000   /* `#3366ff` or `#f80`: a hex colour, the whole of
                                 * it, which a frontend may show a swatch of
                                 * (oct_rt_color_value); no delimiter span */
};

typedef struct {
    size_t   start;   /* byte offset into the body */
    size_t   len;     /* bytes */
    uint32_t style;   /* one OCT_RT_* construct, optionally | OCT_RT_DELIM */
} oct_rt_span;

/* Per message. Generous for real use; a bound so a pathological body cannot
 * make a keystroke do unbounded work — the composer re-scans on every one. */
#define OCT_RT_MAX 128

/* Scan `body` (`len` bytes, not necessarily NUL-terminated) and write up to
 * `max` spans to `out`. Returns how many were found, which MAY EXCEED `max` so
 * a caller can tell it was truncated. `out` may be NULL when `max` is 0.
 *
 * Spans NEST rather than partition: `*bold with _italic_ inside*` yields a bold
 * span and an italic span inside it, and the style at a byte is the OR of every
 * span containing it. They arrive sorted by `start` ascending, and where two
 * share a start the enclosing one comes first.
 *
 * The rules, stated once so both frontends inherit them (MARKDOWN.md §2):
 *   - An INLINE opening delimiter must be preceded by whitespace, a line start,
 *     an opening bracket or another delimiter, and followed by a non-space; a
 *     closing one must be preceded by a non-space. So `2 * 3 * 4` is
 *     arithmetic and `a_variable_name` is an identifier.
 *   - Inline emphasis must close ON THE SAME LINE. A fenced code block need
 *     not; it is the only multi-line construct.
 *   - `\*` `\_` `\~` `` \` `` `\>` `\-` `\!` `\\` produce the literal character. The
 *     backslash is reported as a lone OCT_RT_DELIM span so a frontend can hide
 *     it; the character after it is plain text.
 *   - Code suppresses everything: no markup, and no escapes, inside a code span
 *     or a fenced block.
 *   - Block markers (`>`, `- `, `1. `) are matched at the start of a line,
 *     after optional indentation, and are exempt from the inline rules.
 *   - A bare `http://` or `https://` URL is autolinked: it yields one
 *     OCT_RT_LINK span over the address, with NO delimiter span, because there
 *     is no markup to hide — the address is its own label (MARKDOWN.md §4).
 *     Trailing sentence punctuation and an unbalanced closing bracket are left
 *     outside the span, so `(see https://example.com/a).` links the address and
 *     not the full stop. Only those two schemes are recognised: a link span is
 *     what a frontend turns into something the OS opens, so widening the set is
 *     a security decision and it is taken HERE rather than per frontend.
 *   - `<time:YYYY-MM-DDTHH:MM[:SS]Z>` is a time token (MARKDOWN.md §1c): one
 *     OCT_RT_TIME span over the whole token, which a frontend draws as that
 *     moment in the reader's own zone. The date and time must be real ones and
 *     in UTC (the `Z`); anything else is literal text. Not inside code.
 *   - `>!hidden!<` is a spoiler (MARKDOWN.md §1d): on one line and not empty,
 *     opening anywhere in it, at its start before any block marker is looked
 *     for: a line that begins `>!` and closes is no quote, one that does not
 *     close is. The text inside may carry emphasis, not another spoiler. Nothing
 *     else may cut one in two: emphasis, a link's label, a fence or a table's
 *     pipe that falls inside one is its text. Code is the exception, which
 *     suppresses a spoiler like anything else. A fenced block whose opening fence
 *     is followed by the word `spoiler` and an optional label (```spoiler
 *     Label) is a spoiler block: its lines are scanned as text, not code.
 *   - `[label](https://address)` is a labelled link: an OCT_RT_LABELLED span
 *     over the label, which may itself carry emphasis, with OCT_RT_DELIM |
 *     OCT_RT_LABELLED spans over the `[` and over `](address)`. The address
 *     follows the autolink rules exactly -- http or https, the same end -- and
 *     must be followed by the closing `)`; the label is one line, non-empty,
 *     with no brackets of its own. Anything else is literal text, in which the
 *     bare address still autolinks. Because the label can say anything, a
 *     frontend shows the address before opening one (MARKDOWN.md §4).
 *   - `#` and exactly three or six hex digits is a colour (MARKDOWN.md §1g): one
 *     OCT_RT_COLOR span over it all, when no letter, digit, `_` or `#` is just
 *     before or just after it. Not inside code, a link or a link's label, so
 *     `#general` and an address's `#fragment` stay what they are.
 *

 * Anything unmatched or ambiguous degrades to its literal source: an unclosed
 * delimiter yields no span at all, so a half-typed `*` never restyles the rest
 * of the message.
 */
size_t oct_rt_scan(const char *body, size_t len, oct_rt_span *out, size_t max);

/* The address a labelled link opens: for an OCT_RT_LABELLED span (the label,
 * not a delimiter) from oct_rt_scan over the same `body`, its offset and length.
 * Returns 1, or 0 when `span` is not a labelled link's label. */
int oct_rt_target(const char *body, size_t len, const oct_rt_span *span,
                 size_t *off, size_t *tlen);

/* ---- tables (MARKDOWN.md §1a) ----------------------------------------------
 *
 * A GitHub-style pipe table: a header row, a separator row of `---` cells
 * (`:---` left, `:---:` centre, `---:` right), then body rows, each a line with
 * at least one unescaped `|`. Leading and trailing pipes are optional and `\|`
 * is a literal pipe. The header and separator must have the same number of
 * cells, at most OCT_RT_TABLE_MAX_COLS; a body row with fewer cells has empty
 * ones, and extra cells are ignored. The table ends at a blank line or the first
 * line with no pipe. Never inside a fenced code block, and a line that begins
 * with a block marker (`>`, `- `, `1. `) does not start one. Anything else is
 * not a table and is scanned as text, so nothing typed is lost. */
#define OCT_RT_TABLE_MAX_COLS 20

enum { OCT_RT_ALIGN_NONE = 0, OCT_RT_ALIGN_LEFT, OCT_RT_ALIGN_CENTER, OCT_RT_ALIGN_RIGHT };

typedef struct {
    size_t   start, len;     /* the table's bytes: the header row's first byte to
                              * the end of its last row, the final newline not
                              * included -- the same range as its OCT_RT_TABLE span */
    uint8_t  cols;
    uint8_t  header;         /* 0 when every header cell is empty: no header row */
    uint32_t rows;           /* body rows, the header not counted */
    uint8_t  align[OCT_RT_TABLE_MAX_COLS];   /* OCT_RT_ALIGN_* per column */
} oct_rt_table;

/* A cell's content: its bytes with the surrounding spaces trimmed. len 0 for an
 * empty cell, or one a short row does not have. */
typedef struct { size_t start, len; } oct_rt_cell;

/* The tables in `body`, in order, up to `max` written to `out`. Returns how many
 * there are, which may exceed `max`, as oct_rt_scan does. */
size_t oct_rt_tables(const char *body, size_t len, oct_rt_table *out, size_t max);

/* Walk a table's rows: the header first (row 0, whether or not t->header), then
 * each body row; the separator is never a row. oct_rt_row_next fills `cells`
 * with t->cols entries and the row's index in *row, and returns 0 after the
 * last. Linear in the table's size however it is walked. */
typedef struct {
    const char *b;
    size_t      pos, end;
    uint32_t    row;
    uint8_t     cols;
} oct_rt_rowit;
void oct_rt_rows_begin(oct_rt_rowit *it, const char *body, size_t len, const oct_rt_table *t);
int  oct_rt_row_next(oct_rt_rowit *it, oct_rt_cell cells[OCT_RT_TABLE_MAX_COLS], uint32_t *row);

/* The inline spans of one cell (`len` bytes at `off` in `body`), with offsets
 * into `body`: emphasis, code, links and escapes as anywhere, plus OCT_RT_BREAK
 * for each `<br>` (`<br/>`, `<br />`, any case). No block markers: a cell is
 * one line of inline text. Returns the count, which may exceed `max`. */
size_t oct_rt_scan_cell(const char *body, size_t off, size_t len, oct_rt_span *out, size_t max);

/* ---- time tokens (MARKDOWN.md §1c) ---------------------------------------- */

/* The moment an OCT_RT_TIME span from oct_rt_scan over the same `body` names, in
 * Unix milliseconds. Returns 1, or 0 when `span` is not a time token. */
int oct_rt_time_value(const char *body, size_t len, const oct_rt_span *span, int64_t *ms);

/* The colour an OCT_RT_COLOR span names, as 0xRRGGBB; `#abc` is 0xaabbcc.
 * Returns 1, or 0 when `span` is no colour of `body`. */
int oct_rt_color_value(const char *body, size_t len, const oct_rt_span *span, uint32_t *rgb);

/* The token for `ms` (whole minutes; seconds are written when not zero) into
 * `out`, NUL-terminated. Returns its length, or 0 if `cap` is too small. */
size_t oct_rt_time_token(int64_t ms, char *out, size_t cap);

/* How a reader is shown a moment. `tz_min` is the reader's offset from UTC, in
 * minutes, AT that moment (a frontend asks its own clock); `utc` says there is
 * no reader -- the daemon's excerpts and speech -- and the text is UTC's,
 * saying so. `now_ms` decides "today". */
typedef struct oct_rt_clock {
    int     tz_min;
    int     time24;     /* 24-hour clock, else 12-hour with AM/PM */
    int     utc;
    int64_t now_ms;
    /* The reader's offset at any moment, when set: a line with several times
     * (an excerpt, a message's spoken name) is then right for each one across
     * a daylight-saving change, where `tz_min` is one moment's. */
    int   (*tz_at)(int64_t ms);
} oct_rt_clock;

enum { OCT_RT_TIME_SHORT = 0,   /* "15:00" today, else "Fri 30 Oct, 15:00", or
                                * with the year when it is not this year's */
       OCT_RT_TIME_FULL };      /* "Friday 30 October 2026, 15:00 (UTC+05:30)" */

/* `ms` as `clock` shows it, in the form `form`, into `out` (NUL-terminated).
 * Returns the length written. A `clock` of NULL is the daemon's: UTC, 24-hour,
 * "today" by the system clock. */
size_t oct_rt_time_text(int64_t ms, const oct_rt_clock *clock, int form, char *out, size_t cap);

/* ---- spoilers (MARKDOWN.md §1d) ------------------------------------------- */

/* One spoiler, the whole construct: [start, start+len) from its opening
 * delimiter to the end of its closing one; [hidden, hidden+hidden_len) the
 * text it hides; its label, empty for none (always for the inline form); `cell`
 * says it is in a table's cell, and `extra` one past the table's columns, which a
 * grid does not draw. */
typedef struct {
    size_t start, len;
    size_t hidden, hidden_len;
    size_t label, label_len;
    int    block;
    int    cell;
    int    extra;
} oct_rt_spoiler;

/* The spoilers in `body`, in order, up to `max`; returns how many there are
 * (which may exceed `max`). `out` may be NULL when `max` is 0. Those in a
 * table's cells are among them, the cells past its columns too, although
 * oct_rt_scan reports a table as one span; one inside a spoiler block goes with
 * the block. It allocates nothing, so it cannot fail: 0 always means none. */
size_t oct_rt_spoilers(const char *body, size_t len, oct_rt_spoiler *out, size_t max);

/* `body` with each spoiler in its covered form, "[spoiler]" or "[spoiler: Label]",
 * and every other byte kept: a body as a frontend that shows the source shows it
 * (the terminal client). Nothing after the 32nd spoiler. Returns a malloc'd
 * string, or NULL when there is none (or no memory). */
char *oct_rt_spoilers_covered(const char *body, size_t len);

/* `body` with the text each spoiler hides removed, and every other byte kept: its
 * delimiters, a block's opening line with its label, and all that is outside one.
 * What the daemon indexes for search, so a word that is only hidden finds nothing
 * (MARKDOWN.md §1d). Every spoiler, however many. At most `cap` bytes with the
 * NUL, cut at a UTF-8 boundary; returns the length written, and 0 (an empty
 * string) on no memory rather than give hidden text away. */
size_t oct_rt_unspoiled(const char *body, size_t len, char *out, size_t cap);

/* Whether byte `offset` of `body` is text a spoiler hides; every spoiler, however
 * many. On no memory it answers 1, the reading that shows less. */
int oct_rt_in_spoiler(const char *body, size_t len, size_t offset);

/* Where `body` opens a spoiler it does not close: the offset of the first `>!`
 * that is neither part of a spoiler, nor in code, nor escaped (`\>!`), or
 * (size_t)-1 when there is none. A composer refuses to send such a body, which
 * would show what its writer meant to hide (MARKDOWN.md §1d). */
size_t oct_rt_open_spoiler(const char *body, size_t len);

/* oct_keyword_match, skipping each match that is text a spoiler hides: the first
 * match of `term` that a reader sees. A keyword inside a spoiler alerts nobody,
 * and the same word outside it still does (MARKDOWN.md §1d). */
int oct_rt_keyword_match(const char *body, size_t len, const char *term,
                        size_t *span_start, size_t *span_len);

/* The addresses in `body` that are not in a spoiler, in order, up to `max`: what
 * the daemon may fetch and show a card for, since a card would show under the
 * message what the spoiler hides (MARKDOWN.md §1d). Looks at the first 64
 * addresses, and past that reports none, nor any on no memory. */
size_t oct_rt_visible_urls(const char *body, size_t len, oct_url_span *out, size_t max);

/* `body` as a one-line excerpt shows it without giving anything away: each
 * spoiler becomes "[spoiler]", or "[spoiler: Label]", each table its one line
 * (as oct_rt_flatten), each time token its text in UTC, and every other byte
 * is kept. At most `cap` bytes with the NUL, cut at a UTF-8 boundary; returns
 * the length written. Every excerpt -- the client's previews and toasts, the
 * daemon's excerpt fields -- hides spoilers this way (oct_rt_flatten_at, with
 * the reader's clock where there is one). */
size_t oct_rt_plain_excerpt(const char *body, size_t len, char *out, size_t cap);

/* `body` on one line for an excerpt -- a sidebar preview, a toast, a search
 * hit: each table becomes "Table: N rows × M columns", each time token its
 * short text for `clock` (NULL: UTC, saying so), each spoiler is hidden (as
 * oct_rt_plain_excerpt), and every other byte is kept. Past the 32nd table or the
 * 32nd spoiler nothing is kept, rather than show something hidden.
 * Writes at most `cap` bytes including the NUL, cutting only at a UTF-8
 * boundary, and returns the length written. */
size_t oct_rt_flatten_at(const char *body, size_t len, const oct_rt_clock *clock, char *out, size_t cap);

/* Only the time tokens of `body` replaced by their short text for `clock`,
 * those in a table's cells too, and every other byte kept, a table's pipes,
 * alignment row and `<br>` included: a body as a frontend that shows the source
 * shows it (the terminal client, MARKDOWN.md §5). Returns a malloc'd string, or
 * NULL when there is no token (show `body` as it is) or no memory. */
char *oct_rt_local_times(const char *body, size_t len, const oct_rt_clock *clock);

/* oct_rt_flatten_at for no reader: time tokens in UTC, spoilers hidden. */
size_t oct_rt_flatten(const char *body, size_t len, char *out, size_t cap);

/* ---- workspace linkifiers (MARKDOWN.md §4) ------------------------------
 *
 * A pattern (oct/re.h) and an https template, such as `ENG-(\d+)` and
 * `https://tracker.example/ENG-{1}`. Text a pattern matches, outside code,
 * links and other constructs, becomes a link to the template with `{1}`..`{9}`
 * filled from its groups. Applied when a body is read (oct_rt_scan), never
 * stored. */
#include "oct/re.h"
#define OCT_LINKIFY_MAX           50
#define OCT_LINKIFY_TEMPLATE_MAX  300

typedef struct {
    oct_re *re;
    char    tmpl[OCT_LINKIFY_TEMPLATE_MAX + 1];
} oct_linkifier;

/* Whether `pattern` and `tmpl` make a linkifier: the pattern compiles, the
 * template starts https://, is at most OCT_LINKIFY_TEMPLATE_MAX bytes, and
 * names only groups the pattern has. 1, or 0 with the reason in `why`. */
int oct_linkifier_check(const char *pattern, const char *tmpl, char *why, size_t why_cap);

/* The linkifiers oct_rt_scan applies, in order, until set again; the list is
 * the caller's and must outlive its use. NULL or 0 for none. */
void oct_rt_linkifiers_set(const oct_linkifier *list, size_t n);

/* Linkified spans added to `spans` (`n` of them, sorted by start, room for
 * `max`): each match of a linkifier, in order of the list, that overlaps no
 * code, link, time, table or earlier match, as an OCT_RT_LABELLED span with no
 * delimiters. The new count, kept sorted. */
size_t oct_rt_linkify(const char *body, size_t len, oct_rt_span *spans, size_t n, size_t max);

/* The address a link span opens, into `out`: a bare link's own text, a
 * labelled link's address, or a linkified span's expanded template. 1, or 0
 * when `span` is none of them (or `out` too small). */
int oct_rt_target_url(const char *body, size_t len, const oct_rt_span *span, char *out, size_t cap);

/* `body` with each linkified match followed by its address in angle
 * brackets, `ENG-42 <https://t.example/ENG-42>`, for a client that shows text
 * as written (the terminal's): heap, NUL-terminated; NULL when nothing is
 * linkified (or out of memory), the body then shown as it is. */
char *oct_rt_linkified_text(const char *body, size_t len);

#endif /* OCT_RICHTEXT_H */
