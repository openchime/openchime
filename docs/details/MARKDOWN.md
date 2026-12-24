# OpenChime — Message Formatting (REQ-220, ARCH-100)

The markup a message body may contain, how it is parsed, and where. This is the
contract every client renders against; it is not "some Markdown".

**Summary.** A **Slack-compatible subset** for inline emphasis, extended with
real list syntax, parsed **client-side in `libs/octext/src/oct/richtext.c`** and never
rendered by the daemon. The stored body stays **plain UTF-8** (REQ-054) with the markup in band —
no schema change, no second representation, and a client that cannot render a
construct shows its source legibly.

---

## 1. The syntax

| Construct | Syntax | Notes |
|---|---|---|
| Bold | `*bold*` | A **single** asterisk, as Slack. `**bold**` is accepted too — see §4. |
| Italic | `_italic_` | |
| Strikethrough | `~struck~` | |
| Inline code | `` `code` `` | Suppresses all other markup inside it. |
| Code block | ` ```…``` ` | Fenced; may span lines. Suppresses everything inside. |
| Blockquote | `> quoted` | At the start of a line. `>!` that closes on the line is a spoiler instead — see §1d. |
| Bulleted list | `- item` | At the start of a line. **Not Slack** — see §4. |
| Ordered list | `1. item` | At the start of a line. **Not Slack** — see §4. |
| Link | `https://example.com` | Not typed as markup: a bare `http`/`https` address is **autolinked**. |
| Labelled link | `[label](https://example.com)` | Text that links to an address. The reader always sees the address before it opens — see §4. |
| Table | `\| a \| b \|` over `\|---\|---\|` | A pipe table, as GitHub writes it — see §1a. |
| Time | `<time:2026-10-30T15:00Z>` | A moment, shown to each reader in their own zone — see §1c. |
| Spoiler | `>!hidden!<`, or ` ```spoiler Label ` … ` ``` ` | Covered until each reader chooses to see it — see §1d. |
| Mention by id | `<@U42>`, or `<@U42\|label>` | A person named by their id, shown as their name — see §1e. |
| Formula | `$$\frac{a}{b}$$`, or `$$` lines around one | Typeset in the desktop client — see §1f. |

Emphasis nests (`*bold with _italic_ inside*`); code does not — everything inside
a code span or block is literal, including other delimiters.

## 1a. Tables

A table is GitHub's pipe table:

```
| Region | Q1  | Notes                    |
|--------|----:|:------------------------:|
| East   | 120 | *up*<br>since May         |
| West   |  90 | see [the sheet](https://example.com/q1) |
```

- **A header row, then a separator row, then body rows.** The separator's cells
  are dashes, with an optional colon at either end for the column's alignment:
  `:---` left, `:---:` centre, `---:` right, `---` the default (left). The
  header and the separator must have the same number of cells; a body row with
  fewer has empty ones, and extra cells are ignored, as GitHub does.
- **Pipes.** Leading and trailing pipes are optional. `\|` is a literal pipe in
  a cell — the escape works anywhere, but a table is where it is needed. A pipe
  inside a spoiler is part of what it hides, not a separator (§1d).
- **Cells are inline text.** Emphasis, code, links, labelled links, spoilers,
  emoji, custom emoji, @mentions and #channels all work in a cell; block markers do
  not, and no inline construct reaches from one cell into the next.
- **`<br>` is a line break in a cell** (`<br/>` and `<br />` too, in any case).
  It is GitHub's convention and the only piece of HTML the dialect accepts —
  only in a cell, because a cell has no other way to hold a second line.
- **No header** is written as a header row of empty cells; it draws as a table
  without one.
- **Where a table ends.** At a blank line, or the first line with no pipe.
  GitHub carries such a line on as one more row; in a chat message the sentence
  after a table is a sentence, so here it is.
- **Where one cannot start.** Inside a fenced code block, or on a line that
  begins with a block marker (`>`, `- `, `1. `): a table is not part of a quote
  or a list. A header row must contain a pipe, so a lone `---` under a line of
  text is never a table.
- **At most 20 columns.** Rows are bounded only by the body (REQ-054).

Anything that does not meet those rules is not a table and is scanned as text,
so a malformed table shows exactly as typed (§2's last rule). A body stores a
table as this Markdown and nothing else: the wire, the schema and search are
unchanged, and a table typed by hand, pasted from a sheet or built in the table
editor is the same thing once sent.

The parser reports a table as one block span (`OCT_RT_TABLE`) and runs no inline
markup across it; its rows and cells come from `oct_rt_tables` and the row
iterator, and a cell's inline spans from `oct_rt_scan_cell`, all with offsets
into the unchanged body. Wherever a message is reduced to one line — a sidebar
preview, a toast, a search hit, a screen reader's name for a row — a table reads
**"Table: N rows × M columns"** (`oct_rt_flatten`).

## 1b. Typed emoticons

A person may turn on **Emoticons** (Preferences in the GUI, the `:` launcher in
the terminal client; the synced setting `compose.emoticons`, off by default).
Then the composer turns a typed emoticon into its emoji when a space follows it,
and on send; Undo in the GUI puts the typed text back. It is the composer's
doing, not the renderer's: what was sent is what everyone sees, and nothing
changes for messages already sent or for anyone else. The table is
`libs/ocapp/src/oca/emoticon.c`:

| Typed | Emoji | Typed | Emoji |
|---|---|---|---|
| `:)` `:-)` | 🙂 | `:O` `:o` | 😮 |
| `:(` `:-(` | 🙁 | `:/` | 😕 |
| `:D` | 😄 | `:\|` | 😐 |
| `;)` `;-)` | 😉 | `:'(` | 😢 |
| `:P` `:p` | 😛 | `<3` | ❤️ |
| `B)` | 😎 | `</3` | 💔 |

An emoticon converts only as a word of its own: whitespace or the start before
it, whitespace or the end after it, so `a:)b` and an address's `://` are left
alone. Nothing inside inline code or a fenced block converts, including a code
span still being typed.

## 1c. Times

A time written for people in several zones is a **time token**:

```
Standup moves to <time:2026-10-30T15:00Z>.
```

It is ISO 8601 in UTC: `<time:YYYY-MM-DDTHH:MM>` with optional `:SS`, ending
in `Z`. The token is what is stored, sent and searched, so a client that does
not render it, an export, or a notification still shows a time a person can
read. Each client draws it as that moment **in the reader's own zone**, on
their own 12- or 24-hour clock: the time alone when it is today for them, the
day and date otherwise, and the year when it is not this year
("15:00", "Fri 30 Oct, 07:00", "Fri 30 Oct 2026, 20:30"). Hovering it, or
moving the keyboard onto its message, shows all of it with the zone used:
"Friday 30 October 2026, 20:30 (UTC+05:30)". The terminal client shows the
short form in place of the token.

This holds wherever a token is: in body text, in a table's cell (in the
desktop client's grid, and in a table past those it draws as grids, which
shows as text), and in a `/me` action's line, whether its spoilers are covered
or shown. A covered spoiler stays covered, the token in it with it. Each takes
the reader's zone and clock, and, in the desktop client, the hover and focus
tip; when the clock setting or the day changes, each shows the new form.

Only a real date and time are a token: `<time:2026-02-30T10:00Z>`, an hour past
23, a missing `Z` or an offset in its place leave the text as typed. Inside
code it is literal. The composer's **Insert a time** picks a date and time in
your own zone and writes the token; typing one by hand works the same.

The parser reports one `OCT_RT_TIME` span over the token, with no delimiter
(`oct_rt_time_value` gives the moment). In a one-line excerpt the token becomes
its short text in the reader's zone (`oct_rt_flatten_at`). Where there is no
reader — the daemon's excerpts and read-aloud — it is UTC and says so:
"15:00 UTC", and read aloud in full, "Friday 30 October 2026, 15:00 UTC".
A push notification carries no message text, so it is unaffected.

## 1d. Spoilers

Text a reader sees only when they choose to:

```
The killer is >!the butler!<.
```

````
```spoiler Ending
She lives.
```
````

The inline form, `>!hidden!<`, is on one line and not empty. What it hides may
carry emphasis, code or a link. The block form is a fenced block whose opening
fence is followed by the word `spoiler` and an optional label, for a longer or
labelled one; its lines are text, not code, and may hold any of the dialect.
Inside code, neither is a spoiler. `||text||` is not a spoiler: it is ordinary
text, and in a table row its pipes separate cells as any pipes do.

**At the start of a line,** `>` is a quote everywhere else, so the rule is
explicit. A line that begins `>!` (after any indentation) and closes it on that
line is a spoiler and not a quote; a table's first cell may begin that way too.
A `>!` with no closer on the line, or with nothing but white space before the
closer, is the quote it always was, and hides nothing:

| Written | Reads as |
|---|---|
| `>!text!<` | A spoiler, with no quote. |
| `>!text!< and more` | A spoiler, then text. |
| `>!text` | A quote of `!text`. |
| `>!!<` | A quote of `!!<`. |
| `> >!text!<` | A spoiler inside a quote. |
| `- >!text!<` | A spoiler inside a list item. |
| `> !text!<` | A quote of `!text!<`. The `!` must follow the `>` directly. |

**What is hidden is never cut short.** Where the syntax could be read two ways,
the reading is the one that shows less:

- `>!` opens anywhere, not only at a word's boundary, and spaces inside are
  fine: `a>!b!<c` and `>! b !<` both hide `b`. So `x>!y` with a `!<` later on the
  line hides what is between; `\>!` and `\!<` write them literally.
- A nested `>!` is text, and the whole of `>!a >!b!< c!<` is hidden. With more
  openers than closers, as in `>!a >!b!<`, it runs to the last closer.
- A `!<` closes wherever it is, unless it is escaped or inside code or a link's
  label, so hiding `!<` itself needs `\!<`.
- Emphasis does not reach into one: in `*a >!b* c!<` the `*` inside is hidden
  text, and the first `*` is literal.
- Nor does a link's label: `[a >!b](https://example.com) c!<` is no link, and
  everything from `b` to `c` is hidden. A whole link inside is a link.
- Nor does a fence on the line: `>! ```a``` !<` hides `a`.
- Code that starts first wins, as code always does: `` `a >!b` c!< `` is code and
  text, and hides nothing. A closer inside code does not close.
- **In a table row,** a spoiler is cut from the row before the pipes are: in
  `| >!a|b!< | c |`, the pipe is hidden with `a` and `b` and the row has two
  cells. In a `>!` that has no closer on the row, the pipes separate as usual.
  A spoiler stays in one row, as it stays on one line. A cell past the table's
  columns is ignored in the grid and still a cell: what it hides stays hidden
  where the row shows as text, and a message with only that to hide offers no
  "Show spoilers" where the grid is drawn.
- A spoiler that does not close at all, or spans a line break, hides nothing;
  it is literal text, like any unclosed delimiter (§2). The block form is what
  hides several lines.
- **In the composer,** a line break typed or pasted inside one keeps it whole:
  it becomes the block form, its fences on lines of their own, in the rich and
  the plain-text composer alike and however many spoilers the draft holds, so
  `>!ab|cd!<` becomes a ```` ```spoiler ```` block hiding `ab` and `cd`. In the
  rich composer an edit inside one that would stop it being one, such as a `\`
  before its `!<`, is refused, and no edit silently takes its delimiters away. A
  draft that still opens a spoiler with `>!` and never closes it is not sent, in
  either client: the composer says so and points to where it opens. To send the
  characters themselves, write `\>!`.

Each client draws a spoiler **covered** — a block the size of what it hides,
saying "Spoiler" or "Spoiler: Label" — until the reader reveals it with a click,
with its button for assistive technology, or from the keyboard with the
message's "Show spoilers" (Ctrl+Up to the message, Shift+F10, Enter), and covers
it again the same way.
**A spoiler in a table cell** is hidden like any other. In the grid it is drawn
covered in its cell and reveals by the same click, button or menu, numbered among
the message's spoilers; a table's row as read by assistive technology and Copy
table say `[spoiler]` while it is covered. Covered, it takes no hover or click as
a link or a channel, anywhere in a message.
The terminal client shows `[spoiler]` or `[spoiler: Label]`, and `v` on a
selected message (or its menu) shows and hides its spoilers. A `/me` action's
spoiler is covered and revealed the same way in both. A reveal is this
reader's, in this window: it is not stored or sent.

**Nothing that sums a message up gives a spoiler away.** Every one-line excerpt
— a sidebar preview, a toast, a search hit, an activity row, a thread's
preview, a forward's source — shows `[spoiler]` or `[spoiler: Label]` in its
place (`oct_rt_plain_excerpt` and `oct_rt_flatten_at`, which the daemon's excerpts are built through
too; a search whose words fall inside one shows the excerpt rather than a
window into it, and past the 32nd table or spoiler it shows nothing more). A
table's excerpt is its one line, and read aloud it is announced
and not read, so what its cells hide does not come up. Read aloud, a spoiler is
"spoiler", or "spoiler: Label". A push notification carries no message text, and
the daemon fetches and stores no link card for an address inside a spoiler,
whose card would show under the message, even with a fetch in flight when an edit
wraps it.

**What a spoiler hides goes nowhere else.**

- **Copying** a selection across a covered spoiler, Copy text on a message, and
  Copy text on a `/me` action put its covered form on the clipboard, `[spoiler]`
  or `[spoiler: Label]`, as an excerpt shows it. One this reader has revealed is
  copied as written. Copy table keeps a covered cell covered, as above.
- **It notifies nobody.** A mention inside one (`@name`, `<@U…>`, a group,
  `@here`, `@channel`, `@everyone`) is no mention: it stores no mention row,
  notifies nobody and is not counted as one by any client. A word on someone's
  keyword list inside one raises no alert. The same mention or word outside the
  spoiler, in the same message, still does.
- **It is not searchable, for anyone, its author included.** The search index
  holds each message without the text its spoilers hide (`oct_rt_unspoiled`;
  [SCHEMA.md](./SCHEMA.md) §3bk), so a word that appears only inside one finds nothing and a
  guess cannot be confirmed; a word outside it still finds the message.

The parser reports `OCT_RT_SPOILER` (inline) or `OCT_RT_SPOILER_BLOCK` over the
hidden text, with `OCT_RT_DELIM` spans over the `>!` and `!<`, the opening line and
the closing fence; `oct_rt_spoilers` lists each one whole, with its label, those in
a table's cells among them (`oct_rt_scan` reports a table as one span, so
`oct_rt_scan_cell` is what gives a cell's own spans).

## 1e. Mentions by id

A person is mentioned by name, `@ada`, or by id, as apps written for other chat
platforms post:

```
<@U42> can you review this?
<@U42|Ada Lovelace> can you review this?
```

`U` and the person's numeric id, the same string the Web API and events use for
them; after a `|`, an optional label. It notifies, highlights and counts as a
mention of that person exactly as `@name` does, resolved by id under the same
rules (REQ-221, REQ-288), and a person named both ways in one message is
mentioned once.

**The body keeps it as typed** (ARCH-89): it is what is stored, sent, exported
and searched, so it survives a rename. Each client shows it as `@` and the
person's current name, whatever the label says, and highlights it as any
`@name`; the terminal client shows the name in place of the token. An id nobody
has is left as written. Read aloud it is the person's spoken name, or the label
when there is one. A search for a person's name also finds the messages that
name them by id.

Only a well-formed token is a mention: 1 to 20 digits, not 0, closed by `>`; a
label with no newline and no `>`, shorter than 64 bytes. Anything that begins
`<@U` and a digit, `>` or `|` but breaks those rules mentions nobody, not even
someone called "U42". Only `U` is recognised; `<#C…>` and `<!here>` are text.
The composer still inserts `@name`.

`oct_mention_scan` reports it as an `OCT_MENTION_USER` mention over the whole
token, with the id in `user_id` and the label in `name`; `oct_mention_display`
turns a body into what is shown.

## 1f. Formulas

A formula is written between `$$` and `$$` within a line, in the notation of
TeX, the one people who write formulas already type:

```
The area is $$\pi r^2$$, and the mean is $$\frac{a+b}{2}$$.
```

Lines between a line of only `$$` and the next one are a formula shown on its
own line, centred:

```
$$
\left( e^{i\pi} \right) + 1 = 0
$$
```

Inside it nothing else is markup: `_` and `*` are TeX's, not italic and bold.
It is not recognised inside code, inline or fenced. A `$$` with no closing `$$`
on its line, or with only white space before it, is text; so is a `$$` line
with no closing line, or with nothing between.

**The subset.** The desktop client typesets these, with a small typesetter of
its own (`oct_math_layout`), at the message's text size:

- `\frac{a}{b}`; superscripts `^` and subscripts `_`, of one character or a
  `{group}`; `\sqrt{x}` and `\sqrt[n]{x}`;
- Greek letters, `\alpha` to `\omega` and `\Gamma` to `\Omega`, with
  `\varepsilon`, `\vartheta` and `\varphi`;
- `\pm \times \cdot \leq \geq \neq \approx \infty \sum \int \prod` (and `\le`,
  `\ge`, `\ne`);
- grouping with `{}`, and `\left( … \right)` with `( ) [ ] |` or `.` (none),
  which grow to what they enclose;
- letters, digits, `+ - = < > * / , ; : ! ' ( ) [ ] | .`, and any other
  character typed as itself, such as `π`.

Anything else (an environment, `&`, `\\`, a command not listed) is outside the
subset, and the formula shows its source, in the code font, rather than an
error. So does every formula while it is being written.

**Elsewhere.** The body keeps the source: it is what is stored, sent, searched
and exported, and what a one-line excerpt shows. The terminal client shows it
as typed (§5). Read aloud, a formula is "formula", and one on its own line is
its own sentence.

## 1g. Colours

A hex colour, `#` and exactly three or six hex digits (`#f80`, `#3366ff`, either
case), is a **colour**: the desktop client draws a small square of it just before
the `#`, and the text stays as typed, so it is what is copied, searched and read
aloud. It counts only when no letter, digit, `_` or `#` is just before or just
after it: `#12345`, `#3366ffaa`, `x#abc` and `#abcg` are text, and so is a
channel's name such as `#general`. Not inside code, a link or a link's label,
nor in a table. Three digits are each doubled: `#f80` is `#ff8800`. The scanner
reports it as one `OCT_RT_COLOR` span with no delimiter
(`libs/octext/src/oct/richtext.h`, `oct_rt_color_value`); the terminal client
shows it as text.

## 2. When a delimiter is *not* markup

The single most common failure of an in-band dialect is eating text somebody
meant literally. Three rules, in order:

1. **Word-boundary anchoring.** An opening delimiter must be preceded by
   whitespace, a line start, or an opening bracket, and **followed by a
   non-space**. A closing delimiter must be preceded by a non-space. So
   `2 * 3 * 4` is arithmetic, `a_variable_name` is an identifier, and
   `*emphasis*` is emphasis.
2. **It must close on the same line** (except a fenced block, which may not).
   An unclosed delimiter is literal text — a half-typed `*` never restyles the
   rest of the message.
3. **Backslash escapes.** `\*` `\_` `\~` `` \` `` `\>` `\-` `\|` `\!` and `\\` produce the
   literal character. Slack has no escape at all; this is a deliberate addition,
   because without one there is no way to write a literal asterisk at a word
   boundary and the answer "you cannot" is not one.

**Spoilers are the exception to rule 1** (§1d). `>!` opens anywhere and `!<` closes
after anything, spaces included, because an inline spoiler that failed to open on
a boundary would show what its author meant to hide. Rule 2 holds: `>!` with no
closer on its line is literal, and at the start of a line it is a quote.

Two clarifications the implementation forced, recorded because they are the
difference between the rules above working and merely sounding right:

- **A run of delimiters is looked *through* to find the boundary.** Rule 1 has
  to accept a delimiter as an opener's left-hand context or `*_x_*` could never
  nest, but accepting it blindly makes `snake__case__here` italicise `case_` —
  the run traces back to `e`, and an identifier is not a word boundary however
  many underscores are in it.
- **Only `**` means anything doubled.** `~~struck~~`, `__loud__` and `***x***`
  are literal text. The alternative is matching the first delimiter of the pair
  and striking through `~struck` — visibly half-eaten, which is worse than
  leaving what the author typed alone.

An unmatched or ambiguous construct **always degrades to its literal source**.
Rendering is never allowed to lose characters the author typed.

## 3. Where it is parsed

**`libs/octext/src/oct/richtext.[ch]`, and nowhere else.**

- **Rendering stays in the clients.** Formatting needs no server knowledge to
  display, which is where it differs from @mentions (ARCH-89), which *had* to
  resolve server-side because only the daemon holds the roster. The wire carries
  the author's bytes, never markup, and no frame describes formatting.
- **In a shared submodule (`octext`) because the daemon reads messages aloud** (ARCH-111). Turning a
  body into speakable text (`libs/octext/src/oct/speakable.c`) has to skip code blocks and drop
  delimiters by exactly the rules a reader sees applied, so the daemon links the
  same parser the GUI does.
- **One parser, one renderer.** The GUI — Windows and the web alike — calls it
  and receives the spans, and the daemon's speakable text uses the same function,
  for the reason ARCH-89 gives for the mention scanner: two implementations of
  "is this bold" will drift, and nobody can tell which is right from either side
  alone. The TUI does not parse a message body (nothing in `libs/octui/src/ocui/`
  includes `richtext.h`); it shows one as written, markers included. Its
  action (`/me`) lines and search hits go through the core's `oca_model_line`,
  which flattens a table with `oct_rt_flatten` (§1a).

The parser returns **spans over the original bytes** — `{start, len, style}` —
never a rewritten string. The body a client renders is byte-identical to the body
the daemon stored, which keeps search (FTS5 over the raw body), mention offsets
(migration 0021's byte spans) and message editing all addressing the same text.

**A leading `/me` is not markup.** A body that begins `/me`, one or more spaces,
then text is an **action** (REQ-058, ARCH-115): the daemon decides it, records it
beside the body and tells every client, which shows the actor's name and then the
action text — `/me is away` reads "Ada Starr is away". The parser above runs over
the action text only, never over the name in front of it, so the author's own
formatting applies exactly as it would in any message and a name is never styled
as if it were markup.

## 4. Where we deliberately differ from Slack

Recorded so the divergences are choices rather than drift.

**Linkifiers are ours.** A workspace's owners and admins may define up to 50
linkifiers: a pattern and an https address, such as `ENG-(\d+)` and
`https://tracker.example/ENG-{1}`, `{1}` to `{9}` standing for the pattern's
groups (escaped as they go into the address). Text a pattern matches becomes a
link to that address in every client, applied when a message is shown and
never stored, so a new or changed linkifier applies to every message already
sent. Nothing inside code, a code block, a link, a time token or a table is
matched; where two match the same text the first in the list wins, and
matches never overlap. Like a labelled link, the text is not the address, so
the reader sees the address before it opens; the terminal client shows it
after the text, `ENG-42 <https://tracker.example/ENG-42>`. Patterns are a
small regular-expression language of our own (`libs/octext/src/oct/re.h`:
literals, `.`, `\d \w \s` and their negations, classes, `? * +`, `{m,n}`
up to 50, groups 1 to 9 and `|`; at most 200 bytes), matched in time linear in
the text, so no pattern can slow a client down; anything else is refused when
it is saved. Zulip has these as "linkifiers"; Slack has nothing like them.

**Lists are ours.** Slack's `mrkdwn` has **no list syntax** — its documentation
says to "mimic list formatting with regular text and line breaks", and its
toolbar produces lists that the API cannot express. REQ-220 asks for real ordered
and unordered lists, so we take the standard Markdown forms (`- ` and `1. `).
This is a superset, not an incompatibility: text written for Slack renders the
same here.

**`**bold**` is also bold.** Slack takes a single `*`. Everyone arriving from
Markdown, GitHub or almost anywhere else types two. Rendering `**x**` as literal
asterisks would look broken to more people than it would please, so both forms
produce bold and the canonical form in our own docs is the single asterisk.

**No `<URL|label>` links, and no HTML entity escaping.** Slack requires `&`, `<`
and `>` to be sent as `&amp;`, `&lt;`, `&gt;`, and wraps links as
`<https://example.com|text>`. Both are artifacts of Slack's *API* layer, and
adopting them would be actively harmful here: our bodies are plain UTF-8
(REQ-054) that FTS5 indexes directly, so entity-encoding would put `&amp;` into
the search index and into every client that renders the body literally, and a
user typing `<` in ordinary prose would see it mangled. So `&`, `<` and `>` are
ordinary characters and a URL is ordinary text.

**A URL needs no construct — it autolinks.** A bare `http://` or `https://`
address yields one `OCT_RT_LINK` span over exactly the address, with **no
delimiter span**, because there is no markup around it to hide: the address is
its own label. Slack's `<url|label>` is declined above.

**A labelled link is Markdown's `[label](url)`, and it never opens unseen.**
The label is one line, non-empty, with no brackets of its own, and may carry
emphasis; the address follows every autolink rule — `http` or `https` only, the
same end — and is closed by the `)`. It yields an `OCT_RT_LABELLED` span over the
label and delimiter spans over the `[` and the `](address)`; `oct_rt_target` hands
a frontend the address. Anything short of that is literal text, in which a bare
address still autolinks. Because a label can say anything while the link points
elsewhere — the shape every phishing message wants — the address stays the
trustworthy part: a frontend shows it on hover and asks before opening a
labelled link, naming its host and the full address (§6). A bare address needs
no such step; it is its own label.

**Only `http` and `https`, and OpenChime's own permalinks.** A link span is
what a frontend hands to the operating system, so this list is the set of things
a message can ask a reader's machine to open. `file://`, `javascript:`,
`mailto:` and anything else stay ordinary text. The one exception is a
permalink, `openchime://<host>/c/<channel>` or `.../c/<channel>/m/<message>`
(the host may be empty, meaning this workspace), bare or as a labelled link's
address: it is never handed to the system. The client follows it itself, as it
follows one pasted into the palette, checking the workspace and what the reader
may see; a labelled one asks nothing first, since it can go nowhere outside the
app. Only that exact shape is one (`oct_url_permalink_len`), and the daemon never
fetches it for a preview. The line a move leaves behind is written this way. The restriction lives in the shared parser rather than in each
frontend, which is what stops two clients answering a security question
differently — the same argument ARCH-89 makes for the mention scanner.

**Where an address ends** is the part with all the edge cases, and the rule is
that trailing punctuation belongs to the sentence: `see https://example.com.`
links the address and not the full stop. A closing bracket counts only if the
address opened it, so `(see https://example.com/a)` drops the `)` while
`https://en.wikipedia.org/wiki/Foo_(bar)` keeps it. `*` and `~` are trimmed too,
so `*https://example.com*` is a bold link — but **`_` deliberately is not**,
because underscores are ordinary inside real addresses and asterisks are not.
The consequence is recorded rather than hidden: `_https://example.com_` links
`https://example.com_` and is not italic. Trimming a character the address owns
changes where the link goes, silently, which is a worse failure than an italic
that does not render.

Emphasis never reaches inside an address either — the closer search steps over a
URL exactly as it steps over a code span — so an `_` in a path cannot end an
italic run that opened before it.

REQ-222's **unfurl** (fetching a title and description for a link) is a
different feature with its own design (ARCH-105): the daemon fetches
server-side, using this same shared address scanner so it unfurls exactly what
a client links. It is not a property of this dialect.

**No underline.** Slack's toolbar offers it; its `mrkdwn` has no syntax for it,
and an underline is indistinguishable from a link in most renderings.

## 5. Non-goals

- **No WYSIWYG-only constructs.** Anything the toolbar can produce must be
  expressible in text, or the two authoring paths diverge and a message becomes
  uneditable in one of them. (The toolbar, and `Ctrl+B`/`Ctrl+I`, insert
  delimiters into the plain body and nothing else, so the constraint
  holds by construction rather than by discipline: there is no second
  representation for the two paths to disagree about.)
- **No headings, images or HTML** (beyond `<br>` in a table cell, §1a). A chat
  message is not a document: headings in a 400-character message are noise, and
  images are attachments (REQ-140/142). Tables were on this list, on the grounds
  that they need a column model no terminal can honour. They are not any more:
  tabular figures are an everyday chat payload, every alternative to a table is
  misaligned text, and the terminal's answer is the one it gives every
  construct — it shows the source, which for a pipe table is a readable grid.
- **No link *titles*, reference-style links, or images.** Titles and references
  exist to make long-form prose readable and neither survives a chat transcript;
  an image is an attachment.
- **The TUI shows the source, not the formatting.** It does not parse the body:
  bold, italic, code, links, tables and formulas appear with their delimiters, as typed
  (in an action line or a search hit a table is flattened to its one-line
  summary, §1a). That stays
  readable because the delimiters are the ones people already type in plain
  text, and the stored body is the same either way.

## 6. Rendering

Each frontend maps spans to its own facilities, and the mapping is the frontend's
business:

- **Tables** (§1a). The GUI draws a grid: each cell laid out with its own spans,
  columns as wide as their content up to a limit and wrapped past it, the header
  row shaded and bold, each column aligned as its separator says, and a table
  wider than the message column scrolls sideways on its own. A link in a cell
  opens as any link does, and "Copy table" puts the table on the clipboard as
  tab-separated text that pastes back into a spreadsheet. In the **composer** a
  table is a compact card with Edit and Remove: the editor's buffer holds one
  placeholder character standing for the table's Markdown, drawn as the card, so
  the caret, deletion and undo treat it as one unit and it keeps its place among
  the text around it; the Markdown replaces it on send, on a draft's save and on
  copy. That is a second representation, but only of a whole construct and only
  while editing — never of part of one, which is what §5's first non-goal guards
  against. A table typed as Markdown stays text in the composer until it is sent.
  People make tables without the syntax in two ways: **Insert table** on the
  formatting toolbar opens a table editor (a column count, then the cells row by
  row, with alignment per column and the header row optional), and pasting cells
  copied from a spreadsheet offers **Table**, **Image** or **Text**. Image is the
  clipboard's own picture of the cells when it holds one, as Excel's does; a
  sheet in a browser puts none there, so otherwise the cells are drawn by the
  same grid the transcript uses and attached as a PNG. **Read aloud**, a table is announced —
  "Table, 3 rows." — and its cells are skipped. The **TUI** shows the source.

- **GUI** (Windows and the web) — sdltext ranges (DirectWrite's on Windows) on
  the existing layout, the same mechanism `@mention` highlighting already uses
  (`body_layout`), so formatting composes with mentions and custom emoji rather
  than fighting them. **Both the transcript and the composer remove the inline
  delimiters**, so a body is drawn the same way wherever it appears —
  you see formatting, never markup, as in Slack. Removing one collapses
  it (`st_range_hide`, a 0.1 DIP size under DirectWrite) rather than making it
  transparent, because the layout still covers the raw body and a transparent
  asterisk keeps its width — two gaps around every
  bold word, which read as typos. Block markers (`- `, `1. `, `> `) stay visible
  but faint: in a range-only treatment they *are* the rendering of a list or a
  quote.

  A preference chooses between them: *Rich text*, which is the
  default and is described here, or *Plain text*, where the markup is shown as
  written and the field never restyles or rewrites it. Two audiences, one of
  whom types this dialect fluently and does not want an editor second-guessing
  it; Slack offers the same switch.

  In rich mode the composer keeps the plain source in its buffer — there is still no second
  representation — and pays for the hidden characters in caret arithmetic
  instead: every caret position canonicalises to the leftmost of the set that
  draws in the same place, arrows cross an invisible run within one keypress,
  typed text lands inside an adjacent run rather than breaking it, and a
  delimiter that stops parsing because of an edit elsewhere is **deleted** — the
  formatting goes, the markup never appears. Two pieces of **typing intent**
  carry the rich-editor contract over the places the dialect cannot express
  directly: a style toggled with nothing to wrap is *pending* (nothing inserted
  until the first character, so an empty pair never sits visible), and
  whitespace typed at a run's back edge steps *outside* the closer and arms a
  *continuation* that pulls the closer forward over the gap at the next word —
  so "bold on, type a sentence" stays bold across its spaces. A toggle also
  snaps a mid-word edge outward to the word, absorbs same-style runs the range
  touches, and splits an enclosing run to un-format a piece of it; every one of
  those exists so a toggle can never leave markup that does not parse. That last rule is forced: keeping
  `x` emphasised in `a*x*` would need the word-boundary rule of §2 to bend, and
  that rule is what stops `a_variable_name` becoming italic.
  **A link is accent + underline, and the cursor is the affordance**.
  Colour alone is not one — it is what a `@mention` already wears, and it says
  nothing to a reader who cannot distinguish it — so the underline carries "this
  goes somewhere" and the hand cursor confirms it before the click. Opening
  happens on **release over the same address the press landed on**, not on press,
  so dragging a selection that starts inside a URL still selects rather than
  launching a browser; sliding off before letting go cancels, as everywhere else.
  `link_open` re-checks the scheme before `SDL_OpenURL` even though the parser
  already guaranteed it, because that call is the dangerous end. **A labelled link** wears the same
  accent and underline over its label, with the `](address)` hidden in the
  transcript but shown faint in the composer, so its author sees where it goes.
  Hovering one shows its real address in a tip beside the pointer, and a click
  opens a confirmation — "This link goes to *host*", the full address, and Open
  link — rather than the browser.
- **TUI** — no rendering: the body is drawn as written, delimiters and all,
  since the TUI never parses a body (action lines and search hits flatten a
  table, through the core's `oct_rt_flatten`). Markup shown as source stays legible,
  which the dialect guarantees.

**The composer shows formatting as you type**, which is only affordable because
the parser is client-side and runs over a ≤4000-unit buffer — the same pass that
already re-scans mentions on every keystroke.
