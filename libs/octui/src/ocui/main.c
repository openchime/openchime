/*
 * OpenChime TUI — the first frontend over the app-core (ARCH-74/75). termbox2
 * gives the cell grid + input; utf8proc gives correct display width so emoji and
 * CJK don't corrupt the layout. A modern paneled layout (the lazygit/k9s idiom):
 * a header bar (workspace · you · presence · connection · unread), three bordered
 * panels — Channels │ Messages │ Members — a status line, an always-ready
 * composer, and a context keybinding hint bar; `?` opens a full help overlay.
 * All state/logic lives in oca_client; this file is pure view + input. Mouse
 * (click a channel/member, wheel to scroll) and machine-local prefs — panel
 * widths, Members visibility, 12/24h time, a default workspace — come from
 * ~/.config/openchime/config (config.c), created with defaults on first run.
 *
 * **Multiple workspaces (REQ-012/013/014/015).** The TUI holds one oca_client per
 * signed-in workspace (g_ws, up to MAX_WS), ticks them all every frame so a
 * background workspace keeps receiving and counting unread, and renders only the
 * active one. Ctrl+W opens the switcher: remembered workspaces with their unread +
 * connection state, and an always-present "Sign in to a new workspace" row. Each
 * session carries its own focused channel, scroll, and half-typed message, so
 * switching away and back doesn't lose work.
 *
 * Usage: openchime-tui [<workspace>]      (sign-in box if omitted)
 *        openchime-tui <host> <port>      (dev/local direct connect)
 *
 * Keys: everything is menus, dialogs, and screens — no commands to type. The
 *       composer only sends: Enter posts your message (or, inside a thread, posts
 *       a reply). Tab completes only the trailing token — @mentions, #channels,
 *       :emoji: — or, on an empty composer, enters navigation mode; ↑/↓ + PgUp/PgDn
 *       scroll; ? help. Navigation is Esc/Tab plus Ctrl chords: Ctrl+F search ·
 *       Ctrl+W workspaces · Ctrl+R reconnect · Ctrl+Q quit. **Navigation mode**
 *       (Esc from the composer): a panel is focused — Tab cycles Channels /
 *       Messages / Members, ↑/↓ select, Esc returns to the composer. Every action
 *       lives on a pane action menu: Enter on the selected message, member, or
 *       channel opens the menu of things you can do to it (react via a filterable
 *       emoji picker, edit, delete, open a thread, who-reacted, open a DM, and so
 *       on); anything needing input opens a modal prompt dialog. **Command
 *       launcher** (Ctrl+K anywhere, or `:` on an empty composer): fuzzy-filter
 *       every action + jump to any channel/DM; Enter runs it (or opens its dialog).
 *       On-screen key hints are written in "Ctrl+X" form.
 */

#include "ocs/clock.h"
#include "tk/tuikit.h"      /* terminal layer + width-correct draw/style primitives (tuikit) */
#include "tk/qr.h"        /* the device code's URL, for a phone's camera (AUTH.md §8.11) */
#include "ocs/port.h"

#include "utf8proc.h"

#include "oca/emailprefs.h"
#include "oca/client.h"
#include "oca/model.h"
#include "oct/mention.h"    /* OCT_MENTION_NAME_MAX: a broadcast mention as written */
#include "oct/richtext.h"   /* time tokens in this terminal's own zone; spoilers covered */
#include "oca/complete.h"
#include "ocw/scopes.h"     /* the scope catalog an agent's token is minted from */
#include "oca/lookup.h"
#include "oca/resolve.h"    /* workspace -> host:port (REQ-010/011) */
#include "oca/store.h"      /* peek a stored session token (skip the sign-in box) */
#include "ocp/secret.h" /* OS keyring for the session token */
#include "ocui/config.h"     /* machine-local prefs (mouse, panels, time) */
#include "ocui/browser.h"    /* the pages a terminal cannot show */
#include "ocui/listen.h"     /* reading new messages aloud */
#include "ocui/sidebar.h"    /* the sidebar's rows */
#include "ocui/dictate.h"    /* voice input */
#include "ocui/call.h"       /* taking part in calls */
#include "ocui/blocks.h"     /* apps' blocks, as text and choices */
#include "ocs/env.h"        /* the development inputs */
#include "oca/emoticon.h"   /* typed emoticons (compose.emoticons) */
#include "ocw/protocol.h"   /* OCW_PRESENCE_*, OCW_SESSION_TOKEN_LEN */
#include "oca/net.h"        /* oca_net_probe: how a workspace signs people in */
#include "ocw/build_id.h"   /* OCW_BUILD_ID: --version */

#include <ctype.h>
#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define SIDEBAR_W 22
#define COMPOSER_CAP 1024

/* Machine-local prefs, loaded once in main() (see config.h). */
static const ocui_tui_prefs *g_cfg = NULL;

/* Keys of the portable prefs mirrored into the daemon's synced settings bucket
 * (the daemon-side config layer). Machine-local-only fields (e.g. workspace) are
 * deliberately absent — which server you connect to should not sync. */
#define SYNC_KEY_MOUSE     "mouse"
#define SYNC_KEY_MEMBERS   "members_panel"
#define SYNC_KEY_TIME24    "time_24h"
#define SYNC_KEY_CHWIDTH   "channels_width"
#define SYNC_KEY_MEMWIDTH  "members_width"

/* A synced setting's integer value, or `fallback` when the bucket lacks the key. */
static int synced_int(const oca_model *m, const char *key, int fallback) {
    const char *v = oca_model_setting(m, key);
    if (!v || !v[0]) return fallback;
    return atoi(v);
}

/* Layer the daemon's synced bucket over the machine-local file defaults (`base`):
 * a key present in the bucket wins, else the file/default value stands. Returns 1
 * if the effective mouse setting changed, so the caller re-arms termbox input. */
static int apply_synced_settings(ocui_tui_prefs *cfg, const ocui_tui_prefs *base, const oca_model *m) {
    int old_mouse = cfg->mouse;
    cfg->mouse          = synced_int(m, SYNC_KEY_MOUSE,    base->mouse) ? 1 : 0;
    cfg->members_panel  = synced_int(m, SYNC_KEY_MEMBERS,  base->members_panel);
    cfg->time_24h       = synced_int(m, SYNC_KEY_TIME24,   base->time_24h) ? 1 : 0;
    cfg->channels_width = synced_int(m, SYNC_KEY_CHWIDTH,  base->channels_width);
    cfg->members_width  = synced_int(m, SYNC_KEY_MEMWIDTH, base->members_width);
    if (cfg->members_panel < 0 || cfg->members_panel > 2) cfg->members_panel = base->members_panel;
    if (cfg->channels_width < 10 || cfg->channels_width > 60) cfg->channels_width = base->channels_width;
    if (cfg->members_width  < 10 || cfg->members_width  > 60) cfg->members_width  = base->members_width;
    return cfg->mouse != old_mouse;
}

/* Distinct-ish colors for author nicks, picked by hashing the user id. */
static const tk_attr NICK_COLORS[] = {
    TK_RED, TK_GREEN, TK_YELLOW, TK_BLUE, TK_MAGENTA, TK_CYAN, TK_WHITE
};
static tk_attr nick_color(uint64_t uid) {
    return NICK_COLORS[uid % (sizeof NICK_COLORS / sizeof NICK_COLORS[0])];
}

/* The width-correct draw primitives (tk_cp_width/tk_text/tk_fill) now live in
 * tuikit as tk_cp_width/tk_text/tk_fill; panels/frames as tk_panel/tk_box. */

/* ---- snippets (REQ-226) ------------------------------------------------------
 * A snippet's text is its attachment's bytes, fetched one at a time for what is
 * shown and kept here, a few at once. The main loop hands the fetched bytes in
 * (tui_snip_take); `o` on a message opens its snippet whole. */
#include "oct/lexer.h"
enum { TUI_SNIPS = 8 };
static struct { uint64_t id; char *text; size_t len; } g_tsnip[TUI_SNIPS];
static int      g_tsnip_next;
static uint64_t g_tsnip_pending, g_tsnip_lost[16];
static int      g_n_tsnip_lost;
static oca_client *g_tsnip_cl;   /* the client the fetches go through */

static const char *tui_snip_text(uint64_t id, size_t *len) {
    for (int i = 0; i < TUI_SNIPS; i++)
        if (g_tsnip[i].id == id && g_tsnip[i].text) { *len = g_tsnip[i].len; return g_tsnip[i].text; }
    return NULL;
}
static void tui_snip_want(uint64_t id) {
    if (!g_tsnip_cl || g_tsnip_pending) return;
    for (int i = 0; i < g_n_tsnip_lost; i++) if (g_tsnip_lost[i] == id) return;
    g_tsnip_pending = id;
    oca_client_fetch_attachment(g_tsnip_cl, id);
}
/* Fetched bytes: kept when they are the snippet asked for. Takes `d`. Returns
 * 1 when it took them. */
static int tui_snip_take(uint64_t id, uint8_t *d, size_t n) {
    if (!id || id != g_tsnip_pending) return 0;
    g_tsnip_pending = 0;
    char *t = malloc(n + 1);
    if (t) { if (n) memcpy(t, d, n); t[n] = '\0'; }
    free(d);
    if (!t) return 1;
    int s = g_tsnip_next; g_tsnip_next = (g_tsnip_next + 1) % TUI_SNIPS;
    free(g_tsnip[s].text);
    g_tsnip[s].id = id; g_tsnip[s].text = t; g_tsnip[s].len = n;
    return 1;
}
/* One that ended with nothing to show is not asked for again. */
static void tui_snip_missed(uint64_t id) {
    if (!id || id != g_tsnip_pending) return;
    g_tsnip_pending = 0;
    if (g_n_tsnip_lost == 16) memmove(g_tsnip_lost, g_tsnip_lost + 1, --g_n_tsnip_lost * sizeof g_tsnip_lost[0]);
    g_tsnip_lost[g_n_tsnip_lost++] = id;
}
static tk_attr tui_lex_color(uint8_t kind) {
    return kind == OCT_LEX_KEYWORD ? (TK_BLUE | TK_BOLD) : kind == OCT_LEX_STRING ? TK_GREEN
         : kind == OCT_LEX_COMMENT ? (TK_BLACK | TK_BOLD) : kind == OCT_LEX_NUMBER ? TK_YELLOW : TK_DEFAULT;
}

/* The snippet viewer: the whole text, coloured, from line `top`, over the
 * screen; its title and the keys on the first row. Returns the line count. */
static int tui_snip_view_draw(uint64_t id, const char *title, int lang, int top) {
    int W = tk_term_width(), H = tk_term_height();
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) tk_term_set_cell(x, y, ' ', TK_DEFAULT, TK_DEFAULT);
    char head[256];
    snprintf(head, sizeof head, " %s \xc2\xb7 %s    j/k scroll, space page, q close", title, oct_lex_label(lang));
    tk_text(0, 0, W, head, TK_BOLD, TK_DEFAULT);
    size_t n = 0;
    const char *s = tui_snip_text(id, &n);
    if (!s) { tk_text(1, 2, W, "loading\xe2\x80\xa6", TK_DEFAULT, TK_DEFAULT); return 0; }
    static oct_lex_tok toks[8192];
    size_t nt = oct_lex(lang, s, n, toks, sizeof toks / sizeof toks[0]);
    int line = 0, row = 2;
    size_t i = 0, t = 0;
    while (i <= n) {
        size_t e = i; while (e < n && s[e] != '\n') e++;
        if (line >= top && row < H) {
            char num[16]; snprintf(num, sizeof num, "%5d ", line + 1);
            int x = tk_text(0, row, W, num, TK_BLACK | TK_BOLD, TK_DEFAULT);
            size_t p = i;
            while (p < e && x < W) {
                while (t < nt && toks[t].start + toks[t].len <= p) t++;
                size_t q; uint8_t kind = OCT_LEX_PLAIN;
                if (t < nt && toks[t].start <= p) { q = toks[t].start + toks[t].len; kind = toks[t].kind; }
                else q = (t < nt && toks[t].start < e) ? toks[t].start : e;
                if (q > e) q = e;
                if (q <= p) q = p + 1;
                char seg[512]; size_t k = 0;
                for (size_t r = p; r < q && k + 5 < sizeof seg; r++) {
                    if (s[r] == '\t') { memcpy(seg + k, "    ", 4); k += 4; }
                    else if (s[r] != '\r') seg[k++] = s[r];
                }
                seg[k] = '\0';
                x = tk_text(x, row, W, seg, tui_lex_color(kind), TK_DEFAULT);
                p = q;
            }
            row++;
        } else {
            while (t < nt && toks[t].start + toks[t].len <= e) t++;
        }
        line++;
        if (e >= n) break;
        i = e + 1;
    }
    return line;
}

/* ---- a rebuilt-each-frame list of wrapped display rows for the message pane -- */

typedef struct { char *s; tk_attr fg; int mi; } row_t;   /* mi = message index (-1 = none) */
typedef struct { row_t *v; size_t n, cap; } rows_t;

static void rows_push(rows_t *r, char *s, tk_attr fg) {
    if (r->n == r->cap) {
        size_t cap = r->cap ? r->cap * 2 : 64;
        row_t *nv = realloc(r->v, cap * sizeof *nv);
        if (!nv) { free(s); return; }
        r->v = nv; r->cap = cap;
    }
    r->v[r->n].s = s; r->v[r->n].fg = fg; r->v[r->n].mi = -1; r->n++;
}
static void rows_free(rows_t *r) {
    for (size_t i = 0; i < r->n; i++) free(r->v[i].s);
    free(r->v);
    r->v = NULL; r->n = r->cap = 0;
}

/* Wrap `text` to `width` display columns, pushing each row (with `fg`). A
 * continuation row is prefixed with `indent` spaces. */
static void wrap_push(rows_t *r, const char *text, tk_attr fg, int width, int indent) {
    if (width < 4) width = 4;
    utf8proc_ssize_t len = (utf8proc_ssize_t)strlen(text), off = 0;
    int first = 1;
    do {
        int avail = width - (first ? 0 : indent);
        if (avail < 1) avail = 1;
        int used = 0;
        utf8proc_ssize_t start = off;
        while (off < len) {
            int32_t cp;
            utf8proc_ssize_t n = utf8proc_iterate((const utf8proc_uint8_t *)text + off, len - off, &cp);
            if (n <= 0) { off = len; break; }
            int w = tk_cp_width(cp);
            if (used + w > avail) break;
            used += w; off += n;
        }
        size_t blen = (size_t)(off - start);
        char *row = malloc((size_t)indent + blen + 1);
        if (!row) return;
        size_t p = 0;
        if (!first) for (int i = 0; i < indent; i++) row[p++] = ' ';
        memcpy(row + p, text + start, blen); p += blen;
        row[p] = '\0';
        rows_push(r, row, fg);
        first = 0;
        if (off == start) break;              /* no progress (avail too small) — stop */
    } while (off < len);
}

/* View source: a message's body exactly as stored, unrendered, wrapped to the
 * screen from row `top`, over the screen; the title and keys on the first row.
 * Copying is the terminal's own selection. Returns the row count. */
static int tui_src_view_draw(const char *body, int top) {
    int W = tk_term_width(), H = tk_term_height();
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) tk_term_set_cell(x, y, ' ', TK_DEFAULT, TK_DEFAULT);
    tk_text(0, 0, W, " Message source    j/k scroll, space page, q close", TK_BOLD, TK_DEFAULT);
    rows_t rows = {0};
    const char *s = body ? body : "";
    for (;;) {
        const char *e = strchr(s, '\n');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        char *line = malloc(n * 4 + 1);
        if (!line) break;
        size_t k = 0;
        for (size_t i = 0; i < n; i++) {        /* a tab as four columns; a CR is not drawn */
            if (s[i] == '\t') { memcpy(line + k, "    ", 4); k += 4; }
            else if (s[i] != '\r') line[k++] = s[i];
        }
        line[k] = '\0';
        wrap_push(&rows, line, TK_DEFAULT, W - 2, 0);
        free(line);
        if (!e) break;
        s = e + 1;
    }
    for (int r = 0; top + r < (int)rows.n && 2 + r < H; r++)
        tk_text(1, 2 + r, W - 1, rows.v[top + r].s, TK_DEFAULT, TK_DEFAULT);
    int count = (int)rows.n;
    rows_free(&rows);
    return count;
}

/* wrap_push, breaking between words: for prose a person reads and copies out,
 * where a word cut in two is a word mistyped. A word longer than a row is cut. */
static void wrap_words_push(rows_t *r, const char *text, tk_attr fg, int width, int indent) {
    const char *p = text;
    int first = 1;
    while (*p) {
        /* A word that fits a row only without the indent (a token, an address)
         * gets the row whole, rather than being cut in two. */
        int wlen = 0;
        for (const char *q = p; *q && *q != ' '; ) {
            int32_t cp;
            utf8proc_ssize_t n = utf8proc_iterate((const utf8proc_uint8_t *)q, -1, &cp);
            if (n <= 0) break;
            wlen += tk_cp_width(cp); q += n;
        }
        int ind = (!first && wlen > width - indent && wlen <= width) ? 0 : (first ? 0 : indent);
        int avail = width - ind;
        if (avail < 8) avail = 8;
        /* The longest run of whole words that fits `avail` columns. */
        const char *q = p, *fit = NULL;
        int used = 0;
        while (*q) {
            int32_t cp;
            utf8proc_ssize_t n = utf8proc_iterate((const utf8proc_uint8_t *)q, -1, &cp);
            if (n <= 0) break;
            int w = tk_cp_width(cp);
            if (used + w > avail) break;
            used += w; q += n;
            if (*q == ' ' || *q == '\0') fit = q;
        }
        const char *end = (*q && fit) ? fit : q;
        if (end == p) break;                  /* no progress — stop */
        size_t blen = (size_t)(end - p);
        char *row = malloc((size_t)ind + blen + 1);
        if (!row) return;
        size_t o = 0;
        for (int i = 0; i < ind; i++) row[o++] = ' ';
        memcpy(row + o, p, blen); o += blen;
        row[o] = '\0';
        rows_push(r, row, fg);
        first = 0;
        p = end;
        while (*p == ' ') p++;
    }
}

/* Forward decl: resolve a display name for a message's author. */
static const char *name_for(const oca_channel *ch, uint64_t uid);

/* Fill `out` with the nick to show for message `m`: the name the daemon stamped,
 * "you" for self, a name resolved from the channel (thread replies carry no
 * name), else "user<id>". */
static char     g_closed_note[160]; /* why `e` or `x` did nothing: the workspace's window closed (REQ-051/052) */
/* Why an author's own edit or delete is not offered (REQ-051/052): the
 * workspace's window, as it reads it, said in the status line. */
static void closed_note(const oca_model *m, int edit) {
    char v[24];
    const char *what = edit ? "Editing" : "Deleting";
    oca_model_workspace_setting(m, edit ? "edit_window" : "delete_window", v, sizeof v);
    if (!strcmp(v, "never")) {
        snprintf(g_closed_note, sizeof g_closed_note, "%s your messages is off in this workspace.", what);
        return;
    }
    long s = strtol(v, NULL, 10);
    char span[48];
    if (s >= 86400 && s % 86400 == 0) snprintf(span, sizeof span, "%ld day%s", s / 86400, s == 86400 ? "" : "s");
    else if (s >= 3600 && s % 3600 == 0) snprintf(span, sizeof span, "%ld hour%s", s / 3600, s == 3600 ? "" : "s");
    else if (s >= 60 && s % 60 == 0) snprintf(span, sizeof span, "%ld minute%s", s / 60, s == 60 ? "" : "s");
    else snprintf(span, sizeof span, "%ld second%s", s, s == 1 ? "" : "s");
    snprintf(g_closed_note, sizeof g_closed_note, "%s this message has closed: the workspace allows it for %s after sending.",
             what, span);
}

static uint64_t g_ws_sender;   /* the workspace's own sender (oca_model.ws_sender), as last drawn */
static void msg_nick(char *out, size_t cap, const oca_msg *m, uint64_t me, const oca_channel *ch) {
    /* Not a person: the workspace, with its mark. */
    if (g_ws_sender && m->author_id == g_ws_sender) { snprintf(out, cap, "\xe2\x8c\x82 Workspace"); return; }
    if (m->author_name[0]) { snprintf(out, cap, "%s", m->author_name); return; }
    if (m->author_id == me) { snprintf(out, cap, "you"); return; }
    const char *nm = ch ? name_for(ch, m->author_id) : "someone";
    if (strcmp(nm, "someone") != 0) { snprintf(out, cap, "%s", nm); return; }
    snprintf(out, cap, "user%llu", (unsigned long long)m->author_id);
}

/* Spoilers (MARKDOWN.md §1d): shown as "[spoiler]" or "[spoiler: Label]"
 * until this reader reveals a message's with v (or its menu), per message and
 * for this run only. */
static uint64_t g_spl_shown[64];
static int g_n_spl_shown;
static int spoilers_shown(uint64_t mid) {
    for (int i = 0; i < g_n_spl_shown; i++) if (g_spl_shown[i] == mid) return 1;
    return 0;
}
static void spoilers_toggle(uint64_t mid) {
    for (int i = 0; i < g_n_spl_shown; i++)
        if (g_spl_shown[i] == mid) { g_spl_shown[i] = g_spl_shown[--g_n_spl_shown]; return; }
    if (g_n_spl_shown == 64) memmove(g_spl_shown, g_spl_shown + 1, sizeof g_spl_shown[0] * 63), g_n_spl_shown--;
    g_spl_shown[g_n_spl_shown++] = mid;
}
static int has_spoilers(const char *body) {
    return body && oct_rt_spoilers(body, strlen(body), NULL, 0) > 0;
}
/* Long messages (CLIENT.md "Long messages"): one this reader folded away shows
 * its first row; one past 25 rows or 3,000 characters its first 10, for
 * everyone. c folds or unfolds (on every device); z shows a long one whole,
 * here only. */
enum { TUI_COLLAPSE_ROWS = 25, TUI_COLLAPSE_CHARS = 3000, TUI_COLLAPSE_SHOW = 10 };
static uint64_t g_tui_expanded[128];
static int g_n_tui_expanded;
static int tui_expanded(uint64_t mid) {
    for (int i = 0; i < g_n_tui_expanded; i++) if (g_tui_expanded[i] == mid) return 1;
    return 0;
}
static void tui_expand(uint64_t mid, int on) {
    for (int i = 0; i < g_n_tui_expanded; i++)
        if (g_tui_expanded[i] == mid) { if (!on) g_tui_expanded[i] = g_tui_expanded[--g_n_tui_expanded]; return; }
    if (!on) return;
    if (g_n_tui_expanded == 128) memmove(g_tui_expanded, g_tui_expanded + 1, sizeof g_tui_expanded[0] * 127), g_n_tui_expanded--;
    g_tui_expanded[g_n_tui_expanded++] = mid;
}
/* Cut the rows a body wrapped to, from `first`, to `keep`, and say why. */
static void rows_cut(rows_t *r, size_t first, size_t keep, const char *why) {
    if (r->n > first + keep) {
        for (size_t k = first + keep; k < r->n; k++) free(r->v[k].s);
        r->n = first + keep;
    }
    char *m = malloc(strlen(why) + 1);
    if (m) { strcpy(m, why); rows_push(r, m, TK_CYAN); }
}

/* Append the wrapped rows for one message: header, body (or tombstone),
 * reactions, and — when `show_replies` — a thread reply-count marker. `ch` is
 * used only to resolve author names. */
static void append_msg_rows(rows_t *r, const oca_model *mdl, const oca_msg *m, uint64_t me, int width,
                            const oca_channel *ch, int show_replies, int mi) {
    size_t rstart = r->n;
    char line[256], nick[80];
    char stamp[12] = "--:--";
    if (m->server_time) {
        time_t t = (time_t)(m->server_time / 1000);
        struct tm tmv;
        if (ocs_localtime_r(&t, &tmv))
            strftime(stamp, sizeof stamp, (g_cfg && !g_cfg->time_24h) ? "%I:%M%p" : "%H:%M", &tmv);
    }
    /* An action (REQ-058) is one line, "HH:MM  * Ada is away", in place of a
     * header and a body. Its actor is named, never "you": "you is away" is
     * not a sentence. */
    if (m->action.present && !m->deleted && m->body) {
        char who[80];
        if (m->action.actor_name[0])  snprintf(who, sizeof who, "%s", m->action.actor_name);
        else if (m->author_name[0])   snprintf(who, sizeof who, "%s", m->author_name);
        else {
            const char *nm = ch ? name_for(ch, m->author_id) : "someone";
            if (strcmp(nm, "someone") != 0) snprintf(who, sizeof who, "%s", nm);
            else snprintf(who, sizeof who, "user%llu", (unsigned long long)m->author_id);
        }
        char said[1024];
        /* Its time tokens read in this reader's zone and clock, as a body's do
         * (§1c); its spoilers read as their words, or, shown, as written (§1d). */
        oct_rt_clock ak;
        oca_model_clock(NULL, (int64_t)ocs_clock_wall_ms(), &ak);
        ak.time24 = !(g_cfg && !g_cfg->time_24h);
        const char *atext = m->body + m->action.start;
        if (spoilers_shown(m->message_id) && has_spoilers(atext)) {
            char *loc = oct_rt_local_times(atext, strlen(atext), &ak);
            snprintf(said, sizeof said, "%s %s", who, loc ? loc : atext);
            free(loc);
        } else {
            size_t wl = (size_t)snprintf(said, sizeof said, "%s ", who);
            if (wl >= sizeof said) wl = sizeof said - 1;
            oct_rt_flatten_at(atext, strlen(atext), &ak, said + wl, sizeof said - wl);
        }
        char *al = malloc(strlen(stamp) + strlen(said) + 16);
        if (al) {
            sprintf(al, "%s  * %s%s", stamp, said, m->edited ? " (edited)" : "");
            wrap_push(r, al, nick_color(m->author_id), width, 4);
            free(al);
        }
    } else {
        msg_nick(nick, sizeof nick, m, me, ch);
        snprintf(line, sizeof line, "%s  %s%s", stamp, nick, oca_model_user_is_agent(mdl, m->author_id) ? "  [Agent]"
                                                           : oca_model_user_is_bot(mdl, m->author_id) ? "  [App]" : "");
        if (m->via[0]) {   /* posted through an AI client (AUTH.md §8.13) */
            size_t l = strlen(line);
            snprintf(line + l, sizeof line - l, "  via %s", m->via);
        }
        if (m->edited && !m->deleted) {
            size_t l = strlen(line);
            snprintf(line + l, sizeof line - l, " (edited)");
        }
        char *hdr = malloc(strlen(line) + 1);
        if (hdr) { strcpy(hdr, line); rows_push(r, hdr, nick_color(m->author_id) | TK_BOLD); }
        if (m->deleted) {                     /* tombstone: no body, no reactions */
            char *d = malloc(sizeof "    [message deleted]");
            if (d) { strcpy(d, "    [message deleted]"); rows_push(r, d, TK_DEFAULT); }
            for (size_t k = rstart; k < r->n; k++) r->v[k].mi = mi;
            return;
        }
        /* A person this reader muted: one line saying so, its body, files and
         * reactions folded away until `z` shows this one message. */
        if (oca_model_is_muted_user(mdl, m->author_id) && !tui_expanded(m->message_id)) {
            static const char MUTED[] = "    Message from a muted person (z to show)";
            char *d = malloc(sizeof MUTED);
            if (d) { strcpy(d, MUTED); rows_push(r, d, TK_BLACK | TK_BOLD); }
            for (size_t k = rstart; k < r->n; k++) r->v[k].mi = mi;
            return;
        }
        /* The source as written (MARKDOWN.md §5), except a spoiler, covered
         * until it is shown (§1d), a time token, which is shown as its
         * time here: the token itself reads in UTC (§1c), and an id-form
         * mention, shown as the person's name (§1e). */
        int covering = m->body && !spoilers_shown(m->message_id) && has_spoilers(m->body);
        char *cov = covering ? oct_rt_spoilers_covered(m->body, strlen(m->body)) : NULL;
        const char *src = covering ? (cov ? cov : "") : m->body ? m->body : "";   /* no memory shows nothing */
        /* An app's blocks are the message (APPS.md §7), as their text form
         * (TUIKIT.md §Blocks); its own text is what a notification says. */
        char *btext = m->blocks ? ocui_blocks_text(m->blocks) : NULL;
        if (btext) src = btext;
        oct_rt_clock k;
        oca_model_clock(NULL, (int64_t)ocs_clock_wall_ms(), &k);
        k.time24 = !(g_cfg && !g_cfg->time_24h);
        char *loc = oct_rt_local_times(src, strlen(src), &k);
        const char *shown = loc ? loc : src;
        /* A workspace linkifier's match, with where it goes (MARKDOWN.md §4). */
        char *linked = oct_rt_linkified_text(shown, strlen(shown));
        if (linked) shown = linked;
        char *named = oca_model_mention_display(mdl, shown, strlen(shown));
        size_t body_first = r->n;
        /* A to-do list is drawn as its list, below; the "/todo" text that
         * made it is what a client without one shows. */
        if (!m->todo) wrap_push(r, named ? named : shown, TK_DEFAULT, width, 4);
        free(named);
        free(linked);
        free(loc);
        free(cov);
        free(btext);
        if (!tui_expanded(m->message_id)) {
            size_t chars = 0, rows = r->n - body_first;
            for (const char *q = m->body ? m->body : ""; *q; q++) if (((unsigned char)*q & 0xC0) != 0x80) chars++;
            if (m->collapsed)
                rows_cut(r, body_first, 1, "    \xe2\x80\xa6 collapsed (c to expand)");
            else if (rows > TUI_COLLAPSE_ROWS || chars > TUI_COLLAPSE_CHARS) {
                char why[96];
                snprintf(why, sizeof why, "    \xe2\x80\xa6 %zu more lines (z to show)",
                         rows > TUI_COLLAPSE_SHOW ? rows - TUI_COLLAPSE_SHOW : 0);
                rows_cut(r, body_first, TUI_COLLAPSE_SHOW, why);
            }
        }
    }
    for (uint8_t k = 0; k < m->n_attach; k++) {           /* attachments (REQ-140) */
        const oca_attachment *a = &m->attach[k];
        char al[256];
        tk_attr acol = TK_CYAN | TK_BOLD;
        if (a->reclaimed) {
            /* The server removed the bytes by age or storage pressure
             * (REQ-215/217) and kept the row so the conversation still reads.
             * Say so in place, dimmed and without an id: offering a download
             * that is guaranteed to fail would look like a broken client. */
            snprintf(al, sizeof al, "    \xf0\x9f\x93\x8e %s (no longer available)",
                     a->filename[0] ? a->filename : "file");
            acol = TK_BLACK | TK_BOLD;
        } else if (a->media_kind == OCW_MEDIA_SNIPPET) {
            /* A snippet (REQ-226): its title and language, then its first
             * lines once fetched; o opens it whole. */
            snprintf(al, sizeof al, "    [snippet] %s \xc2\xb7 %s  (o to open)",
                     a->title[0] ? a->title : a->filename, oct_lex_label(oct_lex_language(a->language)));
            char *own = strdup(al);
            if (own) rows_push(r, own, acol);
            size_t sl = 0;
            const char *st = tui_snip_text(a->id, &sl);
            if (!st) {
                tui_snip_want(a->id);
                char *ld = strdup("      loading\xe2\x80\xa6");
                if (ld) rows_push(r, ld, TK_BLACK | TK_BOLD);
                continue;
            }
            size_t p = 0;
            for (int ln = 0; ln < 3 && p < sl; ln++) {
                size_t e = p; while (e < sl && st[e] != '\n') e++;
                char lb[200]; size_t k = 0;
                lb[k++] = ' '; lb[k++] = ' '; lb[k++] = ' '; lb[k++] = ' '; lb[k++] = ' '; lb[k++] = ' ';
                for (size_t q = p; q < e && k + 5 < sizeof lb; q++) lb[k++] = st[q] == '\t' ? ' ' : st[q];
                lb[k] = '\0';
                char *ol = strdup(lb);
                if (ol) rows_push(r, ol, TK_DEFAULT);
                p = e + 1;
            }
            continue;
        } else if (a->media_kind == OCW_MEDIA_AUDIO_CLIP) {
            /* An audio clip (REQ-273): what it is and how long; it plays in
             * the desktop client, and Enter's actions download it. */
            char d[16];
            oca_model_format_duration(a->duration_ms, d, sizeof d);
            snprintf(al, sizeof al, "    \xf0\x9f\x8e\x99 Audio clip, %s #%llu", d, (unsigned long long)a->id);
        } else if (a->media_kind == OCW_MEDIA_VIDEO_MESSAGE) {
            /* A video message (REQ-165). A terminal plays nothing (ARCH-75): say
             * what it is and how long, and keep the download. */
            char d[16];
            oca_model_format_duration(a->duration_ms, d, sizeof d);
            snprintf(al, sizeof al, "    [video message %s, open in the desktop client] #%llu",
                     d, (unsigned long long)a->id);
            /* Its actions (Enter) are Download file, and Save compatible copy
             * where the daemon makes one (ARCH-135). */
        } else {
            /* 📎 filename (12.3 KB) #id — download with /download <id> */
            double kb = (double)a->size / 1024.0;
            if (a->size >= 1024ull * 1024)
                snprintf(al, sizeof al, "    \xf0\x9f\x93\x8e %s (%.1f MB) #%llu",
                         a->filename[0] ? a->filename : "file", kb / 1024.0, (unsigned long long)a->id);
            else
                snprintf(al, sizeof al, "    \xf0\x9f\x93\x8e %s (%.1f KB) #%llu",
                         a->filename[0] ? a->filename : "file", kb, (unsigned long long)a->id);
        }
        char *ar = malloc(strlen(al) + 1);
        if (ar) { strcpy(ar, al); rows_push(r, ar, acol); }
    }
    /* A poll (REQ-225): an option to a line -- "(*)" or "[x]" when it is
     * yours, its count and share -- then how many voted and how it works. */
    if (m->poll && !m->deleted) {
        const oca_poll_view *pv = m->poll;
        int multi = (pv->flags & OCW_POLL_MULTI) != 0;
        for (uint8_t k = 0; k < pv->n_options; k++) {
            char pl[OCW_POLL_OPTION_MAX + 48];
            int mine = (pv->mine >> k) & 1;
            unsigned pct = pv->voters ? (unsigned)((uint64_t)pv->counts[k] * 100u / pv->voters) : 0u;
            snprintf(pl, sizeof pl, "    %s %s  %u (%u%%)",
                     multi ? (mine ? "[x]" : "[ ]") : (mine ? "(*)" : "( )"),
                     pv->labels[k], (unsigned)pv->counts[k], pct);
            char *pr = malloc(strlen(pl) + 1);
            if (pr) { strcpy(pr, pl); rows_push(r, pr, mine ? (TK_CYAN | TK_BOLD) : TK_CYAN); }
        }
        char fl[160];
        size_t fp = (size_t)snprintf(fl, sizeof fl, "    %u vote%s", (unsigned)pv->voters, pv->voters == 1 ? "" : "s");
        if (fp < sizeof fl && multi) fp += (size_t)snprintf(fl + fp, sizeof fl - fp, " \xc2\xb7 multiple choice");
        if (fp < sizeof fl && (pv->flags & OCW_POLL_ANONYMOUS)) fp += (size_t)snprintf(fl + fp, sizeof fl - fp, " \xc2\xb7 anonymous");
        if (fp < sizeof fl && pv->close_at_ms) {
            if (ocs_clock_wall_ms() >= pv->close_at_ms) snprintf(fl + fp, sizeof fl - fp, " \xc2\xb7 closed");
            else {
                time_t t = (time_t)(pv->close_at_ms / 1000);
                struct tm tmv; char when[32] = "";
                if (ocs_localtime_r(&t, &tmv))
                    strftime(when, sizeof when, (g_cfg && !g_cfg->time_24h) ? "%a %I:%M%p" : "%a %H:%M", &tmv);
                snprintf(fl + fp, sizeof fl - fp, " \xc2\xb7 closes %s", when);
            }
        }
        char *fr = malloc(strlen(fl) + 1);
        if (fr) { strcpy(fr, fl); rows_push(r, fr, TK_DEFAULT); }
    }
    /* A to-do list: its title, then a task to a line -- "[x]" when done, its
     * number, name and description, and who marked it done -- then how many
     * are done and the keys that work it. */
    if (m->todo && !m->deleted) {
        const oca_todo_view *tv = m->todo;
        char *tl = malloc(OCW_TODO_TITLE_MAX + 16);
        if (tl) {
            snprintf(tl, OCW_TODO_TITLE_MAX + 16, "    To-do: %s", tv->title ? tv->title : "");
            wrap_push(r, tl, TK_CYAN | TK_BOLD, width, 10);
            free(tl);
        }
        unsigned done = 0;
        size_t cap = OCW_TODO_NAME_MAX + OCW_TODO_DESC_MAX + 160;
        char *kl = malloc(cap);
        for (uint16_t k = 0; kl && k < tv->total && k < tv->cap; k++) {
            const oca_todo_task_view *tk = &tv->tasks[k];
            size_t p = (size_t)snprintf(kl, cap, "    %s %u. %s", tk->done ? "[x]" : "[ ]", (unsigned)k + 1u,
                                        tk->name ? tk->name : "");
            if (p < cap && tk->desc && tk->desc[0])
                p += (size_t)snprintf(kl + p, cap - p, " \xe2\x80\x94 %s", tk->desc);
            if (tk->done) {
                done++;
                const char *who = tk->done_by ? oca_model_user_name(mdl, tk->done_by) : NULL;
                if (p < cap) snprintf(kl + p, cap - p, "  (done by %s)", (who && who[0]) ? who : "someone");
            }
            wrap_push(r, kl, tk->done ? TK_CYAN : TK_DEFAULT, width, 10);
        }
        free(kl);
        char fl[160];
        snprintf(fl, sizeof fl, "    %u of %u done  (D marks a task; Enter adds one%s)", done, (unsigned)tv->total,
                 tv->author_id == me ? " or renames the list" : "");
        char *fr = malloc(strlen(fl) + 1);
        if (fr) { strcpy(fr, fl); rows_push(r, fr, TK_DEFAULT); }
    }
    if (m->n_reactions) {
        char rl[256]; size_t p = 0;
        p += (size_t)snprintf(rl, sizeof rl, "    ");
        for (uint8_t k = 0; k < m->n_reactions && p < sizeof rl - 1; k++) {
            const oca_reaction *rx = &m->reactions[k];
            int w = rx->mine
                ? snprintf(rl + p, sizeof rl - p, "%s [%u]  ", rx->emoji, rx->count)
                : snprintf(rl + p, sizeof rl - p, "%s %u  ", rx->emoji, rx->count);
            if (w < 0 || (size_t)w >= sizeof rl - p) break;
            p += (size_t)w;
        }
        char *rr = malloc(p + 1);
        if (rr) { memcpy(rr, rl, p); rr[p] = '\0'; rows_push(r, rr, TK_MAGENTA); }
    }
    if (m->saved && m->remind_at && !m->deleted) {
        /* Its reminder (REQ-283), as the desktop client's Saved view shows it:
         * when it is set for, or that it went off. */
        time_t rt = (time_t)(m->remind_at / 1000);
        struct tm rv; char when[48] = "set";
        if (ocs_localtime_r(&rt, &rv)) strftime(when, sizeof when, "%a %d %b at %H:%M", &rv);
        char rl[96];
        snprintf(rl, sizeof rl, "    \xe2\x8f\xb0 Reminder %s %s",
                 ocs_clock_wall_ms() >= m->remind_at ? "was" : "for", when);
        char *rr = strdup(rl);
        if (rr) rows_push(r, rr, TK_YELLOW);
    }
    if (show_replies && m->reply_count > 0) {
        /* "N replies: Ana, Ben, Cy" -- the most recent repliers, newest first
         * (REQ-060), by the roster's name, else the one a message carried. */
        char rl[320];
        int o = snprintf(rl, sizeof rl, "    \xe2\x86\xb3 %u %s", m->reply_count,
                         m->reply_count == 1 ? "reply" : "replies");
        uint8_t nr = m->n_repliers > OCW_THREAD_REPLIERS_MAX ? OCW_THREAD_REPLIERS_MAX : m->n_repliers;
        for (uint8_t k = 0; k < nr && o > 0 && (size_t)o < sizeof rl; k++) {
            const char *nm = oca_model_user_name(mdl, m->repliers[k]);
            if (!nm || !nm[0]) nm = ch ? name_for(ch, m->repliers[k]) : "someone";
            o += snprintf(rl + o, sizeof rl - (size_t)o, "%s%s", k ? ", " : ": ", nm);
        }
        char *rr = malloc(strlen(rl) + 1);
        if (rr) { strcpy(rr, rl); rows_push(r, rr, TK_CYAN); }
    }
    for (size_t k = rstart; k < r->n; k++) r->v[k].mi = mi;   /* tag rows with the message */
}

/* Build the wrapped rows for a channel's messages (oldest→newest), then a
 * "seen by …" footer (REQ-090) naming the other members whose read cursor has
 * reached the last message. */
/* "Also send to #channel" (REQ-062): toggled with Ctrl+T while the composer
 * replies in a thread, off by default, and off again after each send and in
 * another thread. */
static int      g_also_chan;
static uint64_t g_also_for;

static void build_rows(rows_t *r, const oca_model *m, const oca_channel *ch, uint64_t me, int width) {
    for (size_t i = 0; i < ch->n_msgs; i++) {
        /* A thread reply also posted here: which thread, above it, with the
         * parent's first words when the parent is loaded. Part of the message,
         * so selecting it selects this. */
        if (ch->msgs[i].parent_id) {
            const oca_msg *par = NULL;
            for (size_t k = 0; k < ch->n_msgs && !par; k++)
                if (ch->msgs[k].message_id == ch->msgs[i].parent_id) par = &ch->msgs[k];
            char ex[96] = "", line[160];
            if (par && !par->deleted && par->body) {
                size_t k = 0;
                for (const char *q = par->body; *q && *q != '\n' && k + 1 < sizeof ex; q++) ex[k++] = *q;
                ex[k] = '\0';
            }
            snprintf(line, sizeof line, "    \xe2\x86\xb3 replied to a thread%s%s", ex[0] ? ": " : "", ex);   /* ↳ */
            size_t first = r->n;
            wrap_push(r, line, TK_BLACK | TK_BOLD, width, 6);
            for (size_t k = first; k < r->n; k++) r->v[k].mi = (int)i;
        }
        append_msg_rows(r, m, &ch->msgs[i], me, width, ch, 1, (int)i);
    }
    /* Messages only you see (chat.postEphemeral): after what is stored, never
     * selected, gone on reload. */
    for (size_t i = 0; i < m->n_ephemerals; i++) {
        const oca_ephemeral *e = &m->ephemerals[i];
        if (e->channel_id != ch->channel_id) continue;
        const char *who = e->author_name[0] ? e->author_name : oca_model_user_name(m, e->author_id);
        char *btext = e->blocks ? ocui_blocks_text(e->blocks) : NULL;
        const char *said = btext ? btext : e->body ? e->body : "";
        char *line = malloc(strlen(said) + 160);
        if (!line) { free(btext); continue; }
        sprintf(line, "  (only visible to you) %s%s: %s", !e->author_id ? "OpenChime" : who && who[0] ? who : "An app",
                oca_model_user_is_bot(m, e->author_id) ? " [App]" : "", said);
        wrap_push(r, line, TK_BLACK | TK_BOLD, width, 4);
        free(line);
        free(btext);
    }
    if (ch->n_msgs == 0 || !oca_model_receipts_on(m)) return;   /* the workspace has none (REQ-090) */
    uint64_t last = ch->msgs[ch->n_msgs - 1].message_id;
    char names[192]; size_t p = 0; int shown = 0;
    for (size_t i = 0; i < ch->n_readers; i++) {
        if (ch->readers[i].user_id == me || ch->readers[i].message_id < last) continue;
        const char *nm = oca_model_user_name(m, ch->readers[i].user_id);   /* roster first */
        if (!nm || !nm[0]) nm = name_for(ch, ch->readers[i].user_id);     /* else a message author */
        int w = snprintf(names + p, sizeof names - p, "%s%s", shown ? ", " : "", nm);
        if (w < 0 || (size_t)w >= sizeof names - p) break;
        p += (size_t)w; shown++;
    }
    if (shown) {
        char line[224];
        snprintf(line, sizeof line, "    \xe2\x9c\x93 seen by %s", names);   /* ✓ */
        wrap_push(r, line, TK_GREEN, width, 6);
    }
}

/* Encrypted DMs (PRIVATE-DM.md): an ordinary DM marked e2e, whose messages are
 * the channel's as in any DM; what this device holds of its session is
 * oca_model_pdm. A line the TUI says about them on the status row; the invitation
 * the launcher offers to accept or decline (0: none); and what was last said of
 * each session, so each change is said once. */
static char     g_e2e_note[200];

/* Reading new messages aloud (listen.h): one conversation at a time, the one on
 * screen in the active workspace, read through its client. */
static ocui_listen g_listen;
static oca_client *g_listen_cl;

static void     lsn_listen(void *c, uint64_t ch, int on) { oca_client_listen(c, ch, on); }
static void     lsn_done(void *c) { oca_client_listen_done(c); }
static void     lsn_mark_read(void *c, uint64_t ch) { oca_client_mark_read(c, ch); }
static unsigned lsn_queued(void *c) { return oca_model_listen_queued(oca_client_model(c)); }
static int      lsn_busy(void *c) { const oca_model *m = oca_client_model(c); return m->listen_fetching || m->listen_ready; }
static uint64_t lsn_take(void *c, uint8_t **mp4, size_t *len) {
    return oca_model_listen_take_audio((oca_model *)oca_client_model(c), mp4, len);
}
static int      lsn_unread(void *c, uint64_t ch) {
    const oca_channel *lc = oca_model_channel((oca_model *)oca_client_model(c), ch);
    return lc && lc->unread;
}

/* The conversation on screen, or 0. */
static uint64_t listen_cid(oca_client *cl, size_t focus) {
    const oca_model *m = oca_client_model(cl);
    return focus < m->n_channels ? m->channels[focus].channel_id : 0;
}

/* Ctrl+L, or the action: on for the conversation on screen, or off again. */
static void listen_toggle(oca_client *cl, size_t focus) {
    if (g_listen.on) { ocui_listen_set(&g_listen, 0, 0); return; }
    ocui_listen_src src = { cl, lsn_listen, lsn_done, lsn_mark_read, lsn_queued, lsn_busy, lsn_take, lsn_unread };
    char keep[sizeof g_listen.status];
    snprintf(keep, sizeof keep, "%s", g_listen.status);
    ocui_listen_init(&g_listen, &ocui_player_ocv, &src);
    snprintf(g_listen.status, sizeof g_listen.status, "%s", keep);
    g_listen_cl = cl;
    ocui_listen_set(&g_listen, listen_cid(cl, focus), 1);
}

/* Once a loop: another workspace in front stops it; otherwise it plays on. */
static void listen_tick(oca_client *cl, size_t focus) {
    if (!g_listen.on) return;
    if (cl != g_listen_cl) { ocui_listen_set(&g_listen, 0, 0); return; }
    ocui_listen_tick(&g_listen, listen_cid(cl, focus));
}

/* Voice input (dictate.h): into the composer of the conversation or thread on
 * screen, through the active workspace's client. */
static ocui_dictate g_dictate;
static oca_client  *g_dictate_cl;

static int      dct_available(void *c) { return oca_model_stt_available(oca_client_model(c)); }
static int      dct_may_free(void *c, uint64_t ch) {
    const oca_model *m = oca_client_model(c);
    const oca_channel *dc = oca_model_channel((oca_model *)m, ch);
    return !(dc && dc->archived) && oca_model_may_post(m, ch);
}
static uint32_t dct_max_ms(void *c) { return oca_client_model(c)->stt_max_ms; }
static void     dct_send(void *c, uint8_t mode, uint64_t ch, uint64_t root, const int16_t *pcm, size_t n) {
    (void)oca_client_stt_send(c, mode, ch, root, pcm, n);
}
static int      dct_take(void *c, uint64_t ch, uint64_t root, char **w) {
    return oca_model_stt_take_words((oca_model *)oca_client_model(c), ch, root, w);
}
static uint32_t dct_answered(void *c) { return oca_client_model(c)->stt_answered; }
static uint32_t dct_refused(void *c, uint16_t *code) {
    const oca_model *m = oca_client_model(c);
    *code = m->stt_error_code;
    return m->stt_error_seq;
}

/* Where the composer's words go: the open thread, else the conversation on
 * screen; nowhere in an encrypted one, whose words the daemon does not hear. */
static void dictate_at(oca_client *cl, size_t focus, uint64_t *ch, uint64_t *root) {
    const oca_model *m = oca_client_model(cl);
    *ch = m->thread_open ? m->thread_channel : listen_cid(cl, focus);
    *root = m->thread_open ? m->thread_parent : 0;
    const oca_channel *dc = *ch ? oca_model_channel((oca_model *)m, *ch) : NULL;
    if (dc && dc->e2e) *ch = 0;
}

/* The session is the workspace in front's: another one starts with its own. */
static ocui_dictate *dictate_of(oca_client *cl) {
    if (cl != g_dictate_cl) {
        if (g_dictate_cl) ocui_dictate_drop(&g_dictate);
        ocui_dictate_src src = { cl, dct_available, dct_may_free, dct_max_ms, dct_send, dct_take, dct_answered, dct_refused };
        ocui_dictate_init(&g_dictate, &ocui_mic_ocvo, &src);
        g_dictate_cl = cl;
    }
    return &g_dictate;
}

/* Before `cl` is stopped: the microphone lets go of it. */
static void dictate_let_go(oca_client *cl) {
    if (!cl || cl != g_dictate_cl) return;
    ocui_dictate_drop(&g_dictate);
    g_dictate_cl = NULL;
}

/* Ctrl+D held, or Ctrl+G: talking into this composer. */
static void dictate_key(oca_client *cl, size_t focus, int free_talk) {
    uint64_t ch, root;
    dictate_at(cl, focus, &ch, &root);
    const oca_model *m = oca_client_model(cl);
    const oca_channel *dc = oca_model_channel((oca_model *)m, m->thread_open ? m->thread_channel : listen_cid(cl, focus));
    if (dc && dc->e2e) ocui_dictate_say(dictate_of(cl), "Voice input is not offered in an encrypted conversation.");
    else if (free_talk) ocui_dictate_free(dictate_of(cl), ch, root);
    else ocui_dictate_talk(dictate_of(cl), ch, root, ocs_clock_mono_ms());
}

/* Once a loop: what was said, into the composer. */
static void dictate_tick(oca_client *cl, size_t focus, char *composer, size_t *clen, size_t cap) {
    if (!g_dictate_cl) return;
    uint64_t ch, root;
    dictate_at(cl, focus, &ch, &root);
    char *words = NULL;
    ocui_dictate_tick(dictate_of(cl), ch, root, ocs_clock_mono_ms(), &words);
    if (words) ocui_dictate_put(composer, clen, cap, words);
    free(words);
}
static char     g_bc_note[200];     /* a broadcast mention's note or question (REQ-221) */
static char     g_bc_ask[1024];     /* the text the question was about: a second Enter on it sends */
static uint64_t g_e2e_invite;
static uint32_t g_e2e_refused_seen;
static struct { uint64_t id; uint8_t state; } g_e2e_said[OCA_PDM_VIEW_MAX];
static char     g_e2e_invite_who[80];
/* A DM just asked for: with whom, and whether encrypted, so it is selected as it
 * arrives; and a channel to select once it is in the list (one accepted). */
static uint64_t g_dm_asked, g_select_cid;
static int      g_dm_asked_e2e;

/* Why an encrypted DM ended, in words. */
static const char *e2e_end_text(uint8_t reason) {
    switch (reason) {
    case OCW_PDM_END_CLOSED:   return "closed";
    case OCW_PDM_END_TAKEN:    return "accepted on another of your devices";
    case OCW_PDM_END_GONE:     return "the other device went away";
    case OCW_PDM_END_LOST:     return "a device no longer holds it";
    case OCW_PDM_END_REFUSED:  return "it could not be opened";
    case OCW_PDM_END_DECLINED: return "declined";
    default:                  return "ended";
    }
}

static const char *peer_name(const oca_model *m, uint64_t uid) {
    const char *who = oca_model_user_name(m, uid);
    return who[0] ? who : "someone";
}

/* The one line an encrypted DM in focus shows over its messages: its state on
 * this device, and where to act on it (Ctrl+K). */
static void e2e_status(oca_model *m, const oca_channel *c, char *out, size_t cap, tk_attr *fg) {
    const oca_pdm_view *v = c->forgotten ? NULL : oca_model_pdm(m, c->channel_id);
    const char *who = peer_name(m, c->peer_id);
    *fg = tk_theme_active()->accent;
    if (!v)
        snprintf(out, cap, "Encrypted conversation: not readable on this device.");
    else if (v->state == OCA_PDM_EV_OPENING)
        snprintf(out, cap, "Encrypted: waiting for %s to accept on their device.", who);
    else if (v->state == OCA_PDM_EV_OPEN)
        snprintf(out, cap, "Encrypted end to end on this device; gone when it ends or OpenChime closes. "
                 "Safety words: %s", v->safety);
    else if (v->state == OCA_PDM_EV_KEY_CHANGED) {
        snprintf(out, cap, "%s's device key changed. Compare every one of the safety words %s, then trust it to go on "
                 "(Ctrl+K).", who, v->safety);
        *fg = TK_RED | TK_BOLD;
    } else if (v->state == OCA_PDM_EV_ENDED) {
        snprintf(out, cap, "Ended (%s). Ctrl+K to forget it.", e2e_end_text(v->reason));
        *fg = TK_YELLOW;
    } else
        snprintf(out, cap, "%s asks for an end-to-end encrypted conversation: accept on this device or "
                 "decline (Ctrl+K).", who);
}

/* The reply a jump to a date found in the open thread (its index in
 * thread_msgs, and that thread's root): marked and kept in view until the
 * reader scrolls or the thread changes. -1 for none. */
static int      g_thread_mark = -1;
static uint64_t g_thread_mark_root;

/* Build the rows for the open thread: the parent (found in `ch`) then replies.
 * Each reply's rows are tagged with its index in thread_msgs, so the marked
 * one can be found; the parent's are not. */
static void build_thread_rows(rows_t *r, const oca_model *m, const oca_channel *ch,
                              uint64_t me, int width) {
    if (ch) for (size_t i = 0; i < ch->n_msgs; i++)
        if (ch->msgs[i].message_id == m->thread_parent) {
            append_msg_rows(r, m, &ch->msgs[i], me, width, ch, 0, -1);
            break;
        }
    for (size_t i = 0; i < m->n_thread_msgs; i++)
        append_msg_rows(r, m, &m->thread_msgs[i], me, width, ch, 0, (int)i);
}

/* ---- rendering ------------------------------------------------------------- */

/* A display name for `uid`, taken from that user's most recent named message in
 * the channel; "someone" if we've never seen them post. */
static const char *name_for(const oca_channel *ch, uint64_t uid) {
    for (size_t i = ch->n_msgs; i > 0; i--)
        if (ch->msgs[i - 1].author_id == uid && ch->msgs[i - 1].author_name[0])
            return ch->msgs[i - 1].author_name;
    return "someone";
}

/* Build the rows for the open search view: a header + each hit (channel, time,
 * author, snippet). */
/* The order a search's results come in (OCW_SEARCH_*), cycled with Ctrl+O while
 * the results are open and kept for the next search. */
static uint8_t g_search_sort;
static const char *const SEARCH_SORT_NAME[3] = { "newest first", "oldest first", "best match first" };

/* The kind a search shows (Ctrl+T): messages, files, channels or people. */
static int g_search_kind;

static void push_line(rows_t *r, const char *s, tk_attr fg) {
    char *h = malloc(strlen(s) + 1);
    if (h) { strcpy(h, s); rows_push(r, h, fg); }
}

static void build_search_rows(rows_t *r, const oca_model *m, int width) {
    char line[1200];
    size_t ix[256];
    size_t nc = m->search_query[0] ? oca_model_search_channels(m, m->search_query, ix, 256) : 0;
    size_t np = m->search_query[0] ? oca_model_search_people(m, m->search_query, ix, 256) : 0;
    snprintf(line, sizeof line, "%sMessages %zu%s%s  %sFiles %zu%s%s  %sChannels %zu%s  %sPeople %zu%s   (Ctrl+T: kind)",
             g_search_kind == 0 ? "[" : "", m->n_search, m->search_truncated ? "+" : "", g_search_kind == 0 ? "]" : "",
             g_search_kind == 1 ? "[" : "", m->n_sfiles, m->sfiles_more ? "+" : "", g_search_kind == 1 ? "]" : "",
             g_search_kind == 2 ? "[" : "", nc, g_search_kind == 2 ? "]" : "",
             g_search_kind == 3 ? "[" : "", np, g_search_kind == 3 ? "]" : "");
    push_line(r, line, TK_YELLOW | TK_BOLD);
    if (g_search_kind == 1) {
        for (size_t i = 0; i < m->n_sfiles; i++) {
            const oca_file_view *f = &m->sfiles[i];
            const oca_channel *c = oca_model_channel((oca_model *)m, f->channel_id);
            snprintf(line, sizeof line, "%s  #%s  %s", f->filename, (c && c->name) ? c->name : "?", f->mime);
            push_line(r, line, TK_DEFAULT);
        }
        if (!m->n_sfiles) push_line(r, m->sfiles_loading ? "Looking..." : "No files match.", TK_DEFAULT);
        return;
    }
    if (g_search_kind == 2) {
        nc = oca_model_search_channels(m, m->search_query, ix, 256);
        for (size_t i = 0; i < nc; i++) {
            const oca_channel *c = &m->channels[ix[i]];
            snprintf(line, sizeof line, "#%s%s%s%s", c->name, c->joined ? "" : "  (not joined)",
                     c->topic && c->topic[0] ? "  " : "", c->topic ? c->topic : "");
            push_line(r, line, TK_DEFAULT);
        }
        if (!nc) push_line(r, "No channels match.", TK_DEFAULT);
        return;
    }
    if (g_search_kind == 3) {
        np = oca_model_search_people(m, m->search_query, ix, 256);
        for (size_t i = 0; i < np; i++) {
            const oca_member *u = &m->users[ix[i]];
            snprintf(line, sizeof line, "%s  @%s%s%s", u->label[0] ? u->label : u->name, u->name,
                     u->title[0] ? "  " : "", u->title);
            push_line(r, line, TK_DEFAULT);
        }
        if (!np) push_line(r, "No people match.", TK_DEFAULT);
        return;
    }
    snprintf(line, sizeof line, "%zu result%s for \"%s\", %s (Ctrl+O: order)", m->n_search,
             m->n_search == 1 ? "" : "s", m->search_query,
             SEARCH_SORT_NAME[m->search_sort < 3 ? m->search_sort : 0]);
    push_line(r, line, TK_YELLOW);
    for (size_t i = 0; i < m->n_search; i++) {
        const oca_search_result *s = &m->search_results[i];
        const char *cn = "?";
        for (size_t j = 0; j < m->n_channels; j++)
            if (m->channels[j].channel_id == s->channel_id) { cn = m->channels[j].name ? m->channels[j].name : "…"; break; }
        char stamp[8] = "--:--";
        if (s->server_time) { time_t t = (time_t)(s->server_time / 1000); struct tm tv;
            if (ocs_localtime_r(&t, &tv)) strftime(stamp, sizeof stamp, "%H:%M", &tv); }
        snprintf(line, sizeof line, "#%s  %s  user%llu%s:", cn, stamp, (unsigned long long)s->author_id,
                 oca_model_user_is_agent(m, s->author_id) ? " [Agent]" : oca_model_user_is_bot(m, s->author_id) ? " [App]" : "");
        char *hd = malloc(strlen(line) + 1);
        if (hd) { strcpy(hd, line); rows_push(r, hd, TK_CYAN); }
        char said[1024];   /* an action reads "<name> <text>" (REQ-058) */
        oca_model_line(m, s->author_id, NULL, s->action, s->snippet ? s->snippet : "", said, sizeof said);
        wrap_push(r, said, TK_DEFAULT, width, 4);
    }
}

static const char *active_address(void);   /* the workspace as the person typed it */
static const char *invite_link(void);      /* the last invite as a link, where one works anywhere */

/* The members panel's order: the people, then the agents (docs/details/MCP.md
 * §7), each an index into m->users; *n_people is where the agents start. A
 * removed agent is left out. */
static size_t mem_order(const oca_model *m, size_t *out, size_t cap, size_t *n_people) {
    size_t n = 0;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) *n_people = n;
        for (size_t i = 0; i < m->n_users && n < cap; i++)
            if ((int)m->users[i].agent == pass && !(m->users[i].agent && m->users[i].disabled)) out[n++] = i;
    }
    return n;
}

/* Build the rows for the roster overlay: each member with a presence dot,
 * colored by presence, plus a role tag. */
static void build_roster_rows(rows_t *r, const oca_model *m, int width) {
    char line[200];
    snprintf(line, sizeof line, "%zu member%s", m->n_users, m->n_users == 1 ? "" : "s");
    char *h = malloc(strlen(line) + 1);
    if (h) { strcpy(h, line); rows_push(r, h, TK_YELLOW | TK_BOLD); }
    /* The last invitation made (shown this session only), whole, at the top of
     * the roster: the text to send the invited person, line by line. */
    if (m->invite_token[0]) {
        char text[1024];
        if (oca_model_invitation_text(m, active_address(), invite_link(), text, sizeof text)) {
            for (char *ln = text; ln && *ln; ) {
                char *nl = strchr(ln, '\n');
                if (nl) *nl = '\0';
                if (*ln) wrap_words_push(r, ln, TK_MAGENTA | TK_BOLD, width, 2);
                ln = nl ? nl + 1 : NULL;
            }
            char *blank = malloc(1);
            if (blank) { blank[0] = '\0'; rows_push(r, blank, TK_DEFAULT); }
        }
    }
    /* People, then the agents under their own heading: an agent has no
     * presence, status or local time (docs/details/MCP.md §7). */
    int agents_head = 0;
    for (int pass = 0; pass < 2; pass++)
    for (size_t i = 0; i < m->n_users; i++) {
        const oca_member *u = &m->users[i];
        if ((int)u->agent != pass) continue;
        if (u->agent) {
            if (u->disabled) continue;
            if (!agents_head) { agents_head = 1; rows_push(r, strdup("Agents"), TK_YELLOW | TK_BOLD); }
            snprintf(line, sizeof line, "  %s  [Agent]", u->name[0] ? u->name : "?");
            char *ar = malloc(strlen(line) + 1);
            if (ar) { strcpy(ar, line); rows_push(r, ar, TK_DEFAULT); }
            continue;
        }
        uint8_t pr = oca_model_presence_of(m, u->user_id);
        const char *dot = pr == OCW_PRESENCE_ONLINE ? "\xe2\x97\x8f"    /* ● */
                        : pr == OCW_PRESENCE_AWAY   ? "\xe2\x97\x90"    /* ◐ */
                                                   : "\xe2\x97\x8b";   /* ○ */
        const char *role = u->role == OCW_ROLE_OWNER ? "  (owner)"
                         : u->role == OCW_ROLE_ADMIN ? "  (admin)" : "";
        char oo[100] = "";
        if (oca_model_ooo_active(m, u->user_id, ocs_clock_wall_ms())) {
            char ol[96]; oca_model_ooo_label(u, ol, sizeof ol);
            snprintf(oo, sizeof oo, "  (%s)", ol);
        }
        snprintf(line, sizeof line, "%s %s%s%s%s", dot, u->name[0] ? u->name : "?",
                 role, u->disabled ? "  (deactivated)" : "", oo);
        tk_attr col = pr == OCW_PRESENCE_ONLINE ? TK_GREEN
                       : pr == OCW_PRESENCE_AWAY   ? TK_YELLOW : TK_DEFAULT;
        char *rr = malloc(strlen(line) + 1);
        if (rr) { strcpy(rr, line); rows_push(r, rr, col); }
    }
}

/* Build the rows for the "who reacted" overlay: each reactor as "<emoji> name",
 * grouped in the emoji-then-user order the server returns. */
/* A muted person's reactions in the reactions list (SET_USER_MUTE): folded to
 * "Reaction from a muted person", each shown on its own with the digit beside
 * it, and remembered for as long as the client runs. */
static struct { uint64_t mid, uid; char emoji[40]; } g_rxt_shown[64];
static int g_n_rxt_shown;
static int rxt_revealed(uint64_t mid, uint64_t uid, const char *emoji) {
    for (int i = 0; i < g_n_rxt_shown; i++)
        if (g_rxt_shown[i].mid == mid && g_rxt_shown[i].uid == uid && !strcmp(g_rxt_shown[i].emoji, emoji)) return 1;
    return 0;
}
static int rxt_folded(const oca_model *m, const oca_reactor_row *rr) {
    return oca_model_is_muted_user(m, rr->user_id) && !rxt_revealed(m->reactlist_message, rr->user_id, rr->emoji);
}
/* Show the `nth` folded reaction (1-based), as listed; 0 if there is none. */
static int rxt_reveal_nth(const oca_model *m, int nth) {
    int k = 0;
    for (size_t i = 0; i < m->n_reactors; i++) {
        const oca_reactor_row *rr = &m->reactors[i];
        if (!rxt_folded(m, rr) || ++k != nth) continue;
        int at = g_n_rxt_shown < (int)(sizeof g_rxt_shown / sizeof g_rxt_shown[0]) ? g_n_rxt_shown++
                                                                                  : (int)(sizeof g_rxt_shown / sizeof g_rxt_shown[0]) - 1;
        g_rxt_shown[at].mid = m->reactlist_message;
        g_rxt_shown[at].uid = rr->user_id;
        snprintf(g_rxt_shown[at].emoji, sizeof g_rxt_shown[at].emoji, "%s", rr->emoji);
        return 1;
    }
    return 0;
}

static void build_reactlist_rows(rows_t *r, const oca_model *m, int width) {
    (void)width;
    char line[160];
    snprintf(line, sizeof line, "%zu reaction%s", m->n_reactors,
             m->n_reactors == 1 ? "" : "s");
    char *h = malloc(strlen(line) + 1);
    if (h) { strcpy(h, line); rows_push(r, h, TK_YELLOW | TK_BOLD); }
    int folded = 0;
    for (size_t i = 0; i < m->n_reactors; i++) {
        const oca_reactor_row *rr = &m->reactors[i];
        tk_attr fg = TK_DEFAULT;
        if (rxt_folded(m, rr)) {
            /* The digit shows this one, with the message box empty. */
            if (++folded <= 9) snprintf(line, sizeof line, "%s  Reaction from a muted person (%d to show)", rr->emoji, folded);
            else               snprintf(line, sizeof line, "%s  Reaction from a muted person", rr->emoji);
            fg = TK_BLACK | TK_BOLD;              /* as a muted person's message folds */
        } else {
            const char *nm = oca_model_user_name(m, rr->user_id);
            if (nm[0]) snprintf(line, sizeof line, "%s  %s", rr->emoji, nm);
            else       snprintf(line, sizeof line, "%s  user%llu", rr->emoji,
                                (unsigned long long)rr->user_id);
        }
        char *rw = malloc(strlen(line) + 1);
        if (rw) { strcpy(rw, line); rows_push(r, rw, fg); }
    }
}

/* The "who voted" overlay (REQ-225): each option, then the people who picked
 * it, in the option-then-person order the daemon returns. */
static void build_voterlist_rows(rows_t *r, const oca_model *m, int width) {
    (void)width;
    char line[OCW_POLL_OPTION_MAX + 96];
    const oca_poll_view *pv = NULL;
    for (size_t i = 0; i < m->n_channels && !pv; i++)
        pv = oca_model_poll(m, m->channels[i].channel_id, m->voterlist_message);
    snprintf(line, sizeof line, "%zu vote%s", m->n_voters, m->n_voters == 1 ? "" : "s");
    char *h = malloc(strlen(line) + 1);
    if (h) { strcpy(h, line); rows_push(r, h, TK_YELLOW | TK_BOLD); }
    for (size_t i = 0; i < m->n_voters; i++) {
        const oca_voter_row *vr = &m->voters[i];
        const char *nm = oca_model_user_name(m, vr->user_id);
        const char *opt = pv && vr->option < pv->n_options ? pv->labels[vr->option] : "?";
        if (nm[0]) snprintf(line, sizeof line, "%s  %s", opt, nm);
        else       snprintf(line, sizeof line, "%s  user%llu", opt, (unsigned long long)vr->user_id);
        char *rw = malloc(strlen(line) + 1);
        if (rw) { strcpy(rw, line); rows_push(r, rw, TK_DEFAULT); }
    }
}

/* Human label for a per-channel notification level. */
static const char *notify_label(uint8_t level) {
    return level == OCW_NOTIFY_NONE     ? "none"
         : level == OCW_NOTIFY_MENTIONS ? "mentions" : "all";
}

/* Build the rows for the notification-prefs overlay: the DND window, then each
 * channel with a non-default level (default = all, elided to keep it short). */
static void build_prefs_rows(rows_t *r, const oca_model *m, int width) {
    (void)width;
    char line[300];
    /* The schedule states the ALLOWED hours now (REQ-136), so it is described
     * that way — the sentence should be the setting. */
    if (m->dnd_mode == OCW_DND_CUSTOM)
        snprintf(line, sizeof line, "notifications: custom schedule");
    else if (m->dnd_mode != OCW_DND_OFF)
        snprintf(line, sizeof line, "notifications: %s %02u:%02u\xe2\x80\x93%02u:%02u",
                 m->dnd_mode == OCW_DND_WEEKDAYS ? "weekdays" : "daily",
                 m->allow_start_min / 60, m->allow_start_min % 60,
                 m->allow_end_min / 60, m->allow_end_min % 60);
    else
        snprintf(line, sizeof line, "notifications: any time");
    /* Whose it is (REQ-136): the workspace's default, or your own. */
    if (m->dnd_default)
        snprintf(line + strlen(line), sizeof line - strlen(line), " (workspace default)");
    else if (oca_model_has_default_quiet_hours(m))
        snprintf(line + strlen(line), sizeof line - strlen(line), " (your own; 'default' in Do not disturb returns to the workspace's)");
    char *h = malloc(strlen(line) + 1);
    if (h) { strcpy(h, line); rows_push(r, h, TK_YELLOW | TK_BOLD); }
    /* Read receipts (REQ-090): the workspace's, then mine. */
    snprintf(line, sizeof line, "read receipts: %s", !oca_model_receipts_on(m) ? "off for this workspace"
             : m->share_receipts ? "shared (Ctrl+K: Share my read receipts)" : "not shared (Ctrl+K: Share my read receipts)");
    h = malloc(strlen(line) + 1);
    if (h) { strcpy(h, line); rows_push(r, h, TK_DEFAULT); }

    /* Email (REQ-367): mine, and what the server and the workspace allow. */
    if (!(m->email.levels & OCW_EMAIL_PROVIDER)) snprintf(line, sizeof line, "email: not set up on this workspace");
    else {
        char now[96];
        oca_email_prefs_words(&m->email, now, sizeof now);
        snprintf(line, sizeof line, "email: %s (Ctrl+K: Email settings)%s%s", now, m->email.levels & OCW_EMAIL_WS_MENTIONS ? "" : "; no mention email in this workspace",
                 m->email.levels & OCW_EMAIL_WS_DIGEST ? "" : "; no digests in this workspace");
    }
    h = malloc(strlen(line) + 1);
    if (h) { strcpy(h, line); rows_push(r, h, TK_DEFAULT); }

    /* The addresses email comes in at: my own, and the channel's last asked about. */
    for (int k = 0; k < 2; k++) {
        const struct oca_mail_address *a = k ? &m->mail_channel : &m->mail_mine;
        if (!a->known || (k && !a->on)) continue;
        if (k) { const oca_channel *c = oca_model_channel((oca_model *)m, a->channel_id); snprintf(line, sizeof line, "email to #%.40s: %.220s", c && c->name ? c->name : "", a->address); }
        else snprintf(line, sizeof line, "forward email here: %.220s", !a->sources ? "this workspace doesn't receive email" : a->on ? a->address : "off (Ctrl+K: Forward email here)");
        h = malloc(strlen(line) + 1);
        if (h) { strcpy(h, line); rows_push(r, h, TK_DEFAULT); }
    }

    int any = 0;
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->notify_level == OCW_NOTIFY_ALL) continue;   /* default — elide */
        any = 1;
        const char *nm = c->name ? c->name : "…";
        if (c->kind == OCW_CHANNEL_KIND_DM) {
            const char *pn = oca_model_user_name(m, c->peer_id);
            snprintf(line, sizeof line, "@%s  %s", pn[0] ? pn : "dm", notify_label(c->notify_level));
        } else {
            snprintf(line, sizeof line, "#%s  %s", nm, notify_label(c->notify_level));
        }
        tk_attr col = c->notify_level == OCW_NOTIFY_NONE ? TK_BLACK | TK_BOLD : TK_DEFAULT;
        char *rw = malloc(strlen(line) + 1);
        if (rw) { strcpy(rw, line); rows_push(r, rw, col); }
    }
    if (!any) {
        const char *msg = "all channels: all";
        char *rw = malloc(strlen(msg) + 1);
        if (rw) { strcpy(rw, msg); rows_push(r, rw, TK_DEFAULT); }
    }
}

/* Build the rows for the incoming-webhook overlay (REQ-170): a header, the
 * last-minted token (shown once), then each webhook as "#id  label". */
static void build_webhooks_rows(rows_t *r, const oca_model *m, int width) {
    (void)width;
    char line[200];
    snprintf(line, sizeof line, "%zu webhook%s  (/webhook create <label>, /webhook rm <id>)",
             m->n_webhooks, m->n_webhooks == 1 ? "" : "s");
    char *h = malloc(strlen(line) + 1);
    if (h) { strcpy(h, line); rows_push(r, h, TK_YELLOW | TK_BOLD); }
    /* Surface the last-minted token (shown once) below the header. */
    if (m->webhook_token[0]) {
        snprintf(line, sizeof line, "new #%llu token: %s",
                 (unsigned long long)m->webhook_new_id, m->webhook_token);
        char *tk = malloc(strlen(line) + 1);
        if (tk) { strcpy(tk, line); rows_push(r, tk, TK_MAGENTA | TK_BOLD); }
    }
    for (size_t i = 0; i < m->n_webhooks; i++) {
        const oca_webhook_view *w = &m->webhooks[i];
        snprintf(line, sizeof line, "#%llu  %s%s", (unsigned long long)w->webhook_id,
                 w->label[0] ? w->label : "(webhook)", w->disabled ? "  (disabled)" : "");
        tk_attr col = w->disabled ? TK_BLACK | TK_BOLD : TK_DEFAULT;
        char *rw = malloc(strlen(line) + 1);
        if (rw) { strcpy(rw, line); rows_push(r, rw, col); }
    }
}

/* ---- workspace sessions (REQ-013/014) ---------------------------------------
 * The TUI holds one oca_client per signed-in workspace, all ticking every frame,
 * so a workspace the user isn't looking at still receives messages and counts
 * unread (REQ-014). Only the active one is rendered. Each session also carries
 * its own view state — focused channel, scroll, half-typed message — so
 * switching away and back doesn't discard work in progress (REQ-015).
 *
 * The cap is a fixed array rather than a grown list: a human signs into a
 * handful of workspaces, and every session costs a thread + a TLS connection. */
#define MAX_WS 8

typedef struct {
    oca_client *cl;
    char       key[288];              /* "host:port" — the store/book key */
    char       label[256];            /* what the user typed, e.g. acme.example.com */
    char       user[128];             /* the account signed in as */
    /* Per-workspace view state, saved on switch-away and restored on return. */
    char       composer[COMPOSER_CAP];
    size_t     clen;
    size_t     focus;
    int        scroll;
    uint64_t   last_focus_cid;
    int        settings_req;          /* pulled the synced bucket this session */
    uint32_t   cert_seen;             /* the certificate question last asked (cert_seq) */
} ws_session;

static ws_session g_ws[MAX_WS];
static int        g_nws = 0;          /* live sessions */
static int        g_active = 0;       /* index into g_ws */

/* The workspace label shown in the header (the active session's). */
static const char *active_label(void) {
    return (g_nws && g_active < g_nws && g_ws[g_active].label[0])
         ? g_ws[g_active].label : "-";
}

static const char *active_address(void) {
    return (g_nws && g_active < g_nws) ? g_ws[g_active].label : "";
}

/* The last invite as the daemon's web client opened with it (REQ-026): a link
 * a browser anywhere can follow, so only where the pages open directly; NULL
 * where they open through this client's tunnel, which works here alone. */
static const char *invite_link(void) {
    static char link[1200];
    link[0] = '\0';
    if (!g_nws || g_active >= g_nws || !g_ws[g_active].cl) return NULL;
    oca_client *cl = g_ws[g_active].cl;
    const oca_model *m = oca_client_model(cl);
    if (!m->invite_token[0] || m->invite_email[0] || !oca_client_pages_direct(cl)) return NULL;
    char q[160];
    snprintf(q, sizeof q, "invite=%s", m->invite_token);
    if (oca_client_open_page(cl, "app/", q, link, sizeof link) != 0) return NULL;
    return link;
}

/* The address as typed, without the spaces a paste brings along. */
static void invite_trim(const char *v, char *out, size_t cap) {
    while (*v == ' ' || *v == '\t') v++;
    size_t n = strlen(v);
    while (n && (v[n - 1] == ' ' || v[n - 1] == '\t' || v[n - 1] == '\r' || v[n - 1] == '\n')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(out, v, n);
    out[n] = '\0';
}

/* "Invite a user": the prompt's two lines of explanation. Where the workspace
 * signs people in through a provider, an address -- which provider, when the
 * workspace says -- and, where it also has password accounts, a blank for a
 * one-time token or a number for a link that many may use (REQ-026); where it
 * has password accounts only, the token or the number. Answers 1 to open the
 * prompt. */
static int invite_prompt(oca_client *cl, char *note, size_t cap, const char **note2) {
    const oca_model *im = oca_client_model(cl);
    if (!oca_model_offers_browser(im)) {
        snprintf(note, cap, "Leave it blank for a one-time invite token.");
        *note2 = "Or a number: how many may join by one shared link (0 for no limit).";
        return 1;
    }
    const char *prov = oca_model_signin_provider(im);
    snprintf(note, cap, "It must be able to sign in with %s.",
             prov[0] ? prov : "this workspace's provider");
    *note2 = oca_model_offers_local(im)
             ? "Blank for a one-time invite token; a number for a shared link that many may use."
             : "";
    return 1;
}

/* Total unread across a workspace's channels — what the switcher badges. */
static int ws_unread(const ws_session *w) {
    if (!w->cl) return 0;
    const oca_model *m = oca_client_model(w->cl);
    int n = 0;
    for (size_t i = 0; i < m->n_channels; i++) n += m->channels[i].unread;
    return n;
}

/* Index of the open session for `key`, or -1. */
static int ws_find(const char *key) {
    for (int i = 0; i < g_nws; i++)
        if (strcmp(g_ws[i].key, key) == 0) return i;
    return -1;
}

/* Compute panel columns from the terminal width + config (shared by render and
 * the mouse handler so clicks map to what's drawn). */
static void layout(int W, int *ch_w, int *mem_w, int *msg_x, int *msg_w) {
    int cw = g_cfg ? g_cfg->channels_width : 22;
    if (cw < 8) cw = 8;
    if (cw > W / 3) cw = W / 3;
    int want = g_cfg ? g_cfg->members_width : 22;
    int mode = g_cfg ? g_cfg->members_panel : 2;
    int mw = (mode == 0) ? 0 : (mode == 1) ? want : (W >= 74 ? want : 0);
    if (mw > W / 3) mw = W / 3;
    if (W - cw - mw < 24) mw = 0;             /* keep the message pane usable */
    *ch_w = cw; *mem_w = mw; *msg_x = cw; *msg_w = W - cw - mw;
}

/* A bordered, titled panel; content is drawn inside by the caller. An active
 * panel gets a bright (cyan) border, matching the lazygit/k9s idiom. */
/* Center a modal sized to `cw` content columns × `rows` content lines, fill and
 * frame it with a consistent title, and return the inner content region. Every
 * overlay uses this so padding, sizing, and the title style stay uniform, and the
 * box grows to fit its content (no truncation). */
static tk_rect modal_frame(int W, int H, int cw, int rows, const char *title) {
    int bw = cw + 6;                     /* 2-col padding inside the border */
    if (bw > W - 4) bw = W - 4;
    if (bw < 24) bw = 24;
    int bh = rows + 4;                   /* border + a blank pad top & bottom */
    if (bh > H - 2) bh = H - 2;
    if (bh < 5) bh = 5;
    int x = (W - bw) / 2, y = (H - bh) / 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    const tk_theme *th = tk_theme_active();
    for (int j = 0; j < bh; j++) tk_fill(y + j, x, x + bw, th->bg);
    tk_panel(x, y, bw, bh, title, 1);
    return (tk_rect){ x + 3, y + 2, bw - 6, bh - 4 };
}

/* The ? help overlay: a clean, centered two-column key reference. A row with a
 * NULL key is a section heading; a row with both fields NULL is a blank spacer.
 * The box is sized to its content so nothing is ever truncated. */
static void draw_help(int W, int H) {
    typedef struct { const char *key, *desc; } hrow;
    static const hrow R[] = {
        { NULL, "Basics" },
        { "Enter",      "send the typed message" },
        { "Ctrl+T",     "in a thread: also send the reply to the channel" },
        { "Tab · Esc",  "move between the panes and the composer" },
        { "Ctrl+K · :", "action menu: reach everything" },
        { "Ctrl+F",     "search messages" },
        { "Ctrl+L",     "read new messages aloud here; again to stop" },
        { "Ctrl+D",     "hold and talk: your words go in the composer" },
        { "Ctrl+G",     "free talk: each thing you say is posted; again to stop" },
        { "Ctrl+Y · Ctrl+N", "someone is calling: answer, or decline" },
        { "In a call",  "Ctrl+U mute or unmute · Ctrl+D hold to talk while muted · Ctrl+E leave" },
        { "Ctrl+W",     "switch workspace" },
        { "Ctrl+R",     "reconnect" },
        { "Ctrl+Q",     "quit" },
        { NULL, NULL },
        { NULL, "Lists   ↑/↓ move · Enter opens or acts" },
        { "Channels",   "n  new channel" },
        { "Members",    "n  new DM · Enter for message / role / remove" },
        { "New DM",     "type to find a person · Space end-to-end encrypted · Enter opens" },
        { "Encrypted",  "Ctrl+K: accept or decline, trust a new key, end or forget it" },
        { "Messages",   "t thread · r react · e edit · x delete · v spoilers · c collapse · z more · m remind · D mark a to-do" },
        { "Search",     "Ctrl+T messages · files · channels · people  ·  Ctrl+O newest · oldest · best match" },
        { NULL, NULL },
        { NULL, "Everything else" },
        { "Ctrl+K",     "notifications, invites, webhooks, profile, upload, sign out…" },
        { "Summaries",  "Summarize ▾ in the title, Ctrl+K, or Enter on a channel" },
        { "",           "↑/↓ select · Space details · Enter goes to the message" },
    };
    int n = (int)(sizeof R / sizeof R[0]);
    const tk_theme *th = tk_theme_active();

    /* Column widths, and the widest rendered row — size the box to fit them. */
    int keyw = 0, bodyw = 0;
    for (int i = 0; i < n; i++)
        if (R[i].key) { int kw = tk_str_width(R[i].key); if (kw > keyw) keyw = kw; }
    for (int i = 0; i < n; i++) {
        int w = R[i].key ? keyw + 2 + tk_str_width(R[i].desc)
              : R[i].desc ? tk_str_width(R[i].desc) : 0;
        if (w > bodyw) bodyw = w;
    }

    int bw = bodyw + 6;                       /* 2-col padding inside the border */
    if (bw > W - 4) bw = W - 4;
    int bh = n + 4;                           /* border + a blank pad top & bottom */
    if (bh > H - 2) bh = H - 2;
    int x = (W - bw) / 2, y = (H - bh) / 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    for (int j = 0; j < bh; j++) tk_fill(y + j, x, x + bw, th->bg);
    tk_panel(x, y, bw, bh, "Help  ·  Esc closes", 1);

    int cx = x + 3, xmax = x + bw - 3, ry = y + 2;
    for (int i = 0; i < n && ry < y + bh - 1; i++, ry++) {
        if (!R[i].key && !R[i].desc) continue;                 /* spacer */
        if (!R[i].key) {                                       /* section heading */
            tk_text(cx, ry, xmax, R[i].desc, th->accent2 | TK_BOLD, th->bg);
        } else {
            tk_text(cx, ry, xmax, R[i].key, th->accent | TK_BOLD, th->bg);
            tk_text(cx + keyw + 2, ry, xmax, R[i].desc, th->fg, th->bg);
        }
    }
}

/* "2026-12-15 Back on Monday": that day's local midnight in ms, `*rest` the
 * words after it; 0 when it does not start with a day. */
static uint64_t ooo_day_ms(const char *v, const char **rest) {
    int y = 0, mo = 0, d = 0, used = 0;
    if (sscanf(v, "%d-%d-%d%n", &y, &mo, &d, &used) != 3) return 0;
    if (y < 2000 || y > 2200 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    if (v[used] && v[used] != ' ') return 0;
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d; tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1 || tm.tm_mday != d) return 0;
    const char *r = v + used;
    while (*r == ' ') r++;
    *rest = r;
    return (uint64_t)t * 1000u;
}

/* The key that edits the workspace field at `i` on one's own profile: 1-9,
 * then a-k; and back. */
static int pf_key(int i) { return i < 9 ? '1' + i : 'a' + (i - 9); }
static int pf_index(uint32_t ch) {
    if (ch >= '1' && ch <= '9') return (int)(ch - '1');
    if (ch >= 'a' && ch <= 'k') return 9 + (int)(ch - 'a');
    return -1;
}

/* The /profile modal (REQ-020): a person's identity -- yours with how to change
 * it -- and the workspace's own fields with what they gave each. Drawn over the
 * presented frame like the palette/picker, so it self-presents. */
static void draw_profile(const oca_model *m, uint64_t uid, int W, int H) {
    if (!uid) uid = m->user_id;
    int self = uid == m->user_id;
    const char *me = uid ? oca_model_user_name(m, uid) : "";
    uint8_t role = OCW_ROLE_MEMBER;
    const oca_member *pm = NULL;
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == uid) { role = m->users[i].role; pm = &m->users[i]; break; }
    uint8_t pr = oca_model_presence_of(m, uid);
    int agent = oca_model_user_is_agent(m, uid);
    const char *rn = agent ? "Agent" : role == OCW_ROLE_OWNER ? "owner" : role == OCW_ROLE_ADMIN ? "admin" : "member";
    const char *pn = pr == OCW_PRESENCE_ONLINE ? "online" : pr == OCW_PRESENCE_AWAY ? "away" : "offline";
    const tk_theme *th = tk_theme_active();
    char idbuf[32];
    snprintf(idbuf, sizeof idbuf, "%llu", (unsigned long long)uid);
    struct { const char *label, *value; } R[4 + 3 + 3 + OCW_MAX_PROFILE_FIELDS];
    static char lbl[OCW_MAX_PROFILE_FIELDS][OCW_PROFILE_FIELD_LABEL_MAX + 8];
    int n = 0;
    R[n].label = "Name";     R[n++].value = me[0] ? me : "(unknown)";
    R[n].label = "User ID";  R[n++].value = idbuf;
    R[n].label = "Role";     R[n++].value = rn;
    if (!agent) { R[n].label = "Presence"; R[n++].value = pn; }   /* an agent has none */
    if (pm && pm->title[0])    { R[n].label = "Title";    R[n++].value = pm->title; }
    if (pm && pm->pronouns[0]) { R[n].label = "Pronouns"; R[n++].value = pm->pronouns; }
    if (pm && pm->pronunciation[0]) { R[n].label = "Pronunciation"; R[n++].value = pm->pronunciation; }
    if (pm && pm->phone[0])    { R[n].label = "Phone";    R[n++].value = pm->phone; }
    /* Out of office (REQ-122), while it is in force, and its message. */
    char oo[96];
    const oca_member *om = oca_model_ooo_active(m, uid, ocs_clock_wall_ms());
    if (om) {
        oca_model_ooo_label(om, oo, sizeof oo);
        R[n].label = "Away"; R[n++].value = oo;
        if (om->ooo_message[0]) { R[n].label = "Message"; R[n++].value = om->ooo_message; }
    }
    /* The workspace's fields, in its order; on your own, each with the key
     * that fills it in. A link is its address, as the reader sees it. */
    for (uint8_t k = 0; k < m->n_pfields; k++) {
        const char *v = oca_model_profile_value(m, uid, m->pfields[k].id);
        if (!self && !v[0]) continue;
        if (self) snprintf(lbl[k], sizeof lbl[k], "%c %s", pf_key(k), m->pfields[k].label);
        else      snprintf(lbl[k], sizeof lbl[k], "%s", m->pfields[k].label);
        R[n].label = lbl[k];
        R[n++].value = v[0] ? v : "-";
    }
    const char *hint = !self ? "Esc closes."
                     : m->n_pfields ? "A key above fills in that field. Name, password and out of office: the action menu (Ctrl+K)."
                                    : "Change your name, password or out of office from the action menu (Ctrl+K).";

    int labelw = 0, cw = tk_str_width(hint);
    for (int i = 0; i < n; i++) { int w = tk_str_width(R[i].label); if (w > labelw) labelw = w; }
    for (int i = 0; i < n; i++) {
        int w = labelw + 2 + tk_str_width(R[i].value);
        if (w > cw) cw = w;
    }
    tk_rect r = modal_frame(W, H, cw, n + 2, "Profile  ·  Esc closes");
    for (int i = 0; i < n; i++) {
        tk_text(r.x, r.y + i, r.x + r.w, R[i].label, th->muted, th->bg);
        tk_text(r.x + labelw + 2, r.y + i, r.x + r.w, R[i].value, th->fg | TK_BOLD, th->bg);
    }
    tk_text(r.x, r.y + n + 1, r.x + r.w, hint, th->faint, th->bg);
    tk_term_present();
}

/* ---- composer autocomplete (commands, channels, @users, :emoji:) ----------- */

/* ac_cand is oca_completion from the core; keep the short local spelling. */
typedef oca_completion ac_cand;



/* The emoji catalogue and the completion rules live in the core
 * (libs/ocapp/src/oca/complete.[ch]) so the TUI and the Win32 GUI complete a token
 * identically — same shortcodes, same match order (ARCH-74). */

/* ---- action menus (menu-driven; ARCH-83) ---------------------------------- *
 * A discoverable tk_list-in-a-modal that replaces cryptic nav keys and slash
 * commands. One generic menu holds {label,id} items; the SELECT handler
 * dispatches on the ACT_* id. Enter on a selected message/member opens it. */
enum { ACT_THREAD = 1, ACT_REACT, ACT_EDIT, ACT_DELETE, ACT_REACTORS, ACT_DOWNLOAD, ACT_EXPORT, ACT_UNREAD,
       ACT_DM, ACT_ROLE_ADMIN, ACT_ROLE_MEMBER, ACT_REMOVE,
       /* channel menu */
       ACT_OPEN, ACT_JOIN, ACT_NOTIFY_ALL, ACT_NOTIFY_MENTIONS, ACT_NOTIFY_NONE, ACT_WEBHOOK_CREATE,
       ACT_FOLLOW_THREADS,
       /* global action launcher (Ctrl-K) — replaces the remaining slash commands */
       ACT_NEWCHAN, ACT_NEWDM, ACT_SEARCH, ACT_NICK, ACT_AWAY, ACT_ONLINE, ACT_DND, ACT_PASSWD, ACT_RECEIPTS, ACT_EMAIL, ACT_MAILBOX, ACT_CHANMAIL, ACT_EMAILTO,
       ACT_PREFS, ACT_WEBHOOKS, ACT_LEAVE, ACT_DM_ADD, ACT_DM_ADD_MORE, ACT_DM_ADD_FULL, ACT_DM_ADD_NOW, ACT_CLOSE_CONV, ACT_DMCONV_PROPOSE, ACT_DMCONV_AGREE, ACT_DMCONV_DECLINE,
       ACT_DMCONV_WITHDRAW, ACT_INVITE, ACT_PROFILE, ACT_UPLOAD,
       ACT_STORAGE, ACT_AUDIT, ACT_ALERTS, ACT_WORKSPACES, ACT_HELP, ACT_LOGOUT, ACT_SECURITY,
       /* summaries (REQ-310): ask, pick the span, or go back to the open one */
       ACT_SUMMARIZE, ACT_SUM_UNREAD, ACT_SUM_TODAY, ACT_SUM_WEEK, ACT_SUM_DAILY, ACT_SUM_RANGE, ACT_SUM_BACK,
       ACT_SUM_THREAD,   /* the open thread (REQ-310) */
       /* encrypted DMs (PRIVATE-DM.md): an invitation, and the one in focus */
       ACT_PDM_ACCEPT, ACT_PDM_DECLINE, ACT_PDM_TRUST, ACT_PDM_CLOSE, ACT_PDM_FORGET,
       /* polls (REQ-225): who voted, and an option pressed */
       ACT_VOTERS, ACT_POLL_CLOSE, ACT_VOTE0, ACT_VOTE_LAST = ACT_VOTE0 + OCW_POLL_MAX_OPTIONS - 1,
       /* the read-aloud voices (REQ-292): before the summaries' notices, whose
        * ids run on from ACT_SUM_NOTICE0 without an end */
       ACT_VOICES, ACT_VOICE0, ACT_VOICE_LAST = ACT_VOICE0 + OCA_VOICE_MAX - 1,
       /* summaries made while you were away: the list, then one of them */
       ACT_SPOILERS,
       /* a long message folded away, and opened */
       ACT_COLLAPSE, ACT_EXPAND,
       ACT_SUM_NOTICES,
       /* deactivate one's own account (REQ-033), behind a y/N */
       ACT_DEACTIVATE,
       /* typed emoticons become emoji (compose.emoticons) */
       ACT_EMOTICONS,
       /* open a conversation at a date, typed; or the open thread's replies */
       ACT_JUMP_DATE, ACT_JUMP_DATE_THREAD,
       /* move a message to another channel (REQ-053) */
       ACT_MOVE,
       /* the message's body as stored, unrendered */
       ACT_SOURCE,
       /* an edited message's earlier versions (REQ-051) */
       ACT_VERSIONS,
       /* a person's own colour for a channel: the menu, then a colour (0 none) */
       ACT_COLOR, ACT_COLOR0, ACT_COLOR_LAST = ACT_COLOR0 + OCA_CHAN_COLOR_COUNT,
       /* a conversation muted for a set time (REQ-137): the menu, its choices,
        * and Unmute */
       ACT_MUTE, ACT_MUTE_30, ACT_MUTE_60, ACT_MUTE_120, ACT_MUTE_TOMORROW, ACT_MUTE_FOREVER, ACT_UNMUTE,
       /* a reminder on a message, which saves it (REQ-283): the choices, as
        * the desktop client's reminder menu has them, and a time typed */
       ACT_REMIND, ACT_REMIND_20M, ACT_REMIND_1H, ACT_REMIND_TOMORROW, ACT_REMIND_MONDAY,
       ACT_REMIND_AT, ACT_REMIND_CLEAR,
       /* blocks and DM privacy: block or unblock a person, who may start a DM
        * with me, my blocked people (each an Unblock), and an admin's list */
       ACT_BLOCK, ACT_UNBLOCK, ACT_DMPRIV, ACT_BLOCKED, ACT_BLOCKS_ADMIN, ACT_CALLS, ACT_CALL_START, ACT_CALL_JOIN, ACT_CALL_LEAVE, ACT_CALL_MUTE, ACT_CALL_CAPTIONS, ACT_CALL_GO,
       ACT_CALL_WHO0, ACT_CALL_WHO_LAST = ACT_CALL_WHO0 + 30, ACT_LISTEN, ACT_FREETALK, ACT_BOOKMARKS,
       ACT_UNBLOCK0, ACT_UNBLOCK_LAST = ACT_UNBLOCK0 + 27,
       /* a member's profile, the workspace's own fields with it */
       ACT_PROFILE_OF,
       /* out of office (REQ-122): set or clear */
       ACT_OOO,
       /* a to-do list: mark a task, add one, or (its author) rename it */
       ACT_TODO_MARK, ACT_TODO_ADD, ACT_TODO_RENAME,
       /* agents (docs/details/MCP.md §6): a new one; one's tokens, a new token,
        * into the open channel, removed; a scope ticked, the scopes done; a
        * token revoked */
       ACT_AGT_NEW, ACT_AGT_TOKENS, ACT_AGT_MINT, ACT_AGT_ADDHERE, ACT_AGT_REMOVE, ACT_AGT_PROFILE,
       ACT_SCOPE_DONE, ACT_SCOPE0, ACT_SCOPE_LAST = ACT_SCOPE0 + OCW_SCOPES_MAX - 1,
       ACT_ATOK0, ACT_ATOK_LAST = ACT_ATOK0 + 23,
       /* AI clients (AUTH.md §8.13): approve by code; the lifetime chosen and
        * the decision; one's own and, for an owner or admin, everyone's, each
        * revoked by Enter */
       ACT_CONN_APPROVE, ACT_CONN_MINE, ACT_CONN_ALL, ACT_CONN_LIFE30, ACT_CONN_LIFE90, ACT_CONN_LIFE365,
       ACT_CONN_LIFE0, ACT_CONN_DECLINE, ACT_CONN0, ACT_CONN_LAST = ACT_CONN0 + 23,
       /* channels not visited in a while: the list, all of them left or
        * muted, or one left */
       ACT_TIDY, ACT_TIDY_LEAVE_ALL, ACT_TIDY_MUTE_ALL, ACT_TIDY0, ACT_TIDY_LAST = ACT_TIDY0 + 23,
       /* apps (docs/details/APPS.md §9): the list, one chosen; a package
        * uploaded; an upload approved or declined; an install ended (asked
        * twice), its runtime switched; the delegate keys, one added or removed */
       ACT_APPS, ACT_APP0, ACT_APP_LAST = ACT_APP0 + 23, ACT_APP_UPLOAD, ACT_APP_APPROVE, ACT_APP_DECLINE,
       ACT_APP_UNINSTALL, ACT_APP_UNINSTALL_YES, ACT_APP_RUNTIME, ACT_APP_KEYS, ACT_APP_KEY_ADD,
       ACT_APPKEY0, ACT_APPKEY_LAST = ACT_APPKEY0 + 23, ACT_APP_CODE, ACT_APP_CODE_APPROVE, ACT_APP_CODE_DECLINE,
       /* apps' shortcuts (APPS.md §6): the model's app_cmds[i] is ACT_APPSC0 + i */
       ACT_APPSC0, ACT_APPSC_LAST = ACT_APPSC0 + OCW_APP_COMMANDS_MAX - 1,
       /* apps' blocks (APPS.md §7.2): a choice of the blocks acted on, an
        * option of a menu, a view's line (nothing to do), its Submit and
        * Cancel, a button's confirmation; an app's Home tab opened */
       ACT_BK0, ACT_BK_LAST = ACT_BK0 + 47, ACT_BKOPT0, ACT_BKOPT_LAST = ACT_BKOPT0 + 47,
       ACT_BK_TEXT, ACT_BK_SUBMIT, ACT_BK_CANCEL, ACT_BK_CONFIRM, ACT_APP_HOME,
       /* in-workspace apps' services (APPS.md §10, §11): a secret set, the
        * inbound webhook address made anew; the accounts connected to apps,
        * one's own or everyone's, and one ended */
       ACT_APP_SECRET, ACT_APP_HOOK, ACT_APP_CLIENT_SECRET, ACT_LINKS_MINE, ACT_LINKS_ALL, ACT_LINK0, ACT_LINK_LAST = ACT_LINK0 + 23,
       ACT_SUM_NOTICE0 };
typedef struct { const char *label; int id; } menuitem;
static menuitem g_menu[1 + OCW_SCOPES_MAX + 8 > 112 ? 1 + OCW_SCOPES_MAX + 8 : 112];   /* a view: its lines and choices */
/* The labels of apps' shortcuts in a menu: "New update (Standup)". */
static char g_appsc_labels[OCW_APP_COMMANDS_MAX][120];
static int      g_nmenu;
/* Add the shortcuts of `kind` the model holds for `cid` to the launcher's
 * `out` (`cap` of them) or, with `out` NULL, to the action menu: how many. */
static int appsc_items(const oca_model *m, uint64_t cid, uint8_t kind, tk_pal_item *out, int cap) {
    int n = 0;
    if (!m->app_cmds_have || m->app_cmds_channel != cid) return 0;
    for (size_t i = 0; i < m->n_app_cmds && i < OCW_APP_COMMANDS_MAX && n < cap; i++) {
        if (m->app_cmds[i].kind != kind) continue;
        snprintf(g_appsc_labels[i], sizeof g_appsc_labels[i], "%.60s (%.40s)", m->app_cmds[i].name, m->app_cmds[i].app_name);
        if (out) out[n] = (tk_pal_item){ "Apps", g_appsc_labels[i], m->app_cmds[i].description, NULL, ACT_APPSC0 + (int)i };
        else if (g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0])) g_menu[g_nmenu++] = (menuitem){ g_appsc_labels[i], ACT_APPSC0 + (int)i };
        n++;
    }
    return n;
}

/* ---- apps' blocks, acted on (docs/details/APPS.md §7.2) ----------------------------
 * A message's blocks offer their choices in its menu; an app's modal or Home
 * tab is a menu of its own: its lines to read, its choices, then Submit and
 * Cancel. A choice is pressed, toggled, picked from its options, or typed at
 * a prompt; in a modal's input it is kept for Submit, elsewhere sent at once. */
#define BK_MAX 48
#define BK_VIEW_BIT (1ull << 63)
#define MENU_CAP ((int)(sizeof g_menu / sizeof g_menu[0]))
static struct { uint64_t owner, cid, mid, view, home_bot; } g_bk;
static oct_bk_doc  g_bk_doc;  static int g_bk_doc_ok;
static oct_bk_view g_bk_view; static int g_bk_view_ok;
static ocui_bk_choice g_bk_ch[BK_MAX];
static int  g_bk_n, g_bk_k = -1;
static char g_bk_lines[40][160], g_bk_opts[BK_MAX][160];
static char g_bk_title[128], g_bk_sub_title[128], g_bk_prompt[300], g_bk_submit[64], g_bk_close[64];
static char g_bk_ok[64], g_bk_deny[64];
static uint32_t g_bk_seen;
static uint64_t g_bk_modal_top, g_bk_modal_ids[OCA_MODALS_MAX];
static size_t   g_bk_n_modal_ids;

static void bk_free(void) {
    if (g_bk_doc_ok) oct_blocks_free(&g_bk_doc);
    if (g_bk_view_ok) oct_blocks_view_free(&g_bk_view);
    g_bk_doc_ok = g_bk_view_ok = 0;
}

static const oca_appview *bk_appview(const oca_model *m, uint64_t view) {
    for (size_t i = 0; m && i < m->n_modals; i++) if (m->modals[i].id == view) return &m->modals[i];
    for (size_t i = 0; m && i < m->n_homes; i++) if (m->homes[i].id == view) return &m->homes[i];
    return NULL;
}

/* g_bk's blocks, read again from the model. */
static const oct_bk_doc *bk_doc(const oca_model *m) {
    bk_free();
    char err[160];
    if (g_bk.view) {
        const oca_appview *av = bk_appview(m, g_bk.view);
        if (!av || !av->json) return NULL;
        g_bk_view_ok = oct_blocks_view_parse(av->json, strlen(av->json), 0, &g_bk_view, err, sizeof err) == 0;
        return g_bk_view_ok ? &g_bk_view.doc : NULL;
    }
    const oca_channel *c = oca_model_channel((oca_model *)m, g_bk.cid);
    const oca_msg *msg = NULL;
    for (size_t k = 0; c && k < c->n_msgs && !msg; k++) if (c->msgs[k].message_id == g_bk.mid) msg = &c->msgs[k];
    for (size_t k = 0; !msg && k < m->n_thread_msgs; k++) if (m->thread_msgs[k].message_id == g_bk.mid) msg = &m->thread_msgs[k];
    if (!msg || !msg->blocks || msg->deleted) return NULL;
    g_bk_doc_ok = oct_blocks_parse(msg->blocks, strlen(msg->blocks), OCT_BK_SURFACE_MESSAGE, 0, &g_bk_doc, err, sizeof err) == 0;
    return g_bk_doc_ok ? &g_bk_doc : NULL;
}

static const oct_bk_el *bk_el(const oct_bk_doc *d, size_t block, int el) {
    return oct_blocks_el_at(d, block, el, NULL);
}

static void bk_add_choices(const oct_bk_doc *d, uint64_t me) {
    g_bk_n = d ? ocui_blocks_choices(d, ocui_blocks_value, &g_bk.owner, me, g_bk_ch, BK_MAX) : 0;
    for (int k = 0; k < g_bk_n && g_nmenu < MENU_CAP; k++) g_menu[g_nmenu++] = (menuitem){ g_bk_ch[k].label, ACT_BK0 + k };
}

/* Message `mid`'s choices, added to its menu. */
static void bk_message_items(const oca_model *m, uint64_t cid, uint64_t mid) {
    g_bk.owner = mid; g_bk.cid = cid; g_bk.mid = mid; g_bk.view = 0;
    bk_add_choices(bk_doc(m), m->user_id);
}

/* View `view` as a menu: its lines, its choices, then Submit and Cancel (a
 * Home tab: Close). Its title, or NULL when it is not here. */
static const char *bk_view_menu(const oca_model *m, uint64_t view) {
    g_bk.view = view; g_bk.owner = view | BK_VIEW_BIT; g_bk.cid = g_bk.mid = 0;
    const oca_appview *av = bk_appview(m, view);
    const oct_bk_doc *d = bk_doc(m);
    if (!av || !d) return NULL;
    g_nmenu = 0;
    int nl = ocui_blocks_view_lines(&g_bk_view, av->errors, g_bk_lines, 40);
    for (int i = 0; i < nl && g_nmenu < MENU_CAP - 2; i++) g_menu[g_nmenu++] = (menuitem){ g_bk_lines[i], ACT_BK_TEXT };
    bk_add_choices(d, m->user_id);
    if (g_nmenu > MENU_CAP - 2) g_nmenu = MENU_CAP - 2;
    int home = g_bk_view.type == OCT_BK_VIEW_HOME, inputs = ocui_blocks_has_input(d);
    if (!home && (g_bk_view.submit || inputs)) {
        snprintf(g_bk_submit, sizeof g_bk_submit, "%s", g_bk_view.submit ? g_bk_view.submit : "Submit");
        g_menu[g_nmenu++] = (menuitem){ g_bk_submit, ACT_BK_SUBMIT };
    }
    snprintf(g_bk_close, sizeof g_bk_close, "%s", home ? "Close" : g_bk_view.close ? g_bk_view.close : "Cancel");
    g_menu[g_nmenu++] = (menuitem){ g_bk_close, ACT_BK_CANCEL };
    if (home) snprintf(g_bk_title, sizeof g_bk_title, "%s: Home", av->app_name[0] ? av->app_name : "App");
    else snprintf(g_bk_title, sizeof g_bk_title, "%s", g_bk_view.title ? g_bk_view.title : av->app_name);
    return g_bk_title;
}

static void bk_send(oca_client *cl, size_t block, int el, const char *value) {
    (void)oca_client_app_action(cl, g_bk.cid, g_bk.mid, g_bk.view, (unsigned)block, el, value ? value : "");
}

/* A value taken: kept; and sent at once unless a modal's input holds it. */
static void bk_took(oca_client *cl, const oct_bk_doc *d, size_t block, int el, const char *value) {
    ocui_blocks_value_set(g_bk.owner, block, el, value);
    const oct_bk_block *h = NULL;
    if (!oct_blocks_el_at(d, block, el, &h) || h->type != OCT_BK_INPUT || h->dispatch_action) bk_send(cl, block, el, value);
}

/* Choice `k` taken: 0 done; 1 its options are the menu (g_bk_sub_title); 2 a
 * prompt asks for it (g_bk_prompt); 3 its confirmation is the menu. */
static int bk_take(oca_client *cl, int k) {
    const oct_bk_doc *d = bk_doc(oca_client_model(cl));
    if (!d || k < 0 || k >= g_bk_n) return 0;
    const ocui_bk_choice c = g_bk_ch[k];
    const oct_bk_el *e = bk_el(d, c.block, c.el);
    if (!e) return 0;
    g_bk_k = k;
    const char *cur = ocui_blocks_value(&g_bk.owner, c.block, c.el);
    switch (c.kind) {
    case OCUI_BK_PRESS: case OCUI_BK_LINK: {
        if (e->type == OCT_EL_BUTTON && e->confirm) {
            g_nmenu = 0;
            snprintf(g_bk_ok, sizeof g_bk_ok, "%s", e->confirm->confirm ? e->confirm->confirm : "Confirm");
            snprintf(g_bk_deny, sizeof g_bk_deny, "%s", e->confirm->deny ? e->confirm->deny : "Cancel");
            if (e->confirm->text) {
                snprintf(g_bk_lines[0], sizeof g_bk_lines[0], "%s", e->confirm->text);
                g_menu[g_nmenu++] = (menuitem){ g_bk_lines[0], ACT_BK_TEXT };
            }
            g_menu[g_nmenu++] = (menuitem){ g_bk_ok, ACT_BK_CONFIRM };
            g_menu[g_nmenu++] = (menuitem){ g_bk_deny, ACT_BK_CANCEL };
            snprintf(g_bk_sub_title, sizeof g_bk_sub_title, "%s", e->confirm->title ? e->confirm->title : "Are you sure?");
            return 3;
        }
        const char *v = "";
        if ((e->type == OCT_EL_OVERFLOW || e->type == OCT_EL_FEEDBACK_BUTTONS) && c.opt >= 0 && (size_t)c.opt < e->n_opts) {
            v = e->opts[c.opt].value ? e->opts[c.opt].value : "";
            if (e->opts[c.opt].url) ocui_browser_open(e->opts[c.opt].url);
        }
        if (c.kind == OCUI_BK_LINK && e->url) ocui_browser_open(e->url);
        bk_send(cl, c.block, c.el, v);
        return 0;
    }
    case OCUI_BK_PICK: {
        int n = ocui_blocks_options(e, cur, g_bk_opts, BK_MAX);
        g_nmenu = 0;
        for (int i = 0; i < n && g_nmenu < MENU_CAP; i++) g_menu[g_nmenu++] = (menuitem){ g_bk_opts[i], ACT_BKOPT0 + i };
        snprintf(g_bk_sub_title, sizeof g_bk_sub_title, "%.120s", c.label);
        return 1;
    }
    case OCUI_BK_TOGGLE: case OCUI_BK_CHOOSE: {
        char *v = oct_blocks_toggle(e, cur, c.opt);
        if (v) bk_took(cl, d, c.block, c.el, v);
        free(v);
        return 0;
    }
    default: {
        if (e->type == OCT_EL_EXTERNAL_SELECT && !e->n_opts) {
            if (e->min_length) snprintf(g_bk_prompt, sizeof g_bk_prompt, "Search (at least %u character%s)", e->min_length,
                                        e->min_length == 1 ? "" : "s");
            else snprintf(g_bk_prompt, sizeof g_bk_prompt, "Search");
            return 2;
        }
        int pick = e->type == OCT_EL_USERS_SELECT || e->type == OCT_EL_CONVERSATIONS_SELECT || e->type == OCT_EL_CHANNELS_SELECT;
        snprintf(g_bk_prompt, sizeof g_bk_prompt, "%s%s", oct_blocks_prompt(e), pick && e->multi ? ", separated by commas" : "");
        return 2;
    }
    }
}

/* An external select's options, from its app (APPS.md §7.4): asked for what
 * was typed, the request's number while its answer has not come; then held
 * while the menu shows them. */
static uint32_t  g_bk_opt_req;
static oct_bk_el g_bk_ext;
static int       g_bk_ext_have;

static void bk_ext_drop(void) {
    if (g_bk_ext_have) oct_blocks_el_free(&g_bk_ext);
    g_bk_ext_have = 0;
}

/* The external select's search sent: 0, or -1 with why. */
static int bk_search(oca_client *cl, const oct_bk_el *e, size_t block, int el, const char *in, char *why, size_t cap) {
    if (strlen(in) < e->min_length) {
        snprintf(why, cap, "type at least %u character%s", e->min_length, e->min_length == 1 ? "" : "s");
        return -1;
    }
    uint32_t req = oca_client_app_options(cl, g_bk.cid, g_bk.mid, g_bk.view, (unsigned)block, el, in);
    if (!req) { snprintf(why, cap, "that cannot be searched for"); return -1; }
    g_bk_opt_req = req;
    return 0;
}

/* The answer to the search, come: 1 with its options as the menu
 * (g_bk_sub_title); else 0, with why none on the status line. */
static int bk_options_came(oca_client *cl) {
    oca_model *m = (oca_model *)oca_client_model(cl);
    char *json = NULL, why[200];
    if (!g_bk_opt_req || !m || !oca_model_take_app_options(m, g_bk_opt_req, &json, why, sizeof why)) return 0;
    g_bk_opt_req = 0;
    bk_ext_drop();
    const oct_bk_doc *d = bk_doc(m);
    const oct_bk_el *e = d && g_bk_k >= 0 && g_bk_k < g_bk_n ? bk_el(d, g_bk_ch[g_bk_k].block, g_bk_ch[g_bk_k].el) : NULL;
    char err[160];
    if (!e || !json || oct_blocks_options_parse(json, strlen(json), 0, &g_bk_ext, err, sizeof err) != 0) {
        free(json);
        if (e && why[0]) snprintf(g_closed_note, sizeof g_closed_note, "%.150s", why);
        return 0;
    }
    free(json);
    g_bk_ext_have = 1;
    if (!g_bk_ext.n_opts) {
        bk_ext_drop();
        snprintf(g_closed_note, sizeof g_closed_note, "Nothing matches that.");
        return 0;
    }
    g_bk_ext.multi = e->multi;
    int n = ocui_blocks_options(&g_bk_ext, ocui_blocks_value(&g_bk.owner, g_bk_ch[g_bk_k].block, g_bk_ch[g_bk_k].el), g_bk_opts, BK_MAX);
    g_nmenu = 0;
    for (int i = 0; i < n && g_nmenu < MENU_CAP; i++) g_menu[g_nmenu++] = (menuitem){ g_bk_opts[i], ACT_BKOPT0 + i };
    snprintf(g_bk_sub_title, sizeof g_bk_sub_title, "%.120s", g_bk_ch[g_bk_k].label);
    return 1;
}

/* Option `i` of the choice whose options are the menu. */
static void bk_option(oca_client *cl, int i) {
    const oct_bk_doc *d = bk_doc(oca_client_model(cl));
    if (!d || g_bk_k < 0 || g_bk_k >= g_bk_n) { bk_ext_drop(); return; }
    const ocui_bk_choice c = g_bk_ch[g_bk_k];
    const oct_bk_el *e = bk_el(d, c.block, c.el);
    if (!e) { bk_ext_drop(); return; }
    char *v = oct_blocks_toggle(g_bk_ext_have ? &g_bk_ext : e, ocui_blocks_value(&g_bk.owner, c.block, c.el), i);
    bk_ext_drop();
    if (v) bk_took(cl, d, c.block, c.el, v);
    free(v);
}

/* The button that asked first, confirmed. */
static void bk_confirmed(oca_client *cl) {
    if (g_bk_k < 0 || g_bk_k >= g_bk_n) return;
    const oct_bk_doc *d = bk_doc(oca_client_model(cl));
    const oct_bk_el *e = bk_el(d, g_bk_ch[g_bk_k].block, g_bk_ch[g_bk_k].el);
    if (!e) return;
    if (e->url) ocui_browser_open(e->url);
    bk_send(cl, g_bk_ch[g_bk_k].block, g_bk_ch[g_bk_k].el, "");
}

/* The prompt's answer `in`: 0 taken, or -1 with why in `why`. */
static int bk_answer(oca_client *cl, const char *in, char *why, size_t cap) {
    const oca_model *m = oca_client_model(cl);
    const oct_bk_doc *d = bk_doc(m);
    if (!d || g_bk_k < 0 || g_bk_k >= g_bk_n) { snprintf(why, cap, "it is no longer there"); return -1; }
    const ocui_bk_choice c = g_bk_ch[g_bk_k];
    const oct_bk_el *e = bk_el(d, c.block, c.el);
    if (!e) { snprintf(why, cap, "it is no longer there"); return -1; }
    if (e->type == OCT_EL_EXTERNAL_SELECT && !e->n_opts) return bk_search(cl, e, c.block, c.el, in, why, cap);
    static char out[4096];
    int pick = e->type == OCT_EL_USERS_SELECT || e->type == OCT_EL_CONVERSATIONS_SELECT || e->type == OCT_EL_CHANNELS_SELECT;
    int rc = pick ? oca_views_pick(m, e->type, e->multi, in, out, sizeof out, why, cap)
                  : oct_blocks_answer(e, in, ocs_utc_offset_min(), out, sizeof out, why, cap);
    if (rc != 0) return -1;
    bk_took(cl, d, c.block, c.el, out);
    return 0;
}

/* The view's Submit, with its inputs' values; or its Cancel (`closed`). */
static void bk_submit(oca_client *cl, int closed) {
    if (!g_bk.view) return;
    const oca_model *m = oca_client_model(cl);
    const oca_appview *av = bk_appview(m, g_bk.view);
    if (av && g_bk_view.type == OCT_BK_VIEW_HOME) { g_bk.home_bot = 0; return; }   /* a Home tab: put away */
    const oct_bk_doc *d = bk_doc(m);
    char *acc = NULL;
    for (size_t b = 0; !closed && d && b < d->n; b++) {
        /* each input's element: a block's own, or one inside a layout, by its count there */
        size_t all = d->b[b].n_kids ? oct_blocks_n_els(&d->b[b]) : 1;
        for (size_t k = 0; k < all; k++) {
            const oct_bk_block *h = NULL;
            const oct_bk_el *e = oct_blocks_el_at(d, b, (int)k, &h);
            if (!e || h->type != OCT_BK_INPUT || e != &h->els[0]) continue;
            const char *v = ocui_blocks_value(&g_bk.owner, b, (int)k);
            char init[2048] = "";
            if (!v) {
                size_t at = 0;
                for (size_t i = 0; i < e->n_initial && at < sizeof init - 1; i++)
                    at += (size_t)snprintf(init + at, sizeof init - at, "%s%s", i ? "\n" : "", e->initial[i]);
                v = init;
            }
            if (v[0]) (void)oca_views_value_add(&acc, (unsigned)b, (int)k, v);
        }
    }
    (void)oca_client_view_submit(cl, g_bk.view, closed, acc ? acc : "");
    free(acc);
}

/* The views as the model holds them, each time they change: values of the
 * modals gone dropped; the modal on top, new, to show (its id), or the one
 * shown, changed (it again), or none left (0); `home` the Home tab asked for,
 * come. Returns 1 when there is something to show or put away. */
static int bk_views_changed(const oca_model *m, uint64_t *show, int *gone, uint64_t *home) {
    *show = 0; *gone = 0; *home = 0;
    if (m->views_seq == g_bk_seen) return 0;
    g_bk_seen = m->views_seq;
    for (size_t i = 0; i < g_bk_n_modal_ids; i++) {
        int kept = 0;
        for (size_t k = 0; k < m->n_modals; k++) kept |= m->modals[k].id == g_bk_modal_ids[i];
        if (!kept) ocui_blocks_values_drop(g_bk_modal_ids[i] | BK_VIEW_BIT);
    }
    g_bk_n_modal_ids = m->n_modals;
    for (size_t k = 0; k < m->n_modals; k++) g_bk_modal_ids[k] = m->modals[k].id;
    const oca_appview *top = oca_model_modal(m);
    if (top) *show = top->id;
    else if (g_bk_modal_top) *gone = 1;
    g_bk_modal_top = top ? top->id : 0;
    const oca_appview *h = g_bk.home_bot ? oca_model_home(m, g_bk.home_bot) : NULL;
    if (h && !top) *home = h->id;
    return 1;
}

/* The selected message holds a video message the daemon will export (ARCH-135):
 * its menu offers Save compatible copy beside Download. Set before menu_build_msg. */
static int g_menu_can_export;
static int  menu_count(void *ud) { (void)ud; return g_nmenu; }
static void menu_text(int i, void *ud, char *buf, size_t cap, tk_attr *fg) {
    (void)ud; *fg = TK_DEFAULT; snprintf(buf, cap, "%s", g_menu[i].label);
}
/* A poll's options as menu items (REQ-225): "Vote: Tacos", or "Take back
 * your vote: Tacos" when it is yours. The labels live here, not in the
 * model, which may move while the menu is open. */
static char g_vote_labels[OCW_POLL_MAX_OPTIONS][OCW_POLL_OPTION_MAX + 32];
/* `block`: 0 no Block item (my own message, or the workspace's), 1 Block the
 * author, 2 Unblock them. */
static void menu_build_msg(int own, int may_edit, int may_del, int deleted, int has_attach, const oca_poll_view *poll, int spoilers, int collapsed, int block, int reminded) {
    g_nmenu = 0;
    if (block) g_menu[g_nmenu++] = (menuitem){ block == 2 ? "Unblock the author" : "Block the author",
                                               block == 2 ? ACT_UNBLOCK : ACT_BLOCK };
    if (!deleted) g_menu[g_nmenu++] = (menuitem){ collapsed ? "Expand" : "Collapse", collapsed ? ACT_EXPAND : ACT_COLLAPSE };
    if (spoilers && !deleted)
        g_menu[g_nmenu++] = (menuitem){ spoilers > 1 ? "Hide spoilers" : "Show spoilers", ACT_SPOILERS };
    if (!deleted) g_menu[g_nmenu++] = (menuitem){ "Reply in thread", ACT_THREAD };
    if (!deleted) g_menu[g_nmenu++] = (menuitem){ "Add reaction",    ACT_REACT };
    if (poll && !deleted && !(poll->close_at_ms && ocs_clock_wall_ms() >= poll->close_at_ms))
        for (uint8_t k = 0; k < poll->n_options; k++) {
            snprintf(g_vote_labels[k], sizeof g_vote_labels[k], "%s%s",
                     ((poll->mine >> k) & 1) ? "Take back your vote: " : "Vote: ", poll->labels[k]);
            g_menu[g_nmenu++] = (menuitem){ g_vote_labels[k], ACT_VOTE0 + k };
        }
    if (poll && !(poll->flags & OCW_POLL_ANONYMOUS))
        g_menu[g_nmenu++] = (menuitem){ "Who voted", ACT_VOTERS };
    if (poll && own && !(poll->close_at_ms && ocs_clock_wall_ms() >= poll->close_at_ms))
        g_menu[g_nmenu++] = (menuitem){ "Close poll now", ACT_POLL_CLOSE };
    if (has_attach) g_menu[g_nmenu++] = (menuitem){ "Download file", ACT_DOWNLOAD };
    if (has_attach && g_menu_can_export) g_menu[g_nmenu++] = (menuitem){ "Save compatible copy", ACT_EXPORT };
    if (may_edit) g_menu[g_nmenu++] = (menuitem){ "Edit",            ACT_EDIT };
    if (may_del)  g_menu[g_nmenu++] = (menuitem){ "Delete",          ACT_DELETE };
    g_menu[g_nmenu++] = (menuitem){ "Who reacted", ACT_REACTORS };
    g_menu[g_nmenu++] = (menuitem){ "Mark unread from here", ACT_UNREAD };
    if (!deleted && g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
        g_menu[g_nmenu++] = (menuitem){ reminded ? "Reminder (change or clear)..." : "Remind me...", ACT_REMIND };
}

/* "Remind me..." (REQ-283): in 20 minutes, in 1 hour, tomorrow at 9:00, next
 * Monday at 9:00, or a time typed, and Clear when one is set -- the desktop
 * client's reminder menu, item for item. */
static void menu_build_remind(int reminded) {
    g_nmenu = 0;
    g_menu[g_nmenu++] = (menuitem){ "In 20 minutes",       ACT_REMIND_20M };
    g_menu[g_nmenu++] = (menuitem){ "In 1 hour",           ACT_REMIND_1H };
    g_menu[g_nmenu++] = (menuitem){ "Tomorrow at 9:00",    ACT_REMIND_TOMORROW };
    g_menu[g_nmenu++] = (menuitem){ "Next Monday at 9:00", ACT_REMIND_MONDAY };
    g_menu[g_nmenu++] = (menuitem){ "At a time...",        ACT_REMIND_AT };
    if (reminded) g_menu[g_nmenu++] = (menuitem){ "Clear reminder", ACT_REMIND_CLEAR };
}

/* `days` from today at `hh`:`mm`, local time, in ms; 0 when it cannot be had. */
static uint64_t tui_local_at(int days, int hh, int mm) {
    time_t now = ocs_clock_wall_s();
    struct tm q;
    if (!ocs_localtime_r(&now, &q)) return 0;
    q.tm_mday += days; q.tm_hour = hh; q.tm_min = mm; q.tm_sec = 0; q.tm_isdst = -1;
    time_t r = mktime(&q);
    return r == (time_t)-1 ? 0 : (uint64_t)r * 1000u;
}

/* Set message `mid`'s reminder to `at` (0 clears it) and say so on the status
 * line, in the reader's words. */
static void tui_remind_set(oca_client *cl, uint64_t mid, uint64_t at) {
    oca_client_set_reminder(cl, mid, at);
    if (at) {
        time_t ts = (time_t)(at / 1000); struct tm tv; char w[40] = "then";
        if (ocs_localtime_r(&ts, &tv)) strftime(w, sizeof w, "%a %d %b at %H:%M", &tv);
        snprintf(g_closed_note, sizeof g_closed_note, "Saved. You'll be reminded %s.", w);
    } else snprintf(g_closed_note, sizeof g_closed_note, "Reminder cleared. The message stays saved.");
}

/* The next Monday at 9:00: a week on when today is Monday. */
static uint64_t tui_next_monday_9(void) {
    time_t now = ocs_clock_wall_s();
    struct tm t;
    int wd = ocs_localtime_r(&now, &t) ? t.tm_wday : 1;
    int ahead = (8 - wd) % 7;                    /* Monday is 1 */
    if (ahead == 0) ahead = 7;
    return tui_local_at(ahead, 9, 0);
}

/* A reminder typed (REQ-283): "20m", "1h", "tomorrow" (09:00), "monday" (the
 * next, 09:00), "14:30" (today, or tomorrow once past), "2026-05-03 14:30", or
 * "clear" (returns 1, *at 0).
 * The moment in ms into *at; 0 when it is none of them. */
static int tui_parse_remind(const char *s, uint64_t *at) {
    time_t now = ocs_clock_wall_s();
    struct tm t;
    int n, y, mo, d, hh, mm;
    char unit = 0;
    *at = 0;
    while (*s == ' ') s++;
    if (!strncmp(s, "clear", 5)) return 1;
    if (!ocs_localtime_r(&now, &t)) return 0;
    if (sscanf(s, "%d%c", &n, &unit) == 2 && n > 0 && (unit == 'm' || unit == 'h') && !strchr(s, ':')) {
        *at = ((uint64_t)now + (uint64_t)n * (unit == 'm' ? 60u : 3600u)) * 1000u;
        return 1;
    }
    struct tm q = t;
    q.tm_sec = 0; q.tm_isdst = -1;
    if (!strncmp(s, "tomorrow", 8)) { q.tm_mday += 1; q.tm_hour = 9; q.tm_min = 0; }
    else if (!strncmp(s, "monday", 6) || !strncmp(s, "next monday", 11)) {
        *at = tui_next_monday_9();
        return *at != 0;
    }
    else if (sscanf(s, "%d-%d-%d %d:%d", &y, &mo, &d, &hh, &mm) == 5) {
        if (mo < 1 || mo > 12 || d < 1 || d > 31 || hh > 23 || mm > 59 || hh < 0 || mm < 0) return 0;
        q.tm_year = y - 1900; q.tm_mon = mo - 1; q.tm_mday = d; q.tm_hour = hh; q.tm_min = mm;
    } else if (sscanf(s, "%d:%d", &hh, &mm) == 2 && hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
        q.tm_hour = hh; q.tm_min = mm;
        if (mktime(&q) <= now) { q = t; q.tm_sec = 0; q.tm_isdst = -1; q.tm_mday += 1; q.tm_hour = hh; q.tm_min = mm; }
    } else return 0;
    time_t r = mktime(&q);
    if (r == (time_t)-1 || r <= now) return 0;
    *at = (uint64_t)r * 1000u;
    return 1;
}
/* The conversation marked unread (REQ-235) and still in focus: the loop's
 * keep-it-read step leaves it alone until focus moves, or it would read it again
 * on the next frame. */
static uint64_t g_hold_unread;
static void menu_build_member(int is_self, int blocked) {
    g_nmenu = 0;
    if (!is_self) g_menu[g_nmenu++] = (menuitem){ "Message",     ACT_DM };
    if (!is_self) g_menu[g_nmenu++] = (menuitem){ blocked ? "Unblock" : "Block", blocked ? ACT_UNBLOCK : ACT_BLOCK };
    g_menu[g_nmenu++] = (menuitem){ "Profile",     ACT_PROFILE_OF };
    g_menu[g_nmenu++] = (menuitem){ "Make admin",  ACT_ROLE_ADMIN };
    g_menu[g_nmenu++] = (menuitem){ "Make member", ACT_ROLE_MEMBER };
    if (!is_self) g_menu[g_nmenu++] = (menuitem){ "Remove",      ACT_REMOVE };
}
/* ---- agents (docs/details/MCP.md §3.1, §6) ------------------------------------
 * An agent in the members panel opens its administration: its tokens (each
 * revoked from the list), a new token, into the open channel, removed. New
 * agent and New token ask for a name, then tick the scopes in a list that
 * shows what each allows; a token minted is shown once, alone on its line to
 * be selected and copied, until a key closes it. */
static uint64_t g_agt_chan;            /* the open channel an agent can be added to; 0: none */
static uint64_t g_agt_uid;             /* the agent the menu, or the token being made, is for; 0: a new one */
static char     g_agt_title[160], g_agt_here[160];
static char     g_agt_name[128], g_agt_tname[64];
static uint8_t  g_agt_scope_on[OCW_SCOPES_MAX];
static char     g_agt_scope_labels[OCW_SCOPES_MAX][160];
static char     g_atok_labels[24][200];
static uint64_t g_atok_ids[24];
static uint64_t g_agt_await;           /* tokens asked for this agent: the list opens when they land */
static uint64_t g_ver_await;           /* versions asked for this message: listed when they land (REQ-051) */
static char g_ver_labels[OCA_MAX_VERSIONS][200];
/* An edited message's earlier versions, newest first: when each was replaced,
 * and what it said. */
static void menu_build_versions(const oca_versions *v) {
    g_nmenu = 0;
    for (uint16_t i = 0; i < v->n && i < OCA_MAX_VERSIONS; i++) {
        char day[40] = "";
        time_t t = (time_t)(v->replaced_at[i] / 1000);
        struct tm tv;
        if (ocs_localtime_r(&t, &tv)) strftime(day, sizeof day, "%x %H:%M", &tv);
        snprintf(g_ver_labels[i], sizeof g_ver_labels[i], "%s  %.160s", day, v->body[i]);
        for (char *q = g_ver_labels[i]; *q; q++) if (*q == '\n') *q = ' ';
        g_menu[g_nmenu++] = (menuitem){ g_ver_labels[i], 0 };
    }
}
static char     g_tok_shown[96], g_tok_scopes[1024];
static uint64_t g_tok_agent;

static int self_admin(const oca_model *m) {
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id) return m->users[i].role == OCW_ROLE_OWNER || m->users[i].role == OCW_ROLE_ADMIN;
    return 0;
}

static void menu_build_agent(const oca_model *m, uint64_t uid, uint64_t chan) {
    const char *nm = oca_model_user_name((oca_model *)m, uid);
    snprintf(g_agt_title, sizeof g_agt_title, "%s  [Agent]", nm && nm[0] ? nm : "Agent");
    g_agt_uid = uid;
    g_nmenu = 0;
    g_menu[g_nmenu++] = (menuitem){ "Profile",   ACT_AGT_PROFILE };
    if (!self_admin(m)) return;
    g_menu[g_nmenu++] = (menuitem){ "Tokens",    ACT_AGT_TOKENS };
    g_menu[g_nmenu++] = (menuitem){ "New token", ACT_AGT_MINT };
    const oca_channel *c = chan ? oca_model_channel((oca_model *)m, chan) : NULL;
    if (c && c->name) {
        snprintf(g_agt_here, sizeof g_agt_here, "Add to #%s", c->name);
        g_menu[g_nmenu++] = (menuitem){ g_agt_here, ACT_AGT_ADDHERE };
    }
    g_menu[g_nmenu++] = (menuitem){ "Remove agent", ACT_AGT_REMOVE };
}

/* The scopes, each ticked or not, with what it allows; Done first. */
static void menu_build_scopes(void) {
    g_nmenu = 0;
    g_menu[g_nmenu++] = (menuitem){ "Done: make the token", ACT_SCOPE_DONE };
    for (size_t i = 0; i < ocw_scope_count() && i < OCW_SCOPES_MAX && g_nmenu < (int)(sizeof g_menu / sizeof *g_menu); i++) {
        const ocw_scope *sc = ocw_scope_at(i);
        snprintf(g_agt_scope_labels[i], sizeof g_agt_scope_labels[i], "[%c] %-18s %s",
                 g_agt_scope_on[i] ? 'x' : ' ', sc->name, sc->desc);
        g_menu[g_nmenu++] = (menuitem){ g_agt_scope_labels[i], ACT_SCOPE0 + (int)i };
    }
}
static void scopes_text(char *out, size_t cap) {
    size_t at = 0;
    out[0] = '\0';
    for (size_t i = 0; i < ocw_scope_count() && i < OCW_SCOPES_MAX; i++) {
        if (!g_agt_scope_on[i]) continue;
        int k = snprintf(out + at, cap - at, "%s%s", at ? " " : "", ocw_scope_at(i)->name);
        if (k < 0 || (size_t)k >= cap - at) break;
        at += (size_t)k;
    }
}

/* An agent's tokens, each a Revoke; never the token itself. */
static void menu_build_atokens(const oca_model *m) {
    g_nmenu = 0;
    for (uint8_t i = 0; i < m->n_atokens && i < 24 && g_nmenu < (int)(sizeof g_menu / sizeof *g_menu); i++) {
        const oca_agent_token_row *t = &m->atokens[i];
        char used[96] = "never used";
        if (t->last_used_at) {
            time_t lu = (time_t)(t->last_used_at / 1000);
            struct tm tv; char day[24] = "";
            if (ocs_localtime_r(&lu, &tv)) strftime(day, sizeof day, "%Y-%m-%d %H:%M", &tv);
            snprintf(used, sizeof used, "last used %s%s%s", day, t->last_from[0] ? " from " : "", t->last_from);
        }
        snprintf(g_atok_labels[i], sizeof g_atok_labels[i], "Revoke %s  (%s; %s)", t->name,
                 t->scopes[0] ? t->scopes : "no access", used);
        g_atok_ids[i] = t->id;
        g_menu[g_nmenu++] = (menuitem){ g_atok_labels[i], ACT_ATOK0 + i };
    }
}

/* AI clients (AUTH.md §8.13): what a code names, as a menu of the lifetimes to
 * approve with and Decline; and a list of connections, each Enter revokes. */
static char     g_conn_labels[24][200];
static uint64_t g_conn_ids[24];
static int      g_conn_all;            /* the list open is everyone's */
static int      g_conn_await;          /* 1: one's own asked for, 2: everyone's; opens when it lands */
static char     g_conn_title[200];

static void menu_build_conn_request(const oca_model *m) {
    g_nmenu = 0;
    snprintf(g_conn_title, sizeof g_conn_title, "%.80s wants to connect as you; it returns to %.60s",
             m->conn_req_client, m->conn_req_return);
    g_menu[g_nmenu++] = (menuitem){ "Approve for 30 days", ACT_CONN_LIFE30 };
    g_menu[g_nmenu++] = (menuitem){ "Approve for 90 days", ACT_CONN_LIFE90 };
    g_menu[g_nmenu++] = (menuitem){ "Approve for 365 days", ACT_CONN_LIFE365 };
    g_menu[g_nmenu++] = (menuitem){ "Approve with no end", ACT_CONN_LIFE0 };
    g_menu[g_nmenu++] = (menuitem){ "Decline", ACT_CONN_DECLINE };
}

static void menu_build_conns(const oca_model *m, int all) {
    g_nmenu = 0;
    g_conn_all = all;
    const oca_conn_view *v = all ? m->all_conns : m->my_conns;
    size_t n = all ? m->n_all_conns : m->n_my_conns;
    for (size_t i = 0; i < n && i < 24 && g_nmenu < (int)(sizeof g_menu / sizeof *g_menu); i++) {
        char used[40] = "never used", ends[32] = "no end";
        struct tm tv;
        if (v[i].last_used_at) {
            time_t t = (time_t)(v[i].last_used_at / 1000);
            if (ocs_localtime_r(&t, &tv)) strftime(used, sizeof used, "used %Y-%m-%d %H:%M", &tv);
        }
        if (v[i].expires_at) {
            time_t t = (time_t)(v[i].expires_at / 1000);
            if (ocs_localtime_r(&t, &tv)) strftime(ends, sizeof ends, "ends %Y-%m-%d", &tv);
        }
        snprintf(g_conn_labels[i], sizeof g_conn_labels[i], "Revoke %s%s%s  (%s; %s)", v[i].client_name,
                 all ? " for " : "", all ? v[i].user_name : "", used, ends);
        g_conn_ids[i] = v[i].id;
        g_menu[g_nmenu++] = (menuitem){ g_conn_labels[i], ACT_CONN0 + (int)i };
    }
}

/* ---- apps (docs/details/APPS.md §9) ----------------------------------------------
 * Apps, from the launcher (an owner's or admin's): the installs and the
 * uploads waiting, each opening what it asks for in words, line by line, then
 * what can be done; a package uploaded by its path; the delegate keys. An
 * install's secrets are shown once, like an agent's token; a refusal says why
 * until a key closes it. */
static int      g_apps_await;          /* the list asked for: it opens when it lands */
static uint64_t g_app_ids[24];
static uint8_t  g_app_pending[24];
static char     g_app_labels[24][224];
static char     g_app_words[40][200];
static char     g_app_title[200];
static size_t   g_app_sel;             /* the app open, an index into the model's list */
static int      g_keys_await;
static int      g_app_code_shown;      /* the app a code names, opened once */
static char     g_key_labels[24][200];
static char     g_app_bot[96], g_app_level[96], g_app_signing[96], g_app_client[96], g_app_refused[400];
static uint64_t g_app_secrets_for;
static char     g_app_hook[300];       /* an inbound webhook address, shown once */
static char     g_secret_name[OCW_APP_SECRET_NAME_MAX + 1];
static char     g_app_secrets_line[600];
static int      g_links_await;         /* 1 one's own, 2 everyone's: the list opens when it lands */
static int      g_links_all;
static uint64_t g_link_install[24], g_link_user[24];
static char     g_link_provider[24][64], g_link_labels[24][300];

/* The accounts connected to apps: Enter ends one. */
static void menu_build_links(const oca_model *m) {
    g_nmenu = 0;
    g_links_all = m->app_links_all;
    for (uint16_t i = 0; i < m->n_app_links && i < 24; i++) {
        const oca_app_link_view *l = &m->app_links[i];
        char when[32] = "";
        struct tm tv;
        time_t t = (time_t)(l->at_ms / 1000);
        if (l->at_ms && ocs_localtime_r(&t, &tv)) strftime(when, sizeof when, "since %Y-%m-%d", &tv);
        snprintf(g_link_labels[i], sizeof g_link_labels[i], "End %s's %s connection%s%s  (%s)", l->app_name, l->provider,
                 g_links_all ? " for " : "", g_links_all ? l->user_name : "", when);
        g_link_install[i] = l->install_id;
        g_link_user[i] = l->user_id;
        snprintf(g_link_provider[i], sizeof g_link_provider[i], "%s", l->provider);
        g_menu[g_nmenu++] = (menuitem){ g_link_labels[i], ACT_LINK0 + (int)i };
    }
    if (!g_nmenu) g_menu[g_nmenu++] = (menuitem){ "No accounts are connected to apps", 0 };
}

static void menu_build_apps(const oca_model *m) {
    g_nmenu = 0;
    for (size_t i = 0; i < m->n_apps && i < 24; i++) {
        const oca_app_view *a = &m->apps[i];
        if (a->pending && a->update) snprintf(g_app_labels[i], sizeof g_app_labels[i], "%s: update %s to %s, waiting for approval", a->name, a->installed_version, a->version);
        else if (a->pending) snprintf(g_app_labels[i], sizeof g_app_labels[i], "%s %s: waiting for approval", a->name, a->version);
        else snprintf(g_app_labels[i], sizeof g_app_labels[i], "%s %s  (%s)", a->name, a->version,
                      !a->in_workspace ? "runs elsewhere" : a->runtime_on ? "runs here" : "runs here, turned off");
        g_app_ids[i] = a->id;
        g_app_pending[i] = a->pending;
        g_menu[g_nmenu++] = (menuitem){ g_app_labels[i], ACT_APP0 + (int)i };
    }
    if (!g_nmenu) g_menu[g_nmenu++] = (menuitem){ "No apps yet", 0 };
    g_menu[g_nmenu++] = (menuitem){ "Upload an app package", ACT_APP_UPLOAD };
    g_menu[g_nmenu++] = (menuitem){ "Approve an app by code", ACT_APP_CODE };
    g_menu[g_nmenu++] = (menuitem){ "Delegate keys", ACT_APP_KEYS };
}

/* An install by OAuth, its code entered: what it asks for, a line an item,
 * where it returns, then approve or decline. */
static void menu_build_app_code(const oca_model *m) {
    g_nmenu = 0;
    const oca_app_view *a = &m->app_code_app;
    snprintf(g_app_title, sizeof g_app_title, "Install %s %s? It asked from its own page", a->name, a->version);
    int max = (int)(sizeof g_menu / sizeof *g_menu) - 4, nw = 0;
    for (const char *p = a->words; *p && g_nmenu < max && nw < 39; nw++) {
        size_t len = strcspn(p, "\n");
        snprintf(g_app_words[nw], sizeof g_app_words[nw], "%.*s", (int)len, p);
        g_menu[g_nmenu++] = (menuitem){ g_app_words[nw], 0 };
        p += len;
        if (*p) p++;
    }
    snprintf(g_app_words[39], sizeof g_app_words[39], "It returns to %.180s", m->app_code_redirect);
    g_menu[g_nmenu++] = (menuitem){ g_app_words[39], 0 };
    g_menu[g_nmenu++] = (menuitem){ "Approve: install it", ACT_APP_CODE_APPROVE };
    g_menu[g_nmenu++] = (menuitem){ "Decline", ACT_APP_CODE_DECLINE };
}

/* One app: what it asks for, a line an item, then what can be done. */
static void menu_build_app(const oca_model *m, size_t i) {
    g_nmenu = 0;
    if (i >= m->n_apps) return;
    const oca_app_view *a = &m->apps[i];
    g_app_sel = i;
    snprintf(g_app_title, sizeof g_app_title, "%s %s", a->name, a->version);
    int max = (int)(sizeof g_menu / sizeof *g_menu) - 3, nw = 0;
    for (const char *p = a->words; *p && g_nmenu < max && nw < 40; nw++) {
        size_t len = strcspn(p, "\n");
        snprintf(g_app_words[nw], sizeof g_app_words[nw], "%.*s", (int)len, p);
        g_menu[g_nmenu++] = (menuitem){ g_app_words[nw], 0 };
        p += len;
        if (*p) p++;
    }
    if (a->pending) {
        g_menu[g_nmenu++] = (menuitem){ a->update ? "Approve: update it" : "Approve: install it", ACT_APP_APPROVE };
        g_menu[g_nmenu++] = (menuitem){ "Decline", ACT_APP_DECLINE };
    } else {
        if (a->in_workspace) {
            g_menu[g_nmenu++] = (menuitem){ a->runtime_on ? "Turn it off" : "Turn it on", ACT_APP_RUNTIME };
            snprintf(g_app_secrets_line, sizeof g_app_secrets_line, "Secrets set: %s", a->secrets_set[0] ? a->secrets_set : "none");
            g_menu[g_nmenu++] = (menuitem){ g_app_secrets_line, 0 };
            g_menu[g_nmenu++] = (menuitem){ "Set a secret", ACT_APP_SECRET };
            g_menu[g_nmenu++] = (menuitem){ a->hook_set ? "New inbound webhook address (the old one stops)" : "Make an inbound webhook address",
                                            ACT_APP_HOOK };
        } else {
            g_menu[g_nmenu++] = (menuitem){ "New client secret, for its own install page (the old one stops)", ACT_APP_CLIENT_SECRET };
        }
        g_menu[g_nmenu++] = (menuitem){ "Uninstall", ACT_APP_UNINSTALL };
    }
}

static void menu_build_app_keys(const oca_model *m) {
    g_nmenu = 0;
    for (uint16_t i = 0; i < m->n_app_dels && i < 24; i++) {
        snprintf(g_key_labels[i], sizeof g_key_labels[i], "Remove %s  (%s)", m->app_dels[i].fingerprint,
                 m->app_dels[i].trusted ? "trusted" : "trusted from the server's next start");
        g_menu[g_nmenu++] = (menuitem){ g_key_labels[i], ACT_APPKEY0 + (int)i };
    }
    g_menu[g_nmenu++] = (menuitem){ "Add a delegate key", ACT_APP_KEY_ADD };
}

/* A package at `path`, read and sent. NULL, or why not. */
static const char *app_upload_path(oca_client *cl, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return "That file could not be opened.";
    uint8_t *buf = NULL;
    long n = -1;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && (unsigned long)n <= OCW_APP_PACKAGE_MAX && fseek(f, 0, SEEK_SET) == 0 &&
        (buf = malloc((size_t)n)) && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (!buf) return n > (long)OCW_APP_PACKAGE_MAX ? "That file is larger than a package may be (16 MB)." : "That file could not be read.";
    int rc = oca_client_upload_app(cl, buf, (size_t)n);
    free(buf);
    return rc == 0 ? NULL : "It could not be sent.";
}

/* An install's secrets, once; or a refusal. */
static void draw_app_secrets(int W, int H) {
    const tk_theme *th = tk_theme_active();
    static char L[16][200];
    int n = 0, cw = 0, hl[16] = { 0 };
    if (g_app_refused[0]) {
        snprintf(L[n++], sizeof L[0], "Refused: %.180s", g_app_refused);
    } else if (g_app_hook[0]) {
        snprintf(L[n++], sizeof L[0], "The app's inbound webhook address. Copy it now: it is not shown again.");
        L[n++][0] = '\0';
        hl[n] = 1; snprintf(L[n++], sizeof L[0], "%.199s", g_app_hook);
    } else if (g_app_client[0] && !g_app_bot[0] && !g_app_level[0] && !g_app_signing[0]) {
        snprintf(L[n++], sizeof L[0], "The app's client secret, for its own install page. Copy it now: it is not shown again.");
        L[n++][0] = '\0';
        hl[n] = 1; snprintf(L[n++], sizeof L[0], "%s", g_app_client);
    } else {
        snprintf(L[n++], sizeof L[0], "Installed. Copy these into the app's settings now: they are not shown again.");
        if (g_app_bot[0])     { L[n++][0] = '\0'; snprintf(L[n++], sizeof L[0], "Bot token:"); hl[n] = 1; snprintf(L[n++], sizeof L[0], "%s", g_app_bot); }
        if (g_app_level[0])   { L[n++][0] = '\0'; snprintf(L[n++], sizeof L[0], "App-level token:"); hl[n] = 1; snprintf(L[n++], sizeof L[0], "%s", g_app_level); }
        if (g_app_signing[0]) { L[n++][0] = '\0'; snprintf(L[n++], sizeof L[0], "Signing secret:"); hl[n] = 1; snprintf(L[n++], sizeof L[0], "%s", g_app_signing); }
        if (g_app_client[0])  { L[n++][0] = '\0'; snprintf(L[n++], sizeof L[0], "Client secret:"); hl[n] = 1; snprintf(L[n++], sizeof L[0], "%s", g_app_client); }
    }
    for (int i = 0; i < n; i++) { int w = tk_str_width(L[i]); if (w > cw) cw = w; }
    tk_rect r = modal_frame(W, H, cw, n, g_app_refused[0] || g_app_hook[0] ? "App  ·  any key closes" : "App installed  ·  any key closes");
    for (int i = 0; i < n && i < r.h; i++)
        tk_text(r.x, r.y + i, r.x + r.w, L[i], hl[i] ? (th->accent | TK_BOLD) : th->fg, th->bg);
    tk_term_present();
}
static void app_secrets_forget(void) {
    for (volatile char *z = g_app_bot; z < g_app_bot + sizeof g_app_bot; z++) *z = 0;
    for (volatile char *z = g_app_level; z < g_app_level + sizeof g_app_level; z++) *z = 0;
    for (volatile char *z = g_app_signing; z < g_app_signing + sizeof g_app_signing; z++) *z = 0;
    for (volatile char *z = g_app_hook; z < g_app_hook + sizeof g_app_hook; z++) *z = 0;
    for (volatile char *z = g_app_client; z < g_app_client + sizeof g_app_client; z++) *z = 0;
    g_app_secrets_for = 0;
    g_app_refused[0] = '\0';
}

/* The token just minted, shown once. */
static void draw_agent_token(const oca_model *m, int W, int H) {
    const tk_theme *th = tk_theme_active();
    static char L[32][200];
    int n = 0, cw = 0;
    const char *an = oca_model_user_name((oca_model *)m, g_tok_agent);
    snprintf(L[n++], sizeof L[0], "A new token for %s. Copy it now: it is not shown again.", an && an[0] ? an : "the agent");
    L[n++][0] = '\0';
    snprintf(L[n++], sizeof L[0], "%s", g_tok_shown);
    L[n++][0] = '\0';
    snprintf(L[n++], sizeof L[0], "%s", g_tok_scopes[0] ? "What it may do:" : "No access was chosen.");
    for (const char *p = g_tok_scopes; *p && n < 30; ) {
        const char *e = strchr(p, ' ');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        const ocw_scope *sc = ocw_scope_find(p, len);
        snprintf(L[n++], sizeof L[0], "  %-18.*s %s", (int)len, p, sc ? sc->desc : "");
        p = e ? e + 1 : p + len;
    }
    for (int i = 0; i < n; i++) { int w = tk_str_width(L[i]); if (w > cw) cw = w; }
    tk_rect r = modal_frame(W, H, cw, n, "New token  ·  any key closes");
    for (int i = 0; i < n && i < r.h; i++)
        tk_text(r.x, r.y + i, r.x + r.w, L[i], i == 2 ? (th->accent | TK_BOLD) : th->fg, th->bg);
    tk_term_present();
}
static void agent_token_forget(void) {
    for (volatile char *z = g_tok_shown; z < g_tok_shown + sizeof g_tok_shown; z++) *z = 0;
    g_tok_scopes[0] = '\0';
}

/* What can be done about an encrypted DM, by its session's state on this device
 * (0: none here): trust a changed key, end it while it lives, or forget it once
 * it cannot be read. Into the menu, or the launcher with `section`. */
static int e2e_items(uint8_t state, tk_pal_item *out, const char *section) {
    int n = 0;
    if (state == OCA_PDM_EV_KEY_CHANGED)
        out[n++] = (tk_pal_item){ section, "Trust the new key", NULL, NULL, ACT_PDM_TRUST };
    if (state == OCA_PDM_EV_OPENING || state == OCA_PDM_EV_OPEN || state == OCA_PDM_EV_KEY_CHANGED)
        out[n++] = (tk_pal_item){ section, "End encrypted conversation", NULL, NULL, ACT_PDM_CLOSE };
    if (!state || state == OCA_PDM_EV_ENDED)
        out[n++] = (tk_pal_item){ section, "Forget it", NULL, NULL, ACT_PDM_FORGET };
    return n;
}
/* The session state an e2e channel shows (0: none on this device). */
static uint8_t e2e_state(const oca_model *m, const oca_channel *c) {
    const oca_pdm_view *v = c && !c->forgotten ? oca_model_pdm((oca_model *)m, c->channel_id) : NULL;
    return v ? v->state : 0;
}
/* A typed date for "Jump to date": "today", "yesterday", "2026-05-03", or
 * "3 may" (this year); the reader's local midnight that day, in ms, or 0. */
static int ci_prefix(const char *s, const char *p, size_t n) {   /* case-blind, the first n */
    for (size_t i = 0; i < n; i++) {
        int a = tolower((unsigned char)s[i]), b = tolower((unsigned char)p[i]);
        if (a != b) return 0;
        if (!a) return 1;
    }
    return 1;
}
static uint64_t tui_parse_day(const char *s) {
    static const char *const MON[12] = { "jan", "feb", "mar", "apr", "may", "jun",
                                         "jul", "aug", "sep", "oct", "nov", "dec" };
    time_t now = ocs_clock_wall_s();
    struct tm t;
    if (!ocs_localtime_r(&now, &t)) return 0;
    int y = t.tm_year + 1900, mo = 0, d = 0;
    char w[16] = "";
    if (ci_prefix(s, "today", 6)) { mo = t.tm_mon + 1; d = t.tm_mday; }
    else if (ci_prefix(s, "yesterday", 10)) { mo = t.tm_mon + 1; d = t.tm_mday - 1; }
    else if (sscanf(s, "%d-%d-%d", &y, &mo, &d) == 3) { /* ISO */ }
    else if (sscanf(s, "%d %15s %d", &d, w, &y) >= 2 || sscanf(s, "%15s %d %d", w, &d, &y) >= 2) {
        for (int i = 0; i < 12; i++) if (ci_prefix(w, MON[i], 3)) { mo = i + 1; break; }
    } else return 0;
    if (mo < 1 || mo > 12 || d > 31 || y < 1970 || y > 9999) return 0;
    struct tm q = {0};
    q.tm_year = y - 1900; q.tm_mon = mo - 1; q.tm_mday = d; q.tm_isdst = -1;   /* day 0 is the day before the 1st */
    time_t r = mktime(&q);
    return r == (time_t)-1 ? 0 : (uint64_t)r * 1000u;
}
/* `e2e`: the channel is an encrypted DM, whose session is in `state`.
 * `in_thread`: one of its threads is open, so its replies can be jumped in. */
static int g_menu_is_dm;   /* the conversation the actions are for is a DM: it closes, rather than leaves */
/* The DM the actions are for, when they are for one: its proposal to become a
 * private channel, to answer or withdraw, or to make. */
static const oca_channel *g_menu_dm;
static uint64_t g_menu_me;
static int      g_menu_room;   /* how many more people that DM takes */
static char g_dmc_label[3][OCW_MAX_CHANNEL_NAME + 48];
static void menu_build_channel(int joined, int summarize, int e2e, uint8_t state, int follow_threads,
                               int in_thread) {
    g_nmenu = 0;
    if (!joined) g_menu[g_nmenu++] = (menuitem){ "Join",              ACT_JOIN };
    g_menu[g_nmenu++] = (menuitem){ "Open",                ACT_OPEN };
    if (e2e) {
        tk_pal_item it[3];
        int k = e2e_items(state, it, NULL);
        for (int i = 0; i < k; i++) g_menu[g_nmenu++] = (menuitem){ it[i].label, it[i].id };
    }
    if (summarize && !e2e) g_menu[g_nmenu++] = (menuitem){ "Summarize",   ACT_SUMMARIZE };
    if (joined) g_menu[g_nmenu++] = (menuitem){ "Jump to date",   ACT_JUMP_DATE };
    if (joined && in_thread) g_menu[g_nmenu++] = (menuitem){ "Jump to date in the open thread", ACT_JUMP_DATE_THREAD };
    g_menu[g_nmenu++] = (menuitem){ "Notify: all",         ACT_NOTIFY_ALL };
    g_menu[g_nmenu++] = (menuitem){ "Notify: mentions",    ACT_NOTIFY_MENTIONS };
    g_menu[g_nmenu++] = (menuitem){ "Notify: none",        ACT_NOTIFY_NONE };
    /* Every thread in it followed (REQ-282); not in an encrypted DM. */
    if (!e2e) g_menu[g_nmenu++] = (menuitem){ follow_threads ? "Stop following all threads" : "Follow all threads",
                                              ACT_FOLLOW_THREADS };
    g_menu[g_nmenu++] = (menuitem){ "Webhooks",            ACT_WEBHOOKS };
    g_menu[g_nmenu++] = (menuitem){ "Create webhook",      ACT_WEBHOOK_CREATE };
    if (g_menu_dm && !e2e) {   /* a DM: everyone agreeing, a private channel */
        const oca_channel *d = g_menu_dm;
        if (!d->dmc_proposer) {
            if (d->n_peers || d->peer_id != g_menu_me) g_menu[g_nmenu++] = (menuitem){ "Turn into a channel", ACT_DMCONV_PROPOSE };
        } else if (d->dmc_proposer == g_menu_me) {
            snprintf(g_dmc_label[2], sizeof g_dmc_label[2], "Withdraw the proposal for #%s", d->dmc_name);
            g_menu[g_nmenu++] = (menuitem){ g_dmc_label[2], ACT_DMCONV_WITHDRAW };
        } else {
            int agreed = 0;
            for (uint8_t i = 0; i < d->dmc_n; i++) if (d->dmc_agreed[i] == g_menu_me) agreed = 1;
            if (!agreed) {
                snprintf(g_dmc_label[0], sizeof g_dmc_label[0], "Agree to make this #%s", d->dmc_name);
                snprintf(g_dmc_label[1], sizeof g_dmc_label[1], "Decline #%s", d->dmc_name);
                g_menu[g_nmenu++] = (menuitem){ g_dmc_label[0], ACT_DMCONV_AGREE };
                g_menu[g_nmenu++] = (menuitem){ g_dmc_label[1], ACT_DMCONV_DECLINE };
            }
        }
    }
    if (g_menu_is_dm && g_menu_room) g_menu[g_nmenu++] = (menuitem){ "Add people", ACT_DM_ADD };
    if (g_menu_is_dm && !e2e) {
        g_menu[g_nmenu++] = (menuitem){ "Close conversation", ACT_CLOSE_CONV };   /* until a message comes */
        if (g_menu_dm && g_menu_dm->n_peers > 2) g_menu[g_nmenu++] = (menuitem){ "Leave conversation", ACT_LEAVE };
    } else if (joined) g_menu[g_nmenu++] = (menuitem){ "Leave",  ACT_LEAVE };
}

/* Calls (call.h), through the client of the workspace they were begun in: one
 * at a time, whichever workspace is on screen. */
static ocui_call   g_call;
static oca_client *g_call_cl;

static const oca_model *cls_model(void *c) { return oca_client_model(c); }
static void cls_media(void *c, const occ_call_media *md, void *e) { oca_client_set_call_media(c, md, e); }
static void cls_start(void *c, uint64_t from, const char *subject, const uint64_t *who, int n) { oca_client_call_start(c, from, subject, who, n); }
static void cls_join(void *c, uint64_t id)    { oca_client_call_join(c, id); }
static void cls_leave(void *c, uint64_t id)   { oca_client_call_leave(c, id); }
static void cls_decline(void *c, uint64_t id) { oca_client_call_decline(c, id); }

/* The calls of the workspace on screen: while one is going on, its own. */
static ocui_call *call_of(oca_client *cl) {
    if (cl != g_call_cl && !(g_call_cl && ocui_call_in(&g_call))) {
        if (g_call_cl) ocui_call_drop(&g_call);
        ocui_call_src src = { cl, cls_model, cls_media, cls_start, cls_join, cls_leave, cls_decline };
        ocui_call_init(&g_call, &ocui_engine_occ, &src);
        g_call_cl = cl;
    }
    return &g_call;
}

/* Before `cl` is stopped: out of its call, the microphone let go of. */
static void call_let_go(oca_client *cl) {
    if (!cl || cl != g_call_cl) return;
    ocui_call_drop(&g_call);
    g_call_cl = NULL;
}

/* A start asked for: where from, about what, and whom it asks, each ticked. */
static uint64_t g_cs_from, g_cs_who[31];
static uint8_t  g_cs_on[31];
static int      g_cs_n;
static char     g_cs_subject[OCW_CALL_SUBJECT_MAX + 1], g_cs_label[31][80];

static void menu_build_call(const oca_model *m) {
    g_nmenu = 0;
    g_menu[g_nmenu++] = (menuitem){ "Start the call", ACT_CALL_GO };
    for (int i = 0; i < g_cs_n; i++) {
        const char *nm = oca_model_user_name((oca_model *)m, g_cs_who[i]);
        snprintf(g_cs_label[i], sizeof g_cs_label[i], "[%s] %s", g_cs_on[i] ? "x" : " ", nm && nm[0] ? nm : "someone");
        g_menu[g_nmenu++] = (menuitem){ g_cs_label[i], ACT_CALL_WHO0 + i };
    }
}

static void call_people(const oca_model *m, uint64_t from, const char *subject) {
    g_cs_from = from;
    snprintf(g_cs_subject, sizeof g_cs_subject, "%s", subject);
    g_cs_n = ocui_call_candidates(m, from, g_cs_who, 31);
    memset(g_cs_on, 1, sizeof g_cs_on);
    menu_build_call(m);
}

static void call_begin(oca_client *cl) {
    uint64_t who[31];
    int n = 0;
    for (int i = 0; i < g_cs_n; i++) if (g_cs_on[i]) who[n++] = g_cs_who[i];
    ocui_dictate_drop(&g_dictate);                     /* the microphone has one owner */
    ocui_call_start(call_of(cl), g_cs_from, g_cs_subject, who, n);
}
static void call_join(oca_client *cl, uint64_t id) {
    ocui_dictate_drop(&g_dictate);
    ocui_call_join(call_of(cl), id);
}
/* The global action launcher (Ctrl-K / ':') — a tk_palette: incremental search,
 * sections, right-aligned key hints. Every action reachable without a command. */
static const tk_pal_item g_launcher_items[] = {
    { "Channel", "New channel",         NULL, "n",  ACT_NEWCHAN },
    { "Channel", "Leave this channel",  NULL, NULL, ACT_LEAVE },
    { "Channel", "Notifications",       NULL, NULL, ACT_PREFS },
    { "Channel", "Channel webhooks",    NULL, NULL, ACT_WEBHOOKS },
    { "Channel", "Bookmarks",           NULL, NULL, ACT_BOOKMARKS },
    { "Channel", "Upload a file",       NULL, NULL, ACT_UPLOAD },
    { "Messages","Search messages",     NULL, "Ctrl+F", ACT_SEARCH },
    { "Messages","Read new messages aloud", NULL, "Ctrl+L", ACT_LISTEN },
    { "Messages","Free talk: post what I say", NULL, "Ctrl+G", ACT_FREETALK },
    { "You",     "New direct message",  NULL, NULL, ACT_NEWDM },
    { "You",     "Calls",               NULL, NULL, ACT_CALLS },
    { "Channel", "Start a call",        NULL, NULL, ACT_CALL_START },
    { "Channel", "Join the call",       NULL, NULL, ACT_CALL_JOIN },
    { "You",     "Mute or unmute in the call", NULL, "Ctrl+U", ACT_CALL_MUTE },
    { "You",     "Captions in the call (on/off)", NULL, NULL, ACT_CALL_CAPTIONS },
    { "You",     "Leave the call",      NULL, "Ctrl+E", ACT_CALL_LEAVE },
    { "You",     "Set away",            NULL, NULL, ACT_AWAY },
    { "You",     "Set online",          NULL, NULL, ACT_ONLINE },
    { "You",     "Change display name", NULL, NULL, ACT_NICK },
    { "You",     "Change password",     NULL, NULL, ACT_PASSWD },
    { "You",     "Two-step sign-in",    NULL, NULL, ACT_SECURITY },
    { "You",     "Do not disturb",      NULL, NULL, ACT_DND },
    { "You",     "Out of office",       NULL, NULL, ACT_OOO },
    { "You",     "Share my read receipts (on/off)", NULL, NULL, ACT_RECEIPTS },
    { "You",     "Email settings",      NULL, NULL, ACT_EMAIL },
    { "You",     "Forward email here (on/off)", NULL, NULL, ACT_MAILBOX },
    { "You",     "Message somebody outside by email", NULL, NULL, ACT_EMAILTO },
    { "Channel", "This channel's email address (on/off)", NULL, NULL, ACT_CHANMAIL },
    { "You",     "Your profile",        NULL, NULL, ACT_PROFILE },
    { "You",     "Read-aloud voice",    NULL, NULL, ACT_VOICES },
    { "You",     "Deactivate account",  NULL, NULL, ACT_DEACTIVATE },
    { "You",     "Blocked people",      NULL, NULL, ACT_BLOCKED },
    { "You",     "Tidy up channels",    NULL, NULL, ACT_TIDY },
    { "You",     "Who can start a DM with you (anyone/nobody)", NULL, NULL, ACT_DMPRIV },
    { "You",     "Approve an AI client", NULL, NULL, ACT_CONN_APPROVE },
    { "You",     "Your AI clients",     NULL, NULL, ACT_CONN_MINE },
    { "Admin",   "Everyone's AI clients", NULL, NULL, ACT_CONN_ALL },
    { "You",     "Accounts connected to apps", NULL, NULL, ACT_LINKS_MINE },
    { "Admin",   "Everyone's accounts connected to apps", NULL, NULL, ACT_LINKS_ALL },
    { "Admin",   "Invite a user",       NULL, NULL, ACT_INVITE },
    { "Admin",   "New agent",           NULL, NULL, ACT_AGT_NEW },
    { "Admin",   "Apps",                NULL, NULL, ACT_APPS },
    { "Admin",   "Blocks",              NULL, NULL, ACT_BLOCKS_ADMIN },
    { "Admin",   "Storage usage",       NULL, NULL, ACT_STORAGE },
    { "Admin",   "Audit log",           NULL, NULL, ACT_AUDIT },
    { "Admin",   "Daemon alerts",       NULL, NULL, ACT_ALERTS },
    { "Workspace","Switch workspace",   NULL, "Ctrl+W", ACT_WORKSPACES },
    { "Session", "Help",                NULL, "?",  ACT_HELP },
    { "Session", "Sign out",            NULL, NULL, ACT_LOGOUT },
    { "Channel", "Summarize",           NULL, NULL, ACT_SUMMARIZE },
};
/* The launcher as it is now: summaries only where the daemon makes them
 * (REQ-313), and a way back to the open one for this conversation. */
static tk_pal_item g_launcher_now[sizeof g_launcher_items / sizeof *g_launcher_items + 2 + 2 + 3 + 1 + 16];   /* + the emoticons switch, apps' shortcuts */
static char g_sum_ready_label[48];

/* Whether typed emoticons become emoji (emoticon.h): the person's synced
 * compose.emoticons, off unless set. */
#define EMOTICONS_SETTING_KEY "compose.emoticons"
static int emoticons_on(const oca_model *m) {
    return oca_emoticon_setting_on(m ? oca_model_setting(m, EMOTICONS_SETTING_KEY) : NULL);
}

static int launcher_build(const oca_model *m, uint64_t cid) {
    int n = 0;
    /* An encrypted DM has no uploads and no summaries (PRIVATE-DM.md). */
    const oca_channel *c = cid ? oca_model_channel((oca_model *)m, cid) : NULL;
    int e2e = c && c->e2e;
    for (size_t i = 0; i < sizeof g_launcher_items / sizeof *g_launcher_items; i++) {
        if (g_launcher_items[i].id == ACT_SUMMARIZE && (!oca_model_summarize_available(m) || e2e)) continue;
        if (g_launcher_items[i].id == ACT_UPLOAD && e2e) continue;
        if (g_launcher_items[i].id == ACT_VOICES && !oca_model_tts_available(m)) continue;
        if ((g_launcher_items[i].id == ACT_CALL_MUTE || g_launcher_items[i].id == ACT_CALL_LEAVE) && !ocui_call_in(&g_call)) continue;
        if (g_launcher_items[i].id == ACT_CALL_CAPTIONS && !(ocui_call_in(&g_call) && oca_client_model(g_call_cl)->call.tr_on)) continue;
        if (g_launcher_items[i].id == ACT_CALL_START &&
            (!oca_model_calls_available(m) || !c || e2e || !c->joined || ocui_call_in(&g_call) || oca_model_call_from(m, cid))) continue;
        if (g_launcher_items[i].id == ACT_CALL_JOIN && (!cid || ocui_call_in(&g_call) || !oca_model_call_from(m, cid))) continue;
        if ((g_launcher_items[i].id == ACT_CONN_APPROVE || g_launcher_items[i].id == ACT_CONN_MINE ||
             g_launcher_items[i].id == ACT_CONN_ALL) && !oca_model_connections_on(m)) continue;
        if ((g_launcher_items[i].id == ACT_CONN_ALL || g_launcher_items[i].id == ACT_APPS || g_launcher_items[i].id == ACT_LINKS_ALL) &&
            !self_admin(m)) continue;
        g_launcher_now[n++] = g_launcher_items[i];
    }
    if (m->summary_open && cid && m->summary_channel == cid)
        g_launcher_now[n++] = (tk_pal_item){ "Channel", "Back to the summary", NULL, NULL, ACT_SUM_BACK };
    /* Typed emoticons, a person's own setting shared with the GUI. */
    g_launcher_now[n++] = (tk_pal_item){ "You", emoticons_on(m) ? "Emoticons: turn off" : "Emoticons: turn on",
                                         ":) becomes an emoji", NULL, ACT_EMOTICONS };
    if (m->n_sum_notices) {
        snprintf(g_sum_ready_label, sizeof g_sum_ready_label, "Summaries ready (%zu)", m->n_sum_notices);
        g_launcher_now[n++] = (tk_pal_item){ "You", g_sum_ready_label, NULL, NULL, ACT_SUM_NOTICES };
    }
    /* An invitation to an encrypted DM waiting for an answer, then what can be
     * done about the encrypted DM in focus. */
    const oca_pdm_view *iv = g_e2e_invite ? oca_model_pdm((oca_model *)m, g_e2e_invite) : NULL;
    if (iv && iv->state == OCA_PDM_EV_INVITED) {
        snprintf(g_e2e_invite_who, sizeof g_e2e_invite_who, "from %s", peer_name(m, iv->peer));
        g_launcher_now[n++] = (tk_pal_item){ "Encrypted", "Accept on this device", g_e2e_invite_who, NULL, ACT_PDM_ACCEPT };
        g_launcher_now[n++] = (tk_pal_item){ "Encrypted", "Decline", g_e2e_invite_who, NULL, ACT_PDM_DECLINE };
    }
    if (e2e) n += e2e_items(e2e_state(m, c), &g_launcher_now[n], "Encrypted");
    /* Apps' global shortcuts here, up to 16 (APPS.md §6). */
    if (c && !e2e && c->joined) n += appsc_items(m, cid, OCW_APP_RUN_GLOBAL, &g_launcher_now[n], 16);
    return n;
}
/* The summaries made while you were away, newest first, as many as the menu
 * holds: Enter opens one, d dismisses it. Each item's id is ACT_SUM_NOTICE0
 * plus its place in the model's list. */
static void conv_where(const oca_model *m, uint64_t cid, char *out, size_t cap);
static char g_notice_labels[sizeof g_menu / sizeof *g_menu][160];
static void menu_build_sum_notices(const oca_model *m) {
    g_nmenu = 0;
    for (size_t k = m->n_sum_notices; k > 0 && g_nmenu < (int)(sizeof g_menu / sizeof *g_menu); k--) {
        const oca_summary_notice *sn = &m->sum_notices[k - 1];
        char where[96];
        conv_where(m, sn->channel_id, where, sizeof where);
        oca_summary_notice_title(sn->status, sn->scope, sn->start_ms, sn->end_ms, where, g_notice_labels[g_nmenu],
                                sizeof g_notice_labels[g_nmenu]);
        g_menu[g_nmenu] = (menuitem){ g_notice_labels[g_nmenu], ACT_SUM_NOTICE0 + (int)(k - 1) };
        g_nmenu++;
    }
}
/* The read-aloud voices (REQ-292), from TTS_INFO: each by its label and the
 * language it speaks, the one this person is read in marked. The title carries
 * the audition sentence, as text: this client plays no audio. Choosing one
 * sets only the voice (oca_client_set_voice keeps every other field). */
static char g_voice_labels[OCA_VOICE_MAX][96];
static char g_voice_title[240];
static void menu_build_voices(const oca_model *m) {
    const char *mine = "";
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id) { mine = m->users[i].voice_id; break; }
    g_nmenu = 0;
    int offered = 0;
    uint8_t nv = oca_model_tts_voice_count(m);
    for (uint8_t k = 0; k < nv && k < OCA_VOICE_MAX && g_nmenu < (int)(sizeof g_menu / sizeof *g_menu); k++) {
        const oca_voice *v = oca_model_tts_voice(m, k);
        if (!v) continue;
        if (mine[0] && !strcmp(mine, v->id)) offered = 1;
        snprintf(g_voice_labels[k], sizeof g_voice_labels[k], "%s%s%s%s%s", v->label[0] ? v->label : v->id,
                 v->lang[0] ? " (" : "", v->lang, v->lang[0] ? ")" : "",
                 mine[0] && !strcmp(mine, v->id) ? "  \xe2\x9c\x93 current" : "");
        g_menu[g_nmenu++] = (menuitem){ g_voice_labels[k], ACT_VOICE0 + k };
    }
    const char *say = oca_model_tts_preview(m);
    /* One chosen before and not offered now is kept, and read as none chosen. */
    if (mine[0] && !offered) snprintf(g_voice_title, sizeof g_voice_title, "Read-aloud voice \xe2\x80\x94 automatic: yours is not offered now");
    else if (say && say[0]) snprintf(g_voice_title, sizeof g_voice_title, "Read-aloud voice \xe2\x80\x94 each says \"%s\"", say);
    else               snprintf(g_voice_title, sizeof g_voice_title, "Read-aloud voice");
}

/* The spans a summary can cover (PROTOCOL.md SUMMARIZE). */
static uint64_t g_sum_thread_cid, g_sum_thread_root;   /* the thread open when the spans were offered */
static void menu_build_summary_span(void) {
    g_nmenu = 0;
    if (g_sum_thread_root) g_menu[g_nmenu++] = (menuitem){ "This thread", ACT_SUM_THREAD };
    g_menu[g_nmenu++] = (menuitem){ "Unread",            ACT_SUM_UNREAD };
    g_menu[g_nmenu++] = (menuitem){ "Today",             ACT_SUM_TODAY };
    g_menu[g_nmenu++] = (menuitem){ "Since yesterday",   ACT_SUM_DAILY };
    g_menu[g_nmenu++] = (menuitem){ "Last 7 days",       ACT_SUM_WEEK };
    g_menu[g_nmenu++] = (menuitem){ "Custom date range", ACT_SUM_RANGE };
}

/* ---- sidebar (shared with the GUI via the core) ----------------------------
 * Grouping, filtering, sorting and collapse come from oca_model_sidebar so this
 * frontend and the Win32 one cannot disagree about what belongs where (ARCH-74);
 * sidebar.h makes this client's rows of them. */
static oca_sidebar_opts g_sb;             /* per-section sort/filter/collapse */
static int g_sb_hdr = -1;                /* if >=0, a section header is the selection */
static int g_sb_loaded;                  /* synced prefs folded in once */

/* Sidebar prefs ride the daemon's per-(user, client_type) settings bucket, the
 * same mechanism the GUI uses — separate buckets by design, so a terminal and a
 * window can keep different sidebar shapes (CLIENT.md §3). */
static void sidebar_opts_save(oca_client *cl) {
    oca_client_save_sidebar(cl, &g_sb);
}
static void sidebar_opts_load(const oca_model *m) {
    oca_sidebar_opts_load(&g_sb, m);
}

/* A person's channel colours (oca_chan_colors): this client's own, under
 * `colors` in its own bucket, so the GUI's are not these. Read whenever the
 * stored value changes (colors_sync). */
#define COLORS_SETTING_KEY "colors"
static oca_chan_colors g_colors;
static char           g_colors_seen[OCW_SETTING_VALUE_MAX];
/* The GUI's eight, on its dark theme, each drawn as the 256-colour cell nearest it. */
static const uint32_t TUI_CHAN_RGB[OCA_CHAN_COLOR_COUNT] = { 0x60A5FA, 0x818CF8, 0xA78BFA, 0xF472B6, 0x2DD4BF, 0x22D3EE, 0x94A3B8, 0xC8946A };
static tk_attr g_chan_cell[OCA_CHAN_COLOR_COUNT];       /* found as the client starts (colors_start) */
static const char *const TUI_CHAN_COLOR_NAME[OCA_CHAN_COLOR_COUNT] = {
    "Blue", "Indigo", "Violet", "Pink", "Teal", "Cyan", "Slate", "Brown" };
static char g_color_labels[OCA_CHAN_COLOR_COUNT + 1][32];

static void colors_start(void) { for (int i = 0; i < OCA_CHAN_COLOR_COUNT; i++) g_chan_cell[i] = tk_theme_nearest256(TUI_CHAN_RGB[i]); }

static void colors_sync(const oca_model *m) {
    const char *v = m ? oca_model_setting((oca_model *)m, COLORS_SETTING_KEY) : NULL;
    if (!v) v = "";
    if (!strcmp(v, g_colors_seen)) return;
    snprintf(g_colors_seen, sizeof g_colors_seen, "%s", v);
    oca_chan_colors_parse(&g_colors, v);
}
static uint8_t chan_color(const oca_channel *c) {
    return (c && c->kind != OCW_CHANNEL_KIND_DM) ? oca_chan_color_of(&g_colors, c->channel_id) : 0;
}
/* "Mute...": the "Pause notifications" durations, and a mute with no end
 * (REQ-137), labelled and timed as the desktop client's. */
static void menu_build_mute(void) {
    g_nmenu = 0;
    g_menu[g_nmenu++] = (menuitem){ "For 30 minutes",          ACT_MUTE_30 };
    g_menu[g_nmenu++] = (menuitem){ "For 1 hour",              ACT_MUTE_60 };
    g_menu[g_nmenu++] = (menuitem){ "For 2 hours",             ACT_MUTE_120 };
    g_menu[g_nmenu++] = (menuitem){ "Until tomorrow",          ACT_MUTE_TOMORROW };
    g_menu[g_nmenu++] = (menuitem){ "Until I turn it back on", ACT_MUTE_FOREVER };
}
/* 09:00 tomorrow, from the local clock, through the core's one function. */
static uint32_t tui_mute_until_tomorrow(void) {
    time_t now = ocs_clock_wall_s(); struct tm tv;
    if (!ocs_localtime_r(&now, &tv)) return 24u * 60u;
    return oca_minutes_until_local(tv.tm_hour, tv.tm_min, 9, 0, 1);
}

/* The Colour menu: the eight, then None, the one in force marked. */
static void menu_build_colors(uint8_t now) {
    g_nmenu = 0;
    for (int k = 1; k <= OCA_CHAN_COLOR_COUNT; k++) {
        snprintf(g_color_labels[k], sizeof g_color_labels[k], "%s%s", TUI_CHAN_COLOR_NAME[k - 1], now == k ? "  \xe2\x9c\x93" : "");
        g_menu[g_nmenu++] = (menuitem){ g_color_labels[k], ACT_COLOR0 + k };
    }
    snprintf(g_color_labels[0], sizeof g_color_labels[0], "None%s", now ? "" : "  \xe2\x9c\x93");
    g_menu[g_nmenu++] = (menuitem){ g_color_labels[0], ACT_COLOR0 };
}

/* Marker + name for a channel row, e.g. "# general", "@alice", "\U0001F512 secret". */
static void sidebar_label(const oca_model *m, const oca_channel *c, char *buf, size_t cap) {
    if (c->kind == OCW_CHANNEL_KIND_DM) {
        const char *pn = oca_model_user_name(m, c->peer_id);
        /* The self-DM keeps the account name and gains a dim "you" tag, as the
         * GUI does — never "you" in place of the name. */
        /* A presence glyph, not an "@": the marker for a person is the person's
         * state, matching the GUI's avatar + presence dot. */
        uint8_t pr = oca_model_presence_of(m, c->peer_id);
        const char *dot = pr == OCW_PRESENCE_ONLINE ? "\xe2\x97\x8f"       /* ● */
                        : pr == OCW_PRESENCE_AWAY   ? "\xe2\x97\x91"       /* ◑ */
                                                   : "\xe2\x97\x8b";      /* ○ */
        /* An encrypted DM is marked with a lock after the presence glyph. */
        const char *lock = c->e2e ? "\xf0\x9f\x94\x92 " : "";   /* 🔒 */
        if (c->peer_id == m->user_id && pn[0]) snprintf(buf, cap, "%s %s%s  you", dot, lock, pn);
        else snprintf(buf, cap, "%s %s%s", dot, lock, pn[0] ? pn : "dm");
    } else if (c->kind == OCW_CHANNEL_KIND_SEARCH) {
        /* A search channel: what its query finds (SEARCH-CHANNELS.md). */
        snprintf(buf, cap, "? %s", c->name ? c->name : "…");
    } else if (c->is_public) {
        snprintf(buf, cap, "# %s", c->name ? c->name : "…");
    } else {
        snprintf(buf, cap, "\xf0\x9f\x94\x92 %s", c->name ? c->name : "…");  /* 🔒 */
    }
}

/* Locate the current selection's display-row index (header or channel==focus). */
static int sidebar_cursor(const ocui_sb_row *rows, int n, size_t focus) {
    for (int i = 0; i < n; i++) {
        if (g_sb_hdr >= 0) { if (rows[i].header && rows[i].group == g_sb_hdr) return i; }
        else if (!rows[i].header && rows[i].idx == focus) return i;
    }
    return 0;
}

/* Move the selection to display row i, updating focus / g_sb_hdr accordingly. */
static void sidebar_select(const ocui_sb_row *rows, int i, size_t *focus) {
    if (rows[i].header) g_sb_hdr = rows[i].group;
    else { g_sb_hdr = -1; *focus = rows[i].idx; }
}

/* What changed in the encrypted DMs since the last frame, said once on the
 * status row; and the DM just asked for, or accepted, selected as it arrives.
 * The invitation the launcher offers is the first still waiting. */
static void e2e_watch(oca_model *m, size_t *focus) {
    if (m->pdm_refused_seq != g_e2e_refused_seen) {
        g_e2e_refused_seen = m->pdm_refused_seq;
        snprintf(g_e2e_note, sizeof g_e2e_note, "An encrypted conversation with %s could not be opened "
                 "(they may not be signed in).", peer_name(m, m->pdm_refused_peer));
        if (g_dm_asked_e2e && g_dm_asked == m->pdm_refused_peer) g_dm_asked = 0;
    }
    g_e2e_invite = 0;
    for (size_t i = 0; i < m->n_pdms; i++) {
        const oca_pdm_view *v = &m->pdms[i];
        if (v->state == OCA_PDM_EV_INVITED && !g_e2e_invite) g_e2e_invite = v->id;
        if (g_dm_asked && g_dm_asked_e2e && v->peer == g_dm_asked && v->state == OCA_PDM_EV_OPENING) {
            g_select_cid = v->id;
            g_dm_asked = 0;
        }
        int k = -1, freek = -1;
        for (int j = 0; j < OCA_PDM_VIEW_MAX; j++) {
            if (g_e2e_said[j].id == v->id) k = j;
            if (!g_e2e_said[j].id && freek < 0) freek = j;
        }
        if (k < 0 && freek >= 0) { k = freek; g_e2e_said[k].id = v->id; g_e2e_said[k].state = 0; }
        if (k < 0 || g_e2e_said[k].state == v->state) continue;
        g_e2e_said[k].state = v->state;
        const char *who = peer_name(m, v->peer);
        if (v->state == OCA_PDM_EV_INVITED)
            snprintf(g_e2e_note, sizeof g_e2e_note, "%s asks for an end-to-end encrypted conversation: accept on "
                     "this device or decline (Ctrl+K).", who);
        else if (v->state == OCA_PDM_EV_KEY_CHANGED)
            snprintf(g_e2e_note, sizeof g_e2e_note, "%s's device key changed: compare the safety words.", who);
        else if (v->state == OCA_PDM_EV_ENDED)
            snprintf(g_e2e_note, sizeof g_e2e_note, "The encrypted conversation with %s ended (%s).", who,
                     e2e_end_text(v->reason));
    }
    for (int j = 0; j < OCA_PDM_VIEW_MAX; j++)
        if (g_e2e_said[j].id && !oca_model_pdm(m, g_e2e_said[j].id)) g_e2e_said[j].id = 0;
    /* An ordinary DM is the 1:1 one with that person that is not encrypted. */
    for (size_t i = 0; g_dm_asked && !g_dm_asked_e2e && i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind == OCW_CHANNEL_KIND_DM && !c->e2e && !c->n_peers && c->peer_id == g_dm_asked) {
            g_select_cid = c->channel_id;
            g_dm_asked = 0;
        }
    }
    for (size_t i = 0; g_select_cid && i < m->n_channels; i++)
        if (m->channels[i].channel_id == g_select_cid && !m->channels[i].forgotten) {
            *focus = i;
            g_sb_hdr = -1;
            g_select_cid = 0;
        }
}

/* Forget the ended (or unreadable) encrypted DM `cid`: its texts are wiped and
 * its row leaves the sidebar, so the focus moves to the first row left. */
static void e2e_forget(oca_model *m, uint64_t cid, size_t *focus) {
    oca_model_pdm_forget(m, cid);
    if (*focus >= m->n_channels || m->channels[*focus].channel_id != cid) return;
    ocui_sb_row rows[256];
    int nrows = ocui_sidebar_build(m, &g_sb, rows, 256);
    for (int i = 0; i < nrows; i++)
        if (!rows[i].header) { *focus = rows[i].idx; g_sb_hdr = -1; return; }
}

/* Do the encrypted-DM action `id` (accept or decline the invitation offered, or
 * an action on the channel `cid`); 0 when `id` is not one. */
static int e2e_act(oca_client *cl, int id, uint64_t cid, size_t *focus) {
    if (id == ACT_PDM_ACCEPT && g_e2e_invite) {
        oca_client_pdm_accept(cl, g_e2e_invite);
        g_select_cid = g_e2e_invite;   /* its channel comes as any channel does */
        g_e2e_note[0] = '\0';
    } else if (id == ACT_PDM_DECLINE && g_e2e_invite) {
        oca_client_pdm_decline(cl, g_e2e_invite);
        g_e2e_note[0] = '\0';
    }
    else if (id == ACT_PDM_TRUST && cid)  oca_client_pdm_trust(cl, cid);
    else if (id == ACT_PDM_CLOSE && cid)  oca_client_pdm_close(cl, cid);
    else if (id == ACT_PDM_FORGET && cid) e2e_forget((oca_model *)oca_client_model(cl), cid, focus);
    else return id == ACT_PDM_ACCEPT || id == ACT_PDM_DECLINE;
    return 1;
}

/* "New direct message": a people picker, the launcher's filtered list over the
 * roster (not yourself, not anyone disabled), with an "End-to-end encrypted"
 * box in its title that Space ticks. An item's id is its place in g_dmp_uid. */
#define DMP_MAX 512
static tk_pal_item g_dmp_items[DMP_MAX];
static uint64_t    g_dmp_uid[DMP_MAX];
static char        g_dmp_name[DMP_MAX][64];
static int         g_dmp_e2e;
static char        g_dmp_title[64];

static void dmp_title(void) {
    snprintf(g_dmp_title, sizeof g_dmp_title, "New direct message  [%s] End-to-end encrypted",
             g_dmp_e2e ? "x" : " ");
}
static void dmp_open(tk_palette *p, const oca_model *m) {
    int n = 0;
    for (size_t i = 0; i < m->n_users && n < DMP_MAX; i++) {
        const oca_member *u = &m->users[i];
        if (u->user_id == m->user_id || u->disabled || !u->name[0]) continue;
        snprintf(g_dmp_name[n], sizeof g_dmp_name[n], "%s", u->name);
        g_dmp_uid[n] = u->user_id;
        g_dmp_items[n] = (tk_pal_item){ "People  \xc2\xb7  Space: encrypted", g_dmp_name[n], NULL, NULL, n };
        n++;
    }
    g_dmp_e2e = 0;
    dmp_title();
    p->title = g_dmp_title;
    tk_palette_set(p, g_dmp_items, n);
}

/* "Add people" to a DM: the same list, less those in it and those chosen, one
 * at a time; then whether they see what was said before. */
static uint64_t g_dma_cid, g_dma_uid[OCW_MAX_GROUP_DM];
static int      g_dma_n;
static char     g_dma_title[80];
static int dma_in(const oca_channel *c, uint64_t uid) {
    if (uid == c->peer_id) return 1;
    for (int i = 0; i < c->n_peers; i++) if (c->peers[i] == uid) return 1;
    for (int i = 0; i < g_dma_n; i++) if (g_dma_uid[i] == uid) return 1;
    return 0;
}
static int dma_open(tk_palette *p, const oca_model *m, uint64_t cid) {
    const oca_channel *c = oca_model_channel((oca_model *)m, cid);
    if (!c || oca_model_dm_room(m, c) <= g_dma_n) return 0;
    int n = 0;
    for (size_t i = 0; i < m->n_users && n < DMP_MAX; i++) {
        const oca_member *u = &m->users[i];
        if (u->user_id == m->user_id || u->disabled || !u->name[0] || dma_in(c, u->user_id)) continue;
        snprintf(g_dmp_name[n], sizeof g_dmp_name[n], "%s", u->name);
        g_dmp_uid[n] = u->user_id;
        g_dmp_items[n] = (tk_pal_item){ "People", g_dmp_name[n], NULL, NULL, n };
        n++;
    }
    g_dma_cid = cid;
    snprintf(g_dma_title, sizeof g_dma_title, "Add people to the conversation (%d chosen)", g_dma_n);
    p->title = g_dma_title;
    tk_palette_set(p, g_dmp_items, n);
    return 1;
}
static void menu_build_dma(const oca_model *m) {
    const oca_channel *c = oca_model_channel((oca_model *)m, g_dma_cid);
    g_nmenu = 0;
    g_menu[g_nmenu++] = (menuitem){ "Add: they see earlier messages", ACT_DM_ADD_FULL };
    g_menu[g_nmenu++] = (menuitem){ "Add: they see only from now",    ACT_DM_ADD_NOW };
    if (c && oca_model_dm_room(m, c) > g_dma_n) g_menu[g_nmenu++] = (menuitem){ "Choose someone else too", ACT_DM_ADD_MORE };
    snprintf(g_dma_title, sizeof g_dma_title, "Add %d %s to the conversation", g_dma_n, g_dma_n == 1 ? "person" : "people");
}
/* Those people have a conversation already: it is opened, and said. */
static void dm_exists_tick(const oca_model *m) {
    static const oca_model *of;
    static uint32_t seen;
    if (of != m) { of = m; seen = m->dm_exists_seq; return; }
    if (m->dm_exists_seq == seen) return;
    seen = m->dm_exists_seq;
    g_select_cid = m->dm_exists;
    snprintf(g_closed_note, sizeof g_closed_note, "You already have a conversation with these people.");
}

/* "Bookmarks": the channel's, title and address, in order. An http or https
 * one opens in the browser; a permalink is shown by its address, as the
 * terminal shows a link in a message. */
static tk_pal_item g_bmp_items[OCW_MAX_BOOKMARKS];
static char        g_bmp_addr[OCW_MAX_BOOKMARKS][OCW_MAX_BOOKMARK_ADDRESS + 1];
static char        g_bmp_title[OCW_MAX_BOOKMARKS][OCW_MAX_BOOKMARK_TITLE + 1];
static int bmp_open(tk_palette *p, const oca_model *m, uint64_t cid) {
    const oca_channel *c = oca_model_channel((oca_model *)m, cid);
    int n = 0;
    for (uint16_t i = 0; c && i < c->n_bookmarks && n < (int)OCW_MAX_BOOKMARKS; i++) {
        snprintf(g_bmp_title[n], sizeof g_bmp_title[n], "%s", c->bookmarks[i].title);
        snprintf(g_bmp_addr[n], sizeof g_bmp_addr[n], "%s", c->bookmarks[i].address ? c->bookmarks[i].address : "");
        g_bmp_items[n] = (tk_pal_item){ "Bookmarks", g_bmp_title[n], g_bmp_addr[n], NULL, n };
        n++;
    }
    p->title = "Bookmarks";
    tk_palette_set(p, g_bmp_items, n);
    return n;
}

/* Where the title's Summarize was drawn (x1 0: not drawn). */
static int g_sumbtn_x0, g_sumbtn_x1, g_sumbtn_y;

static void render(oca_client *cl, size_t focus, const char *composer,
                   size_t clen, int scroll, int help_open, int ac_idx,
                   int panel, int msg_sel, int mem_sel, uint64_t editing) {
    const oca_model *m = oca_client_model(cl);
    const tk_theme *th = tk_theme_active();
    int ch_act = (panel == 1), msg_act = (panel == 0 || panel == 2), mem_act = (panel == 3);
    int W = tk_term_width(), H = tk_term_height();
    tk_term_clear();
    if (W < 24 || H < 8) { tk_text(0, 0, W, " terminal too small ", TK_RED | TK_BOLD, TK_DEFAULT); tk_term_present(); return; }

    const oca_channel *fc = (focus < m->n_channels) ? &m->channels[focus] : NULL;
    g_ws_sender = m->ws_sender;
    const char *conn = m->authed ? "connected" : (m->connected ? "connecting…" : "offline");

    /* Header bar (row 0): workspace · you · presence · connection · unread. */
    int unread = 0;
    for (size_t i = 0; i < m->n_channels; i++) if (m->channels[i].unread > 0) unread += m->channels[i].unread;
    const char *me = m->user_id ? oca_model_user_name(m, m->user_id) : "";
    uint8_t pr = oca_model_presence_of(m, m->user_id);
    const char *dot = pr == OCW_PRESENCE_ONLINE ? "\xe2\x97\x8f" : pr == OCW_PRESENCE_AWAY ? "\xe2\x97\x90" : "\xe2\x97\x8b";
    char hdr[256];
    snprintf(hdr, sizeof hdr, " OpenChime · %.120s%s · %.48s %s · %s",
             active_label(), m->workspace_mode == OCW_WS_MODE_DEMO ? " (public demo, erased nightly)" : "",
             me[0] ? me : "…", dot, conn);
    tk_fill(0, 0, W, th->header_bg);
    tk_text(0, 0, W, hdr, th->fg | TK_BOLD, th->header_bg);
    /* Unread here, and — so a background workspace isn't invisible — a count of
     * what's waiting in the others (REQ-014). */
    int other = 0;
    for (int i = 0; i < g_nws; i++) if (i != g_active) other += ws_unread(&g_ws[i]);
    char u[64];
    if (unread && other)   snprintf(u, sizeof u, "%d unread · %d elsewhere ", unread, other);
    else if (unread)       snprintf(u, sizeof u, "%d unread ", unread);
    else if (other)        snprintf(u, sizeof u, "%d elsewhere ", other);
    else                   u[0] = '\0';
    if (u[0]) tk_text(W - (int)strlen(u) - 1, 0, W, u, th->accent2 | TK_BOLD, th->header_bg);
    /* The daemon's critical failures, to an owner or admin only (REQ-263): a
     * warning sign and how many nobody has acknowledged -- red -- or, all
     * acknowledged, how many still hold -- yellow. Left of the unread count. */
    int right = W - (u[0] ? (int)strlen(u) + 1 : 0);
    if (m->srvalerts_have && (m->srvalerts_unacked || m->srvalerts_current)) {
        char a[48];
        if (m->srvalerts_unacked) snprintf(a, sizeof a, "\xe2\x9a\xa0 %u alert%s ", m->srvalerts_unacked,
                                           m->srvalerts_unacked == 1 ? "" : "s");
        else snprintf(a, sizeof a, "\xe2\x9a\xa0 %u ongoing ", m->srvalerts_current);
        int aw = tk_str_width(a);
        int at = right - aw - 1;
        if (at > 0) tk_text(at, 0, W, a, (m->srvalerts_unacked ? TK_RED : TK_YELLOW) | TK_BOLD, th->header_bg);
        right = at;
    }
    /* Summaries made while you were away (REQ-310), left of those. */
    if (m->n_sum_notices) {
        char sb[48];
        snprintf(sb, sizeof sb, "\xe2\x9c\xa6 %zu ready ", m->n_sum_notices);
        int at = right - tk_str_width(sb) - 1;
        if (at > 0) tk_text(at, 0, W, sb, th->accent | TK_BOLD, th->header_bg);
    }

    /* Rows: header=0; panels=[1, H-3); status=H-3; composer=H-2; hint=H-1. */
    int panels_top = 1, panels_h = H - 4;
    if (panels_h < 3) panels_h = 3;
    int ch_w, mem_w, msg_x, msg_w;
    layout(W, &ch_w, &mem_w, &msg_x, &msg_w);

    /* Channels panel — grouped (public / DMs / private), each group foldable,
     * channels indented under their header. */
    tk_panel(0, panels_top, ch_w, panels_h, "Channels", ch_act);
    {
        ocui_sb_row rows[256];
        int nrows = ocui_sidebar_build(m, &g_sb, rows, 256);
        for (int r = 0, iy = panels_top + 1;
             r < nrows && iy < panels_top + panels_h - 1; r++, iy++) {
            int hdr_sel = rows[r].header && g_sb_hdr == rows[r].group;
            int chn_sel = !rows[r].header && g_sb_hdr < 0 && rows[r].idx == focus;
            int sel = hdr_sel || chn_sel;
            tk_attr bg = sel ? th->sel_bg : th->bg;
            tk_fill(iy, 1, ch_w - 1, bg);
            char label[160];
            if (rows[r].header) {
                /* Its unread count, so a folded one still speaks up; its sort and
                 * filter only while selected, so the modes are discoverable
                 * without cluttering every frame. */
                ocui_sidebar_header(&rows[r], &g_sb, hdr_sel, label, sizeof label);
                tk_attr hfg = sel ? (th->sel_fg | TK_BOLD) : (th->accent | TK_BOLD);
                tk_text(1, iy, ch_w - 1, label, hfg, bg);
            } else {
                const oca_channel *c = &m->channels[rows[r].idx];
                tk_attr fg = sel ? (th->sel_fg | TK_BOLD) : c->joined ? th->fg : th->muted;
                char title[96];
                sidebar_label(m, c, title, sizeof title);
                /* Two tiers, as the GUI draws them (oca_model_badge): a count for
                 * what is about you, bold for any other unread. */
                int bn = 0, bdot = 0;
                oca_model_badge(m, c, &bn, &bdot);
                if (bn > 0) snprintf(label, sizeof label, "  %s (%d)", title, bn);
                else        snprintf(label, sizeof label, "  %s", title);
                if ((bn > 0 || bdot) && !sel) fg |= TK_BOLD;
                tk_text(1, iy, ch_w - 1, label, fg, bg);
                uint8_t cc = chan_color(c);                 /* its colour, before the name */
                if (cc && ch_w > 4) tk_term_set_cell(2, iy, 0x25CF, g_chan_cell[cc - 1], bg);
            }
        }
    }

    /* Messages panel (title = channel, or the open overlay). */
    char mt[120];
    if (m->roster_open)          snprintf(mt, sizeof mt, "members");
    else if (m->search_open)     snprintf(mt, sizeof mt, "search");
    else if (m->reactlist_open)  snprintf(mt, sizeof mt, "reactions");
    else if (m->voterlist_open)  snprintf(mt, sizeof mt, "votes");
    else if (m->prefs_open)      snprintf(mt, sizeof mt, "notifications");
    else if (m->weblist_open)    snprintf(mt, sizeof mt, "webhooks");
    else if (m->thread_open)     snprintf(mt, sizeof mt, "thread · #%s", fc && fc->name ? fc->name : "…");
    else if (fc && fc->kind == OCW_CHANNEL_KIND_DM) {
        /* An encrypted DM is the same title behind a lock. */
        const char *pn = oca_model_user_name(m, fc->peer_id);
        /* And until when they are out of office (REQ-122), where they are. */
        char oo[sizeof " \xc2\xb7 " - 1 + 96] = "";   /* the separator and the label */
        const oca_member *om = oca_model_ooo_active(m, fc->peer_id, ocs_clock_wall_ms());
        if (om) { char ol[96]; oca_model_ooo_label(om, ol, sizeof ol); snprintf(oo, sizeof oo, " \xc2\xb7 %s", ol); }
        snprintf(mt, sizeof mt, "%s@%s%s", fc->e2e ? "\xf0\x9f\x94\x92 " : "", pn[0] ? pn : "dm", oo);
    } else if (fc && !fc->is_public)
        snprintf(mt, sizeof mt, "%s\xf0\x9f\x94\x92 %s", chan_color(fc) ? "  " : "",
                 fc->name ? fc->name : "…");  /* 🔒 private */
    else if (fc)                 snprintf(mt, sizeof mt, "%s#%s", chan_color(fc) ? "  " : "", fc->name ? fc->name : "…");
    else                         snprintf(mt, sizeof mt, "no channel");
    tk_panel(msg_x, panels_top, msg_w, panels_h, mt, msg_act);
    {   /* The channel's colour before its name, in the two cells left for it. */
        int plain = !(m->roster_open || m->search_open || m->reactlist_open || m->voterlist_open ||
                      m->prefs_open || m->weblist_open || m->thread_open);
        uint8_t cc = plain ? chan_color(fc) : 0;
        if (cc && msg_w > 8) tk_term_set_cell(msg_x + 3, panels_top, 0x25CF, g_chan_cell[cc - 1], th->bg);
    }
    /* Summarize, at the right of the conversation's title (REQ-310): a click
     * offers the spans, as the launcher's "Summarize" does. */
    g_sumbtn_x0 = g_sumbtn_x1 = 0;
    if (fc && !fc->e2e && oca_model_summarize_available(m) &&
        !(m->thread_open || m->search_open || m->roster_open || m->reactlist_open || m->voterlist_open || m->prefs_open || m->weblist_open)) {
        static const char LABEL[] = " Summarize \xe2\x96\xbe ";
        int lw = tk_str_width(LABEL), lx = msg_x + msg_w - 2 - lw;
        if (lx > msg_x + tk_str_width(mt) + 6) {
            const tk_theme *bth = tk_theme_active();
            tk_text(lx, panels_top, lx + lw, LABEL, bth->accent, bth->bg);
            g_sumbtn_x0 = lx; g_sumbtn_x1 = lx + lw; g_sumbtn_y = panels_top;
        }
    }
    {
        int ix = msg_x + 1, iy = panels_top + 1, iw = msg_w - 2, ih = panels_h - 2;
        int normal = !(m->thread_open || m->search_open || m->roster_open || m->reactlist_open || m->voterlist_open || m->prefs_open || m->weblist_open);
        /* An encrypted DM's state on this device, on the rows above its messages. */
        if (ih > 1 && fc && fc->e2e &&
            !(m->search_open || m->roster_open || m->reactlist_open || m->voterlist_open || m->prefs_open || m->weblist_open)) {
            char line[400];
            tk_attr efg;
            rows_t er = {0};
            e2e_status((oca_model *)m, fc, line, sizeof line, &efg);
            wrap_words_push(&er, line, efg, iw, 2);
            for (size_t i = 0; i < er.n && ih > 1; i++, iy++, ih--)
                tk_text(ix, iy, ix + iw, er.v[i].s, er.v[i].fg, th->bg);
            rows_free(&er);
        }
        if (ih > 0 && (fc || !normal)) {
            rows_t rows = {0};
            if (m->roster_open)         build_roster_rows(&rows, m, iw);
            else if (m->search_open)    build_search_rows(&rows, m, iw);
            else if (m->reactlist_open) build_reactlist_rows(&rows, m, iw);
            else if (m->voterlist_open) build_voterlist_rows(&rows, m, iw);
            else if (m->prefs_open)     build_prefs_rows(&rows, m, iw);
            else if (m->weblist_open)   build_webhooks_rows(&rows, m, iw);
            else if (m->thread_open)    build_thread_rows(&rows, m, fc, m->user_id, iw);
            else                        build_rows(&rows, m, fc, m->user_id, iw);
            int total = (int)rows.n, end;
            /* The reply a jump to a date found, in the thread it was found in. */
            int thr_mark = (m->thread_open && g_thread_mark >= 0 && g_thread_mark_root == m->thread_parent)
                         ? g_thread_mark : -1;
            if (thr_mark >= 0) {                          /* keep the found reply visible */
                int last = -1;
                for (int i = 0; i < total; i++) if (rows.v[i].mi == thr_mark) last = i;
                end = (last < 0) ? total : last + 1;
                if (end < ih) end = ih;
                if (end > total) end = total;
            } else if (panel == 2 && normal && msg_sel >= 0) {   /* keep the selection visible */
                int last = -1;
                for (int i = 0; i < total; i++) if (rows.v[i].mi == msg_sel) last = i;
                end = (last < 0) ? total : last + 1;
                if (end < ih) end = ih;
                if (end > total) end = total;
            } else {
                end = total - scroll;
                if (end > total) end = total;
                if (end < 0) end = 0;
            }
            int start = end - ih;
            if (start < 0) start = 0;
            int y = iy + (ih - (end - start));
            for (int i = start; i < end; i++, y++) {
                int selrow = (panel == 2 && normal && rows.v[i].mi >= 0 && rows.v[i].mi == msg_sel) ||
                             (thr_mark >= 0 && rows.v[i].mi == thr_mark);
                tk_attr bg = selrow ? th->sel_bg : th->bg;
                if (selrow) tk_fill(y, ix, ix + iw, bg);
                tk_text(ix, y, ix + iw, rows.v[i].s, selrow ? (th->sel_fg | TK_BOLD) : rows.v[i].fg, bg);
            }
            rows_free(&rows);
        }
    }

    /* Members panel (roster + presence), on wide terminals. */
    if (mem_w) {
        int mx = msg_x + msg_w;
        tk_panel(mx, panels_top, mem_w, panels_h, "Members", mem_act);
        size_t *ord = malloc((m->n_users ? m->n_users : 1) * sizeof *ord), np = 0;
        size_t no = ord ? mem_order(m, ord, m->n_users, &np) : 0;
        for (size_t oi = 0, iy = panels_top + 1; oi < no && (int)iy < panels_top + panels_h - 1; oi++, iy++) {
            size_t i = oi;   /* the position in the panel, which the selection counts */
            const oca_member *u = &m->users[ord[oi]];
            if (oi == np) {   /* the agents, below the people, under their own heading */
                tk_text(mx + 1, (int)iy, mx + mem_w - 1, "Agents", th->muted | TK_BOLD, th->bg);
                if ((int)++iy >= panels_top + panels_h - 1) break;
            }
            if (u->agent) {
                int asel = (mem_act && (int)i == mem_sel);
                if (asel) tk_fill((int)iy, mx + 1, mx + mem_w - 1, th->sel_bg);
                char al[160]; snprintf(al, sizeof al, "  %s [Agent]", u->name[0] ? u->name : "?");
                tk_text(mx + 1, (int)iy, mx + mem_w - 1, al, asel ? (th->sel_fg | TK_BOLD) : th->fg, asel ? th->sel_bg : th->bg);
                continue;
            }
            uint8_t p = oca_model_presence_of(m, u->user_id);
            const char *d = p == OCW_PRESENCE_ONLINE ? "\xe2\x97\x8f" : p == OCW_PRESENCE_AWAY ? "\xe2\x97\x90" : "\xe2\x97\x8b";
            int sel = (mem_act && (int)i == mem_sel);
            tk_attr bg = sel ? th->sel_bg : th->bg;
            tk_attr col = sel ? (th->sel_fg | TK_BOLD)
                           : u->disabled ? th->muted
                           : p == OCW_PRESENCE_ONLINE ? th->presence_on : p == OCW_PRESENCE_AWAY ? th->presence_away : th->fg;
            const char *role = u->role == OCW_ROLE_OWNER ? " *" : u->role == OCW_ROLE_ADMIN ? " +" : "";
            /* Out of office (REQ-122): "Out of office until 3 Dec" after the
             * name, the words every other place uses. */
            char oo[112] = "";
            if (oca_model_ooo_active(m, u->user_id, ocs_clock_wall_ms())) {
                char ol[96]; oca_model_ooo_label(u, ol, sizeof ol);
                snprintf(oo, sizeof oo, " (%s)", ol);
            }
            char line[288]; snprintf(line, sizeof line, "%s %s%s%s", d, u->name[0] ? u->name : "?", role, oo);
            if (sel) tk_fill((int)iy, mx + 1, mx + mem_w - 1, bg);
            tk_text(mx + 1, (int)iy, mx + mem_w - 1, line, col, bg);
        }
        free(ord);
    }

    /* Row H-3: the autocomplete suggestion strip when completing, else the status
     * line (last status/error + typing indicator). */
    tk_fill(H - 3, 0, W, TK_DEFAULT);
    ac_cand cands[16]; int rs, nc = 0;
    /* A `/` that begins the text: the apps' commands here, asked for once. */
    if (clen > 0 && composer[0] == '/' && focus < m->n_channels) {
        static uint64_t asked;
        uint64_t ch = m->thread_open ? m->thread_channel : m->channels[focus].channel_id;
        if (ch != asked && !(m->app_cmds_have && m->app_cmds_channel == ch)) { asked = ch; oca_client_app_commands(cl, ch); }
    }
    if (clen > 0) nc = (int)oca_complete(m, composer, cands, 16, &rs, NULL);
    if (nc > 0) {
        int active = ((ac_idx % nc) + nc) % nc;
        int cx = tk_text(0, H - 3, W, " \xe2\x96\xb8 ", TK_CYAN | TK_BOLD, TK_DEFAULT);   /* ▸ */
        for (int i = 0; i < nc && cx < W - 2; i++) {
            char item[120];
            int ag = cands[i].repl[0] == '@' && oca_model_user_is_agent(m, oca_model_user_id(m, cands[i].repl + 1));
            snprintf(item, sizeof item, "%s%s", cands[i].disp, ag ? " [Agent]" : "");
            tk_attr fg = (i == active) ? TK_BLACK : TK_WHITE | TK_BOLD;
            tk_attr bg = (i == active) ? TK_CYAN : TK_DEFAULT;
            if (i == active) tk_term_set_cell(cx - 1, H - 3, ' ', fg, bg);
            cx = tk_text(cx, H - 3, W, item, fg, bg);
            if (i == active && cx < W) tk_term_set_cell(cx, H - 3, ' ', fg, bg);
            cx = tk_text(cx, H - 3, W, "  ", TK_DEFAULT, TK_DEFAULT);
        }
        tk_text(cx, H - 3, W, nc > 1 ? "(Tab cycles)" : "(Tab)", TK_BLACK | TK_BOLD, TK_DEFAULT);
    } else {
        /* The core reports the state; the TUI appends its own retry chord, since
         * the binding belongs to this frontend and not to the shared core. */
        const char *retry = (!m->connected && strstr(m->status, "reconnecting"))
                            ? "  (Ctrl+R to retry now)" : "";
        char st[260];
        snprintf(st, sizeof st, " %s%s%s", m->status[0] ? m->status : "", retry,
                 scroll > 0 ? "   [scrolled]" : "");
        /* A call, or who is calling, where the status is otherwise. */
        char callln[700];
        int in_line = ocui_call_line(&g_call, ocs_clock_wall_ms(), callln, sizeof callln) || ocui_call_invite_line(&g_call, callln, sizeof callln);
        int sx = tk_text(0, H - 3, W, in_line ? callln : st, in_line ? th->accent | TK_BOLD : th->muted, TK_DEFAULT);
        if (ocui_call_note(&g_call)[0]) {
            char cn[180];
            snprintf(cn, sizeof cn, "   %s", ocui_call_note(&g_call));
            sx = tk_text(sx, H - 3, W, cn, TK_YELLOW, TK_DEFAULT);
        }
        if (g_e2e_note[0]) {
            char pl[220];
            snprintf(pl, sizeof pl, "   \xf0\x9f\x94\x92 %s", g_e2e_note);
            sx = tk_text(sx, H - 3, W, pl, th->accent, TK_DEFAULT);
        }
        if (ocui_listen_status(&g_listen)[0]) {
            char ll[120];
            snprintf(ll, sizeof ll, "   %s", ocui_listen_status(&g_listen));
            sx = tk_text(sx, H - 3, W, ll, th->accent, TK_DEFAULT);
        }
        if (ocui_dictate_status(&g_dictate)[0]) {
            char dl[160];
            snprintf(dl, sizeof dl, "   %s", ocui_dictate_status(&g_dictate));
            sx = tk_text(sx, H - 3, W, dl, th->accent, TK_DEFAULT);
        }
        if (g_closed_note[0]) {
            char cl2[sizeof g_closed_note + 4];
            snprintf(cl2, sizeof cl2, "   %s", g_closed_note);
            sx = tk_text(sx, H - 3, W, cl2, TK_YELLOW, TK_DEFAULT);
        }
        if (g_bc_note[0]) {
            char bl[sizeof g_bc_note + 4];
            snprintf(bl, sizeof bl, "   %s", g_bc_note);
            sx = tk_text(sx, H - 3, W, bl, g_bc_ask[0] ? TK_YELLOW | TK_BOLD : th->accent, TK_DEFAULT);
        }
        if (m->n_sum_notices) {
            /* The newest summary made while you were away, until it is opened. */
            const oca_summary_notice *sn = &m->sum_notices[m->n_sum_notices - 1];
            char where[96], t[200], line[260];
            conv_where(m, sn->channel_id, where, sizeof where);
            oca_summary_notice_title(sn->status, sn->scope, sn->start_ms, sn->end_ms, where, t, sizeof t);
            snprintf(line, sizeof line, "   \xe2\x9c\xa6 %s \xc2\xb7 Ctrl+K to open", t);
            sx = tk_text(sx, H - 3, W, line, th->accent, TK_DEFAULT);
        }
        /* Before sending (REQ-122): the other person of this DM, or someone the
         * text mentions, is out of office -- until when, and what they said. */
        if (fc) {
            const oca_member *ou = oca_model_ooo_for_compose(m, fc->channel_id, composer,
                                                           ocs_clock_wall_ms());
            if (ou) {
                char ol[96], on[OCW_OOO_MESSAGE_MAX + 200];
                oca_model_ooo_label(ou, ol, sizeof ol);
                const char *until = strstr(ol, "until ");
                snprintf(on, sizeof on, "   %s is out of office %s%s%s", ou->name[0] ? ou->name : "they",
                         until ? until : "", ou->ooo_message[0] ? ": " : "", ou->ooo_message);
                sx = tk_text(sx, H - 3, W, on, TK_YELLOW, TK_DEFAULT);
            }
        }
        if (fc) {
            /* Where this person is writing: the open thread, whose replies the
             * composer sends, or the main scroll (REQ-121). */
            uint64_t tp[8];
            size_t nt = m->thread_open
                ? oca_model_typing(m, m->thread_channel, m->thread_parent, m->user_id, tp, 8)
                : oca_model_typing(m, fc->channel_id, 0, m->user_id, tp, 8);
            if (nt) {
                char tl[140];
                if (nt == 1) snprintf(tl, sizeof tl, "  ✎ %s is typing…", name_for(fc, tp[0]));
                else         snprintf(tl, sizeof tl, "  ✎ %zu people are typing…", nt);
                tk_text(sx, H - 3, W, tl, th->accent, TK_DEFAULT);
            }
        }
    }

    /* Composer (row H-2). Editing an existing message shows a distinct prompt.
     * In a channel kept to its managers and admins, for anyone else, the
     * sentence stands where the prompt would. */
    tk_fill(H - 2, 0, W, TK_DEFAULT);
    {
        uint64_t pcid = m->thread_open ? m->thread_channel : (focus < m->n_channels ? m->channels[focus].channel_id : 0);
        if (pcid && !editing && !oca_model_may_post(m, pcid)) {
            tk_text(0, H - 2, W, "Only this channel's managers and admins can post here.", th->muted, TK_DEFAULT);
            goto composer_done;
        }
    }
    int cx = editing ? tk_text(0, H - 2, W, "\xe2\x9c\x8e edit \xe2\x80\xba ", TK_YELLOW | TK_BOLD, TK_DEFAULT)
                     : tk_text(0, H - 2, W, "\xe2\x80\xba ", TK_GREEN | TK_BOLD, TK_DEFAULT);   /* › */
    if (m->thread_open && g_also_chan && !editing) {
        const oca_channel *ac = oca_model_channel((oca_model *)m, m->thread_channel);
        char also[96];
        if (ac && ac->kind != OCW_CHANNEL_KIND_DM && ac->name && ac->name[0]) snprintf(also, sizeof also, "[also #%s] ", ac->name);
        else snprintf(also, sizeof also, "[also to the conversation] ");
        cx = tk_text(cx, H - 2, W, also, th->accent | TK_BOLD, TK_DEFAULT);
    }
    cx = tk_text(cx, H - 2, W, composer, TK_DEFAULT, TK_DEFAULT);
    if (cx < W) tk_term_set_cell(cx, H - 2, ' ', TK_DEFAULT, TK_REVERSE);   /* cursor */
composer_done:;

    /* Context keybinding hint bar (row H-1), per focused panel — generated from
     * tuikit tk_binding tables (tk_help_footer) so the hints can't drift from the
     * keys. Phase 4 wires input matching to these same tables. */
    static const tk_binding KB_COMPOSER[] = {
        { TK_KEY_ENTER, 0, "Enter", "send", 1 }, { TK_KEY_ESC, 0, "Esc", "navigate", 1 },
        { TK_KEY_CTRL_F, 0, "Ctrl+F", "search", 1 }, { TK_KEY_CTRL_K, 0, "Ctrl+K", "actions", 1 },
        { 0, '?', "?", "help", 1 }, { TK_KEY_CTRL_Q, 0, "Ctrl+Q", "quit", 1 },
    };
    static const tk_binding KB_COMPOSER_THREAD[] = {
        { TK_KEY_ENTER, 0, "Enter", "reply", 1 }, { TK_KEY_CTRL_T, 0, "Ctrl+T", "also send to the channel", 1 },
        { TK_KEY_ESC, 0, "Esc", "navigate", 1 }, { TK_KEY_CTRL_K, 0, "Ctrl+K", "actions", 1 },
        { 0, '?', "?", "help", 1 }, { TK_KEY_CTRL_Q, 0, "Ctrl+Q", "quit", 1 },
    };
    static const tk_binding KB_CHANNELS[] = {
        { TK_KEY_ARROW_DOWN, 0, "↑↓", "select", 1 }, { TK_KEY_ENTER, 0, "Enter", "open", 1 },
        { 0, 's', "s", "sort", 1 }, { 0, 'f', "f", "filter", 1 },
        { 0, 'n', "n", "new", 1 }, { TK_KEY_TAB, 0, "Tab", "panel", 1 },
        { TK_KEY_ESC, 0, "Esc", "composer", 1 },
    };
    static const tk_binding KB_MESSAGES[] = {
        { TK_KEY_ARROW_DOWN, 0, "↑↓", "select", 1 }, { TK_KEY_ENTER, 0, "Enter", "actions", 1 },
        { 0, 't', "t", "thread", 1 }, { 0, 'r', "r", "react", 1 }, { 0, 'e', "e", "edit", 1 },
        { TK_KEY_TAB, 0, "Tab", "panel", 1 }, { TK_KEY_ESC, 0, "Esc", "composer", 1 },
    };
    static const tk_binding KB_MEMBERS[] = {
        { TK_KEY_ARROW_DOWN, 0, "↑↓", "select", 1 }, { TK_KEY_ENTER, 0, "Enter", "actions", 1 },
        { 0, 'n', "n", "new DM", 1 }, { TK_KEY_TAB, 0, "Tab", "panel", 1 },
        { TK_KEY_ESC, 0, "Esc", "composer", 1 },
    };
    tk_fill(H - 1, 0, W, th->footer_bg);
    if (help_open) {
        tk_text(0, H - 1, W, " press ? or Esc to close help ", th->fg, th->footer_bg);
    } else {
        const char *label; const tk_binding *kb; int kn;
        if      (panel == 1) { label = " Channels"; kb = KB_CHANNELS; kn = (int)(sizeof KB_CHANNELS / sizeof *KB_CHANNELS); }
        else if (panel == 2) { label = " Messages"; kb = KB_MESSAGES; kn = (int)(sizeof KB_MESSAGES / sizeof *KB_MESSAGES); }
        else if (panel == 3) { label = " Members";  kb = KB_MEMBERS;  kn = (int)(sizeof KB_MEMBERS  / sizeof *KB_MEMBERS);  }
        else if (m->thread_open) { label = "";      kb = KB_COMPOSER_THREAD; kn = (int)(sizeof KB_COMPOSER_THREAD / sizeof *KB_COMPOSER_THREAD); }
        else                 { label = "";          kb = KB_COMPOSER; kn = (int)(sizeof KB_COMPOSER / sizeof *KB_COMPOSER); }
        int hx = label[0] ? tk_text(0, H - 1, W, label, th->accent | TK_BOLD, th->footer_bg) : 0;
        tk_help_footer(H - 1, hx, W, kb, kn, th->muted, th->footer_bg);
    }

    if (help_open) draw_help(W, H);
}





/* The /storage overlay (REQ-214): usage, the active policy, and what
 * maintenance has reclaimed. Owner/admin only — a member's request is refused
 * server-side, which surfaces as an error line rather than an empty panel. */
static void draw_storage(const oca_model *m, int W, int H) {
    const tk_theme *th = tk_theme_active();
    if (!m->storage_have) {
        const char *e = "No report yet: owner/admin only.";
        tk_rect r = modal_frame(W, H, tk_str_width(e), 1, "Storage  ·  Esc closes");
        tk_text(r.x, r.y, r.x + r.w, e, th->muted, th->bg);
        tk_term_present();
        return;
    }
    const oca_storage_view *s = &m->storage;
    const uint64_t MBv = 1024 * 1024;

    struct { char t[128]; tk_attr c; } L[16];
    int n = 0;
#define SROW(col, ...) do { snprintf(L[n].t, sizeof L[n].t, __VA_ARGS__); L[n].c = (col); n++; } while (0)
    if (s->total_bytes == 0)   /* attachments in S3: no filesystem measured (CONFIG.md) */
        SROW(th->fg, "Disk         not measured (attachments in S3)");
    else
    SROW(s->under_pressure ? (TK_RED | TK_BOLD) : th->fg, "Disk         %llu MB free of %llu MB",
         (unsigned long long)(s->avail_bytes / MBv), (unsigned long long)(s->total_bytes / MBv));
    SROW(th->fg, "Attachments  %llu file(s), %llu MB",
         (unsigned long long)s->attach_count, (unsigned long long)(s->attach_bytes / MBv));
    if (s->under_pressure) SROW(TK_RED | TK_BOLD, "under pressure: reclaiming storage");
    SROW(th->bg, "%s", "");
    SROW(th->accent2 | TK_BOLD, "%s", "Policy");
    if (s->max_age_days) SROW(th->fg, "  attachments expire after %llu day(s)", (unsigned long long)s->max_age_days);
    else                 SROW(th->fg, "%s", "  attachments kept indefinitely");
    SROW(th->fg, "  eviction under pressure: %s", s->evict_enabled ? "on (oldest first)" : "off");
    SROW(th->fg, "  database reserve: %llu MB", (unsigned long long)(s->reserve_bytes / MBv));
    SROW(th->bg, "%s", "");
    SROW(th->accent2 | TK_BOLD, "%s", "Reclaimed so far");
    /* Evictions are the destructive reclaims; flag them in red once any happen. */
    SROW(s->rec_evicted ? (TK_RED | TK_BOLD) : th->fg, "  %llu abandoned   %llu expired   %llu evicted",
         (unsigned long long)s->rec_orphan, (unsigned long long)s->rec_expired, (unsigned long long)s->rec_evicted);
#undef SROW

    int cw = 0;
    for (int i = 0; i < n; i++) { int w = tk_str_width(L[i].t); if (w > cw) cw = w; }
    tk_rect r = modal_frame(W, H, cw, n, "Storage  ·  Esc closes");
    for (int i = 0; i < n && i < r.h; i++)
        tk_text(r.x, r.y + i, r.x + r.w, L[i].t, L[i].c, th->bg);
    tk_term_present();
}


/* My blocked people as menu items, each "Unblock <name>". */
static char g_unblock_labels[28][96];
static void menu_build_blocked(const oca_model *m) {
    g_nmenu = 0;
    for (uint16_t i = 0; i < m->n_blocks && g_nmenu < 28; i++) {
        const char *nm = oca_model_user_name((oca_model *)m, m->blocks[i]);
        snprintf(g_unblock_labels[g_nmenu], sizeof g_unblock_labels[g_nmenu], "Unblock %s",
                 nm && nm[0] ? nm : "someone");
        g_menu[g_nmenu] = (menuitem){ g_unblock_labels[g_nmenu], ACT_UNBLOCK0 + g_nmenu };
        g_nmenu++;
    }
}

/* Channels not visited in a while (oca_model_tidy_candidates), oldest first:
 * leave or mute them all, or leave one. */
static char g_tidy_labels[26][112];
static uint64_t g_tidy_ids[24];
static int g_n_tidy;
static void menu_build_tidy(const oca_model *m) {
    g_nmenu = 0;
    size_t n = oca_model_tidy_candidates(m, ocs_clock_wall_ms(), g_tidy_ids, 24);
    g_n_tidy = n > 24 ? 24 : (int)n;
    if (!g_n_tidy) {
        snprintf(g_tidy_labels[0], sizeof g_tidy_labels[0], "Nothing to tidy up: you have visited every channel this month");
        g_menu[g_nmenu++] = (menuitem){ g_tidy_labels[0], 0 };
        return;
    }
    snprintf(g_tidy_labels[0], sizeof g_tidy_labels[0], "Leave all %d", g_n_tidy);
    g_menu[g_nmenu++] = (menuitem){ g_tidy_labels[0], ACT_TIDY_LEAVE_ALL };
    snprintf(g_tidy_labels[1], sizeof g_tidy_labels[1], "Mute all %d", g_n_tidy);
    g_menu[g_nmenu++] = (menuitem){ g_tidy_labels[1], ACT_TIDY_MUTE_ALL };
    for (int i = 0; i < g_n_tidy; i++) {
        const oca_channel *ch = oca_model_channel((oca_model *)m, g_tidy_ids[i]);
        time_t t = (time_t)((ch ? ch->last_visit : 0) / 1000);
        struct tm tv;
        char day[40] = "";
        if (ocs_localtime_r(&t, &tv)) strftime(day, sizeof day, "%x", &tv);
        snprintf(g_tidy_labels[2 + i], sizeof g_tidy_labels[2 + i], "Leave #%.60s (last visited %s)",
                 ch && ch->name ? ch->name : "channel", day);
        g_menu[g_nmenu++] = (menuitem){ g_tidy_labels[2 + i], ACT_TIDY0 + i };
    }
}

/* The workspace's blocks, for an owner or admin: who blocks whom, and since. */
static void draw_blocks(const oca_model *m, int W, int H) {
    const tk_theme *th = tk_theme_active();
    if (!m->block_list_have || !m->n_block_list) {
        const char *e = !m->block_list_have ? "No list yet: owner/admin only." : "Nobody has blocked anyone.";
        tk_rect r = modal_frame(W, H, tk_str_width(e), 1, "Blocks  ·  Esc closes");
        tk_text(r.x, r.y, r.x + r.w, e, th->muted, th->bg);
        tk_term_present();
        return;
    }
    static char L[OCW_BLOCK_LIST_MAX][160];
    int n = 0, cw = 0;
    for (uint16_t i = 0; i < m->n_block_list && n < (int)OCW_BLOCK_LIST_MAX; i++, n++) {
        const ocw_block_entry *b = &m->block_list[i];
        const char *a = oca_model_user_name((oca_model *)m, b->blocker_id);
        const char *t = oca_model_user_name((oca_model *)m, b->blocked_id);
        time_t since = (time_t)(b->since_ms / 1000);
        char day[32] = "";
        const struct tm *tm = gmtime(&since);   /* the UI thread's alone */
        if (tm) strftime(day, sizeof day, "%Y-%m-%d", tm);
        snprintf(L[n], sizeof L[n], "%s blocks %s  since %s", a && a[0] ? a : "someone", t && t[0] ? t : "someone", day);
        int w = tk_str_width(L[n]);
        if (w > cw) cw = w;
    }
    tk_rect r = modal_frame(W, H, cw, n, "Blocks  ·  Esc closes");
    for (int i = 0; i < n && i < r.h; i++) tk_text(r.x, r.y + i, r.x + r.w, L[i], th->fg, th->bg);
    tk_term_present();
}

/* Calls (CALLS.md §1): the call history, newest first -- each call's subject,
 * when, how many were in it, and whether it was missed, recorded or has a
 * transcript -- with the selection's row marked. Enter opens its page. */
static void draw_calls(const oca_model *m, int W, int H, int sel) {
    const tk_theme *th = tk_theme_active();
    if (!m->call_hist_loaded || !m->n_call_hist) {
        const char *e = !m->call_hist_loaded ? "Loading…" : "No calls yet.";
        tk_rect r = modal_frame(W, H, tk_str_width(e), 1, "Calls  ·  Esc closes");
        tk_text(r.x, r.y, r.x + r.w, e, th->muted, th->bg);
        tk_term_present();
        return;
    }
    static char L[64][OCW_CALL_SUBJECT_MAX + 96];
    int n = 0, cw = 0;
    for (size_t i = 0; i < m->n_call_hist && n < 64; i++, n++) {
        const oca_call_hist_view *h = &m->call_hist[i];
        time_t t = (time_t)(h->started_at / 1000);
        char day[32] = "";
        const struct tm *tm = localtime(&t);   /* the UI thread's alone */
        if (tm) strftime(day, sizeof day, "%Y-%m-%d %H:%M", tm);
        snprintf(L[n], sizeof L[n], "%s  %s  %u %s%s%s%s%s", day, h->subject[0] ? h->subject : "Call",
                 (unsigned)h->n_people, h->n_people == 1 ? "person" : "people",
                 !h->ended_at ? "  · going on" : "",
                 (h->flags & OCW_CALL_HIST_MISSED) ? "  · missed" : "",
                 (h->flags & OCW_CALL_HIST_RECORDING) ? "  · recorded" : "",
                 (h->flags & OCW_CALL_HIST_TRANSCRIPT) ? "  · transcript" : "");
        int w = tk_str_width(L[n]) + 2;
        if (w > cw) cw = w;
    }
    tk_rect r = modal_frame(W, H, cw, n, "Calls  ·  Enter opens  ·  Esc closes");
    int top = sel >= r.h ? sel - r.h + 1 : 0;
    for (int i = top; i < n && i - top < r.h; i++) {
        int on = i == sel;
        tk_text(r.x, r.y + i - top, r.x + r.w, on ? "> " : "  ", th->accent, th->bg);
        tk_text(r.x + 2, r.y + i - top, r.x + r.w, L[i],
                (m->call_hist[i].flags & OCW_CALL_HIST_MISSED) ? th->err : on ? th->fg : th->muted, th->bg);
    }
    tk_term_present();
}

/* A call's page: who was in it and when, its recordings, and its transcript;
 * 'c' opens its chat, 'm' the transcript's next lines. */
static void draw_call_page(const oca_model *m, int W, int H, uint64_t id) {
    const tk_theme *th = tk_theme_active();
    const oca_call_page_view *p = m->call_page && m->call_page->call_id == id ? m->call_page : NULL;
    if (!p) {
        tk_rect r = modal_frame(W, H, 20, 1, "Call  ·  Esc closes");
        tk_text(r.x, r.y, r.x + r.w, "Loading…", th->muted, th->bg);
        tk_term_present();
        return;
    }
    enum { MAXL = 260 };
    static char L[MAXL][OCW_CALL_SUBJECT_MAX + 160];
    static int  dim[MAXL];
    int n = 0, cw = 0;
    #define LINE(d, ...) do { if (n < MAXL) { snprintf(L[n], sizeof L[n], __VA_ARGS__); dim[n] = (d); \
                              int w_ = tk_str_width(L[n]); if (w_ > cw) cw = w_; n++; } } while (0)
    if (oca_model_call(m, id) && !(m->in_call && m->call.call_id == id)) LINE(0, "This call is going on: j joins it.");
    LINE(1, "People");
    for (uint16_t i = 0; i < p->n_stays; i++) {
        const char *nm = oca_model_user_name((oca_model *)m, p->stays[i].user_id);
        char a[16] = "", b[16] = "now";
        time_t t1 = (time_t)(p->stays[i].joined_at / 1000), t2 = (time_t)(p->stays[i].left_at / 1000);
        const struct tm *tm = localtime(&t1);
        if (tm) strftime(a, sizeof a, "%H:%M", tm);
        if (p->stays[i].left_at && (tm = localtime(&t2))) strftime(b, sizeof b, "%H:%M", tm);
        LINE(0, "  %s  %s to %s", nm && nm[0] ? nm : "someone", a, b);
    }
    for (uint16_t i = 0; i < p->n_recordings; i++) {
        if (!i) LINE(1, "Recording");
        const ocw_call_recording *r = &p->recordings[i];
        const char *nm = oca_model_user_name((oca_model *)m, r->started_by);
        const char *st = r->state == OCW_CALL_REC_READY ? "ready" : r->state == OCW_CALL_REC_RECORDING ? "recording now"
                       : r->state == OCW_CALL_REC_PROCESSING ? "being made" : "could not be made";
        LINE(0, "  by %s  %u:%02u  %s%s", nm && nm[0] ? nm : "someone", r->duration_ms / 60000,
             (r->duration_ms / 1000) % 60, st, r->state == OCW_CALL_REC_READY ? " (in the call's chat: c)" : "");
    }
    if (p->has_transcript) {
        LINE(1, "Transcript");
        for (uint32_t i = 0; i < p->n_lines; i++) {
            const char *nm = oca_model_user_name((oca_model *)m, p->lines[i].speaker);
            LINE(0, "  %u:%02u %s: %s", p->lines[i].start_ms / 60000, (p->lines[i].start_ms / 1000) % 60,
                 nm && nm[0] ? nm : "someone", p->lines[i].text ? p->lines[i].text : "");
        }
        if (p->n_lines < p->n_lines_total) LINE(1, "  … %u more lines (m)", p->n_lines_total - p->n_lines);
    }
    #undef LINE
    char title[OCW_CALL_SUBJECT_MAX + 64];
    snprintf(title, sizeof title, "%s  ·  c chat  ·  Esc closes", p->subject[0] ? p->subject : "Call");
    if (cw > W - 6) cw = W - 6;
    tk_rect r = modal_frame(W, H, cw, n, title);
    for (int i = 0; i < n && i < r.h; i++) tk_text(r.x, r.y + i, r.x + r.w, L[i], dim[i] ? th->accent : th->fg, th->bg);
    tk_term_present();
}

/* The /audit overlay (REQ-251): administrative and security-relevant actions,
 * newest first. Owner/admin only — a member's request is refused server-side.
 * Denied and failed entries are drawn in red, since those are what an operator
 * is usually scanning for. */
static void draw_audit(const oca_model *m, int W, int H) {
    const tk_theme *th = tk_theme_active();
    if (!m->n_audit) {
        const char *e = m->audit_open ? "No entries, or you are not an admin." : "";
        tk_rect r = modal_frame(W, H, tk_str_width("No entries, or you are not an admin."),
                                1, "Audit log  ·  Esc closes");
        tk_text(r.x, r.y, r.x + r.w, e, th->muted, th->bg);
        tk_term_present();
        return;
    }
    static const char *FAM[] = { "?", "admin", "account", "security", "moder" };
    int want = (int)m->n_audit + 1;                       /* + a header row */
    tk_rect r = modal_frame(W, H, W, want > 22 ? 22 : want,
                            "Audit log  ·  newest first  ·  Esc closes");

    char hdr[256];
    snprintf(hdr, sizeof hdr, "%-12s %-8s %-22s %-14s %-16s %s",
             "when", "family", "action", "actor", "target", "detail");
    tk_text(r.x, r.y, r.x + r.w, hdr, th->accent2 | TK_BOLD, th->bg);

    int rows = r.h - 1;
    for (int i = 0; i < rows && (size_t)i < m->n_audit; i++) {
        const oca_audit_view *a = &m->audit[i];
        char when[32];
        time_t t = (time_t)(a->at_ms / 1000);
        struct tm tmv;
        ocs_localtime_r(&t, &tmv);
        strftime(when, sizeof when, g_cfg && g_cfg->time_24h ? "%m-%d %H:%M" : "%m-%d %I:%M%p", &tmv);

        char line[256];
        const char *fam = (a->family <= 4) ? FAM[a->family] : "?";
        snprintf(line, sizeof line, "%-12s %-8s %-22.22s %-14.14s %-16.16s %s",
                 when, fam, a->action,
                 a->actor_name[0] ? a->actor_name : "-",
                 a->target[0] ? a->target : "-",
                 a->detail);
        /* A denial or failure is what an operator scans for — make it findable. */
        tk_text(r.x, r.y + 1 + i, r.x + r.w, line,
                a->outcome ? th->fg : (TK_RED | TK_BOLD), th->bg);
    }
    tk_term_present();
}

/* The daemon's critical failures (REQ-263): newest first, those still holding
 * marked, the unacknowledged in red. Up/down selects; a acknowledges the one
 * selected, A every one; Esc closes. */
static void draw_alerts(const oca_model *m, int W, int H, int sel) {
    const tk_theme *th = tk_theme_active();
    const char *title = "Daemon alerts  ·  a acknowledge · A all · Esc closes";
    if (!m->n_srvalerts) {
        const char *e = m->srvalerts_have ? "Nothing has failed." : "Nothing to show, or you are not an admin.";
        tk_rect r = modal_frame(W, H, tk_str_width(title), 1, title);
        tk_text(r.x, r.y, r.x + r.w, e, th->muted, th->bg);
        return;
    }
    int want = (int)m->n_srvalerts * 2 + 1;
    tk_rect r = modal_frame(W, H, W, want > 22 ? 22 : want, title);
    char hdr[160];
    snprintf(hdr, sizeof hdr, "  %-12s %-9s %-6s %s", "last", "state", "times", "what");
    tk_text(r.x, r.y, r.x + r.w, hdr, th->accent2 | TK_BOLD, th->bg);
    int per = 2, shown = (r.h - 1) / per;
    int first = sel >= shown ? sel - shown + 1 : 0;
    for (int i = 0; i < shown && (size_t)(first + i) < m->n_srvalerts; i++) {
        const oca_srvalert_view *a = &m->srvalerts[first + i];
        char when[32];
        time_t t = (time_t)(a->last_ms / 1000);
        struct tm tmv;
        ocs_localtime_r(&t, &tmv);
        strftime(when, sizeof when, g_cfg && g_cfg->time_24h ? "%m-%d %H:%M" : "%m-%d %I:%M%p", &tmv);
        char line[256];
        snprintf(line, sizeof line, "%s %-12s %-9s %-6u %s%s", first + i == sel ? "\xe2\x96\xb8" : " ", when,
                 a->current ? "ongoing" : "stopped", a->count, a->key, a->acked ? "" : "  · not acknowledged");
        tk_attr fg = !a->acked ? (TK_RED | TK_BOLD) : a->current ? (TK_YELLOW | TK_BOLD) : th->fg;
        int y = r.y + 1 + i * per;
        tk_text(r.x, y, r.x + r.w, line, fg, th->bg);
        char msg[OCW_MAX_ALERT_MESSAGE + 8];
        snprintf(msg, sizeof msg, "    %s", a->message);
        tk_text(r.x, y + 1, r.x + r.w, msg, a->acked ? th->muted : th->fg, th->bg);
    }
}

/* Which topics of the open summary have their details closed. Kept for the
 * request it was shown for; a new summary starts with every topic open. */
static unsigned char *g_sum_closed;
static size_t        g_sum_closed_n;
static uint32_t      g_sum_closed_req;

static int sum_closed(const oca_model *m, size_t t) {
    if (g_sum_closed_req != m->summary_req || g_sum_closed_n != m->summary.n_topics) {
        free(g_sum_closed);
        g_sum_closed = calloc(m->summary.n_topics ? m->summary.n_topics : 1, 1);
        g_sum_closed_n = g_sum_closed ? m->summary.n_topics : 0;
        g_sum_closed_req = m->summary_req;
    }
    return t < g_sum_closed_n && g_sum_closed[t];
}

/* What can be selected in the summary, in order: each topic's heading, the
 * details of an open topic, then each item that needs attention. Entry `e` as
 * its topic and detail (-1 for the heading), or topic -1 and the item: 1, or 0
 * past the end. */
static int sum_entry(const oca_model *m, int e, int *topic, int *detail) {
    if (!m->summary_open || m->summary_loading || m->summary_status != OCW_SUM_OK || e < 0) return 0;
    for (size_t t = 0; t < m->summary.n_topics; t++) {
        if (e-- == 0) { *topic = (int)t; *detail = -1; return 1; }
        if (sum_closed(m, t)) continue;
        size_t nd = m->summary.topics[t].n_details;
        if ((size_t)e < nd) { *topic = (int)t; *detail = e; return 1; }
        e -= (int)nd;
    }
    if ((size_t)e < m->summary.n_attention) { *topic = -1; *detail = e; return 1; }
    return 0;
}

/* The messages entry (`t`, `d`) cites, and how many. */
static const uint64_t *sum_entry_refs(const oca_model *m, int t, int d, size_t *n) {
    *n = 0;
    if (t < 0) { if (d >= 0 && (size_t)d < m->summary.n_attention) { *n = m->summary.attention[d].n_refs; return m->summary.attention[d].refs; } return NULL; }
    if (d < 0) { *n = m->summary.topics[t].n_refs; return m->summary.topics[t].refs; }
    *n = m->summary.topics[t].details[d].n_refs;
    return m->summary.topics[t].details[d].refs;
}

/* A topic's people and size: "Ann, Bob, Cara +2 · 14 messages". */
static void topic_meta(const oca_summary_topic *tp, char *out, size_t cap) {
    size_t w = 0;
    out[0] = '\0';
    for (size_t k = 0; k < tp->n_people && k < 3 && w < cap; k++)
        w += (size_t)snprintf(out + w, cap - w, "%s%s", k ? ", " : "", tp->people[k]);
    if (tp->n_people > 3 && w < cap) w += (size_t)snprintf(out + w, cap - w, " +%zu", tp->n_people - 3);
    if (tp->count && w < cap)
        snprintf(out + w, cap - w, "%s%llu message%s", w ? " \xc2\xb7 " : "", (unsigned long long)tp->count,
                 tp->count == 1 ? "" : "s");
}

/* The conversation a summary is of: "#name" or "@name". */
static void conv_where(const oca_model *m, uint64_t cid, char *out, size_t cap) {
    const oca_channel *ch = oca_model_channel((oca_model *)m, cid);
    if (ch && ch->kind == OCW_CHANNEL_KIND_DM) {
        const char *pn = oca_model_user_name(m, ch->peer_id);
        snprintf(out, cap, "@%s", pn[0] ? pn : "dm");
    } else snprintf(out, cap, "#%s", ch && ch->name ? ch->name : "…");
}

static void sum_where(const oca_model *m, char *out, size_t cap) { conv_where(m, m->summary_channel, out, cap); }

/* `s` centred in `width` columns, on the heap. */
static char *centred(const char *s, int width) {
    int w = tk_str_width(s), pad = w < width ? (width - w) / 2 : 0;
    char *o = malloc((size_t)pad + strlen(s) + 1);
    if (!o) return NULL;
    memset(o, ' ', (size_t)pad);
    strcpy(o + pad, s);
    return o;
}

/* The open summary (REQ-310), as Slack lays one out: what it covers (the dates,
 * how many messages, who posted), then each topic -- its title, what happened,
 * and its details, each citing its messages as [n]. Up/down selects a topic or
 * a detail; the selected detail shows the message it cites under it; Space (or
 * Enter on a topic) opens and closes a topic's details; Enter on a detail goes
 * to its message; Esc closes and forgets it. While the daemon makes it, says
 * what it is summarizing and where the request stands; one not made says why,
 * and r asks again. */
static void draw_summary(const oca_model *m, int W, int H, int sel) {
    const tk_theme *th = tk_theme_active();
    char where[96], title[200];
    sum_where(m, where, sizeof where);
    if (m->summary_loading)
        snprintf(title, sizeof title, "Summarizing %s  ·  n notify me when ready · c cancel · Esc closes", where);
    else
        snprintf(title, sizeof title, "Summary of %s  ·  ↑↓ select · Space details · Enter go to message · Esc closes", where);
    int cw = W - 10 > 96 ? 96 : W - 10;
    if (cw < 20) cw = 20;
    rows_t r = {0};
    if (m->summary_loading) {
        char t1[200], t2[96];
        oca_summary_wait_title(m->summary_scope, m->summary_start, m->summary_end, where, t1, sizeof t1);
        oca_summary_wait_text(m->summary_position, t2, sizeof t2);
        rows_push(&r, strdup(""), th->fg);
        rows_push(&r, centred(t1, cw), th->fg | TK_BOLD);
        rows_push(&r, centred(t2, cw), th->muted);
        rows_push(&r, strdup(""), th->fg);
    } else if (m->summary_status != OCW_SUM_OK) {
        /* What went wrong, the daemon's reason, and, unless it was refused,
         * how to ask again. */
        wrap_words_push(&r, oca_summary_fail_title(m->summary_status), TK_RED | TK_BOLD, cw, 0);
        if (m->summary_error && *m->summary_error) wrap_words_push(&r, m->summary_error, th->muted, cw, 0);
        if (m->summary_status != OCW_SUM_FORBIDDEN) {
            rows_push(&r, strdup(""), th->fg);
            rows_push(&r, strdup("Press r to try again."), th->fg);
        }
    } else if (!m->summary.n_topics && !m->summary.overview[0]) {
        wrap_words_push(&r, m->summary.count ? "Nothing to summarize in this span: its threads go on past it."
                                             : "No messages in this span.", th->muted, cw, 0);
    } else {
        const oca_summary_view *v = &m->summary;
        char dates[48], who[512], line[700];
        oca_summary_dates(m->summary_start, m->summary_end, dates, sizeof dates);
        {   /* who posted, each agent named as one (docs/details/MCP.md §7) */
            size_t ww = 0, np = v->n_posters;
            who[0] = '\0';
            for (size_t i = 0; i < np && ww < sizeof who; i++) {
                const char *sep = i == 0 ? "" : np == 2 ? " and " : i + 1 == np ? ", and " : ", ";
                int k = snprintf(who + ww, sizeof who - ww, "%s%s%s", sep, v->posters[i].name,
                                 oca_model_user_is_agent(m, v->posters[i].id) ? " [Agent]" : "");
                if (k < 0) break;
                ww += (size_t)k;
            }
        }
        snprintf(line, sizeof line, "%s · %llu message%s%s%s", dates, (unsigned long long)v->count,
                 v->count == 1 ? "" : "s", who[0] ? " · " : "", who);
        wrap_words_push(&r, line, th->muted, cw, 2);
        int e = 0;
        unsigned num = 0;
        if (v->overview[0]) {
            /* Numbered with everything else, as the GUI numbers it. */
            size_t cap = strlen(v->overview) + 16 + v->n_refs * 8;
            char *ol = malloc(cap);
            if (ol) {
                size_t w = (size_t)snprintf(ol, cap, "%s", v->overview);
                for (size_t k = 0; k < v->n_refs && w < cap; k++) w += (size_t)snprintf(ol + w, cap - w, " [%u]", ++num);
                rows_push(&r, strdup(""), th->fg);
                wrap_words_push(&r, ol, th->fg | TK_BOLD, cw, 0);
                free(ol);
            }
        }
        uint64_t now_ms = ocs_clock_wall_ms();
        for (size_t t = 0; t < v->n_topics; t++) {
            const oca_summary_topic *tp = &v->topics[t];
            int closed = sum_closed(m, t);
            rows_push(&r, strdup(""), th->fg);
            snprintf(line, sizeof line, "%s %s", closed ? "\xe2\x96\xb8" : "\xe2\x96\xbe", tp->title[0] ? tp->title : where);
            size_t first = r.n;
            wrap_words_push(&r, line, e == sel ? (th->accent | TK_BOLD) : (th->fg | TK_BOLD), cw, 2);
            for (size_t j = first; j < r.n; j++) r.v[j].mi = e;
            e++;
            char meta[160];
            topic_meta(tp, meta, sizeof meta);
            if (meta[0]) { snprintf(line, sizeof line, "  %s", meta); wrap_words_push(&r, line, th->faint, cw, 2); }
            if (tp->text[0]) {
                snprintf(line, sizeof line, "  %s", tp->text);
                wrap_words_push(&r, line, th->fg, cw, 2);
            }
            if (closed) {
                for (size_t d = 0; d < tp->n_details; d++) num += (unsigned)tp->details[d].n_refs;
                continue;
            }
            if (tp->n_details) rows_push(&r, strdup("  More details"), th->muted);
            for (size_t d = 0; d < tp->n_details; d++) {
                const oca_summary_detail *dt = &tp->details[d];
                size_t cap = strlen(dt->text) + 16 + dt->n_refs * 8;
                char *dl = malloc(cap);
                if (!dl) continue;
                size_t w = (size_t)snprintf(dl, cap, "  \xe2\x80\xa2 %s", dt->text);
                for (size_t k = 0; k < dt->n_refs && w < cap; k++)
                    w += (size_t)snprintf(dl + w, cap - w, " [%u]", ++num);
                first = r.n;
                wrap_words_push(&r, dl, e == sel ? (th->accent | TK_BOLD) : th->fg, cw, 4);
                free(dl);
                for (size_t j = first; j < r.n; j++) r.v[j].mi = e;
                /* The selected detail: every message it cites, in order, each
                 * as a citation's preview shows it, under its [n]. */
                for (size_t k = 0; e == sel && k < dt->n_refs; k++) {
                    const oca_summary_source *src = oca_summary_source_of(v, dt->refs[k]);
                    if (!src) continue;
                    size_t pfirst = r.n;
                    char when[48];
                    oca_summary_when(src->at, now_ms, g_cfg && g_cfg->time_24h, when, sizeof when);
                    snprintf(line, sizeof line, "      [%u] %s · %s%s · %s", num - (unsigned)dt->n_refs + 1 + (unsigned)k,
                             src->author, src->parent ? "Thread in " : "", where, when);
                    wrap_words_push(&r, line, th->muted, cw, 6);
                    rows_t body = {0};
                    wrap_words_push(&body, src->text, th->muted, cw - 6, 0);
                    for (size_t j = 0; j < body.n && j < 4; j++) {
                        int more = j == 3 && body.n > 4;
                        snprintf(line, sizeof line, "      %s%s", body.v[j].s, more ? "\xe2\x80\xa6" : "");
                        rows_push(&r, strdup(line), th->muted);
                    }
                    rows_free(&body);
                    for (size_t j = pfirst; j < r.n; j++) r.v[j].mi = e;
                }
                e++;
            }
        }
        if (v->n_attention) {
            rows_push(&r, strdup(""), th->fg);
            rows_push(&r, strdup("Needs attention"), th->fg | TK_BOLD);
            for (size_t a = 0; a < v->n_attention; a++) {
                const oca_summary_attention *at = &v->attention[a];
                size_t cap = strlen(at->text) + 40 + at->n_refs * 8;
                char *al = malloc(cap);
                if (!al) continue;
                size_t w = (size_t)snprintf(al, cap, "  \xe2\x80\xa2 %s: %s", at->question ? "Question" : "Action", at->text);
                for (size_t k = 0; k < at->n_refs && w < cap; k++) w += (size_t)snprintf(al + w, cap - w, " [%u]", ++num);
                size_t first = r.n;
                wrap_words_push(&r, al, e == sel ? (th->accent | TK_BOLD) : th->fg, cw, 4);
                free(al);
                for (size_t j = first; j < r.n; j++) r.v[j].mi = e;
                e++;
            }
        }
        if (v->n_more) {
            size_t w = 0;
            char more[700];
            w = (size_t)snprintf(more, sizeof more, "More topics: ");
            for (size_t k = 0; k < v->n_more && w < sizeof more; k++)
                w += (size_t)snprintf(more + w, sizeof more - w, "%s%s", k ? ", " : "", v->more[k]);
            rows_push(&r, strdup(""), th->fg);
            wrap_words_push(&r, more, th->muted, cw, 2);
        }
        rows_push(&r, strdup(""), th->fg);
        rows_push(&r, strdup("AI-generated summarization may be inaccurate."), th->faint);
    }
    int rows = (int)r.n;
    if (rows > H - 8) rows = H - 8;
    if (rows < 1) rows = 1;
    tk_rect box = modal_frame(W, H, cw, rows, title);
    /* Keep the selected entry, and what shows under it, in view. */
    int start = 0, last = -1;
    for (int i = 0; i < (int)r.n; i++) if (r.v[i].mi == sel && sel >= 0) last = i;
    if (last >= box.h) start = last - box.h + 1;
    for (int i = 0; i < box.h && start + i < (int)r.n; i++) {
        const row_t *rw = &r.v[start + i];
        tk_text(box.x, box.y + i, box.x + box.w, rw->s, rw->fg, th->bg);
        /* People named in it, in the mention colour. */
        if (m->summary_loading || m->summary_status != OCW_SUM_OK) continue;
        oca_summary_mention mn[16];
        size_t nm = oca_summary_mentions(&m->summary, rw->s, mn, 16);
        for (size_t k = 0; k < nm; k++) {
            char pre[700], name[256];
            snprintf(pre, sizeof pre, "%.*s", (int)mn[k].start, rw->s);
            snprintf(name, sizeof name, "%.*s", (int)mn[k].len, rw->s + mn[k].start);
            int x = box.x + tk_str_width(pre);
            if (x < box.x + box.w) tk_text(x, box.y + i, box.x + box.w, name, th->accent2 | (rw->fg & TK_BOLD), th->bg);
        }
    }
    rows_free(&r);
}

/* ---- the custom range picker (REQ-310) ---------------------------------------
 * "Summarize custom date range": the first and last day typed into two fields
 * or picked on two months side by side. Arrows move the day, Enter picks it
 * (first day, then last), PgUp/PgDn change month, Tab goes round the fields and
 * buttons; Summarize does nothing until both days are picked. */
enum { CAL_GRID, CAL_START, CAL_END, CAL_GO, CAL_CANCEL, CAL_N };
static int        g_cal_open, g_cal_focus;
static oca_sumcal  g_cal;
static uint64_t   g_cal_cur, g_cal_cid;
static tk_input   g_cal_in[2];
static const char *g_cal_err;

/* `day` moved `n` days, by the calendar. */
static uint64_t day_add(uint64_t day, int n) {
    time_t t = (time_t)(day / 1000);
    struct tm tm;
    if (!ocs_localtime_r(&t, &tm)) return day;
    tm.tm_mday += n;
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    time_t r = mktime(&tm);
    return r == (time_t)-1 ? day : (uint64_t)r * 1000u;
}

static void cal_fields(void) {
    char a[16], b[16];
    oca_summary_day_text(g_cal.start, a, sizeof a);
    oca_summary_day_text(g_cal.end, b, sizeof b);
    tk_input_set(&g_cal_in[0], a);
    tk_input_set(&g_cal_in[1], b);
}

static void cal_open(uint64_t cid) {
    oca_sumcal_init(&g_cal, ocs_clock_wall_ms());
    g_cal_cur = g_cal.today;
    oca_sumcal_shift(&g_cal, -1);              /* this month on the right, as Slack's */
    tk_input_init(&g_cal_in[0], 0, "Start YYYY-MM-DD");
    tk_input_init(&g_cal_in[1], 0, "End YYYY-MM-DD");
    g_cal_focus = CAL_GRID;
    g_cal_err = NULL;
    g_cal_cid = cid;
    g_cal_open = 1;
}

/* Keep the day the cursor is on in one of the two months shown. */
static void cal_follow(void) {
    int y, m;
    uint64_t cells[42];
    for (int guard = 0; guard < 240; guard++) {
        oca_sumcal_month(&g_cal, 0, &y, &m, cells);
        uint64_t first = 0, last = 0;
        for (int i = 0; i < 42; i++) if (cells[i]) { if (!first) first = cells[i]; }
        oca_sumcal_month(&g_cal, 1, &y, &m, cells);
        for (int i = 0; i < 42; i++) if (cells[i]) last = cells[i];
        if (g_cal_cur < first) oca_sumcal_shift(&g_cal, -1);
        else if (g_cal_cur > last) oca_sumcal_shift(&g_cal, 1);
        else break;
    }
}

/* A field typed in: the day it names, when it is one that can be picked. */
static int cal_take(int which) {
    uint64_t d;
    if (oca_summary_date_parse(tk_input_value(&g_cal_in[which]), &d) != 0) { g_cal_err = "A date is YYYY-MM-DD."; return -1; }
    if (d > g_cal.today) { g_cal_err = "That day has not happened yet."; return -1; }
    if (which == 0) { g_cal.start = d; if (g_cal.end && g_cal.end < d) g_cal.end = 0; }
    else if (!g_cal.start || d < g_cal.start) { g_cal_err = "The end date is before the start date."; return -1; }
    else g_cal.end = d;
    g_cal_cur = d;
    cal_follow();
    g_cal_err = NULL;
    return 0;
}

static void draw_sumcal(int W, int H) {
    const tk_theme *th = tk_theme_active();
    tk_rect b = modal_frame(W, H, 46, 13, "Summarize custom date range");
    tk_input_draw(&g_cal_in[0], (tk_rect){ b.x, b.y, 21, 1 }, g_cal_focus == CAL_START);
    tk_input_draw(&g_cal_in[1], (tk_rect){ b.x + 24, b.y, 21, 1 }, g_cal_focus == CAL_END);
    static const char *const MONTHS[12] = { "January", "February", "March", "April", "May", "June", "July",
                                            "August", "September", "October", "November", "December" };
    for (int which = 0; which < 2; which++) {
        int y, mo, gx = b.x + which * 24;
        uint64_t cells[42];
        oca_sumcal_month(&g_cal, which, &y, &mo, cells);
        char head[32];
        snprintf(head, sizeof head, "%s %d", MONTHS[mo - 1], y);
        int hw = tk_str_width(head);
        tk_text(gx + (20 - hw) / 2, b.y + 2, gx + 20, head, th->fg | TK_BOLD, th->bg);
        tk_text(gx, b.y + 3, gx + 20, "Su Mo Tu We Th Fr Sa", th->muted, th->bg);
        for (int i = 0; i < 42; i++) {
            if (!cells[i]) continue;
            uint64_t d = cells[i];
            time_t t = (time_t)(d / 1000);
            struct tm tm;
            if (!ocs_localtime_r(&t, &tm)) continue;
            char num[4];
            snprintf(num, sizeof num, "%2d", tm.tm_mday);
            tk_attr fg = d > g_cal.today ? th->faint : th->fg;
            if (g_cal.start && d >= g_cal.start && d <= (g_cal.end ? g_cal.end : g_cal.start)) fg = th->accent | TK_BOLD;
            if (d == g_cal.today) fg |= TK_BOLD;
            if (d == g_cal_cur && g_cal_focus == CAL_GRID) fg |= TK_REVERSE;
            tk_text(gx + (i % 7) * 3, b.y + 4 + i / 7, gx + 20, num, fg, th->bg);
        }
    }
    tk_text(b.x, b.y + 2, b.x + 2, "\xe2\x80\xb9", th->muted, th->bg);
    tk_text(b.x + 44, b.y + 2, b.x + 46, "\xe2\x80\xba", th->muted, th->bg);
    if (g_cal_err) tk_text(b.x, b.y + 11, b.x + b.w, g_cal_err, TK_RED | TK_BOLD, th->bg);
    else tk_text(b.x, b.y + 11, b.x + b.w, "Arrows · Enter picks · PgUp/PgDn · Tab next", th->faint, th->bg);
    uint64_t rs, re;
    int ready = oca_sumcal_range(&g_cal, &rs, &re) == 0;
    tk_text(b.x + b.w - 26, b.y + 12, b.x + b.w, "[ Cancel ]", g_cal_focus == CAL_CANCEL ? (th->fg | TK_REVERSE) : th->fg, th->bg);
    tk_text(b.x + b.w - 13, b.y + 12, b.x + b.w, "[ Summarize ]",
            !ready ? th->faint : g_cal_focus == CAL_GO ? (th->accent | TK_BOLD | TK_REVERSE) : (th->accent | TK_BOLD), th->bg);
}

/* A key in the range picker. 1 when it asked for the summary. */
static int sumcal_key(oca_client *cl, const tk_event *ev) {
    if (ev->key == TK_KEY_ESC) { g_cal_open = 0; return 0; }
    if (ev->key == TK_KEY_TAB) {
        if (g_cal_focus == CAL_START || g_cal_focus == CAL_END) {
            if (tk_input_value(&g_cal_in[g_cal_focus - CAL_START])[0]) cal_take(g_cal_focus - CAL_START);
        }
        g_cal_focus = (g_cal_focus + 1) % CAL_N;
        if (g_cal_focus == CAL_START || g_cal_focus == CAL_END) cal_fields();
        return 0;
    }
    if (g_cal_focus == CAL_START || g_cal_focus == CAL_END) {
        tk_result r = tk_input_handle(&g_cal_in[g_cal_focus - CAL_START], ev);
        if (r == TK_CANCEL) g_cal_open = 0;
        else if (r == TK_SELECT && cal_take(g_cal_focus - CAL_START) == 0) g_cal_focus++;
        return 0;
    }
    if (g_cal_focus == CAL_GRID) {
        int step = ev->key == TK_KEY_ARROW_LEFT ? -1 : ev->key == TK_KEY_ARROW_RIGHT ? 1
                 : ev->key == TK_KEY_ARROW_UP ? -7 : ev->key == TK_KEY_ARROW_DOWN ? 7 : 0;
        if (step) {
            uint64_t d = day_add(g_cal_cur, step);
            if (d <= g_cal.today) { g_cal_cur = d; cal_follow(); }
        } else if (ev->key == TK_KEY_PGUP || ev->key == TK_KEY_PGDN) {
            oca_sumcal_shift(&g_cal, ev->key == TK_KEY_PGUP ? -1 : 1);
            int y, m;
            uint64_t cells[42];
            oca_sumcal_month(&g_cal, 0, &y, &m, cells);
            for (int i = 0; i < 42; i++) if (cells[i]) { if (cells[i] <= g_cal.today) g_cal_cur = cells[i]; break; }
        } else if (ev->key == TK_KEY_ENTER) {
            oca_sumcal_pick(&g_cal, g_cal_cur);
            cal_fields();
            g_cal_err = NULL;
            if (g_cal.end) g_cal_focus = CAL_GO;
        }
        return 0;
    }
    if (ev->key != TK_KEY_ENTER) return 0;
    if (g_cal_focus == CAL_CANCEL) { g_cal_open = 0; return 0; }
    uint64_t rs, re;
    if (oca_sumcal_range(&g_cal, &rs, &re) != 0) { g_cal_err = "Pick the first and last day."; return 0; }
    g_cal_open = 0;
    return oca_client_summarize(cl, g_cal_cid, OCW_SUM_RANGE, rs, re) != 0;
}

/* ---- workspace switcher (REQ-013) -------------------------------------------
 * One list, the same on every platform: the workspaces this device remembers,
 * each with its unread + connection state, and an always-present "Sign in to a new
 * workspace" row at the bottom. Open sessions come first (they have live state
 * to show), then remembered-but-closed workspaces from the book. */

static const char *g_store_path = NULL;   /* set in main(); the book lives here */
static ocp_secret  *g_secret = NULL;

typedef struct {
    char key[288];
    char label[256];
    char user[128];
    int  session;                 /* index into g_ws, or -1 when not open */
} sw_entry;

static sw_entry g_sw[MAX_WS + 16];
static int      g_nsw = 0;

static void sw_book_cb(void *ctx, const char *key, const char *label,
                       const char *user, uint64_t last_used) {
    (void)ctx; (void)last_used;
    if (g_nsw >= (int)(sizeof g_sw / sizeof g_sw[0])) return;
    if (!key || !key[0]) return;
    for (int i = 0; i < g_nsw; i++)                  /* already listed as open */
        if (strcmp(g_sw[i].key, key) == 0) return;
    sw_entry *e = &g_sw[g_nsw++];
    snprintf(e->key,   sizeof e->key,   "%s", key);
    snprintf(e->label, sizeof e->label, "%s", (label && label[0]) ? label : key);
    snprintf(e->user,  sizeof e->user,  "%s", user ? user : "");
    e->session = -1;
}

/* Rebuild the switcher list. Called when the switcher opens (not per frame) —
 * it touches the book's SQLite file. */
static void sw_build(void) {
    g_nsw = 0;
    for (int i = 0; i < g_nws && g_nsw < (int)(sizeof g_sw / sizeof g_sw[0]); i++) {
        sw_entry *e = &g_sw[g_nsw++];
        snprintf(e->key,   sizeof e->key,   "%s", g_ws[i].key);
        snprintf(e->label, sizeof e->label, "%s", g_ws[i].label[0] ? g_ws[i].label : g_ws[i].key);
        snprintf(e->user,  sizeof e->user,  "%s", g_ws[i].user);
        e->session = i;
    }
    oca_store *s = g_store_path ? oca_store_open(g_store_path) : NULL;
    if (s) { oca_store_workspace_each(s, sw_book_cb, NULL); oca_store_close(s); }
}

static void draw_switcher(int sel) {
    int W = tk_term_width(), H = tk_term_height();
    int rows = g_nsw + 1;                       /* + the "sign in" row */
    int show = rows > 12 ? 12 : rows;
    int bw = 60; if (bw > W - 4) bw = W - 4; if (bw < 28) bw = 28;
    int bh = show + 4; if (bh > H - 2) bh = H - 2;
    int x = (W - bw) / 2, y = (H - bh) / 2; if (x < 0) x = 0; if (y < 0) y = 0;
    const tk_theme *th = tk_theme_active();
    for (int j = 0; j < bh; j++) tk_fill(y + j, x, x + bw, th->bg);
    tk_box(x, y, bw, bh);
    tk_text(x + 2, y, x + bw - 1, " Workspaces ", th->accent | TK_BOLD, th->bg);
    tk_text_right(y, x + 2, x + bw - 2, "esc", th->faint, th->bg);

    int top = (sel >= show) ? sel - show + 1 : 0;
    for (int i = 0; i < show && top + i < rows; i++) {
        int idx = top + i, is_sel = (idx == sel);
        tk_attr bg = is_sel ? th->sel_bg : th->bg;
        tk_attr fg = is_sel ? (th->sel_fg | TK_BOLD) : th->fg;
        if (is_sel) tk_fill(y + 1 + i, x + 1, x + bw - 1, bg);

        char line[320];
        if (idx == g_nsw) {                      /* the always-present last row */
            snprintf(line, sizeof line, "+ Sign in to a new workspace");
            tk_text(x + 2, y + 1 + i, x + bw - 1, line,
                      is_sel ? fg : (th->ok | TK_BOLD), bg);
            continue;
        }
        const sw_entry *e = &g_sw[idx];
        const char *mark = (e->session == g_active) ? "\xe2\x96\xb8" : " ";   /* ▸ active */
        if (e->session >= 0) {
            const oca_model *m = oca_client_model(g_ws[e->session].cl);
            int un = ws_unread(&g_ws[e->session]);
            /* ● connected · ◌ reconnecting — a dropped background workspace
             * should be visible here, not a silent gap. */
            const char *dot = m->authed ? "\xe2\x97\x8f" : "\xe2\x97\x8c";
            if (un) snprintf(line, sizeof line, "%s %s %-28.28s %-14.14s %d unread",
                             mark, dot, e->label, e->user, un);
            else    snprintf(line, sizeof line, "%s %s %-28.28s %-14.14s",
                             mark, dot, e->label, e->user);
        } else {
            snprintf(line, sizeof line, "%s   %-28.28s %-14.14s signed out",
                     mark, e->label, e->user);
        }
        tk_text(x + 2, y + 1 + i, x + bw - 1, line,
                  is_sel ? fg : (e->session >= 0 ? th->fg : th->muted), bg);
    }
    tk_text(x + 2, y + bh - 1, x + bw - 1,
              " Ctrl+W switch \xc2\xb7 d forget \xc2\xb7 Esc close ", th->muted, th->bg);
    tk_term_present();
}

/* ---- emoji picker (r on a selected message) ------------------------------- */

static int picker_build(const char *q, const char **emoji, const char **name, int max) {
    const oca_emoji *hits[128];
    size_t nh = oca_emoji_search(q, hits, (size_t)max < 128 ? (size_t)max : 128);
    for (size_t i = 0; i < nh; i++) { emoji[i] = hits[i]->emoji; name[i] = hits[i]->name; }
    return (int)nh;
}

static void draw_picker(const char *q, int esel) {
    int W = tk_term_width(), H = tk_term_height();
    const char *em[64], *nm[64]; int n = picker_build(q, em, nm, 64);
    int show = n > 12 ? 12 : (n < 1 ? 1 : n);
    int bw = 40; if (bw > W - 4) bw = W - 4; if (bw < 20) bw = 20;
    int bh = show + 4; if (bh > H - 2) bh = H - 2;
    int x = (W - bw) / 2, y = (H - bh) / 2; if (x < 0) x = 0; if (y < 0) y = 0;
    const tk_theme *th = tk_theme_active();
    for (int j = 0; j < bh; j++) tk_fill(y + j, x, x + bw, th->bg);
    tk_box(x, y, bw, bh);
    tk_text(x + 2, y, x + bw - 1, " React ", th->accent | TK_BOLD, th->bg);
    tk_text_right(y, x + 2, x + bw - 2, "esc", th->faint, th->bg);
    tk_text(x + 2, y + 1, x + bw - 1, q, th->fg, th->bg);
    if (!q[0]) tk_text(x + 2, y + 1, x + bw - 2, "Search", th->muted, th->bg);
    else { int cxq = x + 2 + (int)strlen(q); if (cxq < x + bw - 1) tk_term_set_cell(cxq, y + 1, ' ', TK_DEFAULT, TK_REVERSE); }
    int top = (esel >= show) ? esel - show + 1 : 0;
    for (int i = 0; i < show && top + i < n; i++) {
        int idx = top + i, sel = (idx == esel);
        tk_attr bg = sel ? th->sel_bg : th->bg, fg = sel ? (th->sel_fg | TK_BOLD) : th->fg;
        char line[64]; snprintf(line, sizeof line, "%s  :%s:", em[idx], nm[idx]);
        if (sel) tk_fill(y + 2 + i, x + 1, x + bw - 1, bg);
        tk_text(x + 2, y + 2 + i, x + bw - 1, line, fg, bg);
    }
    if (n == 0) tk_text(x + 2, y + 2, x + bw - 1, "(no matches)", th->muted, th->bg);
    tk_term_present();
}

/* Whether `mid` in the focused channel already carries `emoji` as our reaction —
 * so the picker can toggle it off. */
static int my_reaction(const oca_model *m, uint64_t channel_id, uint64_t mid, const char *emoji) {
    const oca_channel *c = oca_model_channel((oca_model *)m, channel_id);
    if (!c) return 0;
    for (size_t i = 0; i < c->n_msgs; i++)
        if (c->msgs[i].message_id == mid)
            for (uint8_t k = 0; k < c->msgs[i].n_reactions; k++)
                if (strcmp(c->msgs[i].reactions[k].emoji, emoji) == 0) return c->msgs[i].reactions[k].mine;
    return 0;
}

/* ---- input helpers --------------------------------------------------------- */

/* Remove the last full UTF-8 character from `buf` (length *len). */
static void backspace_utf8(char *buf, size_t *len) {
    size_t n = *len;
    if (n == 0) return;
    n--;
    while (n > 0 && (buf[n] & 0xC0) == 0x80) n--;   /* back over continuation bytes */
    buf[n] = '\0';
    *len = n;
}

/* The focused channel in the model, or NULL. */
static const oca_channel *focused_channel(const oca_model *m, uint64_t cid) {
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].channel_id == cid) return &m->channels[i];
    return NULL;
}

/* Parse "HH:MM" into minutes-since-midnight, or -1 if malformed. */
static int parse_hhmm(const char *s) {
    int h = 0, mi = 0;
    if (sscanf(s, "%d:%d", &h, &mi) != 2) return -1;
    if (h < 0 || h > 23 || mi < 0 || mi > 59) return -1;
    return h * 60 + mi;
}

/* Handle a "/command" typed in the composer:
 *   /react <emoji>  toggle a reaction on the last message in the channel
 *   /edit  <text>   replace the text of your last message
 *   /delete         tombstone your last message
 */
/* Resolve the local store path (session token + trusted fingerprint persistence): the
 * $HOME/.local/state/openchime/state
 * (creating the dirs). This is a DIRECTORY now, not a database file (ARCH-88).
 * Returns NULL when there is nowhere to put it (persistence then disabled — the
 * client still runs, just in-memory). */
static const char *resolve_store_path(void) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) return NULL;
    static char path[1200];
    char dir[1024];
    /* Not created: the client writes nothing to disk (ARCH-88). */
    snprintf(dir, sizeof dir, "%s/.local/state/openchime", home);
    /* An orphaned state.db from a pre-ARCH-88 build has no reader left; delete it
     * rather than leave a stale cache — and a stale token — on disk. */
    char old[1200];
    snprintf(old, sizeof old, "%s/state.db", dir);     remove(old);
    snprintf(old, sizeof old, "%s/state.db-wal", dir); remove(old);
    snprintf(old, sizeof old, "%s/state.db-shm", dir); remove(old);
    /* Vestigial: nothing is written here any more (ARCH-88). */
    snprintf(path, sizeof path, "%s/state", dir);
    return path;
}

static int all_digits(const char *s) {
    if (!s || !*s) return 0;
    for (; *s; s++) if (*s < '0' || *s > '9') return 0;
    return 1;
}

/* ---- connect / login dialog (REQ-020 local sign-in) --------------------------
 * A modal box collecting workspace + username + password (+ remember-me), shown
 * when no credential and no stored session token are available. The workspace is
 * resolved on submit (inline "not found"); the caller starts the client and, on
 * an auth/connect failure, comes back here with the reason. */

enum { LOGIN_SUBMIT, LOGIN_QUIT };
enum { AUTH_R_OK, AUTH_R_FAILED, AUTH_R_UNREACHABLE, AUTH_R_CANCELLED };

typedef struct {
    char workspace[256];
    char user[128];
    char pass[128];
    int  remember;
    oca_endpoint ep;                       /* filled by oca_resolve on submit */
    /* How the workspace signs people in (AUTH.md §8.1), asked of it once the
     * workspace is known: a password form, a browser, or both. */
    oca_signin_source src[8];
    int  nsrc;
    char probed[256];                     /* the workspace `src` was read from */
    int  browser;                         /* submit means: sign in with the browser */
    int  device;                          /* ...or with a device code (AUTH.md §8.11) */
} login_form;

static const oca_signin_source *form_browser_source(const login_form *f) {
    for (int i = 0; i < f->nsrc; i++)
        if (f->src[i].kind != OCW_SOURCE_LOCAL) return &f->src[i];
    return NULL;
}

static int form_has_local(const login_form *f) {
    for (int i = 0; i < f->nsrc; i++)
        if (f->src[i].kind == OCW_SOURCE_LOCAL) return 1;
    return 0;
}

/* `s` word-wrapped into columns [x, xmax) from row y; the rows it took. Breaks
 * at spaces, and hard where a word is longer than the line. */
static int tui_wrap(int x, int y, int xmax, const char *s, tk_attr fg, tk_attr bg) {
    int w = xmax - x, rows = 0;
    if (w < 8) w = 8;
    while (*s) {
        size_t n = strlen(s), take = n;
        if ((int)n > w) {
            take = (size_t)w;
            while (take > 0 && s[take] != ' ') take--;
            if (take == 0) take = (size_t)w;
        }
        char line[512];
        snprintf(line, sizeof line, "%.*s", (int)take, s);
        tk_text(x, y + rows++, xmax, line, fg, bg);
        s += take;
        while (*s == ' ') s++;
    }
    return rows;
}

/* A certificate the person must judge (ARCH-10): what is wrong, its fingerprint,
 * and whether to trust it. The wording is the Win32 client's; the answer
 * defaults to no -- Enter declines -- as security prompts do. 1 if they say yes. */
static int tui_ask_trust(const char *ws, const char *fp_hex, int changed) {
    char fp[128];
    if (oca_fingerprint_format(fp_hex, 16, fp, sizeof fp) != 0) return 0;
    char *fp2 = strchr(fp, '\n');
    if (fp2) *fp2++ = '\0';
    const char *who = ws && ws[0] ? ws : "this workspace";
    char p1[400];
    if (changed)
        snprintf(p1, sizeof p1, "The server for %s is showing a different certificate from the one you "
                 "trusted before. Someone may be intercepting the connection: if your administrator "
                 "didn't tell you it was changing, don't connect.", who);
    else
        snprintf(p1, sizeof p1, "The certificate for %s isn't from an authority this computer trusts. "
                 "That's normal for a server your organisation runs itself -- and also what an "
                 "impostor's server would look like.", who);
    for (;;) {
        int W = tk_term_width(), H = tk_term_height(), xmax = W - 2;
        int y = H / 2 - 8;
        if (y < 0) y = 0;
        tk_term_clear();
        tk_text(2, y, xmax, changed ? "This server's identity has changed" : "Can't verify this server's identity",
                (changed ? TK_RED : TK_YELLOW) | TK_BOLD, TK_DEFAULT);
        y += 2;
        y += tui_wrap(2, y, xmax, p1, TK_DEFAULT, TK_DEFAULT) + 1;
        y += tui_wrap(2, y, xmax, "Check this fingerprint (SHA-256) with your workspace's administrator:",
                      TK_DEFAULT, TK_DEFAULT) + 1;
        tk_text(4, y++, xmax, fp, TK_CYAN, TK_DEFAULT);
        if (fp2) tk_text(4, y++, xmax, fp2, TK_CYAN, TK_DEFAULT);
        y++;
        y += tui_wrap(2, y, xmax, "OpenChime will remember this server if you trust it.", TK_DEFAULT, TK_DEFAULT) + 1;
        tk_text(2, y, xmax, "Trust and connect? [y/N]", TK_WHITE | TK_BOLD, TK_DEFAULT);
        tk_term_present();
        tk_event ev;
        if (tk_term_poll_event(&ev) != TK_OK || ev.type != TK_EVENT_KEY) continue;
        if (ev.ch == 'y' || ev.ch == 'Y') return 1;
        if (ev.ch == 'n' || ev.ch == 'N' || ev.key == TK_KEY_ESC || ev.key == TK_KEY_ENTER) return 0;
    }
}

static int tui_trust_load(const char *key, unsigned char fp[32]) {
    oca_store *s = g_store_path ? oca_store_open(g_store_path) : NULL;
    if (!s) return 0;
    oca_store_set_secret(s, g_secret);
    int have = oca_store_load_pin(s, key, fp);
    oca_store_close(s);
    return have;
}

static void tui_trust_save(const char *key, const unsigned char fp[32]) {
    oca_store *s = g_store_path ? oca_store_open(g_store_path) : NULL;
    if (!s) return;
    oca_store_set_secret(s, g_secret);
    oca_store_save_pin(s, key, fp);
    oca_store_close(s);
}

/* Look `ws` up, and ask it how it signs people in (lookup.h), drawing
 * "Connecting to <host>" until it answers, refuses or hangs up, or the person
 * gives up with Esc: NULL then. The caller ends the lookup. */
static oca_lookup *tui_lookup(const char *ws, const unsigned char *fp) {
    char host[300], msg[360];
    oca_lookup_name(ws, host, sizeof host);
    snprintf(msg, sizeof msg, "Connecting to %s …   (Esc to cancel)", host);
    oca_lookup *l = oca_lookup_start(ws, 1, fp);
    while (l && !oca_lookup_done(l)) {
        int W = tk_term_width(), H = tk_term_height();
        tk_term_clear();
        tk_text((W - (int)strlen(msg)) / 2, H / 2, W, msg, TK_WHITE | TK_BOLD, TK_DEFAULT);
        tk_term_present();
        tk_event ev;
        if (tk_term_peek_event(&ev, 15) == TK_OK && ev.type == TK_EVENT_KEY &&
            (ev.key == TK_KEY_ESC || ev.key == TK_KEY_CTRL_C || ev.key == TK_KEY_CTRL_Q)) {
            oca_lookup_end(l);
            return NULL;
        }
    }
    return l;
}

/* Resolve the workspace and ask it how it signs people in. 1 on success; 0 with
 * the reason in `inl`, or none when the person gave up. Asked once per workspace
 * name. */
static int form_probe(login_form *f, char *inl, size_t cap) {
    if (f->nsrc > 0 && strcmp(f->probed, f->workspace) == 0) return 1;
    f->nsrc = 0; f->probed[0] = '\0';
    inl[0] = '\0';
    /* The certificate is judged first (ARCH-10): one nobody vouches for is shown
     * to the person, and asked about again trusted if they say so. */
    char key[256];
    if (oca_workspace_key(f->workspace, oca_default_suffix(), key, sizeof key) != 0) snprintf(key, sizeof key, "%s", f->workspace);
    unsigned char fp[32];
    int have = tui_trust_load(key, fp);
    oca_lookup *l = tui_lookup(f->workspace, have ? fp : NULL);
    if (!l) return 0;
    const oca_lookup_result *r = oca_lookup_done(l);
    if (r->status == OCA_RESOLVE_OK && r->n == OCA_PROBE_UNTRUSTED && tui_ask_trust(f->workspace, r->seen.fp_hex, have) &&
        oca_fingerprint_from_hex(r->seen.fp_hex, fp) == 0) {
        tui_trust_save(key, fp);
        oca_lookup_end(l);
        if (!(l = tui_lookup(f->workspace, fp))) return 0;
        r = oca_lookup_done(l);
    }
    oca_resolve_status st = r->status;
    int n = r->n;
    f->ep = r->ep;
    memcpy(f->src, r->src, sizeof f->src);
    oca_lookup_end(l);
    if (st == OCA_RESOLVE_BAD_WORKSPACE) { snprintf(inl, cap, "invalid workspace '%s'", f->workspace); return 0; }
    if (st == OCA_RESOLVE_NOT_FOUND)    { snprintf(inl, cap, "'%s' not found: does not resolve in DNS", f->workspace); return 0; }
    if (st == OCA_RESOLVE_BAD_METADATA) { snprintf(inl, cap, "'%s' publishes discovery metadata that is not valid", f->workspace); return 0; }
    if (n == OCA_PROBE_UNTRUSTED) { snprintf(inl, cap, "the server's certificate was not trusted"); return 0; }
    if (n == OCA_PROBE_UNPUBLISHED) { snprintf(inl, cap, "%s", OCA_UNPUBLISHED_SENTENCE); return 0; }
    if (n == OCA_PROBE_VERSION) { snprintf(inl, cap, "this app and that server are different versions"); return 0; }
    if (n <= 0)                { snprintf(inl, cap, "could not reach %.120s", f->ep.host); return 0; }
    f->nsrc = n;
    snprintf(f->probed, sizeof f->probed, "%s", f->workspace);
    return 1;
}


/* A labeled input row; `focused` highlights the field, `mask` renders dots. */
static void draw_field(int x, int y, int w, const char *label, const char *val,
                       int focused, int mask) {
    tk_text(x, y, x + 11, label, TK_DEFAULT, TK_DEFAULT);
    int fx = x + 11, fw = w - 11;
    tk_attr bg = focused ? TK_BLUE : (TK_BLACK | TK_BOLD);
    tk_fill(y, fx, fx + fw, bg);
    if (mask) {
        char dots[130]; size_t n = strlen(val);
        if (n > sizeof dots - 1) n = sizeof dots - 1;
        memset(dots, '*', n); dots[n] = '\0';
        tk_text(fx + 1, y, fx + fw, dots, TK_WHITE, bg);
    } else {
        tk_text(fx + 1, y, fx + fw, val, TK_WHITE | (focused ? TK_BOLD : 0), bg);
    }
}

/* Run the sign-in box until the user submits (fields filled, workspace resolved into
 * `f->ep`) or quits. `err` is an optional message to show (e.g. a prior auth
 * failure). Returns LOGIN_SUBMIT or LOGIN_QUIT. */
static int login_dialog(login_form *f, const char *err) {
    /* Past a pre-filled workspace -- unless a retry says it is what needs fixing. */
    int focus = f->workspace[0] && !err ? 1 : 0;
    char inl[160]; inl[0] = '\0';
    for (;;) {
        int W = tk_term_width(), H = tk_term_height();
        tk_term_clear();
        int bw = 56; if (bw > W - 2) bw = W - 2; if (bw < 24) bw = 24;
        int bh = 10;
        int x = (W - bw) / 2, y = (H - bh) / 2; if (x < 0) x = 0; if (y < 0) y = 0;
        tk_box(x, y, bw, bh);
        tk_text(x + 2, y, x + bw - 1, " Sign in to OpenChime ", TK_CYAN | TK_BOLD, TK_DEFAULT);
        int ix = x + 2, iw = bw - 4;
        /* No password is typed here (AUTH.md §8.10): a local account signs in
         * with a code entered on the workspace's page, from any device (§8.11). */
        draw_field(ix, y + 2, iw, "Workspace", f->workspace, focus == 0, 0);
        char rem[40]; snprintf(rem, sizeof rem, "[%c] Remember me", f->remember ? 'x' : ' ');
        tk_text(ix, y + 4, ix + iw, rem, focus == 1 ? TK_CYAN | TK_BOLD : TK_DEFAULT, TK_DEFAULT);
        /* Once the workspace has said how it signs people in, offer the browser
         * beside the code where it has a browser source. */
        const oca_signin_source *bs =
            strcmp(f->probed, f->workspace) == 0 ? form_browser_source(f) : NULL;
        if (bs) {
            char hint[160];
            snprintf(hint, sizeof hint, "Ctrl+B  %s", bs->label);
            tk_text(ix, y + 5, ix + iw, hint, TK_GREEN | TK_BOLD, TK_DEFAULT);
        }
        const char *e = inl[0] ? inl : err;
        if (e) tk_text(ix, y + 7, ix + iw, e, TK_RED | TK_BOLD, TK_DEFAULT);
        tk_text(ix, y + bh - 1, ix + iw, " Enter connect · Tab next · Esc quit ",
                  TK_BLACK | TK_BOLD, TK_DEFAULT);
        tk_term_present();

        tk_event ev;
        if (tk_term_poll_event(&ev) != TK_OK) continue;
        if (ev.type != TK_EVENT_KEY) continue;
        if (ev.key == TK_KEY_ESC || ev.key == TK_KEY_CTRL_C || ev.key == TK_KEY_CTRL_Q)
            return LOGIN_QUIT;
        if (ev.key == TK_KEY_TAB || ev.key == TK_KEY_ARROW_DOWN || ev.key == TK_KEY_ARROW_UP) {
            focus = !focus;
            continue;
        }
        int is_space = (ev.ch == ' ' || ev.key == TK_KEY_SPACE);
        if (ev.key == TK_KEY_ENTER || ev.key == TK_KEY_CTRL_B) {
            int want_browser = ev.key == TK_KEY_CTRL_B;
            if (!f->workspace[0]) { snprintf(inl, sizeof inl, "enter a workspace (domain or name)"); focus = 0; continue; }
            if (!form_probe(f, inl, sizeof inl)) { focus = 0; continue; }
            const oca_signin_source *browser = form_browser_source(f);
            if (want_browser && !browser) { snprintf(inl, sizeof inl, "this workspace has no browser sign-in"); continue; }
            /* Local accounts: a code. The browser where asked for, or where it is
             * the only way in. */
            f->browser = f->device = 0;
            if (browser && (want_browser || !form_has_local(f))) f->browser = 1;
            else if (form_has_local(f)) f->device = 1;
            else { snprintf(inl, sizeof inl, "this workspace offers no way to sign in here"); continue; }
            return LOGIN_SUBMIT;
        }
        if (focus == 1) { if (is_space) f->remember = !f->remember; continue; }
        char *buf = f->workspace; size_t cap = sizeof f->workspace;
        if (ev.key == TK_KEY_BACKSPACE || ev.key == TK_KEY_BACKSPACE2) {
            size_t n = strlen(buf); if (n) { buf[n - 1] = '\0'; inl[0] = '\0'; }
        } else if (is_space) {
            size_t n = strlen(buf); if (n + 1 < cap) { buf[n] = ' '; buf[n + 1] = '\0'; inl[0] = '\0'; }
        } else if (ev.ch >= 0x21 && ev.ch <= 0x7e) {   /* printable ASCII (credentials) */
            size_t n = strlen(buf); if (n + 1 < cap) { buf[n] = (char)ev.ch; buf[n + 1] = '\0'; inl[0] = '\0'; }
        }
    }
}

/* Tick a freshly-started client until it authenticates, fails, or is cancelled,
 * drawing a "connecting…" screen. Distinguishes auth-fail from unreachable via
 * the model's sticky last_error. */
/* The device code's screen (AUTH.md §8.11): where to go and what to enter --
 * large, since it is read across a room or copied onto a phone -- the URL as a
 * QR code where the terminal has room, the daemon's fingerprint where a browser
 * will warn about its certificate, and the time left. */
static void draw_device(const oca_model *m, int W, int H) {
    char qr[16384]; int qc = 0, qrow = 0;
    int have_qr = tk_qr_render(m->device_url, qr, sizeof qr, &qc, &qrow) == 0;
    int need = 10 + (m->device_fp[0] ? 3 : 0);
    int show_qr = have_qr && qc + 4 <= W && qrow + need <= H;
    int y = (H - (need + (show_qr ? qrow + 1 : 0))) / 2;
    if (y < 0) y = 0;
    int xm = W - 2;
    tk_text(2, y, xm, "Sign in from any device", TK_WHITE | TK_BOLD, TK_DEFAULT);
    tk_text(2, y + 2, xm, "Go to:", TK_DEFAULT, TK_DEFAULT);
    y += 3;
    y += tui_wrap(4, y, xm, m->device_url, TK_CYAN | TK_BOLD, TK_DEFAULT);
    char code[48];
    snprintf(code, sizeof code, "and enter the code   %s", m->device_code);
    tk_text(2, y + 1, xm, code, TK_YELLOW | TK_BOLD, TK_DEFAULT);
    y += 3;
    if (show_qr) {
        /* Light modules as white on black, whatever the terminal's colours. */
        const char *r = qr;
        for (int row = 0; row < qrow && *r; row++) {
            const char *e = strchr(r, '\n');
            char line[4096];
            size_t n = e ? (size_t)(e - r) : strlen(r);
            if (n >= sizeof line) n = sizeof line - 1;
            memcpy(line, r, n); line[n] = '\0';
            tk_text(4, y + row, W, line, TK_WHITE, TK_BLACK);
            r = e ? e + 1 : r + n;
        }
        y += qrow + 1;
    }
    if (m->device_fp[0]) {
        char fp[128];
        if (oca_fingerprint_format(m->device_fp, 0, fp, sizeof fp) == 0) {
            y += tui_wrap(2, y, xm, "Your browser will warn about this server's certificate. Go on only if its "
                                    "SHA-256 fingerprint is:", TK_DEFAULT, TK_DEFAULT);
            y += tui_wrap(4, y, xm, fp, TK_CYAN, TK_DEFAULT) + 1;
        }
    }
    uint64_t now = oca_model_now_ms();
    unsigned left = m->device_expires_ms > now ? (unsigned)((m->device_expires_ms - now) / 1000u) : 0;
    char t[80];
    snprintf(t, sizeof t, "Waiting …  %u:%02u left   (Esc to cancel)", left / 60, left % 60);
    tk_text(2, y, xm, t, TK_DEFAULT, TK_DEFAULT);
}

static int await_auth(oca_client *cl, const char *host, char *why, size_t whycap) {
    uint32_t opened = 0;                      /* the signin_seq whose URL was opened */
    uint32_t dev_opened = 0;                  /* ...and the device_seq */
    uint32_t cert_seen = 0, cert_err = 0;     /* a certificate judged, and its refusal */
    for (;;) {                                /* until it answers, refuses or hangs up, or Esc */
        oca_client_tick(cl);
        oca_model_use_linkifiers(oca_client_model(cl));   /* this workspace's, for what is drawn (MARKDOWN.md §4) */
        const oca_model *m = oca_client_model(cl);
        if (m->authed) return AUTH_R_OK;
        if (m->find_status) {                 /* started by its name, and no server found */
            snprintf(why, whycap, "'%s' not found: does not resolve in DNS", host);
            return AUTH_R_FAILED;
        }
        if (m->cert_seq != cert_seen) {
            cert_seen = m->cert_seq;
            if (tui_ask_trust(host, m->cert_fp, m->cert_changed)) {
                cert_err = m->error_seq;
                oca_client_trust_cert(cl, m->cert_fp);
            }
        }
        if (m->last_error[0] && !m->connected && !(cert_err && m->error_seq == cert_err)) {
            snprintf(why, whycap, "%s", m->last_error);
            return m->last_error_kind == OCA_CERR_UNREACHABLE ? AUTH_R_UNREACHABLE : AUTH_R_FAILED;
        }
        if (m->device_code[0]) {
            /* A device code: the core polls for ten minutes.
             * The page is opened here as well, where there is a desktop to open
             * it on; the code is shown for everywhere else. */
            if (dev_opened != m->device_seq) { dev_opened = m->device_seq; ocui_browser_open(m->device_url); }
            int W = tk_term_width(), H = tk_term_height();
            tk_term_clear();
            draw_device(m, W, H);
            tk_term_present();
            tk_event ev;
            if (tk_term_peek_event(&ev, 15) == TK_OK && ev.type == TK_EVENT_KEY &&
                (ev.key == TK_KEY_ESC || ev.key == TK_KEY_CTRL_C || ev.key == TK_KEY_CTRL_Q)) {
                oca_client_cancel_signin(cl);
                return AUTH_R_CANCELLED;
            }
            continue;
        }
        int waiting = m->signin_url[0] != '\0';
        if (waiting) {
            /* The person is in their browser: the core waits five minutes, so this
             * does too. The URL is opened once and always shown — a terminal has no
             * promise of a desktop behind it. */
            if (opened != m->signin_seq) { opened = m->signin_seq; ocui_browser_open(m->signin_url); }
        }
        int W = tk_term_width(), H = tk_term_height();
        tk_term_clear();
        char msg[320];
        if (waiting) snprintf(msg, sizeof msg, "Finish signing in in your browser …   (Esc to cancel)");
        else         snprintf(msg, sizeof msg, "Connecting to %s …   (Esc to cancel)", host);
        tk_text((W - (int)strlen(msg)) / 2, H / 2, W, msg, TK_WHITE | TK_BOLD, TK_DEFAULT);
        if (waiting) {
            const char *lead = "If it did not open, go to:";
            tk_text((W - (int)strlen(lead)) / 2, H / 2 + 2, W, lead, TK_DEFAULT, TK_DEFAULT);
            /* Wrapped, not truncated: half a URL signs nobody in. */
            int uw = W - 4; if (uw < 20) uw = 20;
            size_t ul = strlen(m->signin_url);
            for (size_t off = 0, row = 0; off < ul && (int)row < H / 2 - 4; off += (size_t)uw, row++) {
                char line[512];
                size_t n = ul - off < (size_t)uw ? ul - off : (size_t)uw;
                if (n >= sizeof line) n = sizeof line - 1;
                memcpy(line, m->signin_url + off, n); line[n] = '\0';
                tk_text(2, H / 2 + 3 + (int)row, W, line, TK_CYAN, TK_DEFAULT);
            }
        }
        tk_term_present();
        tk_event ev;
        if (tk_term_peek_event(&ev, 15) == TK_OK && ev.type == TK_EVENT_KEY &&
            (ev.key == TK_KEY_ESC || ev.key == TK_KEY_CTRL_C || ev.key == TK_KEY_CTRL_Q)) {
            oca_client_cancel_signin(cl);
            return AUTH_R_CANCELLED;
        }
    }
}

static int have_stored_token(const char *store_path, const char *key, const char *host, int port,
                             ocp_secret *secret);

/* Record a workspace in the book so the switcher can offer it later (REQ-012).
 * Best-effort: a store we can't open just means no switcher entry. */
static void remember_workspace(const char *key, const char *label, const char *user) {
    if (!g_store_path) return;
    oca_store *s = oca_store_open(g_store_path);
    if (!s) return;
    oca_store_set_secret(s, g_secret);
    oca_store_workspace_remember(s, key, label, user, ocs_clock_wall_ms());
    oca_store_close(s);
}

/* Drive the sign-in box + connect, retrying on failure, until authenticated or the
 * user quits. On success fills `w` (client + key/label/user) and returns 1.
 * `initial_user` pre-fills the username when re-signing into a known workspace. */
static int run_login(const char *initial_workspace, const char *initial_user,
                     const char *store_path, ocp_secret *secret, ws_session *w) {
    login_form f; memset(&f, 0, sizeof f);
    snprintf(f.workspace, sizeof f.workspace, "%s", initial_workspace ? initial_workspace : "");
    snprintf(f.user, sizeof f.user, "%s", initial_user ? initial_user : "");
    f.remember = 1;
    char err[320]; err[0] = '\0';
    for (;;) {
        if (login_dialog(&f, err[0] ? err : NULL) == LOGIN_QUIT) return 0;
        const char *cred = "";   /* the core signs in through the browser or a code */
        /* Filed under the workspace as the person named it, not the address it
         * resolved to this time. */
        char key[288];
        if (oca_workspace_key(f.workspace, oca_default_suffix(), key, sizeof key) != 0)
            oca_hostport(f.ep.host, f.ep.port, key, sizeof key);
        /* With the fingerprint the workspace published, if it did (ARCH-10): the
         * first connection is checked against it instead of trusted blind. */
        oca_client *cl = f.device
            ? oca_client_start_device(key, f.ep.host, f.ep.port, store_path, secret, f.remember, f.ep.fingerprint)
            : oca_client_start_verified(key, f.ep.host, f.ep.port, cred, store_path, secret, f.remember,
                                       f.ep.fingerprint);
        if (!cl) { snprintf(err, sizeof err, "could not start the client"); continue; }
        char why[200] = "";
        int res = await_auth(cl, f.ep.host, why, sizeof why);
        if (res == AUTH_R_OK) {
            memset(w, 0, sizeof *w);
            w->cl = cl;
            snprintf(w->key,   sizeof w->key,   "%s", key);
            snprintf(w->label, sizeof w->label, "%s", f.workspace[0] ? f.workspace : f.ep.host);
            snprintf(w->user,  sizeof w->user,  "%s", f.user);
            /* Only remember it if the user asked us to keep the credential —
             * "remember me" off means leave no trace of this workspace. */
            if (f.remember) remember_workspace(w->key, w->label, w->user);
            return 1;
        }
        oca_client_stop(cl);
        if (res == AUTH_R_CANCELLED) return 0;
        if (res == AUTH_R_UNREACHABLE) snprintf(err, sizeof err, "could not reach %s", f.ep.host);
        else if (why[0] && strcmp(why, "auth failed") != 0)
                                      snprintf(err, sizeof err, "%s", why);
        else                          snprintf(err, sizeof err, "sign-in failed");
    }
}

/* Open (or re-focus) a workspace from the switcher. A stored session token
 * reconnects silently; without one we fall back to the sign-in box pre-filled with
 * what the book knows. Returns the session index, or -1 if it didn't open. */
static int open_workspace(const char *key, const char *label, const char *user) {
    int existing = ws_find(key);
    if (existing >= 0) return existing;                  /* already open */
    if (g_nws >= MAX_WS) return -1;

    /* The book remembers what the person typed; that is looked up again rather
     * than trust an address from last time. An entry from when the key WAS the
     * address resolves as itself. */
    const char *named = (label && label[0]) ? label : key;
    ws_session *w = &g_ws[g_nws];
    char host[300];
    oca_lookup_name(named, host, sizeof host);
    char nkey[288];
    if (oca_workspace_key(named, oca_default_suffix(), nkey, sizeof nkey) != 0)
        snprintf(nkey, sizeof nkey, "%s", key);
    if (strcmp(nkey, key) != 0) {
        /* The book's entry is under the old key: move it, so the switcher does not
         * show the workspace twice. */
        oca_store *st = g_store_path ? oca_store_open(g_store_path) : NULL;
        if (st) { oca_store_set_secret(st, g_secret); oca_store_adopt(st, nkey, key); oca_store_close(st); }
        if (ws_find(nkey) >= 0) return ws_find(nkey);
        key = nkey;
    }

    if (have_stored_token(g_store_path, key, "", 0, g_secret)) {
        oca_client *cl = oca_client_start_named(key, named, g_store_path, g_secret, 1);
        if (!cl) return -1;
        char why[200] = "";
        int res = await_auth(cl, host, why, sizeof why);
        if (res != AUTH_R_OK) {               /* token stale/rejected, or the person gave up */
            oca_client_stop(cl);
            if (res == AUTH_R_CANCELLED) return -1;
        } else {
            memset(w, 0, sizeof *w);
            w->cl = cl;
            snprintf(w->key,   sizeof w->key,   "%s", key);
            snprintf(w->label, sizeof w->label, "%.255s", (label && label[0]) ? label : key);
            snprintf(w->user,  sizeof w->user,  "%s", user ? user : "");
            remember_workspace(w->key, w->label, w->user);
            return g_nws++;
        }
    }
    if (!run_login(label, user, g_store_path, g_secret, w)) return -1;
    return g_nws++;
}

/* Is a still-valid session token stored for this workspace? If so we skip the
 * sign-in box and let the net thread reconnect silently. */
static int have_stored_token(const char *store_path, const char *key, const char *host, int port,
                             ocp_secret *secret) {
    oca_store *s = store_path ? oca_store_open(store_path) : NULL;
    if (!s && !secret) return 0;
    if (s) oca_store_set_secret(s, secret);   /* look in the keyring too */
    /* Under the workspace as named — and, for an entry from when the key was the
     * address, under that: the net thread moves it across on first use. */
    char inst[288]; oca_hostport(host, port, inst, sizeof inst);
    uint8_t tok[OCW_SESSION_TOKEN_LEN];
    uint64_t now = ocs_clock_wall_ms();
    int has = s ? (oca_store_load_session(s, key, tok, NULL, now) ||
                   oca_store_load_session(s, inst, tok, NULL, now)) : 0;
    oca_store_close(s);
    return has;
}

int main(int argc, char **argv) {
    colors_start();
    oca_net_app_name("Terminal");
    if (argc >= 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
        printf("openchime-tui %s (protocol %u)\n", OCW_BUILD_ID, (unsigned)OCW_PROTOCOL_VERSION);
        return 0;
    }
    if (argc >= 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        fprintf(stderr, "usage: %s [<workspace>]\n"
                        "       %s <host> <port>\n"
                        "  With no workspace a sign-in box is shown; local accounts sign in\n"
                        "  in the browser or with a device code (AUTH.md).\n",
                        argv[0], argv[0]);
        return 0;
    }
    /* Adopt the environment's locale so termbox2's iswprint() check recognizes
     * non-ASCII codepoints as printable — without this it renders every emoji /
     * wide glyph as U+FFFD, defeating the whole point of utf8proc. */
    setlocale(LC_ALL, "");

    static ocui_tui_prefs cfg, file_cfg;
    ocui_tui_prefs_load(&cfg);
    file_cfg = cfg;          /* the machine-local base; synced settings layer over it */
    g_cfg = &cfg;

    const char *store_path = resolve_store_path();
    /* Prefer the OS keyring for the session token; NULL (headless / no keyring)
     * falls back to the SQLite store. Owned here, freed after the client stops. */
    ocp_secret *secret = ocp_secret_open_os(ocs_env_secret_service());
    oca_sidebar_opts_defaults(&g_sb);
    g_store_path = store_path;    /* the switcher reads the book from here */
    g_secret = secret;

    /* Decide how to connect. Three shapes:
     *   <host> <port> : dev/local direct connect (argv[2] is a port);
     *   <workspace>   : resolve by DNS (REQ-010), then connect;
     *   (nothing)     : show the sign-in box (REQ-020).
     * Connect directly when a session token is
     * already stored; otherwise prompt. A resolution failure is reported
     * distinctly from connect/auth failure (REQ-011). */
    char host[256] = ""; int port = 0; const char *cred = NULL;
    char key0[288] = "";                       /* the first workspace's store key */
    char published_fp[96] = "";                /* what `.well-known` named, if anything */
    int direct = 0;
    const char *prefill = "";

    if (argc >= 3 && all_digits(argv[2])) {          /* dev host:port */
        snprintf(host, sizeof host, "%s", argv[1]);
        port = atoi(argv[2]);
        oca_hostport(host, port, key0, sizeof key0);   /* an address IS its name here */
        direct = 1;
    } else if (argc >= 2 || cfg.workspace[0]) {       /* workspace mode (arg or config default) */
        const char *inst = (argc >= 2) ? argv[1] : cfg.workspace;
        oca_endpoint ep;
        /* Nothing is drawn yet, so this may block; Ctrl+C ends it. */
        fprintf(stderr, "Connecting to %s …   (Ctrl+C to cancel)\n", inst);
        oca_resolve_status st = oca_resolve(inst, oca_default_suffix(), &ep);
        if (st == OCA_RESOLVE_BAD_WORKSPACE) { fprintf(stderr, "openchime: invalid workspace '%s'\n", inst); return 2; }
        if (st == OCA_RESOLVE_NOT_FOUND)    { fprintf(stderr, "openchime: workspace '%s' not found: it does not resolve in DNS\n", inst); return 3; }
        if (st == OCA_RESOLVE_BAD_METADATA) { fprintf(stderr, "openchime: workspace '%s' publishes discovery metadata that is not valid\n", inst); return 3; }
        snprintf(host, sizeof host, "%s", ep.host);
        port = ep.port;
        /* Out of the block with the address it belongs to: the connection is
         * opened further down, and the published fingerprint (ARCH-10) has to
         * reach it. */
        snprintf(published_fp, sizeof published_fp, "%s", ep.fingerprint);
        if (oca_workspace_key(inst, oca_default_suffix(), key0, sizeof key0) != 0)
            oca_hostport(host, port, key0, sizeof key0);
        if (have_stored_token(store_path, key0, host, port, secret)) { cred = ""; direct = 1; }  /* silent reconnect */
        else                                                       { prefill = inst; direct = 0; }  /* prompt */
    }                                                /* else: no args -> sign-in box */
    if (!cred) cred = "";

    if (tk_term_init() != TK_OK) {
        fprintf(stderr, "failed to init terminal (need a tty)\n");
        return 1;
    }
    tk_term_set_input_mode(TK_INPUT_ESC | (cfg.mouse ? TK_INPUT_MOUSE : 0));
    tk_term_set_output_mode(TK_OUTPUT_256);   /* 256-color theme (tuikit tk_theme) */

    /* The first session. Everything after this point works through g_ws, so the
     * command line is just one more way to open a workspace. */
    if (direct) {
        oca_client *c0 = oca_client_start_verified(key0, host, port, cred, store_path, secret,
                                                 1, published_fp);
        if (!c0) { tk_term_shutdown(); ocp_secret_free(secret); fprintf(stderr, "failed to start client\n"); return 1; }
        ws_session *w = &g_ws[0];
        memset(w, 0, sizeof *w);
        w->cl = c0;
        snprintf(w->key,   sizeof w->key,   "%s", key0);
        /* Fall back to the full "host:port", not the bare host — two dev
         * workspaces on the same host would otherwise be indistinguishable
         * in the switcher. */
        snprintf(w->label, sizeof w->label, "%.255s", prefill[0] ? prefill : w->key);
        /* `cred` is "" (a stored-token reconnect, or the browser). */
        const char *colon = strchr(cred, ':');
        if (colon && colon > cred) {
            size_t ul = (size_t)(colon - cred);
            if (ul >= sizeof w->user) ul = sizeof w->user - 1;
            memcpy(w->user, cred, ul); w->user[ul] = '\0';
        }
        g_nws = 1;
        remember_workspace(w->key, w->label, w->user);
    } else if (run_login(prefill, NULL, store_path, secret, &g_ws[0])) {
        g_nws = 1;
    } else {
        tk_term_shutdown();       /* user quit the sign-in box */
        ocp_secret_free(secret);
        return 0;
    }
    g_active = 0;
    oca_client *cl = g_ws[0].cl;

    char composer[COMPOSER_CAP];
    size_t clen = 0;
    composer[0] = '\0';
    size_t focus = 0;
    int scroll = 0;
    int switcher_open = 0, wsel = 0;          /* workspace switcher (Ctrl+W) */
    int storage_open = 0;                     /* /storage overlay (REQ-214) */
    int blocks_open = 0;                      /* an admin's list of blocks */
    int calls_open = 0, csel = 0;             /* the call history (CALLS.md §1) */
    uint64_t cpage_id = 0;                    /* ...and a call's page, open */
    int audit_open = 0;                       /* /audit overlay (REQ-251) */
    int alerts_open = 0, asel = 0;            /* the daemon's critical failures (REQ-263) */
    int summary_ui = 0, ssel = 0;             /* the open summary's overlay (REQ-310) */
    uint64_t jump_mid = 0;                    /* a summary item's message, being found */
    time_t jump_since = 0;
    int jump_asked = 0;
    /* Jump to a date: the conversation, the thread in it (0 for the main
     * scroll) and the local midnight asked for, until the daemon's answer (the
     * model's found_seq past found_seen) arrives. date_thread: the prompt open
     * is for the open thread's replies. */
    uint64_t date_cid = 0, date_parent = 0, date_day = 0;
    int date_thread = 0;
    uint32_t found_seen = 0;
    int help_open = 0;
    int profile_open = 0;                     /* /profile identity modal */
    uint64_t profile_uid = 0;                 /* whose: 0 for mine */
    uint64_t prompt_pf = 0;                   /* the workspace field PROMPT_PFVALUE fills */
    int deactivate_ask = 0;                   /* "Deactivate account": y/N before it is sent */
    /* The snippet open over the screen (REQ-226): which, its title and
     * language, and the first line shown. */
    uint64_t sv_id = 0; int sv_top = 0, sv_lang = 0, sv_lines = 0;
    /* A message's source open over the screen: its body, copied when it
     * opened, and the first row shown. */
    char *src_text = NULL; int src_top = 0, src_lines = 0;
    /* A snippet's title, or its file name when it has none: room for either. */
    char sv_title[sizeof ((oca_attachment *)0)->filename > sizeof ((oca_attachment *)0)->title
                  ? sizeof ((oca_attachment *)0)->filename : sizeof ((oca_attachment *)0)->title] = "";
    int ac_idx = 0;                           /* autocomplete cycle index */
    int panel = 0;                            /* 0 composer · 1 channels · 2 messages · 3 members */
    int msg_sel = -1, mem_sel = 0;            /* selection within the messages / members panel */
    uint64_t editing = 0;                     /* message id being edited (0 = none) */
    int picker_open = 0, esel = 0;            /* emoji picker (r on a message) */
    char eq[32] = ""; size_t eqlen = 0;       /* picker query */
    uint64_t picker_cid = 0, picker_mid = 0;  /* message being reacted to */
    uint64_t last_focus_cid = 0;
    time_t last_typing = 0;                   /* throttle outbound TYPING signals */
    int running = 1, logging_out = 0;

    /* Action menu (tuikit, menu-driven) — messages, members, and the global
     * launcher (Ctrl-K). Filterable so the launcher is a fuzzy action finder. */
    int action_open = 0; uint64_t act_cid = 0, act_mid = 0, act_uid = 0;
    const char *act_title = "Actions";
    tk_list action_menu;
    tk_list_opts action_opts = { NULL, menu_count, menu_text, NULL, 1 };
    tk_list_init(&action_menu, &action_opts);
    /* An app's view shown again as its menu, where the person was in it. */
#define BK_REOPEN(model) do {                                                          \
        const char *bt_ = g_bk.view ? bk_view_menu((model), g_bk.view) : NULL;          \
        if (bt_) { act_title = bt_; action_open = 1; tk_list_reset_filter(&action_menu); } \
    } while (0)
    static char bk_ptitle[400];

    /* Prompt dialog (tuikit tk_input in a modal) — replaces /create /search /dm
     * /nick with a discoverable text prompt. */
    enum { PROMPT_NONE = 0, PROMPT_NEWCHAN, PROMPT_SEARCH, PROMPT_NICK, PROMPT_UPLOAD,
           PROMPT_DND, PROMPT_WEBHOOK, PROMPT_INVITE, PROMPT_DATE, PROMPT_MOVE, PROMPT_REMIND, PROMPT_PFVALUE, PROMPT_OOO,
           PROMPT_TODO_MARK, PROMPT_TODO_ADD, PROMPT_TODO_RENAME, PROMPT_AGENT_NAME, PROMPT_AGENT_TOKEN, PROMPT_APP_PATH, PROMPT_APP_KEY, PROMPT_APP_CODE, PROMPT_APP_SECRET, PROMPT_APP_SECRET_VALUE,
           PROMPT_CONN_CODE, PROMPT_NEWCHAN_TOPIC, PROMPT_EMAIL, PROMPT_EMAILTO, PROMPT_DMCONV, PROMPT_CALL,
           PROMPT_BLOCK };   /* PROMPT_BLOCK: an app's element, typed (APPS.md §7.2) */
    /* A new channel's name, kept while its topic is asked for. */
    static char newchan_name[OCW_MAX_CHANNEL_NAME + 1];
    /* A move into a private channel (REQ-053): y/N, naming who will no longer
     * see it, before it is sent. */
    uint64_t move_ask_mid = 0, move_ask_to = 0;
    char move_ask_text[400] = "";
    uint32_t reminder_seen = 0;               /* the model's reminder_seq, told (REQ-283) */
    uint32_t refused_seen = 0;                /* the model's refused_seq, put back */
    const char *ooo_err = NULL;               /* why the out-of-office prompt asks again */
    int await_invite = 0;   /* open the roster on the invitation once it is made */
    /* The invite prompt's explanation, which names the provider, and what was
     * wrong with the last answer ("" when nothing was). */
    char invite_note[128] = ""; const char *invite_note2 = ""; const char *invite_err = "";
    int prompt_kind = PROMPT_NONE; const char *prompt_title = "";
    tk_input prompt_input; tk_input_init(&prompt_input, 0, "");

    /* Global action launcher (tuikit tk_palette, Ctrl-K / ':'). */
    int launcher_open = 0;
    tk_palette launcher; tk_palette_init(&launcher, "Commands");
    /* "New direct message": the people picker (a tk_palette, as the launcher). */
    int dmpick_open = 0;
    int bmpick_open = 0;
    tk_palette bmpick; tk_palette_init(&bmpick, "Bookmarks");
    tk_palette dmpick; tk_palette_init(&dmpick, "New direct message");

    while (running) {
        /* Tick EVERY workspace, not just the visible one: a background session
         * has to keep receiving so its unread count is live in the switcher
         * (REQ-014). Only the active session is rendered, below. */
        /* The invitation just made: show it where it is printed, the roster. */
        if (await_invite && g_nws && g_active < g_nws &&
            oca_client_model(g_ws[g_active].cl)->invite_token[0]) {
            await_invite = 0;
            oca_client_toggle_roster(g_ws[g_active].cl, 1);
        }
        for (int i = 0; i < g_nws; i++) {
            oca_client_tick(g_ws[i].cl);
            /* Fetched bytes: a snippet's text (REQ-226); nothing else here asks. */
            {
                uint64_t fid = 0; size_t flen = 0; uint8_t *fd;
                while ((fd = oca_model_take_attachment((oca_model *)oca_client_model(g_ws[i].cl), &fid, &flen)))
                    if (!tui_snip_take(fid, fd, flen)) free(fd);
                uint8_t frung;
                while (oca_model_take_missing((oca_model *)oca_client_model(g_ws[i].cl), &fid, &frung)) tui_snip_missed(fid);
            }
            /* Each session pulls its own synced settings bucket once per
             * authenticated connection (a reconnect re-pulls). */
            const oca_model *wm = oca_client_model(g_ws[i].cl);
            if (!wm->connected) g_ws[i].settings_req = 0;
            else if (wm->authed && !g_ws[i].settings_req) {
                oca_client_list_settings(g_ws[i].cl);
                /* And the notification state, which carries whom this person
                 * has muted: their messages show folded away here too. */
                oca_client_list_notify_prefs(g_ws[i].cl);
                /* And the notification state, which carries whom this person
                 * blocks and who may start a DM with them. */
                oca_client_list_notify_prefs(g_ws[i].cl);
                g_ws[i].settings_req = 1;
            }
        }
        /* The active workspace's connection met a certificate to judge (ARCH-10),
         * after sign-in -- a certificate that changed under a live session: asked
         * as at sign-in. Declined, it stays refused, and a retry (Ctrl+R) asks
         * again. A connection that is up has had its answer. */
        {
            ws_session *a = &g_ws[g_active];
            const oca_model *am = oca_client_model(a->cl);
            if (am->connected) a->cert_seen = am->cert_seq;
            else if (am->cert_seq != a->cert_seen) {
                a->cert_seen = am->cert_seq;
                if (tui_ask_trust(a->label, am->cert_fp, am->cert_changed))
                    oca_client_trust_cert(a->cl, am->cert_fp);
            }
        }
        /* The active workspace's session was refused and its connection has given
         * up: open its sign-in, with what the book knows filled in, rather than
         * leave an error line over a workspace that will never come back. */
        if (oca_client_model(g_ws[g_active].cl)->signed_out) {
            ws_session again;
            char label[256], user[128];
            snprintf(label, sizeof label, "%s", g_ws[g_active].label);
            snprintf(user,  sizeof user,  "%s", g_ws[g_active].user);
            dictate_let_go(g_ws[g_active].cl);
            call_let_go(g_ws[g_active].cl);
            oca_client_stop(g_ws[g_active].cl);
            if (run_login(label, user, g_store_path, g_secret, &again)) {
                g_ws[g_active] = again;
            } else if (g_nws > 1) {
                /* They declined: close this workspace and show another. */
                for (int i = g_active; i < g_nws - 1; i++) g_ws[i] = g_ws[i + 1];
                g_nws--;
                g_active = 0;
            } else {
                /* The only workspace, and it is already stopped: nothing is left for
                 * the teardown below to stop a second time. */
                g_nws = 0;
                running = 0;
                break;
            }
            g_sb_loaded = 0;
        }
        cl = g_ws[g_active].cl;
        listen_tick(cl, focus);
        dictate_tick(cl, focus, composer, &clen, sizeof composer);
        ocui_call_tick(call_of(cl), ocs_clock_mono_ms());
        dm_exists_tick(oca_client_model(cl));

        const oca_model *m = oca_client_model(cl);
        /* Fold the active workspace's synced sidebar prefs in once they land, so
         * collapse/sort/filter survive a restart without the client storing
         * anything locally (ARCH-88). */
        if (!g_sb_loaded && m->settings_synced && oca_model_setting(m, oca_sidebar_key(0))) {
            sidebar_opts_load(m);
            g_sb_loaded = 1;
        }
        colors_sync(m);                   /* this client's channel colours */
        if (focus >= m->n_channels) focus = m->n_channels ? m->n_channels - 1 : 0;
        /* Encrypted DMs: say what changed, and select the DM just asked for. */
        e2e_watch((oca_model *)m, &focus);
        /* Layer the active workspace's synced settings over the file defaults,
         * re-arming mouse input if that pref flipped. */
        if (apply_synced_settings(&cfg, &file_cfg, m))
            tk_term_set_input_mode(TK_INPUT_ESC | (cfg.mouse ? TK_INPUT_MOUSE : 0));
        /* After /logout, close that workspace once the server has dropped it —
         * and only quit when it was the last one open. */
        if (logging_out && !m->connected) {
            dictate_let_go(cl);
            call_let_go(cl);
            oca_client_stop(cl);
            for (int i = g_active; i + 1 < g_nws; i++) g_ws[i] = g_ws[i + 1];
            g_nws--;
            logging_out = 0;
            if (g_nws == 0) { running = 0; continue; }
            if (g_active >= g_nws) g_active = g_nws - 1;
            /* Adopt the newly-active workspace's saved view state. */
            cl = g_ws[g_active].cl;
            focus = g_ws[g_active].focus; scroll = g_ws[g_active].scroll;
            snprintf(composer, sizeof composer, "%s", g_ws[g_active].composer);
            clen = strlen(composer);
            last_focus_cid = g_ws[g_active].last_focus_cid;
            msg_sel = -1;
            m = oca_client_model(cl);
            if (focus >= m->n_channels) focus = m->n_channels ? m->n_channels - 1 : 0;
        }

        /* A jump to a date answered: open that conversation at the message, as
         * a summary item's is, and say so when it is not on the day asked. */
        /* The thread the mark was in is gone, or another is open: no mark. */
        if (g_thread_mark >= 0 && (!m->thread_open || m->thread_parent != g_thread_mark_root)) g_thread_mark = -1;
        if (date_cid && m->found_seq != found_seen) {
            found_seen = m->found_seq;
            if (m->found_channel == date_cid && m->found_parent == date_parent) {
                size_t idx = m->n_channels;
                for (size_t k = 0; k < m->n_channels; k++) if (m->channels[k].channel_id == date_cid) idx = k;
                int landed = 0;
                if (date_parent) {
                    /* In the open thread: the reply is marked and kept in view. */
                    if (!m->found_mid) snprintf(g_closed_note, sizeof g_closed_note, "There are no replies here yet.");
                    else if (m->thread_open && m->thread_channel == date_cid && m->thread_parent == date_parent) {
                        for (size_t k = 0; k < m->n_thread_msgs; k++)
                            if (m->thread_msgs[k].message_id == m->found_mid) {
                                g_thread_mark = (int)k; g_thread_mark_root = date_parent; scroll = 0; landed = 1;
                            }
                        if (!landed) snprintf(g_closed_note, sizeof g_closed_note, "That reply is not loaded in this thread.");
                    }
                } else if (!m->found_mid) snprintf(g_closed_note, sizeof g_closed_note, "There are no messages here yet.");
                else if (idx < m->n_channels) {
                    focus = idx; scroll = 0; msg_sel = -1; last_focus_cid = date_cid; g_hold_unread = 0;
                    jump_mid = m->found_mid; jump_asked = 0; jump_since = ocs_clock_wall_s();
                    landed = 1;
                }
                if (landed) {
                    time_t ta = (time_t)(date_day / 1000), tg = (time_t)(m->found_time / 1000);
                    struct tm va, vg;
                    if (ocs_localtime_r(&ta, &va) && ocs_localtime_r(&tg, &vg) &&
                        (va.tm_year != vg.tm_year || va.tm_yday != vg.tm_yday)) {
                        char a[24], g[24];
                        strftime(a, sizeof a, "%d %B", &va);
                        strftime(g, sizeof g, "%d %B", &vg);
                        snprintf(g_closed_note, sizeof g_closed_note, "No %s on %s; showing the %s, %s.",
                                 date_parent ? "replies" : "messages",
                                 a[0] == '0' ? a + 1 : a, m->found_exact ? "next" : "last before it",
                                 g[0] == '0' ? g + 1 : g);
                    }
                }
                date_cid = date_parent = date_day = 0;
            }
        }
        /* An app's modal opened, changed or closed, or its Home tab come
         * (APPS.md §7.2): shown as its menu, or put away. */
        {
            uint64_t bk_show = 0, bk_home = 0;
            int bk_gone = 0;
            if (bk_views_changed(m, &bk_show, &bk_gone, &bk_home)) {
                uint64_t bv = bk_show ? bk_show : bk_home;
                const char *bt = bv ? bk_view_menu(m, bv) : NULL;
                if (bt) {
                    if (!(action_open && act_title == g_bk_title)) action_menu.sel = action_menu.top = 0;
                    act_title = bt; action_open = 1; tk_list_reset_filter(&action_menu);
                } else if (bk_gone && action_open && (act_title == g_bk_title || act_title == g_bk_sub_title)) action_open = 0;
            }
        }
        /* An external select's options, come from its app: its menu. */
        if (bk_options_came(cl)) {
            act_title = g_bk_sub_title; action_menu.sel = action_menu.top = 0;
            action_open = 1; tk_list_reset_filter(&action_menu);
        }
        /* A reminder come due (REQ-283): said once, on the status line. */
        if (m->reminder_seq != reminder_seen) {
            reminder_seen = m->reminder_seq;
            const oca_channel *rc = oca_model_channel((oca_model *)m, m->reminder_channel);
            if (rc && rc->kind != OCW_CHANNEL_KIND_DM && rc->name && rc->name[0])
                snprintf(g_closed_note, sizeof g_closed_note, "Reminder: a message you saved in #%s.", rc->name);
            else
                snprintf(g_closed_note, sizeof g_closed_note, "Reminder: a message you saved.");
        }
        /* A send the workspace's content check refused (DLP.md): said on the
         * status line, and its text back in the composer when that is the
         * conversation shown and nothing new has been typed. */
        if (m->refused_seq != refused_seen) {
            refused_seen = m->refused_seq;
            if (m->refused_text && clen == 0 && focus < m->n_channels &&
                (m->refused_thread ? m->thread_open && m->thread_channel == m->refused_channel && m->thread_parent == m->refused_thread
                                   : !m->thread_open && m->channels[focus].channel_id == m->refused_channel)) {
                snprintf(composer, sizeof composer, "%s", m->refused_text);
                clen = strlen(composer);
            }
            snprintf(g_closed_note, sizeof g_closed_note, "%s", m->last_error);
        }
        if (g_tsnip_cl != cl) { g_tsnip_pending = 0; g_n_tsnip_lost = 0; }   /* the other's to answer, not this one's */
        g_tsnip_cl = cl;
        /* Lazy backfill + keep the focused channel marked read. */
        if (focus < m->n_channels) {
            uint64_t cid = m->channels[focus].channel_id;
            oca_client_backfill(cl, cid);
            if (cid != last_focus_cid) {
                oca_client_channel_visited(cl, cid, ocs_clock_wall_ms());   /* for tidying up */
                scroll = 0; msg_sel = -1; last_focus_cid = cid; g_hold_unread = 0;
                /* A summary is of the conversation it was asked in, and only while
                 * you stay there (as Slack's are). */
                if (m->summary_open && m->summary_channel != cid) { oca_client_close_summary(cl); summary_ui = 0; }
                jump_mid = 0;
            }
            /* Going to a summary item's message: select it once it is loaded,
             * asking for the history around it if it is not. */
            if (jump_mid) {
                const oca_channel *jc = &m->channels[focus];
                int found = -1;
                for (size_t k = 0; k < jc->n_msgs && found < 0; k++) if (jc->msgs[k].message_id == jump_mid) found = (int)k;
                if (found >= 0) { panel = 2; msg_sel = found; jump_mid = 0; }
                else if (!jump_asked) { oca_client_history_around(cl, cid, jump_mid, 40); jump_asked = 1; }
                else if (ocs_clock_wall_s() - jump_since > 5) jump_mid = 0;   /* not in this conversation's history */
            }
            if (cid != g_hold_unread) oca_client_mark_read(cl, cid);
        }

        /* One present per frame: render() and the overlays all draw into the back
         * buffer, then a single tk_term_present() below diffs it to the screen. (Two
         * presents per frame — base then overlay — flicker the overlay.) */
        render(cl, focus, composer, clen, scroll, help_open, ac_idx, panel, msg_sel, mem_sel, editing);
        if (sv_id) {
            if (!tui_snip_text(sv_id, &(size_t){0})) tui_snip_want(sv_id);
            sv_lines = tui_snip_view_draw(sv_id, sv_title, sv_lang, sv_top);
        }
        if (src_text) src_lines = tui_src_view_draw(src_text, src_top);
        if (deactivate_ask)
            tk_modal_confirm(tk_term_width(), tk_term_height(),
                             "Deactivate your account? You will be signed out everywhere and "
                             "cannot sign in; an owner or admin can bring it back. The only "
                             "owner must make another first. [y/N]");
        if (move_ask_mid) tk_modal_confirm(tk_term_width(), tk_term_height(), move_ask_text);
        if (action_open) {
            int mh = g_nmenu + 3; if (mh > tk_term_height() - 2) mh = tk_term_height() - 2;
            /* As wide as its longest item (a summary's line is long), within
             * the screen; never narrower than the usual 34. */
            int mw = 34;
            for (int k = 0; k < g_nmenu; k++) {
                int lw = tk_str_width(g_menu[k].label) + 4;
                if (lw > mw) mw = lw;
            }
            if (mw > tk_term_width() - 4) mw = tk_term_width() - 4;
            tk_rect in = tk_modal_begin(tk_term_width(), tk_term_height(), mw, mh, act_title);
            tk_list_draw(&action_menu, in);
        }
        if (prompt_kind == PROMPT_INVITE) {
            /* The input, what was wrong with the last answer, and the two lines
             * that say what the address has to be. */
            const tk_theme *pth = tk_theme_active();
            tk_rect in = tk_modal_begin(tk_term_width(), tk_term_height(), 66, 6, prompt_title);
            tk_input_draw(&prompt_input, (tk_rect){ in.x, in.y, in.w, 1 }, 1);
            if (invite_err[0]) tk_text(in.x, in.y + 1, in.x + in.w, invite_err, TK_RED | TK_BOLD, pth->bg);
            tk_text(in.x, in.y + 2, in.x + in.w, invite_note, pth->muted, pth->bg);
            tk_text(in.x, in.y + 3, in.x + in.w, invite_note2, pth->muted, pth->bg);
        } else if (prompt_kind == PROMPT_OOO) {
            /* The input, and what was wrong with the last answer. */
            const tk_theme *pth = tk_theme_active();
            tk_rect in = tk_modal_begin(tk_term_width(), tk_term_height(), 76, 4, prompt_title);
            tk_input_draw(&prompt_input, (tk_rect){ in.x, in.y, in.w, 1 }, 1);
            if (ooo_err) tk_text(in.x, in.y + 1, in.x + in.w, ooo_err, TK_RED | TK_BOLD, pth->bg);
        } else if (prompt_kind) {
            tk_rect in = tk_modal_begin(tk_term_width(), tk_term_height(), 46, 3, prompt_title);
            tk_input_draw(&prompt_input, (tk_rect){ in.x, in.y, in.w, 1 }, 1);
        }
        if (launcher_open) tk_palette_draw(&launcher, tk_term_width(), tk_term_height());
        if (dmpick_open) tk_palette_draw(&dmpick, tk_term_width(), tk_term_height());
        if (bmpick_open) tk_palette_draw(&bmpick, tk_term_width(), tk_term_height());
        if (picker_open) draw_picker(eq, esel);
        if (profile_open) draw_profile(oca_client_model(cl), profile_uid, tk_term_width(), tk_term_height());
        if (switcher_open) draw_switcher(wsel);
        if (storage_open) draw_storage(oca_client_model(cl), tk_term_width(), tk_term_height());
        if (blocks_open) draw_blocks(oca_client_model(cl), tk_term_width(), tk_term_height());
        {   /* agents: a token minted is taken to be shown once; tokens asked for open as a list */
            oca_model *am = (oca_model *)oca_client_model(cl);
            if (am->agent_token[0])
                oca_model_take_agent_token(am, g_tok_shown, sizeof g_tok_shown, &g_tok_agent, NULL,
                                          g_tok_scopes, sizeof g_tok_scopes);
            /* AI clients: what a code names opens as the choice; a list asked for opens as it lands. */
            if (am->conn_req_open && !action_open && !prompt_kind) {
                menu_build_conn_request(am);
                act_title = g_conn_title;
                action_menu.sel = action_menu.top = 0;
                action_open = 1; tk_list_reset_filter(&action_menu);
                am->conn_req_open = 0;   /* asked once; the code is kept for the answer */
            }
            /* Apps: an install's secrets, or a refusal, taken to be shown once;
             * the list, or the keys, opening as they land. */
            if (am->app_secrets_install)
                oca_model_take_app_secrets(am, g_app_bot, g_app_level, g_app_signing, g_app_client, sizeof g_app_bot, &g_app_secrets_for);
            if (am->app_hook_install) oca_model_take_app_hook(am, g_app_hook, sizeof g_app_hook, &g_app_secrets_for);
            if (g_links_await && am->app_links_have && !action_open && !prompt_kind) {
                menu_build_links(am);
                act_title = g_links_all ? "Everyone's accounts connected to apps: Enter ends one" : "Accounts connected to apps: Enter ends one";
                g_links_await = 0;
                action_menu.sel = action_menu.top = 0;
                action_open = 1; tk_list_reset_filter(&action_menu);
            }
            if (am->app_refusal[0]) oca_model_take_app_refusal(am, g_app_refused, sizeof g_app_refused);
            if (am->app_code_have && !g_app_code_shown && !action_open && !prompt_kind) {
                menu_build_app_code(am);
                act_title = g_app_title;
                g_app_code_shown = 1;   /* opened once; the code is kept for the answer */
                action_menu.sel = action_menu.top = 0;
                action_open = 1; tk_list_reset_filter(&action_menu);
            }
            if (g_apps_await && am->apps_have && !action_open && !prompt_kind) {
                menu_build_apps(am);
                act_title = "Apps: Enter opens one";
                g_apps_await = 0;
                action_menu.sel = action_menu.top = 0;
                action_open = 1; tk_list_reset_filter(&action_menu);
            }
            if (g_keys_await && am->app_dels_have && !action_open && !prompt_kind) {
                menu_build_app_keys(am);
                act_title = "Delegate keys: Enter removes one";
                g_keys_await = 0;
                action_menu.sel = action_menu.top = 0;
                action_open = 1; tk_list_reset_filter(&action_menu);
            }
            if (g_conn_await && !action_open && !prompt_kind &&
                (g_conn_await == 1 || am->all_conns_known)) {
                menu_build_conns(am, g_conn_await == 2);
                act_title = g_conn_await == 2 ? "Everyone's AI clients: Enter revokes one" : "Your AI clients: Enter revokes one";
                g_conn_await = 0;
                action_menu.sel = action_menu.top = 0;
                action_open = 1; tk_list_reset_filter(&action_menu);
                if (!g_nmenu) {   /* nothing to revoke: said as the list's one line */
                    g_menu[g_nmenu++] = (menuitem){ "None connected", 0 };
                }
            }
            if (g_ver_await && am->versions && am->versions->message_id == g_ver_await && !action_open) {
                g_ver_await = 0;
                menu_build_versions(am->versions);
                act_title = "Earlier versions";
                action_menu.sel = action_menu.top = 0;
                action_open = g_nmenu > 0; tk_list_reset_filter(&action_menu);
                if (!g_nmenu) snprintf(g_closed_note, sizeof g_closed_note, "No earlier versions.");
            }
            if (g_agt_await && am->atokens_agent == g_agt_await && !action_open) {
                act_uid = g_agt_await; g_agt_await = 0;
                menu_build_atokens(am);
                const char *an = oca_model_user_name(am, act_uid);
                snprintf(g_agt_title, sizeof g_agt_title, "%s's tokens: Enter revokes one", an && an[0] ? an : "Agent");
                act_title = g_agt_title;
                action_menu.sel = action_menu.top = 0;
                action_open = g_nmenu > 0; tk_list_reset_filter(&action_menu);
                if (!g_nmenu) snprintf(g_closed_note, sizeof g_closed_note, "%s has no tokens.", an && an[0] ? an : "The agent");
            }
            if (g_tok_shown[0]) draw_agent_token(am, tk_term_width(), tk_term_height());
            else if (g_app_secrets_for || g_app_refused[0]) draw_app_secrets(tk_term_width(), tk_term_height());
        }
        if (cpage_id) draw_call_page(oca_client_model(cl), tk_term_width(), tk_term_height(), cpage_id);
        else if (calls_open) draw_calls(oca_client_model(cl), tk_term_width(), tk_term_height(), csel);
        if (audit_open) draw_audit(oca_client_model(cl), tk_term_width(), tk_term_height());
        if (alerts_open) draw_alerts(oca_client_model(cl), tk_term_width(), tk_term_height(), asel);
        if (summary_ui && oca_client_model(cl)->summary_open) draw_summary(oca_client_model(cl), tk_term_width(), tk_term_height(), ssel);
        if (g_cal_open) draw_sumcal(tk_term_width(), tk_term_height());
        tk_term_present();

        tk_event ev;
        int rc = tk_term_peek_event(&ev, 30);
        if (rc != TK_OK) continue;               /* timeout: loop to re-tick + redraw */
        if (ev.type == TK_EVENT_RESIZE) continue;
        /* Scrolling lets go of a reply a jump to a date marked in the thread. */
        if ((ev.type == TK_EVENT_MOUSE && (ev.key == TK_KEY_MOUSE_WHEEL_UP || ev.key == TK_KEY_MOUSE_WHEEL_DOWN)) ||
            (ev.type == TK_EVENT_KEY && (ev.key == TK_KEY_ARROW_UP || ev.key == TK_KEY_ARROW_DOWN ||
                                         ev.key == TK_KEY_PGUP || ev.key == TK_KEY_PGDN)))
            g_thread_mark = -1;
        if (ev.type == TK_EVENT_MOUSE) {       /* wheel scrolls; click focuses a channel/member */
            if (ev.key == TK_KEY_MOUSE_WHEEL_UP) scroll += 3;
            else if (ev.key == TK_KEY_MOUSE_WHEEL_DOWN) { scroll -= 3; if (scroll < 0) scroll = 0; }
            else if (ev.key == TK_KEY_MOUSE_LEFT && !help_open && !action_open && !prompt_kind && !launcher_open && !picker_open &&
                     !dmpick_open &&
                     !alerts_open && !summary_ui && !g_cal_open) {
                int Wm = tk_term_width(); int chw, memw, msgx, msgw;
                layout(Wm, &chw, &memw, &msgx, &msgw);
                int prow = ev.y - 2;           /* first panel content row */
                const oca_model *mm = oca_client_model(cl);
                if (g_sumbtn_x1 && ev.y == g_sumbtn_y && ev.x >= g_sumbtn_x0 && ev.x < g_sumbtn_x1 &&
                    focus < mm->n_channels) {                       /* the title's Summarize */
                    act_cid = mm->channels[focus].channel_id;
                    g_sum_thread_root = 0; menu_build_summary_span();
                    action_menu.sel = action_menu.top = 0;   /* the spans start at the first */
                    act_title = "Summarize";
                    action_open = 1; tk_list_reset_filter(&action_menu);
                } else if (prow >= 0 && ev.x < chw) {                      /* Channels */
                    ocui_sb_row rows[256];
                    int nrows = ocui_sidebar_build(mm, &g_sb, rows, 256);
                    if (prow < nrows) {
                        if (rows[prow].header) {   /* click a header → fold/unfold */
                            oca_sb_set_collapsed(&g_sb, rows[prow].group,
                                                (uint8_t)!oca_sb_collapsed_of(&g_sb, rows[prow].group));
                            sidebar_opts_save(cl);
                            g_sb_hdr = rows[prow].group;
                        } else { g_sb_hdr = -1; focus = rows[prow].idx; panel = 0; }
                    }
                } else if (memw && prow >= 0 && ev.x >= msgx + msgw) {   /* Members */
                    if ((size_t)prow < mm->n_users) {
                        oca_client_open_dm(cl, mm->users[prow].user_id, 0);
                        g_dm_asked = mm->users[prow].user_id; g_dm_asked_e2e = 0;
                    }
                }
            }
            continue;
        }
        if (ev.type != TK_EVENT_KEY) continue;

        /* Global quit — works from any context (was re-implemented per-overlay). */
        if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) { running = 0; continue; }

        /* Esc closes an open read-only overlay (thread/search/reactions/prefs/
         * webhooks/roster). Without this the old /close is gone and you get stuck. */
        {
            const oca_model *om = oca_client_model(cl);
            if (ev.key == TK_KEY_ESC && !switcher_open && !action_open && !launcher_open && !dmpick_open &&
                !prompt_kind && !picker_open && !help_open && !profile_open &&
                (om->thread_open || om->search_open || om->reactlist_open || om->voterlist_open ||
                 om->prefs_open || om->weblist_open || om->roster_open)) {
                oca_client_close_thread(cl);  oca_client_close_search(cl);
                oca_client_close_reactions(cl); oca_client_close_poll_voters(cl); oca_client_toggle_prefs(cl, 0);
                oca_client_close_webhooks(cl); oca_client_toggle_roster(cl, 0);
                continue;
            }
        }

        /* In the reactions list, with the message box empty, a digit shows that
         * folded reaction from a muted person, the one numbered so (SET_USER_MUTE). */
        {
            const oca_model *rxm = oca_client_model(cl);
            if (rxm->reactlist_open && clen == 0 && !prompt_kind && !action_open && !launcher_open &&
                !picker_open && !help_open && ev.ch >= '1' && ev.ch <= '9' && rxt_reveal_nth(rxm, (int)(ev.ch - '0')))
                continue;
        }
        /* Ctrl+O on open results: the next order, and the search again in it --
         * a page in one order is no cursor in another. */
        /* Ctrl+T on open results: the next kind, messages, files, channels, people;
         * the files asked for once a query is new. */
        if (oca_client_model(cl)->search_open && strcmp(oca_client_model(cl)->search_query, oca_client_model(cl)->sfiles_query))
            oca_client_search_files(cl, oca_client_model(cl)->search_query);
        if (ev.key == TK_KEY_CTRL_T && oca_client_model(cl)->search_open && !oca_client_model(cl)->thread_open && !prompt_kind) {
            g_search_kind = (g_search_kind + 1) % 4;
            continue;
        }
        if (ev.key == TK_KEY_CTRL_O && oca_client_model(cl)->search_open && !prompt_kind) {
            g_search_sort = (uint8_t)((g_search_sort + 1) % 3);
            char q[128];
            snprintf(q, sizeof q, "%s", oca_client_model(cl)->search_query);
            if (q[0]) oca_client_search(cl, q, g_search_sort);
            continue;
        }

        size_t nch = oca_client_model(cl)->n_channels;
        if (switcher_open) {                   /* workspace switcher (REQ-013) */
            int rows = g_nsw + 1;              /* + the "sign in to a new" row */
            if (ev.key == TK_KEY_ESC || ev.key == TK_KEY_CTRL_C) switcher_open = 0;
            else if (ev.key == TK_KEY_CTRL_Q) running = 0;
            else if (ev.key == TK_KEY_ARROW_DOWN) { if (wsel + 1 < rows) wsel++; }
            else if (ev.key == TK_KEY_ARROW_UP)   { if (wsel > 0) wsel--; }
            else if (ev.ch == 'd' && wsel < g_nsw && g_sw[wsel].session < 0) {
                /* Forget a closed workspace — credentials + cache go with it.
                 * Only offered for closed ones; forgetting a live session would
                 * pull the store out from under its running net thread. */
                oca_store *s = g_store_path ? oca_store_open(g_store_path) : NULL;
                if (s) {
                    oca_store_set_secret(s, g_secret);
                    oca_store_workspace_forget(s, g_sw[wsel].key);
                    oca_store_close(s);
                }
                sw_build();
                if (wsel > g_nsw) wsel = g_nsw;
            } else if (ev.key == TK_KEY_ENTER) {
                /* Save the active workspace's view state before leaving it. */
                snprintf(g_ws[g_active].composer, sizeof g_ws[g_active].composer, "%s", composer);
                g_ws[g_active].clen = clen;
                g_ws[g_active].focus = focus;
                g_ws[g_active].scroll = scroll;
                g_ws[g_active].last_focus_cid = last_focus_cid;

                int target;
                if (wsel >= g_nsw) {           /* "+ Sign in to a new workspace" */
                    if (g_nws >= MAX_WS) { switcher_open = 0; continue; }
                    target = run_login(NULL, NULL, store_path, secret, &g_ws[g_nws])
                           ? g_nws++ : -1;
                } else if (g_sw[wsel].session >= 0) {
                    target = g_sw[wsel].session;
                } else {
                    target = open_workspace(g_sw[wsel].key, g_sw[wsel].label, g_sw[wsel].user);
                }
                switcher_open = 0;
                if (target < 0) continue;      /* cancelled / failed: stay put */
                g_active = target;
                /* Restore the target's view state (REQ-015). */
                cl = g_ws[g_active].cl;
                focus = g_ws[g_active].focus;
                scroll = g_ws[g_active].scroll;
                snprintf(composer, sizeof composer, "%s", g_ws[g_active].composer);
                clen = strlen(composer);
                last_focus_cid = g_ws[g_active].last_focus_cid;
                msg_sel = -1; panel = 0; editing = 0;
                remember_workspace(g_ws[g_active].key, NULL, NULL);   /* bump last-used */
            }
            continue;
        }
        if (g_cal_open) {                      /* the custom range picker */
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            else if (sumcal_key(cl, &ev)) { summary_ui = 1; ssel = 0; }
            continue;
        }
        if (summary_ui) {                      /* the summary: select, open a topic, go to a message, close */
            const oca_model *sm = oca_client_model(cl);
            int t = -1, d = -1;
            int have = sum_entry(sm, ssel, &t, &d);
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            else if (ev.key == TK_KEY_ESC || !sm->summary_open) { summary_ui = 0; oca_client_close_summary(cl); }
            else if ((ev.ch == 'n' || ev.ch == 'c') && sm->summary_loading) {
                /* Told when it is ready instead (n), or not made at all (c). */
                if (ev.ch == 'n') oca_client_summary_detach(cl);
                else oca_client_summary_cancel(cl);
                summary_ui = 0;
            }
            else if (ev.ch == 'r' && !sm->summary_loading && sm->summary_status != OCW_SUM_OK) {
                if (oca_client_summary_retry(cl)) ssel = 0;
            }
            else if (ev.key == TK_KEY_ARROW_DOWN) { int a, b; if (sum_entry(sm, ssel + 1, &a, &b)) ssel++; }
            else if (ev.key == TK_KEY_ARROW_UP)   { if (ssel > 0) ssel--; }
            else if (have && t >= 0 && (ev.ch == ' ' || ev.key == TK_KEY_SPACE || (ev.key == TK_KEY_ENTER && d < 0))) {
                /* Open or close the topic's details, keeping its heading selected. */
                sum_closed(sm, (size_t)t);
                if ((size_t)t < g_sum_closed_n) g_sum_closed[t] ^= 1;
                for (int e = 0, a, b; sum_entry(sm, e, &a, &b); e++) if (a == t && b < 0) { ssel = e; break; }
            }
            else if (have && ev.key == TK_KEY_ENTER) {
                /* A detail, or what needs attention: its first message. */
                size_t nr = 0;
                const uint64_t *rr = sum_entry_refs(sm, t, d, &nr);
                if (!nr) continue;
                /* Kept while you stay in the conversation: Ctrl+K goes back to it. */
                jump_mid = rr[0];
                jump_since = ocs_clock_wall_s();
                jump_asked = 0;
                summary_ui = 0;
            }
            continue;
        }
        if (alerts_open) {                     /* daemon alerts: select, acknowledge, close */
            const oca_model *am = oca_client_model(cl);
            int n = (int)am->n_srvalerts;
            if (asel >= n) asel = n ? n - 1 : 0;
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            else if (ev.key == TK_KEY_ESC) alerts_open = 0;
            else if (ev.key == TK_KEY_ARROW_DOWN) { if (asel + 1 < n) asel++; }
            else if (ev.key == TK_KEY_ARROW_UP)   { if (asel > 0) asel--; }
            else if (ev.ch == 'a' && asel < n && !am->srvalerts[asel].acked) oca_client_srvalert_ack(cl, am->srvalerts[asel].id);
            else if (ev.ch == 'A') oca_client_srvalert_ack(cl, 0);
            continue;
        }
        if (audit_open) {                      /* audit overlay: any key closes */
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            else audit_open = 0;
            continue;
        }
        if (storage_open) {                    /* storage overlay: any key closes */
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            else storage_open = 0;
            continue;
        }
        if (sv_id) {                           /* the snippet viewer (REQ-226) */
            int page = tk_term_height() - 3; if (page < 1) page = 1;
            if (ev.ch == 'q' || ev.key == TK_KEY_ESC) sv_id = 0;
            else if (ev.ch == 'j' || ev.key == TK_KEY_ARROW_DOWN) sv_top++;
            else if (ev.ch == 'k' || ev.key == TK_KEY_ARROW_UP) sv_top--;
            else if (ev.ch == ' ' || ev.key == TK_KEY_PGDN) sv_top += page;
            else if (ev.key == TK_KEY_PGUP) sv_top -= page;
            else if (ev.ch == 'g') sv_top = 0;
            else if (ev.ch == 'G') sv_top = sv_lines - page;
            if (sv_top > sv_lines - page) sv_top = sv_lines - page;
            if (sv_top < 0) sv_top = 0;
            continue;
        }
        if (src_text) {                        /* a message's source */
            int page = tk_term_height() - 3; if (page < 1) page = 1;
            if (ev.ch == 'q' || ev.key == TK_KEY_ESC) { free(src_text); src_text = NULL; continue; }
            else if (ev.ch == 'j' || ev.key == TK_KEY_ARROW_DOWN) src_top++;
            else if (ev.ch == 'k' || ev.key == TK_KEY_ARROW_UP) src_top--;
            else if (ev.ch == ' ' || ev.key == TK_KEY_PGDN) src_top += page;
            else if (ev.key == TK_KEY_PGUP) src_top -= page;
            else if (ev.ch == 'g') src_top = 0;
            else if (ev.ch == 'G') src_top = src_lines - page;
            if (src_top > src_lines - page) src_top = src_lines - page;
            if (src_top < 0) src_top = 0;
            continue;
        }
        if (cpage_id) {                        /* a call's page: j joins it while it goes on, c its chat, m more lines, any other key back */
            const oca_model *cm = oca_client_model(cl);
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            else if (ev.ch == 'j' && oca_model_call(cm, cpage_id)) { call_join(cl, cpage_id); cpage_id = 0; calls_open = 0; }
            else if (ev.ch == 'm' && cm->call_page && cm->call_page->call_id == cpage_id)
                oca_client_call_detail(cl, cpage_id, cm->call_page->n_lines);
            else if (ev.ch == 'c' && cm->call_page && cm->call_page->call_id == cpage_id) {
                /* The call's chat, as any conversation is shown. */
                for (size_t i = 0; i < cm->n_channels; i++)
                    if (cm->channels[i].channel_id == cm->call_page->chat_channel) focus = i;
                cpage_id = 0; calls_open = 0;
            } else cpage_id = 0;
            continue;
        }
        if (calls_open) {                      /* the history: j/k or arrows, Enter opens, Esc closes */
            const oca_model *cm = oca_client_model(cl);
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            else if (ev.key == TK_KEY_ARROW_DOWN || ev.ch == 'j') { if (csel + 1 < (int)cm->n_call_hist) csel++; }
            else if (ev.key == TK_KEY_ARROW_UP || ev.ch == 'k') { if (csel > 0) csel--; }
            else if (ev.key == TK_KEY_ENTER && csel < (int)cm->n_call_hist) {
                cpage_id = cm->call_hist[csel].call_id;
                oca_client_call_detail(cl, cpage_id, 0);
            } else calls_open = 0;
            continue;
        }
        if (g_app_secrets_for || g_app_refused[0]) {   /* an app's secrets shown once, or why it was refused */
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            app_secrets_forget();
            continue;
        }
        if (g_tok_shown[0]) {                  /* the token shown once: any key closes, and it is forgotten */
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            agent_token_forget();
            continue;
        }
        if (blocks_open) {                     /* the blocks overlay: any key closes */
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            else blocks_open = 0;
            continue;
        }
        if (deactivate_ask) {                  /* y deactivates; anything else keeps the account */
            deactivate_ask = 0;
            if (ev.ch == 'y' || ev.ch == 'Y') oca_client_deactivate_self(cl);
            continue;
        }
        if (move_ask_mid) {                    /* y moves it; anything else leaves it */
            if (ev.ch == 'y' || ev.ch == 'Y') oca_client_move_message(cl, move_ask_mid, move_ask_to, 0, 1);
            move_ask_mid = move_ask_to = 0;
            continue;
        }
        if (help_open) {                       /* help overlay: any key closes it */
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) running = 0;
            else help_open = 0;
            continue;
        }
        if (profile_open) {                    /* profile modal: any key closes it */
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) { running = 0; continue; }
            /* On my own, a field's key fills it in instead. */
            const oca_model *qm = oca_client_model(cl);
            int k = (!profile_uid || profile_uid == qm->user_id) ? pf_index(ev.ch) : -1;
            if (k >= 0 && k < qm->n_pfields) {
                static char ptitle[OCW_PROFILE_FIELD_LABEL_MAX + 40];
                const oca_pfield *pf = &qm->pfields[k];
                prompt_pf = pf->id;
                snprintf(ptitle, sizeof ptitle, "%s%s", pf->label,
                         pf->kind == OCW_PROFILE_FIELD_LINK ? " (a link, https://...; empty clears)" : " (empty clears)");
                prompt_kind = PROMPT_PFVALUE; prompt_title = ptitle;
                tk_input_init(&prompt_input, 0, "");
                tk_input_set(&prompt_input, oca_model_profile_value(qm, qm->user_id, pf->id));
            }
            profile_open = 0;
            continue;
        }
        if (prompt_kind) {                     /* text prompt dialog (tuikit) */
            tk_result pr = tk_input_handle(&prompt_input, &ev);
            if (pr == TK_CANCEL) prompt_kind = PROMPT_NONE;
            else if (pr == TK_SELECT) {
                const char *v = tk_input_value(&prompt_input);
                int k = prompt_kind;
                prompt_kind = PROMPT_NONE;
                if      (k == PROMPT_NEWCHAN && *v) {   /* then its topic, which may be left empty */
                    snprintf(newchan_name, sizeof newchan_name, "%s", v);
                    prompt_kind = PROMPT_NEWCHAN_TOPIC; prompt_title = "Topic (optional; Enter for none)";
                    tk_input_init(&prompt_input, 0, "");
                }
                else if (k == PROMPT_NEWCHAN_TOPIC) oca_client_create_channel_with(cl, newchan_name, 1, v, "");
                else if (k == PROMPT_BLOCK) {   /* an app's element: checked, then kept or sent */
                    char why[160];
                    if (bk_answer(cl, v, why, sizeof why) != 0) {
                        snprintf(bk_ptitle, sizeof bk_ptitle, "%.230s -- %.150s", g_bk_prompt, why);
                        prompt_kind = PROMPT_BLOCK; prompt_title = bk_ptitle;
                        tk_input_init(&prompt_input, 0, "");
                    } else BK_REOPEN(oca_client_model(cl));
                }
                else if (k == PROMPT_SEARCH  && *v) oca_client_search(cl, v, g_search_sort);
                else if (k == PROMPT_NICK    && *v) oca_client_set_display_name(cl, v);
                else if (k == PROMPT_WEBHOOK && *v) oca_client_create_webhook(cl, act_cid, v);
                else if (k == PROMPT_EMAILTO && *v) oca_client_open_email(cl, v);
                else if (k == PROMPT_EMAIL && *v) {
                    ocw_email_prefs em = oca_client_model(cl)->email;
                    if (oca_email_prefs_read(v, &em) == 0) oca_client_set_email_prefs(cl, &em);
                    else { prompt_kind = PROMPT_EMAIL; prompt_title = "Not understood, such as: mentions 30; digest weekdays 08:00; devices on"; }
                }
                else if (k == PROMPT_CONN_CODE && *v) oca_client_connection_code(cl, v);
                else if (k == PROMPT_APP_PATH && *v) {     /* sent; the list opens when it lands, or the refusal shows */
                    const char *why = app_upload_path(cl, v);
                    if (why) snprintf(g_app_refused, sizeof g_app_refused, "%s", why);
                    else { ((oca_model *)oca_client_model(cl))->apps_have = 0; g_apps_await = 1; }
                }
                else if (k == PROMPT_APP_KEY && *v) { oca_client_app_delegate(cl, OCW_APP_DELEGATE_ADD, v); g_keys_await = 1; }
                else if (k == PROMPT_APP_SECRET && *v) {   /* then its value, not shown as it is typed */
                    if (strlen(v) > OCW_APP_SECRET_NAME_MAX) snprintf(g_app_refused, sizeof g_app_refused, "That name is too long.");
                    else {
                        snprintf(g_secret_name, sizeof g_secret_name, "%s", v);
                        prompt_kind = PROMPT_APP_SECRET_VALUE; prompt_title = "Its value (Enter on nothing removes it)";
                        tk_input_init(&prompt_input, 1, "");
                    }
                }
                else if (k == PROMPT_APP_SECRET_VALUE && g_app_sel < oca_client_model(cl)->n_apps) {
                    /* Sent, its list back; the value is not kept here. */
                    if (oca_client_set_app_secret(cl, oca_client_model(cl)->apps[g_app_sel].id, g_secret_name, v) != 0)
                        snprintf(g_app_refused, sizeof g_app_refused, "That value is too long.");
                    else { ((oca_model *)oca_client_model(cl))->apps_have = 0; g_apps_await = 1; }
                    tk_input_init(&prompt_input, 0, "");
                }
                else if (k == PROMPT_APP_CODE && *v) {
                    oca_model_clear_app_code((oca_model *)oca_client_model(cl));
                    g_app_code_shown = 0;
                    oca_client_app_code(cl, OCW_APP_CODE_FIND, v);
                }
                else if (k == PROMPT_DMCONV && *v && act_cid) oca_client_dmconv_propose(cl, act_cid, v);
                else if (k == PROMPT_CALL && *v && act_cid) {   /* then whom it asks */
                    call_people(oca_client_model(cl), act_cid, v);
                    act_title = "Whom to ask: Enter ticks, then Start the call";
                    action_menu.sel = action_menu.top = 0;
                    action_open = 1; tk_list_reset_filter(&action_menu);
                }
                else if (k == PROMPT_AGENT_NAME && *v) {   /* then its first token's name */
                    snprintf(g_agt_name, sizeof g_agt_name, "%s", v);
                    prompt_kind = PROMPT_AGENT_TOKEN; prompt_title = "Its first token's name (where it is used, such as CI)";
                    tk_input_init(&prompt_input, 0, "first");
                }
                else if (k == PROMPT_AGENT_TOKEN) {        /* then its scopes */
                    snprintf(g_agt_tname, sizeof g_agt_tname, "%s", *v ? v : "first");
                    memset(g_agt_scope_on, 0, sizeof g_agt_scope_on);
                    menu_build_scopes();
                    action_menu.sel = action_menu.top = 0;
                    act_title = "What the token may do: Enter ticks, Done makes it";
                    action_open = 1; tk_list_reset_filter(&action_menu);
                }
                else if (k == PROMPT_DATE && *v) {
                    uint64_t day = tui_parse_day(v);
                    /* In the thread only while it is still the one open here. */
                    const oca_model *dm = oca_client_model(cl);
                    uint64_t parent = date_thread && dm->thread_open && dm->thread_channel == act_cid
                                    ? dm->thread_parent : 0;
                    if (date_thread && !parent)
                        snprintf(g_closed_note, sizeof g_closed_note, "That thread is no longer open.");
                    else if (day) {
                        date_cid = act_cid; date_parent = parent; date_day = day;
                        oca_client_find_at_time(cl, act_cid, parent, day);
                    }
                    else snprintf(g_closed_note, sizeof g_closed_note, "Not a date: try 2026-05-03, today or yesterday.");
                }
                else if (k == PROMPT_MOVE && *v) {
                    /* The destination by name, with or without its '#': another
                     * channel, not a direct conversation (REQ-053). */
                    const oca_model *mv = oca_client_model(cl);
                    const char *nm = v[0] == '#' ? v + 1 : v;
                    const oca_channel *src = oca_model_channel((oca_model *)mv, act_cid), *dst = NULL;
                    for (size_t q = 0; q < mv->n_channels; q++)
                        if (mv->channels[q].kind != OCW_CHANNEL_KIND_DM && mv->channels[q].name &&
                            !strcmp(mv->channels[q].name, nm)) { dst = &mv->channels[q]; break; }
                    if (!dst || dst->channel_id == act_cid) {
                        snprintf(g_closed_note, sizeof g_closed_note, "No other channel is called #%s.", nm);
                    } else if (!dst->is_public) {
                        snprintf(move_ask_text, sizeof move_ask_text,
                                 "Move it to #%s? It is private: only its members will be able to "
                                 "read it, and people in #%s who are not will no longer see it. [y/N]",
                                 dst->name, (src && src->name) ? src->name : "");
                        move_ask_mid = act_mid; move_ask_to = dst->channel_id;
                    } else {
                        oca_client_move_message(cl, act_mid, dst->channel_id, 0, 1);
                    }
                }
                else if (k == PROMPT_TODO_MARK && *v) {
                    /* A task by its number, from 1: marked the other way from
                     * how it stands. The daemon takes the state wanted. */
                    const oca_todo_view *tv = oca_model_todo(oca_client_model(cl), act_cid, act_mid);
                    char *end = NULL;
                    unsigned long n = strtoul(v, &end, 10);
                    if (!tv) snprintf(g_closed_note, sizeof g_closed_note, "That list is no longer here.");
                    else if (!end || *end || n < 1 || n > tv->total || n > tv->cap)
                        snprintf(g_closed_note, sizeof g_closed_note, "The list has no task %s.", v);
                    else oca_client_todo_mark(cl, act_cid, act_mid, (uint16_t)(n - 1), !tv->tasks[n - 1].done);
                }
                else if (k == PROMPT_TODO_ADD && *v) {
                    /* "name: description", as a line of a "/todo" body. */
                    char *line = strdup(v);
                    if (line) {
                        char *sep = strstr(line, ": ");
                        if (sep) { *sep = '\0'; oca_client_todo_add(cl, act_cid, act_mid, line, sep + 2); }
                        else oca_client_todo_add(cl, act_cid, act_mid, line, "");
                        free(line);
                    }
                }
                else if (k == PROMPT_TODO_RENAME && *v) oca_client_todo_rename(cl, act_cid, act_mid, v);
                else if (k == PROMPT_REMIND && *v) {
                    uint64_t at = 0;
                    if (!tui_parse_remind(v, &at))
                        snprintf(g_closed_note, sizeof g_closed_note, "Not a time to come: try 20m, 1h, tomorrow, monday, 14:30 or clear.");
                    else tui_remind_set(cl, act_mid, at);
                }
                else if (k == PROMPT_PFVALUE) {
                    /* Then the profile again, showing what was saved. */
                    oca_client_set_profile_field_value(cl, prompt_pf, v);
                    profile_uid = 0; profile_open = 1;
                }
                else if (k == PROMPT_OOO) {
                    /* "off" clears, now or one set to start later; otherwise
                     * the day it starts (left out: now), the day back -- it
                     * holds until that morning -- and the rest is the message.
                     * Wrong: asked again. */
                    uint64_t now_ms = ocs_clock_wall_ms();
                    uint64_t first = 0, second = 0, start = now_ms, back = 0;
                    const char *msg = "", *rest2 = "";
                    if (strcmp(v, "off") == 0) oca_client_set_out_of_office(cl, 0, 0, "");
                    else if ((first = ooo_day_ms(v, &msg)) == 0) {
                        prompt_kind = PROMPT_OOO;
                        ooo_err = "Start with a day, as 2026-12-15 (or two: from, then back).";
                    } else {
                        if ((second = ooo_day_ms(msg, &rest2)) != 0) { start = first; back = second; msg = rest2; }
                        else back = first;
                        if (back <= now_ms || back <= start) {
                            prompt_kind = PROMPT_OOO;
                            ooo_err = second ? "The day back has to come after the day it starts, and be still to come."
                                             : "That is not a day still to come, as 2026-12-15.";
                        } else if (strlen(msg) > OCW_OOO_MESSAGE_MAX) {
                            prompt_kind = PROMPT_OOO;
                            ooo_err = "The message can be at most 280 bytes.";
                        } else {
                            oca_client_set_out_of_office(cl, start, back, msg);
                        }
                    }
                }
                else if (k == PROMPT_INVITE) {
                    /* An address where the workspace signs people in through a
                     * provider; blank for a token, where it has password accounts.
                     * Anything else keeps the prompt open and says why. */
                    const oca_model *im = oca_client_model(cl);
                    char addr[256];
                    invite_trim(v, addr, sizeof addr);
                    int digits = addr[0] != '\0';
                    for (const char *d = addr; *d; d++) if (*d < '0' || *d > '9') digits = 0;
                    if ((!addr[0] || digits) && !oca_model_offers_local(im)) {
                        prompt_kind = PROMPT_INVITE;
                        invite_err = "An email address is needed to invite someone here.";
                    } else if (digits && strlen(addr) > 5) {
                        prompt_kind = PROMPT_INVITE;
                        invite_err = "That is too many people for one link.";
                    } else if (addr[0] && !digits && !ocw_email_plausible(addr)) {
                        prompt_kind = PROMPT_INVITE;
                        invite_err = "That does not look like an email address.";
                    } else {
                        /* A number is how many may use one shared link (0 for no
                         * limit); blank is a one-time token; else an address. */
                        long n = digits ? atol(addr) : 1;
                        oca_client_invite(cl, OCW_ROLE_MEMBER, digits ? NULL : addr,
                                         (uint16_t)(n > 65535 ? 65535 : n));
                        await_invite = 1;
                    }
                }
                else if (k == PROMPT_UPLOAD && *v) {   /* never into an encrypted DM */
                    const oca_model *pm = oca_client_model(cl);
                    if (focus < pm->n_channels && !pm->channels[focus].e2e)
                        oca_client_upload(cl, pm->channels[focus].channel_id, v);
                }
                else if (k == PROMPT_DND) {
                    /* Two times = the hours notifications are ALLOWED (REQ-136).
                     * The full per-weekday schedule is a Win32-first feature; the
                     * TUI keeps the everyday case working rather than pretending
                     * the old quiet-hours meaning still holds. */
                    if (strcmp(v, "default") == 0)   /* back to the workspace's default */
                        oca_client_set_schedule(cl, OCW_DND_FROM_DEFAULT, 0, 0, 0, NULL, 0);
                    else if (strcmp(v, "off") == 0 || !*v)
                        oca_client_set_schedule(cl, OCW_DND_OFF, 0, 0, 0, NULL, 0);
                    else {
                        char s1[16] = "", s2[16] = "";
                        int a = parse_hhmm((sscanf(v, "%15s %15s", s1, s2) == 2) ? s1 : "");
                        int b = parse_hhmm(s2);
                        if (a >= 0 && b >= 0)
                            oca_client_set_schedule(cl, OCW_DND_EVERY_DAY, 0,
                                                   (uint16_t)a, (uint16_t)b, NULL, 0);
                    }
                }
            }
            continue;
        }
        if (bmpick_open) {                     /* the channel's bookmarks */
            tk_result br = tk_palette_handle(&bmpick, &ev);
            if (br == TK_CANCEL) bmpick_open = 0;
            else if (br == TK_SELECT) {
                int k = tk_palette_selected_id(&bmpick);
                bmpick_open = 0;
                if (k >= 0 && k < (int)OCW_MAX_BOOKMARKS &&
                    (!strncmp(g_bmp_addr[k], "https://", 8) || !strncmp(g_bmp_addr[k], "http://", 7)))
                    ocui_browser_open(g_bmp_addr[k]);
            }
            continue;
        }
        if (dmpick_open == 2) {                /* people for a DM, one at a time */
            tk_result ar = tk_palette_handle(&dmpick, &ev);
            if (ar == TK_CANCEL) dmpick_open = 0;
            else if (ar == TK_SELECT) {
                int k = tk_palette_selected_id(&dmpick);
                dmpick_open = 0;
                if (k >= 0 && k < DMP_MAX && g_dma_n < (int)OCW_MAX_GROUP_DM) {
                    g_dma_uid[g_dma_n++] = g_dmp_uid[k];
                    menu_build_dma(oca_client_model(cl));
                    act_title = g_dma_title;
                    action_menu.sel = action_menu.top = 0;
                    action_open = 1; tk_list_reset_filter(&action_menu);
                }
            }
            continue;
        }
        if (dmpick_open) {                     /* new DM: pick a person, Space for encrypted */
            if (ev.key == TK_KEY_SPACE || (ev.type == TK_EVENT_KEY && !ev.key && ev.ch == ' ')) {
                g_dmp_e2e = !g_dmp_e2e;
                dmp_title();
                continue;
            }
            tk_result dr = tk_palette_handle(&dmpick, &ev);
            if (dr == TK_CANCEL) dmpick_open = 0;
            else if (dr == TK_SELECT) {
                int k = tk_palette_selected_id(&dmpick);
                dmpick_open = 0;
                if (k >= 0 && k < DMP_MAX) {
                    oca_client_open_dm(cl, g_dmp_uid[k], g_dmp_e2e);
                    g_dm_asked = g_dmp_uid[k]; g_dm_asked_e2e = g_dmp_e2e;
                    panel = 0;
                }
            }
            continue;
        }
        if (launcher_open) {                   /* global action launcher (tk_palette) */
            tk_result lr = tk_palette_handle(&launcher, &ev);
            if (lr == TK_CANCEL) launcher_open = 0;
            else if (lr == TK_SELECT) {
                int id = tk_palette_selected_id(&launcher);
                launcher_open = 0;
                if      (id == ACT_NEWCHAN) { prompt_kind = PROMPT_NEWCHAN; prompt_title = "New channel"; tk_input_init(&prompt_input, 0, "name"); }
                else if (id == ACT_NEWDM)   { dmp_open(&dmpick, oca_client_model(cl)); dmpick_open = 1; }
                else if (id == ACT_BOOKMARKS) { if (act_cid && bmp_open(&bmpick, oca_client_model(cl), act_cid)) bmpick_open = 1; }
                else if (id >= ACT_APPSC0 && id <= ACT_APPSC_LAST) {         /* an app's global shortcut */
                    const oca_model *am = oca_client_model(cl);
                    size_t k = (size_t)(id - ACT_APPSC0);
                    if (am->app_cmds_have && am->app_cmds_channel == act_cid && k < am->n_app_cmds)
                        oca_client_app_shortcut(cl, act_cid, 0, am->app_cmds[k].install_id, am->app_cmds[k].callback_id);
                }
                else if (e2e_act(cl, id, act_cid, &focus)) {}
                else if (id == ACT_OOO) {
                    ooo_err = NULL;
                    prompt_kind = PROMPT_OOO;
                    prompt_title = "Out of office: [from YYYY-MM-DD] back YYYY-MM-DD, then a message; 'off' clears";
                    tk_input_init(&prompt_input, 0, "e.g. 2026-12-08 2026-12-15 Back on Monday");
                }
                else if (id == ACT_SEARCH)  { prompt_kind = PROMPT_SEARCH; prompt_title = "Search messages"; tk_input_init(&prompt_input, 0, "query"); }
                else if (id == ACT_NICK)    { prompt_kind = PROMPT_NICK; prompt_title = "Change display name"; tk_input_init(&prompt_input, 0, "new name"); }
                else if (id == ACT_UPLOAD)  { prompt_kind = PROMPT_UPLOAD; prompt_title = "Upload a file"; tk_input_init(&prompt_input, 0, "path"); }
                else if (id == ACT_DND)     { prompt_kind = PROMPT_DND; prompt_title = "Do not disturb (HH:MM HH:MM, 'off', or 'default')"; tk_input_init(&prompt_input, 0, "e.g. 22:00 08:00"); }
                else if (id == ACT_PASSWD)  {   /* the workspace's own page (AUTH.md §8.10) */
                    char url[1200];
                    if (oca_client_open_page(cl, "account/password", NULL, url, sizeof url) == 0) ocui_browser_open(url);
                }
                else if (id == ACT_AWAY)    oca_client_set_presence(cl, OCW_PRESENCE_AWAY);
                else if (id == ACT_ONLINE)  oca_client_set_presence(cl, OCW_PRESENCE_ONLINE);
                else if (id == ACT_MAILBOX) {
                    oca_client_mail_address(cl, oca_client_model(cl)->mail_mine.on ? OCW_MAIL_OFF : OCW_MAIL_ON, 0, OCW_MAIL_ME, NULL);
                    oca_client_toggle_prefs(cl, 1);
                } else if (id == ACT_CHANMAIL) {
                    const struct oca_mail_address *a = &oca_client_model(cl)->mail_channel;
                    if (act_cid) oca_client_mail_address(cl, a->known && a->channel_id == act_cid && a->on ? OCW_MAIL_OFF : OCW_MAIL_ON, act_cid, OCW_MAIL_ANYONE, NULL);
                    oca_client_toggle_prefs(cl, 1);
                } else if (id == ACT_EMAILTO) { prompt_kind = PROMPT_EMAILTO; prompt_title = "Their email address"; tk_input_init(&prompt_input, 0, "name@example.com"); }
                else if (id == ACT_EMAIL) {
                    const ocw_email_prefs *em = &oca_client_model(cl)->email;
                    char now[96];
                    if (!(em->levels & OCW_EMAIL_PROVIDER)) oca_client_toggle_prefs(cl, 1);   /* which says so */
                    else {
                        oca_email_prefs_words(em, now, sizeof now);
                        prompt_kind = PROMPT_EMAIL; prompt_title = "Email (off, or: mentions 10/30/60/240; digest weekdays/daily/mon,wed 08:00; devices on)";
                        tk_input_init(&prompt_input, 0, "");
                        tk_input_set(&prompt_input, now);
                    }
                }
                else if (id == ACT_RECEIPTS)   /* mine only: the others' still show (REQ-090) */
                    oca_client_set_read_receipts(cl, !oca_client_model(cl)->share_receipts);
                else if (id == ACT_SECURITY){   /* the workspace's own page (AUTH.md §8.6) */
                    char url[1200];
                    if (oca_client_open_page(cl, "account/security", NULL, url, sizeof url) == 0) ocui_browser_open(url);
                }
                else if (id == ACT_PREFS)   oca_client_toggle_prefs(cl, 1);
                else if (id == ACT_LEAVE)   { if (act_cid) oca_client_leave_channel(cl, act_cid); }
                else if (id == ACT_WEBHOOKS){ if (act_cid) oca_client_webhooks(cl, act_cid); }
                else if (id == ACT_INVITE)  {
                    if (invite_prompt(cl, invite_note, sizeof invite_note, &invite_note2)) {
                        prompt_kind = PROMPT_INVITE;
                        prompt_title = oca_model_offers_browser(oca_client_model(cl)) ? "Invite by email" : "Invite people";
                        invite_err = "";
                        tk_input_init(&prompt_input, 0, oca_model_offers_browser(oca_client_model(cl)) ? "name@example.com" : "");
                    } else await_invite = 1;
                }
                else if (id == ACT_PROFILE) { oca_client_get_profile(cl, 0); profile_uid = 0; profile_open = 1; }
                else if (id == ACT_CONN_APPROVE) {
                    prompt_kind = PROMPT_CONN_CODE; prompt_title = "Approve an AI client: the code its page shows";
                    tk_input_init(&prompt_input, 0, "e.g. BCDF-GHJK");
                }
                else if (id == ACT_CONN_MINE) { oca_client_list_connections(cl, 0); g_conn_await = 1; }
                else if (id == ACT_LINKS_MINE || id == ACT_LINKS_ALL) {
                    ((oca_model *)oca_client_model(cl))->app_links_have = 0;
                    oca_client_app_links(cl, id == ACT_LINKS_ALL);
                    g_links_await = id == ACT_LINKS_ALL ? 2 : 1;
                }
                else if (id == ACT_APPS) {
                    ((oca_model *)oca_client_model(cl))->apps_have = 0;
                    oca_client_list_apps(cl); g_apps_await = 1;
                }
                else if (id == ACT_CONN_ALL)  {
                    ((oca_model *)oca_client_model(cl))->all_conns_known = 0;
                    oca_client_list_connections(cl, 1); g_conn_await = 2;
                }
                else if (id == ACT_AGT_NEW) {
                    g_agt_uid = 0;
                    prompt_kind = PROMPT_AGENT_NAME; prompt_title = "New agent: its name"; tk_input_init(&prompt_input, 0, "name");
                }
                else if (id == ACT_DEACTIVATE) deactivate_ask = 1;
                else if (id == ACT_STORAGE) { oca_client_storage_status(cl); storage_open = 1; }
                else if (id == ACT_AUDIT)   { oca_client_audit_query(cl, 0); audit_open = 1; }
                else if (id == ACT_ALERTS)  { oca_client_srvalerts_list(cl); alerts_open = 1; asel = 0; }
                else if (id == ACT_BLOCKS_ADMIN) { oca_client_list_blocks(cl); blocks_open = 1; }
                else if (id == ACT_CALLS) { oca_client_call_history(cl, 0); calls_open = 1; csel = 0; }
                else if (id == ACT_CALL_START && act_cid) {
                    char about[OCW_CALL_SUBJECT_MAX + 1];
                    ocui_call_subject(oca_client_model(cl), act_cid, about, sizeof about);
                    prompt_kind = PROMPT_CALL; prompt_title = "Start a call: what is it about?";
                    tk_input_init(&prompt_input, 0, "subject"); tk_input_set(&prompt_input, about);
                }
                else if (id == ACT_CALL_JOIN) {
                    const oca_call_view *jv = oca_model_call_from(oca_client_model(cl), act_cid);
                    if (jv) call_join(cl, jv->call_id);
                }
                else if (id == ACT_CALL_LEAVE) ocui_call_leave(&g_call);
                else if (id == ACT_CALL_MUTE) ocui_call_mute_toggle(&g_call);
                else if (id == ACT_CALL_CAPTIONS) g_call.captions = !g_call.captions;
                else if (id == ACT_LISTEN) listen_toggle(cl, focus);
                else if (id == ACT_FREETALK) dictate_key(cl, focus, 1);
                else if (id == ACT_DMPRIV)
                    oca_client_set_dm_privacy(cl, oca_client_model(cl)->dm_privacy != OCW_DM_PRIVACY_NOBODY);
                else if (id == ACT_TIDY) {
                    menu_build_tidy(oca_client_model(cl));
                    action_menu.sel = action_menu.top = 0;
                    act_title = "Tidy up channels";
                    action_open = 1; tk_list_reset_filter(&action_menu);
                }
                else if (id == ACT_BLOCKED) {
                    menu_build_blocked(oca_client_model(cl));
                    action_menu.sel = action_menu.top = 0;
                    act_title = "Blocked people";
                    action_open = 1; tk_list_reset_filter(&action_menu);
                }
                else if (id == ACT_WORKSPACES) { sw_build(); wsel = (g_active < g_nsw) ? g_active : 0; switcher_open = 1; }
                else if (id == ACT_HELP)    help_open = 1;
                else if (id == ACT_EMOTICONS)
                    oca_client_set_setting(cl, EMOTICONS_SETTING_KEY, emoticons_on(oca_client_model(cl)) ? "off" : "on");
                else if (id == ACT_LOGOUT)  { oca_client_logout(cl, OCW_LOGOUT_THIS); logging_out = 1; }
                else if (id == ACT_SUMMARIZE && act_cid) {
                    g_sum_thread_root = 0; menu_build_summary_span();
                    action_menu.sel = action_menu.top = 0;   /* the spans start at the first */
                    act_title = "Summarize";
                    action_open = 1; tk_list_reset_filter(&action_menu);
                }
                else if (id == ACT_SUM_BACK) { summary_ui = 1; ssel = 0; }
                else if (id == ACT_VOICES) {
                    menu_build_voices(oca_client_model(cl));
                    action_menu.sel = action_menu.top = 0;
                    act_title = g_voice_title;
                    action_open = g_nmenu > 0; tk_list_reset_filter(&action_menu);
                }
                else if (id == ACT_SUM_NOTICES) {
                    menu_build_sum_notices(oca_client_model(cl));
                    action_menu.sel = action_menu.top = 0;
                    act_title = "Summaries ready";
                    action_open = 1; tk_list_reset_filter(&action_menu);
                }
            }
            continue;
        }
        if (action_open && act_title && !strcmp(act_title, "Summaries ready") && ev.ch == 'd') {
            /* Dismiss the selected summary without opening it. */
            const oca_model *nm = oca_client_model(cl);
            int k = action_menu.sel;
            if (k >= 0 && k < g_nmenu) {
                size_t at = (size_t)(g_menu[k].id - ACT_SUM_NOTICE0);
                if (at < nm->n_sum_notices) oca_client_summary_dismiss(cl, nm->sum_notices[at].id);
            }
            menu_build_sum_notices(oca_client_model(cl));
            if (!g_nmenu) action_open = 0;
            else if (action_menu.sel >= g_nmenu) action_menu.sel = g_nmenu - 1;
            continue;
        }
        if (action_open) {                     /* message action menu (tuikit) */
            tk_result ar = tk_list_handle(&action_menu, &ev);
            if (ar == TK_CANCEL) {
                action_open = 0;
                /* Esc on an app's modal is its Cancel; on a choice's options
                 * or confirmation, back to the view. */
                if (g_bk.view && act_title == g_bk_title) bk_submit(cl, 1);
                else if (g_bk.view && act_title == g_bk_sub_title) BK_REOPEN(oca_client_model(cl));
            }
            else if (ar == TK_SELECT) {
                int ai = tk_list_selected(&action_menu);
                action_open = 0;
                if (ai >= 0) {
                    int id = g_menu[ai].id;
                    if (id >= ACT_BK0 && id <= ACT_BK_LAST) {   /* an app's block acted on */
                        int r = bk_take(cl, id - ACT_BK0);
                        if (r == 1 || r == 3) {
                            act_title = g_bk_sub_title; action_menu.sel = action_menu.top = 0;
                            action_open = 1; tk_list_reset_filter(&action_menu);
                        } else if (r == 2) {
                            prompt_kind = PROMPT_BLOCK; prompt_title = g_bk_prompt;
                            tk_input_init(&prompt_input, 0, "");
                        } else BK_REOPEN(oca_client_model(cl));
                    }
                    else if (id >= ACT_BKOPT0 && id <= ACT_BKOPT_LAST) { bk_option(cl, id - ACT_BKOPT0); BK_REOPEN(oca_client_model(cl)); }
                    else if (id == ACT_BK_TEXT) {
                        if (act_title == g_bk_title) { action_open = 1; }   /* a line to read: the view stays */
                        else BK_REOPEN(oca_client_model(cl));
                    }
                    else if (id == ACT_BK_CONFIRM) { bk_confirmed(cl); BK_REOPEN(oca_client_model(cl)); }
                    else if (id == ACT_BK_SUBMIT) bk_submit(cl, 0);
                    else if (id == ACT_BK_CANCEL) {
                        if (act_title == g_bk_sub_title) BK_REOPEN(oca_client_model(cl));   /* a confirmation declined */
                        else bk_submit(cl, 1);
                    }
                    else if (id == ACT_APP_HOME) {   /* a bot's DM: its app's Home tab */
                        const oca_channel *hc = oca_model_channel((oca_model *)oca_client_model(cl), act_cid);
                        if (hc && hc->peer_id) { g_bk.home_bot = hc->peer_id; oca_client_app_home(cl, hc->peer_id); }
                    }
                    else if (id == ACT_THREAD) {
                        /* A reply also posted to the main scroll opens its own
                         * thread (REQ-062), not one of its own. */
                        const oca_channel *tc = oca_model_channel((oca_model *)oca_client_model(cl), act_cid);
                        uint64_t root = act_mid;
                        for (size_t k = 0; tc && k < tc->n_msgs; k++)
                            if (tc->msgs[k].message_id == act_mid && tc->msgs[k].parent_id) root = tc->msgs[k].parent_id;
                        oca_client_open_thread(cl, act_cid, root);
                    }
                    else if (id == ACT_REACTORS)    oca_client_list_reactions(cl, act_cid, act_mid);
                    else if (id == ACT_VOTERS)      oca_client_list_poll_voters(cl, act_cid, act_mid);
                    else if (id == ACT_POLL_CLOSE) {
                        /* Everything as it is, the deadline now (REQ-225). */
                        const oca_poll_view *pv = oca_model_poll(oca_client_model(cl), act_cid, act_mid);
                        if (pv) {
                            const char *ov[OCW_POLL_MAX_OPTIONS];
                            for (uint8_t o = 0; o < pv->n_options; o++) ov[o] = pv->labels[o];
                            oca_client_edit_poll(cl, act_cid, act_mid, ov, pv->n_options, pv->flags,
                                                ocs_clock_wall_ms());
                        }
                    }
                    else if (id >= ACT_VOTE0 && id <= ACT_VOTE_LAST) {
                        /* One choice moves to it, or is taken back; several
                         * toggle it. The whole selection goes (REQ-225). */
                        const oca_poll_view *pv = oca_model_poll(oca_client_model(cl), act_cid, act_mid);
                        uint8_t k = (uint8_t)(id - ACT_VOTE0);
                        if (pv && k < pv->n_options) {
                            uint16_t bit = (uint16_t)(1u << k);
                            uint16_t sel = (pv->flags & OCW_POLL_MULTI) ? (uint16_t)(pv->mine ^ bit)
                                                                       : (pv->mine == bit ? 0 : bit);
                            uint8_t picks[OCW_POLL_MAX_OPTIONS], np = 0;
                            for (uint8_t o = 0; o < pv->n_options; o++) if (sel & (1u << o)) picks[np++] = o;
                            oca_client_vote(cl, act_cid, act_mid, picks, np);
                        }
                    }
                    else if (id == ACT_SPOILERS) spoilers_toggle(act_mid);
                    else if (id >= ACT_APPSC0 && id <= ACT_APPSC_LAST) {     /* an app's message shortcut */
                        const oca_model *am = oca_client_model(cl);
                        size_t k = (size_t)(id - ACT_APPSC0);
                        if (am->app_cmds_have && am->app_cmds_channel == act_cid && k < am->n_app_cmds)
                            oca_client_app_shortcut(cl, act_cid, act_mid, am->app_cmds[k].install_id, am->app_cmds[k].callback_id);
                    }
                    else if (id == ACT_VERSIONS) { oca_client_message_versions(cl, act_cid, act_mid); g_ver_await = act_mid; }
                    else if (id == ACT_SOURCE) {
                        /* In the conversation, or the open thread's replies. */
                        const oca_model *sm = oca_client_model(cl);
                        const oca_channel *sc = oca_model_channel((oca_model *)sm, act_cid);
                        const oca_msg *smsg = NULL;
                        if (sc) for (size_t k = 0; k < sc->n_msgs && !smsg; k++)
                            if (sc->msgs[k].message_id == act_mid) smsg = &sc->msgs[k];
                        if (!smsg && sm->thread_open)
                            for (size_t k = 0; k < sm->n_thread_msgs && !smsg; k++)
                                if (sm->thread_msgs[k].message_id == act_mid) smsg = &sm->thread_msgs[k];
                        if (smsg && !smsg->deleted) {
                            free(src_text);
                            src_text = strdup(smsg->body ? smsg->body : "");
                            src_top = 0;
                        }
                    }
                    else if (id == ACT_COLLAPSE) { tui_expand(act_mid, 0); oca_client_set_collapsed(cl, act_mid, 1); }
                    else if (id == ACT_EXPAND)   { tui_expand(act_mid, 1); oca_client_set_collapsed(cl, act_mid, 0); }
                    else if (id == ACT_UNREAD) {
                        /* The cursor names the last message READ, so this one is
                         * unread from the one before it; 0 when it is the first. */
                        const oca_channel *uc = oca_model_channel((oca_model *)oca_client_model(cl), act_cid);
                        uint64_t prev = 0;
                        if (uc) for (size_t k = 0; k < uc->n_msgs; k++) {
                            if (uc->msgs[k].message_id == act_mid) break;
                            prev = uc->msgs[k].message_id;
                        }
                        oca_client_set_read_cursor(cl, act_cid, prev);
                        g_hold_unread = act_cid;
                    }
                    else if (id == ACT_DELETE)      oca_client_delete(cl, act_cid, act_mid);
                    else if (id == ACT_TODO_MARK) { prompt_kind = PROMPT_TODO_MARK; prompt_title = "Mark task (its number)"; tk_input_init(&prompt_input, 0, "number"); }
                    else if (id == ACT_TODO_ADD) { prompt_kind = PROMPT_TODO_ADD; prompt_title = "Add a task (name, or name: description)"; tk_input_init(&prompt_input, 0, "task"); }
                    else if (id == ACT_TODO_RENAME) { prompt_kind = PROMPT_TODO_RENAME; prompt_title = "Rename the list"; tk_input_init(&prompt_input, 0, "title"); }
                    else if (id == ACT_MOVE) { prompt_kind = PROMPT_MOVE; prompt_title = "Move to channel (name)"; tk_input_init(&prompt_input, 0, "#channel"); }
                    else if (id == ACT_MUTE) {
                        menu_build_mute();
                        act_title = "Mute";
                        action_open = 1; tk_list_reset_filter(&action_menu);
                    }
                    else if (id == ACT_MUTE_30)       oca_client_set_mute(cl, act_cid, 1, 30);
                    else if (id == ACT_MUTE_60)       oca_client_set_mute(cl, act_cid, 1, 60);
                    else if (id == ACT_MUTE_120)      oca_client_set_mute(cl, act_cid, 1, 120);
                    else if (id == ACT_MUTE_TOMORROW) oca_client_set_mute(cl, act_cid, 1, tui_mute_until_tomorrow());
                    else if (id == ACT_MUTE_FOREVER)  oca_client_set_mute(cl, act_cid, 1, 0);
                    else if (id == ACT_UNMUTE)        oca_client_set_mute(cl, act_cid, 0, 0);
                    else if (id == ACT_COLOR) {
                        menu_build_colors(oca_chan_color_of(&g_colors, act_cid));
                        act_title = "Colour";
                        action_open = 1; tk_list_reset_filter(&action_menu);
                    }
                    else if (id >= ACT_COLOR0 && id <= ACT_COLOR_LAST) {
                        const oca_model *cm = oca_client_model(cl);
                        if (!cm->settings_synced) {
                            snprintf(g_closed_note, sizeof g_closed_note, "Your settings are still loading. Try again in a moment.");
                        } else if (oca_chan_color_set(&g_colors, act_cid, (uint8_t)(id - ACT_COLOR0)) == OCA_CHAN_COLOR_OK) {
                            char enc[OCW_SETTING_VALUE_MAX];
                            oca_chan_colors_encode(&g_colors, enc, sizeof enc);
                            oca_client_set_setting(cl, COLORS_SETTING_KEY, enc);
                        } else {
                            snprintf(g_closed_note, sizeof g_closed_note, "You have coloured as many channels as you can. Take the colour off one first.");
                        }
                    }
                    else if (id == ACT_REMIND) {
                        /* The choices, then: Clear among them when one is set. */
                        int reminded = 0;
                        const oca_channel *rc = focused_channel(oca_client_model(cl), act_cid);
                        if (rc) for (size_t k = 0; k < rc->n_msgs; k++)
                            if (rc->msgs[k].message_id == act_mid) { reminded = rc->msgs[k].saved && rc->msgs[k].remind_at; break; }
                        menu_build_remind(reminded);
                        act_title = reminded ? "Reminder" : "Remind me";
                        action_open = 1; tk_list_reset_filter(&action_menu);
                    }
                    else if (id == ACT_REMIND_20M)      tui_remind_set(cl, act_mid, (ocs_clock_wall_ms() + (uint64_t)(20u * 60u) * 1000u));
                    else if (id == ACT_REMIND_1H)       tui_remind_set(cl, act_mid, (ocs_clock_wall_ms() + (uint64_t)(60u * 60u) * 1000u));
                    else if (id == ACT_REMIND_TOMORROW) { uint64_t t9 = tui_local_at(1, 9, 0); if (t9) tui_remind_set(cl, act_mid, t9); }
                    else if (id == ACT_REMIND_MONDAY)   { uint64_t m9 = tui_next_monday_9(); if (m9) tui_remind_set(cl, act_mid, m9); }
                    else if (id == ACT_REMIND_CLEAR)    tui_remind_set(cl, act_mid, 0);
                    else if (id == ACT_REMIND_AT) { prompt_kind = PROMPT_REMIND; prompt_title = "Remind me at (14:30, 2026-05-03 14:30, tomorrow, monday, 20m, 1h)"; tk_input_init(&prompt_input, 0, "when"); }
                    else if (id == ACT_DM) {
                        oca_client_open_dm(cl, act_uid, 0);
                        g_dm_asked = act_uid; g_dm_asked_e2e = 0;
                        panel = 0;
                    }
                    else if (id == ACT_BLOCK)       { if (act_uid) oca_client_set_block(cl, act_uid, 1); }
                    else if (id == ACT_UNBLOCK)     { if (act_uid) oca_client_set_block(cl, act_uid, 0); }
                    else if (id == ACT_TIDY_LEAVE_ALL || id == ACT_TIDY_MUTE_ALL) {
                        for (int k = 0; k < g_n_tidy; k++) {
                            if (id == ACT_TIDY_MUTE_ALL) oca_client_set_mute(cl, g_tidy_ids[k], 1, 0);
                            else oca_client_leave_channel(cl, g_tidy_ids[k]);
                        }
                        g_n_tidy = 0;
                    }
                    else if (id >= ACT_TIDY0 && id <= ACT_TIDY_LAST) {
                        int k = id - ACT_TIDY0;
                        if (k < g_n_tidy) oca_client_leave_channel(cl, g_tidy_ids[k]);
                    }
                    else if (id >= ACT_UNBLOCK0 && id <= ACT_UNBLOCK_LAST) {
                        const oca_model *bm = oca_client_model(cl);
                        int k = id - ACT_UNBLOCK0;
                        if (k < bm->n_blocks) oca_client_set_block(cl, bm->blocks[k], 0);
                    }
                    else if (id == ACT_DMPRIV)
                        oca_client_set_dm_privacy(cl, oca_client_model(cl)->dm_privacy != OCW_DM_PRIVACY_NOBODY);
                    else if (id == ACT_BLOCKS_ADMIN) { oca_client_list_blocks(cl); blocks_open = 1; }
                    else if (id == ACT_CALLS) { oca_client_call_history(cl, 0); calls_open = 1; csel = 0; }
                    else if (id == ACT_CALL_START && act_cid) {
                        char about[OCW_CALL_SUBJECT_MAX + 1];
                        ocui_call_subject(oca_client_model(cl), act_cid, about, sizeof about);
                        prompt_kind = PROMPT_CALL; prompt_title = "Start a call: what is it about?";
                        tk_input_init(&prompt_input, 0, "subject"); tk_input_set(&prompt_input, about);
                    }
                    else if (id == ACT_CALL_JOIN) {
                        const oca_call_view *jv = oca_model_call_from(oca_client_model(cl), act_cid);
                        if (jv) call_join(cl, jv->call_id);
                    }
                    else if (id == ACT_CALL_LEAVE) ocui_call_leave(&g_call);
                    else if (id == ACT_CALL_MUTE) ocui_call_mute_toggle(&g_call);
                    else if (id == ACT_CALL_CAPTIONS) g_call.captions = !g_call.captions;
                    else if (id == ACT_LISTEN) listen_toggle(cl, focus);
                    else if (id == ACT_FREETALK) dictate_key(cl, focus, 1);
                    else if (id == ACT_BLOCKED) {
                        menu_build_blocked(oca_client_model(cl));
                        action_menu.sel = action_menu.top = 0;
                        act_title = "Blocked people";
                        action_open = 1; tk_list_reset_filter(&action_menu);
                    }
                    else if (id == ACT_ROLE_ADMIN)  oca_client_set_role(cl, act_uid, OCW_ROLE_ADMIN);
                    else if (id == ACT_ROLE_MEMBER) oca_client_set_role(cl, act_uid, OCW_ROLE_MEMBER);
                    else if (id == ACT_REMOVE)      oca_client_remove_user(cl, act_uid);
                    else if (id == ACT_AGT_PROFILE) { oca_client_get_profile(cl, act_uid); profile_uid = act_uid; profile_open = 1; }
                    else if (id == ACT_AGT_TOKENS)  { oca_client_list_agent_tokens(cl, act_uid); g_agt_await = act_uid; }
                    else if (id == ACT_AGT_MINT) {
                        g_agt_uid = act_uid;
                        prompt_kind = PROMPT_AGENT_TOKEN; prompt_title = "New token: its name (where it is used, such as CI)";
                        tk_input_init(&prompt_input, 0, "name");
                    }
                    else if (id == ACT_AGT_ADDHERE) { if (g_agt_chan) oca_client_channel_invite(cl, g_agt_chan, act_uid); }
                    else if (id == ACT_AGT_REMOVE)  oca_client_remove_agent(cl, act_uid);
                    else if (id >= ACT_APP0 && id <= ACT_APP_LAST) {   /* what it asks for, then what can be done */
                        menu_build_app(oca_client_model(cl), (size_t)(id - ACT_APP0));
                        act_title = g_app_title;
                        action_menu.sel = action_menu.top = 0;
                        action_open = 1; tk_list_reset_filter(&action_menu);
                    }
                    else if (id == ACT_APP_UPLOAD) {
                        prompt_kind = PROMPT_APP_PATH; prompt_title = "Upload an app package: its path";
                        tk_input_init(&prompt_input, 0, "standup-1.0.0.tar.gz");
                    }
                    else if (id == ACT_APP_CODE) {
                        prompt_kind = PROMPT_APP_CODE; prompt_title = "Approve an app: the code its page shows";
                        tk_input_init(&prompt_input, 0, "ABCD-EFGH");
                    }
                    else if (id == ACT_APP_CODE_APPROVE || id == ACT_APP_CODE_DECLINE) {
                        oca_model *cm = (oca_model *)oca_client_model(cl);
                        if (cm->app_code_have) {
                            oca_client_app_code(cl, id == ACT_APP_CODE_APPROVE ? OCW_APP_CODE_APPROVE : OCW_APP_CODE_DECLINE, cm->app_code);
                            if (id == ACT_APP_CODE_APPROVE) { cm->apps_have = 0; g_apps_await = 1; }
                        }
                        oca_model_clear_app_code(cm);
                        g_app_code_shown = 0;
                    }
                    else if (id == ACT_APP_KEYS) {
                        ((oca_model *)oca_client_model(cl))->app_dels_have = 0;
                        oca_client_app_delegate(cl, OCW_APP_DELEGATE_LIST, NULL); g_keys_await = 1;
                    }
                    else if (id == ACT_APP_KEY_ADD) {
                        prompt_kind = PROMPT_APP_KEY; prompt_title = "A delegate's public key (base64), trusted from the server's next start";
                        tk_input_init(&prompt_input, 0, "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE...");
                    }
                    else if (id >= ACT_APPKEY0 && id <= ACT_APPKEY_LAST) {
                        const oca_model *km = oca_client_model(cl);
                        size_t ki = (size_t)(id - ACT_APPKEY0);
                        if (ki < km->n_app_dels) {
                            oca_client_app_delegate(cl, OCW_APP_DELEGATE_REMOVE, km->app_dels[ki].fingerprint);
                            g_keys_await = 1;
                        }
                    }
                    else if ((id == ACT_APP_APPROVE || id == ACT_APP_DECLINE || id == ACT_APP_UNINSTALL || id == ACT_APP_UNINSTALL_YES ||
                              id == ACT_APP_RUNTIME) && g_app_sel < oca_client_model(cl)->n_apps) {
                        const oca_app_view *a = &oca_client_model(cl)->apps[g_app_sel];
                        if (id == ACT_APP_APPROVE) oca_client_decide_app(cl, a->id, 1);
                        else if (id == ACT_APP_DECLINE) oca_client_decide_app(cl, a->id, 0);
                        else if (id == ACT_APP_RUNTIME) oca_client_set_app_runtime(cl, a->id, !a->runtime_on);
                        else if (id == ACT_APP_UNINSTALL_YES) oca_client_uninstall_app(cl, a->id);
                        else {   /* asked twice: it cannot be undone */
                            snprintf(g_app_title, sizeof g_app_title, "Uninstall %s? Its tokens, connections and data go; its messages stay.", a->name);
                            g_nmenu = 0;
                            g_menu[g_nmenu++] = (menuitem){ "Yes, uninstall it", ACT_APP_UNINSTALL_YES };
                            g_menu[g_nmenu++] = (menuitem){ "Cancel", 0 };
                            act_title = g_app_title;
                            action_menu.sel = action_menu.top = 0;
                            action_open = 1; tk_list_reset_filter(&action_menu);
                        }
                    }
                    else if (id >= ACT_SCOPE0 && id <= ACT_SCOPE_LAST) {   /* ticked or not; the list stays */
                        int k = id - ACT_SCOPE0;
                        g_agt_scope_on[k] = (uint8_t)!g_agt_scope_on[k];
                        menu_build_scopes();
                        tk_list_reset_filter(&action_menu);
                        action_menu.sel = ai;
                        action_open = 1;
                    }
                    else if (id == ACT_SCOPE_DONE) {
                        char sc[1024];
                        scopes_text(sc, sizeof sc);
                        if (g_agt_uid) oca_client_mint_agent_token(cl, g_agt_uid, g_agt_tname, sc);
                        else if (g_agt_name[0]) oca_client_create_agent(cl, g_agt_name, g_agt_tname, sc);
                        g_agt_name[0] = '\0';
                    }
                    else if (id >= ACT_ATOK0 && id <= ACT_ATOK_LAST)
                        oca_client_revoke_agent_token(cl, act_uid, g_atok_ids[id - ACT_ATOK0]);
                    else if (id == ACT_CALL_GO) call_begin(cl);
                    else if (id >= ACT_CALL_WHO0 && id <= ACT_CALL_WHO_LAST) {   /* ticked, or not; the list stays */
                        g_cs_on[id - ACT_CALL_WHO0] ^= 1;
                        menu_build_call(oca_client_model(cl));
                        action_open = 1;
                    }
                    else if (id >= ACT_LINK0 && id <= ACT_LINK_LAST) {
                        int li = id - ACT_LINK0;
                        ((oca_model *)oca_client_model(cl))->app_links_have = 0;
                        if (oca_client_app_link_revoke(cl, g_link_install[li], g_link_user[li], g_link_provider[li]) == 0)
                            g_links_await = g_links_all ? 2 : 1;
                    }
                    else if (id == ACT_APP_SECRET && g_app_sel < oca_client_model(cl)->n_apps) {
                        prompt_kind = PROMPT_APP_SECRET;
                        prompt_title = "A secret the app declares: its name";
                        tk_input_init(&prompt_input, 0, "API_KEY");
                    }
                    else if (id == ACT_APP_HOOK && g_app_sel < oca_client_model(cl)->n_apps)
                        oca_client_rotate_app_hook(cl, oca_client_model(cl)->apps[g_app_sel].id);
                    else if (id == ACT_APP_CLIENT_SECRET && g_app_sel < oca_client_model(cl)->n_apps)
                        oca_client_rotate_app_client_secret(cl, oca_client_model(cl)->apps[g_app_sel].id);
                    else if (id >= ACT_CONN0 && id <= ACT_CONN_LAST)
                        oca_client_revoke_connection(cl, g_conn_ids[id - ACT_CONN0], g_conn_all);
                    else if (id == ACT_CONN_DECLINE)
                        oca_client_connection_decide(cl, oca_client_model(cl)->conn_req_code, 0, 0);
                    else if (id == ACT_CONN_LIFE30 || id == ACT_CONN_LIFE90 || id == ACT_CONN_LIFE365 || id == ACT_CONN_LIFE0)
                        oca_client_connection_decide(cl, oca_client_model(cl)->conn_req_code, 1,
                                                    id == ACT_CONN_LIFE30 ? 30 : id == ACT_CONN_LIFE90 ? 90 : id == ACT_CONN_LIFE365 ? 365 : 0);
                    else if (id == ACT_PROFILE_OF) {
                        /* Their whole profile, which is what carries the
                         * workspace's fields; shown as it lands. */
                        oca_client_get_profile(cl, act_uid);
                        profile_uid = act_uid; profile_open = 1;
                    }
                    else if (id == ACT_REACT)       { picker_open = 1; eq[0] = '\0'; eqlen = 0; esel = 0; picker_cid = act_cid; picker_mid = act_mid; }
                    else if (id == ACT_EDIT) {
                        const oca_channel *ec = focused_channel(oca_client_model(cl), act_cid);
                        if (ec) for (size_t k = 0; k < ec->n_msgs; k++)
                            if (ec->msgs[k].message_id == act_mid) {
                                editing = act_mid;
                                snprintf(composer, sizeof composer, "%s", ec->msgs[k].body ? ec->msgs[k].body : "");
                                clen = strlen(composer); panel = 0; break;
                            }
                    }
                    else if (id == ACT_EXPORT) {     /* the video's playable copy -> "<name>-compatible.mp4" in cwd */
                        const oca_channel *ec = focused_channel(oca_client_model(cl), act_cid);
                        if (ec) for (size_t k = 0; k < ec->n_msgs; k++)
                            if (ec->msgs[k].message_id == act_mid) {
                                for (uint8_t ak = 0; ak < ec->msgs[k].n_attach; ak++)
                                    if (ec->msgs[k].attach[ak].media_kind == OCW_MEDIA_VIDEO_MESSAGE &&
                                        !ec->msgs[k].attach[ak].reclaimed) {
                                        char name[160];
                                        oca_export_copy_name(ec->msgs[k].attach[ak].filename, name, sizeof name);
                                        oca_client_export(cl, ec->msgs[k].attach[ak].id, name);
                                        break;
                                    }
                                break;
                            }
                    }
                    else if (id == ACT_DOWNLOAD) {   /* first live attachment -> its filename in cwd */
                        const oca_channel *ec = focused_channel(oca_client_model(cl), act_cid);
                        if (ec) for (size_t k = 0; k < ec->n_msgs; k++)
                            if (ec->msgs[k].message_id == act_mid) {
                                for (uint8_t ak = 0; ak < ec->msgs[k].n_attach; ak++)
                                    if (!ec->msgs[k].attach[ak].reclaimed) {
                                        oca_client_download(cl, ec->msgs[k].attach[ak].id, ec->msgs[k].attach[ak].filename);
                                        break;
                                    }
                                break;
                            }
                    }
                    /* channel menu actions */
                    else if (id == ACT_OPEN)  panel = 0;
                    else if (id == ACT_JOIN)  { oca_client_join_channel(cl, act_cid); panel = 0; }
                    else if (id == ACT_JUMP_DATE || id == ACT_JUMP_DATE_THREAD) {
                        date_thread = id == ACT_JUMP_DATE_THREAD;
                        prompt_kind = PROMPT_DATE;
                        prompt_title = date_thread ? "Jump to date in the thread (2026-05-03, 3 May, today)"
                                                   : "Jump to date (2026-05-03, 3 May, today)";
                        tk_input_init(&prompt_input, 0, "date");
                    }
                    else if (id == ACT_WEBHOOK_CREATE) { prompt_kind = PROMPT_WEBHOOK; prompt_title = "Create webhook (label)"; tk_input_init(&prompt_input, 0, "label"); }
                    else if (id == ACT_NOTIFY_ALL)      oca_client_set_notify_pref(cl, act_cid, OCW_NOTIFY_ALL);
                    else if (id == ACT_NOTIFY_MENTIONS) oca_client_set_notify_pref(cl, act_cid, OCW_NOTIFY_MENTIONS);
                    else if (id == ACT_NOTIFY_NONE)     oca_client_set_notify_pref(cl, act_cid, OCW_NOTIFY_NONE);
                    else if (id == ACT_FOLLOW_THREADS) {
                        const oca_channel *fc = oca_model_channel((oca_model *)oca_client_model(cl), act_cid);
                        oca_client_channel_thread_follow(cl, act_cid, (uint8_t)!(fc && fc->follow_threads));
                    }
                    /* global launcher actions */
                    else if (id == ACT_NEWCHAN) { prompt_kind = PROMPT_NEWCHAN; prompt_title = "New channel"; tk_input_init(&prompt_input, 0, "name"); }
                    else if (id == ACT_NEWDM)   { dmp_open(&dmpick, oca_client_model(cl)); dmpick_open = 1; }
                else if (id == ACT_BOOKMARKS) { if (act_cid && bmp_open(&bmpick, oca_client_model(cl), act_cid)) bmpick_open = 1; }
                    else if (e2e_act(cl, id, act_cid, &focus)) panel = 0;
                    else if (id == ACT_SEARCH)  { prompt_kind = PROMPT_SEARCH; prompt_title = "Search messages"; tk_input_init(&prompt_input, 0, "query"); }
                    else if (id == ACT_NICK)    { prompt_kind = PROMPT_NICK; prompt_title = "Change display name"; tk_input_init(&prompt_input, 0, "new name"); }
                    else if (id == ACT_AWAY)    oca_client_set_presence(cl, OCW_PRESENCE_AWAY);
                    else if (id == ACT_ONLINE)  oca_client_set_presence(cl, OCW_PRESENCE_ONLINE);
                    else if (id == ACT_MAILBOX) {
                        oca_client_mail_address(cl, oca_client_model(cl)->mail_mine.on ? OCW_MAIL_OFF : OCW_MAIL_ON, 0, OCW_MAIL_ME, NULL);
                        oca_client_toggle_prefs(cl, 1);
                    } else if (id == ACT_CHANMAIL) {
                        const struct oca_mail_address *a = &oca_client_model(cl)->mail_channel;
                        if (act_cid) oca_client_mail_address(cl, a->known && a->channel_id == act_cid && a->on ? OCW_MAIL_OFF : OCW_MAIL_ON, act_cid, OCW_MAIL_ANYONE, NULL);
                        oca_client_toggle_prefs(cl, 1);
                    } else if (id == ACT_EMAILTO) { prompt_kind = PROMPT_EMAILTO; prompt_title = "Their email address"; tk_input_init(&prompt_input, 0, "name@example.com"); }
                    else if (id == ACT_EMAIL) {
                        const ocw_email_prefs *em = &oca_client_model(cl)->email;
                        char now[96];
                        if (!(em->levels & OCW_EMAIL_PROVIDER)) oca_client_toggle_prefs(cl, 1);   /* which says so */
                        else {
                            oca_email_prefs_words(em, now, sizeof now);
                            prompt_kind = PROMPT_EMAIL; prompt_title = "Email (off, or: mentions 10/30/60/240; digest weekdays/daily/mon,wed 08:00; devices on)";
                            tk_input_init(&prompt_input, 0, "");
                            tk_input_set(&prompt_input, now);
                        }
                    }
                    else if (id == ACT_RECEIPTS) oca_client_set_read_receipts(cl, !oca_client_model(cl)->share_receipts);
                    else if (id == ACT_PREFS)   { oca_client_toggle_prefs(cl, 1); }
                    else if (id == ACT_LEAVE)   { if (act_cid) oca_client_leave_channel(cl, act_cid); }
                    else if (id == ACT_DM_ADD) {
                        g_dma_n = 0;
                        if (dma_open(&dmpick, oca_client_model(cl), act_cid)) dmpick_open = 2;
                    }
                    else if (id == ACT_DM_ADD_MORE) { if (dma_open(&dmpick, oca_client_model(cl), g_dma_cid)) dmpick_open = 2; }
                    else if (id == ACT_DM_ADD_FULL || id == ACT_DM_ADD_NOW)
                        oca_client_add_to_dm(cl, g_dma_cid, id == ACT_DM_ADD_NOW ? OCW_DM_HISTORY_FROM_NOW : OCW_DM_HISTORY_FULL,
                                             g_dma_uid, g_dma_n);
                    else if (id == ACT_CLOSE_CONV) { if (act_cid) oca_client_set_closed(cl, act_cid, 1); }
                    else if (id == ACT_DMCONV_PROPOSE) {
                        prompt_kind = PROMPT_DMCONV; prompt_title = "The channel's name (everyone here is asked to agree)";
                        tk_input_init(&prompt_input, 0, "name");
                    }
                    else if (id == ACT_DMCONV_AGREE)    { if (act_cid) oca_client_dmconv_answer(cl, act_cid, 1); }
                    else if (id == ACT_DMCONV_DECLINE)  { if (act_cid) oca_client_dmconv_answer(cl, act_cid, 0); }
                    else if (id == ACT_DMCONV_WITHDRAW) { if (act_cid) oca_client_dmconv_withdraw(cl, act_cid); }
                    else if (id == ACT_WEBHOOKS){ if (act_cid) oca_client_webhooks(cl, act_cid); }
                    else if (id == ACT_INVITE)  {
                        if (invite_prompt(cl, invite_note, sizeof invite_note, &invite_note2)) {
                            prompt_kind = PROMPT_INVITE;
                            prompt_title = oca_model_offers_browser(oca_client_model(cl)) ? "Invite by email" : "Invite people";
                            invite_err = "";
                            tk_input_init(&prompt_input, 0, oca_model_offers_browser(oca_client_model(cl)) ? "name@example.com" : "");
                        } else await_invite = 1;
                    }
                    else if (id == ACT_PROFILE) { oca_client_get_profile(cl, 0); profile_uid = 0; profile_open = 1; }
                    else if (id == ACT_DEACTIVATE) deactivate_ask = 1;
                    else if (id == ACT_STORAGE) { oca_client_storage_status(cl); storage_open = 1; }
                    else if (id == ACT_AUDIT)   { oca_client_audit_query(cl, 0); audit_open = 1; }
                    else if (id == ACT_ALERTS)  { oca_client_srvalerts_list(cl); alerts_open = 1; asel = 0; }
                    else if (id == ACT_WORKSPACES) { sw_build(); wsel = (g_active < g_nsw) ? g_active : 0; switcher_open = 1; }
                    else if (id == ACT_HELP)    help_open = 1;
                    else if (id == ACT_EMOTICONS)
                        oca_client_set_setting(cl, EMOTICONS_SETTING_KEY, emoticons_on(oca_client_model(cl)) ? "off" : "on");
                    else if (id == ACT_LOGOUT)  { oca_client_logout(cl, OCW_LOGOUT_THIS); logging_out = 1; }
                    /* a read-aloud voice: only it changes */
                    else if (id >= ACT_VOICE0 && id <= ACT_VOICE_LAST) {
                        const oca_voice *v = oca_model_tts_voice(oca_client_model(cl), (uint8_t)(id - ACT_VOICE0));
                        if (v) oca_client_set_voice(cl, v->id);
                    }
                    /* summaries: the span, then the summary */
                    else if (id == ACT_SUMMARIZE) {
                        {   /* A thread open: offered first, as "This thread". */
                            const oca_model *tm = oca_client_model(cl);
                            g_sum_thread_cid = tm->thread_open ? tm->thread_channel : 0;
                            g_sum_thread_root = tm->thread_open ? tm->thread_parent : 0;
                        }
                        menu_build_summary_span();
                        action_menu.sel = action_menu.top = 0;   /* the spans start at the first */
                        act_title = "Summarize";
                        action_open = 1; tk_list_reset_filter(&action_menu);
                    }
                    else if (id == ACT_SUM_UNREAD || id == ACT_SUM_TODAY || id == ACT_SUM_WEEK || id == ACT_SUM_DAILY) {
                        uint8_t sc = id == ACT_SUM_UNREAD ? OCW_SUM_UNREAD : id == ACT_SUM_TODAY ? OCW_SUM_TODAY
                                   : id == ACT_SUM_WEEK ? OCW_SUM_WEEK : OCW_SUM_DAILY;
                        if (oca_client_summarize(cl, act_cid, sc, 0, 0)) { summary_ui = 1; ssel = 0; }
                    }
                    else if (id == ACT_SUM_RANGE) cal_open(act_cid);
                    else if (id == ACT_SUM_THREAD && g_sum_thread_root) {
                        if (oca_client_summarize_thread(cl, g_sum_thread_cid, g_sum_thread_root)) { summary_ui = 1; ssel = 0; }
                    }
                    else if (id >= ACT_SUM_NOTICE0) {
                        /* A summary made while you were away: opened in its own
                         * conversation, which is selected first. */
                        const oca_model *nm = oca_client_model(cl);
                        size_t at = (size_t)(id - ACT_SUM_NOTICE0);
                        if (at < nm->n_sum_notices) {
                            oca_summary_notice sn = nm->sum_notices[at];
                            for (size_t k = 0; k < nm->n_channels; k++)
                                if (nm->channels[k].channel_id == sn.channel_id) {
                                    focus = k;
                                    if (last_focus_cid != sn.channel_id) {
                                        scroll = 0; msg_sel = -1; last_focus_cid = sn.channel_id; g_hold_unread = 0;
                                        jump_mid = 0;
                                    }
                                    break;
                                }
                            if (oca_client_summary_open_notice(cl, sn.id, sn.channel_id, sn.scope)) {
                                summary_ui = 1; ssel = 0;
                            }
                        }
                    }
                }
            }
            continue;
        }
        if (picker_open) {                     /* emoji picker: type to filter, Enter reacts */
            const char *em[64], *nm[64]; int n = picker_build(eq, em, nm, 64);
            if (ev.key == TK_KEY_ESC || ev.key == TK_KEY_CTRL_C || ev.key == TK_KEY_CTRL_Q) {
                picker_open = 0;
            } else if (ev.key == TK_KEY_ARROW_DOWN) { if (esel + 1 < n) esel++; }
            else if (ev.key == TK_KEY_ARROW_UP)     { if (esel > 0) esel--; }
            else if (ev.key == TK_KEY_BACKSPACE || ev.key == TK_KEY_BACKSPACE2) {
                if (eqlen) eq[--eqlen] = '\0';
                esel = 0;
            } else if (ev.key == TK_KEY_ENTER) {
                if (n > 0 && esel < n) {
                    int op = my_reaction(oca_client_model(cl), picker_cid, picker_mid, em[esel]) ? 0 : 1;
                    oca_client_react(cl, picker_cid, picker_mid, em[esel], op);   /* toggle */
                }
                picker_open = 0;
            } else if (ev.ch >= 0x20 && ev.ch <= 0x7e && eqlen + 1 < sizeof eq) {
                eq[eqlen++] = (char)ev.ch; eq[eqlen] = '\0'; esel = 0;
            }
            continue;
        }
        if (ev.key == TK_KEY_CTRL_K) {         /* global action launcher (tuikit tk_palette) */
            const oca_model *mm = oca_client_model(cl);
            act_cid = focus < mm->n_channels ? mm->channels[focus].channel_id : 0;
            if (act_cid && !(mm->app_cmds_have && mm->app_cmds_channel == act_cid)) oca_client_app_commands(cl, act_cid);
            tk_palette_set(&launcher, g_launcher_now, launcher_build(mm, act_cid));
            launcher_open = 1;
            continue;
        }
        if (ev.key == TK_KEY_CTRL_L) {         /* read new messages aloud here, or stop */
            listen_toggle(cl, focus);
            continue;
        }
        if (ocui_call_in(&g_call)) {           /* in a call: its keys, the microphone being its own */
            if (ev.key == TK_KEY_CTRL_D) { ocui_call_talk(&g_call, ocs_clock_mono_ms()); continue; }
            if (ev.key == TK_KEY_CTRL_U) { ocui_call_mute_toggle(&g_call); continue; }
            if (ev.key == TK_KEY_CTRL_E) { ocui_call_leave(&g_call); continue; }
            if (ev.key == TK_KEY_CTRL_Y && ocui_call_gated(&g_call)) { ocui_call_ack(&g_call); continue; }
            if (ev.key == TK_KEY_CTRL_G) continue;
        }
        if ((ev.key == TK_KEY_CTRL_Y || ev.key == TK_KEY_CTRL_N) && ocui_call_invitation(&g_call)) {
            if (ev.key == TK_KEY_CTRL_Y) call_join(g_call_cl, ocui_call_invitation(&g_call));
            else ocui_call_decline(&g_call, ocui_call_invitation(&g_call));
            continue;
        }
        if (ev.key == TK_KEY_CTRL_D) {         /* push to talk, while it is held */
            dictate_key(cl, focus, 0);
            continue;
        }
        if (ev.key == TK_KEY_CTRL_G) {         /* free talk on, or off */
            dictate_key(cl, focus, 1);
            continue;
        }
        if (ev.key == TK_KEY_CTRL_F) {         /* search dialog (tuikit) — replaces /search */
            prompt_kind = PROMPT_SEARCH; prompt_title = "Search messages";
            tk_input_init(&prompt_input, 0, "query");
            continue;
        }
        if (ev.key == TK_KEY_CTRL_R) {         /* force an immediate reconnect */
            oca_client_reconnect(cl);
            continue;
        }
        if (ev.key == TK_KEY_CTRL_W) {         /* workspace switcher (REQ-013) */
            sw_build();
            wsel = (g_active < g_nsw) ? g_active : 0;
            switcher_open = 1;
            continue;
        }
        if (ev.key != TK_KEY_TAB) ac_idx = 0;  /* any non-Tab key restarts cycling */

        /* ---- navigation mode (a panel is focused; single keys act) ---- */
        if (panel != 0) {
            const oca_model *mm = oca_client_model(cl);
            const oca_channel *ch = (focus < mm->n_channels) ? &mm->channels[focus] : NULL;
            uint64_t cid = ch ? ch->channel_id : 0;
            int up   = (ev.key == TK_KEY_ARROW_UP);
            int down = (ev.key == TK_KEY_ARROW_DOWN);
            if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) { running = 0; }
            else if (ev.key == TK_KEY_ESC) { panel = 0; }   /* back to composing */
            else if (ev.key == TK_KEY_TAB) {                                /* cycle panels 1→2→3 */
                panel = (panel == 1) ? 2 : (panel == 2) ? 3 : 1;
                if (panel == 2 && ch && (msg_sel < 0 || msg_sel >= (int)ch->n_msgs))
                    msg_sel = ch->n_msgs ? (int)ch->n_msgs - 1 : -1;
                if (panel == 3 && mem_sel >= (int)mm->n_users)
                    mem_sel = mm->n_users ? (int)mm->n_users - 1 : 0;
            }
            else if (panel == 1) {                                          /* channels */
                ocui_sb_row rows[256];
                int nrows = ocui_sidebar_build(mm, &g_sb, rows, 256);
                int cur = sidebar_cursor(rows, nrows, focus);
                if (up && cur > 0) sidebar_select(rows, cur - 1, &focus);
                else if (down && cur + 1 < nrows) sidebar_select(rows, cur + 1, &focus);
                else if (ev.key == TK_KEY_ARROW_LEFT) {                      /* collapse / go to header */
                    int g = g_sb_hdr >= 0 ? g_sb_hdr : cur < nrows ? rows[cur].group : -1;
                    if (g >= 0) { oca_sb_set_collapsed(&g_sb, g, 1); g_sb_hdr = g; sidebar_opts_save(cl); }
                }
                else if (ev.key == TK_KEY_ARROW_RIGHT) {                     /* expand a folded group */
                    if (g_sb_hdr >= 0 && oca_sb_collapsed_of(&g_sb, g_sb_hdr)) { oca_sb_set_collapsed(&g_sb, g_sb_hdr, 0); sidebar_opts_save(cl); }
                }
                else if (ev.ch == 's' || ev.ch == 'f') {
                    /* Sort / filter the section under the cursor — the TUI's
                     * equivalent of the GUI's per-section kebab menu. Cycles, so
                     * one key covers all three modes without a submenu. */
                    int g = g_sb_hdr >= 0 ? g_sb_hdr : cur < nrows ? rows[cur].group : -1;
                    if (g >= 0) {
                        if (ev.ch == 's') oca_sb_set_sort(&g_sb, g, (uint8_t)((oca_sb_sort_of(&g_sb, g) + 1) % 3));
                        else              oca_sb_set_filter(&g_sb, g, (uint8_t)((oca_sb_filter_of(&g_sb, g) + 1) % 3));
                        sidebar_opts_save(cl);
                    }
                }
                else if (ev.ch == 'n') { prompt_kind = PROMPT_NEWCHAN; prompt_title = "New channel"; tk_input_init(&prompt_input, 0, "name"); }
                else if (ev.key == TK_KEY_ENTER) {
                    if (g_sb_hdr >= 0) {                                      /* toggle the group's fold */
                        oca_sb_set_collapsed(&g_sb, g_sb_hdr, (uint8_t)!oca_sb_collapsed_of(&g_sb, g_sb_hdr));
                        sidebar_opts_save(cl);
                    } else if (focus < mm->n_channels) {                     /* channel action menu */
                        const oca_channel *mc = &mm->channels[focus];
                        g_menu_is_dm = mc->kind == OCW_CHANNEL_KIND_DM;
                        g_menu_dm = mc->kind == OCW_CHANNEL_KIND_DM ? mc : NULL;
                        g_menu_me = mm->user_id;
                        g_menu_room = oca_model_dm_room(mm, mc);
                        menu_build_channel(mc->joined, oca_model_summarize_available(mm), mc->e2e, e2e_state(mm, mc),
                                           mc->follow_threads,
                                           mm->thread_open && mm->thread_channel == mc->channel_id);
                        if (mc->kind != OCW_CHANNEL_KIND_DM && g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
                            g_menu[g_nmenu++] = (menuitem){ "Colour", ACT_COLOR };
                        if (mc->joined && g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
                            g_menu[g_nmenu++] = mc->muted ? (menuitem){ "Unmute", ACT_UNMUTE }
                                                          : (menuitem){ "Mute...", ACT_MUTE };
                        /* A DM with an app's bot: its Home tab (APPS.md §7.2). */
                        if (mc->kind == OCW_CHANNEL_KIND_DM && !mc->n_peers && mc->peer_id && oca_model_user_is_bot(mm, mc->peer_id) &&
                            g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
                            g_menu[g_nmenu++] = (menuitem){ "App Home", ACT_APP_HOME };
                        act_cid = mm->channels[focus].channel_id; act_uid = 0; act_mid = 0; act_title = "Channel";
                        action_open = 1; tk_list_reset_filter(&action_menu);
                    }
                }
            }
            else if (panel == 3) {                                          /* members */
                /* In the panel's order: the people, then the agents. */
                size_t *ord = malloc((mm->n_users ? mm->n_users : 1) * sizeof *ord), np = 0;
                int nshown = ord ? (int)mem_order(mm, ord, mm->n_users, &np) : 0;
                if (up && mem_sel > 0) mem_sel--;
                else if (down && mem_sel + 1 < nshown) mem_sel++;
                else if (ev.ch == 'n') { dmp_open(&dmpick, mm); dmpick_open = 1; }
                else if (ev.key == TK_KEY_ENTER && mem_sel < nshown) {
                    /* discoverable member action menu (Message / role / remove);
                     * an agent's is its administration (docs/details/MCP.md §6) */
                    const oca_member *mu = &mm->users[ord[mem_sel]];
                    uint64_t uid = mu->user_id;
                    if (mu->agent) {
                        const oca_channel *fc = focus < mm->n_channels ? &mm->channels[focus] : NULL;
                        g_agt_chan = fc && fc->kind != OCW_CHANNEL_KIND_DM && !fc->n_peers && fc->joined ? fc->channel_id : 0;
                        menu_build_agent(mm, uid, g_agt_chan);
                        act_title = g_agt_title;
                    } else {
                        menu_build_member(uid == mm->user_id, oca_model_is_blocked(mm, uid));
                        act_title = "Member";
                    }
                    act_uid = uid; act_cid = 0; act_mid = 0;
                    action_open = 1; tk_list_reset_filter(&action_menu);
                }
                free(ord);
            }
            else if (panel == 2 && ch) {                                    /* messages */
                int n = (int)ch->n_msgs;
                if (up)        { if (msg_sel > 0) msg_sel--; }
                else if (down) { if (msg_sel + 1 < n) msg_sel++; }
                else if (msg_sel >= 0 && msg_sel < n) {
                    const oca_msg *sel = &ch->msgs[msg_sel];
                    uint64_t mid = sel->message_id;
                    g_closed_note[0] = '\0';     /* said once, for the key that met it */
                    /* An encrypted DM that has ended, or is not on this device,
                     * stands as it is: no reply, reaction, edit or delete. */
                    const oca_pdm_view *lv = ch->e2e ? oca_model_pdm((oca_model *)mm, cid) : NULL;
                    int locked = ch->e2e && (!lv || lv->state == OCA_PDM_EV_ENDED);
                    int own = (sel->author_id == mm->user_id) && !sel->deleted && !locked;
                    /* The workspace's windows (REQ-051/052): past them the
                     * daemon refuses an author's own edit or delete. */
                    uint64_t now = ocs_clock_wall_ms();
                    int may_edit = own && !sel->todo && oca_model_may_change_own(mm, sel->server_time, 1, now);   /* a list is not edited */
                    int may_del = own && oca_model_may_change_own(mm, sel->server_time, 0, now);
                    int has_attach = 0;
                    for (uint8_t ak = 0; ak < sel->n_attach; ak++)
                        if (!sel->attach[ak].reclaimed) { has_attach = 1; break; }
                    if (ev.key == TK_KEY_ENTER) {   /* open the discoverable action menu */
                        /* Block the author: someone else, never the workspace itself. */
                        int blk = 0;
                        if (sel->author_id && sel->author_id != mm->user_id &&
                            !oca_model_is_workspace_sender(mm, sel->author_id))
                            blk = oca_model_is_blocked(mm, sel->author_id) ? 2 : 1;
                        g_menu_can_export = 0;
                        if (oca_model_export_available(mm))
                            for (uint8_t ak = 0; ak < sel->n_attach; ak++)
                                if (sel->attach[ak].media_kind == OCW_MEDIA_VIDEO_MESSAGE && !sel->attach[ak].reclaimed)
                                    g_menu_can_export = 1;
                        menu_build_msg(own, may_edit, may_del, sel->deleted || locked, has_attach && !ch->e2e, sel->poll,   /* no files in an encrypted DM */
                                       has_spoilers(sel->body) ? 1 + spoilers_shown(mid) : 0, sel->collapsed, blk,
                                       sel->saved && sel->remind_at);
                        /* The body as stored, unrendered: anyone's message, not
                         * a deleted one. */
                        if (!sel->deleted && g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
                            g_menu[g_nmenu++] = (menuitem){ "View source", ACT_SOURCE };
                        if (sel->edited && !sel->deleted && g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
                            g_menu[g_nmenu++] = (menuitem){ "Earlier versions", ACT_VERSIONS };
                        /* Move (REQ-053): one's own, or anything for an admin or
                         * owner, out of a channel that is not archived. */
                        uint8_t role = OCW_ROLE_MEMBER;
                        for (size_t u = 0; u < mm->n_users; u++)
                            if (mm->users[u].user_id == mm->user_id) { role = mm->users[u].role; break; }
                        if (!sel->deleted && !ch->e2e && ch->kind != OCW_CHANNEL_KIND_DM && !ch->archived &&
                            (sel->author_id == mm->user_id || role >= OCW_ROLE_ADMIN) &&
                            g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
                            g_menu[g_nmenu++] = (menuitem){ "Move to another channel", ACT_MOVE };
                        /* A to-do list: anyone who reads it marks and adds;
                         * its author renames it. Not in an archived channel. */
                        if (sel->todo && !sel->deleted && !locked && !ch->archived) {
                            if (g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
                                g_menu[g_nmenu++] = (menuitem){ "Mark a task done or not done...", ACT_TODO_MARK };
                            if (sel->todo->total < OCW_TODO_MAX_TASKS && g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
                                g_menu[g_nmenu++] = (menuitem){ "Add a task...", ACT_TODO_ADD };
                            if (sel->todo->author_id == mm->user_id && g_nmenu < (int)(sizeof g_menu / sizeof g_menu[0]))
                                g_menu[g_nmenu++] = (menuitem){ "Rename the list...", ACT_TODO_RENAME };
                        }

                        /* Apps' message shortcuts (APPS.md §6), as told here. */
                        if (!sel->deleted && !locked && !ch->e2e) {
                            if (!(mm->app_cmds_have && mm->app_cmds_channel == cid)) oca_client_app_commands(cl, cid);
                            appsc_items(mm, cid, OCW_APP_RUN_MESSAGE, NULL, OCW_APP_COMMANDS_MAX);
                        }
                        /* Its blocks' buttons, menus and inputs (APPS.md §7.2). */
                        if (!sel->deleted && !locked && !ch->e2e && sel->blocks) bk_message_items(mm, cid, mid);
                        act_cid = cid; act_mid = mid; act_uid = sel->author_id; act_title = "Message";
                        action_open = 1; tk_list_reset_filter(&action_menu);
                    }
                    else if (ev.ch == 't' && !locked)   /* a reply also here opens its own thread */
                        oca_client_open_thread(cl, cid, sel->parent_id ? sel->parent_id : mid);
                    else if (ev.ch == 'D' && sel->todo && !sel->deleted && !locked && !ch->archived) {
                        act_cid = cid; act_mid = mid;   /* mark a task of this list */
                        prompt_kind = PROMPT_TODO_MARK; prompt_title = "Mark task (its number)";
                        tk_input_init(&prompt_input, 0, "number");
                    }
                    else if (ev.ch == 'v' && has_spoilers(sel->body)) spoilers_toggle(mid);
                    else if (ev.ch == 'o' && !sel->deleted) {   /* open its snippet whole (REQ-226) */
                        for (uint8_t ak = 0; ak < sel->n_attach; ak++)
                            if (sel->attach[ak].media_kind == OCW_MEDIA_SNIPPET && !sel->attach[ak].reclaimed) {
                                sv_id = sel->attach[ak].id; sv_top = 0;
                                sv_lang = oct_lex_language(sel->attach[ak].language);
                                snprintf(sv_title, sizeof sv_title, "%s",
                                         sel->attach[ak].title[0] ? sel->attach[ak].title : sel->attach[ak].filename);
                                break;
                            }
                    }
                    else if (ev.ch == 'c' && !sel->deleted) {   /* fold or unfold, on every device */
                        tui_expand(mid, sel->collapsed);
                        oca_client_set_collapsed(cl, mid, !sel->collapsed);
                    }
                    else if (ev.ch == 'z') tui_expand(mid, !tui_expanded(mid));
                    else if (ev.ch == 'm' && !sel->deleted && !locked) {
                        /* Remind me (REQ-283): the choices the menu's "Remind
                         * me..." opens, Clear among them when one is set -- `m`
                         * in the graphical client too. */
                        int reminded = sel->saved && sel->remind_at;
                        menu_build_remind(reminded);
                        act_cid = cid; act_mid = mid; act_uid = sel->author_id;
                        act_title = reminded ? "Reminder" : "Remind me";
                        action_menu.sel = action_menu.top = 0;
                        action_open = 1; tk_list_reset_filter(&action_menu);
                    }
                    else if (ev.ch == 'w') oca_client_list_reactions(cl, cid, mid);
                    else if ((ev.ch == 'x' || ev.ch == 'd') && may_del) oca_client_delete(cl, cid, mid);
                    else if (own && ((ev.ch == 'e' && !may_edit) ||                  /* the window has closed */
                                     ((ev.ch == 'x' || ev.ch == 'd') && !may_del)))
                        closed_note(mm, ev.ch == 'e');
                    else if (ev.ch == 'r' && !sel->deleted && !locked) {   /* open the emoji picker */
                        picker_open = 1; eq[0] = '\0'; eqlen = 0; esel = 0;
                        picker_cid = cid; picker_mid = mid;
                    }
                    else if (ev.ch == 'e' && may_edit) {             /* edit: prefill + drop to composer */
                        editing = mid;
                        snprintf(composer, sizeof composer, "%s", sel->body ? sel->body : "");
                        clen = strlen(composer);
                        panel = 0;
                    }
                }
            }
            continue;
        }

        if (ev.key == TK_KEY_CTRL_Q || ev.key == TK_KEY_CTRL_C) {
            running = 0;
        } else if (ev.key == TK_KEY_ESC && g_bc_ask[0]) {   /* keep editing the broadcast */
            g_bc_ask[0] = '\0'; g_bc_note[0] = '\0';
        } else if (ev.key == TK_KEY_ESC) {    /* composer → navigation mode */
            if (editing) { editing = 0; composer[0] = '\0'; clen = 0; }
            else { panel = 2; if (focus < nch) msg_sel = m->channels[focus].n_msgs ? (int)m->channels[focus].n_msgs - 1 : -1; }
        } else if (ev.key == TK_KEY_ENTER) {
            /* A spoiler opened and never closed would go out readable
             * (MARKDOWN.md §1d): the text stays here, and the note says where. */
            size_t open_at = clen > 0 ? oct_rt_open_spoiler(composer, clen) : (size_t)-1;
            if (open_at != (size_t)-1) {
                size_t chars = 1;
                for (size_t q = 0; q < open_at; q++) if (((unsigned char)composer[q] & 0xC0) != 0x80) chars++;
                snprintf(g_bc_note, sizeof g_bc_note,
                         "The spoiler at character %zu is never closed: add !< where it ends, or write \\>!",
                         chars);
                continue;
            }
            if (editing) {                     /* apply the edit (or cancel if emptied) */
                if (clen > 0 && focus < nch) oca_client_edit(cl, m->channels[focus].channel_id, editing, composer);
                editing = 0; clen = 0; composer[0] = '\0'; scroll = 0;
            } else if (clen > 0 && focus < nch) {
                /* Menu-driven: the composer only SENDS (or replies in a thread) —
                 * it no longer parses slash commands. All actions are reachable
                 * via the pane action menus, the dialogs, and the Ctrl-K launcher. */
                const oca_model *mm = oca_client_model(cl);
                uint64_t cid = mm->channels[focus].channel_id;
                if (mm->search_open || mm->roster_open || mm->reactlist_open || mm->voterlist_open || mm->prefs_open || mm->weblist_open) { /* read-only overlay: ignore */ }
                else if (oca_model_command_match(mm, mm->thread_open ? mm->thread_channel : cid, composer)) {
                    /* An app's command (docs/details/APPS.md §6): run, not sent;
                     * what it answers comes as messages. */
                    oca_client_app_command(cl, mm->thread_open ? mm->thread_channel : cid, mm->thread_open ? mm->thread_parent : 0, composer);
                    g_bc_note[0] = '\0';
                }
                else {
                    /* A broadcast mention under the workspace's rule (REQ-221),
                     * judged as every client's send path judges it
                     * (oca_model_broadcast_check): one that will notify nobody
                     * is said and sent; one that will notify a channel the
                     * workspace calls large asks, and a second Enter on the
                     * same text sends it. */
                    uint64_t bcid = mm->thread_open ? mm->thread_channel : cid;
                    oca_bc_check bv;
                    oca_model_broadcast_check(mm, bcid, composer, &bv);
                    g_bc_note[0] = '\0';
                    /* Whether the channel is large is its member count, which
                     * this client asks for only here: until it has it the
                     * answer is a guess, so it asks and waits for the next Enter. */
                    if (bv.act == OCA_BC_LOAD) {
                        oca_client_list_members(cl, bcid);
                        snprintf(g_bc_note, sizeof g_bc_note, "Checking how many people %s reaches: Enter again to send.", bv.token);
                        continue;
                    }
                    if (bv.act == OCA_BC_CONFIRM && strcmp(g_bc_ask, composer) != 0) {
                        snprintf(g_bc_ask, sizeof g_bc_ask, "%s", composer);
                        snprintf(g_bc_note, sizeof g_bc_note, "%s notifies %s: Enter to send, Esc to keep editing", bv.token, bv.whom);
                        continue;
                    }
                    g_bc_ask[0] = '\0';
                    if (bv.act == OCA_BC_NOTE) snprintf(g_bc_note, sizeof g_bc_note, "%s", bv.note);
                    /* The last emoticon, with no space after it, converts as it goes. */
                    char conv[COMPOSER_CAP * 2];
                    const char *body = composer;
                    if (oca_emoticon_send(emoticons_on(mm), composer, clen, conv, sizeof conv) > 0) body = conv;
                    const oca_channel *sch = oca_model_channel((oca_model *)mm, cid);
                    if (!mm->thread_open && sch && sch->kind == OCW_CHANNEL_KIND_SEARCH) {
                        /* Read-only: it shows what its search finds. The text is kept. */
                        snprintf(g_bc_note, sizeof g_bc_note, "This channel shows what its search finds, so it takes no messages.");
                        continue;
                    }
                    /* Kept to its managers and admins: said, and not sent. */
                    if (!oca_model_may_post(mm, mm->thread_open ? mm->thread_channel : cid)) {
                        snprintf(g_bc_note, sizeof g_bc_note, "Only this channel's managers and admins can post here.");
                        continue;
                    }
                    if (mm->thread_open) oca_client_reply(cl, mm->thread_channel, mm->thread_parent, body,
                                                         g_also_for == mm->thread_parent && g_also_chan);
                    else                 oca_client_send(cl, cid, body);
                    g_also_chan = 0;                                    /* per send (REQ-062) */
                }
                clen = 0; composer[0] = '\0'; scroll = 0;
            }
        } else if (ev.key == TK_KEY_BACKSPACE || ev.key == TK_KEY_BACKSPACE2) {
            backspace_utf8(composer, &clen);
        } else if (ev.key == TK_KEY_TAB) {
            if (clen > 0) {                    /* autocomplete the trailing token */
                ac_cand cands[16]; int rs;
                int n = (int)oca_complete(oca_client_model(cl), composer, cands, 16, &rs, NULL);
                if (n > 0) {
                    const char *repl = cands[((ac_idx % n) + n) % n].repl;
                    char nb[COMPOSER_CAP];
                    int k = snprintf(nb, sizeof nb, "%.*s%s", rs, composer, repl);
                    if (k > 0 && k < (int)sizeof nb) { memcpy(composer, nb, (size_t)k + 1); clen = (size_t)k; }
                    ac_idx++;
                }
            } else {                           /* empty composer: enter navigation mode */
                panel = 2;
                if (focus < nch) msg_sel = m->channels[focus].n_msgs ? (int)m->channels[focus].n_msgs - 1 : -1;
            }
        } else if (ev.key == TK_KEY_ARROW_UP) {
            scroll += 1;
        } else if (ev.key == TK_KEY_ARROW_DOWN) {
            if (scroll > 0) scroll -= 1;
        } else if (ev.key == TK_KEY_PGUP) {
            scroll += (tk_term_height() - 3) / 2;
        } else if (ev.key == TK_KEY_PGDN) {
            scroll -= (tk_term_height() - 3) / 2;
            if (scroll < 0) scroll = 0;
        } else if (ev.key == TK_KEY_CTRL_T && oca_client_model(cl)->thread_open) {
            /* Also send this reply to the channel (REQ-062), this thread's. */
            const oca_model *tm = oca_client_model(cl);
            if (g_also_for != tm->thread_parent) { g_also_chan = 0; g_also_for = tm->thread_parent; }
            g_also_chan = !g_also_chan;
        } else if (ev.ch == '?' && clen == 0) {
            help_open = 1;                     /* ? on an empty composer opens help */
        } else if (ev.ch == ':' && clen == 0) {   /* : opens the action launcher */
            const oca_model *mm = oca_client_model(cl);
            act_cid = focus < mm->n_channels ? mm->channels[focus].channel_id : 0;
            if (act_cid && !(mm->app_cmds_have && mm->app_cmds_channel == act_cid)) oca_client_app_commands(cl, act_cid);
            tk_palette_set(&launcher, g_launcher_now, launcher_build(mm, act_cid));
            launcher_open = 1;
        } else if (ev.ch != 0) {
            /* A space after a typed emoticon turns it into its emoji, when the
             * person has that on (emoticon.h); the composer types at its end. */
            if (ev.ch == ' ') {
                size_t st = 0;
                const char *emoji = oca_emoticon_typed(emoticons_on(oca_client_model(cl)), composer, clen, clen, &st);
                size_t el = emoji ? strlen(emoji) : 0;
                if (emoji && st + el + 1 < sizeof composer) {
                    memcpy(composer + st, emoji, el);
                    clen = st + el;
                    composer[clen] = '\0';
                }
            }
            /* A typed codepoint: append its UTF-8 encoding to the composer. */
            utf8proc_uint8_t enc[4];
            utf8proc_ssize_t k = utf8proc_encode_char((utf8proc_int32_t)ev.ch, enc);
            if (k > 0 && clen + (size_t)k + 1 < sizeof composer) {
                memcpy(composer + clen, enc, (size_t)k);
                clen += (size_t)k;
                composer[clen] = '\0';
            }
            /* Signal typing while composing a message (not a /command), throttled. */
            time_t now = ocs_clock_wall_s();
            if (focus < nch && composer[0] != '/' && now - last_typing >= 3) {
                const oca_model *tm = oca_client_model(cl);
                if (tm->thread_open) oca_client_typing(cl, tm->thread_channel, tm->thread_parent);
                else                 oca_client_typing(cl, tm->channels[focus].channel_id, 0);
                last_typing = now;
            }
        }
    }

    tk_term_shutdown();
    tk_list_free(&action_menu);
    tk_palette_free(&launcher);
    tk_palette_free(&dmpick);
    for (int i = 0; i < g_nws; i++) { dictate_let_go(g_ws[i].cl); call_let_go(g_ws[i].cl); oca_client_stop(g_ws[i].cl); }
    g_nws = 0;
    ocp_secret_free(secret);
    return 0;
}
