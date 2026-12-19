/*
 * OpenChime TUI — an app's blocks in a terminal: see blocks.h.
 */
#include "ocui/blocks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char *ocui_blocks_text(const char *json) {
    if (!json || !json[0]) return NULL;
    oct_bk_doc d;
    char err[160];
    if (oct_blocks_parse(json, strlen(json), OCT_BK_SURFACE_MESSAGE, 0, &d, err, sizeof err) != 0) return NULL;
    char *t = d.n ? oct_blocks_text(&d) : NULL;
    oct_blocks_free(&d);
    if (t) {   /* the last line's end is the row's own */
        size_t n = strlen(t);
        while (n && t[n - 1] == '\n') t[--n] = '\0';
    }
    return t;
}

/* What `e` shows now, for its menu row: its options' texts, or its value. */
static void shown(const oct_bk_el *e, const char *value, char *out, size_t cap) {
    size_t n = 0;
    out[0] = '\0';
    if (e->n_opts) {
        for (size_t k = 0; k < e->n_opts && n + 1 < cap; k++) {
            if (!oct_blocks_chosen(e, value, k)) continue;
            int w = snprintf(out + n, cap - n, "%s%s", n ? ", " : "", e->opts[k].text ? e->opts[k].text : "");
            if (w < 0 || (size_t)w >= cap - n) break;
            n += (size_t)w;
        }
        return;
    }
    const char *v = value ? value : e->n_initial ? e->initial[0] : NULL;
    if (!v) return;
    if (e->type == OCT_EL_DATETIMEPICKER) { oct_blocks_datetime_text(v, out, cap); return; }
    for (const char *p = v; *p && n + 3 < cap; p++) {
        if (*p == '\n') { out[n++] = ','; out[n++] = ' '; }
        else out[n++] = *p;
    }
    out[n] = '\0';
}

static const char *what(const oct_bk_el *e) {
    switch (e->type) {
    case OCT_EL_USERS_SELECT:         return e->multi ? "Choose people" : "Choose a person";
    case OCT_EL_CONVERSATIONS_SELECT: return e->multi ? "Choose conversations" : "Choose a conversation";
    case OCT_EL_CHANNELS_SELECT:      return e->multi ? "Choose channels" : "Choose a channel";
    case OCT_EL_DATEPICKER:           return "Date";
    case OCT_EL_TIMEPICKER:           return "Time";
    case OCT_EL_DATETIMEPICKER:       return "Date and time";
    case OCT_EL_FILE_INPUT:           return "File";
    case OCT_EL_RICH_TEXT_INPUT:      return "Text";
    default:                          return "Select";
    }
}

static int push(ocui_bk_choice *out, int n, int cap, size_t block, int el, int opt, uint8_t kind, const char *label) {
    if (n >= cap) return n;
    out[n].block = block; out[n].el = el; out[n].opt = opt; out[n].kind = kind;
    snprintf(out[n].label, sizeof out[n].label, "%s", label);
    return n + 1;
}

/* The choices one element offers. */
static int el_choices(const oct_bk_el *e, const char *value, size_t block, int el, const char *label, ocui_bk_choice *out, int n, int cap) {
    char row[200], now[160];
    switch (e->type) {
    case OCT_EL_BUTTON:
        snprintf(row, sizeof row, "%s%s", e->text ? e->text : "Button", e->url ? " (opens a link)" : "");
        return push(out, n, cap, block, el, -1, e->url ? OCUI_BK_LINK : OCUI_BK_PRESS, row);
    case OCT_EL_OVERFLOW:
        for (size_t k = 0; k < e->n_opts; k++) {
            snprintf(row, sizeof row, "\xE2\x8B\xAF %s%s", e->opts[k].text ? e->opts[k].text : "", e->opts[k].url ? " (opens a link)" : "");
            n = push(out, n, cap, block, el, (int)k, e->opts[k].url ? OCUI_BK_LINK : OCUI_BK_PRESS, row);
        }
        return n;
    case OCT_EL_CHECKBOXES: case OCT_EL_RADIO_BUTTONS:
        for (size_t k = 0; k < e->n_opts; k++) {
            int on = oct_blocks_chosen(e, value, k);
            snprintf(row, sizeof row, "%s%s%s%s", label && label[0] ? label : "", label && label[0] ? ": " : "",
                     e->type == OCT_EL_CHECKBOXES ? (on ? "[x] " : "[ ] ") : (on ? "(*) " : "( ) "),
                     e->opts[k].text ? e->opts[k].text : "");
            n = push(out, n, cap, block, el, (int)k, e->type == OCT_EL_CHECKBOXES ? OCUI_BK_TOGGLE : OCUI_BK_CHOOSE, row);
        }
        return n;
    case OCT_EL_STATIC_SELECT:
        shown(e, value, now, sizeof now);
        snprintf(row, sizeof row, "%s: %s", label && label[0] ? label : e->text ? e->text : "Select", now[0] ? now : "none");
        return push(out, n, cap, block, el, -1, OCUI_BK_PICK, row);
    case OCT_EL_FEEDBACK_BUTTONS:
        /* Two presses: thumbs up, thumbs down. */
        if (e->disabled) return n;
        for (size_t k = 0; k < e->n_opts; k++) {
            snprintf(row, sizeof row, "%s %s", k ? "\xF0\x9F\x91\x8E" : "\xF0\x9F\x91\x8D", e->opts[k].text ? e->opts[k].text : "");
            n = push(out, n, cap, block, el, (int)k, OCUI_BK_PRESS, row);
        }
        return n;
    case OCT_EL_ICON_BUTTON:
        if (e->disabled) return n;
        snprintf(row, sizeof row, "%s", e->text ? e->text : e->icon ? e->icon : "Button");
        return push(out, n, cap, block, el, -1, OCUI_BK_PRESS, row);
    case OCT_EL_TEXT: case OCT_EL_IMAGE: case OCT_EL_NONE: case OCT_EL_URL_SOURCE:
        return n;
    default:   /* typed: the other selects, the pickers, the inputs, a file */
        shown(e, value, now, sizeof now);
        snprintf(row, sizeof row, "%s: %s", label && label[0] ? label : e->text ? e->text : what(e),
                 now[0] ? now : e->type == OCT_EL_FILE_INPUT ? "none" : "(empty)");
        return push(out, n, cap, block, el, -1, OCUI_BK_PROMPT, row);
    }
}

/* Whether `me` may see icon button `e`: everyone, unless it names some. */
static int shown_to(const oct_bk_el *e, uint64_t me) {
    if (e->type != OCT_EL_ICON_BUTTON || !e->n_visible) return 1;
    char id[32];
    snprintf(id, sizeof id, "U%llu", (unsigned long long)me);
    for (size_t i = 0; i < e->n_visible; i++) if (e->visible[i] && !strcmp(e->visible[i], id)) return 1;
    return 0;
}

/* The first words of a block's text: what names its accessory. */
static void first_words(const oct_bk_block *bk, char *lab, size_t cap) {
    size_t k = 0;
    for (const char *p = bk->text; p && *p && *p != '\n' && k + 1 < cap && k + 1 < 48; p++) lab[k++] = *p;
    lab[k] = '\0';
}

int ocui_blocks_has_input(const oct_bk_doc *d) {
    for (size_t b = 0; d && b < d->n; b++) {
        const oct_bk_block *h = NULL;
        if (d->b[b].type == OCT_BK_INPUT) return 1;
        for (size_t k = 0; k < oct_blocks_n_els(&d->b[b]); k++)
            if (d->b[b].n_kids && oct_blocks_el_at(d, b, (int)k, &h) && h->type == OCT_BK_INPUT) return 1;
    }
    return 0;
}

int ocui_blocks_choices(const oct_bk_doc *d, ocui_bk_value_fn value, void *ctx, uint64_t me, ocui_bk_choice *out, int cap) {
    int n = 0;
    if (!d) return 0;
    for (size_t b = 0; b < d->n && n < cap; b++) {
        const oct_bk_block *bk = &d->b[b];
        if (bk->n_kids) {   /* blocks inside: their elements in reading order */
            size_t all = oct_blocks_n_els(bk);
            for (size_t k = 0; k < all && n < cap; k++) {
                const oct_bk_block *h = NULL;
                const oct_bk_el *e = oct_blocks_el_at(d, b, (int)k, &h);
                if (!e || h->type == OCT_BK_CONTEXT || !shown_to(e, me)) continue;
                char lab[80] = "";
                if (e == h->accessory && e->type != OCT_EL_BUTTON) first_words(h, lab, sizeof lab);
                n = el_choices(e, value ? value(ctx, b, (int)k) : NULL, b, (int)k,
                               h->type == OCT_BK_INPUT ? h->label : lab[0] ? lab : NULL, out, n, cap);
            }
            continue;
        }
        if (bk->accessory) {
            /* Named by its section's first words. */
            char lab[80] = "";
            if (bk->text) {
                size_t k = 0;
                for (const char *p = bk->text; *p && *p != '\n' && k + 1 < 48; p++) lab[k++] = *p;
                lab[k] = '\0';
            }
            n = el_choices(bk->accessory, value ? value(ctx, b, -1) : NULL, b, -1,
                           bk->accessory->type == OCT_EL_BUTTON ? NULL : lab, out, n, cap);
        }
        for (size_t i = 0; i < bk->n_els && n < cap; i++)
            if (shown_to(&bk->els[i], me))
                n = el_choices(&bk->els[i], value ? value(ctx, b, (int)i) : NULL, b, (int)i,
                               bk->type == OCT_BK_INPUT ? bk->label : NULL, out, n, cap);
    }
    return n;
}

int ocui_blocks_options(const oct_bk_el *e, const char *value, char (*rows)[160], int cap) {
    int n = 0;
    for (size_t k = 0; e && k < e->n_opts && n < cap; k++, n++) {
        int on = oct_blocks_chosen(e, value, k);
        snprintf(rows[n], 160, "%s%s", e->multi ? (on ? "[x] " : "[ ] ") : (on ? "(*) " : "( ) "), e->opts[k].text ? e->opts[k].text : "");
    }
    return n;
}

/* ---- the person's values ------------------------------------------------------ */

enum { VALUES = 64 };
typedef struct { uint64_t owner; size_t block; int el; char *v; } val_ent;
static val_ent g_vals[VALUES];
static unsigned g_val_next;

const char *ocui_blocks_value(void *owner, size_t block, int el) {
    if (!owner) return NULL;
    uint64_t o = *(const uint64_t *)owner;
    for (int i = 0; i < VALUES; i++)
        if (g_vals[i].v && g_vals[i].owner == o && g_vals[i].block == block && g_vals[i].el == el) return g_vals[i].v;
    return NULL;
}

void ocui_blocks_value_set(uint64_t owner, size_t block, int el, const char *value) {
    val_ent *slot = NULL;
    for (int i = 0; i < VALUES && !slot; i++)
        if (g_vals[i].v && g_vals[i].owner == owner && g_vals[i].block == block && g_vals[i].el == el) slot = &g_vals[i];
    for (int i = 0; i < VALUES && !slot; i++)
        if (!g_vals[i].v) slot = &g_vals[i];
    if (!slot) slot = &g_vals[g_val_next++ % VALUES];   /* the oldest-placed goes */
    free(slot->v);
    slot->owner = owner; slot->block = block; slot->el = el;
    slot->v = strdup(value ? value : "");
}

void ocui_blocks_values_drop(uint64_t owner) {
    for (int i = 0; i < VALUES; i++)
        if (g_vals[i].v && g_vals[i].owner == owner) { free(g_vals[i].v); g_vals[i].v = NULL; }
}

int ocui_blocks_view_lines(const oct_bk_view *v, const char *errors, char (*lines)[160], int cap) {
    int n = 0;
    if (!v || cap <= 0) return 0;
    char errs[8][200];
    int ne = oct_blocks_errors(errors, &v->doc, errs, 8);
    for (int i = 0; i < ne && n < cap; i++) snprintf(lines[n++], 160, "! %.150s", errs[i]);
    char *t = oct_blocks_text(&v->doc);
    for (char *p = t; p && *p && n < cap; ) {
        char *eol = strchr(p, '\n');
        size_t k = eol ? (size_t)(eol - p) : strlen(p);
        if (k) snprintf(lines[n++], 160, "%.*s", (int)(k < 159 ? k : 159), p);
        if (!eol) break;
        p = eol + 1;
    }
    free(t);
    return n;
}

