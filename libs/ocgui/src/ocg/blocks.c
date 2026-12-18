/* Block Kit in the graphical client: see blocks.h. */
#include "ocg/blocks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocg/theme.h"
#include "ocg/ui.h"

#define BK_LINE_H   OCG_UIS(19.0f)   /* a line of a card */
#define BK_GAP      OCG_UIS(8.0f)    /* between blocks */
#define BK_CTL_H    OCG_UIS(28.0f)   /* a button, a select, a picker, a one-line input */
#define BK_AREA_H   OCG_UIS(72.0f)   /* a multi-line input */
#define BK_PAD      OCG_UIS(12.0f)   /* inside a control, either side of its words */
#define BK_ROW_H    OCG_UIS(24.0f)   /* a checkbox's or a radio button's row */
#define BK_MARK     OCG_UIS(14.0f)
#define BK_IMG_H    OCG_UIS(120.0f)  /* an image block's card */
#define BK_THUMB    OCG_UIS(48.0f)   /* an image accessory */
#define BK_SEL_MIN  OCG_UIS(160.0f)
#define BK_SEL_MAX  OCG_UIS(320.0f)

/* ---- the parsed blocks, kept while their text is the same ------------------- */

enum { DOC_CACHE = 48 };
typedef struct { uint64_t owner, sig; oct_bk_doc d; int ok; unsigned stamp; } doc_ent;
static doc_ent g_docs[DOC_CACHE];
static unsigned g_doc_stamp;

static uint64_t sig_of(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) h = (h ^ *p) * 1099511628211ull;
    return h;
}

const oct_bk_doc *ocg_blocks_doc(uint64_t owner, const char *json) {
    if (!json || !json[0]) return NULL;
    uint64_t sig = sig_of(json);
    doc_ent *old = &g_docs[0];
    for (int i = 0; i < DOC_CACHE; i++) {
        doc_ent *e = &g_docs[i];
        if (e->stamp && e->owner == owner && e->sig == sig) { e->stamp = ++g_doc_stamp; return e->ok ? &e->d : NULL; }
        if (e->stamp < old->stamp) old = e;
    }
    if (old->stamp && old->ok) oct_blocks_free(&old->d);
    memset(old, 0, sizeof *old);
    char err[160];
    old->owner = owner; old->sig = sig; old->stamp = ++g_doc_stamp;
    old->ok = oct_blocks_parse(json, strlen(json), OCT_BK_SURFACE_MESSAGE, 0, &old->d, err, sizeof err) == 0;
    return old->ok ? &old->d : NULL;
}

int ocg_blocks_drawable(uint64_t owner, const char *json) {
    const oct_bk_doc *d = ocg_blocks_doc(owner, json);
    return d && d->n > 0;
}

/* ---- the person's values ------------------------------------------------------ */

enum { VALUES = 128 };
typedef struct { uint64_t owner; size_t block; int el; char *v; } val_ent;
static val_ent g_vals[VALUES];
static unsigned g_val_next;

const char *ocg_blocks_value(uint64_t owner, size_t block, int el) {
    for (int i = 0; i < VALUES; i++)
        if (g_vals[i].v && g_vals[i].owner == owner && g_vals[i].block == block && g_vals[i].el == el) return g_vals[i].v;
    return NULL;
}

void ocg_blocks_value_set(uint64_t owner, size_t block, int el, const char *value) {
    val_ent *slot = NULL;
    for (int i = 0; i < VALUES && !slot; i++)
        if (g_vals[i].v && g_vals[i].owner == owner && g_vals[i].block == block && g_vals[i].el == el) slot = &g_vals[i];
    for (int i = 0; i < VALUES && !slot; i++)
        if (!g_vals[i].v) slot = &g_vals[i];
    if (!slot) slot = &g_vals[g_val_next++ % VALUES];   /* the oldest place, reused */
    free(slot->v);
    slot->owner = owner; slot->block = block; slot->el = el;
    slot->v = strdup(value ? value : "");
}

void ocg_blocks_values_drop(uint64_t owner) {
    for (int i = 0; i < VALUES; i++)
        if (g_vals[i].v && g_vals[i].owner == owner) { free(g_vals[i].v); g_vals[i].v = NULL; }
}

const oct_bk_el *ocg_blocks_el(const oct_bk_doc *d, size_t block, int el) {
    if (!d || block >= d->n) return NULL;
    const oct_bk_block *b = &d->b[block];
    if (el < 0) return b->accessory;
    return (size_t)el < b->n_els ? &b->els[el] : NULL;
}

/* Whether `v` (values one a line) holds `want`. */
static int has_line(const char *v, const char *want) {
    if (!v || !want) return 0;
    size_t n = strlen(want);
    for (const char *p = v; *p; ) {
        const char *e = strchr(p, '\n');
        size_t k = e ? (size_t)(e - p) : strlen(p);
        if (k == n && !memcmp(p, want, n)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

/* Whether option `o` of `e` is chosen: by the person's value, else its initial ones. */
static int opt_chosen(const oct_bk_el *e, const char *value, const oct_bk_option *o) {
    if (value) return has_line(value, o->value);
    for (size_t i = 0; i < e->n_initial; i++)
        if (o->value && !strcmp(e->initial[i], o->value)) return 1;
    return 0;
}

void ocg_blocks_shown(const oct_bk_el *e, const char *value, char *out, size_t cap) {
    size_t n = 0;
    out[0] = '\0';
    if (!e) return;
    if (e->n_opts) {
        for (size_t i = 0; i < e->n_opts; i++) {
            if (!opt_chosen(e, value, &e->opts[i])) continue;
            int w = snprintf(out + n, cap - n, "%s%s", n ? ", " : "", e->opts[i].text ? e->opts[i].text : "");
            if (w < 0 || (size_t)w >= cap - n) { n = cap - 1; break; }
            n += (size_t)w;
        }
        return;
    }
    if (e->type == OCT_EL_DATETIMEPICKER) {   /* Unix seconds, in words */
        const char *v = value ? value : e->n_initial ? e->initial[0] : NULL;
        if (v && v[0]) oct_blocks_datetime_text(v, out, cap);
        return;
    }
    if (value) {   /* ids, a date, a time, text: as given, one a line made ", " */
        for (const char *p = value; *p && n + 3 < cap; p++) {
            if (*p == '\n') { out[n++] = ','; out[n++] = ' '; }
            else out[n++] = *p;
        }
        out[n] = '\0';
        return;
    }
    for (size_t i = 0; i < e->n_initial && n + 3 < cap; i++) {
        int w = snprintf(out + n, cap - n, "%s%s", i ? ", " : "", e->initial[i]);
        if (w < 0 || (size_t)w >= cap - n) { n = cap - 1; break; }
        n += (size_t)w;
    }
}

/* ---- hits ----------------------------------------------------------------------- */

enum { HITS = 256 };
static ocg_bk_hit g_hits[HITS];
static int g_n_hits;

void ocg_blocks_hits_reset(void) { g_n_hits = 0; }
int  ocg_blocks_n_hits(void) { return g_n_hits; }
const ocg_bk_hit *ocg_blocks_hits(void) { return g_hits; }

const ocg_bk_hit *ocg_blocks_hit_at(float x, float y) {
    for (int i = g_n_hits - 1; i >= 0; i--)
        if (x >= g_hits[i].r.left && x < g_hits[i].r.right && y >= g_hits[i].r.top && y < g_hits[i].r.bottom) return &g_hits[i];
    return NULL;
}

/* A control drawn: a hit, and a control in the accessibility tree named for
 * what it is and what pressing it does. */
static void hit(uint64_t owner, size_t block, int el, int opt, ocg_rectf r, const char *name) {
    char aid[64];
    if (opt >= 0) snprintf(aid, sizeof aid, "blocks.%llu.%zu.%d.%d", (unsigned long long)owner, block, el, opt);
    else snprintf(aid, sizeof aid, "blocks.%llu.%zu.%d", (unsigned long long)owner, block, el);
    ocg_draw_control(aid, name, r);
    if (g_n_hits >= HITS) return;
    g_hits[g_n_hits].r = r; g_hits[g_n_hits].owner = owner;
    g_hits[g_n_hits].block = (uint16_t)block; g_hits[g_n_hits].el = (int16_t)el; g_hits[g_n_hits].opt = (int16_t)opt;
    g_n_hits++;
}

/* ---- text ----------------------------------------------------------------------- */

/* A synthetic message id for one text of one block: its own place in the
 * transcript's layout cache, which no message has. */
static uint64_t text_key(uint64_t owner, size_t block, int part) {
    uint64_t h = (owner * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)block << 20) ^ (uint64_t)(unsigned)(part + 7);
    return h | 0xF000000000000000ull;
}

static ocg_blocks_rich_fn g_rich;

void ocg_blocks_set_rich(ocg_blocks_rich_fn fn) { g_rich = fn; }

/* Words in the message format (mrkdwn made so), wrapped to w: through the
 * transcript's renderer when it is there, else as plain words. Height. */
static float rich(ocg_gfx *rt, uint64_t key, const char *md, float x, float y, float w) {
    if (!md || !md[0]) return 0.0f;
    if (g_rich) return g_rich(rt, key, md, x, y, w);
    float h = ocg_draw_text_height(md, ocg_draw_body(), w);
    if (rt) ocg_draw_text(rt, md, ocg_draw_body(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_TEXT);
    return h;
}

/* A text object: mrkdwn through the renderer, plain text wrapped as it is. */
static float text_obj(ocg_gfx *rt, uint64_t key, const char *s, int mrkdwn, float x, float y, float w) {
    if (!s || !s[0]) return 0.0f;
    if (mrkdwn) {
        char *md = oct_blocks_mrkdwn(s);
        float h = rich(rt, key, md ? md : s, x, y, w);
        free(md);
        return h;
    }
    float h = ocg_draw_text_height(s, ocg_draw_body(), w);
    if (rt) ocg_draw_text(rt, s, ocg_draw_body(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_TEXT);
    return h;
}

/* ---- elements ------------------------------------------------------------------- */

static const char *el_caret(const oct_bk_el *e) {
    switch (e->type) {
    case OCT_EL_DATEPICKER: case OCT_EL_DATETIMEPICKER: return "\xF0\x9F\x93\x85";   /* a calendar */
    case OCT_EL_TIMEPICKER: return "\xF0\x9F\x95\x92";                                /* a clock */
    default: return "\xE2\x96\xBE";                                                   /* a small down-pointing triangle */
    }
}

/* mrkdwn as plain words: links by their labels, and *, _ and ~ taken out
 * where they open or close emphasis (beside a letter on one side, a space or
 * the end on the other). Heap, or NULL. */
static char *context_words(const char *s) {
    char *md = oct_blocks_mrkdwn(s);
    if (!md) return NULL;
    size_t n = 0, len = strlen(md);
    for (size_t i = 0; i < len; i++) {
        char c = md[i];
        if (c == '*' || c == '_' || c == '~') {
            char prev = i ? md[i - 1] : ' ', next = md[i + 1];
            int edge_before = prev == ' ' || prev == '\n' || prev == '(' || i == 0;
            int edge_after = next == ' ' || next == '\n' || next == '\0' || next == '.' || next == ',' || next == ')' || next == ':';
            if ((edge_before && next && next != ' ') || (edge_after && prev != ' ')) continue;
        }
        if (c == '[') {   /* a labelled link: its label */
            const char *close = strstr(md + i, "](");
            const char *end = close ? strchr(close, ')') : NULL;
            if (close && end) {
                size_t k = (size_t)(close - (md + i)) - 1;
                memmove(md + n, md + i + 1, k);
                n += k;
                i = (size_t)(end - md);
                continue;
            }
        }
        md[n++] = c;
    }
    md[n] = '\0';
    return md;
}

/* How wide an element wants to be in a row, at most w. */
static float el_width(const oct_bk_el *e, const char *value, float w) {
    char shown[256];
    float tw;
    switch (e->type) {
    case OCT_EL_BUTTON:
        tw = ocg_draw_text_width(e->text ? e->text : "", ocg_draw_ui_b()) + 2 * BK_PAD;
        return tw < w ? tw : w;
    case OCT_EL_OVERFLOW:
        return BK_CTL_H;
    case OCT_EL_IMAGE:
        return OCG_UIS(20.0f);
    case OCT_EL_TEXT: {
        char *t = e->mrkdwn ? context_words(e->text) : NULL;
        tw = ocg_draw_text_width(t ? t : e->text ? e->text : "", ocg_draw_meta());
        free(t);
        return tw < w ? tw : w;
    }
    case OCT_EL_CHECKBOXES: case OCT_EL_RADIO_BUTTONS:
    case OCT_EL_PLAIN_TEXT_INPUT: case OCT_EL_EMAIL_INPUT: case OCT_EL_URL_INPUT: case OCT_EL_NUMBER_INPUT:
    case OCT_EL_FILE_INPUT:
        return w;
    default:
        ocg_blocks_shown(e, value, shown, sizeof shown);
        tw = ocg_draw_text_width(shown[0] ? shown : (e->text ? e->text : "Select"), ocg_draw_ui()) + 2 * BK_PAD + OCG_UIS(20.0f);
        if (tw < BK_SEL_MIN) tw = BK_SEL_MIN;
        if (tw > BK_SEL_MAX) tw = BK_SEL_MAX;
        return tw < w ? tw : w;
    }
}

/* One element, its top left at x,y, `w` wide (a row's share, or the whole
 * width for an input's). Returns its height. */
static float el_layout(ocg_gfx *rt, uint64_t owner, size_t block, int el, const oct_bk_el *e, float x, float y, float w) {
    const char *value = ocg_blocks_value(owner, block, el);
    char shown[512], name[320];
    switch (e->type) {
    case OCT_EL_TEXT: {
        /* A context's words, small: mrkdwn's marks taken out, as the small
         * type has no emphasis to show them with. */
        char *t = e->mrkdwn ? context_words(e->text) : NULL;
        const char *s = t ? t : e->text ? e->text : "";
        float h = ocg_draw_text_height(s, ocg_draw_meta(), w);
        if (rt) ocg_draw_text(rt, s, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_MUTED);
        free(t);
        return h;
    }
    case OCT_EL_IMAGE: {
        /* An app's picture is not fetched from its address by the client: a
         * framed place with its description stands for it. */
        float s = w < BK_THUMB ? w : BK_THUMB;
        if (el >= 0) s = OCG_UIS(20.0f);   /* in a context: a small one */
        if (rt) {
            ocg_rectf r = ocg_draw_rf(x, y, x + s, y + s);
            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_drawn_add(e->alt ? e->alt : "image", r);
        }
        return s;
    }
    case OCT_EL_BUTTON: {
        ocg_rectf r = ocg_draw_rf(x, y, x + w, y + BK_CTL_H);
        if (rt) {
            uint32_t fill = e->style == OCT_EL_STYLE_PRIMARY ? OCG_COL_ACCENT : OCG_COL_BASE;
            uint32_t ink  = e->style == OCT_EL_STYLE_PRIMARY ? OCG_COL_ON_ACCENT : e->style == OCT_EL_STYLE_DANGER ? OCG_COL_DANGER : OCG_COL_TEXT;
            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, fill);
            ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, e->style == OCT_EL_STYLE_DANGER ? OCG_COL_DANGER :
                                  e->style == OCT_EL_STYLE_PRIMARY ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
            ocg_draw_text(rt, e->text ? e->text : "", ocg_draw_ui_b(), ocg_draw_rf(r.left + BK_PAD, r.top, r.right - BK_PAD, r.bottom), ink);
            snprintf(name, sizeof name, "%s%s", e->text ? e->text : "", e->url ? " (opens a link)" : "");
            hit(owner, block, el, -1, r, name);
        }
        return BK_CTL_H;
    }
    case OCT_EL_OVERFLOW: {
        ocg_rectf r = ocg_draw_rf(x, y, x + BK_CTL_H, y + BK_CTL_H);
        if (rt) {
            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_BASE);
            ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_text(rt, "\xE2\x8B\xAF", ocg_draw_ui_b(), ocg_draw_rf(r.left + OCG_UIS(7.0f), r.top, r.right, r.bottom), OCG_COL_TEXT);
            hit(owner, block, el, -1, r, "More options");
        }
        return BK_CTL_H;
    }
    case OCT_EL_CHECKBOXES: case OCT_EL_RADIO_BUTTONS: {
        int boxes = e->type == OCT_EL_CHECKBOXES;
        float ly = y;
        for (size_t i = 0; i < e->n_opts; i++) {
            const oct_bk_option *o = &e->opts[i];
            float lh = BK_ROW_H;
            float dh = o->description ? ocg_draw_text_height(o->description, ocg_draw_meta(), w - BK_MARK - OCG_UIS(8.0f)) : 0.0f;
            if (rt) {
                int on = opt_chosen(e, value, o);
                ocg_rectf mr = ocg_draw_rf(x, ly + (lh - BK_MARK) / 2, x + BK_MARK, ly + (lh + BK_MARK) / 2);
                float rad = boxes ? OCG_UIS(3.0f) : BK_MARK / 2;
                if (on) ocg_draw_fill_round(rt, mr, rad, OCG_COL_ACCENT);
                ocg_draw_stroke_round(rt, mr, rad, on ? OCG_COL_ACCENT : OCG_COL_MUTED, 1.0f);
                ocg_draw_text(rt, o->text ? o->text : "", ocg_draw_ui(), ocg_draw_rf(x + BK_MARK + OCG_UIS(8.0f), ly, x + w, ly + lh), OCG_COL_TEXT);
                if (dh > 0)
                    ocg_draw_text(rt, o->description, ocg_draw_meta(), ocg_draw_rf(x + BK_MARK + OCG_UIS(8.0f), ly + lh, x + w, ly + lh + dh), OCG_COL_MUTED);
                snprintf(name, sizeof name, "%s, %s", o->text ? o->text : "", on ? (boxes ? "checked" : "chosen") : (boxes ? "not checked" : "not chosen"));
                hit(owner, block, el, (int)i, ocg_draw_rf(x, ly, x + w, ly + lh + dh), name);
            }
            ly += lh + dh;
        }
        return ly - y;
    }
    case OCT_EL_PLAIN_TEXT_INPUT: case OCT_EL_EMAIL_INPUT: case OCT_EL_URL_INPUT: case OCT_EL_NUMBER_INPUT: {
        float h = e->multiline ? BK_AREA_H : BK_CTL_H;
        if (rt) {
            ocg_rectf r = ocg_draw_rf(x, y, x + w, y + h);
            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            const char *v = value ? value : e->n_initial ? e->initial[0] : NULL;
            ocg_rectf tr = ocg_draw_rf(r.left + BK_PAD / 1.5f, r.top + (e->multiline ? OCG_UIS(5.0f) : 0), r.right - BK_PAD / 1.5f,
                                       e->multiline ? r.bottom - OCG_UIS(5.0f) : r.bottom);
            if (v && v[0]) ocg_draw_text(rt, v, e->multiline ? ocg_draw_body() : ocg_draw_ui(), tr, OCG_COL_TEXT);
            else if (e->text) ocg_draw_text(rt, e->text, e->multiline ? ocg_draw_body() : ocg_draw_ui(), tr, OCG_COL_FAINT);
            snprintf(name, sizeof name, "%s", e->text ? e->text : "Text");
            hit(owner, block, el, -1, r, name);
        }
        return h;
    }
    case OCT_EL_FILE_INPUT: {
        if (rt) {
            ocg_rectf r = ocg_draw_rf(x, y, x + w, y + BK_CTL_H * 1.5f);
            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            const char *t = value && value[0] ? value : "Choose a file";
            ocg_draw_text(rt, t, ocg_draw_ui(), ocg_draw_rf(r.left + BK_PAD, r.top, r.right - BK_PAD, r.bottom),
                          value && value[0] ? OCG_COL_TEXT : OCG_COL_ACCENT);
            hit(owner, block, el, -1, r, "Choose a file");
        }
        return BK_CTL_H * 1.5f;
    }
    default: {   /* the selects and the pickers: a field that opens its choices */
        if (rt) {
            ocg_rectf r = ocg_draw_rf(x, y, x + w, y + BK_CTL_H);
            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_BASE);
            ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_blocks_shown(e, value, shown, sizeof shown);
            const char *ph = e->text ? e->text : e->type == OCT_EL_DATEPICKER ? "Pick a date" : e->type == OCT_EL_TIMEPICKER ? "Pick a time"
                           : e->type == OCT_EL_DATETIMEPICKER ? "Pick a date and time" : "Select";
            float cw = ocg_draw_text_width(el_caret(e), ocg_draw_ui());
            ocg_draw_text(rt, shown[0] ? shown : ph, ocg_draw_ui(), ocg_draw_rf(r.left + BK_PAD, r.top, r.right - cw - BK_PAD, r.bottom),
                          shown[0] ? OCG_COL_TEXT : OCG_COL_FAINT);
            ocg_draw_text(rt, el_caret(e), ocg_draw_ui(), ocg_draw_rf(r.right - cw - BK_PAD / 1.5f, r.top, r.right, r.bottom), OCG_COL_MUTED);
            snprintf(name, sizeof name, "%s%s%s", ph, shown[0] ? ": " : "", shown);
            hit(owner, block, el, -1, r, name);
        }
        return BK_CTL_H;
    }
    }
}

/* Elements in a row, wrapped onto more when they do not fit. Height. */
static float el_row(ocg_gfx *rt, uint64_t owner, size_t block, const oct_bk_block *b, float x, float y, float w, float gap) {
    float cx = x, rowh = 0, top = y;
    for (size_t i = 0; i < b->n_els; i++) {
        const oct_bk_el *e = &b->els[i];
        float ew = el_width(e, ocg_blocks_value(owner, block, (int)i), w);
        if (cx > x && cx + ew > x + w) { y += rowh + gap; cx = x; rowh = 0; }
        float h = el_layout(rt, owner, block, (int)i, e, cx, y, ew);
        if (h > rowh) rowh = h;
        cx += ew + gap;
    }
    return y + rowh - top;
}

/* A card that stands for what the client does not fetch: a picture, a video,
 * a file -- its words in a frame. */
static float card(ocg_gfx *rt, const char *line1, const char *line2, float x, float y, float w, float h) {
    if (rt) {
        ocg_rectf r = ocg_draw_rf(x, y, x + w, y + h);
        ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        float ty = r.top + (h - BK_LINE_H * (line2 ? 2 : 1)) / 2;
        if (line1) ocg_draw_text(rt, line1, ocg_draw_ui(), ocg_draw_rf(r.left + BK_PAD, ty, r.right - BK_PAD, ty + BK_LINE_H), OCG_COL_TEXT);
        if (line2) ocg_draw_text(rt, line2, ocg_draw_meta(), ocg_draw_rf(r.left + BK_PAD, ty + BK_LINE_H, r.right - BK_PAD, ty + 2 * BK_LINE_H), OCG_COL_MUTED);
    }
    return h;
}

/* A table's rows in the message format's own table, which the renderer draws as a grid. */
static char *table_md(const oct_bk_block *b) {
    size_t cap = 64;
    for (size_t r = 0; r < b->rows; r++)
        for (size_t c = 0; c < b->cols; c++) cap += (b->cells[r][c] ? strlen(b->cells[r][c]) * 2 : 0) + 4;
    cap += b->cols * 6;
    char *o = malloc(cap);
    if (!o) return NULL;
    size_t n = 0;
    for (size_t r = 0; r < b->rows; r++) {
        o[n++] = '|';
        for (size_t c = 0; c < b->cols; c++) {
            o[n++] = ' ';
            for (const char *p = b->cells[r][c] ? b->cells[r][c] : ""; *p; p++) {
                if (*p == '|') o[n++] = '\\';
                o[n++] = *p == '\n' ? ' ' : *p;
            }
            o[n++] = ' '; o[n++] = '|';
        }
        o[n++] = '\n';
        if (r == 0) {
            o[n++] = '|';
            for (size_t c = 0; c < b->cols; c++) { memcpy(o + n, "---|", 4); n += 4; }
            o[n++] = '\n';
        }
    }
    o[n] = '\0';
    return o;
}

static int field_md(const oct_bk_block *b, size_t i) { return i < 32 && (b->fields_mrkdwn >> i) & 1u; }

static float block_layout(ocg_gfx *rt, uint64_t owner, size_t bi, const oct_bk_block *b, float x, float y, float w) {
    switch (b->type) {
    case OCT_BK_HEADER: {
        float h = ocg_draw_text_height(b->text ? b->text : "", ocg_draw_title(), w);
        if (rt) ocg_draw_text(rt, b->text ? b->text : "", ocg_draw_title(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_TEXT);
        return h;
    }
    case OCT_BK_DIVIDER:
        if (rt) ocg_draw_fill(rt, ocg_draw_rf(x, y + OCG_UIS(4.0f), x + w, y + OCG_UIS(4.0f) + 1.0f), OCG_COL_BORDER);
        return OCG_UIS(9.0f);
    case OCT_BK_SECTION: {
        /* Its words on the left, its accessory on the right of them; the
         * fields under, two to a row. */
        float aw = 0, ah = 0;
        if (b->accessory) {
            const oct_bk_el *a = b->accessory;
            aw = a->type == OCT_EL_CHECKBOXES || a->type == OCT_EL_RADIO_BUTTONS ? w * 0.4f
               : a->type == OCT_EL_IMAGE ? BK_THUMB : el_width(a, ocg_blocks_value(owner, bi, -1), w * 0.4f);
        }
        float tw = aw > 0 ? w - aw - BK_GAP : w;
        float th = text_obj(rt, text_key(owner, bi, -1), b->text, b->mrkdwn, x, y, tw);
        if (b->accessory) ah = el_layout(rt, owner, bi, -1, b->accessory, x + w - aw, y, aw);
        float h = th > ah ? th : ah;
        if (b->n_fields) {
            float fy = y + h + (h > 0 ? BK_GAP / 2 : 0), colw = (w - BK_GAP) / 2;
            for (size_t i = 0; i < b->n_fields; i += 2) {
                float h0 = text_obj(rt, text_key(owner, bi, (int)i), b->fields[i], field_md(b, i), x, fy, colw);
                float h1 = i + 1 < b->n_fields ? text_obj(rt, text_key(owner, bi, (int)i + 1), b->fields[i + 1], field_md(b, i + 1), x + colw + BK_GAP, fy, colw) : 0;
                fy += (h0 > h1 ? h0 : h1) + BK_GAP / 2;
            }
            h = fy - y - BK_GAP / 2;
        }
        return h;
    }
    case OCT_BK_CONTEXT:
        return el_row(rt, owner, bi, b, x, y, w, OCG_UIS(12.0f));
    case OCT_BK_ACTIONS:
        return el_row(rt, owner, bi, b, x, y, w, BK_GAP);
    case OCT_BK_INPUT: {
        char lab[256];
        snprintf(lab, sizeof lab, "%s%s", b->label ? b->label : "", b->optional ? " (optional)" : "");
        float lh = ocg_draw_text_height(lab, ocg_draw_ui_b(), w);
        if (rt) ocg_draw_text(rt, lab, ocg_draw_ui_b(), ocg_draw_rf(x, y, x + w, y + lh), OCG_COL_TEXT);
        float h = lh + OCG_UIS(4.0f);
        if (b->n_els) {
            const oct_bk_el *e = &b->els[0];
            float ew = e->type == OCT_EL_BUTTON || e->type == OCT_EL_OVERFLOW ? el_width(e, NULL, w)
                     : (e->type >= OCT_EL_STATIC_SELECT && e->type <= OCT_EL_DATETIMEPICKER) ? w * 0.6f : w;
            h += el_layout(rt, owner, bi, 0, e, x, y + h, ew);
        }
        if (b->hint) {
            float hh = ocg_draw_text_height(b->hint, ocg_draw_meta(), w);
            if (rt) ocg_draw_text(rt, b->hint, ocg_draw_meta(), ocg_draw_rf(x, y + h + OCG_UIS(3.0f), x + w, y + h + OCG_UIS(3.0f) + hh), OCG_COL_MUTED);
            h += hh + OCG_UIS(3.0f);
        }
        return h;
    }
    case OCT_BK_IMAGE: {
        float h = 0;
        if (b->text) {
            h = ocg_draw_text_height(b->text, ocg_draw_ui_b(), w);
            if (rt) ocg_draw_text(rt, b->text, ocg_draw_ui_b(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_TEXT);
            h += OCG_UIS(4.0f);
        }
        char l1[300];
        snprintf(l1, sizeof l1, "\xF0\x9F\x96\xBC %s", b->alt ? b->alt : "Image");
        float cw = w < OCG_UIS(360.0f) ? w : OCG_UIS(360.0f);
        return h + card(rt, l1, b->image_url, x, y + h, cw, BK_IMG_H);
    }
    case OCT_BK_VIDEO: {
        char l1[300];
        snprintf(l1, sizeof l1, "\xE2\x96\xB6 %s", b->text ? b->text : "Video");
        float cw = w < OCG_UIS(360.0f) ? w : OCG_UIS(360.0f);
        float h = card(rt, l1, b->url, x, y, cw, BK_IMG_H);
        if (rt && b->url) {
            snprintf(l1, sizeof l1, "Play %s", b->text ? b->text : "the video");
            hit(owner, bi, -2, -1, ocg_draw_rf(x, y, x + cw, y + h), l1);
        }
        return h;
    }
    case OCT_BK_FILE: {
        float cw = w < OCG_UIS(360.0f) ? w : OCG_UIS(360.0f);
        return card(rt, "\xF0\x9F\x93\x84 File", b->url, x, y, cw, BK_CTL_H * 1.6f);
    }
    case OCT_BK_RICH_TEXT: case OCT_BK_MARKDOWN:
        /* rich_text's words are already in the message format; markdown is
         * the message format's own. */
        return rich(rt, text_key(owner, bi, -1), b->text, x, y, w);
    case OCT_BK_TABLE: {
        char *md = table_md(b);
        float h = rich(rt, text_key(owner, bi, -1), md, x, y, w);
        free(md);
        return h;
    }
    default: {   /* a block this client does not know: what it says, or what it is */
        char *t = oct_blocks_block_text(b);
        const char *s = t && t[0] ? t : "";
        char what[96];
        if (!s[0]) { snprintf(what, sizeof what, "[%s block]", b->raw_type ? b->raw_type : "unknown"); s = what; }
        float h = ocg_draw_text_height(s, ocg_draw_body(), w);
        if (rt) ocg_draw_text(rt, s, ocg_draw_body(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_MUTED);
        free(t);
        return h;
    }
    }
}

float ocg_blocks_layout(ocg_gfx *rt, const oct_bk_doc *d, uint64_t owner, float x, float y, float w) {
    if (!d) return 0.0f;
    float top = y;
    for (size_t i = 0; i < d->n; i++) {
        float h = block_layout(rt, owner, i, &d->b[i], x, y, w);
        y += h;
        if (i + 1 < d->n) y += BK_GAP;
    }
    return y - top;
}
