/* Block Kit in the graphical client: see blocks.h. */
#include "ocg/blocks.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oca/model.h"
#include "oct/bkview.h"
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
#define BK_ICON_W   OCG_UIS(24.0f)   /* an icon button's icon, and the gap after it */
#define BK_LAYOUT_MIN_W OCG_UIS(280.0f)   /* a layout's standard item at least, or its row stacks */
#define BK_SLACK    OCG_UIS(2.0f)    /* a control's words never cut by a fraction of a pixel */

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

const oct_bk_el *ocg_blocks_el(const oct_bk_doc *d, size_t block, int el, const oct_bk_block **holder) {
    return oct_blocks_el_at(d, block, el, holder);
}

/* ---- a block's own view: a container opened or closed, a data table's page --- */

/* What it is: "<collapsed> <page> <sort column, -1 none> <descending> <filter words>". */
typedef struct { int collapsed, page, sort, desc; char filter[160]; } bstate;

static int state_read(uint64_t owner, size_t block, int el, bstate *st) {
    const char *v = ocg_blocks_value(owner, block, el);
    memset(st, 0, sizeof *st);
    st->sort = -1;
    if (!v) return 0;
    int at = 0;
    if (sscanf(v, "%d %d %d %d %n", &st->collapsed, &st->page, &st->sort, &st->desc, &at) < 4) return 0;
    snprintf(st->filter, sizeof st->filter, "%s", v + at);
    return 1;
}

static void state_write(uint64_t owner, size_t block, int el, const bstate *st) {
    char v[220];
    snprintf(v, sizeof v, "%d %d %d %d %s", st->collapsed, st->page, st->sort, st->desc, st->filter);
    ocg_blocks_value_set(owner, block, el, v);
}

/* Block `b`'s view, set to how it is sent the first time it is drawn. */
static void state_of(uint64_t owner, size_t block, int el, const oct_bk_block *b, bstate *st) {
    if (state_read(owner, block, el, st)) return;
    st->collapsed = b->collapsed;
    state_write(owner, block, el, st);
}

int ocg_blocks_state_press(const ocg_bk_hit *h) {
    if (!h || h->el > OCG_BK_STATE_EL || h->opt == OCG_BK_DO_FILTER) return 0;
    bstate st;
    (void)state_read(h->owner, h->block, h->el, &st);
    if (h->opt == OCG_BK_DO_TOGGLE) st.collapsed = !st.collapsed;
    else if (h->opt == OCG_BK_DO_PREV) { if (st.page > 0) st.page--; }
    else if (h->opt == OCG_BK_DO_NEXT) st.page++;
    else if (h->opt >= OCG_BK_DO_SORT) {
        int col = h->opt - OCG_BK_DO_SORT;
        if (st.sort == col) st.desc = !st.desc;
        else { st.sort = col; st.desc = 0; }
        st.page = 0;
    } else return 0;
    state_write(h->owner, h->block, h->el, &st);
    return 1;
}

void ocg_blocks_state_filter(uint64_t owner, size_t block, int el, const char *words) {
    bstate st;
    (void)state_read(owner, block, el, &st);
    snprintf(st.filter, sizeof st.filter, "%s", words ? words : "");
    st.page = 0;
    state_write(owner, block, el, &st);
}

const char *ocg_blocks_state_filter_of(uint64_t owner, size_t block, int el) {
    static bstate st;
    (void)state_read(owner, block, el, &st);
    return st.filter;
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

static ocg_rectf g_clip;
static int g_has_clip;

void ocg_blocks_set_clip(const ocg_rectf *r) {
    g_has_clip = r != NULL;
    if (r) g_clip = *r;
}

/* A control drawn: a hit, and a control in the accessibility tree named for
 * what it is and what pressing it does -- as much of it as can be seen: one
 * scrolled out of sight is neither, so a click there reaches what is drawn. */
static void hit(uint64_t owner, size_t block, int el, int opt, ocg_rectf r, const char *name) {
    if (g_has_clip) {
        if (r.left < g_clip.left) r.left = g_clip.left;
        if (r.top < g_clip.top) r.top = g_clip.top;
        if (r.right > g_clip.right) r.right = g_clip.right;
        if (r.bottom > g_clip.bottom) r.bottom = g_clip.bottom;
        if (r.right <= r.left || r.bottom <= r.top) return;
    }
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
    if (g_rich) {
        float h = g_rich(rt, key, md, x, y, w);
        if (rt) ocg_draw_drawn_add(md, ocg_draw_rf(x, y, x + w, y + h));   /* its words, for whoever cannot see them */
        return h;
    }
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

/* Who is looking: an icon button shown only to some is drawn only for them. */
static int shown_to_me(const oct_bk_el *e) {
    if (!e || e->type != OCT_EL_ICON_BUTTON || !e->n_visible) return 1;
    const oca_model *m = ocg_ui_model();
    char id[32];
    snprintf(id, sizeof id, "U%llu", (unsigned long long)(m ? m->user_id : 0));
    for (size_t i = 0; i < e->n_visible; i++) if (e->visible[i] && !strcmp(e->visible[i], id)) return 1;
    return 0;
}

static int g_in_context;   /* drawing a context block's row: its images small */

/* How wide an element wants to be in a row, at most w. */
static float el_width(const oct_bk_el *e, const char *value, float w) {
    char shown[256];
    float tw;
    switch (e->type) {
    case OCT_EL_FEEDBACK_BUTTONS:
        return 2 * BK_CTL_H + OCG_UIS(4.0f);
    case OCT_EL_ICON_BUTTON:
        if (!shown_to_me(e)) return 0;
        tw = BK_ICON_W + ocg_draw_text_width(e->text ? e->text : "", ocg_draw_ui_b()) + 2 * BK_PAD + BK_SLACK;
        return tw < w ? tw : w;
    case OCT_EL_URL_SOURCE: case OCT_EL_RICH_TEXT_INPUT:
        return w;
    case OCT_EL_BUTTON:
        tw = ocg_draw_text_width(e->text ? e->text : "", ocg_draw_ui_b()) + 2 * BK_PAD + BK_SLACK;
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
        if (g_in_context) s = OCG_UIS(20.0f);   /* in a context: a small one */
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
    case OCT_EL_FEEDBACK_BUTTONS: {
        /* Thumbs up, thumbs down: each a press of its own. */
        for (size_t k = 0; k < e->n_opts && k < 2; k++) {
            float bx = x + (float)k * (BK_CTL_H + OCG_UIS(4.0f));
            ocg_rectf r = ocg_draw_rf(bx, y, bx + BK_CTL_H, y + BK_CTL_H);
            if (!rt) continue;
            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_BASE);
            ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_text(rt, k ? "\xF0\x9F\x91\x8E" : "\xF0\x9F\x91\x8D", ocg_draw_ui(),
                          ocg_draw_rf(r.left + OCG_UIS(6.0f), r.top, r.right, r.bottom), e->disabled ? OCG_COL_FAINT : OCG_COL_TEXT);
            if (!e->disabled) hit(owner, block, el, (int)k, r, e->opts[k].text ? e->opts[k].text : k ? "Bad" : "Good");
        }
        return BK_CTL_H;
    }
    case OCT_EL_ICON_BUTTON: {
        if (!shown_to_me(e)) return 0;
        ocg_rectf r = ocg_draw_rf(x, y, x + w, y + BK_CTL_H);
        if (rt) {
            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_BASE);
            ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            /* The icon in a box of its own, so its glyph's width never takes the words'. */
            ocg_draw_text(rt, "\xF0\x9F\x97\x91", ocg_draw_ui(), ocg_draw_rf(r.left + BK_PAD, r.top, r.left + BK_PAD + BK_ICON_W, r.bottom),
                          e->disabled ? OCG_COL_FAINT : OCG_COL_DANGER);
            ocg_draw_text(rt, e->text ? e->text : "", ocg_draw_ui_b(), ocg_draw_rf(r.left + BK_PAD + BK_ICON_W, r.top, r.right - BK_PAD, r.bottom),
                          e->disabled ? OCG_COL_FAINT : OCG_COL_DANGER);
            if (!e->disabled) hit(owner, block, el, -1, r, e->text ? e->text : "Delete");
        }
        return BK_CTL_H;
    }
    case OCT_EL_URL_SOURCE: {
        snprintf(shown, sizeof shown, "\xE2\x86\x97 %s", e->text ? e->text : e->url ? e->url : "");
        float h = ocg_draw_text_height(shown, ocg_draw_meta(), w);
        if (rt) ocg_draw_text(rt, shown, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_ACCENT);
        return h;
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
    case OCT_EL_PLAIN_TEXT_INPUT: case OCT_EL_EMAIL_INPUT: case OCT_EL_URL_INPUT: case OCT_EL_NUMBER_INPUT:
    case OCT_EL_RICH_TEXT_INPUT: {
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

/* A block's place for its elements: on its own at the top level (TOP: the
 * accessory -1, its elements from 0), or counted from `base` among its
 * top-level block's (oct_blocks_el_at). Element `i` (-1 the accessory)'s index. */
#define TOP INT32_MIN
static int el_ix(const oct_bk_block *b, int base, int i) {
    if (base == TOP) return i;
    return base + (i < 0 ? 0 : (b->accessory ? 1 : 0) + i);
}

/* Elements in a row, wrapped onto more when they do not fit. Height. */
static float el_row(ocg_gfx *rt, uint64_t owner, size_t block, const oct_bk_block *b, int base, float x, float y, float w, float gap) {
    float cx = x, rowh = 0, top = y;
    for (size_t i = 0; i < b->n_els; i++) {
        const oct_bk_el *e = &b->els[i];
        int el = el_ix(b, base, (int)i);
        float ew = el_width(e, ocg_blocks_value(owner, block, el), w);
        if (ew <= 0) continue;
        if (cx > x && cx + ew > x + w) { y += rowh + gap; cx = x; rowh = 0; }
        float h = el_layout(rt, owner, block, el, e, cx, y, ew);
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

static float block_layout(ocg_gfx *rt, uint64_t owner, size_t bi, const oct_bk_block *b, int ord, int base, float x, float y, float w);

static size_t count_blocks(const oct_bk_block *b) {
    size_t n = 1;
    for (size_t i = 0; i < b->n_kids; i++) n += count_blocks(&b->kids[i]);
    return n;
}

/* Kid `k` of `p` laid out: its place among the top-level block's blocks and elements. */
static float kid_layout(ocg_gfx *rt, uint64_t owner, size_t bi, const oct_bk_block *p, int pord, int pbase, size_t k, float x, float y, float w) {
    int base = (pbase == TOP ? 0 : pbase) + (p->accessory ? 1 : 0) + (int)p->n_els, ord = pord + 1;
    for (size_t i = 0; i < k; i++) { base += (int)oct_blocks_n_els(&p->kids[i]); ord += (int)count_blocks(&p->kids[i]); }
    return block_layout(rt, owner, bi, &p->kids[k], ord, base, x, y, w);
}

/* A frame around what is inside it: drawn under, once its height is known. */
static void frame(ocg_gfx *rt, float x, float y, float w, float h) {
    if (!rt) return;
    ocg_rectf r = ocg_draw_rf(x, y, x + w, y + h);
    ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_BASE);
    ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
}

/* A line of words in `fmt`, wrapped to w. Height. */
static float words(ocg_gfx *rt, const char *t, ocg_fmtw *fmt, uint32_t ink, float x, float y, float w) {
    if (!t || !t[0]) return 0.0f;
    float h = ocg_draw_text_height(t, fmt, w);
    if (rt) ocg_draw_text(rt, t, fmt, ocg_draw_rf(x, y, x + w, y + h), ink);
    return h;
}

static const uint32_t PALETTE[12] = { 0x4E79A7, 0xF28E2B, 0xE15759, 0x76B7B2, 0x59A14F, 0xEDC948,
                                      0xB07AA1, 0xFF9DA7, 0x9C755F, 0xBAB0AC, 0x1F77B4, 0x2CA02C };

/* A card: its hero image (a framed place, as a link preview stands for a
 * page: nothing fetched), icon and title, subtitle, body, subtext, buttons. */
static float card_block(ocg_gfx *rt, uint64_t owner, size_t bi, const oct_bk_block *b, int ord, int base, float x, float y, float w) {
    float pad = BK_PAD, iw = w - 2 * pad, cy = y + pad;
    if (rt) { float h = card_block(NULL, owner, bi, b, ord, base, x, y, w); frame(rt, x, y, w, h); }
    char line[400];
    if (b->image_url) {
        snprintf(line, sizeof line, "\xF0\x9F\x96\xBC %s", b->alt ? b->alt : "Image");
        cy += card(rt, line, b->image_url, x + pad, cy, iw, BK_IMG_H * 0.75f) + BK_GAP;
    }
    if (b->title || b->icon_name || b->icon_url) {
        snprintf(line, sizeof line, "%s%s%s%s", b->icon_name ? "[" : b->icon_url ? "\xF0\x9F\x96\xBC " : "",
                 b->icon_name ? b->icon_name : "", b->icon_name ? "] " : "", b->title ? b->title : "");
        cy += words(rt, line, ocg_draw_ui_b(), OCG_COL_TEXT, x + pad, cy, iw);
    }
    cy += words(rt, b->subtitle, ocg_draw_meta(), OCG_COL_MUTED, x + pad, cy, iw);
    if (b->text) cy += text_obj(rt, text_key(owner, bi, ord * 64 + 1), b->text, b->mrkdwn, x + pad, cy, iw);
    cy += words(rt, b->subtext, ocg_draw_meta(), OCG_COL_MUTED, x + pad, cy, iw);
    if (b->n_els) cy += BK_GAP / 2 + el_row(rt, owner, bi, b, base, x + pad, cy + BK_GAP / 2, iw, BK_GAP);
    return cy + pad - y;
}

/* A data table: its caption, a filter, the header (each a sort), the
 * page's rows from oct_bk_table_view, and the pages. */
static float data_table(ocg_gfx *rt, uint64_t owner, size_t bi, const oct_bk_block *b, int ord, int base, float x, float y, float w) {
    int sel = OCG_BK_STATE_EL - ord;
    bstate st;
    state_of(owner, bi, sel, b, &st);
    float cy = y;
    cy += words(rt, b->label, ocg_draw_ui_b(), OCG_COL_TEXT, x, cy, w);
    char line[260];
    snprintf(line, sizeof line, "\xF0\x9F\x94\x8D %s", st.filter[0] ? st.filter : "Filter");
    ocg_rectf fr = ocg_draw_rf(x, cy + OCG_UIS(4.0f), x + (w < BK_SEL_MAX ? w : BK_SEL_MAX), cy + OCG_UIS(4.0f) + BK_CTL_H);
    if (rt) {
        ocg_draw_fill_round(rt, fr, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, fr, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_text(rt, line, ocg_draw_ui(), ocg_draw_rf(fr.left + BK_PAD, fr.top, fr.right - BK_PAD, fr.bottom),
                      st.filter[0] ? OCG_COL_TEXT : OCG_COL_FAINT);
        hit(owner, bi, sel, OCG_BK_DO_FILTER, fr, "Filter the table");
    }
    cy = fr.bottom + OCG_UIS(6.0f);
    if (!b->cols || !b->rows) return cy - y;
    float colw = w / (float)b->cols;
    /* The header: each column a sort, its arrow when it is the one. */
    for (size_t c = 0; c < b->cols; c++) {
        snprintf(line, sizeof line, "%s%s", b->cells[0][c], st.sort == (int)c ? (st.desc ? " \xE2\x96\xBC" : " \xE2\x96\xB2") : "");
        ocg_rectf r = ocg_draw_rf(x + colw * (float)c, cy, x + colw * (float)(c + 1), cy + BK_ROW_H);
        if (rt) {
            ocg_draw_text(rt, line, ocg_draw_ui_b(), ocg_draw_rf(r.left + OCG_UIS(4.0f), r.top, r.right - OCG_UIS(4.0f), r.bottom), OCG_COL_TEXT);
            char an[300];
            snprintf(an, sizeof an, "Sort by %s", b->cells[0][c]);
            hit(owner, bi, sel, OCG_BK_DO_SORT + (int)c, r, an);
        }
    }
    cy += BK_ROW_H;
    if (rt) ocg_draw_fill(rt, ocg_draw_rf(x, cy, x + w, cy + 1.0f), OCG_COL_BORDER);
    size_t rows[100], match = 0, pages = 0;
    size_t n = oct_bk_table_view(b, st.filter, st.sort, st.desc, (size_t)st.page, rows, 100, &match, &pages);
    if (!n && st.page > 0 && pages) {   /* past the last page, once the filter narrowed it: the last */
        st.page = (int)pages - 1;
        state_write(owner, bi, sel, &st);
        n = oct_bk_table_view(b, st.filter, st.sort, st.desc, (size_t)st.page, rows, 100, &match, &pages);
    }
    for (size_t i = 0; i < n; i++) {
        float rh = BK_ROW_H;
        for (size_t c = 0; c < b->cols; c++) {
            size_t r = rows[i];
            int ce = b->cell_el ? b->cell_el[r * b->cols + c] : -1;
            float cx = x + colw * (float)c + OCG_UIS(4.0f), cw = colw - OCG_UIS(8.0f);
            float h;
            if (ce >= 0 && (size_t)ce < b->n_els) {
                const oct_bk_el *e = &b->els[ce];
                int el = el_ix(b, base, ce);
                h = el_layout(rt, owner, bi, el, e, cx, cy + OCG_UIS(2.0f), el_width(e, NULL, cw)) + OCG_UIS(4.0f);
            } else h = words(rt, b->cells[r][c], ocg_draw_ui(), c == b->row_header ? OCG_COL_TEXT : OCG_COL_MUTED, cx, cy + OCG_UIS(3.0f), cw) + OCG_UIS(6.0f);
            if (h > rh) rh = h;
        }
        cy += rh;
    }
    if (!n) cy += words(rt, "Nothing matches.", ocg_draw_meta(), OCG_COL_MUTED, x, cy + OCG_UIS(3.0f), w) + OCG_UIS(6.0f);
    /* The pages. */
    if (pages > 1) {
        snprintf(line, sizeof line, "Page %d of %zu (%zu rows)", st.page + 1, pages, match);
        float tw = ocg_draw_text_width(line, ocg_draw_meta());
        ocg_rectf pr = ocg_draw_rf(x, cy + OCG_UIS(4.0f), x + BK_CTL_H, cy + OCG_UIS(4.0f) + BK_CTL_H);
        ocg_rectf nr = ocg_draw_rf(pr.right + tw + 2 * BK_PAD, pr.top, pr.right + tw + 2 * BK_PAD + BK_CTL_H, pr.bottom);
        if (rt) {
            ocg_draw_text(rt, "\xE2\x80\xB9", ocg_draw_ui_b(), ocg_draw_rf(pr.left + OCG_UIS(10.0f), pr.top, pr.right, pr.bottom),
                          st.page > 0 ? OCG_COL_TEXT : OCG_COL_FAINT);
            ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(pr.right + BK_PAD, pr.top, nr.left, pr.bottom), OCG_COL_MUTED);
            ocg_draw_text(rt, "\xE2\x80\xBA", ocg_draw_ui_b(), ocg_draw_rf(nr.left + OCG_UIS(10.0f), nr.top, nr.right, nr.bottom),
                          (size_t)st.page + 1 < pages ? OCG_COL_TEXT : OCG_COL_FAINT);
            if (st.page > 0) hit(owner, bi, sel, OCG_BK_DO_PREV, pr, "Previous page");
            if ((size_t)st.page + 1 < pages) hit(owner, bi, sel, OCG_BK_DO_NEXT, nr, "Next page");
        }
        cy = pr.bottom;
    }
    return cy - y;
}

/* A chart: its title, the plot through oct/bkview.h's geometry, its legend. */
#define CHART_H OCG_UIS(160.0f)
static float chart(ocg_gfx *rt, const oct_bk_block *b, float x, float y, float w) {
    const oct_bk_chart *c = b->chart;
    float cy = y + words(rt, b->title, ocg_draw_ui_b(), OCG_COL_TEXT, x, y, w) + OCG_UIS(4.0f);
    if (!c) return cy - y;
    if (rt) {   /* what it shows, as words, for whoever cannot see it */
        char *t = oct_blocks_block_text(b);
        ocg_draw_drawn_add(t ? t : "", ocg_draw_rf(x, cy, x + w, cy + CHART_H));
        free(t);
    }
    if (c->kind == OCT_BK_CHART_PIE) {
        double st[12], sw[12];
        size_t n = oct_bk_pie_slices(c, st, sw, 12);
        float r = CHART_H / 2, cx = x + r, cyc = cy + r;
        /* Each slice a fan of thin wedges from the centre, clockwise from the top. */
        for (size_t q = 0; rt && q < n; q++) {
            int steps = (int)ceil(sw[q] * 72.0);
            if (steps < 1) steps = 1;
            for (int k = 0; k < steps; k++) {
                double a0 = (st[q] + sw[q] * k / steps) * 2 * 3.14159265358979, a1 = (st[q] + sw[q] * (k + 1) / steps) * 2 * 3.14159265358979;
                float xy[6] = { cx, cyc, cx + r * (float)sin(a0), cyc - r * (float)cos(a0), cx + r * (float)sin(a1), cyc - r * (float)cos(a1) };
                ocg_gfx_fill_poly(rt, xy, 3, PALETTE[q % 12], 1.0f);
            }
        }
        float ly = cy;
        char line[120];
        for (size_t k = 0; k < c->n_cats; k++) {
            if (rt) ocg_draw_fill(rt, ocg_draw_rf(x + CHART_H + BK_PAD, ly + OCG_UIS(5.0f), x + CHART_H + BK_PAD + OCG_UIS(10.0f), ly + OCG_UIS(15.0f)), PALETTE[k % 12]);
            snprintf(line, sizeof line, "%s  %g (%.0f%%)", c->cats[k], c->series[0].v[k], k < n ? sw[k] * 100.0 : 0.0);
            ly += words(rt, line, ocg_draw_meta(), OCG_COL_TEXT, x + CHART_H + BK_PAD + OCG_UIS(16.0f), ly, w - CHART_H - BK_PAD * 2);
        }
        return (ly > cy + CHART_H ? ly : cy + CHART_H) - y;
    }
    float lab = OCG_UIS(16.0f);
    if (c->y_label) cy += words(rt, c->y_label, ocg_draw_meta(), OCG_COL_MUTED, x, cy, w);
    oct_bk_box box = { x, cy, w, CHART_H };
    if (rt) {
        float z = oct_bk_chart_zero(c, box);
        ocg_draw_fill(rt, ocg_draw_rf(x, z, x + w, z + 1.0f), OCG_COL_BORDER);
        for (size_t s = 0; s < c->n_series; s++) {
            uint32_t col = PALETTE[s % 12];
            if (c->kind == OCT_BK_CHART_BAR) {
                for (size_t k = 0; k < c->n_cats; k++) {
                    oct_bk_box bar;
                    if (oct_bk_chart_bar(c, s, k, box, &bar) == 0)
                        ocg_draw_fill(rt, ocg_draw_rf(bar.x, bar.y, bar.x + bar.w, bar.y + (bar.h > 1 ? bar.h : 1)), col);
                }
                continue;
            }
            /* A line, or an area under it: each step a band down to zero, the line over it, a dot at each point. */
            for (size_t k = 0; k < c->n_cats; k++) {
                float px, py, qx, qy;
                if (oct_bk_chart_point(c, s, k, box, &px, &py) != 0) continue;
                if (k + 1 < c->n_cats && oct_bk_chart_point(c, s, k + 1, box, &qx, &qy) == 0) {
                    if (c->kind == OCT_BK_CHART_AREA && (py - z) * (qy - z) < 0) {   /* across zero: a triangle each side */
                        float mx = px + (qx - px) * (z - py) / (qy - py);
                        float t0[6] = { px, py, mx, z, px, z }, t1[6] = { mx, z, qx, qy, qx, z };
                        ocg_gfx_fill_poly(rt, t0, 3, col, 0.3f);
                        ocg_gfx_fill_poly(rt, t1, 3, col, 0.3f);
                    } else if (c->kind == OCT_BK_CHART_AREA) {
                        float xy[8] = { px, py, qx, qy, qx, z, px, z };
                        ocg_gfx_fill_poly(rt, xy, 4, col, 0.3f);
                    }
                    ocg_gfx_line(rt, px, py, qx, qy, 2.0f, col, 1.0f);
                }
                ocg_draw_fill_round(rt, ocg_draw_rf(px - 3, py - 3, px + 3, py + 3), 3.0f, col);
            }
        }
        float share = w / (float)(c->n_cats ? c->n_cats : 1);
        for (size_t k = 0; k < c->n_cats; k++)
            ocg_draw_text(rt, c->cats[k], ocg_draw_meta(), ocg_draw_rf(x + share * (float)k, cy + CHART_H + 2, x + share * (float)(k + 1), cy + CHART_H + lab),
                          OCG_COL_MUTED);
    }
    cy += CHART_H + lab;
    if (c->x_label) cy += words(rt, c->x_label, ocg_draw_meta(), OCG_COL_MUTED, x, cy, w);
    /* The legend: each series' colour and name. */
    float lx = x;
    for (size_t s = 0; s < c->n_series; s++) {
        float tw = ocg_draw_text_width(c->series[s].name ? c->series[s].name : "", ocg_draw_meta());
        if (lx > x && lx + tw + OCG_UIS(16.0f) > x + w) { lx = x; cy += lab; }
        if (rt) {
            ocg_draw_fill(rt, ocg_draw_rf(lx, cy + OCG_UIS(4.0f), lx + OCG_UIS(10.0f), cy + OCG_UIS(14.0f)), PALETTE[s % 12]);
            ocg_draw_text(rt, c->series[s].name ? c->series[s].name : "", ocg_draw_meta(), ocg_draw_rf(lx + OCG_UIS(14.0f), cy, lx + OCG_UIS(14.0f) + tw, cy + lab), OCG_COL_TEXT);
        }
        lx += tw + OCG_UIS(28.0f);
    }
    return cy + lab - y;
}

/* A task: its status's mark, its title, its details and output, its sources. */
static float task(ocg_gfx *rt, uint64_t owner, size_t bi, int key, const oct_bk_task *t, float x, float y, float w) {
    static const char *const MARK[] = { "\xE2\x97\x8C", "\xE2\x9C\x93", "\xE2\x9C\x95" };   /* ◌ ✓ ✕ */
    uint32_t ink = t->status == OCT_BK_TASK_COMPLETE ? OCG_COL_ONLINE : t->status == OCT_BK_TASK_ERROR ? OCG_COL_DANGER : OCG_COL_ACCENT;
    float mw = OCG_UIS(20.0f), cy = y;
    if (rt) ocg_draw_text(rt, MARK[t->status < 3 ? t->status : 0], ocg_draw_ui_b(), ocg_draw_rf(x, y, x + mw, y + BK_LINE_H), ink);
    if (!t->hide_title) {
        char line[400];
        snprintf(line, sizeof line, "%s%s%s%s", t->icon ? "[" : "", t->icon ? t->icon : "", t->icon ? "] " : "", t->title ? t->title : "");
        cy += words(rt, line, ocg_draw_ui(), OCG_COL_TEXT, x + mw, cy, w - mw);
    }
    if (t->details) cy += rich(rt, text_key(owner, bi, key), t->details, x + mw, cy, w - mw);
    if (t->output) cy += rich(rt, text_key(owner, bi, key + 1), t->output, x + mw, cy, w - mw);
    for (size_t i = 0; i < t->n_sources; i++) cy += el_layout(rt, owner, bi, INT16_MIN, &t->sources[i], x + mw, cy, w - mw);
    return (cy - y > BK_LINE_H ? cy - y : BK_LINE_H);
}

static float block_layout(ocg_gfx *rt, uint64_t owner, size_t bi, const oct_bk_block *b, int ord, int base, float x, float y, float w) {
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
        int acc = el_ix(b, base, -1);
        if (b->accessory) {
            const oct_bk_el *a = b->accessory;
            aw = a->type == OCT_EL_CHECKBOXES || a->type == OCT_EL_RADIO_BUTTONS ? w * 0.4f
               : a->type == OCT_EL_IMAGE ? BK_THUMB : el_width(a, ocg_blocks_value(owner, bi, acc), w * 0.4f);
        }
        float tw = aw > 0 ? w - aw - BK_GAP : w;
        float th = text_obj(rt, text_key(owner, bi, ord * 64 - 1), b->text, b->mrkdwn, x, y, tw);
        if (b->accessory) ah = el_layout(rt, owner, bi, acc, b->accessory, x + w - aw, y, aw);
        float h = th > ah ? th : ah;
        if (b->n_fields) {
            float fy = y + h + (h > 0 ? BK_GAP / 2 : 0), colw = (w - BK_GAP) / 2;
            for (size_t i = 0; i < b->n_fields; i += 2) {
                float h0 = text_obj(rt, text_key(owner, bi, ord * 64 + (int)i), b->fields[i], field_md(b, i), x, fy, colw);
                float h1 = i + 1 < b->n_fields ? text_obj(rt, text_key(owner, bi, ord * 64 + (int)i + 1), b->fields[i + 1], field_md(b, i + 1), x + colw + BK_GAP, fy, colw) : 0;
                fy += (h0 > h1 ? h0 : h1) + BK_GAP / 2;
            }
            h = fy - y - BK_GAP / 2;
        }
        return h;
    }
    case OCT_BK_CONTEXT: {
        g_in_context = 1;
        float h = el_row(rt, owner, bi, b, base, x, y, w, OCG_UIS(12.0f));
        g_in_context = 0;
        return h;
    }
    case OCT_BK_ACTIONS: case OCT_BK_CONTEXT_ACTIONS:
        return el_row(rt, owner, bi, b, base, x, y, w, BK_GAP);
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
            h += el_layout(rt, owner, bi, el_ix(b, base, 0), e, x, y + h, ew);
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
        if (rt && b->url && base == TOP) {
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
        return rich(rt, text_key(owner, bi, ord * 64 - 1), b->text, x, y, w);
    case OCT_BK_TABLE: {
        char *md = table_md(b);
        float h = rich(rt, text_key(owner, bi, ord * 64 - 1), md, x, y, w);
        free(md);
        return h;
    }
    case OCT_BK_ALERT: {
        /* Its words on a tint of its level, a bar of it at the left. */
        uint32_t col = b->level == OCT_BK_LEVEL_ERROR ? OCG_COL_DANGER : b->level == OCT_BK_LEVEL_WARNING ? OCG_COL_AWAY
                     : b->level == OCT_BK_LEVEL_SUCCESS ? OCG_COL_ONLINE : b->level == OCT_BK_LEVEL_INFO ? OCG_COL_ACCENT : OCG_COL_BORDER;
        float pad = OCG_UIS(8.0f), bar = OCG_UIS(4.0f), tx = x + bar + pad, tw = w - bar - 2 * pad;
        float h = text_obj(NULL, 0, b->text, b->mrkdwn, tx, y, tw) + 2 * pad;
        if (rt) {
            ocg_rectf r = ocg_draw_rf(x, y, x + w, y + h);
            ocg_draw_fill_round_a(rt, r, OCG_R_CONTROL, col, 0.14f);
            ocg_draw_fill_round(rt, ocg_draw_rf(x, y, x + bar, y + h), OCG_R_PILL, col);
            text_obj(rt, text_key(owner, bi, ord * 64 - 1), b->text, b->mrkdwn, tx, y + pad, tw);
        }
        return h;
    }
    case OCT_BK_CARD:
        return card_block(rt, owner, bi, b, ord, base, x, y, w < OCG_UIS(420.0f) ? w : OCG_UIS(420.0f));
    case OCT_BK_CAROUSEL: {
        /* Its cards side by side, as many to a row as fit. */
        float cw = w < OCG_UIS(260.0f) ? w : OCG_UIS(260.0f);
        size_t per = (size_t)((w + BK_GAP) / (cw + BK_GAP));
        if (!per) per = 1;
        float cy = y;
        for (size_t i = 0; i < b->n_kids; i += per) {
            float rowh = 0;
            for (size_t k = i; k < i + per && k < b->n_kids; k++) {
                float h = kid_layout(NULL, owner, bi, b, ord, base, k, 0, 0, cw);
                if (h > rowh) rowh = h;
            }
            for (size_t k = i; rt && k < i + per && k < b->n_kids; k++)
                (void)kid_layout(rt, owner, bi, b, ord, base, k, x + (float)(k - i) * (cw + BK_GAP), cy, cw);
            cy += rowh + (i + per < b->n_kids ? BK_GAP : 0);
        }
        return cy - y;
    }
    case OCT_BK_CONTAINER: {
        /* A frame: its header (opened and closed by its chevron when it may
         * be), a line under it when asked, then what it holds. */
        float cw = b->width == OCT_BK_WIDTH_NARROW ? OCG_UIS(360.0f) : b->width == OCT_BK_WIDTH_STANDARD ? OCG_UIS(600.0f) : w;
        if (cw > w) cw = w;
        int sel = OCG_BK_STATE_EL - ord;
        bstate st;
        state_of(owner, bi, sel, b, &st);
        int shut = b->collapsible && st.collapsed;
        if (rt) { float h = block_layout(NULL, owner, bi, b, ord, base, x, y, w); frame(rt, x, y, cw, h); }
        float pad = BK_PAD, iw = cw - 2 * pad, cy = y + pad, chev = b->collapsible ? OCG_UIS(18.0f) : 0;
        float hy = cy;
        if (b->icon_url) { if (rt) ocg_draw_text(rt, "\xF0\x9F\x96\xBC", ocg_draw_ui(), ocg_draw_rf(x + pad + chev, cy, x + pad + chev + OCG_UIS(20.0f), cy + BK_LINE_H), OCG_COL_MUTED); }
        float ix = x + pad + chev + (b->icon_url ? OCG_UIS(22.0f) : 0);
        if (b->title_mrkdwn) cy += rich(rt, text_key(owner, bi, ord * 64 + 2), b->title, ix, cy, x + cw - pad - ix);
        else cy += words(rt, b->title, ocg_draw_ui_b(), OCG_COL_TEXT, ix, cy, x + cw - pad - ix);
        if (b->subtitle) cy += text_obj(rt, text_key(owner, bi, ord * 64 + 3), b->subtitle, b->subtitle_mrkdwn, ix, cy, x + cw - pad - ix);
        if (b->collapsible && rt) {
            ocg_rectf r = ocg_draw_rf(x + pad, hy, x + cw - pad, cy > hy + BK_LINE_H ? cy : hy + BK_LINE_H);
            ocg_draw_text(rt, shut ? "\xE2\x96\xB8" : "\xE2\x96\xBE", ocg_draw_ui_b(), ocg_draw_rf(r.left, r.top, r.left + chev, r.top + BK_LINE_H), OCG_COL_MUTED);
            char an[200];
            snprintf(an, sizeof an, "%s %s", shut ? "Open" : "Close", b->title ? b->title : "the section");
            hit(owner, bi, sel, OCG_BK_DO_TOGGLE, r, an);
        }
        if (!shut) {
            if (b->header_divider) { if (rt) ocg_draw_fill(rt, ocg_draw_rf(x, cy + OCG_UIS(4.0f), x + cw, cy + OCG_UIS(4.0f) + 1.0f), OCG_COL_BORDER); cy += OCG_UIS(9.0f); }
            else cy += BK_GAP / 2;
            for (size_t k = 0; k < b->n_kids; k++) {
                cy += kid_layout(rt, owner, bi, b, ord, base, k, x + pad, cy, iw);
                if (k + 1 < b->n_kids) cy += BK_GAP;
            }
        }
        return cy + pad - y;
    }
    case OCT_BK_LAYOUT: {
        /* Its label when shown; its rows, each item a share of the width by
         * its weight (narrow 1, standard 2, wide 3), or stacked where that is
         * too narrow; its grid lines. */
        float cy = y;
        if (b->label_visible) cy += words(rt, b->label, ocg_draw_ui_b(), OCG_COL_TEXT, x, cy, w) + OCG_UIS(4.0f);
        float top = cy, pad = b->grid_lines == OCT_BK_GRID_OUTER ? BK_PAD : 0;
        uint8_t last = b->n_kids ? b->kids[b->n_kids - 1].row : 0;
        for (size_t i = 0; i < b->n_kids; ) {
            uint8_t row = b->kids[i].row;
            size_t j = i;
            unsigned total = 0;
            for (; j < b->n_kids && b->kids[j].row == row; j++)
                total += b->kids[j].width == OCT_BK_WIDTH_NARROW ? 1 : b->kids[j].width == OCT_BK_WIDTH_WIDE ? 3 : 2;
            float avail = w - 2 * pad - BK_GAP * (float)(j - i - 1), cx = x + pad, rowh = 0;
            if (j - i > 1 && avail * 2.0f / (float)(total ? total : 1) < BK_LAYOUT_MIN_W) {
                /* Too narrow for a standard item: the row stacks, each item the full width, in order. */
                for (size_t k = i; k < j; k++) {
                    cy += kid_layout(rt, owner, bi, b, ord, base, k, x + pad, cy + pad, w - 2 * pad);
                    if (k + 1 < j) cy += BK_GAP;
                }
                cy += pad;
            } else {
                for (size_t k = i; k < j; k++) {
                    unsigned wt = b->kids[k].width == OCT_BK_WIDTH_NARROW ? 1 : b->kids[k].width == OCT_BK_WIDTH_WIDE ? 3 : 2;
                    float iw = avail * (float)wt / (float)(total ? total : 1);
                    float h = kid_layout(rt, owner, bi, b, ord, base, k, cx, cy + pad, iw);
                    if (h > rowh) rowh = h;
                    cx += iw + BK_GAP;
                }
                cy += rowh + pad;
            }
            if (row != last) {
                if (rt && b->grid_lines == OCT_BK_GRID_ROWS) ocg_draw_fill(rt, ocg_draw_rf(x, cy + BK_GAP / 2, x + w, cy + BK_GAP / 2 + 1.0f), OCG_COL_BORDER);
                cy += BK_GAP;
            }
            i = j;
        }
        if (rt && b->grid_lines == OCT_BK_GRID_OUTER) ocg_draw_stroke_round(rt, ocg_draw_rf(x, top, x + w, cy + pad), OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        return cy + pad - y;
    }
    case OCT_BK_DATA_TABLE:
        return data_table(rt, owner, bi, b, ord, base, x, y, w);
    case OCT_BK_DATA_VIZ:
        return chart(rt, b, x, y, w);
    case OCT_BK_PLAN: case OCT_BK_TASK_CARD: {
        float cy = y;
        if (b->type == OCT_BK_PLAN) cy += words(rt, b->title, ocg_draw_ui_b(), OCG_COL_TEXT, x, cy, w) + OCG_UIS(4.0f);
        for (size_t i = 0; i < b->n_tasks; i++) {
            cy += task(rt, owner, bi, ord * 64 + 8 + (int)i * 2, &b->tasks[i], x, cy, w);
            if (i + 1 < b->n_tasks) cy += OCG_UIS(4.0f);
        }
        return cy - y;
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
        float h = block_layout(rt, owner, i, &d->b[i], 0, d->b[i].n_kids ? 0 : TOP, x, y, w);
        y += h;
        if (i + 1 < d->n) y += BK_GAP;
    }
    return y - top;
}
